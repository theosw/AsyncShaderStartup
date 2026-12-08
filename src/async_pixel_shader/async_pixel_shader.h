#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>

#include <cstddef>
#include <cstdint>

namespace asyncshader::async_ps
{
    struct Config
    {
        bool enabled = true;
        int workerThreads = 0;           // 0 = auto (clamped 2..10), else clamped 1..16
        std::uint32_t maxQueuedMB = 256; // 0 = unlimited
        bool allowAmdDxnavi = false;     // false = auto-skip AMD DXNAVI (VendorId 0x1002 + amdxx64.dll)
    };

    struct StatsSnapshot
    {
        std::uint64_t queued = 0;
        std::uint64_t compiled = 0;
        std::uint64_t failed = 0;
        std::uint64_t syncFallback = 0;
        std::uint64_t queueBackpressure = 0;
        std::uint64_t setShaderWaits = 0;
        std::uint64_t syncQi = 0;
        std::uint64_t asyncSetPriv = 0;
        std::uint64_t asyncGetPriv = 0;
        std::uint64_t asyncSetPrivIface = 0;
        std::uint64_t replayedPriv = 0;
        std::uint64_t enqueueNs = 0;
        std::uint64_t drainNs = 0;
    };

    int ResolveWorkerThreadCount(int requested) noexcept;
    bool IsValidDxbcContainer(const void* bytecode, std::size_t len) noexcept;
    bool IsDummySwapChainDesc(const DXGI_SWAP_CHAIN_DESC* scDesc) noexcept;
    bool ShouldSkipAdapter(UINT vendorId, bool hasAmdxx64, bool allowAmdDxnavi) noexcept;

    bool Install(const Config& cfg);
    void OnDataLoaded();
    StatsSnapshot GetStats() noexcept;

    // Test hooks (used by CTest WARP / mock GPU suite)
    bool AttachDeviceForTesting(
        ID3D11Device* dev, ID3D11DeviceContext* ctx, const Config& cfg, bool requireSysD3d11 = true);
    void DrainAndStopForTesting();
    void UnhookVtablesForTesting();
    void ResetStatsForTesting() noexcept;
}  // namespace asyncshader::async_ps
