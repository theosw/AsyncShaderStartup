#include "async_pixel_shader/async_pixel_shader.h"

#include <d3d11_1.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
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

    // {A3B89120-5D7C-4F10-9C61-4E2A7F8D1101}
    const GUID kGuidRaw = { 0xa3b89120, 0x5d7c, 0x4f10, { 0x9c, 0x61, 0x4e, 0x2a, 0x7f, 0x8d, 0x11, 0x01 } };
    // {A3B89120-5D7C-4F10-9C61-4E2A7F8D1102}
    const GUID kGuidIface = { 0xa3b89120, 0x5d7c, 0x4f10, { 0x9c, 0x61, 0x4e, 0x2a, 0x7f, 0x8d, 0x11, 0x02 } };
    // {A3B89120-5D7C-4F10-9C61-4E2A7F8D1103}
    const GUID kGuidMissing = { 0xa3b89120, 0x5d7c, 0x4f10, { 0x9c, 0x61, 0x4e, 0x2a, 0x7f, 0x8d, 0x11, 0x03 } };

    std::atomic<int> g_livePrivObjs{ 0 };

    class TrackedUnknown final : public IUnknown
    {
    public:
        explicit TrackedUnknown(std::uint32_t tagValue) : tag(tagValue)
        {
            g_livePrivObjs.fetch_add(1, std::memory_order_relaxed);
        }
        ~TrackedUnknown()
        {
            g_livePrivObjs.fetch_sub(1, std::memory_order_relaxed);
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
        {
            if (!ppv) return E_POINTER;
            if (riid == __uuidof(IUnknown)) {
                AddRef();
                *ppv = static_cast<IUnknown*>(this);
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override
        {
            return m_refs.fetch_add(1, std::memory_order_relaxed) + 1;
        }
        ULONG STDMETHODCALLTYPE Release() override
        {
            const ULONG n = m_refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (n == 0) delete this;
            return n;
        }

        std::uint32_t tag = 0;

    private:
        std::atomic<ULONG> m_refs{ 1 };
    };

    // Minimal proxy device mimicking ReShade's ID3D11Device wrapper:
    // CreateBuffer delegates directly to inner real device so tmpBuf->GetDevice() returns inner.
    class FakeProxyDevice final : public ID3D11Device
    {
    public:
        explicit FakeProxyDevice(ID3D11Device* inner) : m_inner(inner)
        {
            if (m_inner) m_inner->AddRef();
        }
        ~FakeProxyDevice()
        {
            if (m_inner) m_inner->Release();
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
        {
            if (hideDxgiDevice && riid == __uuidof(IDXGIDevice)) {
                if (ppv) *ppv = nullptr;
                return E_NOINTERFACE;
            }
            return m_inner->QueryInterface(riid, ppv);
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return m_refs.fetch_add(1, std::memory_order_relaxed) + 1; }
        ULONG STDMETHODCALLTYPE Release() override
        {
            const ULONG n = m_refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (n == 0) delete this;
            return n;
        }
        HRESULT STDMETHODCALLTYPE CreateBuffer(const D3D11_BUFFER_DESC* d, const D3D11_SUBRESOURCE_DATA* s, ID3D11Buffer** b) override
        {
            return m_inner->CreateBuffer(d, s, b);
        }
        HRESULT STDMETHODCALLTYPE CreateTexture1D(const D3D11_TEXTURE1D_DESC* a, const D3D11_SUBRESOURCE_DATA* b, ID3D11Texture1D** c) override { return m_inner->CreateTexture1D(a, b, c); }
        HRESULT STDMETHODCALLTYPE CreateTexture2D(const D3D11_TEXTURE2D_DESC* a, const D3D11_SUBRESOURCE_DATA* b, ID3D11Texture2D** c) override { return m_inner->CreateTexture2D(a, b, c); }
        HRESULT STDMETHODCALLTYPE CreateTexture3D(const D3D11_TEXTURE3D_DESC* a, const D3D11_SUBRESOURCE_DATA* b, ID3D11Texture3D** c) override { return m_inner->CreateTexture3D(a, b, c); }
        HRESULT STDMETHODCALLTYPE CreateShaderResourceView(ID3D11Resource* a, const D3D11_SHADER_RESOURCE_VIEW_DESC* b, ID3D11ShaderResourceView** c) override { return m_inner->CreateShaderResourceView(a, b, c); }
        HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D11Resource* a, const D3D11_UNORDERED_ACCESS_VIEW_DESC* b, ID3D11UnorderedAccessView** c) override { return m_inner->CreateUnorderedAccessView(a, b, c); }
        HRESULT STDMETHODCALLTYPE CreateRenderTargetView(ID3D11Resource* a, const D3D11_RENDER_TARGET_VIEW_DESC* b, ID3D11RenderTargetView** c) override { return m_inner->CreateRenderTargetView(a, b, c); }
        HRESULT STDMETHODCALLTYPE CreateDepthStencilView(ID3D11Resource* a, const D3D11_DEPTH_STENCIL_VIEW_DESC* b, ID3D11DepthStencilView** c) override { return m_inner->CreateDepthStencilView(a, b, c); }
        HRESULT STDMETHODCALLTYPE CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC* a, UINT b, const void* c, SIZE_T d, ID3D11InputLayout** e) override { return m_inner->CreateInputLayout(a, b, c, d, e); }
        HRESULT STDMETHODCALLTYPE CreateVertexShader(const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11VertexShader** d) override { return m_inner->CreateVertexShader(a, b, c, d); }
        HRESULT STDMETHODCALLTYPE CreateGeometryShader(const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11GeometryShader** d) override { return m_inner->CreateGeometryShader(a, b, c, d); }
        HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput(const void* a, SIZE_T b, const D3D11_SO_DECLARATION_ENTRY* c, UINT d, const UINT* e, UINT f, UINT g, ID3D11ClassLinkage* h, ID3D11GeometryShader** i) override { return m_inner->CreateGeometryShaderWithStreamOutput(a, b, c, d, e, f, g, h, i); }
        HRESULT STDMETHODCALLTYPE CreatePixelShader(const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11PixelShader** d) override
        {
            proxyCreatePsCalls.fetch_add(1, std::memory_order_relaxed);
            return m_inner->CreatePixelShader(a, b, c, d);
        }
        HRESULT STDMETHODCALLTYPE CreateHullShader(const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11HullShader** d) override { return m_inner->CreateHullShader(a, b, c, d); }
        HRESULT STDMETHODCALLTYPE CreateDomainShader(const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11DomainShader** d) override { return m_inner->CreateDomainShader(a, b, c, d); }
        HRESULT STDMETHODCALLTYPE CreateComputeShader(const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11ComputeShader** d) override { return m_inner->CreateComputeShader(a, b, c, d); }
        HRESULT STDMETHODCALLTYPE CreateClassLinkage(ID3D11ClassLinkage** a) override { return m_inner->CreateClassLinkage(a); }
        HRESULT STDMETHODCALLTYPE CreateBlendState(const D3D11_BLEND_DESC* a, ID3D11BlendState** b) override { return m_inner->CreateBlendState(a, b); }
        HRESULT STDMETHODCALLTYPE CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC* a, ID3D11DepthStencilState** b) override { return m_inner->CreateDepthStencilState(a, b); }
        HRESULT STDMETHODCALLTYPE CreateRasterizerState(const D3D11_RASTERIZER_DESC* a, ID3D11RasterizerState** b) override { return m_inner->CreateRasterizerState(a, b); }
        HRESULT STDMETHODCALLTYPE CreateSamplerState(const D3D11_SAMPLER_DESC* a, ID3D11SamplerState** b) override { return m_inner->CreateSamplerState(a, b); }
        HRESULT STDMETHODCALLTYPE CreateQuery(const D3D11_QUERY_DESC* a, ID3D11Query** b) override { return m_inner->CreateQuery(a, b); }
        HRESULT STDMETHODCALLTYPE CreatePredicate(const D3D11_QUERY_DESC* a, ID3D11Predicate** b) override { return m_inner->CreatePredicate(a, b); }
        HRESULT STDMETHODCALLTYPE CreateCounter(const D3D11_COUNTER_DESC* a, ID3D11Counter** b) override { return m_inner->CreateCounter(a, b); }
        HRESULT STDMETHODCALLTYPE CreateDeferredContext(UINT a, ID3D11DeviceContext** b) override { return m_inner->CreateDeferredContext(a, b); }
        HRESULT STDMETHODCALLTYPE OpenSharedResource(HANDLE a, REFIID b, void** c) override { return m_inner->OpenSharedResource(a, b, c); }
        HRESULT STDMETHODCALLTYPE CheckFormatSupport(DXGI_FORMAT a, UINT* b) override { return m_inner->CheckFormatSupport(a, b); }
        HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(DXGI_FORMAT a, UINT b, UINT* c) override { return m_inner->CheckMultisampleQualityLevels(a, b, c); }
        void STDMETHODCALLTYPE CheckCounterInfo(D3D11_COUNTER_INFO* a) override { m_inner->CheckCounterInfo(a); }
        HRESULT STDMETHODCALLTYPE CheckCounter(const D3D11_COUNTER_DESC* a, D3D11_COUNTER_TYPE* b, UINT* c, LPSTR d, UINT* e, LPSTR f, UINT* g, LPSTR h, UINT* i) override { return m_inner->CheckCounter(a, b, c, d, e, f, g, h, i); }
        HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D11_FEATURE a, void* b, UINT c) override { return m_inner->CheckFeatureSupport(a, b, c); }
        HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID a, UINT* b, void* c) override { return m_inner->GetPrivateData(a, b, c); }
        HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID a, UINT b, const void* c) override { return m_inner->SetPrivateData(a, b, c); }
        HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID a, const IUnknown* b) override { return m_inner->SetPrivateDataInterface(a, b); }
        D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override { return m_inner->GetFeatureLevel(); }
        UINT STDMETHODCALLTYPE GetCreationFlags() override { return m_inner->GetCreationFlags(); }
        HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override { return m_inner->GetDeviceRemovedReason(); }
        void STDMETHODCALLTYPE GetImmediateContext(ID3D11DeviceContext** a) override { m_inner->GetImmediateContext(a); }
        HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT a) override { return m_inner->SetExceptionMode(a); }
        UINT STDMETHODCALLTYPE GetExceptionMode() override { return m_inner->GetExceptionMode(); }

        std::atomic<int> proxyCreatePsCalls{ 0 };
        DWORD expectedMainThreadId = 0;
        std::atomic<int> wrongThreadCalls{ 0 };
        bool hideDxgiDevice = false;

    private:
        ID3D11Device* m_inner = nullptr;
        std::atomic<ULONG> m_refs{ 1 };
    };

    // Wraps an ID3D11Buffer and overrides GetDevice() to return the proxy device, reproducing
    // ReShade dxgi.dll's ID3D11DeviceChild::GetDevice hook (which defeats Strategy 1 buffer unwrap).
    class ReShadeLikeProxyBuffer final : public ID3D11Buffer
    {
    public:
        ReShadeLikeProxyBuffer(ID3D11Buffer* inner, ID3D11Device* proxyDev)
            : m_inner(inner), m_proxyDev(proxyDev)
        {
            if (m_inner) m_inner->AddRef();
            if (m_proxyDev) m_proxyDev->AddRef();
        }
        ~ReShadeLikeProxyBuffer()
        {
            if (m_inner) m_inner->Release();
            if (m_proxyDev) m_proxyDev->Release();
        }
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override { return m_inner->QueryInterface(riid, ppv); }
        ULONG STDMETHODCALLTYPE AddRef() override { return m_refs.fetch_add(1, std::memory_order_relaxed) + 1; }
        ULONG STDMETHODCALLTYPE Release() override
        {
            const ULONG n = m_refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (n == 0) delete this;
            return n;
        }
        void STDMETHODCALLTYPE GetDevice(ID3D11Device** ppDevice) override
        {
            if (!ppDevice) return;
            *ppDevice = m_proxyDev;
            if (m_proxyDev) m_proxyDev->AddRef();
        }
        HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID a, UINT* b, void* c) override { return m_inner->GetPrivateData(a, b, c); }
        HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID a, UINT b, const void* c) override { return m_inner->SetPrivateData(a, b, c); }
        HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID a, const IUnknown* b) override { return m_inner->SetPrivateDataInterface(a, b); }
        void STDMETHODCALLTYPE GetType(D3D11_RESOURCE_DIMENSION* a) override { m_inner->GetType(a); }
        void STDMETHODCALLTYPE SetEvictionPriority(UINT a) override { m_inner->SetEvictionPriority(a); }
        UINT STDMETHODCALLTYPE GetEvictionPriority() override { return m_inner->GetEvictionPriority(); }
        void STDMETHODCALLTYPE GetDesc(D3D11_BUFFER_DESC* a) override { m_inner->GetDesc(a); }

    private:
        ID3D11Buffer* m_inner = nullptr;
        ID3D11Device* m_proxyDev = nullptr;
        std::atomic<ULONG> m_refs{ 1 };
    };

    // Mimics ReShade dxgi.dll: CreateBuffer returns a buffer whose GetDevice() returns THIS proxy,
    // forcing AsyncPixelShader Strategy 2 (CreatePixelShader probe) to unwrap to System32 CDevice.
    class ReShadeLikeProxyDevice final : public ID3D11Device
    {
    public:
        explicit ReShadeLikeProxyDevice(ID3D11Device* inner) : m_inner(inner)
        {
            if (m_inner) m_inner->AddRef();
            expectedMainThreadId = GetCurrentThreadId();
        }
        ~ReShadeLikeProxyDevice()
        {
            if (m_inner) m_inner->Release();
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override { return m_inner->QueryInterface(riid, ppv); }
        ULONG STDMETHODCALLTYPE AddRef() override { return m_refs.fetch_add(1, std::memory_order_relaxed) + 1; }
        ULONG STDMETHODCALLTYPE Release() override
        {
            const ULONG n = m_refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (n == 0) delete this;
            return n;
        }
        HRESULT STDMETHODCALLTYPE CreateBuffer(const D3D11_BUFFER_DESC* d, const D3D11_SUBRESOURCE_DATA* s, ID3D11Buffer** b) override
        {
            ID3D11Buffer* rawBuf = nullptr;
            const HRESULT hr = m_inner->CreateBuffer(d, s, &rawBuf);
            if (SUCCEEDED(hr) && rawBuf && b) {
                *b = new ReShadeLikeProxyBuffer(rawBuf, this);
                rawBuf->Release();
            } else if (b) {
                *b = rawBuf;
            }
            return hr;
        }
        HRESULT STDMETHODCALLTYPE CreateTexture1D(const D3D11_TEXTURE1D_DESC* a, const D3D11_SUBRESOURCE_DATA* b, ID3D11Texture1D** c) override { return m_inner->CreateTexture1D(a, b, c); }
        HRESULT STDMETHODCALLTYPE CreateTexture2D(const D3D11_TEXTURE2D_DESC* a, const D3D11_SUBRESOURCE_DATA* b, ID3D11Texture2D** c) override { return m_inner->CreateTexture2D(a, b, c); }
        HRESULT STDMETHODCALLTYPE CreateTexture3D(const D3D11_TEXTURE3D_DESC* a, const D3D11_SUBRESOURCE_DATA* b, ID3D11Texture3D** c) override { return m_inner->CreateTexture3D(a, b, c); }
        HRESULT STDMETHODCALLTYPE CreateShaderResourceView(ID3D11Resource* a, const D3D11_SHADER_RESOURCE_VIEW_DESC* b, ID3D11ShaderResourceView** c) override { return m_inner->CreateShaderResourceView(a, b, c); }
        HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D11Resource* a, const D3D11_UNORDERED_ACCESS_VIEW_DESC* b, ID3D11UnorderedAccessView** c) override { return m_inner->CreateUnorderedAccessView(a, b, c); }
        HRESULT STDMETHODCALLTYPE CreateRenderTargetView(ID3D11Resource* a, const D3D11_RENDER_TARGET_VIEW_DESC* b, ID3D11RenderTargetView** c) override { return m_inner->CreateRenderTargetView(a, b, c); }
        HRESULT STDMETHODCALLTYPE CreateDepthStencilView(ID3D11Resource* a, const D3D11_DEPTH_STENCIL_VIEW_DESC* b, ID3D11DepthStencilView** c) override { return m_inner->CreateDepthStencilView(a, b, c); }
        HRESULT STDMETHODCALLTYPE CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC* a, UINT b, const void* c, SIZE_T d, ID3D11InputLayout** e) override { return m_inner->CreateInputLayout(a, b, c, d, e); }
        HRESULT STDMETHODCALLTYPE CreateVertexShader(const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11VertexShader** d) override { return m_inner->CreateVertexShader(a, b, c, d); }
        HRESULT STDMETHODCALLTYPE CreateGeometryShader(const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11GeometryShader** d) override { return m_inner->CreateGeometryShader(a, b, c, d); }
        HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput(const void* a, SIZE_T b, const D3D11_SO_DECLARATION_ENTRY* c, UINT d, const UINT* e, UINT f, UINT g, ID3D11ClassLinkage* h, ID3D11GeometryShader** i) override { return m_inner->CreateGeometryShaderWithStreamOutput(a, b, c, d, e, f, g, h, i); }
        HRESULT STDMETHODCALLTYPE CreatePixelShader(const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11PixelShader** d) override
        {
            if (GetCurrentThreadId() != expectedMainThreadId) {
                wrongThreadCalls.fetch_add(1, std::memory_order_relaxed);
            }
            proxyCreatePsCalls.fetch_add(1, std::memory_order_relaxed);
            return m_inner->CreatePixelShader(a, b, c, d);
        }
        HRESULT STDMETHODCALLTYPE CreateHullShader(const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11HullShader** d) override { return m_inner->CreateHullShader(a, b, c, d); }
        HRESULT STDMETHODCALLTYPE CreateDomainShader(const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11DomainShader** d) override { return m_inner->CreateDomainShader(a, b, c, d); }
        HRESULT STDMETHODCALLTYPE CreateComputeShader(const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11ComputeShader** d) override { return m_inner->CreateComputeShader(a, b, c, d); }
        HRESULT STDMETHODCALLTYPE CreateClassLinkage(ID3D11ClassLinkage** a) override { return m_inner->CreateClassLinkage(a); }
        HRESULT STDMETHODCALLTYPE CreateBlendState(const D3D11_BLEND_DESC* a, ID3D11BlendState** b) override { return m_inner->CreateBlendState(a, b); }
        HRESULT STDMETHODCALLTYPE CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC* a, ID3D11DepthStencilState** b) override { return m_inner->CreateDepthStencilState(a, b); }
        HRESULT STDMETHODCALLTYPE CreateRasterizerState(const D3D11_RASTERIZER_DESC* a, ID3D11RasterizerState** b) override { return m_inner->CreateRasterizerState(a, b); }
        HRESULT STDMETHODCALLTYPE CreateSamplerState(const D3D11_SAMPLER_DESC* a, ID3D11SamplerState** b) override { return m_inner->CreateSamplerState(a, b); }
        HRESULT STDMETHODCALLTYPE CreateQuery(const D3D11_QUERY_DESC* a, ID3D11Query** b) override { return m_inner->CreateQuery(a, b); }
        HRESULT STDMETHODCALLTYPE CreatePredicate(const D3D11_QUERY_DESC* a, ID3D11Predicate** b) override { return m_inner->CreatePredicate(a, b); }
        HRESULT STDMETHODCALLTYPE CreateCounter(const D3D11_COUNTER_DESC* a, ID3D11Counter** b) override { return m_inner->CreateCounter(a, b); }
        HRESULT STDMETHODCALLTYPE CreateDeferredContext(UINT a, ID3D11DeviceContext** b) override { return m_inner->CreateDeferredContext(a, b); }
        HRESULT STDMETHODCALLTYPE OpenSharedResource(HANDLE a, REFIID b, void** c) override { return m_inner->OpenSharedResource(a, b, c); }
        HRESULT STDMETHODCALLTYPE CheckFormatSupport(DXGI_FORMAT a, UINT* b) override { return m_inner->CheckFormatSupport(a, b); }
        HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(DXGI_FORMAT a, UINT b, UINT* c) override { return m_inner->CheckMultisampleQualityLevels(a, b, c); }
        void STDMETHODCALLTYPE CheckCounterInfo(D3D11_COUNTER_INFO* a) override { m_inner->CheckCounterInfo(a); }
        HRESULT STDMETHODCALLTYPE CheckCounter(const D3D11_COUNTER_DESC* a, D3D11_COUNTER_TYPE* b, UINT* c, LPSTR d, UINT* e, LPSTR f, UINT* g, LPSTR h, UINT* i) override { return m_inner->CheckCounter(a, b, c, d, e, f, g, h, i); }
        HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D11_FEATURE a, void* b, UINT c) override { return m_inner->CheckFeatureSupport(a, b, c); }
        HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID a, UINT* b, void* c) override { return m_inner->GetPrivateData(a, b, c); }
        HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID a, UINT b, const void* c) override { return m_inner->SetPrivateData(a, b, c); }
        HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID a, const IUnknown* b) override { return m_inner->SetPrivateDataInterface(a, b); }
        D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override { return m_inner->GetFeatureLevel(); }
        UINT STDMETHODCALLTYPE GetCreationFlags() override { return m_inner->GetCreationFlags(); }
        HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override { return m_inner->GetDeviceRemovedReason(); }
        void STDMETHODCALLTYPE GetImmediateContext(ID3D11DeviceContext** a) override { m_inner->GetImmediateContext(a); }
        HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT a) override { return m_inner->SetExceptionMode(a); }
        UINT STDMETHODCALLTYPE GetExceptionMode() override { return m_inner->GetExceptionMode(); }

        std::atomic<int> proxyCreatePsCalls{ 0 };
        DWORD expectedMainThreadId = 0;
        std::atomic<int> wrongThreadCalls{ 0 };

    private:
        ID3D11Device* m_inner = nullptr;
        std::atomic<ULONG> m_refs{ 1 };
    };

    bool CompileHlsl(const char* src, const char* entry, const char* target, std::vector<std::uint8_t>& out)
    {
        ID3DBlob* code = nullptr;
        ID3DBlob* err = nullptr;
        const HRESULT hr = D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr, entry, target, 0, 0, &code, &err);
        if (err) err->Release();
        if (FAILED(hr) || !code) return false;
        out.assign(
            static_cast<const std::uint8_t*>(code->GetBufferPointer()),
            static_cast<const std::uint8_t*>(code->GetBufferPointer()) + code->GetBufferSize());
        code->Release();
        return true;
    }

    void TestDxbcValidation(const std::vector<std::uint8_t>& validPsDxbc, const std::vector<std::uint8_t>& validVsDxbc)
    {
        CHECK(asyncshader::async_ps::IsValidDxbcContainer(validPsDxbc.data(), validPsDxbc.size()));
        CHECK(!asyncshader::async_ps::IsValidDxbcContainer(validVsDxbc.data(), validVsDxbc.size()));  // VS rejected!
        CHECK(!asyncshader::async_ps::IsValidDxbcContainer(nullptr, 100));
        CHECK(!asyncshader::async_ps::IsValidDxbcContainer(validPsDxbc.data(), 16));

        auto badMagic = validPsDxbc;
        badMagic[0] = 'X';
        CHECK(!asyncshader::async_ps::IsValidDxbcContainer(badMagic.data(), badMagic.size()));

        auto badSize = validPsDxbc;
        std::uint32_t wrongLen = static_cast<std::uint32_t>(badSize.size() + 4);
        std::memcpy(badSize.data() + 24, &wrongLen, 4);
        CHECK(!asyncshader::async_ps::IsValidDxbcContainer(badSize.data(), badSize.size()));

        auto badChunkCount = validPsDxbc;
        std::uint32_t zero = 0;
        std::memcpy(badChunkCount.data() + 28, &zero, 4);
        CHECK(!asyncshader::async_ps::IsValidDxbcContainer(badChunkCount.data(), badChunkCount.size()));

        auto badChunkOff = validPsDxbc;
        std::uint32_t oob = 0xFFFFFFF0u;
        std::memcpy(badChunkOff.data() + 32, &oob, 4);
        CHECK(!asyncshader::async_ps::IsValidDxbcContainer(badChunkOff.data(), badChunkOff.size()));
    }

    void TestAdapterSkipPolicy()
    {
        // AMD DXNAVI (VendorId 0x1002 + amdxx64.dll) is skipped unless AllowAmdDxnavi=1.
        CHECK(asyncshader::async_ps::ShouldSkipAdapter(0x1002u, true, false));
        CHECK(!asyncshader::async_ps::ShouldSkipAdapter(0x1002u, true, true));

        // Legacy AMD (atidxx64.dll without amdxx64.dll) is not skipped.
        CHECK(!asyncshader::async_ps::ShouldSkipAdapter(0x1002u, false, false));

        // NVIDIA (including Ryzen iGPU + RTX where amdxx64.dll may be loaded in-process) is never skipped.
        CHECK(!asyncshader::async_ps::ShouldSkipAdapter(0x10DEu, true, false));
        CHECK(!asyncshader::async_ps::ShouldSkipAdapter(0x10DEu, false, false));

        // Intel and WARP adapters are never skipped.
        CHECK(!asyncshader::async_ps::ShouldSkipAdapter(0x8086u, true, false));
        CHECK(!asyncshader::async_ps::ShouldSkipAdapter(0x1414u, true, false));
    }

    void TestWarpAsyncPipeline(
        ID3D11Device* dev, ID3D11DeviceContext* ctx,
        const std::vector<std::uint8_t>& vsDxbc,
        const std::vector<std::vector<std::uint8_t>>& psDxbcList,
        const std::vector<std::uint8_t>& ps93Dxbc)
    {
        asyncshader::async_ps::ResetStatsForTesting();
        asyncshader::async_ps::Config cfg{};
        cfg.enabled = true;
        cfg.workerThreads = 4;
        cfg.maxQueuedMB = 64;

        CHECK(asyncshader::async_ps::AttachDeviceForTesting(dev, ctx, cfg, true));

        // 1. Concurrent compile + immediate SetPrivateData/GetPrivateData/SetPrivateDataInterface
        constexpr int kCount = 64;
        std::vector<ID3D11PixelShader*> shaders(kCount, nullptr);
        for (int i = 0; i < kCount; ++i) {
            const auto& bc = psDxbcList[static_cast<std::size_t>(i) % psDxbcList.size()];
            const HRESULT hr = dev->CreatePixelShader(bc.data(), bc.size(), nullptr, &shaders[i]);
            CHECK(SUCCEEDED(hr) && shaders[i] != nullptr);

            const std::uint32_t payload = 0xCAFE0000u + static_cast<std::uint32_t>(i);
            CHECK(SUCCEEDED(shaders[i]->SetPrivateData(kGuidRaw, sizeof(payload), &payload)));

            auto* obj = new TrackedUnknown(static_cast<std::uint32_t>(i));
            CHECK(SUCCEEDED(shaders[i]->SetPrivateDataInterface(kGuidIface, obj)));
            obj->Release();  // shader owns the sole remaining ref

            // Immediate GetPrivateData while shader may still be pending or just compiled
            UINT sz = 0;
            CHECK(SUCCEEDED(shaders[i]->GetPrivateData(kGuidRaw, &sz, nullptr)));
            CHECK(sz == sizeof(payload));

            UINT tooSmall = 2;
            std::uint16_t dummy = 0;
            CHECK(shaders[i]->GetPrivateData(kGuidRaw, &tooSmall, &dummy) == DXGI_ERROR_MORE_DATA);
            CHECK(tooSmall == sizeof(payload));

            std::uint32_t gotVal = 0;
            sz = sizeof(gotVal);
            CHECK(SUCCEEDED(shaders[i]->GetPrivateData(kGuidRaw, &sz, &gotVal)));
            CHECK(gotVal == payload);

            IUnknown* gotUnk = nullptr;
            sz = sizeof(gotUnk);
            CHECK(SUCCEEDED(shaders[i]->GetPrivateData(kGuidIface, &sz, &gotUnk)));
            CHECK(gotUnk != nullptr);
            if (gotUnk) {
                CHECK(static_cast<TrackedUnknown*>(gotUnk)->tag == static_cast<std::uint32_t>(i));
                gotUnk->Release();
            }

            sz = sizeof(gotVal);
            CHECK(shaders[i]->GetPrivateData(kGuidMissing, &sz, &gotVal) == DXGI_ERROR_NOT_FOUND);
        }

        // 2. Test invalid bytecode fallback while async is active
        const std::uint8_t bogus[] = { 'D', 'X', 'B', 'C', 1, 2, 3, 4, 5, 6, 7, 8 };
        ID3D11PixelShader* badPs = nullptr;
        CHECK(FAILED(dev->CreatePixelShader(bogus, sizeof(bogus), nullptr, &badPs)));
        CHECK(badPs == nullptr);

        // 3. Test immediate context PSSetShader unwrap + PSGetShader identity & private-data replay
        ctx->PSSetShader(shaders[0], nullptr, 0);
        ID3D11PixelShader* boundPs = nullptr;
        ctx->PSGetShader(&boundPs, nullptr, nullptr);
        CHECK(boundPs != nullptr);
        CHECK(boundPs != shaders[0]);  // Must be the unwrapped real D3D11 CDevice pixel shader!
        if (boundPs) {
            std::uint32_t replayedRaw = 0;
            UINT sz = sizeof(replayedRaw);
            CHECK(SUCCEEDED(boundPs->GetPrivateData(kGuidRaw, &sz, &replayedRaw)));
            CHECK(replayedRaw == 0xCAFE0000u);

            IUnknown* replayedUnk = nullptr;
            sz = sizeof(replayedUnk);
            CHECK(SUCCEEDED(boundPs->GetPrivateData(kGuidIface, &sz, &replayedUnk)));
            CHECK(replayedUnk != nullptr);
            if (replayedUnk) {
                CHECK(static_cast<TrackedUnknown*>(replayedUnk)->tag == 0u);
                replayedUnk->Release();
            }
            boundPs->Release();
        }
        ctx->PSSetShader(nullptr, nullptr, 0);

        // 4. Regression tests for C1/H1/H2 + v1.0.3 lazy CContext::UpdateVTables() fix:
        //    - SetMultithreadProtected(TRUE/FALSE) must NOT wipe PSSetShader unwrap, INCLUDING
        //      on the 2nd+ call after d3d11.dll's lazy CContext::UpdateVTables() rewrites
        //      ctx->vtable[9] from the one-shot thunk to VT[2][9] (0x158760), and when a
        //      non-PSSetShader call (e.g. VSSetShader, like ReShade Present) triggers the flip first.
        //    - SwapDeviceContextState across FL 11_0 / 10_1 / 9_3 (both MT=FALSE and MT=TRUE,
        //      with priming calls) must all unwrap.
        //    - 20 created/destroyed CreateDeferredContext & CreateDeferredContext1 instances must all unwrap
        //    - A separate SINGLETHREADED device on the shared CDevice vtable must stay synchronous
        ID3D11PixelShader* ps93Proxy = nullptr;
        CHECK(SUCCEEDED(dev->CreatePixelShader(ps93Dxbc.data(), ps93Dxbc.size(), nullptr, &ps93Proxy)) &&
              ps93Proxy != nullptr);

        ID3D11Multithread* mt = nullptr;
        const bool hasMt =
            SUCCEEDED(ctx->QueryInterface(__uuidof(ID3D11Multithread), reinterpret_cast<void**>(&mt))) && mt;
        if (hasMt) {
            // 4a. SetMultithreadProtected(TRUE): 1st call hits lazy thunk -> flips vtable[9] to VT[2][9],
            //     2nd call hits VT[2][9] directly (exact Cookem / ReShade crash path in <= 1.0.2).
            mt->SetMultithreadProtected(TRUE);
            void* const pssMtThunk = (*reinterpret_cast<void***>(ctx))[9];
            ctx->PSSetShader(shaders[2], nullptr, 0);
            void* const pssMtResolved = (*reinterpret_cast<void***>(ctx))[9];
            CHECK(pssMtResolved != pssMtThunk);  // Confirm test actually exercised d3d11 lazy vtable flip
            ID3D11PixelShader* mtBound1 = nullptr;
            ctx->PSGetShader(&mtBound1, nullptr, nullptr);
            CHECK(mtBound1 != nullptr && mtBound1 != shaders[2]);
            if (mtBound1) mtBound1->Release();

            // 2nd call directly through resolved VT[2][9]:
            ctx->PSSetShader(shaders[3], nullptr, 0);
            ID3D11PixelShader* mtBound2 = nullptr;
            ctx->PSGetShader(&mtBound2, nullptr, nullptr);
            CHECK(mtBound2 != nullptr && mtBound2 != shaders[3]);
            if (mtBound2) mtBound2->Release();

            // 4b. ReShade Present() sequence: enable MT=TRUE, issue a NON-PSSetShader call
            //     (VSSetShader) to flip vtable[9] to VT[2][9] BEFORE the first PSSetShader call.
            mt->SetMultithreadProtected(FALSE);
            mt->SetMultithreadProtected(TRUE);
            ctx->VSSetShader(nullptr, nullptr, 0);
            CHECK((*reinterpret_cast<void***>(ctx))[9] == pssMtResolved);
            ctx->PSSetShader(shaders[4], nullptr, 0);
            ID3D11PixelShader* mtBound3 = nullptr;
            ctx->PSGetShader(&mtBound3, nullptr, nullptr);
            CHECK(mtBound3 != nullptr && mtBound3 != shaders[4]);
            if (mtBound3) mtBound3->Release();

            // 4c. SetMultithreadProtected(FALSE): both 1st (thunk) and 2nd (resolved) calls must unwrap.
            mt->SetMultithreadProtected(FALSE);
            ctx->PSSetShader(shaders[5], nullptr, 0);
            ID3D11PixelShader* nonMtBound1 = nullptr;
            ctx->PSGetShader(&nonMtBound1, nullptr, nullptr);
            CHECK(nonMtBound1 != nullptr && nonMtBound1 != shaders[5]);
            if (nonMtBound1) nonMtBound1->Release();

            ctx->PSSetShader(shaders[6], nullptr, 0);
            ID3D11PixelShader* nonMtBound2 = nullptr;
            ctx->PSGetShader(&nonMtBound2, nullptr, nullptr);
            CHECK(nonMtBound2 != nullptr && nonMtBound2 != shaders[6]);
            if (nonMtBound2) nonMtBound2->Release();
            ctx->PSSetShader(nullptr, nullptr, 0);
        }

        ID3D11Device1* dev1 = nullptr;
        if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void**>(&dev1))) && dev1) {
            ID3D11DeviceContext1* ctx1 = nullptr;
            if (SUCCEEDED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&ctx1))) && ctx1) {
                constexpr D3D_FEATURE_LEVEL kSwapFls[3] = {
                    D3D_FEATURE_LEVEL_11_0,
                    D3D_FEATURE_LEVEL_10_1,
                    D3D_FEATURE_LEVEL_9_3,
                };
                for (D3D_FEATURE_LEVEL swapFl : kSwapFls) {
                    ID3DDeviceContextState* stateObj = nullptr;
                    if (FAILED(dev1->CreateDeviceContextState(
                            0, &swapFl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, &stateObj)) ||
                        !stateObj) {
                        continue;
                    }
                    for (int mtMode = 0; mtMode <= (hasMt ? 1 : 0); ++mtMode) {
                        if (hasMt) {
                            mt->SetMultithreadProtected(mtMode != 0 ? TRUE : FALSE);
                        }
                        ID3DDeviceContextState* prevState = nullptr;
                        ctx1->SwapDeviceContextState(stateObj, &prevState);
                        // Prime context to resolve any lazy vtable transition, then bind ps_4_0_level_9_3 proxy.
                        ctx->VSSetShader(nullptr, nullptr, 0);
                        ctx->PSSetShader(ps93Proxy, nullptr, 0);
                        ID3D11PixelShader* swapBound = nullptr;
                        ctx->PSGetShader(&swapBound, nullptr, nullptr);
                        CHECK(swapBound != nullptr && swapBound != ps93Proxy);
                        if (swapBound) swapBound->Release();
                        ctx->PSSetShader(nullptr, nullptr, 0);
                        if (prevState) {
                            ctx1->SwapDeviceContextState(prevState, nullptr);
                            ctx->VSSetShader(nullptr, nullptr, 0);
                            ctx->PSSetShader(shaders[4], nullptr, 0);
                            ID3D11PixelShader* restBound = nullptr;
                            ctx->PSGetShader(&restBound, nullptr, nullptr);
                            CHECK(restBound != nullptr && restBound != shaders[4]);
                            if (restBound) restBound->Release();
                            ctx->PSSetShader(nullptr, nullptr, 0);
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

            // 20 deferred contexts (> old 16-slot limit, including CreateDeferredContext1)
            for (int d = 0; d < 20; ++d) {
                ID3D11DeviceContext1* def1 = nullptr;
                CHECK(SUCCEEDED(dev1->CreateDeferredContext1(0, &def1)) && def1 != nullptr);
                if (def1) {
                    def1->PSSetShader(shaders[1], nullptr, 0);
                    ID3D11PixelShader* defBound = nullptr;
                    def1->PSGetShader(&defBound, nullptr, nullptr);
                    CHECK(defBound != nullptr && defBound != shaders[1]);
                    if (defBound) defBound->Release();
                    def1->PSSetShader(nullptr, nullptr, 0);
                    def1->Release();
                }
            }
            dev1->Release();
        }
        if (hasMt) {
            mt->Release();
        }
        if (ps93Proxy) {
            ps93Proxy->Release();
            ps93Proxy = nullptr;
        }

        // Separate SINGLETHREADED device shares CDevice vtable -> must NOT receive async proxies!
        {
            ID3D11Device* stDev = nullptr;
            ID3D11DeviceContext* stCtx = nullptr;
            D3D_FEATURE_LEVEL fl11 = D3D_FEATURE_LEVEL_11_0;
            CHECK(SUCCEEDED(D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_SINGLETHREADED,
                &fl11, 1, D3D11_SDK_VERSION, &stDev, nullptr, &stCtx)));
            if (stDev && stCtx) {
                const auto queuedBefore = asyncshader::async_ps::GetStats().queued;
                const auto fbBefore = asyncshader::async_ps::GetStats().syncFallback;
                ID3D11PixelShader* stPs = nullptr;
                CHECK(SUCCEEDED(stDev->CreatePixelShader(psDxbcList[0].data(), psDxbcList[0].size(), nullptr, &stPs)));
                CHECK(stPs != nullptr);
                CHECK(asyncshader::async_ps::GetStats().queued == queuedBefore);
                CHECK(asyncshader::async_ps::GetStats().syncFallback == fbBefore + 1);
                stCtx->PSSetShader(stPs, nullptr, 0);
                ID3D11PixelShader* stBound = nullptr;
                stCtx->PSGetShader(&stBound, nullptr, nullptr);
                CHECK(stBound == stPs);  // Genuine native shader, not a proxy!
                if (stBound) stBound->Release();
                stCtx->PSSetShader(nullptr, nullptr, 0);
                if (stPs) stPs->Release();
                stCtx->Release();
                stDev->Release();
            }
        }

        // 5. Real WARP GPU draw with async-compiled pixel shader (color = 1.0, 0.25, 0.5, 1.0)
        ID3D11VertexShader* vs = nullptr;
        CHECK(SUCCEEDED(dev->CreateVertexShader(vsDxbc.data(), vsDxbc.size(), nullptr, &vs)) && vs != nullptr);
        D3D11_TEXTURE2D_DESC td{};
        td.Width = 4;
        td.Height = 4;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        ID3D11Texture2D* rtTex = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        CHECK(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &rtTex)));
        CHECK(SUCCEEDED(dev->CreateRenderTargetView(rtTex, nullptr, &rtv)));

        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* stageTex = nullptr;
        CHECK(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &stageTex)));

        const float clearColor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        ctx->ClearRenderTargetView(rtv, clearColor);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp{ 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(shaders[0], nullptr, 0);
        ctx->Draw(3, 0);
        ctx->CopyResource(stageTex, rtTex);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        CHECK(SUCCEEDED(ctx->Map(stageTex, 0, D3D11_MAP_READ, 0, &mapped)));
        if (mapped.pData) {
            const auto* px = static_cast<const std::uint8_t*>(mapped.pData);
            CHECK(px[0] == 255);
            CHECK(px[1] >= 63 && px[1] <= 65);
            CHECK(px[2] >= 127 && px[2] <= 129);
            CHECK(px[3] == 255);
            ctx->Unmap(stageTex, 0);
        }
        // 5b. Real WARP GPU draw while SetMultithreadProtected(TRUE) is active AND primed (VT[2][9]):
        {
            ID3D11Multithread* mtDraw = nullptr;
            if (SUCCEEDED(ctx->QueryInterface(__uuidof(ID3D11Multithread), reinterpret_cast<void**>(&mtDraw))) && mtDraw) {
                mtDraw->SetMultithreadProtected(TRUE);
                ctx->ClearRenderTargetView(rtv, clearColor);  // Primes lazy vtable -> VT[2][9]
                ctx->OMSetRenderTargets(1, &rtv, nullptr);
                ctx->RSSetViewports(1, &vp);
                ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                ctx->IASetInputLayout(nullptr);
                ctx->VSSetShader(vs, nullptr, 0);
                ctx->PSSetShader(shaders[0], nullptr, 0);     // Directly enters resolved VT[2][9]
                ctx->Draw(3, 0);
                ctx->CopyResource(stageTex, rtTex);

                D3D11_MAPPED_SUBRESOURCE mappedMt{};
                CHECK(SUCCEEDED(ctx->Map(stageTex, 0, D3D11_MAP_READ, 0, &mappedMt)));
                if (mappedMt.pData) {
                    const auto* px = static_cast<const std::uint8_t*>(mappedMt.pData);
                    CHECK(px[0] == 255);
                    CHECK(px[1] >= 63 && px[1] <= 65);
                    CHECK(px[2] >= 127 && px[2] <= 129);
                    CHECK(px[3] == 255);
                    ctx->Unmap(stageTex, 0);
                }
                mtDraw->SetMultithreadProtected(FALSE);
                mtDraw->Release();
            }
        }
        ctx->PSSetShader(nullptr, nullptr, 0);
        ctx->VSSetShader(nullptr, nullptr, 0);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        stageTex->Release();
        rtv->Release();
        rtTex->Release();
        vs->Release();

        // 6. Drain and stop workers (simulates kDataLoaded)
        asyncshader::async_ps::DrainAndStopForTesting();
        const auto statsAfterDrain = asyncshader::async_ps::GetStats();
        CHECK(statsAfterDrain.queued == kCount + 1);
        CHECK(statsAfterDrain.compiled == kCount + 1);
        CHECK(statsAfterDrain.failed == 0);
        CHECK(statsAfterDrain.syncFallback >= 1);

        // 7. Post-drain CreatePixelShader must run synchronously (not queued)
        ID3D11PixelShader* postDrainPs = nullptr;
        CHECK(SUCCEEDED(dev->CreatePixelShader(psDxbcList[0].data(), psDxbcList[0].size(), nullptr, &postDrainPs)));
        CHECK(postDrainPs != nullptr);
        const auto statsPost = asyncshader::async_ps::GetStats();
        CHECK(statsPost.queued == kCount + 1);
        CHECK(statsPost.syncFallback == statsAfterDrain.syncFallback + 1);
        if (postDrainPs) postDrainPs->Release();

        // 8. Verify post-drain PSSetShader on existing proxy takes zero waits
        const std::uint64_t waitsBefore = statsPost.setShaderWaits;
        ctx->PSSetShader(shaders[kCount - 1], nullptr, 0);
        ctx->PSSetShader(nullptr, nullptr, 0);
        CHECK(asyncshader::async_ps::GetStats().setShaderWaits == waitsBefore);

        // 9. Flush D3D11 deferred-destruction queue, release all proxies, and verify zero COM leaks!
        for (auto*& s : shaders) {
            if (s) {
                s->Release();
                s = nullptr;
            }
        }
        ctx->ClearState();
        ctx->Flush();
        if (g_livePrivObjs.load(std::memory_order_acquire) != 0) {
            std::fprintf(stderr, "DEBUG: g_livePrivObjs=%d\n", g_livePrivObjs.load());
        }
        CHECK(g_livePrivObjs.load(std::memory_order_acquire) == 0);

        asyncshader::async_ps::UnhookVtablesForTesting();
    }

    void TestProxyUnwrapping(
        ID3D11Device* realDev, ID3D11DeviceContext* realCtx,
        const std::vector<std::uint8_t>& psDxbc)
    {
        asyncshader::async_ps::ResetStatsForTesting();
        auto* fakeProxy = new FakeProxyDevice(realDev);
        fakeProxy->hideDxgiDevice = true;  // Exercises fallback adapter check after unwrap
        void* const origProxyCpsSlot = (*reinterpret_cast<void***>(fakeProxy))[15];

        asyncshader::async_ps::Config cfg{};
        cfg.enabled = true;
        cfg.workerThreads = 2;
        CHECK(asyncshader::async_ps::AttachDeviceForTesting(fakeProxy, realCtx, cfg, true));

        // Proxy's own vtable slot 15 must NOT have been patched (it unwrapped to System32 CDevice).
        CHECK((*reinterpret_cast<void***>(fakeProxy))[15] == origProxyCpsSlot);

        ID3D11PixelShader* ps = nullptr;
        CHECK(SUCCEEDED(fakeProxy->CreatePixelShader(psDxbc.data(), psDxbc.size(), nullptr, &ps)));
        CHECK(ps != nullptr);
        CHECK(fakeProxy->proxyCreatePsCalls.load() == 1);

        asyncshader::async_ps::DrainAndStopForTesting();
        const auto st = asyncshader::async_ps::GetStats();
        CHECK(st.queued == 1 && st.compiled == 1 && st.failed == 0);

        if (ps) ps->Release();
        asyncshader::async_ps::UnhookVtablesForTesting();
        fakeProxy->Release();

        // Regression test for Nolvus ReShade dxgi.dll: proxy ALSO intercepts buffer->GetDevice()
        // to return the proxy, forcing Strategy 2 (CreatePixelShader probe) to unwrap to System32 CDevice.
        asyncshader::async_ps::ResetStatsForTesting();
        auto* reshadeProxy = new ReShadeLikeProxyDevice(realDev);
        void* const origReshadeSlot = (*reinterpret_cast<void***>(reshadeProxy))[15];

        CHECK(asyncshader::async_ps::AttachDeviceForTesting(reshadeProxy, realCtx, cfg, true));
        // ReShade-like proxy vtable slot 15 must NOT be patched; hooks live on real System32 CDevice.
        CHECK((*reinterpret_cast<void***>(reshadeProxy))[15] == origReshadeSlot);

        std::vector<ID3D11PixelShader*> rsShaders(16, nullptr);
        for (int i = 0; i < 16; ++i) {
            CHECK(SUCCEEDED(reshadeProxy->CreatePixelShader(psDxbc.data(), psDxbc.size(), nullptr, &rsShaders[i])));
            CHECK(rsShaders[i] != nullptr);
        }
        // All proxy callbacks must have stayed single-threaded on the main thread!
        CHECK(reshadeProxy->wrongThreadCalls.load() == 0);
        // 1 probe call + 16 real calls went through the proxy on the main thread.
        CHECK(reshadeProxy->proxyCreatePsCalls.load() == 17);

        // Bind one async shader and verify PSSetShader unwraps cleanly.
        realCtx->PSSetShader(rsShaders[0], nullptr, 0);
        ID3D11PixelShader* bound = nullptr;
        realCtx->PSGetShader(&bound, nullptr, nullptr);
        CHECK(bound != nullptr && bound != rsShaders[0]);
        if (bound) bound->Release();
        realCtx->PSSetShader(nullptr, nullptr, 0);

        // Regression check for SkyLine / secondary wrapped devices:
        // 1) Dummy swapchain dimensions (e.g. SkyLine 8x8 Present lookup) are recognized.
        // 2) While primary device #1 is already approved, attaching a second ReShade-style proxy
        //    must NOT fire Strategy 2's CreatePixelShader probe.
        {
            DXGI_SWAP_CHAIN_DESC scDummy8{};
            scDummy8.BufferDesc.Width = 8;
            scDummy8.BufferDesc.Height = 8;
            CHECK(asyncshader::async_ps::IsDummySwapChainDesc(&scDummy8));

            DXGI_SWAP_CHAIN_DESC scDummy1{};
            scDummy1.BufferDesc.Width = 1;
            scDummy1.BufferDesc.Height = 1;
            CHECK(asyncshader::async_ps::IsDummySwapChainDesc(&scDummy1));

            DXGI_SWAP_CHAIN_DESC scAuto{};
            scAuto.BufferDesc.Width = 0;
            scAuto.BufferDesc.Height = 0;
            CHECK(!asyncshader::async_ps::IsDummySwapChainDesc(&scAuto));

            DXGI_SWAP_CHAIN_DESC scReal{};
            scReal.BufferDesc.Width = 2560;
            scReal.BufferDesc.Height = 1440;
            CHECK(!asyncshader::async_ps::IsDummySwapChainDesc(&scReal));
            CHECK(!asyncshader::async_ps::IsDummySwapChainDesc(nullptr));

            ID3D11Device* secDev = nullptr;
            ID3D11DeviceContext* secCtx = nullptr;
            D3D_FEATURE_LEVEL secFl = D3D_FEATURE_LEVEL_11_0;
            const HRESULT secHr = D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &secFl, 1, D3D11_SDK_VERSION,
                &secDev, nullptr, &secCtx);
            CHECK(SUCCEEDED(secHr) && secDev != nullptr && secCtx != nullptr);
            if (SUCCEEDED(secHr) && secDev && secCtx) {
                auto* secondaryProxy = new ReShadeLikeProxyDevice(secDev);
                CHECK(!asyncshader::async_ps::AttachDeviceForTesting(secondaryProxy, nullptr, cfg, true));
                CHECK(secondaryProxy->proxyCreatePsCalls.load() == 0);
                secondaryProxy->Release();
                secCtx->Release();
                secDev->Release();
            }
        }

        asyncshader::async_ps::DrainAndStopForTesting();
        const auto rsStats = asyncshader::async_ps::GetStats();
        CHECK(rsStats.queued == 16 && rsStats.compiled == 16 && rsStats.failed == 0);

        for (auto*& s : rsShaders) {
            if (s) {
                s->Release();
                s = nullptr;
            }
        }
        realCtx->ClearState();
        realCtx->Flush();
        asyncshader::async_ps::UnhookVtablesForTesting();
        reshadeProxy->Release();
    }
}  // namespace

int main()
{
    const char* vsSrc = R"(
        float4 main(uint id : SV_VertexID) : SV_POSITION {
            // Clockwise in NDC so default D3D11 back-face culling keeps the fullscreen triangle.
            float2 p = float2((id == 2) ? 3.0 : -1.0, (id == 1) ? 3.0 : -1.0);
            return float4(p, 0.0, 1.0);
        }
    )";

    std::vector<std::uint8_t> vsDxbc;
    CHECK(CompileHlsl(vsSrc, "main", "vs_5_0", vsDxbc));

    std::vector<std::vector<std::uint8_t>> psList;
    for (int i = 0; i < 4; ++i) {
        char buf[256];
        const float r = (i == 0) ? 1.0f : (0.1f * static_cast<float>(i));
        std::snprintf(buf, sizeof(buf),
            "float4 main() : SV_TARGET { return float4(%.3f, 0.25, 0.5, 1.0); }", r);
        std::vector<std::uint8_t> bc;
        CHECK(CompileHlsl(buf, "main", "ps_5_0", bc));
        psList.push_back(std::move(bc));
    }

    std::vector<std::uint8_t> ps93Dxbc;
    CHECK(CompileHlsl(
        "float4 main() : SV_TARGET { return float4(0.25, 0.75, 0.5, 1.0); }",
        "main", "ps_4_0_level_9_3", ps93Dxbc));

    if (psList.empty() || vsDxbc.empty() || ps93Dxbc.empty()) {
        std::fprintf(stderr, "Failed to compile HLSL test shaders\n");
        return 1;
    }

    TestDxbcValidation(psList[0], vsDxbc);
    TestAdapterSkipPolicy();

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    CHECK(SUCCEEDED(hr) && dev != nullptr && ctx != nullptr);
    if (SUCCEEDED(hr) && dev && ctx) {
        TestWarpAsyncPipeline(dev, ctx, vsDxbc, psList, ps93Dxbc);
        TestProxyUnwrapping(dev, ctx, psList[0]);
        ctx->Release();
        dev->Release();
    }

    // Also verify FL 10_1 deferred context (VT[10]) unwraps cleanly
    {
        ID3D11Device* dev10 = nullptr;
        ID3D11DeviceContext* ctx10 = nullptr;
        D3D_FEATURE_LEVEL fl10 = D3D_FEATURE_LEVEL_10_1;
        const HRESULT hr10 = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl10, 1, D3D11_SDK_VERSION, &dev10, nullptr, &ctx10);
        CHECK(SUCCEEDED(hr10) && dev10 != nullptr && ctx10 != nullptr);
        if (SUCCEEDED(hr10) && dev10 && ctx10) {
            asyncshader::async_ps::ResetStatsForTesting();
            asyncshader::async_ps::Config cfg10{};
            cfg10.enabled = true;
            cfg10.workerThreads = 2;
            CHECK(asyncshader::async_ps::AttachDeviceForTesting(dev10, ctx10, cfg10, true));

            ID3D11PixelShader* ps10 = nullptr;
            CHECK(SUCCEEDED(dev10->CreatePixelShader(ps93Dxbc.data(), ps93Dxbc.size(), nullptr, &ps10)) &&
                  ps10 != nullptr);

            ID3D11DeviceContext* def10 = nullptr;
            CHECK(SUCCEEDED(dev10->CreateDeferredContext(0, &def10)) && def10 != nullptr);
            if (def10 && ps10) {
                def10->PSSetShader(ps10, nullptr, 0);
                ID3D11PixelShader* def10Bound = nullptr;
                def10->PSGetShader(&def10Bound, nullptr, nullptr);
                CHECK(def10Bound != nullptr && def10Bound != ps10);
                if (def10Bound) def10Bound->Release();
                def10->PSSetShader(nullptr, nullptr, 0);
                def10->Release();
            }

            asyncshader::async_ps::DrainAndStopForTesting();
            if (ps10) ps10->Release();
            ctx10->ClearState();
            ctx10->Flush();
            asyncshader::async_ps::UnhookVtablesForTesting();
            ctx10->Release();
            dev10->Release();
        }
    }

    if (g_failures == 0) {
        std::printf("PASS: test_async_pixel_shader_warp (all WARP GPU tests passed)\n");
        return 0;
    }
    std::fprintf(stderr, "FAILED: %d failure(s)\n", g_failures);
    return 1;
}
