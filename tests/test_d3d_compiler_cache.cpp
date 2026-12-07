#include "common/detour.h"
#include "common/hashing.h"
#include "d3d_compiler_cache/blob_disk_cache.h"
#include "d3d_compiler_cache/d3d_compiler_cache.h"

#include <d3dcompiler.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace
{
    int g_failures = 0;

    void Check(bool cond, const char* expr, int line)
    {
        if (!cond) {
            std::fprintf(stderr, "FAIL [line %d]: %s\n", line, expr);
            ++g_failures;
        }
    }

#define CHECK(x) Check((x), #x, __LINE__)

    void TestBlobDiskCache(const std::filesystem::path& tmpDir)
    {
        const std::wstring cachePath = (tmpDir / "test_blobs.cache").wstring();
        std::array<std::uint8_t, 32> sha1{};
        sha1.fill(0x42);
        std::array<std::uint8_t, 32> sha2{};
        sha2.fill(0x99);

        asyncshader::compiler_cache::BlobKey k1{}, k2{};
        k1.bytes.fill(0x11);
        k2.bytes.fill(0x22);
        const std::vector<std::uint8_t> v1 = { 'p', 's', '_', '5', '_', '0', '\n', 'r', 'e', 't' };
        const std::vector<std::uint8_t> v2(1024, 0xAB);

        // 1. Insert & persist
        {
            asyncshader::compiler_cache::BlobDiskCache c;
            asyncshader::compiler_cache::CacheLimits lim{ 16, 1, 4096 };
            c.Initialize(cachePath, sha1, lim);
            CHECK(c.Insert(k1, v1));
            CHECK(c.Insert(k2, v2));
            const auto s = c.FlushAndClear();
            CHECK(s.savedEntries == 2 && s.dirty);
            CHECK(!c.IsActive());
        }

        // 2. Reload with matching compiler SHA-256 -> hits!
        {
            asyncshader::compiler_cache::BlobDiskCache c;
            asyncshader::compiler_cache::CacheLimits lim{ 16, 1, 4096 };
            c.Initialize(cachePath, sha1, lim);
            CHECK(c.GetStats().preloadedEntries == 2);
            std::vector<std::uint8_t> got;
            CHECK(c.Lookup(k1, got) && got == v1);
            CHECK(c.Lookup(k2, got) && got == v2);
            c.FlushAndClear();
        }

        // 3. Reload with different compiler SHA-256 -> invalidated!
        {
            asyncshader::compiler_cache::BlobDiskCache c;
            asyncshader::compiler_cache::CacheLimits lim{ 16, 1, 4096 };
            c.Initialize(cachePath, sha2, lim);
            CHECK(c.GetStats().preloadedEntries == 0);
            std::vector<std::uint8_t> got;
            CHECK(!c.Lookup(k1, got));
            c.FlushAndClear();
        }

        // 4. Corrupt a payload byte -> CRC32 rejects cleanly!
        {
            std::fstream fs(cachePath, std::ios::in | std::ios::out | std::ios::binary);
            fs.seekg(0, std::ios::end);
            const auto endPos = fs.tellg();
            CHECK(endPos > 64);
            fs.seekg(endPos - std::streamoff(1));
            char byte = 0;
            fs.read(&byte, 1);
            byte ^= 0x55;
            fs.seekp(endPos - std::streamoff(1));
            fs.write(&byte, 1);
        }
        {
            asyncshader::compiler_cache::BlobDiskCache c;
            asyncshader::compiler_cache::CacheLimits lim{ 16, 1, 4096 };
            c.Initialize(cachePath, sha1, lim);
            CHECK(c.GetStats().preloadedEntries == 0);
            c.FlushAndClear();
        }

        // 5. Quarantine deletes disk cache (even after FlushAndClear) and disables future inserts
        {
            asyncshader::compiler_cache::BlobDiskCache c;
            asyncshader::compiler_cache::CacheLimits lim{ 2, 1, 4096 };
            c.Initialize(cachePath, sha1, lim);
            CHECK(c.Insert(k1, v1));
            CHECK(c.FlushAndClear().savedEntries == 1);
            CHECK(std::filesystem::exists(cachePath));

            // Late quarantine AFTER FlushAndClear must STILL delete the disk cache!
            CHECK(c.QuarantineOnMismatch());
            CHECK(!std::filesystem::exists(cachePath));

            c.Initialize(cachePath, sha1, lim);
            CHECK(c.Insert(k1, v1));
            CHECK(c.QuarantineOnMismatch());
            CHECK(!c.IsActive());
            CHECK(!c.Insert(k2, v2));
            CHECK(c.FlushAndClear().savedEntries == 0);
            CHECK(!std::filesystem::exists(cachePath));
        }

        // 6. Verify >1024 macros in ComputeCompileKey refuses caching cleanly (no silent truncation)
        {
            std::vector<asyncshader::compiler_cache::ShaderMacro> many(1026, { "M", "1" });
            many.back() = { nullptr, nullptr };
            asyncshader::compiler_cache::BlobKey bigKey{};
            CHECK(!asyncshader::compiler_cache::ComputeCompileKey(
                "float4 main():SV_TARGET{return 1;}", 34, "x.hlsl", many.data(), "main", "ps_5_0", 0, 0, bigKey));
        }
    }

    void TestKeySensitivity()
    {
        const char* hlsl = "float4 main() : SV_TARGET { return float4(1,0,0,1); }";

        asyncshader::compiler_cache::ShaderMacro defs1[] = { { "FOO", "1" }, { nullptr, nullptr } };
        asyncshader::compiler_cache::ShaderMacro defs2[] = { { "FOO", "2" }, { nullptr, nullptr } };
        asyncshader::compiler_cache::BlobKey ck1{}, ck2{}, ck3{}, ck4{};
        CHECK(asyncshader::compiler_cache::ComputeCompileKey(
            hlsl, std::strlen(hlsl), "a.hlsl", defs1, "main", "ps_5_0", 0, 0, ck1));
        CHECK(asyncshader::compiler_cache::ComputeCompileKey(
            hlsl, std::strlen(hlsl), "a.hlsl", defs1, "main", "ps_5_0", 0, 0, ck4));
        CHECK(ck1 == ck4);
        CHECK(asyncshader::compiler_cache::ComputeCompileKey(
            hlsl, std::strlen(hlsl), "a.hlsl", defs2, "main", "ps_5_0", 0, 0, ck2));
        CHECK(asyncshader::compiler_cache::ComputeCompileKey(
            hlsl, std::strlen(hlsl), "b.hlsl", defs1, "main", "ps_5_0", 0, 0, ck3));
        CHECK(!(ck1 == ck2));
        CHECK(!(ck1 == ck3));
    }

    // Test real x64 prologue scanner + E9 and FF 25 chaining on live executable stubs.
    using AddFn = int (*)(int, int);
    AddFn g_origStub1 = nullptr;
    AddFn g_origStub2 = nullptr;

    int HookStub1(int a, int b)
    {
        return g_origStub1(a, b) + 100;
    }

    int HookStub2(int a, int b)
    {
        return g_origStub2(a, b) + 1000;
    }

    void TestDetourAndChaining()
    {
        // Verify scanner matches real Windows D3D11 / NVAPI / D3DCompiler prologue shapes
        const std::uint8_t pD3d11[] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57 };
        CHECK(asyncshader::detour::ScanSafePrologueLen(pD3d11, sizeof(pD3d11)) == 5);

        const std::uint8_t pStackSubMov[] = { 0x48, 0x83, 0xEC, 0x58, 0x48, 0x8B, 0x84, 0x24, 0x80, 0x00, 0x00, 0x00 };
        CHECK(asyncshader::detour::ScanSafePrologueLen(pStackSubMov, sizeof(pStackSubMov)) == 12);

        const std::uint8_t pD3d47[] = { 0x4C, 0x8B, 0xDC, 0x48, 0x83, 0xEC, 0x78 };
        CHECK(asyncshader::detour::ScanSafePrologueLen(pD3d47, sizeof(pD3d47)) == 7);

        // Windows 11 imm_mt_true PSSetShader prologue: mov rax, rsp; mov [rax+10h], rbx
        const std::uint8_t pWin11Mt[] = { 0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10 };
        CHECK(asyncshader::detour::ScanSafePrologueLen(pWin11Mt, sizeof(pWin11Mt)) == 7);

        // RIP-relative instruction must be rejected
        const std::uint8_t pRipRel[] = { 0x48, 0x8B, 0x05, 0x10, 0x00, 0x00, 0x00 };
        CHECK(asyncshader::detour::ScanSafePrologueLen(pRipRel, sizeof(pRipRel)) == 0);

        // Build two live x64 function stubs in an executable page:
        //   offset 0:   48 89 5C 24 08; 8D 04 11; C3   (clean prologue + E9 chaining)
        //   offset 128: FF 25 00 00 00 00 <abs addr of offset 256>  (FF 25 indirect chaining!)
        //   offset 256: 8D 04 11; C3                   (target of FF 25)
        auto* page = static_cast<std::uint8_t*>(
            VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        CHECK(page != nullptr);
        if (!page) return;

        const std::uint8_t stubCode[] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x8D, 0x04, 0x11, 0xC3 };
        std::memcpy(page, stubCode, sizeof(stubCode));
        const std::uint8_t leafAdd[] = { 0x8D, 0x04, 0x11, 0xC3 };
        std::memcpy(page + 256, leafAdd, sizeof(leafAdd));
        asyncshader::detour::WriteAbsJump(page + 128, page + 256);
        FlushInstructionCache(GetCurrentProcess(), page, 300);

        auto fn = reinterpret_cast<AddFn>(page);
        auto fnIndirect = reinterpret_cast<AddFn>(page + 128);
        CHECK(fn(3, 4) == 7);
        CHECK(fnIndirect(3, 4) == 7);

        auto* tramp = asyncshader::detour::AllocNearbyPage(reinterpret_cast<std::uintptr_t>(page));
        CHECK(tramp != nullptr);
        if (tramp) {
            // First detour (clean prologue)
            const auto r1 = asyncshader::detour::InstallExportDetour(page, &HookStub1, g_origStub1, tramp);
            CHECK(r1.ok && !r1.chainedExisting && r1.patchLen == 5);
            CHECK(fn(3, 4) == 107);

            // Second detour chains onto the existing E9 hook!
            const auto r2 = asyncshader::detour::InstallExportDetour(
                page, &HookStub2, g_origStub2, tramp + asyncshader::detour::kTrampolineSlotBytes);
            CHECK(r2.ok && r2.chainedExisting);
            CHECK(fn(3, 4) == 1107);

            // Third detour chains onto the live FF 25 [rip+0] indirect jump!
            const auto r3 = asyncshader::detour::InstallExportDetour(
                page + 128, &HookStub1, g_origStub1, tramp + 2 * asyncshader::detour::kTrampolineSlotBytes);
            CHECK(r3.ok && r3.chainedExisting && r3.patchLen == 6);
            CHECK(fnIndirect(3, 4) == 107);

            VirtualFree(tramp, 0, MEM_RELEASE);
        }
        VirtualFree(page, 0, MEM_RELEASE);
    }

    void TestLiveD3d47CompileCache(const std::filesystem::path& tmpDir)
    {
        asyncshader::compiler_cache::CompileConfig cfg{};
        cfg.enabled = true;
        cfg.compareFirst = 1;
        cfg.sampleEvery = 0;
        cfg.maxEntries = 64;
        cfg.maxCacheMB = 4;

        CHECK(asyncshader::compiler_cache::InstallCompileCache(tmpDir.wstring(), cfg));

        const char* src = "float4 main() : SV_TARGET { return float4(0.2, 0.4, 0.6, 1.0); }";
        const char* srcPostDataLoaded = "float4 main() : SV_TARGET { return float4(0.8, 0.2, 0.1, 1.0); }";
        ID3DBlob* b1 = nullptr;
        ID3DBlob* b2 = nullptr;
        ID3DBlob* b3 = nullptr;
        CHECK(SUCCEEDED(D3DCompile(src, std::strlen(src), "test.hlsl", nullptr, nullptr, "main", "ps_5_0", 0, 0, &b1, nullptr)));
        CHECK(SUCCEEDED(D3DCompile(src, std::strlen(src), "test.hlsl", nullptr, nullptr, "main", "ps_5_0", 0, 0, &b2, nullptr)));
        CHECK(SUCCEEDED(D3DCompile(src, std::strlen(src), "test.hlsl", nullptr, nullptr, "main", "ps_5_0", 0, 0, &b3, nullptr)));
        CHECK(b1 && b2 && b3);
        if (b1 && b2 && b3) {
            CHECK(b1->GetBufferSize() == b2->GetBufferSize());
            CHECK(b1->GetBufferSize() == b3->GetBufferSize());
            CHECK(std::memcmp(b1->GetBufferPointer(), b3->GetBufferPointer(), b1->GetBufferSize()) == 0);
        }

        // kDataLoaded flushes pre-kDataLoaded misses to disk while keeping D3dCompileCache ACTIVE
        // so plugins whose kDataLoaded listener runs after AsyncShaderStartup (e.g. LocalMapUpgrade)
        // still hit and persist to the cache!
        asyncshader::compiler_cache::OnDataLoaded();
        CHECK(std::filesystem::exists(tmpDir / "d3d47_compile.cache"));

        ID3DBlob* bPostHit = nullptr;
        ID3DBlob* bPostNew1 = nullptr;
        ID3DBlob* bPostNew2 = nullptr;
        CHECK(SUCCEEDED(D3DCompile(src, std::strlen(src), "test.hlsl", nullptr, nullptr, "main", "ps_5_0", 0, 0, &bPostHit, nullptr)));
        CHECK(SUCCEEDED(D3DCompile(srcPostDataLoaded, std::strlen(srcPostDataLoaded), "late.hlsl", nullptr, nullptr, "main", "ps_5_0", 0, 0, &bPostNew1, nullptr)));
        CHECK(SUCCEEDED(D3DCompile(srcPostDataLoaded, std::strlen(srcPostDataLoaded), "late.hlsl", nullptr, nullptr, "main", "ps_5_0", 0, 0, &bPostNew2, nullptr)));
        CHECK(bPostHit && bPostNew1 && bPostNew2);
        if (b1 && bPostHit) {
            CHECK(b1->GetBufferSize() == bPostHit->GetBufferSize());
            CHECK(std::memcmp(b1->GetBufferPointer(), bPostHit->GetBufferPointer(), b1->GetBufferSize()) == 0);
        }
        if (bPostNew1 && bPostNew2) {
            CHECK(bPostNew1->GetBufferSize() == bPostNew2->GetBufferSize());
            CHECK(std::memcmp(bPostNew1->GetBufferPointer(), bPostNew2->GetBufferPointer(), bPostNew1->GetBufferSize()) == 0);
        }

        // Verify post-kDataLoaded miss was already persisted to disk BEFORE OnGameplayStart (for main-menu-only runs)
        HMODULE hD3d47 = LoadLibraryExW(L"D3DCOMPILER_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        CHECK(hD3d47 != nullptr);
        if (hD3d47) {
            wchar_t modPath[MAX_PATH * 4]{};
            std::array<std::uint8_t, 32> sha{};
            if (GetModuleFileNameW(hD3d47, modPath, static_cast<DWORD>(std::size(modPath) - 1)) &&
                asyncshader::hash::FileSha256(modPath, sha)) {
                asyncshader::compiler_cache::BlobDiskCache reloadCheck;
                asyncshader::compiler_cache::CacheLimits lim{ 64, 4, 4u << 20 };
                reloadCheck.Initialize((tmpDir / "d3d47_compile.cache").wstring(), sha, lim);
                CHECK(reloadCheck.GetStats().preloadedEntries == 2);
                reloadCheck.FlushAndClear();
            }
            FreeLibrary(hD3d47);
        }

        if (b1) b1->Release();
        if (b2) b2->Release();
        if (b3) b3->Release();
        if (bPostHit) bPostHit->Release();
        if (bPostNew1) bPostNew1->Release();
        if (bPostNew2) bPostNew2->Release();

        // Gameplay start (kPreLoadGame / kNewGame) frees RAM and deactivates D3dCompileCache
        asyncshader::compiler_cache::OnGameplayStart("kPreLoadGame");
        CHECK(std::filesystem::exists(tmpDir / "d3d47_compile.cache"));
    }
}  // namespace

int main()
{
    const auto tmpDir = std::filesystem::temp_directory_path() /
                        ("AsyncShaderStartup_CompCacheTest_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);

    TestBlobDiskCache(tmpDir);
    TestKeySensitivity();
    TestDetourAndChaining();
    TestLiveD3d47CompileCache(tmpDir);

    std::filesystem::remove_all(tmpDir, ec);

    if (g_failures == 0) {
        std::printf("PASS: test_d3d_compiler_cache\n");
        return 0;
    }
    std::fprintf(stderr, "FAILED: %d failure(s)\n", g_failures);
    return 1;
}
