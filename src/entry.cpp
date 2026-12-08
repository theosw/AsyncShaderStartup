// AsyncShaderStartup: universal, zero-Skyrim-version-dependency SKSE64 plugin accelerating
// System32 D3D11 pixel shader creation, NVIDIA DRS session loads, and optional System32
// D3DCOMPILER_47 shader compilation during startup.
//
// Works on Skyrim SE 1.5.97, AE 1.6.x, AE 1.7.x, GOG, and VR in a single DLL with zero
// CommonLib, zero Address Library, and zero Skyrim executable offsets.

#include "async_pixel_shader/async_pixel_shader.h"
#include "common/ini.h"
#include "common/logger.h"
#include "common/skse_abi.h"
#include "d3d_compiler_cache/d3d_compiler_cache.h"
#include "nvapi_drs_pool/nvapi_drs_pool.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string>

namespace
{
    struct AllConfig
    {
        bool masterEnabled = true;
        asyncshader::async_ps::Config asyncPs{};
        asyncshader::nvapi_drs::Config nvapiDrs{};
        asyncshader::compiler_cache::CompileConfig compileCache{};
    };

    AllConfig g_cfg{};
    std::wstring g_cacheDir;
    std::atomic<bool> g_installedAtPostPostLoad{ false };
    std::atomic<bool> g_dataLoadedHandled{ false };
    std::atomic<bool> g_gameplayStartHandled{ false };

    void LogRuntimeBanner(const asyncshader::skse::SKSEInterface* skse)
    {
        const std::uint32_t rv = skse ? skse->runtimeVersion : 0;
        const unsigned major = (rv >> 24) & 0xFFu;
        const unsigned minor = (rv >> 16) & 0xFFu;
        const unsigned build = (rv >> 4) & 0xFFFu;
        const unsigned sub = rv & 0xFu;
        asyncshader::Log(
            "AsyncShaderStartup %s (MIT), runtime %u.%u.%u.%u (0x%08X), skse 0x%08X",
            asyncshader::skse::kPluginVersionString, major, minor, build, sub, rv,
            skse ? skse->skseVersion : 0);
    }

    void OnSkseMessage(asyncshader::skse::SKSEMessage* msg)
    {
        if (!msg) return;
        switch (msg->type) {
            case asyncshader::skse::kMessage_PostPostLoad:
                if (!g_installedAtPostPostLoad.exchange(true, std::memory_order_acq_rel)) {
                    asyncshader::async_ps::Install(g_cfg.asyncPs);
                    asyncshader::nvapi_drs::Install(g_cfg.nvapiDrs);
                    asyncshader::compiler_cache::InstallCompileCache(g_cacheDir, g_cfg.compileCache);
                }
                break;
            case asyncshader::skse::kMessage_DataLoaded:
                if (!g_dataLoadedHandled.exchange(true, std::memory_order_acq_rel)) {
                    asyncshader::async_ps::OnDataLoaded();
                    asyncshader::nvapi_drs::OnDataLoaded();
                    asyncshader::compiler_cache::OnDataLoaded();
                }
                break;
            case asyncshader::skse::kMessage_PreLoadGame:
                if (!g_gameplayStartHandled.exchange(true, std::memory_order_acq_rel)) {
                    asyncshader::compiler_cache::OnGameplayStart("kPreLoadGame");
                }
                break;
            case asyncshader::skse::kMessage_NewGame:
                if (!g_gameplayStartHandled.exchange(true, std::memory_order_acq_rel)) {
                    asyncshader::compiler_cache::OnGameplayStart("kNewGame");
                }
                break;
            default:
                break;
        }
    }
}  // namespace

extern "C" {

// Zero Skyrim struct/offset usage: SKSE 2.2.x and 2.3.x load this DLL without Address Library.
__declspec(dllexport) asyncshader::skse::SKSEPluginVersionData SKSEPlugin_Version = {
    asyncshader::skse::SKSEPluginVersionData::kVersion,
    asyncshader::skse::kPluginVersion,
    "AsyncShaderStartup",
    "Theo",
    "",
    asyncshader::skse::SKSEPluginVersionData::kVersionIndependentEx_NoStructUse,
    asyncshader::skse::SKSEPluginVersionData::kVersionIndependent_Signatures,
    { 0 },
    0,
};

__declspec(dllexport) bool SKSEPlugin_Query(
    const asyncshader::skse::SKSEInterface* skse, asyncshader::skse::PluginInfo* info)
{
    if (!info) return false;
    info->infoVersion = asyncshader::skse::PluginInfo::kInfoVersion;
    info->name = "AsyncShaderStartup";
    info->version = asyncshader::skse::kPluginVersion;
    return skse && !skse->isEditor;
}

__declspec(dllexport) bool SKSEPlugin_Load(const asyncshader::skse::SKSEInterface* skse)
{
    const std::wstring skseUserDir = asyncshader::GlobalLogger().OpenSkseLog(
        L"AsyncShaderStartup.log", skse ? skse->runtimeVersion : 0);
    LogRuntimeBanner(skse);

    if (!skse || skse->isEditor) {
        asyncshader::Log("editor or null SKSE interface: nothing installed");
        return true;
    }

    if (!skseUserDir.empty()) {
        g_cacheDir = skseUserDir + L"\\AsyncShaderStartup";
    }
    const std::wstring iniPath = asyncshader::ini::GetPluginIniPath(L"AsyncShaderStartup.ini");

    g_cfg.masterEnabled = asyncshader::ini::ReadBool(iniPath, L"General", L"Enabled", true);
    if (!g_cfg.masterEnabled) {
        asyncshader::Log("[General] Enabled=0 in AsyncShaderStartup.ini; all modules disabled");
        return true;
    }

    g_cfg.asyncPs.enabled = asyncshader::ini::ReadBool(iniPath, L"AsyncPixelShader", L"Enabled", true);
    g_cfg.asyncPs.workerThreads = std::max(0, asyncshader::ini::ReadInt(iniPath, L"AsyncPixelShader", L"WorkerThreads", 0));
    g_cfg.asyncPs.maxQueuedMB = static_cast<std::uint32_t>(
        std::clamp(asyncshader::ini::ReadInt(iniPath, L"AsyncPixelShader", L"MaxQueuedMB", 256), 0, 4096));
    g_cfg.asyncPs.allowAmdDxnavi = asyncshader::ini::ReadBool(iniPath, L"AsyncPixelShader", L"AllowAmdDxnavi", false);

    g_cfg.nvapiDrs.enabled = asyncshader::ini::ReadBool(iniPath, L"NvapiDrsPool", L"Enabled", true);

    g_cfg.compileCache.enabled = asyncshader::ini::ReadBool(iniPath, L"D3dCompileCache", L"Enabled", false);
    g_cfg.compileCache.compareFirst = std::max(0, asyncshader::ini::ReadInt(iniPath, L"D3dCompileCache", L"CompareFirst", 8));
    g_cfg.compileCache.sampleEvery = std::max(0, asyncshader::ini::ReadInt(iniPath, L"D3dCompileCache", L"SampleEvery", 64));
    g_cfg.compileCache.maxEntries = static_cast<std::uint32_t>(
        std::clamp(asyncshader::ini::ReadInt(iniPath, L"D3dCompileCache", L"MaxEntries", 1024), 64, 16384));
    g_cfg.compileCache.maxCacheMB = static_cast<std::uint32_t>(
        std::clamp(asyncshader::ini::ReadInt(iniPath, L"D3dCompileCache", L"MaxCacheMB", 32), 1, 512));

    auto* messaging = static_cast<asyncshader::skse::SKSEMessagingInterface*>(
        skse->QueryInterface(asyncshader::skse::kInterface_Messaging));
    const bool listenerOk =
        messaging && messaging->RegisterListener &&
        messaging->RegisterListener(skse->GetPluginHandle(), "SKSE", OnSkseMessage);

    if (!listenerOk) {
        asyncshader::Log(
            "[warn] SKSE messaging interface unavailable; skipping startup accelerators because kDataLoaded teardown is required");
        return true;
    }

    asyncshader::Log(
        "configured (AsyncPixelShader=%d, NvapiDrsPool=%d, D3dCompileCache=%d); awaiting kPostPostLoad",
        g_cfg.asyncPs.enabled ? 1 : 0,
        g_cfg.nvapiDrs.enabled ? 1 : 0,
        g_cfg.compileCache.enabled ? 1 : 0);
    return true;
}

}  // extern "C"
