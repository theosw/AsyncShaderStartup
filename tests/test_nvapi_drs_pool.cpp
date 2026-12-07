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
        CHECK(before.creates == 29 && before.createReuses == 28 && before.createFallbacks == 0);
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

    // Reproduces the exact LoreRim 5.0.4.3 startup call pattern:
    // 6 concurrent long-lived read-only holders (TrueHUD/TRP + Streamline/NGX) stay open past
    // kDataLoaded alongside 26 short-lived create -> load -> destroy calls (32 creates, 29 loads,
    // 26 destroys). Shared ref-counted pooling collapses all 29 loads into 1 real load!
    void TestLoreRimMultiConcurrentHolders()
    {
        ResetMocks();
        asyncshader::nvapi_drs::DrsPoolCore pool;
        BindMocks(pool, true, true);

        std::vector<void*> longLived;
        for (int i = 0; i < 6; ++i) {
            void* h = nullptr;
            CHECK(pool.CreateSession(&h) == 0 && h != nullptr);
            if (i < 3) {
                CHECK(pool.LoadSettings(h) == 0);
            }
            longLived.push_back(h);
        }

        for (int i = 0; i < 26; ++i) {
            void* h = nullptr;
            CHECK(pool.CreateSession(&h) == 0 && h == longLived[0]);
            CHECK(pool.LoadSettings(h) == 0);
            CHECK(pool.DestroySession(h) == 0);
        }

        const auto st = pool.GetStats();
        CHECK(st.creates == 32 && st.createReuses == 31 && st.createFallbacks == 0);
        CHECK(st.loads == 29 && st.loadHits == 28 && st.realLoads == 1);
        CHECK(st.destroys == 26 && st.destroyDeferred == 26 && st.openRefs == 6);
        CHECK(g_realCreates.load() == 1 && g_realLoads.load() == 1 && g_realDestroys.load() == 0);

        // Teardown at kDataLoaded retains the shared session while 6 refs remain open
        CHECK(!pool.Teardown());
        CHECK(g_realDestroys.load() == 0);
        CHECK(g_realUnloads.load() == 0);
        CHECK(pool.GetStats().openRefs == 6);

        // New post-teardown sessions get private native handles
        void* postH = nullptr;
        CHECK(pool.CreateSession(&postH) == 0 && postH != nullptr && postH != longLived[0]);
        CHECK(pool.LoadSettings(postH) == 0);
        CHECK(pool.DestroySession(postH) == 0);
        CHECK(g_realCreates.load() == 2 && g_realLoads.load() == 2 && g_realDestroys.load() == 1);

        // First 5 long-lived releases defer destruction; 6th destroys the shared session + unloads NVAPI
        for (int i = 0; i < 5; ++i) {
            CHECK(pool.DestroySession(longLived[i]) == 0);
            CHECK(g_realDestroys.load() == 1);
            CHECK(g_realUnloads.load() == 0);
        }
        CHECK(pool.DestroySession(longLived[5]) == 0);
        CHECK(g_realDestroys.load() == 2);
        CHECK(g_realUnloads.load() == 1);
        CHECK(pool.GetStats().openRefs == 0);
        CHECK(!pool.GetStats().hasSharedSession);
    }

    void TestConcurrentLoadDeduplication()
    {
        ResetMocks(25);
        asyncshader::nvapi_drs::DrsPoolCore pool;
        BindMocks(pool, true, true);

        // Adopt the shared session before loading, then hammer LoadSettings concurrently from 8 threads.
        void* seed = nullptr;
        CHECK(pool.CreateSession(&seed) == 0 && seed != nullptr);

        std::vector<std::thread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&]() {
                for (int i = 0; i < 5; ++i) {
                    void* h = nullptr;
                    CHECK(pool.CreateSession(&h) == 0 && h == seed);
                    CHECK(pool.LoadSettings(h) == 0);
                    CHECK(pool.DestroySession(h) == 0);
                }
            });
        }
        for (auto& th : threads) th.join();

        // All 40 concurrent loads deduplicated into exactly 1 real LoadSettings call!
        CHECK(g_realCreates.load() == 1);
        CHECK(g_realLoads.load() == 1);
        CHECK(g_realDestroys.load() == 0);

        CHECK(pool.DestroySession(seed) == 0);
        const auto s = pool.GetStats();
        CHECK(s.openRefs == 0);
        CHECK(s.loads == 40 && s.loadHits == 39 && s.realLoads == 1);

        CHECK(pool.Teardown());
        CHECK(g_realDestroys.load() == 1);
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

        // Case A: Mutating API queried while openRefs == 0 -> immediate bailout + free!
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

        // Case B: Mutating API queried while openRefs > 0 -> disables pooling immediately,
        // gives new mutating caller a private native handle, and destroys shared session on last release.
        ResetMocks();
        BindMocks(pool, true, true);
        void* sharedH = nullptr;
        CHECK(pool.CreateSession(&sharedH) == 0 && sharedH != nullptr);
        CHECK(pool.LoadSettings(sharedH) == 0);

        pool.OnMutatingApiQueried(0x577DD202u);
        CHECK(g_realDestroys.load() == 0);
        CHECK(g_realUnloads.load() == 0);

        void* writerH = nullptr;
        CHECK(pool.CreateSession(&writerH) == 0 && writerH != nullptr && writerH != sharedH);
        CHECK(pool.LoadSettings(writerH) == 0);
        CHECK(pool.DestroySession(writerH) == 0);
        CHECK(g_realDestroys.load() == 1 && g_realUnloads.load() == 0);

        CHECK(pool.DestroySession(sharedH) == 0);
        CHECK(g_realDestroys.load() == 2 && g_realUnloads.load() == 1);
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

        // Exercise live nvapi_QueryInterface through our installed detour (including overlapping refs)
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
                void* held = nullptr;
                CHECK(createFn(&held) == 0 && held != nullptr);
                CHECK(loadFn(held) == 0);
                for (int i = 0; i < 3; ++i) {
                    void* sess = nullptr;
                    CHECK(createFn(&sess) == 0 && sess == held);
                    CHECK(loadFn(sess) == 0);
                    CHECK(destroyFn(sess) == 0);
                }
                CHECK(destroyFn(held) == 0);
                const auto st = asyncshader::nvapi_drs::GetStats();
                CHECK(st.creates == 4 && st.createReuses == 3 && st.loadHits == 3 && st.realLoads == 1);
                CHECK(st.openRefs == 0);
            }
        }
        asyncshader::nvapi_drs::OnDataLoaded();
    }
}  // namespace

int main()
{
    TestSequentialReuse();
    TestLoreRimMultiConcurrentHolders();
    TestConcurrentLoadDeduplication();
    TestMutatingAndStatefulBailout();
    TestIdleTeardownUnloadsPinnedNvapi();
    TestLiveNvapiSmokeIfPresent();

    if (g_failures == 0) {
        std::printf("PASS: test_nvapi_drs_pool\n");
        return 0;
    }
    std::fprintf(stderr, "FAILED: %d failure(s)\n", g_failures);
    return 1;
}
