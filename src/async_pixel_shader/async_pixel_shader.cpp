#include "async_pixel_shader/async_pixel_shader.h"

#include "common/detour.h"
#include "common/logger.h"
#include "common/pe_utils.h"
#include "common/sync.h"
#include "common/timing.h"

#include <d3d11_3.h>
#include <d3d11_4.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <new>
#include <string>
#include <thread>
#include <vector>

namespace asyncshader::async_ps
{
    namespace
    {
        using D3D11CreateDeviceFn = HRESULT(WINAPI*)(
            IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
            ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
        using D3D11CreateDeviceAndSwapChainFn = HRESULT(WINAPI*)(
            IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
            const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
        using CreatePixelShaderFn = HRESULT(STDMETHODCALLTYPE*)(
            ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
        using PSSetShaderFn = void(STDMETHODCALLTYPE*)(
            ID3D11DeviceContext*, ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT);

        constexpr int kMaxDevVtableSlots = 16;
        constexpr int kMaxApprovedDevices = 16;
        constexpr int kMaxPssCodeSlots = 32;
        static_assert(kMaxPssCodeSlots * detour::kTrampolineSlotBytes <= 4096,
                      "PSSetShader trampoline slots must fit in a single 4 KiB page");
        constexpr std::size_t kMaxBytecodeSize = 16u << 20;

        // Minimal compiled ps_4_0 DXBC (`float4 main() : SV_TARGET { return float4(0,0,0,1); }`).
        // Used once during device attach to observe the real underlying System32 CDevice pointer
        // through COM proxies (e.g. ReShade dxgi.dll) that also intercept ID3D11DeviceChild::GetDevice.
        alignas(4) constexpr std::uint8_t kProbePsDxbc[384] = {
            0x44, 0x58, 0x42, 0x43, 0x6C, 0xB9, 0x13, 0x88, 0x3B, 0x73, 0x06, 0x6B, 0x5E, 0x2F, 0x70, 0x71,
            0x70, 0x98, 0xBC, 0x9B, 0x01, 0x00, 0x00, 0x00, 0x80, 0x01, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00,
            0x34, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x90, 0x00, 0x00, 0x00, 0xC4, 0x00, 0x00, 0x00,
            0x04, 0x01, 0x00, 0x00, 0x52, 0x44, 0x45, 0x46, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1C, 0x00, 0x00, 0x00, 0x00, 0x04, 0xFF, 0xFF,
            0x00, 0x01, 0x00, 0x00, 0x1C, 0x00, 0x00, 0x00, 0x4D, 0x69, 0x63, 0x72, 0x6F, 0x73, 0x6F, 0x66,
            0x74, 0x20, 0x28, 0x52, 0x29, 0x20, 0x48, 0x4C, 0x53, 0x4C, 0x20, 0x53, 0x68, 0x61, 0x64, 0x65,
            0x72, 0x20, 0x43, 0x6F, 0x6D, 0x70, 0x69, 0x6C, 0x65, 0x72, 0x20, 0x31, 0x30, 0x2E, 0x31, 0x00,
            0x49, 0x53, 0x47, 0x4E, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00,
            0x4F, 0x53, 0x47, 0x4E, 0x2C, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00,
            0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x0F, 0x00, 0x00, 0x00, 0x53, 0x56, 0x5F, 0x54, 0x41, 0x52, 0x47, 0x45,
            0x54, 0x00, 0xAB, 0xAB, 0x53, 0x48, 0x44, 0x52, 0x38, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00,
            0x0E, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00, 0x03, 0xF2, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x36, 0x00, 0x00, 0x08, 0xF2, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x40, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x3F,
            0x3E, 0x00, 0x00, 0x01, 0x53, 0x54, 0x41, 0x54, 0x74, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        };

        struct DevVtSlot
        {
            void** vt = nullptr;
            CreatePixelShaderFn origCps = nullptr;
        };

        struct PssCodeSlot
        {
            void* targetFn = nullptr;
            PSSetShaderFn origFn = nullptr;
        };

        struct AtomicStats
        {
            std::atomic<std::uint64_t> queued{ 0 };
            std::atomic<std::uint64_t> compiled{ 0 };
            std::atomic<std::uint64_t> failed{ 0 };
            std::atomic<std::uint64_t> syncFallback{ 0 };
            std::atomic<std::uint64_t> queueBackpressure{ 0 };
            std::atomic<std::uint64_t> setShaderWaits{ 0 };
            std::atomic<std::uint64_t> syncQi{ 0 };
            std::atomic<std::uint64_t> asyncSetPriv{ 0 };
            std::atomic<std::uint64_t> asyncGetPriv{ 0 };
            std::atomic<std::uint64_t> asyncSetPrivIface{ 0 };
            std::atomic<std::uint64_t> replayedPriv{ 0 };
            std::atomic<std::uint64_t> enqueueNs{ 0 };
            std::atomic<std::uint64_t> drainNs{ 0 };
        };

        D3D11CreateDeviceFn g_origCreateDevice = nullptr;
        D3D11CreateDeviceAndSwapChainFn g_origCreateDeviceAndSwapChain = nullptr;
        HMODULE g_sysD3d11Mod = nullptr;
        bool g_detoursInstalled = false;
        std::atomic<DWORD> g_mainThreadId{ 0 };
        Config g_cfg{};
        std::atomic<std::uint64_t> g_maxQueuedBytes{ 256ull * 1024ull * 1024ull };

        SRWLOCK g_vtLock = SRWLOCK_INIT;
        DevVtSlot g_devVts[kMaxDevVtableSlots]{};
        std::atomic<int> g_devVtCount{ 0 };
        std::atomic<void**> g_sysCDeviceVt{ nullptr };

        // Explicit per-device-instance allowlist: because hardware, WARP, and SINGLETHREADED
        // devices share the same System32 CDevice vtable, hk_CreatePixelShader ONLY offloads
        // calls on registered, verified-multithreaded raw device instances.
        ID3D11Device* g_approvedDevices[kMaxApprovedDevices]{};
        std::atomic<int> g_approvedDeviceCount{ 0 };

        // Thread-local capture state for Strategy 2 proxy unwrapping (zero struct-offset guessing).
        thread_local bool t_capturingRawDev = false;
        thread_local ID3D11Device* t_capturedRawDev = nullptr;

        // Code-level inline detours on every System32 d3d11.dll PSSetShader function variant
        // (immediate default, multithread-protected, non-MT/swapped, deferred 0/1/2/3).
        PssCodeSlot g_pssSlots[kMaxPssCodeSlots]{};
        std::atomic<int> g_pssSlotCount{ 0 };
        std::uint8_t* g_pssTrampPage = nullptr;
        bool g_pssProbed = false;

        AtomicStats g_stats;

        class AsyncPixelShaderProxy;
        std::atomic<void*> g_proxyVtable{ nullptr };

        SRWLOCK g_queueLock = SRWLOCK_INIT;
        CONDITION_VARIABLE g_workCv = CONDITION_VARIABLE_INIT;
        CONDITION_VARIABLE g_doneCv = CONDITION_VARIABLE_INIT;
        std::deque<AsyncPixelShaderProxy*> g_queue;
        std::uint64_t g_pendingJobs = 0;
        std::uint64_t g_pendingBytes = 0;
        bool g_stopWorkers = false;
        bool g_workersStarted = false;
        std::atomic<bool> g_permanentlyClosed{ false };
        std::vector<HANDLE> g_workerHandles;
        std::atomic<bool> g_active{ false };

        HRESULT STDMETHODCALLTYPE hk_CreatePixelShader(
            ID3D11Device* dev, const void* bytecode, SIZE_T len,
            ID3D11ClassLinkage* linkage, ID3D11PixelShader** ppShader);

        CreatePixelShaderFn FindOrigCps(void** vt) noexcept
        {
            const int n = g_devVtCount.load(std::memory_order_acquire);
            for (int i = 0; i < n; ++i) {
                if (g_devVts[i].vt == vt) return g_devVts[i].origCps;
            }
            return nullptr;
        }

        bool IsSystem32DeviceVtable(void** vt) noexcept
        {
            if (!vt) return false;
            void** knownSysVt = g_sysCDeviceVt.load(std::memory_order_acquire);
            if (knownSysVt && vt == knownSysVt) return true;
            if (vt[15] == reinterpret_cast<void*>(&hk_CreatePixelShader)) {
                CreatePixelShaderFn orig = FindOrigCps(vt);
                return orig != nullptr && (!g_sysD3d11Mod || pe::ModuleFromAddress(reinterpret_cast<const void*>(orig)) == g_sysD3d11Mod);
            }
            return g_sysD3d11Mod && pe::ModuleFromAddress(vt[15]) == g_sysD3d11Mod;
        }

        bool IsApprovedDevice(ID3D11Device* dev) noexcept
        {
            const int n = g_approvedDeviceCount.load(std::memory_order_acquire);
            for (int i = 0; i < n; ++i) {
                if (g_approvedDevices[i] == dev) return true;
            }
            return false;
        }

        bool RegisterApprovedDeviceLocked(ID3D11Device* dev) noexcept
        {
            const int n = g_approvedDeviceCount.load(std::memory_order_relaxed);
            for (int i = 0; i < n; ++i) {
                if (g_approvedDevices[i] == dev) return true;
            }
            if (n >= kMaxApprovedDevices) return false;
            g_approvedDevices[n] = dev;
            g_approvedDeviceCount.store(n + 1, std::memory_order_release);
            return true;
        }

        // Must be called under g_vtLock.
        bool EnsureDeviceVtableHookedLocked(void** vt)
        {
            if (!vt) return false;
            const int n = g_devVtCount.load(std::memory_order_relaxed);
            for (int i = 0; i < n; ++i) {
                if (g_devVts[i].vt == vt) return true;
            }
            if (n >= kMaxDevVtableSlots || vt[15] == reinterpret_cast<void*>(&hk_CreatePixelShader)) {
                return false;
            }
            DWORD old1 = 0;
            if (!VirtualProtect(&vt[15], sizeof(void*), PAGE_READWRITE, &old1)) {
                return false;
            }
            g_devVts[n].vt = vt;
            g_devVts[n].origCps = reinterpret_cast<CreatePixelShaderFn>(vt[15]);
            g_devVtCount.store(n + 1, std::memory_order_release);
            InterlockedExchangePointer(&vt[15], reinterpret_cast<void*>(&hk_CreatePixelShader));
            DWORD ignored1 = 0;
            VirtualProtect(&vt[15], sizeof(void*), old1, &ignored1);
            Log("[AsyncPixelShader] hooked CDevice::CreatePixelShader (vt=%p slot=15, threads=%d, maxQueuedMB=%u)",
                static_cast<void*>(vt), ResolveWorkerThreadCount(g_cfg.workerThreads), g_cfg.maxQueuedMB);
            return true;
        }

        class AsyncPixelShaderProxy final : public ID3D11PixelShader
        {
        public:
            struct PrivEntry
            {
                GUID guid{};
                std::vector<std::uint8_t> data;
                IUnknown* iface = nullptr;
                bool isIface = false;
            };

            ID3D11Device* dev = nullptr;
            CreatePixelShaderFn origCps = nullptr;
            std::atomic<ULONG> refCount{ 2 }; // 1 for caller, 1 for worker queue
            std::atomic<int> state{ 0 };      // 0 = pending, 1 = done
            ID3D11PixelShader* realPs = nullptr;
            HRESULT compileHr = S_OK;
            std::vector<std::uint8_t> bytecode;
            std::size_t queuedByteCount = 0;
            SRWLOCK privLock = SRWLOCK_INIT;
            std::vector<PrivEntry> privEntries;

            AsyncPixelShaderProxy(ID3D11Device* d, CreatePixelShaderFn fn, const void* code, std::size_t len)
                : dev(d),
                  origCps(fn),
                  bytecode(
                      code ? static_cast<const std::uint8_t*>(code) : nullptr,
                      code ? static_cast<const std::uint8_t*>(code) + len : nullptr),
                  queuedByteCount(len)
            {
                if (dev) dev->AddRef();
            }

            ~AsyncPixelShaderProxy()
            {
                for (auto& e : privEntries) {
                    if (e.iface) {
                        e.iface->Release();
                        e.iface = nullptr;
                    }
                }
                if (realPs) {
                    realPs->Release();
                    realPs = nullptr;
                }
                if (dev) {
                    dev->Release();
                    dev = nullptr;
                }
            }

            ID3D11PixelShader* WaitAndGetReal() noexcept
            {
                if (state.load(std::memory_order_acquire) != 1) {
                    sync::SrwExclusiveGuard guard(g_queueLock);
                    while (state.load(std::memory_order_acquire) != 1) {
                        SleepConditionVariableSRW(&g_doneCv, &g_queueLock, INFINITE, 0);
                    }
                }
                return realPs;
            }

            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
            {
                if (!ppv) return E_POINTER;
                if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) ||
                    riid == __uuidof(ID3D11PixelShader)) {
                    AddRef();
                    *ppv = static_cast<ID3D11PixelShader*>(this);
                    return S_OK;
                }
                g_stats.syncQi.fetch_add(1, std::memory_order_relaxed);
                ID3D11PixelShader* r = WaitAndGetReal();
                if (!r) {
                    *ppv = nullptr;
                    return E_NOINTERFACE;
                }
                return r->QueryInterface(riid, ppv);
            }

            ULONG STDMETHODCALLTYPE AddRef() override
            {
                return refCount.fetch_add(1, std::memory_order_relaxed) + 1;
            }

            ULONG STDMETHODCALLTYPE Release() override
            {
                const ULONG n = refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
                if (n == 0) {
                    delete this;
                }
                return n;
            }

            void STDMETHODCALLTYPE GetDevice(ID3D11Device** ppDevice) override
            {
                if (!ppDevice) return;
                *ppDevice = dev;
                if (dev) dev->AddRef();
            }

            HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* pDataSize, void* pData) override
            {
                g_stats.asyncGetPriv.fetch_add(1, std::memory_order_relaxed);
                if (!pDataSize) return E_INVALIDARG;

                if (state.load(std::memory_order_acquire) == 1) {
                    if (realPs) return realPs->GetPrivateData(guid, pDataSize, pData);
                    *pDataSize = 0;
                    return DXGI_ERROR_NOT_FOUND;
                }

                sync::SrwSharedGuard guard(privLock);
                if (state.load(std::memory_order_acquire) == 1) {
                    ID3D11PixelShader* r = realPs;
                    guard.Unlock();
                    if (r) return r->GetPrivateData(guid, pDataSize, pData);
                    *pDataSize = 0;
                    return DXGI_ERROR_NOT_FOUND;
                }

                for (const auto& e : privEntries) {
                    if (IsEqualGUID(e.guid, guid)) {
                        if (e.isIface) {
                            const UINT need = static_cast<UINT>(sizeof(IUnknown*));
                            if (!pData) {
                                *pDataSize = need;
                                return S_OK;
                            }
                            if (*pDataSize < need) {
                                *pDataSize = need;
                                return DXGI_ERROR_MORE_DATA;
                            }
                            if (e.iface) e.iface->AddRef();
                            std::memcpy(pData, &e.iface, need);
                            *pDataSize = need;
                            return S_OK;
                        }
                        const UINT need = static_cast<UINT>(e.data.size());
                        if (!pData) {
                            *pDataSize = need;
                            return S_OK;
                        }
                        if (*pDataSize < need) {
                            *pDataSize = need;
                            return DXGI_ERROR_MORE_DATA;
                        }
                        if (need > 0) std::memcpy(pData, e.data.data(), need);
                        *pDataSize = need;
                        return S_OK;
                    }
                }
                *pDataSize = 0;
                return DXGI_ERROR_NOT_FOUND;
            }

            HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT dataSize, const void* pData) override
            {
                try {
                    g_stats.asyncSetPriv.fetch_add(1, std::memory_order_relaxed);
                    if (!pData && dataSize > 0) return E_INVALIDARG;

                    if (state.load(std::memory_order_acquire) == 1) {
                        return realPs ? realPs->SetPrivateData(guid, dataSize, pData) : E_FAIL;
                    }

                    IUnknown* toRelease = nullptr;
                    HRESULT hr = S_OK;
                    {
                        sync::SrwExclusiveGuard guard(privLock);
                        if (state.load(std::memory_order_acquire) == 1) {
                            ID3D11PixelShader* r = realPs;
                            guard.Unlock();
                            return r ? r->SetPrivateData(guid, dataSize, pData) : E_FAIL;
                        }

                        auto it = std::find_if(privEntries.begin(), privEntries.end(),
                                               [&](const PrivEntry& e) { return IsEqualGUID(e.guid, guid); });
                        if (!pData) {
                            if (it != privEntries.end()) {
                                toRelease = it->iface;
                                privEntries.erase(it);
                                hr = S_OK;
                            } else {
                                hr = S_FALSE;
                            }
                        } else {
                            const auto* bytes = static_cast<const std::uint8_t*>(pData);
                            if (it != privEntries.end()) {
                                toRelease = it->iface;
                                it->iface = nullptr;
                                it->isIface = false;
                                it->data.assign(bytes, bytes + dataSize);
                            } else {
                                PrivEntry ne{};
                                ne.guid = guid;
                                ne.data.assign(bytes, bytes + dataSize);
                                privEntries.push_back(std::move(ne));
                            }
                        }
                    }
                    if (toRelease) toRelease->Release();
                    return hr;
                } catch (...) {
                    return E_OUTOFMEMORY;
                }
            }

            HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* pData) override
            {
                try {
                    g_stats.asyncSetPrivIface.fetch_add(1, std::memory_order_relaxed);

                    if (state.load(std::memory_order_acquire) == 1) {
                        return realPs ? realPs->SetPrivateDataInterface(guid, pData) : E_FAIL;
                    }

                    IUnknown* newUnk = const_cast<IUnknown*>(pData);
                    if (newUnk) newUnk->AddRef();

                    IUnknown* toRelease = nullptr;
                    {
                        sync::SrwExclusiveGuard guard(privLock);
                        if (state.load(std::memory_order_acquire) == 1) {
                            ID3D11PixelShader* r = realPs;
                            guard.Unlock();
                            if (newUnk) newUnk->Release();
                            return r ? r->SetPrivateDataInterface(guid, pData) : E_FAIL;
                        }

                        auto it = std::find_if(privEntries.begin(), privEntries.end(),
                                               [&](const PrivEntry& e) { return IsEqualGUID(e.guid, guid); });
                        if (it != privEntries.end()) {
                            toRelease = it->iface;
                            it->data.clear();
                            it->iface = newUnk;
                            it->isIface = true;
                        } else {
                            PrivEntry ne{};
                            ne.guid = guid;
                            ne.iface = newUnk;
                            ne.isIface = true;
                            privEntries.push_back(std::move(ne));
                        }
                    }
                    if (toRelease) toRelease->Release();
                    return S_OK;
                } catch (...) {
                    return E_OUTOFMEMORY;
                }
            }
        };

        void EnsureProxyVtableInitialized() noexcept
        {
            if (g_proxyVtable.load(std::memory_order_acquire) != nullptr) return;
            AsyncPixelShaderProxy probe(nullptr, nullptr, nullptr, 0);
            void* vt = *reinterpret_cast<void* const*>(&probe);
            g_proxyVtable.store(vt, std::memory_order_release);
        }

        template <int Slot>
        void STDMETHODCALLTYPE hk_PSSetShader_Slot(
            ID3D11DeviceContext* ctx, ID3D11PixelShader* ps,
            ID3D11ClassInstance* const* classInstances, UINT numClassInstances)
        {
            void* const proxyVt = g_proxyVtable.load(std::memory_order_acquire);
            if (ps && proxyVt && *reinterpret_cast<void* const*>(ps) == proxyVt) {
                auto* ap = static_cast<AsyncPixelShaderProxy*>(ps);
                if (ap->state.load(std::memory_order_acquire) != 1) {
                    g_stats.setShaderWaits.fetch_add(1, std::memory_order_relaxed);
                }
                ps = ap->WaitAndGetReal();
            }
            g_pssSlots[Slot].origFn(ctx, ps, classInstances, numClassInstances);
        }

        constexpr PSSetShaderFn kPssHookTable[kMaxPssCodeSlots] = {
            &hk_PSSetShader_Slot<0>,  &hk_PSSetShader_Slot<1>,  &hk_PSSetShader_Slot<2>,  &hk_PSSetShader_Slot<3>,
            &hk_PSSetShader_Slot<4>,  &hk_PSSetShader_Slot<5>,  &hk_PSSetShader_Slot<6>,  &hk_PSSetShader_Slot<7>,
            &hk_PSSetShader_Slot<8>,  &hk_PSSetShader_Slot<9>,  &hk_PSSetShader_Slot<10>, &hk_PSSetShader_Slot<11>,
            &hk_PSSetShader_Slot<12>, &hk_PSSetShader_Slot<13>, &hk_PSSetShader_Slot<14>, &hk_PSSetShader_Slot<15>,
            &hk_PSSetShader_Slot<16>, &hk_PSSetShader_Slot<17>, &hk_PSSetShader_Slot<18>, &hk_PSSetShader_Slot<19>,
            &hk_PSSetShader_Slot<20>, &hk_PSSetShader_Slot<21>, &hk_PSSetShader_Slot<22>, &hk_PSSetShader_Slot<23>,
            &hk_PSSetShader_Slot<24>, &hk_PSSetShader_Slot<25>, &hk_PSSetShader_Slot<26>, &hk_PSSetShader_Slot<27>,
            &hk_PSSetShader_Slot<28>, &hk_PSSetShader_Slot<29>, &hk_PSSetShader_Slot<30>, &hk_PSSetShader_Slot<31>,
        };

        // Must be called under g_vtLock.
        bool EnsurePssTargetDetouredLocked(void* fnAddr, const char* label)
        {
            if (!fnAddr) return false;
            const int n = g_pssSlotCount.load(std::memory_order_relaxed);
            for (int i = 0; i < n; ++i) {
                if (g_pssSlots[i].targetFn == fnAddr) return true;
            }
            if (n >= kMaxPssCodeSlots) {
                Log("[AsyncPixelShader] PSSetShader detour table full (%d); refusing %s", n, label);
                return false;
            }
            if (!g_pssTrampPage) {
                g_pssTrampPage = detour::AllocNearbyPage(reinterpret_cast<std::uintptr_t>(fnAddr));
                if (!g_pssTrampPage) {
                    Log("[AsyncPixelShader] AllocNearbyPage failed for PSSetShader (%s)", label);
                    return false;
                }
            } else {
                DWORD oldProt = 0;
                VirtualProtect(g_pssTrampPage, 4096, PAGE_EXECUTE_READWRITE, &oldProt);
            }

            std::uint8_t* slotMem = g_pssTrampPage + static_cast<std::size_t>(n) * detour::kTrampolineSlotBytes;
            const auto res = detour::InstallExportDetour(
                fnAddr, kPssHookTable[n], g_pssSlots[n].origFn, slotMem);
            detour::SealTrampolinePage(g_pssTrampPage);
            if (!res.ok) {
                Log("[AsyncPixelShader] failed to detour PSSetShader (%s at %p): %s",
                    label, fnAddr, res.error.c_str());
                return false;
            }

            g_pssSlots[n].targetFn = fnAddr;
            g_pssSlotCount.store(n + 1, std::memory_order_release);
            Log("[AsyncPixelShader] detoured System32 PSSetShader[%d] (%s at %p, patchLen=%zu, chained=%d)",
                n, label, fnAddr, res.patchLen, res.chainedExisting ? 1 : 0);
            return true;
        }

        // Creates short-lived System32 D3D11 WARP (or NULL) devices to discover the static System32
        // CDevice vtable and inline-detour every System32 PSSetShader implementation (default,
        // multithread-protected lazy thunks AND post-call resolved s_pVTables entries, swapped
        // DeviceContextStates, and deferred contexts across FL 11_0 / 10_1 / 9_3) BEFORE any
        // shader proxy is issued. Using D3D_DRIVER_TYPE_WARP first bypasses ReShade's dxgi.dll
        // device wrapping cleanly (ReShade explicitly skips wrapping WARP/REFERENCE devices).
        bool ProbeAndDetourAllSystemPssTargetsLocked()
        {
            if (g_pssProbed && g_sysCDeviceVt.load(std::memory_order_acquire) != nullptr) {
                return g_pssSlotCount.load(std::memory_order_acquire) > 0;
            }
            if (!g_sysD3d11Mod) return false;

            D3D11CreateDeviceFn createFn = g_origCreateDevice;
            if (!createFn) {
                createFn = reinterpret_cast<D3D11CreateDeviceFn>(GetProcAddress(g_sysD3d11Mod, "D3D11CreateDevice"));
            }
            if (!createFn) return false;

            bool allOk = true;
            auto detourCtx = [&](ID3D11DeviceContext* c, const char* label) {
                if (!c) return;
                void** vt = *reinterpret_cast<void***>(c);
                if (pe::ModuleFromAddress(vt[9]) == g_sysD3d11Mod) {
                    if (!EnsurePssTargetDetouredLocked(vt[9], label)) allOk = false;
                }
            };

            // System32 d3d11.dll defers CContext inline-vtable updates (e.g. SetMultithreadProtected
            // installs a one-shot lazy thunk into vtable[9] and only writes the steady-state
            // s_pVTables[idx][9] entry on the first subsequent context method call). Detour the
            // immediate slot, invoke a no-op PSSetShader(nullptr, nullptr, 0) to trigger
            // CContext::UpdateVTables(), and detour the resolved steady-state slot too.
            auto detourAndPrimeCtx = [&](ID3D11DeviceContext* c, const char* initialLabel, const char* resolvedLabel) {
                if (!c) return;
                detourCtx(c, initialLabel);
                c->PSSetShader(nullptr, nullptr, 0);
                detourCtx(c, resolvedLabel);
            };

            auto probeFeatureLevel = [&](D3D_FEATURE_LEVEL fl, const char* flTag, bool required) -> bool {
                ID3D11Device* tmpDev = nullptr;
                ID3D11DeviceContext* tmpCtx = nullptr;
                constexpr D3D_DRIVER_TYPE kProbeDrivers[2] = { D3D_DRIVER_TYPE_WARP, D3D_DRIVER_TYPE_NULL };
                const int driverCount = required ? 2 : 1;

                for (int i = 0; i < driverCount; ++i) {
                    const D3D_DRIVER_TYPE drv = kProbeDrivers[i];
                    ID3D11Device* candDev = nullptr;
                    ID3D11DeviceContext* candCtx = nullptr;
                    const HRESULT hr = createFn(
                        nullptr, drv, nullptr, 0, &fl, 1, D3D11_SDK_VERSION,
                        &candDev, nullptr, &candCtx);
                    if (FAILED(hr) || !candDev || !candCtx) {
                        if (candCtx) candCtx->Release();
                        if (candDev) candDev->Release();
                        continue;
                    }
                    void** dvt = *reinterpret_cast<void***>(candDev);
                    void** cvt = *reinterpret_cast<void***>(candCtx);
                    if (IsSystem32DeviceVtable(dvt) && pe::ModuleFromAddress(cvt[9]) == g_sysD3d11Mod) {
                        tmpDev = candDev;
                        tmpCtx = candCtx;
                        if (g_sysCDeviceVt.load(std::memory_order_acquire) == nullptr) {
                            g_sysCDeviceVt.store(dvt, std::memory_order_release);
                        }
                        break;
                    }
                    if (required) {
                        Log("[AsyncPixelShader] probe driver %d (%s) returned wrapped device (dev=%s, ctx=%s); trying fallback",
                            static_cast<int>(drv), flTag,
                            pe::DescribeAddressModule(dvt[15]).c_str(),
                            pe::DescribeAddressModule(cvt[9]).c_str());
                    }
                    candCtx->Release();
                    candDev->Release();
                }

                if (!tmpDev || !tmpCtx) {
                    return !required;
                }

                auto makeLabel = [&](const char* suffix) {
                    return std::string(flTag) + "_" + suffix;
                };

                detourAndPrimeCtx(tmpCtx, makeLabel("imm_default").c_str(), makeLabel("imm_default_primed").c_str());

                ID3D11Multithread* mt = nullptr;
                const bool hasMt =
                    SUCCEEDED(tmpCtx->QueryInterface(__uuidof(ID3D11Multithread), reinterpret_cast<void**>(&mt))) && mt;

                if (hasMt) {
                    mt->SetMultithreadProtected(TRUE);
                    detourAndPrimeCtx(tmpCtx, makeLabel("imm_mt_true_thunk").c_str(), makeLabel("imm_mt_true").c_str());
                    mt->SetMultithreadProtected(FALSE);
                    detourAndPrimeCtx(tmpCtx, makeLabel("imm_mt_false_thunk").c_str(), makeLabel("imm_mt_false").c_str());
                }

                ID3D11DeviceContext* def0 = nullptr;
                if (SUCCEEDED(tmpDev->CreateDeferredContext(0, &def0)) && def0) {
                    detourAndPrimeCtx(def0, makeLabel("deferred0").c_str(), makeLabel("deferred0_primed").c_str());
                    def0->Release();
                }

                if (required) {
                    ID3D11Device1* dev1 = nullptr;
                    if (SUCCEEDED(tmpDev->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void**>(&dev1))) && dev1) {
                        ID3D11DeviceContext1* def1 = nullptr;
                        if (SUCCEEDED(dev1->CreateDeferredContext1(0, &def1)) && def1) {
                            detourAndPrimeCtx(def1, makeLabel("deferred1").c_str(), makeLabel("deferred1_primed").c_str());
                            def1->Release();
                        }
                        ID3D11DeviceContext1* ctx1 = nullptr;
                        if (SUCCEEDED(tmpCtx->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&ctx1))) && ctx1) {
                            constexpr D3D_FEATURE_LEVEL kSwapFls[3] = {
                                D3D_FEATURE_LEVEL_11_0,
                                D3D_FEATURE_LEVEL_10_1,
                                D3D_FEATURE_LEVEL_9_3,
                            };
                            constexpr const char* kSwapTags[3] = { "swap11", "swap10", "swap9" };
                            for (int si = 0; si < 3; ++si) {
                                D3D_FEATURE_LEVEL sfl = kSwapFls[si];
                                ID3DDeviceContextState* stateObj = nullptr;
                                if (FAILED(dev1->CreateDeviceContextState(
                                        0, &sfl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, &stateObj)) ||
                                    !stateObj) {
                                    continue;
                                }
                                for (int mtMode = 0; mtMode <= (hasMt ? 1 : 0); ++mtMode) {
                                    if (hasMt) {
                                        mt->SetMultithreadProtected(mtMode != 0 ? TRUE : FALSE);
                                    }
                                    ID3DDeviceContextState* prevState = nullptr;
                                    ctx1->SwapDeviceContextState(stateObj, &prevState);
                                    const std::string tag = std::string(kSwapTags[si]) + (mtMode ? "_mt1" : "_mt0");
                                    detourAndPrimeCtx(tmpCtx, (tag + "_thunk").c_str(), tag.c_str());
                                    if (prevState) {
                                        ctx1->SwapDeviceContextState(prevState, nullptr);
                                        detourAndPrimeCtx(
                                            tmpCtx, (tag + "_restore_thunk").c_str(), (tag + "_restore").c_str());
                                        prevState->Release();
                                    }
                                }
                                stateObj->Release();
                            }
                            if (hasMt) {
                                mt->SetMultithreadProtected(FALSE);
                            }
                            ctx1->Release();
                        }
                        dev1->Release();
                    }

                    ID3D11Device3* dev3 = nullptr;
                    if (SUCCEEDED(tmpDev->QueryInterface(__uuidof(ID3D11Device3), reinterpret_cast<void**>(&dev3))) && dev3) {
                        ID3D11DeviceContext3* def3 = nullptr;
                        if (SUCCEEDED(dev3->CreateDeferredContext3(0, &def3)) && def3) {
                            detourAndPrimeCtx(def3, makeLabel("deferred3").c_str(), makeLabel("deferred3_primed").c_str());
                            def3->Release();
                        }
                        dev3->Release();
                    }
                }

                if (mt) mt->Release();
                tmpCtx->Release();
                tmpDev->Release();
                return true;
            };

            if (!probeFeatureLevel(D3D_FEATURE_LEVEL_11_0, "fl11", true)) {
                return false;
            }
            probeFeatureLevel(D3D_FEATURE_LEVEL_10_1, "fl10", false);
            probeFeatureLevel(D3D_FEATURE_LEVEL_9_3, "fl9", false);

            if (allOk && g_pssSlotCount.load(std::memory_order_acquire) > 0) {
                g_pssProbed = true;
            }
            return allOk && g_pssProbed;
        }

        DWORD WINAPI WorkerThreadProc(LPVOID /*param*/)
        {
            for (;;) {
                AsyncPixelShaderProxy* job = nullptr;
                {
                    sync::SrwExclusiveGuard guard(g_queueLock);
                    while (g_queue.empty() && !g_stopWorkers) {
                        SleepConditionVariableSRW(&g_workCv, &g_queueLock, INFINITE, 0);
                    }
                    if (!g_queue.empty()) {
                        job = g_queue.front();
                        g_queue.pop_front();
                    } else if (g_stopWorkers) {
                        return 0;
                    }
                }

                ID3D11PixelShader* ps = nullptr;
                HRESULT r = E_FAIL;
                const std::size_t releasedBytes = job->queuedByteCount;
                try {
                    r = job->origCps(job->dev, job->bytecode.data(), job->bytecode.size(), nullptr, &ps);
                } catch (...) {
                    ps = nullptr;
                    r = E_FAIL;
                }
                std::vector<std::uint8_t>().swap(job->bytecode);

                std::vector<IUnknown*> toRelease;
                try {
                    toRelease.reserve(4);
                } catch (...) {
                }

                {
                    sync::SrwExclusiveGuard guard(job->privLock);
                    job->realPs = ps;
                    job->compileHr = r;
                    if (SUCCEEDED(r) && ps) {
                        for (auto& e : job->privEntries) {
                            if (e.isIface) {
                                ps->SetPrivateDataInterface(e.guid, e.iface);
                                if (e.iface) {
                                    try {
                                        toRelease.push_back(e.iface);
                                        e.iface = nullptr;
                                    } catch (...) {
                                    }
                                }
                            } else {
                                static const std::uint8_t kEmptyByte = 0;
                                const void* ptr = e.data.empty() ? static_cast<const void*>(&kEmptyByte)
                                                                 : static_cast<const void*>(e.data.data());
                                ps->SetPrivateData(e.guid, static_cast<UINT>(e.data.size()), ptr);
                            }
                            g_stats.replayedPriv.fetch_add(1, std::memory_order_relaxed);
                        }
                    } else {
                        for (auto& e : job->privEntries) {
                            if (e.iface) {
                                try {
                                    toRelease.push_back(e.iface);
                                    e.iface = nullptr;
                                } catch (...) {
                                }
                            }
                        }
                    }
                    std::vector<AsyncPixelShaderProxy::PrivEntry> leftover;
                    leftover.swap(job->privEntries);
                    job->state.store(1, std::memory_order_release);
                    guard.Unlock();

                    for (auto& e : leftover) {
                        if (e.iface) e.iface->Release();
                    }
                }

                for (IUnknown* u : toRelease) {
                    u->Release();
                }

                if (SUCCEEDED(r) && ps) {
                    g_stats.compiled.fetch_add(1, std::memory_order_relaxed);
                } else {
                    g_stats.failed.fetch_add(1, std::memory_order_relaxed);
                }

                {
                    sync::SrwExclusiveGuard guard(g_queueLock);
                    if (g_pendingJobs > 0) --g_pendingJobs;
                    g_pendingBytes = (g_pendingBytes >= releasedBytes) ? (g_pendingBytes - releasedBytes) : 0;
                    WakeAllConditionVariable(&g_doneCv);
                }

                job->Release();
            }
        }

        bool EnsureWorkersStarted(int threadCount) noexcept
        {
            sync::SrwExclusiveGuard guard(g_queueLock);
            if (g_permanentlyClosed.load(std::memory_order_acquire)) return false;
            if (g_workersStarted) return true;

            const int n = ResolveWorkerThreadCount(threadCount);
            std::vector<HANDLE> started;
            try {
                started.reserve(static_cast<std::size_t>(n));
            } catch (...) {
                return false;
            }

            g_stopWorkers = false;
            for (int i = 0; i < n; ++i) {
                HANDLE h = CreateThread(nullptr, 0, &WorkerThreadProc, nullptr, 0, nullptr);
                if (h) started.push_back(h);
            }
            if (started.empty()) {
                return false;
            }
            g_workerHandles.swap(started);
            g_workersStarted = true;
            return true;
        }

        void DrainAndStopWorkers(bool markPermanentlyClosed) noexcept
        {
            const std::uint64_t t0 = timing::NowNs();
            std::vector<HANDLE> toJoin;
            {
                sync::SrwExclusiveGuard guard(g_queueLock);
                if (markPermanentlyClosed) {
                    g_permanentlyClosed.store(true, std::memory_order_release);
                }
                g_active.store(false, std::memory_order_release);
                while (g_pendingJobs > 0) {
                    SleepConditionVariableSRW(&g_doneCv, &g_queueLock, INFINITE, 0);
                }
                if (g_workersStarted) {
                    g_stopWorkers = true;
                    WakeAllConditionVariable(&g_workCv);
                    toJoin.swap(g_workerHandles);
                    g_workersStarted = false;
                }
            }

            for (HANDLE h : toJoin) {
                WaitForSingleObject(h, INFINITE);
                CloseHandle(h);
            }
            g_stats.drainNs.fetch_add(timing::NowNs() - t0, std::memory_order_relaxed);
        }

        HRESULT STDMETHODCALLTYPE hk_CreatePixelShader(
            ID3D11Device* dev, const void* bytecode, SIZE_T len,
            ID3D11ClassLinkage* linkage, ID3D11PixelShader** ppShader)
        {
            CreatePixelShaderFn orig = FindOrigCps(*reinterpret_cast<void***>(dev));
            if (!orig) return E_FAIL;

            // Strategy 2 raw-device probe: observe the real System32 CDevice* underneath a proxy
            // (such as ReShade dxgi.dll) without queueing or mutating stats.
            if (t_capturingRawDev) {
                if (!t_capturedRawDev && IsSystem32DeviceVtable(*reinterpret_cast<void***>(dev))) {
                    t_capturedRawDev = dev;
                }
                return orig(dev, bytecode, len, linkage, ppShader);
            }

            if (!g_active.load(std::memory_order_acquire) || !IsApprovedDevice(dev) ||
                linkage != nullptr || ppShader == nullptr || !IsValidDxbcContainer(bytecode, len)) {
                g_stats.syncFallback.fetch_add(1, std::memory_order_relaxed);
                return orig(dev, bytecode, len, linkage, ppShader);
            }

            const std::uint64_t t0 = timing::NowNs();
            AsyncPixelShaderProxy* ap = nullptr;
            try {
                ap = new AsyncPixelShaderProxy(dev, orig, bytecode, len);
            } catch (...) {
                g_stats.syncFallback.fetch_add(1, std::memory_order_relaxed);
                return orig(dev, bytecode, len, linkage, ppShader);
            }

            const std::uint64_t capBytes = g_maxQueuedBytes.load(std::memory_order_relaxed);
            bool enqueued = false;
            bool hitBackpressure = false;
            try {
                sync::SrwExclusiveGuard guard(g_queueLock);
                if (!g_permanentlyClosed.load(std::memory_order_acquire) && g_active.load(std::memory_order_acquire) &&
                    g_workersStarted && !g_stopWorkers) {
                    if (capBytes == 0 || (g_pendingBytes + len) <= capBytes) {
                        g_queue.push_back(ap);
                        ++g_pendingJobs;
                        g_pendingBytes += len;
                        WakeConditionVariable(&g_workCv);
                        enqueued = true;
                    } else {
                        hitBackpressure = true;
                    }
                }
            } catch (...) {
                enqueued = false;
            }

            if (!enqueued) {
                delete ap;
                if (hitBackpressure) {
                    g_stats.queueBackpressure.fetch_add(1, std::memory_order_relaxed);
                }
                g_stats.syncFallback.fetch_add(1, std::memory_order_relaxed);
                return orig(dev, bytecode, len, linkage, ppShader);
            }

            g_stats.queued.fetch_add(1, std::memory_order_relaxed);
            g_stats.enqueueNs.fetch_add(timing::NowNs() - t0, std::memory_order_relaxed);
            *ppShader = ap;
            return S_OK;
        }

        bool QueryDeviceAdapterDesc(ID3D11Device* dev, DXGI_ADAPTER_DESC& outDesc) noexcept
        {
            if (!dev) return false;
            IDXGIDevice* dxgiDev = nullptr;
            if (FAILED(dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev))) || !dxgiDev) {
                return false;
            }
            IDXGIAdapter* adapter = nullptr;
            const HRESULT ahr = dxgiDev->GetAdapter(&adapter);
            dxgiDev->Release();
            if (FAILED(ahr) || !adapter) {
                return false;
            }
            const HRESULT dhr = adapter->GetDesc(&outDesc);
            adapter->Release();
            return SUCCEEDED(dhr);
        }

        std::string FormatAdapterName(const wchar_t* desc, std::size_t maxChars)
        {
            if (!desc) return "<unknown>";
            std::size_t len = 0;
            while (len < maxChars && desc[len] != L'\0') {
                ++len;
            }
            if (len == 0) return "<unknown>";
            const int needed = WideCharToMultiByte(
                CP_UTF8, 0, desc, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
            if (needed <= 0) return "<unknown>";
            std::string out(static_cast<std::size_t>(needed), '\0');
            WideCharToMultiByte(
                CP_UTF8, 0, desc, static_cast<int>(len), out.data(), needed, nullptr, nullptr);
            return out;
        }

        bool CheckAdapterAllowed(ID3D11Device* dev, const Config& cfg, bool& outQueried)
        {
            DXGI_ADAPTER_DESC desc{};
            if (!QueryDeviceAdapterDesc(dev, desc)) {
                outQueried = false;
                return true;
            }
            outQueried = true;
            const bool hasAmdxx64 = (GetModuleHandleW(L"amdxx64.dll") != nullptr);
            const std::string name = FormatAdapterName(
                desc.Description, sizeof(desc.Description) / sizeof(desc.Description[0]));
            Log("[AsyncPixelShader] adapter: %s (VendorId=0x%04X, DeviceId=0x%04X, amdxx64=%d)",
                name.c_str(), static_cast<unsigned>(desc.VendorId), static_cast<unsigned>(desc.DeviceId),
                hasAmdxx64 ? 1 : 0);
            if (ShouldSkipAdapter(desc.VendorId, hasAmdxx64, cfg.allowAmdDxnavi)) {
                Log("[AsyncPixelShader] skipping AMD DXNAVI device (amdxx64.dll) to avoid driver worker-thread crash; "
                    "set AllowAmdDxnavi=1 to override");
                return false;
            }
            return true;
        }

        bool HookDeviceInternal(ID3D11Device* dev, ID3D11DeviceContext* ctx, const Config& cfg, bool requireSysD3d11)
        {
            if (!dev || g_permanentlyClosed.load(std::memory_order_acquire)) return false;

            // Check the adapter before detouring PSSetShader or hooking CDevice so skipped
            // AMD DXNAVI devices leave System32 d3d11.dll completely untouched.
            bool adapterQueried = false;
            if (!CheckAdapterAllowed(dev, cfg, adapterQueried)) {
                return false;
            }

            EnsureProxyVtableInitialized();
            g_maxQueuedBytes.store(
                static_cast<std::uint64_t>(cfg.maxQueuedMB) * 1024ull * 1024ull,
                std::memory_order_relaxed);

            // Step 1: Discover System32 CDevice's static vtable and detour ALL System32 PSSetShader
            // code entry points BEFORE inspecting/unwrapping proxy devices.
            bool pssReady = false;
            void** sysDevVt = nullptr;
            {
                sync::SrwExclusiveGuard vtGuard(g_vtLock);
                pssReady = ProbeAndDetourAllSystemPssTargetsLocked();
                sysDevVt = g_sysCDeviceVt.load(std::memory_order_acquire);
            }

            if (!pssReady) {
                Log("[AsyncPixelShader] System32 PSSetShader probe failed; leaving CreatePixelShader synchronous");
                return false;
            }

            // Step 2: If dev is a COM proxy wrapper (e.g. ReShade dxgi.dll), unwrap to the real
            // System32 CDevice so proxy addon callbacks stay single-threaded on the main thread
            // while real CDevice::CreatePixelShader runs concurrently on our worker pool.
            ID3D11Device* rawDev = nullptr;
            ID3D11DeviceContext* rawCtx = nullptr;
            auto releaseTemp = [&]() {
                if (rawCtx) { rawCtx->Release(); rawCtx = nullptr; }
                if (rawDev) { rawDev->Release(); rawDev = nullptr; }
            };

            void** initVt = *reinterpret_cast<void***>(dev);
            const std::string initOwner = pe::DescribeAddressModule(initVt[15]);
            if (g_sysD3d11Mod && !IsSystem32DeviceVtable(initVt)) {
                // Strategy 1: Temporary 16-byte buffer -> GetDevice(). Works for simple COM proxies.
                D3D11_BUFFER_DESC bd{};
                bd.ByteWidth = 16;
                bd.Usage = D3D11_USAGE_DEFAULT;
                bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                ID3D11Buffer* tmpBuf = nullptr;
                if (SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &tmpBuf)) && tmpBuf) {
                    ID3D11Device* candDev = nullptr;
                    tmpBuf->GetDevice(&candDev);
                    tmpBuf->Release();
                    if (candDev) {
                        void** rvt = *reinterpret_cast<void***>(candDev);
                        if (IsSystem32DeviceVtable(rvt)) {
                            candDev->GetImmediateContext(&rawCtx);
                            rawDev = candDev;
                            dev = rawDev;
                            ctx = rawCtx;
                            Log("[AsyncPixelShader] unwrapped proxy device (owner=%s) -> System32 CDevice (%p) via buffer GetDevice",
                                initOwner.c_str(), static_cast<void*>(rawDev));
                        } else {
                            Log("[AsyncPixelShader] buffer GetDevice still returned proxy (owner=%s); trying CreatePixelShader probe",
                                pe::DescribeAddressModule(rvt[15]).c_str());
                            candDev->Release();
                        }
                    }
                }

                // Strategy 2: ReShade (dxgi.dll) intercepts ID3D11DeviceChild::GetDevice to return its own
                // proxy, so Strategy 1 sees dxgi.dll. Hook System32's shared CDevice::CreatePixelShader
                // vtable slot and issue one tiny valid ps_4_0 shader through the proxy to observe the exact
                // underlying System32 CDevice* pointer with zero struct-offset assumptions.
                // Never run this probe on secondary wrapped devices once the primary game device is already
                // approved, or if a third-party hook has overwritten sysDevVt[15].
                if (!rawDev && sysDevVt) {
                    if (g_approvedDeviceCount.load(std::memory_order_acquire) > 0) {
                        Log("[AsyncPixelShader] skipping CreatePixelShader probe on secondary proxy device (owner=%s; primary device already approved)",
                            initOwner.c_str());
                    } else {
                        bool hookedSysVt = false;
                        {
                            sync::SrwExclusiveGuard vtGuard(g_vtLock);
                            hookedSysVt = EnsureDeviceVtableHookedLocked(sysDevVt) &&
                                          (sysDevVt[15] == reinterpret_cast<void*>(&hk_CreatePixelShader));
                        }
                        if (hookedSysVt) {
                            ID3D11PixelShader* probePs = nullptr;
                            t_capturedRawDev = nullptr;
                            t_capturingRawDev = true;
                            const HRESULT phr = dev->CreatePixelShader(
                                kProbePsDxbc, sizeof(kProbePsDxbc), nullptr, &probePs);
                            t_capturingRawDev = false;
                            ID3D11Device* observed = t_capturedRawDev;
                            t_capturedRawDev = nullptr;
                            if (probePs) probePs->Release();

                            if (SUCCEEDED(phr) && observed &&
                                IsSystem32DeviceVtable(*reinterpret_cast<void***>(observed))) {
                                observed->AddRef();
                                rawDev = observed;
                                rawDev->GetImmediateContext(&rawCtx);
                                dev = rawDev;
                                ctx = rawCtx;
                                Log("[AsyncPixelShader] unwrapped proxy device (owner=%s) -> System32 CDevice (%p) via CreatePixelShader probe",
                                    initOwner.c_str(), static_cast<void*>(rawDev));
                            } else {
                                Log("[AsyncPixelShader] CreatePixelShader probe did not reach System32 CDevice (hr=0x%08X, observed=%p)",
                                    static_cast<unsigned>(phr), static_cast<void*>(observed));
                            }
                        } else {
                            Log("[AsyncPixelShader] skipping CreatePixelShader probe because System32 CDevice slot 15 is owned by %s",
                                pe::DescribeAddressModule(sysDevVt[15]).c_str());
                        }
                    }
                }
            }

            void** finalVt = *reinterpret_cast<void***>(dev);
            if (requireSysD3d11 && g_sysD3d11Mod && !IsSystem32DeviceVtable(finalVt)) {
                Log("[AsyncPixelShader] skipping non-System32 device vtable (owner=%s) for safety",
                    pe::DescribeAddressModule(finalVt[15]).c_str());
                releaseTemp();
                return false;
            }

            // Never offload on a D3D11_CREATE_DEVICE_SINGLETHREADED device.
            if ((dev->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) != 0) {
                Log("[AsyncPixelShader] skipping SINGLETHREADED device %p", static_cast<void*>(dev));
                releaseTemp();
                return false;
            }

            // Fallback adapter check on the unwrapped System32 CDevice if an outer proxy
            // did not expose IDXGIDevice before unwrapping.
            if (!adapterQueried && !CheckAdapterAllowed(dev, cfg, adapterQueried)) {
                releaseTemp();
                return false;
            }

            // Verify this specific device's immediate context PSSetShader is covered by our code detours.
            ID3D11DeviceContext* ownedCtx = nullptr;
            if (!ctx) {
                dev->GetImmediateContext(&ownedCtx);
                ctx = ownedCtx;
            }
            if (ctx) {
                sync::SrwExclusiveGuard vtGuard(g_vtLock);
                void** cvt = *reinterpret_cast<void***>(ctx);
                if (pe::ModuleFromAddress(cvt[9]) == g_sysD3d11Mod) {
                    if (!EnsurePssTargetDetouredLocked(cvt[9], "device_imm_ctx")) {
                        pssReady = false;
                    }
                } else if (requireSysD3d11) {
                    Log("[AsyncPixelShader] immediate context PSSetShader outside System32 d3d11 (%s); skipping",
                        pe::DescribeAddressModule(cvt[9]).c_str());
                    pssReady = false;
                }
            }
            if (ownedCtx) ownedCtx->Release();

            if (!pssReady) {
                Log("[AsyncPixelShader] PSSetShader coverage incomplete; leaving CreatePixelShader synchronous");
                releaseTemp();
                return false;
            }

            // Start workers atomically under g_queueLock (returns false if kDataLoaded already closed startup).
            if (!EnsureWorkersStarted(cfg.workerThreads)) {
                releaseTemp();
                return false;
            }

            bool hooked = false;
            {
                sync::SrwExclusiveGuard vtGuard(g_vtLock);
                const bool vtOk = EnsureDeviceVtableHookedLocked(finalVt);
                if (vtOk && RegisterApprovedDeviceLocked(dev)) {
                    sync::SrwExclusiveGuard qGuard(g_queueLock);
                    if (!g_permanentlyClosed.load(std::memory_order_acquire) && g_workersStarted) {
                        g_active.store(true, std::memory_order_release);
                        hooked = true;
                    }
                }
            }

            releaseTemp();
            return hooked;
        }

        HRESULT WINAPI hk_D3D11CreateDevice(
            IDXGIAdapter* adapter, D3D_DRIVER_TYPE drvType, HMODULE sw, UINT flags,
            const D3D_FEATURE_LEVEL* fls, UINT numFls, UINT sdkVer,
            ID3D11Device** ppDev, D3D_FEATURE_LEVEL* pFl, ID3D11DeviceContext** ppCtx)
        {
            const HRESULT hr = g_origCreateDevice(adapter, drvType, sw, flags, fls, numFls, sdkVer, ppDev, pFl, ppCtx);
            if (SUCCEEDED(hr) && ppDev && *ppDev && !g_permanentlyClosed.load(std::memory_order_acquire) &&
                (flags & D3D11_CREATE_DEVICE_SINGLETHREADED) == 0 &&
                (drvType == D3D_DRIVER_TYPE_HARDWARE || (adapter != nullptr && drvType == D3D_DRIVER_TYPE_UNKNOWN))) {
                const DWORD mainTid = g_mainThreadId.load(std::memory_order_acquire);
                const DWORD curTid = GetCurrentThreadId();
                if (mainTid != 0 && curTid != mainTid) {
                    Log("[AsyncPixelShader] skipping background-thread D3D11CreateDevice (tid=%lu, mainTid=%lu)",
                        static_cast<unsigned long>(curTid), static_cast<unsigned long>(mainTid));
                } else {
                    HookDeviceInternal(*ppDev, ppCtx ? *ppCtx : nullptr, g_cfg, true);
                }
            }
            return hr;
        }

        HRESULT WINAPI hk_D3D11CreateDeviceAndSwapChain(
            IDXGIAdapter* adapter, D3D_DRIVER_TYPE drvType, HMODULE sw, UINT flags,
            const D3D_FEATURE_LEVEL* fls, UINT numFls, UINT sdkVer,
            const DXGI_SWAP_CHAIN_DESC* scDesc, IDXGISwapChain** ppSc,
            ID3D11Device** ppDev, D3D_FEATURE_LEVEL* pFl, ID3D11DeviceContext** ppCtx)
        {
            const HRESULT hr = g_origCreateDeviceAndSwapChain(
                adapter, drvType, sw, flags, fls, numFls, sdkVer, scDesc, ppSc, ppDev, pFl, ppCtx);
            if (SUCCEEDED(hr) && ppDev && *ppDev && !g_permanentlyClosed.load(std::memory_order_acquire) &&
                (flags & D3D11_CREATE_DEVICE_SINGLETHREADED) == 0 &&
                (drvType == D3D_DRIVER_TYPE_HARDWARE || (adapter != nullptr && drvType == D3D_DRIVER_TYPE_UNKNOWN))) {
                const DWORD mainTid = g_mainThreadId.load(std::memory_order_acquire);
                const DWORD curTid = GetCurrentThreadId();
                if (mainTid != 0 && curTid != mainTid) {
                    Log("[AsyncPixelShader] skipping background-thread D3D11CreateDeviceAndSwapChain (tid=%lu, mainTid=%lu)",
                        static_cast<unsigned long>(curTid), static_cast<unsigned long>(mainTid));
                } else if (IsDummySwapChainDesc(scDesc)) {
                    Log("[AsyncPixelShader] skipping dummy swapchain D3D11 device (%ux%u)",
                        static_cast<unsigned>(scDesc->BufferDesc.Width),
                        static_cast<unsigned>(scDesc->BufferDesc.Height));
                } else {
                    HookDeviceInternal(*ppDev, ppCtx ? *ppCtx : nullptr, g_cfg, true);
                }
            }
            return hr;
        }
    }  // namespace

    int ResolveWorkerThreadCount(int requested) noexcept
    {
        if (requested > 0) {
            return std::clamp(requested, 1, 16);
        }
        const unsigned hw = std::thread::hardware_concurrency();
        if (hw <= 4) return 2;
        return std::clamp(static_cast<int>((hw * 2u) / 3u), 2, 10);
    }

    bool IsValidDxbcContainer(const void* bytecode, std::size_t len) noexcept
    {
        if (!bytecode || len < 32 || len > kMaxBytecodeSize) return false;
        const auto* p = static_cast<const std::uint8_t*>(bytecode);
        if (p[0] != 'D' || p[1] != 'X' || p[2] != 'B' || p[3] != 'C') return false;

        std::uint32_t totalSize = 0;
        std::uint32_t chunkCount = 0;
        std::memcpy(&totalSize, p + 24, 4);
        std::memcpy(&chunkCount, p + 28, 4);

        if (totalSize != len) return false;
        if (chunkCount == 0 || chunkCount > 64) return false;

        const std::size_t headerBytes = 32u + static_cast<std::size_t>(chunkCount) * 4u;
        if (headerBytes > len) return false;

        bool foundPixelShaderChunk = false;
        for (std::uint32_t i = 0; i < chunkCount; ++i) {
            std::uint32_t chunkOff = 0;
            std::memcpy(&chunkOff, p + 32u + static_cast<std::size_t>(i) * 4u, 4);
            if (chunkOff < headerBytes || chunkOff > len - 8u) return false;

            std::uint32_t fourcc = 0;
            std::uint32_t chunkSize = 0;
            std::memcpy(&fourcc, p + chunkOff, 4);
            std::memcpy(&chunkSize, p + chunkOff + 4, 4);
            const std::size_t dataStart = static_cast<std::size_t>(chunkOff) + 8u;
            if (chunkSize > (len - dataStart)) return false;

            constexpr std::uint32_t kFourccShex = 0x58454853u;
            constexpr std::uint32_t kFourccShdr = 0x52444853u;
            if (fourcc == kFourccShex || fourcc == kFourccShdr) {
                if (chunkSize < 4u) return false;
                std::uint32_t verToken = 0;
                std::memcpy(&verToken, p + dataStart, 4);
                const std::uint32_t programType = (verToken >> 16) & 0xFFFFu;
                if (programType != 0u) return false;
                foundPixelShaderChunk = true;
            }
        }
        return foundPixelShaderChunk;
    }

    bool IsDummySwapChainDesc(const DXGI_SWAP_CHAIN_DESC* scDesc) noexcept
    {
        if (!scDesc) return false;
        const UINT w = scDesc->BufferDesc.Width;
        const UINT h = scDesc->BufferDesc.Height;
        // Overlay/Present-hook discovery tools (e.g. SkyLine) create throwaway 1x1 / 8x8 / 16x16
        // dummy swapchains to inspect IDXGISwapChain::Present. 0x0 means auto-size from HWND.
        return (w > 0 && w < 128) && (h > 0 && h < 128);
    }

    bool ShouldSkipAdapter(UINT vendorId, bool hasAmdxx64, bool allowAmdDxnavi) noexcept
    {
        constexpr UINT kVendorIdAmd = 0x1002u;
        return !allowAmdDxnavi && vendorId == kVendorIdAmd && hasAmdxx64;
    }

    bool Install(const Config& cfg)
    {
        g_cfg = cfg;
        if (!cfg.enabled) {
            Log("[AsyncPixelShader] disabled by INI");
            return false;
        }
        if (g_detoursInstalled) return true;
        g_mainThreadId.store(GetCurrentThreadId(), std::memory_order_release);

        wchar_t sysDir[MAX_PATH]{};
        const UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
        if (n == 0 || n >= MAX_PATH - 16) {
            Log("[AsyncPixelShader] GetSystemDirectoryW failed");
            return false;
        }
        const std::wstring d3dPath = std::wstring(sysDir, n) + L"\\d3d11.dll";
        HMODULE hSysD3d = LoadLibraryW(d3dPath.c_str());
        if (!hSysD3d) {
            Log("[AsyncPixelShader] failed to load %ls (err=%lu)", d3dPath.c_str(), GetLastError());
            return false;
        }
        g_sysD3d11Mod = hSysD3d;

        void* fnCreate = reinterpret_cast<void*>(GetProcAddress(hSysD3d, "D3D11CreateDevice"));
        void* fnCreateSc = reinterpret_cast<void*>(GetProcAddress(hSysD3d, "D3D11CreateDeviceAndSwapChain"));
        if (!fnCreate || !fnCreateSc) {
            Log("[AsyncPixelShader] System32 d3d11.dll missing create exports");
            return false;
        }

        std::uint8_t* tramp = detour::AllocNearbyPage(reinterpret_cast<std::uintptr_t>(fnCreate));
        if (!tramp) {
            Log("[AsyncPixelShader] AllocNearbyPage failed for System32 d3d11.dll");
            return false;
        }

        const auto r1 = detour::InstallExportDetour(
            fnCreate, &hk_D3D11CreateDevice, g_origCreateDevice, tramp);
        const auto r2 = detour::InstallExportDetour(
            fnCreateSc, &hk_D3D11CreateDeviceAndSwapChain, g_origCreateDeviceAndSwapChain,
            tramp + detour::kTrampolineSlotBytes);
        detour::SealTrampolinePage(tramp);

        if (r1.chainedExisting) {
            Log("[AsyncPixelShader] chained existing hook on D3D11CreateDevice (prev=0x%llX owner=%s)",
                static_cast<unsigned long long>(r1.chainedTarget),
                pe::DescribeAddressModule(reinterpret_cast<const void*>(r1.chainedTarget)).c_str());
        } else if (!r1.ok) {
            Log("[AsyncPixelShader] D3D11CreateDevice detour failed: %s", r1.error.c_str());
        }

        if (r2.chainedExisting) {
            Log("[AsyncPixelShader] chained existing hook on D3D11CreateDeviceAndSwapChain (prev=0x%llX owner=%s)",
                static_cast<unsigned long long>(r2.chainedTarget),
                pe::DescribeAddressModule(reinterpret_cast<const void*>(r2.chainedTarget)).c_str());
        } else if (!r2.ok) {
            Log("[AsyncPixelShader] D3D11CreateDeviceAndSwapChain detour failed: %s", r2.error.c_str());
        }

        g_detoursInstalled = r1.ok || r2.ok;
        Log("[AsyncPixelShader] installed on System32 d3d11.dll (CreateDevice=%d, CreateDeviceAndSwapChain=%d, threads=%d, maxQueuedMB=%u, allowAmdDxnavi=%d)",
            r1.ok ? 1 : 0, r2.ok ? 1 : 0, ResolveWorkerThreadCount(cfg.workerThreads), cfg.maxQueuedMB,
            cfg.allowAmdDxnavi ? 1 : 0);
        return g_detoursInstalled;
    }

    void OnDataLoaded()
    {
        DrainAndStopWorkers(true);
        const StatsSnapshot s = GetStats();
        Log("[AsyncPixelShader] SUMMARY at kDataLoaded: queued %llu, compiled %llu, failed %llu, "
            "syncFallback %llu (backpressure %llu), setShaderWaits %llu, syncQi %llu, "
            "priv(set %llu, get %llu, iface %llu, replayed %llu), enqueue %.3f s, drain %.3f s",
            static_cast<unsigned long long>(s.queued),
            static_cast<unsigned long long>(s.compiled),
            static_cast<unsigned long long>(s.failed),
            static_cast<unsigned long long>(s.syncFallback),
            static_cast<unsigned long long>(s.queueBackpressure),
            static_cast<unsigned long long>(s.setShaderWaits),
            static_cast<unsigned long long>(s.syncQi),
            static_cast<unsigned long long>(s.asyncSetPriv),
            static_cast<unsigned long long>(s.asyncGetPriv),
            static_cast<unsigned long long>(s.asyncSetPrivIface),
            static_cast<unsigned long long>(s.replayedPriv),
            s.enqueueNs / 1e9,
            s.drainNs / 1e9);
    }

    StatsSnapshot GetStats() noexcept
    {
        StatsSnapshot s{};
        s.queued = g_stats.queued.load(std::memory_order_relaxed);
        s.compiled = g_stats.compiled.load(std::memory_order_relaxed);
        s.failed = g_stats.failed.load(std::memory_order_relaxed);
        s.syncFallback = g_stats.syncFallback.load(std::memory_order_relaxed);
        s.queueBackpressure = g_stats.queueBackpressure.load(std::memory_order_relaxed);
        s.setShaderWaits = g_stats.setShaderWaits.load(std::memory_order_relaxed);
        s.syncQi = g_stats.syncQi.load(std::memory_order_relaxed);
        s.asyncSetPriv = g_stats.asyncSetPriv.load(std::memory_order_relaxed);
        s.asyncGetPriv = g_stats.asyncGetPriv.load(std::memory_order_relaxed);
        s.asyncSetPrivIface = g_stats.asyncSetPrivIface.load(std::memory_order_relaxed);
        s.replayedPriv = g_stats.replayedPriv.load(std::memory_order_relaxed);
        s.enqueueNs = g_stats.enqueueNs.load(std::memory_order_relaxed);
        s.drainNs = g_stats.drainNs.load(std::memory_order_relaxed);
        return s;
    }

    bool AttachDeviceForTesting(
        ID3D11Device* dev, ID3D11DeviceContext* ctx, const Config& cfg, bool requireSysD3d11)
    {
        {
            sync::SrwExclusiveGuard guard(g_queueLock);
            g_permanentlyClosed.store(false, std::memory_order_release);
        }
        if (!g_sysD3d11Mod) {
            wchar_t sysDir[MAX_PATH]{};
            const UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
            if (n > 0 && n < MAX_PATH - 16) {
                g_sysD3d11Mod = GetModuleHandleW((std::wstring(sysDir, n) + L"\\d3d11.dll").c_str());
                if (!g_sysD3d11Mod) g_sysD3d11Mod = LoadLibraryW((std::wstring(sysDir, n) + L"\\d3d11.dll").c_str());
            }
        }
        g_cfg = cfg;
        return HookDeviceInternal(dev, ctx, cfg, requireSysD3d11);
    }

    void DrainAndStopForTesting()
    {
        DrainAndStopWorkers(true);
    }

    void UnhookVtablesForTesting()
    {
        DrainAndStopWorkers(true);
        sync::SrwExclusiveGuard vtGuard(g_vtLock);
        const int dn = g_devVtCount.load(std::memory_order_relaxed);
        for (int i = 0; i < dn; ++i) {
            void** vt = g_devVts[i].vt;
            if (!vt) continue;
            DWORD old1 = 0;
            if (VirtualProtect(&vt[15], sizeof(void*), PAGE_READWRITE, &old1)) {
                InterlockedExchangePointer(&vt[15], reinterpret_cast<void*>(g_devVts[i].origCps));
                DWORD ignored = 0;
                VirtualProtect(&vt[15], sizeof(void*), old1, &ignored);
            }
            g_devVts[i] = {};
        }
        g_devVtCount.store(0, std::memory_order_release);
        for (int i = 0; i < kMaxApprovedDevices; ++i) g_approvedDevices[i] = nullptr;
        g_approvedDeviceCount.store(0, std::memory_order_release);
    }

    void ResetStatsForTesting() noexcept
    {
        g_stats.queued.store(0, std::memory_order_relaxed);
        g_stats.compiled.store(0, std::memory_order_relaxed);
        g_stats.failed.store(0, std::memory_order_relaxed);
        g_stats.syncFallback.store(0, std::memory_order_relaxed);
        g_stats.queueBackpressure.store(0, std::memory_order_relaxed);
        g_stats.setShaderWaits.store(0, std::memory_order_relaxed);
        g_stats.syncQi.store(0, std::memory_order_relaxed);
        g_stats.asyncSetPriv.store(0, std::memory_order_relaxed);
        g_stats.asyncGetPriv.store(0, std::memory_order_relaxed);
        g_stats.asyncSetPrivIface.store(0, std::memory_order_relaxed);
        g_stats.replayedPriv.store(0, std::memory_order_relaxed);
        g_stats.enqueueNs.store(0, std::memory_order_relaxed);
        g_stats.drainNs.store(0, std::memory_order_relaxed);
    }
}  // namespace asyncshader::async_ps
