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
        m_sharedSession = nullptr;
        m_sharedLoaded = false;
        m_sharedLoading = false;
        m_sharedRefs = 0;
        m_pinnedNvapi = pinnedNvapi;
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

    bool DrsPoolCore::DestroyAndMaybeUnload(void* sessionToDestroy, bool doUnload)
    {
        bool destroyed = false;
        if (sessionToDestroy) {
            if (const NvapiDrsDestroyFn destroyFn = m_origDestroy.load(std::memory_order_acquire)) {
                destroyed = (destroyFn(sessionToDestroy) == 0);
            }
        }
        if (doUnload) {
            if (const NvapiUnloadFn unloadFn = m_origUnload.load(std::memory_order_acquire)) {
                unloadFn();
            }
        }
        return destroyed;
    }

    int DrsPoolCore::CreateSession(void** phSession)
    {
        const NvapiDrsCreateFn origCreate = m_origCreate.load(std::memory_order_acquire);
        if (!phSession || !origCreate) {
            return origCreate ? origCreate(phSession) : -1;
        }

        bool canAdopt = false;
        {
            sync::SrwExclusiveGuard guard(m_lock);
            ++m_creates;
            if (m_active.load(std::memory_order_acquire) && m_sharedSession) {
                ++m_sharedRefs;
                *phSession = m_sharedSession;
                ++m_createReuses;
                return 0;
            }
            if (m_active.load(std::memory_order_acquire) && !m_sharedSession) {
                canAdopt = true;
            } else {
                ++m_createFallbacks;
            }
        }

        const int rc = origCreate(phSession);
        if (canAdopt && rc == 0 && *phSession) {
            sync::SrwExclusiveGuard guard(m_lock);
            if (m_active.load(std::memory_order_acquire) && !m_sharedSession) {
                m_sharedSession = *phSession;
                m_sharedLoaded = false;
                m_sharedLoading = false;
                m_sharedRefs = 1;
            } else {
                // Another thread adopted first or pooling deactivated mid-call; caller owns this private handle.
                ++m_createFallbacks;
            }
        }
        return rc;
    }

    int DrsPoolCore::LoadSettings(void* hSession)
    {
        const NvapiDrsLoadFn origLoad = m_origLoad.load(std::memory_order_acquire);
        if (!origLoad) return -1;

        bool isShared = false;
        {
            sync::SrwExclusiveGuard guard(m_lock);
            ++m_loads;
            if (hSession && hSession == m_sharedSession) {
                while (m_sharedLoading && hSession == m_sharedSession) {
                    SleepConditionVariableSRW(&m_loadCv, &m_lock, INFINITE, 0);
                }
                if (hSession == m_sharedSession &&
                    m_active.load(std::memory_order_acquire) &&
                    m_sharedLoaded) {
                    ++m_loadHits;
                    return 0;
                }
                if (hSession == m_sharedSession) {
                    m_sharedLoading = true;
                    isShared = true;
                }
            }
        }

        const std::uint64_t t0 = timing::NowNs();
        const int rc = origLoad(hSession);
        const std::uint64_t dt = timing::NowNs() - t0;

        void* cleanupSession = nullptr;
        bool doUnload = false;
        {
            sync::SrwExclusiveGuard guard(m_lock);
            ++m_realLoads;
            m_realLoadNs += dt;
            if (isShared) {
                if (rc == 0 && hSession == m_sharedSession) {
                    m_sharedLoaded = true;
                }
                m_sharedLoading = false;
                WakeAllConditionVariable(&m_loadCv);

                // Defensive cleanup if pooling deactivated while loading and no open refs remain.
                if (!m_active.load(std::memory_order_acquire) &&
                    m_sharedRefs == 0 && hSession == m_sharedSession) {
                    cleanupSession = m_sharedSession;
                    m_sharedSession = nullptr;
                    m_sharedLoaded = false;
                    if (m_pinnedNvapi) {
                        m_pinnedNvapi = false;
                        doUnload = true;
                    }
                }
            }
        }

        if (cleanupSession || doUnload) {
            DestroyAndMaybeUnload(cleanupSession, doUnload);
        }
        return rc;
    }

    int DrsPoolCore::DestroySession(void* hSession)
    {
        const NvapiDrsDestroyFn origDestroy = m_origDestroy.load(std::memory_order_acquire);
        if (!origDestroy) return -1;

        bool doUnload = false;
        {
            sync::SrwExclusiveGuard guard(m_lock);
            ++m_destroys;
            if (hSession && hSession == m_sharedSession) {
                if (m_sharedRefs > 0) --m_sharedRefs;
                if (m_active.load(std::memory_order_acquire) || m_sharedRefs > 0) {
                    ++m_destroyDeferred;
                    return 0;
                }
                while (m_sharedLoading && hSession == m_sharedSession) {
                    SleepConditionVariableSRW(&m_loadCv, &m_lock, INFINITE, 0);
                }
                if (hSession != m_sharedSession) {
                    return 0;
                }
                m_sharedSession = nullptr;
                m_sharedLoaded = false;
                if (m_pinnedNvapi) {
                    m_pinnedNvapi = false;
                    doUnload = true;
                }
            }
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
        void* toDestroy = nullptr;
        bool doUnload = false;
        {
            sync::SrwExclusiveGuard guard(m_lock);
            ++m_mutations;
            m_active.store(false, std::memory_order_release);
            if (m_sharedSession && m_sharedRefs == 0 && !m_sharedLoading) {
                toDestroy = m_sharedSession;
                m_sharedSession = nullptr;
                m_sharedLoaded = false;
                if (m_pinnedNvapi) {
                    m_pinnedNvapi = false;
                    doUnload = true;
                }
            } else if (!m_sharedSession && m_pinnedNvapi) {
                m_pinnedNvapi = false;
                doUnload = true;
            }
        }
        DestroyAndMaybeUnload(toDestroy, doUnload);
    }

    bool DrsPoolCore::Teardown()
    {
        void* toDestroy = nullptr;
        bool doUnload = false;
        {
            sync::SrwExclusiveGuard guard(m_lock);
            m_active.store(false, std::memory_order_release);
            if (m_sharedSession && m_sharedRefs == 0 && !m_sharedLoading) {
                toDestroy = m_sharedSession;
                m_sharedSession = nullptr;
                m_sharedLoaded = false;
                if (m_pinnedNvapi) {
                    m_pinnedNvapi = false;
                    doUnload = true;
                }
            } else if (!m_sharedSession && m_pinnedNvapi) {
                m_pinnedNvapi = false;
                doUnload = true;
            }
        }
        return DestroyAndMaybeUnload(toDestroy, doUnload);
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
        s.openRefs = m_sharedRefs;
        s.active = m_active.load(std::memory_order_acquire);
        s.hasSharedSession = (m_sharedSession != nullptr);
        s.pinnedNvapi = m_pinnedNvapi;
        return s;
    }
}  // namespace asyncshader::nvapi_drs
