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

    void OnDataLoaded();
}  // namespace asyncshader::compiler_cache
