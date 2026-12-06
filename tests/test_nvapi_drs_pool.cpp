#include "nvapi_drs_pool/drs_pool_core.h"
#include "nvapi_drs_pool/nvapi_drs_pool.h"

#include <atomic>
#include <cstdio>
#include <thread>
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

    std::atomic<std::uintptr_t> g_nextHandle{ 0x1000 };
    std::atomic<int> g_realCreates{ 0 };
    std::atomic<int> g_realLoads{ 0 };
    std::atomic<int> g_realDestroys{ 0 };
    std::atomic<int> g_realUnloads{ 0 };
    std::atomic<int> g_loadDelayMs{ 0 };

    void ResetMocks(int loadDelayMs = 0)
    {
        g_nextHandle.store(0x1000);
        g_realCreates.store(0);
        g_realLoads.store(0);
        g_realDestroys.store(0);
        g_realUnloads.store(0);
        g_loadDelayMs.store(loadDelayMs);
    }

    int MockCreate(void** phSession)
    {
        if (!phSession) return -1;
        g_realCreates.fetch_add(1, std::memory_order_relaxed);
        *phSession = reinterpret_cast<void*>(g_nextHandle.fetch_add(0x10, std::memory_order_relaxed));
        return 0;
    }

    int MockLoad(void* hSession)
    {
        if (!hSession) return -1;
        const int ms = g_loadDelayMs.load(std::memory_order_relaxed);
        if (ms > 0) Sleep(static_cast<DWORD>(ms));
        g_realLoads.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    int MockDestroy(void* hSession)
    {
        if (!hSession) return -1;
        g_realDestroys.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    int MockUnload()
    {
        g_realUnloads.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    void BindMocks(asyncshader::nvapi_drs::DrsPoolCore& pool, bool active, bool pinned)
    {
        pool.SetOrigCreateSession(&MockCreate);
        pool.SetOrigLoadSettings(&MockLoad);
        pool.SetOrigDestroySession(&MockDestroy);
        pool.SetOrigUnload(&MockUnload);
        pool.Reset(active, pinned);
    }

    void TestSequentialReuse()
    {
        ResetMocks();
        asyncshader::nvapi_drs::DrsPoolCore pool;
        BindMocks(pool, true, true);

        void* firstHandle = nullptr;
        for (int i = 0; i < 29; ++i) {
            void* h = nullptr;
            CHECK(pool.CreateSession(&h) == 0 && h != nullptr);
            if (i == 0) firstHandle = h;
            CHECK(h == firstHandle);
            CHECK(pool.LoadSettings(h) == 0);
            CHECK(pool.DestroySession(h) == 0);
        }

        CHECK(g_realCreates.load() == 1);
        CHECK(g_realLoads.load() == 1);
        CHECK(g_realDestroys.load() == 0);
        CHECK(g_realUnloads.load() == 0);

        const auto before = pool.GetStats();
        CHECK(before.creates == 29 && before.createReuses == 28 && before.createFallbacks == 1);
        CHECK(before.loads == 29 && before.loadHits == 28 && before.realLoads == 1);
        CHECK(before.destroys == 29 && before.destroyDeferred == 29 && before.openRefs == 0);

        CHECK(pool.Teardown());
        CHECK(g_realDestroys.load() == 1);
        CHECK(g_realUnloads.load() == 1);

        // Post-teardown calls fall back to real NVAPI
        void* postH = nullptr;
        CHECK(pool.CreateSession(&postH) == 0 && postH != nullptr && postH != firstHandle);
        CHECK(pool.LoadSettings(postH) == 0);
        CHECK(pool.DestroySession(postH) == 0);
        CHECK(g_realCreates.load() == 2);
        CHECK(g_realLoads.load() == 2);
        CHECK(g_realDestroys.load() == 2);
    }

    void TestConcurrentCallers()
    {
        ResetMocks(15);
        asyncshader::nvapi_drs::DrsPoolCore pool;
        BindMocks(pool, true, true);

        // Seed and load the shared session once, then release so it sits idle in the pool.
        void* seed = nullptr;
        CHECK(pool.CreateSession(&seed) == 0);
        CHECK(pool.LoadSettings(seed) == 0);
        CHECK(pool.DestroySession(seed) == 0);
        CHECK(g_realCreates.load() == 1 && g_realLoads.load() == 1 && g_realDestroys.load() == 0);

        // Hammer concurrently from 8 threads: single-holder-at-a-time means concurrent overlapping
        // callers get private native sessions (zero concurrent sharing of one DRS handle!), while
        // non-overlapping callers reuse seed cleanly.
        std::atomic<int> activeHoldersOfSeed{ 0 };
        std::atomic<int> maxConcurrentOnSeed{ 0 };
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&]() {
                for (int i = 0; i < 10; ++i) {
                    void* h = nullptr;
                    CHECK(pool.CreateSession(&h) == 0 && h != nullptr);
                    if (h == seed) {
                        const int cur = activeHoldersOfSeed.fetch_add(1, std::memory_order_acq_rel) + 1;
                        int prevMax = maxConcurrentOnSeed.load(std::memory_order_relaxed);
                        while (cur > prevMax && !maxConcurrentOnSeed.compare_exchange_weak(prevMax, cur)) {}
                    }
                    CHECK(pool.LoadSettings(h) == 0);
                    if (h == seed) {
                        activeHoldersOfSeed.fetch_sub(1, std::memory_order_acq_rel);
                    }
                    CHECK(pool.DestroySession(h) == 0);
                }
            });
        }
        for (auto& th : threads) th.join();

        CHECK(maxConcurrentOnSeed.load() <= 1);  // Never shared concurrently!
        const auto s = pool.GetStats();
        CHECK(s.openRefs == 0);

        CHECK(pool.Teardown());
        CHECK(g_realDestroys.load() == g_realCreates.load());
        CHECK(g_realUnloads.load() == 1);
    }

    void TestMutatingAndStatefulBailout()
    {
        CHECK(asyncshader::nvapi_drs::IsMutatingOrStatefulDrsId(0xFCBC7E14u));  // SaveSettings
        CHECK(asyncshader::nvapi_drs::IsMutatingOrStatefulDrsId(0x577DD202u));  // SetSetting
        CHECK(asyncshader::nvapi_drs::IsMutatingOrStatefulDrsId(0x1C89C5DFu));  // SetCurrentGlobalProfile
        CHECK(asyncshader::nvapi_drs::IsMutatingOrStatefulDrsId(0x7FA2173Au));  // EnumApplications
        CHECK(asyncshader::nvapi_drs::IsMutatingOrStatefulDrsId(0xBC371EE0u));  // EnumProfiles
        CHECK(asyncshader::nvapi_drs::IsMutatingOrStatefulDrsId(0xAE3039DAu));  // EnumSettings
        CHECK(!asyncshader::nvapi_drs::IsMutatingOrStatefulDrsId(asyncshader::nvapi_drs::kNvapiDrsCreateSession));
        CHECK(!asyncshader::nvapi_drs::IsMutatingOrStatefulDrsId(asyncshader::nvapi_drs::kNvapiDrsLoadSettings));
        CHECK(!asyncshader::nvapi_drs::IsMutatingOrStatefulDrsId(asyncshader::nvapi_drs::kNvapiDrsDestroySession));
        CHECK(!asyncshader::nvapi_drs::IsMutatingOrStatefulDrsId(0x73BF8338u));  // GetSetting (read-only)

        ResetMocks();
        asyncshader::nvapi_drs::DrsPoolCore pool;
        BindMocks(pool, true, true);

        for (int i = 0; i < 5; ++i) {
            void* h = nullptr;
            CHECK(pool.CreateSession(&h) == 0);
            CHECK(pool.LoadSettings(h) == 0);
            CHECK(pool.DestroySession(h) == 0);
        }
        CHECK(g_realCreates.load() == 1 && g_realDestroys.load() == 0);

        // Mutating API queried while openRefs == 0 -> immediate bailout + free!
        pool.OnMutatingApiQueried(0x577DD202u);
        CHECK(g_realDestroys.load() == 1);
        CHECK(g_realUnloads.load() == 1);
        const auto s = pool.GetStats();
        CHECK(!s.active && !s.hasSharedSession && s.mutations == 1);

        // Subsequent session is unpooled
        void* h2 = nullptr;
        CHECK(pool.CreateSession(&h2) == 0);
        CHECK(pool.LoadSettings(h2) == 0);
        CHECK(pool.DestroySession(h2) == 0);
        CHECK(g_realCreates.load() == 2 && g_realLoads.load() == 2 && g_realDestroys.load() == 2);
        CHECK(g_realUnloads.load() == 1);  // no double unload
    }

    // Regression test reproducing the exact LoreRim / Nolvus startup call pattern:
    // Caller #1 opens and loads a session and keeps it open past kDataLoaded (never destroys it),
    // followed by 28 sequential short-lived create -> load -> destroy callers (Streamline/_nvngx).
    // With a freelist of released loaded sessions, Caller #1 must NEVER starve the pool!
    void TestLongLivedHolderDoesNotStarvePool()
    {
        ResetMocks();
        asyncshader::nvapi_drs::DrsPoolCore pool;
        BindMocks(pool, true, true);

        // Long-lived Caller #1 (kept open past Teardown / kDataLoaded!)
        void* longLived = nullptr;
        CHECK(pool.CreateSession(&longLived) == 0 && longLived != nullptr);
        CHECK(pool.LoadSettings(longLived) == 0);

        // 28 sequential short-lived callers
        void* pooledHandle = nullptr;
        for (int i = 0; i < 28; ++i) {
            void* h = nullptr;
            CHECK(pool.CreateSession(&h) == 0 && h != nullptr);
            CHECK(h != longLived);  // Zero concurrent sharing with long-lived holder!
            if (i == 0) pooledHandle = h;
            CHECK(h == pooledHandle);  // All 27 subsequent callers reuse the parked loaded session!
            CHECK(pool.LoadSettings(h) == 0);
            CHECK(pool.DestroySession(h) == 0);
        }

        const auto st = pool.GetStats();
        CHECK(st.creates == 29);
        CHECK(st.createReuses == 27);
        CHECK(st.loads == 29);
        CHECK(st.loadHits == 27);   // >= 27 cache hits!
        CHECK(st.realLoads == 2);   // 1 for longLived + 1 for first short-lived caller
        CHECK(st.openRefs == 0);    // Pooled handle is parked idle, not checked out!
        CHECK(g_realCreates.load() == 2);
        CHECK(g_realLoads.load() == 2);
        CHECK(g_realDestroys.load() == 0);

        // Teardown at kDataLoaded destroys the parked pooled handle and releases NvAPI_Unload immediately!
        CHECK(pool.Teardown());
        CHECK(g_realDestroys.load() == 1);  // pooledHandle destroyed
        CHECK(g_realUnloads.load() == 1);   // pinned NVAPI ref released cleanly at kDataLoaded!

        // Long-lived caller destroys its own native session much later -> native destroy, no double unload
        CHECK(pool.DestroySession(longLived) == 0);
        CHECK(g_realDestroys.load() == 2);
        CHECK(g_realUnloads.load() == 1);
    }

    void TestOpenRefSurvivesTeardown()
    {
        ResetMocks();
        asyncshader::nvapi_drs::DrsPoolCore pool;
        BindMocks(pool, true, true);

        // Seed 1 loaded handle into the freelist
        void* seed = nullptr;
        CHECK(pool.CreateSession(&seed) == 0);
        CHECK(pool.LoadSettings(seed) == 0);
        CHECK(pool.DestroySession(seed) == 0);
        CHECK(g_realDestroys.load() == 0);

        // Caller A checks out the pooled handle; concurrent Caller B gets a private native session
        void* h1 = nullptr;
        void* h2 = nullptr;
        CHECK(pool.CreateSession(&h1) == 0 && h1 == seed);
        CHECK(pool.LoadSettings(h1) == 0);  // cache hit!
        CHECK(pool.CreateSession(&h2) == 0 && h2 != nullptr && h2 != h1);
        CHECK(pool.DestroySession(h2) == 0);  // unloaded native h2 destroyed immediately
        CHECK(g_realDestroys.load() == 1);

        // Teardown while pooled h1 is still checked out must NOT destroy h1 or unload yet
        CHECK(!pool.Teardown());
        CHECK(g_realDestroys.load() == 1);
        CHECK(g_realUnloads.load() == 0);
        CHECK(pool.GetStats().openRefs == 1);

        // Releasing h1 now triggers the deferred real DestroySession + Unload
        CHECK(pool.DestroySession(h1) == 0);
        CHECK(g_realDestroys.load() == 2);
        CHECK(g_realUnloads.load() == 1);
        CHECK(pool.GetStats().openRefs == 0);
    }

    void TestIdleTeardownUnloadsPinnedNvapi()
    {
        ResetMocks();
        asyncshader::nvapi_drs::DrsPoolCore pool;
        BindMocks(pool, true, true);

        CHECK(!pool.Teardown());
        CHECK(g_realDestroys.load() == 0);
        CHECK(g_realUnloads.load() == 1);  // Must release pinned NvAPI_Initialize ref!
    }

    void TestLiveNvapiSmokeIfPresent()
    {
        HMODULE h = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!h) {
            std::printf("INFO: System32 nvapi64.dll absent on host; skipping live NVAPI smoke test\n");
            return;
        }
        bool hasActiveNvidiaGpu = false;
        auto probeQi = reinterpret_cast<asyncshader::nvapi_drs::NvapiQueryInterfaceFn>(
            GetProcAddress(h, "nvapi_QueryInterface"));
        if (probeQi) {
            auto initFn = reinterpret_cast<asyncshader::nvapi_drs::NvapiInitFn>(
                probeQi(asyncshader::nvapi_drs::kNvapiInitialize));
            auto unloadFn = reinterpret_cast<asyncshader::nvapi_drs::NvapiUnloadFn>(
                probeQi(asyncshader::nvapi_drs::kNvapiUnload));
            if (initFn && unloadFn && initFn() == 0) {
                hasActiveNvidiaGpu = true;
                unloadFn();
            }
        }
        FreeLibrary(h);

        asyncshader::nvapi_drs::Config cfg{};
        cfg.enabled = true;
        const bool ok = asyncshader::nvapi_drs::Install(cfg);
        if (!hasActiveNvidiaGpu) {
            CHECK(!ok);
            std::printf("INFO: live NvapiDrsPool cleanly skipped (no active NVIDIA GPU)\n");
            return;
        }
        // When an active NVIDIA GPU is confirmed, Install() MUST succeed (catches detour regressions!).
        CHECK(ok);
        if (!ok) return;

        // Exercise live nvapi_QueryInterface through our installed detour
        HMODULE hLive = GetModuleHandleW(L"nvapi64.dll");
        CHECK(hLive != nullptr);
        auto qi = reinterpret_cast<asyncshader::nvapi_drs::NvapiQueryInterfaceFn>(
            GetProcAddress(hLive, "nvapi_QueryInterface"));
        CHECK(qi != nullptr);
        if (qi) {
            auto createFn = reinterpret_cast<asyncshader::nvapi_drs::NvapiDrsCreateFn>(
                qi(asyncshader::nvapi_drs::kNvapiDrsCreateSession));
            auto loadFn = reinterpret_cast<asyncshader::nvapi_drs::NvapiDrsLoadFn>(
                qi(asyncshader::nvapi_drs::kNvapiDrsLoadSettings));
            auto destroyFn = reinterpret_cast<asyncshader::nvapi_drs::NvapiDrsDestroyFn>(
                qi(asyncshader::nvapi_drs::kNvapiDrsDestroySession));
            CHECK(createFn && loadFn && destroyFn);
            if (createFn && loadFn && destroyFn) {
                for (int i = 0; i < 4; ++i) {
                    void* sess = nullptr;
                    CHECK(createFn(&sess) == 0 && sess != nullptr);
                    CHECK(loadFn(sess) == 0);
                    CHECK(destroyFn(sess) == 0);
                }
                const auto st = asyncshader::nvapi_drs::GetStats();
                CHECK(st.creates == 4 && st.createReuses == 3 && st.loadHits == 3 && st.realLoads == 1);
            }
        }
        asyncshader::nvapi_drs::OnDataLoaded();
    }
}  // namespace

int main()
{
    TestSequentialReuse();
    TestLongLivedHolderDoesNotStarvePool();
    TestConcurrentCallers();
    TestMutatingAndStatefulBailout();
    TestOpenRefSurvivesTeardown();
    TestIdleTeardownUnloadsPinnedNvapi();
    TestLiveNvapiSmokeIfPresent();

    if (g_failures == 0) {
        std::printf("PASS: test_nvapi_drs_pool\n");
        return 0;
    }
    std::fprintf(stderr, "FAILED: %d failure(s)\n", g_failures);
    return 1;
}
