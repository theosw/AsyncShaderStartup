#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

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
        bool active = false;
        bool hasSharedSession = false;
        bool pinnedNvapi = false;
    };

    // Shared, ref-counted read-only NvDRSSessionHandle pool for startup.
    //
    // Streamline (sl.interposer, sl.common), _nvngx.dll, and render plugins open ~29 read-only
    // DRS sessions during startup (often holding multiple concurrent read-only handles open at
    // once), each re-parsing the ~2 MB nvdrsdb0.bin database (~0.19 s each).
    //
    // While active (kPostPostLoad -> kDataLoaded):
    // - The first CreateSession adopts one native NvDRSSessionHandle; subsequent CreateSession
    //   calls bump its refcount and return the shared read-only handle.
    // - LoadSettings deduplicates concurrent loads via CONDITION_VARIABLE and returns instant
    //   cache hits once loaded.
    // - DestroySession decrements the refcount and defers real destruction while active or
    //   while openRefs > 0.
    // - Any mutating or stateful Enum* DRS query disables pooling immediately so subsequent
    //   CreateSession calls receive private native handles.
    // - Teardown() at kDataLoaded disables pooling and destroys the shared handle + releases
    //   our pinned NvAPI_Initialize ref immediately if openRefs == 0, or automatically when the
    //   last open holder calls DestroySession.
    class DrsPoolCore
    {
    public:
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
        bool DestroyAndMaybeUnload(void* sessionToDestroy, bool doUnload);

        std::atomic<NvapiDrsCreateFn> m_origCreate{ nullptr };
        std::atomic<NvapiDrsLoadFn> m_origLoad{ nullptr };
        std::atomic<NvapiDrsDestroyFn> m_origDestroy{ nullptr };
        std::atomic<NvapiUnloadFn> m_origUnload{ nullptr };

        SRWLOCK m_lock = SRWLOCK_INIT;
        CONDITION_VARIABLE m_loadCv = CONDITION_VARIABLE_INIT;
        std::atomic<bool> m_active{ false };
        void* m_sharedSession = nullptr;
        bool m_sharedLoaded = false;
        bool m_sharedLoading = false;
        std::uint64_t m_sharedRefs = 0;
        bool m_pinnedNvapi = false;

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
