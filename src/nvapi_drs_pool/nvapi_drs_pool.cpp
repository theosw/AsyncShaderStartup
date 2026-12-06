#include "nvapi_drs_pool/nvapi_drs_pool.h"

#include "common/detour.h"
#include "common/logger.h"
#include "common/pe_utils.h"

#include <atomic>

namespace asyncshader::nvapi_drs
{
    namespace
    {
        DrsPoolCore& Pool()
        {
            static DrsPoolCore* instance = new DrsPoolCore();
            return *instance;
        }

        NvapiQueryInterfaceFn g_origQueryInterface = nullptr;
        std::atomic<bool> g_installed{ false };
        std::atomic<bool> g_loggedMutation{ false };

        int h_DrsCreateSession(void** phSession)
        {
            return Pool().CreateSession(phSession);
        }

        int h_DrsLoadSettings(void* hSession)
        {
            return Pool().LoadSettings(hSession);
        }

        int h_DrsDestroySession(void* hSession)
        {
            return Pool().DestroySession(hSession);
        }

        void* h_NvapiQueryInterface(std::uint32_t id)
        {
            void* realFn = g_origQueryInterface(id);
            if (!realFn) return nullptr;
            if (id == kNvapiDrsCreateSession) {
                Pool().SetOrigCreateSession(reinterpret_cast<NvapiDrsCreateFn>(realFn));
                return reinterpret_cast<void*>(&h_DrsCreateSession);
            }
            if (id == kNvapiDrsLoadSettings) {
                Pool().SetOrigLoadSettings(reinterpret_cast<NvapiDrsLoadFn>(realFn));
                return reinterpret_cast<void*>(&h_DrsLoadSettings);
            }
            if (id == kNvapiDrsDestroySession) {
                Pool().SetOrigDestroySession(reinterpret_cast<NvapiDrsDestroyFn>(realFn));
                return reinterpret_cast<void*>(&h_DrsDestroySession);
            }
            if (IsMutatingOrStatefulDrsId(id)) {
                Pool().OnMutatingApiQueried(id);
                if (!g_loggedMutation.exchange(true, std::memory_order_acq_rel)) {
                    Log("[NvapiDrsPool] mutating/stateful DRS API 0x%08X queried; pooling disabled", id);
                }
            }
            return realFn;
        }
    }  // namespace

    bool Install(const Config& cfg)
    {
        if (!cfg.enabled) {
            Log("[NvapiDrsPool] disabled by INI");
            return false;
        }
        if (g_installed.load(std::memory_order_acquire)) return true;

        // Restrict lookup to System32 so game-folder shims (e.g. fakenvapi/OptiScaler) are never loaded here.
        HMODULE hNvapi = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!hNvapi) {
            Log("[NvapiDrsPool] System32 nvapi64.dll not present (AMD/Intel or no NVAPI); skipped");
            return false;
        }

        auto rawQi = reinterpret_cast<NvapiQueryInterfaceFn>(GetProcAddress(hNvapi, "nvapi_QueryInterface"));
        if (!rawQi) {
            Log("[NvapiDrsPool] nvapi_QueryInterface export not found; skipped");
            FreeLibrary(hNvapi);
            return false;
        }

        auto initFn = reinterpret_cast<NvapiInitFn>(rawQi(kNvapiInitialize));
        auto unloadFn = reinterpret_cast<NvapiUnloadFn>(rawQi(kNvapiUnload));
        if (!initFn || !unloadFn) {
            Log("[NvapiDrsPool] NvAPI_Initialize/Unload unavailable; skipped");
            FreeLibrary(hNvapi);
            return false;
        }
        const int initRc = initFn();
        if (initRc != 0) {
            Log("[NvapiDrsPool] NvAPI_Initialize returned %d (no active NVIDIA GPU); skipped", initRc);
            FreeLibrary(hNvapi);
            return false;
        }

        // Require all three DRS lifecycle functions before activating pooling.
        auto createFn = reinterpret_cast<NvapiDrsCreateFn>(rawQi(kNvapiDrsCreateSession));
        auto loadFn = reinterpret_cast<NvapiDrsLoadFn>(rawQi(kNvapiDrsLoadSettings));
        auto destroyFn = reinterpret_cast<NvapiDrsDestroyFn>(rawQi(kNvapiDrsDestroySession));
        if (!createFn || !loadFn || !destroyFn) {
            Log("[NvapiDrsPool] required DRS functions unavailable; skipped");
            unloadFn();
            FreeLibrary(hNvapi);
            return false;
        }

        Pool().SetOrigCreateSession(createFn);
        Pool().SetOrigLoadSettings(loadFn);
        Pool().SetOrigDestroySession(destroyFn);
        Pool().SetOrigUnload(unloadFn);

        std::uint8_t* tramp = detour::AllocNearbyPage(reinterpret_cast<std::uintptr_t>(rawQi));
        if (!tramp) {
            Log("[NvapiDrsPool] AllocNearbyPage failed for nvapi64.dll; skipped");
            unloadFn();
            FreeLibrary(hNvapi);
            return false;
        }

        Pool().Reset(true, true);
        const auto res = detour::InstallExportDetour(
            reinterpret_cast<void*>(rawQi), &h_NvapiQueryInterface, g_origQueryInterface, tramp);
        detour::SealTrampolinePage(tramp);

        if (!res.ok) {
            Log("[NvapiDrsPool] detour on nvapi_QueryInterface failed (%s); skipped", res.error.c_str());
            Pool().Teardown();
            VirtualFree(tramp, 0, MEM_RELEASE);
            FreeLibrary(hNvapi);
            return false;
        }

        g_installed.store(true, std::memory_order_release);
        if (res.chainedExisting) {
            Log("[NvapiDrsPool] installed (chained existing hook at 0x%llX owner=%s)",
                static_cast<unsigned long long>(res.chainedTarget),
                pe::DescribeAddressModule(reinterpret_cast<const void*>(res.chainedTarget)).c_str());
        } else {
            Log("[NvapiDrsPool] installed on System32 nvapi64.dll!nvapi_QueryInterface (patchLen=%zu)", res.patchLen);
        }
        return true;
    }

    void OnDataLoaded()
    {
        if (!g_installed.load(std::memory_order_acquire)) return;
        const bool freedNow = Pool().Teardown();
        const StatsSnapshot s = Pool().GetStats();
        Log("[NvapiDrsPool] SUMMARY at kDataLoaded: creates %llu (reused %llu, native %llu), "
            "loads %llu (hits %llu, real %llu in %.3f s), destroys %llu (parked %llu), "
            "mutations %llu; %s (openPooledRefs %llu)",
            static_cast<unsigned long long>(s.creates),
            static_cast<unsigned long long>(s.createReuses),
            static_cast<unsigned long long>(s.createFallbacks),
            static_cast<unsigned long long>(s.loads),
            static_cast<unsigned long long>(s.loadHits),
            static_cast<unsigned long long>(s.realLoads),
            s.realLoadNs / 1e9,
            static_cast<unsigned long long>(s.destroys),
            static_cast<unsigned long long>(s.destroyDeferred),
            static_cast<unsigned long long>(s.mutations),
            freedNow ? "freed" : (s.openRefs > 0 ? "retained-for-open-refs" : "idle-cleaned"),
            static_cast<unsigned long long>(s.openRefs));
    }

    StatsSnapshot GetStats() noexcept
    {
        return Pool().GetStats();
    }
}  // namespace asyncshader::nvapi_drs
