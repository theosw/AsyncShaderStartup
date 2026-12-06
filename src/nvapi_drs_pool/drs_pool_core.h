#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace asyncshader::nvapi_drs
{
    inline constexpr std::uint32_t kNvapiInitialize = 0x0150E828u;
    inline constexpr std::uint32_t kNvapiUnload = 0xD22BDD7Eu;
    inline constexpr std::uint32_t kNvapiDrsCreateSession = 0x0694D52Eu;
    inline constexpr std::uint32_t kNvapiDrsDestroySession = 0xDAD9CFF8u;
    inline constexpr std::uint32_t kNvapiDrsLoadSettings = 0x375DBD6Bu;

    using NvapiQueryInterfaceFn = void* (*)(std::uint32_t id);
    using NvapiInitFn = int (*)();
    using NvapiUnloadFn = int (*)();
    using NvapiDrsCreateFn = int (*)(void** phSession);
    using NvapiDrsLoadFn = int (*)(void* hSession);
    using NvapiDrsDestroyFn = int (*)(void* hSession);

    bool IsMutatingOrStatefulDrsId(std::uint32_t id) noexcept;

    struct StatsSnapshot
    {
        std::uint64_t creates = 0;
        std::uint64_t createReuses = 0;
        std::uint64_t createFallbacks = 0;
        std::uint64_t loads = 0;
        std::uint64_t loadHits = 0;
        std::uint64_t realLoads = 0;
        std::uint64_t realLoadNs = 0;
        std::uint64_t destroys = 0;
        std::uint64_t destroyDeferred = 0;
        std::uint64_t mutations = 0;
        std::uint64_t openRefs = 0;
        std::size_t pooledIdle = 0;
        bool active = false;
        bool hasSharedSession = false;
        bool pinnedNvapi = false;
    };

    // Bounded freelist of exclusively-held, already-loaded read-only NvDRSSessionHandles.
    //
    // Why a freelist instead of a single slot:
    // - Long-lived callers (e.g. Streamline interposer holding a session past kDataLoaded) keep
    //   their own native session without starving subsequent short-lived callers.
    // - Short-lived sequential create -> load -> query -> destroy callers park their loaded
    //   handle in the idle freelist on DestroySession and reuse it on the next CreateSession +
    //   LoadSettings with zero concurrent sharing of one DRS handle across threads or callers.
    // - Up to kMaxIdleSessions (4) handles can be parked so even overlapping short-lived callers
    //   stay isolated on exclusive handles.
    class DrsPoolCore
    {
    public:
        static constexpr std::size_t kMaxIdleSessions = 4;
        static constexpr std::size_t kMaxTrackedNative = 128;

        DrsPoolCore() = default;

        void Reset(bool active, bool pinnedNvapi) noexcept;

        void SetOrigCreateSession(NvapiDrsCreateFn fn) noexcept
        {
            m_origCreate.store(fn, std::memory_order_release);
        }
        void SetOrigLoadSettings(NvapiDrsLoadFn fn) noexcept
        {
            m_origLoad.store(fn, std::memory_order_release);
        }
        void SetOrigDestroySession(NvapiDrsDestroyFn fn) noexcept
        {
            m_origDestroy.store(fn, std::memory_order_release);
        }
        void SetOrigUnload(NvapiUnloadFn fn) noexcept
        {
            m_origUnload.store(fn, std::memory_order_release);
        }

        int CreateSession(void** phSession);
        int LoadSettings(void* hSession);
        int DestroySession(void* hSession);

        void OnMutatingApiQueried(std::uint32_t id);
        bool Teardown();

        StatsSnapshot GetStats() noexcept;

    private:
        bool DestroyBatchAndMaybeUnload(const std::vector<void*>& sessionsToDestroy, bool doUnload);

        std::atomic<NvapiDrsCreateFn> m_origCreate{ nullptr };
        std::atomic<NvapiDrsLoadFn> m_origLoad{ nullptr };
        std::atomic<NvapiDrsDestroyFn> m_origDestroy{ nullptr };
        std::atomic<NvapiUnloadFn> m_origUnload{ nullptr };

        SRWLOCK m_lock = SRWLOCK_INIT;
        std::atomic<bool> m_active{ false };
        bool m_pinnedNvapi = false;

        // Fresh native sessions created while active: handle -> has completed LoadSettings(rc==0).
        // Caller owns these natively unless adopted into m_idleLoaded on DestroySession.
        std::unordered_map<void*, bool> m_nativeActive;
        // Idle, already-loaded handles owned by our pool and ready for exclusive checkout.
        std::vector<void*> m_idleLoaded;
        // Pool-owned handles currently checked out to a single exclusive caller: handle -> loadHitServed.
        std::unordered_map<void*, bool> m_checkedOutFromPool;

        std::uint64_t m_creates = 0;
        std::uint64_t m_createReuses = 0;
        std::uint64_t m_createFallbacks = 0;
        std::uint64_t m_loads = 0;
        std::uint64_t m_loadHits = 0;
        std::uint64_t m_realLoads = 0;
        std::uint64_t m_realLoadNs = 0;
        std::uint64_t m_destroys = 0;
        std::uint64_t m_destroyDeferred = 0;
        std::uint64_t m_mutations = 0;
    };
}  // namespace asyncshader::nvapi_drs
