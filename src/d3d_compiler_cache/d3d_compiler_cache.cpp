#include "d3d_compiler_cache/d3d_compiler_cache.h"

#include "common/detour.h"
#include "common/hashing.h"
#include "common/logger.h"

#include <array>
#include <atomic>
#include <cstring>
#include <vector>

namespace asyncshader::compiler_cache
{
    namespace
    {
        constexpr std::uint32_t kD3dCompileDebugFlag = 1u << 0;  // D3DCOMPILE_DEBUG
        constexpr std::size_t kMaxCompileInputBytes = 4u << 20;

        struct ID3DBlobVtbl
        {
            HRESULT(STDMETHODCALLTYPE* QueryInterface)(void*, REFIID, void**);
            ULONG(STDMETHODCALLTYPE* AddRef)(void*);
            ULONG(STDMETHODCALLTYPE* Release)(void*);
            void*(STDMETHODCALLTYPE* GetBufferPointer)(void*);
            SIZE_T(STDMETHODCALLTYPE* GetBufferSize)(void*);
        };

        struct ID3DBlobMin
        {
            ID3DBlobVtbl* lpVtbl;
        };

        using D3DCompileFn = HRESULT(WINAPI*)(
            LPCVOID pSrcData, SIZE_T SrcDataSize, LPCSTR pSourceName,
            const ShaderMacro* pDefines, void* pInclude,
            LPCSTR pEntrypoint, LPCSTR pTarget, UINT Flags1, UINT Flags2,
            void** ppCode, void** ppErrorMsgs);
        using D3DCreateBlobFn = HRESULT(WINAPI*)(SIZE_T Size, void** ppBlob);

        // Opt-in startup cache for System32 D3DCOMPILER_47.dll!D3DCompile (pInclude == nullptr only).
        BlobDiskCache& CompileCache()
        {
            static BlobDiskCache* instance = new BlobDiskCache();
            return *instance;
        }

        D3DCompileFn g_origCompile = nullptr;
        D3DCreateBlobFn g_compileCreateBlob = nullptr;
        CompileConfig g_compileCfg{};
        std::atomic<bool> g_compileInstalled{ false };
        std::atomic<bool> g_afterDataLoaded{ false };

        HRESULT WINAPI hk_D3DCompile(
            LPCVOID pSrcData, SIZE_T SrcDataSize, LPCSTR pSourceName,
            const ShaderMacro* pDefines, void* pInclude,
            LPCSTR pEntrypoint, LPCSTR pTarget, UINT Flags1, UINT Flags2,
            void** ppCode, void** ppErrorMsgs)
        {
            if (!CompileCache().IsActive() || !pSrcData || SrcDataSize == 0 ||
                SrcDataSize > kMaxCompileInputBytes || pInclude != nullptr ||
                (Flags1 & kD3dCompileDebugFlag) != 0 || !ppCode || !g_compileCreateBlob) {
                return g_origCompile(
                    pSrcData, SrcDataSize, pSourceName, pDefines, pInclude,
                    pEntrypoint, pTarget, Flags1, Flags2, ppCode, ppErrorMsgs);
            }

            BlobKey key{};
            if (!ComputeCompileKey(
                    pSrcData, SrcDataSize, pSourceName, pDefines, pEntrypoint, pTarget, Flags1, Flags2, key)) {
                return g_origCompile(
                    pSrcData, SrcDataSize, pSourceName, pDefines, pInclude,
                    pEntrypoint, pTarget, Flags1, Flags2, ppCode, ppErrorMsgs);
            }

            std::vector<std::uint8_t> hitBytes;
            if (CompileCache().Lookup(key, hitBytes)) {
                const std::uint64_t hitN = CompileCache().NextHitNumber();
                const bool doCheck =
                    (hitN <= static_cast<std::uint64_t>(g_compileCfg.compareFirst)) ||
                    (g_compileCfg.sampleEvery > 0 && (hitN % static_cast<std::uint64_t>(g_compileCfg.sampleEvery)) == 0u);
                if (doCheck) {
                    CompileCache().RecordCheck();
                    void* truthCode = nullptr;
                    void* truthErr = nullptr;
                    const HRESULT thr = g_origCompile(
                        pSrcData, SrcDataSize, pSourceName, pDefines, pInclude,
                        pEntrypoint, pTarget, Flags1, Flags2, &truthCode, ppErrorMsgs ? &truthErr : nullptr);
                    bool ok = false;
                    if (SUCCEEDED(thr) && truthCode && truthErr == nullptr) {
                        auto* b = static_cast<ID3DBlobMin*>(truthCode);
                        const SIZE_T bsz = b->lpVtbl->GetBufferSize(b);
                        const void* bptr = b->lpVtbl->GetBufferPointer(b);
                        ok = (bsz == hitBytes.size() && (bsz == 0 || std::memcmp(bptr, hitBytes.data(), bsz) == 0));
                    }
                    if (!ok) {
                        if (CompileCache().QuarantineOnMismatch()) {
                            Log("[D3dCompileCache] MISMATCH (entry='%s' target='%s'); quarantined and disabled",
                                pEntrypoint ? pEntrypoint : "", pTarget ? pTarget : "");
                        }
                    }
                    *ppCode = truthCode;
                    if (ppErrorMsgs) *ppErrorMsgs = truthErr;
                    return thr;
                }

                void* blob = nullptr;
                const HRESULT chr = g_compileCreateBlob(hitBytes.size(), &blob);
                if (SUCCEEDED(chr) && blob) {
                    auto* b = static_cast<ID3DBlobMin*>(blob);
                    if (!hitBytes.empty()) {
                        std::memcpy(b->lpVtbl->GetBufferPointer(b), hitBytes.data(), hitBytes.size());
                    }
                    *ppCode = blob;
                    if (ppErrorMsgs) *ppErrorMsgs = nullptr;
                    return S_OK;
                }
            }

            void* localErr = nullptr;
            const HRESULT hr = g_origCompile(
                pSrcData, SrcDataSize, pSourceName, pDefines, pInclude,
                pEntrypoint, pTarget, Flags1, Flags2, ppCode, &localErr);
            if (SUCCEEDED(hr) && *ppCode && localErr == nullptr) {
                CompileCache().RecordMiss();
                auto* b = static_cast<ID3DBlobMin*>(*ppCode);
                const SIZE_T bsz = b->lpVtbl->GetBufferSize(b);
                const void* bptr = b->lpVtbl->GetBufferPointer(b);
                if (bptr && bsz > 0 && bsz <= (4u << 20)) {
                    std::vector<std::uint8_t> copy(bsz);
                    std::memcpy(copy.data(), bptr, bsz);
                    if (CompileCache().Insert(key, std::move(copy)) &&
                        g_afterDataLoaded.load(std::memory_order_acquire)) {
                        // Persist post-kDataLoaded cold misses right away so main-menu-only runs
                        // (without kPreLoadGame/kNewGame) still save newly compiled shaders.
                        CompileCache().FlushDirtyToDisk();
                    }
                }
            }
            if (ppErrorMsgs) {
                *ppErrorMsgs = localErr;
            } else if (localErr) {
                auto* eb = static_cast<ID3DBlobMin*>(localErr);
                eb->lpVtbl->Release(eb);
            }
            return hr;
        }
    }  // namespace

    bool ComputeCompileKey(
        const void* pSrcData, std::size_t srcDataSize,
        const char* pSourceName, const ShaderMacro* pDefines,
        const char* pEntrypoint, const char* pTarget,
        std::uint32_t flags1, std::uint32_t flags2, BlobKey& outKey) noexcept
    {
        if (!pSrcData || srcDataSize == 0) return false;
        hash::Sha256Hasher h;
        if (!h.Begin()) return false;
        if (!h.Update("COMP47_2", 8)) return false;
        if (!h.UpdateU64(static_cast<std::uint64_t>(srcDataSize))) return false;
        if (!h.Update(pSrcData, srcDataSize)) return false;
        if (!h.UpdateLengthPrefixedString(pSourceName)) return false;
        if (!h.UpdateLengthPrefixedString(pEntrypoint)) return false;
        if (!h.UpdateLengthPrefixedString(pTarget)) return false;
        if (!h.UpdateU32(flags1)) return false;
        if (!h.UpdateU32(flags2)) return false;
        std::uint32_t defCount = 0;
        if (pDefines) {
            for (std::size_t i = 0; pDefines[i].name != nullptr; ++i) {
                if (i >= 1024u) {
                    return false;  // Refuse to cache rather than silently truncating >1024 macros.
                }
                ++defCount;
            }
        }
        if (!h.UpdateU32(defCount)) return false;
        if (pDefines) {
            for (std::uint32_t i = 0; i < defCount; ++i) {
                if (!h.UpdateLengthPrefixedString(pDefines[i].name)) return false;
                if (!h.UpdateLengthPrefixedString(pDefines[i].definition)) return false;
            }
        }
        return h.Finish(outKey.bytes);
    }

    bool InstallCompileCache(const std::wstring& cacheDir, const CompileConfig& cfg)
    {
        if (!cfg.enabled) {
            return false;
        }
        if (g_compileInstalled.load(std::memory_order_acquire)) return true;
        if (cacheDir.empty()) return false;

        HMODULE hMod = LoadLibraryExW(L"D3DCOMPILER_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!hMod) {
            Log("[D3dCompileCache] System32 D3DCOMPILER_47.dll unavailable; skipped");
            return false;
        }

        wchar_t modPath[MAX_PATH * 4]{};
        std::array<std::uint8_t, 32> sha{};
        if (!GetModuleFileNameW(hMod, modPath, static_cast<DWORD>(std::size(modPath) - 1)) ||
            !hash::FileSha256(modPath, sha)) {
            Log("[D3dCompileCache] failed to hash D3DCOMPILER_47.dll; skipped");
            return false;
        }

        void* fnCompile = reinterpret_cast<void*>(GetProcAddress(hMod, "D3DCompile"));
        auto fnCreateBlob = reinterpret_cast<D3DCreateBlobFn>(GetProcAddress(hMod, "D3DCreateBlob"));
        if (!fnCompile || !fnCreateBlob) {
            Log("[D3dCompileCache] missing D3DCompile/D3DCreateBlob exports; skipped");
            return false;
        }

        std::uint8_t* tramp = detour::AllocNearbyPage(reinterpret_cast<std::uintptr_t>(fnCompile));
        if (!tramp) {
            Log("[D3dCompileCache] AllocNearbyPage failed; skipped");
            return false;
        }

        CreateDirectoryW(cacheDir.c_str(), nullptr);
        g_compileCfg = cfg;
        g_compileCreateBlob = fnCreateBlob;
        CacheLimits limits{};
        limits.maxEntries = cfg.maxEntries;
        limits.maxCacheMB = cfg.maxCacheMB;
        CompileCache().Initialize(cacheDir + L"\\d3d47_compile.cache", sha, limits);

        const auto res = detour::InstallExportDetour(fnCompile, &hk_D3DCompile, g_origCompile, tramp);
        detour::SealTrampolinePage(tramp);
        if (!res.ok) {
            Log("[D3dCompileCache] detour failed (%s); skipped", res.error.c_str());
            CompileCache().FlushAndClear();
            VirtualFree(tramp, 0, MEM_RELEASE);
            return false;
        }

        g_afterDataLoaded.store(false, std::memory_order_release);
        g_compileInstalled.store(true, std::memory_order_release);
        const CacheStats st = CompileCache().GetStats();
        Log("[D3dCompileCache] installed on D3DCOMPILER_47.dll!D3DCompile (sha256=%.16s..., preloaded=%zu, patchLen=%zu)",
            hash::Hex32(sha).c_str(), st.preloadedEntries, res.patchLen);
        return true;
    }

    void OnDataLoaded()
    {
        if (!g_compileInstalled.load(std::memory_order_acquire)) return;
        g_afterDataLoaded.store(true, std::memory_order_release);
        const CacheStats s = CompileCache().FlushDirtyToDisk();
        Log("[D3dCompileCache] active past kDataLoaded (awaiting kPreLoadGame/kNewGame): "
            "preloaded %zu, hits %llu, misses %llu, checks %llu, MISMATCHES %llu, saved %zu",
            s.preloadedEntries,
            static_cast<unsigned long long>(s.hits),
            static_cast<unsigned long long>(s.misses),
            static_cast<unsigned long long>(s.checks),
            static_cast<unsigned long long>(s.mismatches),
            s.savedEntries);
    }

    void OnGameplayStart(const char* eventName)
    {
        if (!g_compileInstalled.load(std::memory_order_acquire)) return;
        const CacheStats s = CompileCache().FlushAndClear();
        Log("[D3dCompileCache] SUMMARY at %s: preloaded %zu, hits %llu, misses %llu, "
            "checks %llu, MISMATCHES %llu, skippedLimit %llu, saved %zu (dirty %d); freed",
            eventName ? eventName : "kGameplayStart",
            s.preloadedEntries,
            static_cast<unsigned long long>(s.hits),
            static_cast<unsigned long long>(s.misses),
            static_cast<unsigned long long>(s.checks),
            static_cast<unsigned long long>(s.mismatches),
            static_cast<unsigned long long>(s.skippedLimit),
            s.savedEntries,
            s.dirty ? 1 : 0);
    }
}  // namespace asyncshader::compiler_cache
