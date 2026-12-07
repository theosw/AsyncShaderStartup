#pragma once

#include "d3d_compiler_cache/blob_disk_cache.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace asyncshader::compiler_cache
{
    struct CompileConfig
    {
        bool enabled = false;  // opt-in by default
        int compareFirst = 8;
        int sampleEvery = 64;
        std::uint32_t maxEntries = 1024;
        std::uint32_t maxCacheMB = 32;
    };

    struct ShaderMacro
    {
        const char* name;
        const char* definition;
    };

    bool ComputeCompileKey(
        const void* pSrcData, std::size_t srcDataSize,
        const char* pSourceName, const ShaderMacro* pDefines,
        const char* pEntrypoint, const char* pTarget,
        std::uint32_t flags1, std::uint32_t flags2, BlobKey& outKey) noexcept;

    bool InstallCompileCache(
        const std::wstring& cacheDir, const CompileConfig& cfg);

    // Flushes any pre-kDataLoaded dirty entries to disk while keeping D3dCompileCache active so
    // plugins whose kDataLoaded listeners run alphabetically after AsyncShaderStartup (e.g.
    // LocalMapUpgrade) still hit the cache.
    void OnDataLoaded();

    // Persists any remaining dirty entries, disables D3dCompileCache, and frees RAM at gameplay start
    // (kMessage_PreLoadGame or kMessage_NewGame, whichever fires first).
    void OnGameplayStart(const char* eventName);
}  // namespace asyncshader::compiler_cache
