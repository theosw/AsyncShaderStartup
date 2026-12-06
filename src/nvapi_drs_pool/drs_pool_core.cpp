#include "nvapi_drs_pool/drs_pool_core.h"

#include "common/sync.h"
#include "common/timing.h"

namespace asyncshader::nvapi_drs
{
    bool IsMutatingOrStatefulDrsId(std::uint32_t id) noexcept
    {
        switch (id) {
            case 0xFCBC7E14u:  // NvAPI_DRS_SaveSettings
            case 0x577DD202u:  // NvAPI_DRS_SetSetting
            case 0x1C89C5DFu:  // NvAPI_DRS_SetCurrentGlobalProfile
            case 0xD3EDE889u:  // NvAPI_DRS_LoadSettingsFromFile
            case 0xC63C045Bu:  // NvAPI_DRS_LoadSettingsFromFileEx
            case 0x2BE25DF8u:  // NvAPI_DRS_SaveSettingsToFile
            case 0x1267818Eu:  // NvAPI_DRS_SaveSettingsToFileEx
            case 0xCC176068u:  // NvAPI_DRS_CreateProfile
            case 0x17093206u:  // NvAPI_DRS_DeleteProfile
            case 0x4347A9DEu:  // NvAPI_DRS_CreateApplication
            case 0x2C694BC6u:  // NvAPI_DRS_DeleteApplication
            case 0xC5EA85A1u:  // NvAPI_DRS_DeleteApplicationEx
            case 0x5927B094u:  // NvAPI_DRS_RestoreAllDefaults
            case 0xE4A26362u:  // NvAPI_DRS_DeleteProfileSetting
            case 0x16ABD3A9u:  // NvAPI_DRS_SetProfileInfo
            case 0xFA5F6134u:  // NvAPI_DRS_RestoreProfileDefault
            case 0x53F0381Eu:  // NvAPI_DRS_RestoreProfileDefaultSetting
            case 0x7FA2173Au:  // NvAPI_DRS_EnumApplications (stateful)
            case 0xBC371EE0u:  // NvAPI_DRS_EnumProfiles (stateful)
            case 0xAE3039DAu:  // NvAPI_DRS_EnumSettings (stateful)
                return true;
            default:
                return false;
        }
    }

    void DrsPoolCore::Reset(bool active, bool pinnedNvapi) noexcept
    {
        sync::SrwExclusiveGuard guard(m_lock);
        m_active.store(active, std::memory_order_release);
        m_pinnedNvapi = pinnedNvapi;
        m_nativeActive.clear();
        m_idleLoaded.clear();
        m_checkedOutFromPool.clear();
        m_creates = 0;
        m_createReuses = 0;
        m_createFallbacks = 0;
        m_loads = 0;
        m_loadHits = 0;
        m_realLoads = 0;
        m_realLoadNs = 0;
        m_destroys = 0;
        m_destroyDeferred = 0;
        m_mutations = 0;
    }

    bool DrsPoolCore::DestroyBatchAndMaybeUnload(const std::vector<void*>& sessionsToDestroy, bool doUnload)
    {
        bool destroyedAny = false;
        const NvapiDrsDestroyFn destroyFn = m_origDestroy.load(std::memory_order_acquire);
        if (destroyFn) {
            for (void* h : sessionsToDestroy) {
                if (h && destroyFn(h) == 0) {
                    destroyedAny = true;
                }
            }
        }
        if (doUnload) {
            if (const NvapiUnloadFn unloadFn = m_origUnload.load(std::memory_order_acquire)) {
                unloadFn();
            }
        }
        return destroyedAny;
    }

    int DrsPoolCore::CreateSession(void** phSession)
    {
        const NvapiDrsCreateFn origCreate = m_origCreate.load(std::memory_order_acquire);
        if (!phSession || !origCreate) {
            return origCreate ? origCreate(phSession) : -1;
        }

        try {
            sync::SrwExclusiveGuard guard(m_lock);
            ++m_creates;
            if (m_active.load(std::memory_order_acquire) && !m_idleLoaded.empty()) {
                void* reused = m_idleLoaded.back();
                m_idleLoaded.pop_back();
                m_checkedOutFromPool[reused] = false;
                *phSession = reused;
                ++m_createReuses;
                return 0;
            }
            ++m_createFallbacks;
        } catch (...) {
            // Fall through to native CreateSession on allocation failure.
        }

        const int rc = origCreate(phSession);
        if (rc == 0 && *phSession && m_active.load(std::memory_order_acquire)) {
            try {
                sync::SrwExclusiveGuard guard(m_lock);
                if (m_active.load(std::memory_order_acquire) && m_nativeActive.size() < kMaxTrackedNative) {
                    m_nativeActive[*phSession] = false;
                }
            } catch (...) {
            }
        }
        return rc;
    }

    int DrsPoolCore::LoadSettings(void* hSession)
    {
        const NvapiDrsLoadFn origLoad = m_origLoad.load(std::memory_order_acquire);
        if (!origLoad) return -1;

        {
            sync::SrwExclusiveGuard guard(m_lock);
            ++m_loads;
            if (hSession && m_active.load(std::memory_order_acquire)) {
                auto it = m_checkedOutFromPool.find(hSession);
                if (it != m_checkedOutFromPool.end() && !it->second) {
                    // First LoadSettings on a pooled, already-loaded handle: instant hit.
                    // Any explicit second LoadSettings by the same holder falls through to real load.
                    it->second = true;
                    ++m_loadHits;
                    return 0;
                }
            }
        }

        const std::uint64_t t0 = timing::NowNs();
        const int rc = origLoad(hSession);
        const std::uint64_t dt = timing::NowNs() - t0;

        {
            sync::SrwExclusiveGuard guard(m_lock);
            ++m_realLoads;
            m_realLoadNs += dt;
            if (rc == 0 && hSession) {
                auto it = m_nativeActive.find(hSession);
                if (it != m_nativeActive.end()) {
                    it->second = true;
                }
            }
        }
        return rc;
    }

    int DrsPoolCore::DestroySession(void* hSession)
    {
        const NvapiDrsDestroyFn origDestroy = m_origDestroy.load(std::memory_order_acquire);
        if (!origDestroy) return -1;

        bool doUnload = false;
        if (hSession) {
            try {
                sync::SrwExclusiveGuard guard(m_lock);
                ++m_destroys;
                const bool active = m_active.load(std::memory_order_acquire);

                // Case 1: Handle checked out from our pool.
                auto pit = m_checkedOutFromPool.find(hSession);
                if (pit != m_checkedOutFromPool.end()) {
                    m_checkedOutFromPool.erase(pit);
                    if (active && m_idleLoaded.size() < kMaxIdleSessions) {
                        m_idleLoaded.push_back(hSession);
                        ++m_destroyDeferred;
                        return 0;
                    }
                    if (!active && m_idleLoaded.empty() && m_checkedOutFromPool.empty() && m_pinnedNvapi) {
                        m_pinnedNvapi = false;
                        doUnload = true;
                    }
                } else {
                    // Case 2: Fresh native handle created while active.
                    auto nit = m_nativeActive.find(hSession);
                    if (nit != m_nativeActive.end()) {
                        const bool loaded = nit->second;
                        m_nativeActive.erase(nit);
                        if (active && loaded && m_idleLoaded.size() < kMaxIdleSessions) {
                            // Park this loaded handle in the freelist for exclusive reuse by future callers!
                            m_idleLoaded.push_back(hSession);
                            ++m_destroyDeferred;
                            return 0;
                        }
                    }
                }
            } catch (...) {
                // Fall through to native destroy if parking fails.
            }
        } else {
            sync::SrwExclusiveGuard guard(m_lock);
            ++m_destroys;
        }

        const int rc = origDestroy(hSession);
        if (doUnload) {
            if (const NvapiUnloadFn unloadFn = m_origUnload.load(std::memory_order_acquire)) {
                unloadFn();
            }
        }
        return rc;
    }

    void DrsPoolCore::OnMutatingApiQueried(std::uint32_t /*id*/)
    {
        std::vector<void*> toDestroy;
        bool doUnload = false;
        {
            sync::SrwExclusiveGuard guard(m_lock);
            ++m_mutations;
            m_active.store(false, std::memory_order_release);
            toDestroy.swap(m_idleLoaded);
            m_nativeActive.clear();
            if (m_checkedOutFromPool.empty() && m_pinnedNvapi) {
                m_pinnedNvapi = false;
                doUnload = true;
            }
        }
        DestroyBatchAndMaybeUnload(toDestroy, doUnload);
    }

    bool DrsPoolCore::Teardown()
    {
        std::vector<void*> toDestroy;
        bool doUnload = false;
        {
            sync::SrwExclusiveGuard guard(m_lock);
            m_active.store(false, std::memory_order_release);
            toDestroy.swap(m_idleLoaded);
            m_nativeActive.clear();
            if (m_checkedOutFromPool.empty() && m_pinnedNvapi) {
                m_pinnedNvapi = false;
                doUnload = true;
            }
        }
        return DestroyBatchAndMaybeUnload(toDestroy, doUnload);
    }

    StatsSnapshot DrsPoolCore::GetStats() noexcept
    {
        StatsSnapshot s{};
        sync::SrwSharedGuard guard(m_lock);
        s.creates = m_creates;
        s.createReuses = m_createReuses;
        s.createFallbacks = m_createFallbacks;
        s.loads = m_loads;
        s.loadHits = m_loadHits;
        s.realLoads = m_realLoads;
        s.realLoadNs = m_realLoadNs;
        s.destroys = m_destroys;
        s.destroyDeferred = m_destroyDeferred;
        s.mutations = m_mutations;
        s.openRefs = m_checkedOutFromPool.size();
        s.pooledIdle = m_idleLoaded.size();
        s.active = m_active.load(std::memory_order_acquire);
        s.hasSharedSession = !m_idleLoaded.empty() || !m_checkedOutFromPool.empty();
        s.pinnedNvapi = m_pinnedNvapi;
        return s;
    }
}  // namespace asyncshader::nvapi_drs
