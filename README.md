# Async Shader Startup

`AsyncShaderStartup.dll` is an MIT-licensed SKSE64 plugin that speeds up Skyrim's D3D11 and NVIDIA driver startup phase. One DLL covers Skyrim SE `1.5.97`, AE `1.6.x`, AE `1.7.x`, GOG, and VR. It needs no Address Library, no CommonLib, no vcpkg, no ESP, and no scripts. It touches zero Skyrim executable offsets, hooks only Windows System32 DLLs, and writes nothing to your save.

I built this after profiling heavy modded setups and finding two big bottlenecks before the main menu: single-threaded pixel shader compilation in D3D11 and repeated NVIDIA DRS database parses in `nvapi64.dll`. Every module runs only between `kMessage_PostPostLoad` and `kMessage_DataLoaded`, then drains or frees its memory before gameplay starts.

## What it speeds up

### AsyncPixelShader

During startup, Skyrim, ENB, Community Shaders, and shader plugins call `ID3D11Device::CreatePixelShader` tens of thousands of times on the main thread. A heavy list like Nolvus makes about 44,500 calls. `CreatePixelShader` is free-threaded on D3D11 hardware devices unless `D3D11_CREATE_DEVICE_SINGLETHREADED` is set, so running those calls on one core leaves the rest of your CPU idle.

`AsyncPixelShader` hooks `D3D11CreateDevice` and `D3D11CreateDeviceAndSwapChain` on System32 `d3d11.dll` only. It never touches ENB's `d3d11.dll` or ReShade's `dxgi.dll`, yet it still accelerates every pixel shader they submit to Windows D3D11. It chains onto existing `E9` and `FF 25` hooks from ReShade, SkyLine, or Hardware Texture Streaming. If a wrapper hands back a proxy `ID3D11Device`, the module unwraps it to the real System32 `CDevice` using a temporary 16-byte buffer. ReShade's `dxgi.dll` also intercepts `GetDevice`, so when the buffer trick still returns a proxy, the module sends one tiny `ps_4_0` probe shader through the proxy to observe the real `CDevice` pointer underneath. That keeps ReShade's own addon callbacks single-threaded on the main thread while real driver compilation runs on worker threads.

Before returning a single proxy shader, the module probes and inline-detours every reachable System32 `PSSetShader` entry point across feature levels `11_0`, `10_1`, and `9_3`. It primes each `SetMultithreadProtected` and `SwapDeviceContextState` transition with a no-op call so `d3d11.dll` resolves its lazy context vtables before detouring, covering immediate contexts, multithread-protected contexts, swapped context states, and deferred contexts from `CreateDeferredContext` through `CreateDeferredContext3`. Valid pixel-shader DXBC containers go onto a worker pool and return a COM proxy that buffers `SetPrivateData`, `GetPrivateData`, and `SetPrivateDataInterface` without blocking, then replays them onto the real shader once compilation finishes. Single-threaded and unregistered devices stay synchronous. At `kMessage_DataLoaded`, the queue drains and every worker thread exits, so zero background threads remain during gameplay.

### NvapiDrsPool

On NVIDIA GPUs with Streamline, DLSS, or Frame Generation, startup calls `NvAPI_DRS_CreateSession`, `NvAPI_DRS_LoadSettings`, and `NvAPI_DRS_DestroySession` about 29 times. Each load re-parses the 2 MB `nvdrsdb0.bin` profile database. That takes about 0.19 s per call and burns over 5 seconds before the menu shows up.

`NvapiDrsPool` loads System32 `nvapi64.dll`, probes `NvAPI_Initialize`, and detours `nvapi_QueryInterface`. On AMD or Intel GPUs, or whenever no NVIDIA driver answers, it bails out before patching anything. While active, it shares one ref-counted, already-loaded read-only `NvDRSSessionHandle` across startup callers and deduplicates concurrent `LoadSettings` calls on a condition variable. That collapses 29 startup loads into 1 real `nvdrsdb0.bin` parse in about 0.19 s.

If any module queries a mutating or stateful `Enum*` DRS API, pooling shuts off on the spot so new callers get private native handles. At `kMessage_DataLoaded`, the pool disables itself and destroys the shared handle plus its pinned `NvAPI_Initialize` reference as soon as open references reach zero.

### D3dCompileCache

Off by default with `Enabled=0`. Some SKSE overlay plugins like LocalMapUpgrade recompile embedded HLSL through System32 `D3DCOMPILER_47.dll!D3DCompile` during `kMessage_DataLoaded` on every launch. I left this opt-in because Community Shaders and other tools manage their own shader caches with `#include` callbacks. When enabled, the module stays active past `kMessage_DataLoaded` until `kMessage_PreLoadGame` or `kMessage_NewGame`, caches only self-contained, non-debug calls where `pInclude == nullptr` and the compiler emits no warnings, pins entries to the runtime SHA-256 of System32 `D3DCOMPILER_47.dll`, and checks them with CRC32 and sampled verification.

## Measured results

These numbers come from warm OFF vs ON runs of `AsyncShaderStartup 1.0.0` on a Ryzen 7 5800X3D with an NVIDIA GPU, running `AsyncPixelShader` and `NvapiDrsPool` with `D3dCompileCache=0`:

| Modlist | Metric | OFF | ON | Saved |
|---|---|---:|---:|---:|
| Nolvus Awakening SE `1.5.97`, ENB + ReShade | MO2 launch to Main Menu | 89.27 s | 80.86 s | 8.41 s, 9.4% |
| Nolvus Awakening SE `1.5.97`, ENB + ReShade | `SkyrimSE.exe` start to Main Menu | 84.43 s | 76.38 s | 8.05 s, 9.5% |
| Nolvus Awakening SE `1.5.97`, ENB + ReShade | `kPostPostLoad` to `kDataLoaded` | 62.68 s | 54.61 s | 8.07 s, 12.9% |
| LoreRim AE `1.6.1170`, ENB | `kPostPostLoad` to `kDataLoaded` | 51.87 s | 45.29 s | 6.58 s, 12.7% |

Per-module counters from the ON runs:

- `AsyncPixelShader` offloaded 44,570 of 44,570 pixel shaders on Nolvus and 25,547 of 25,547 on LoreRim ENB, with 0 failures, 0 `PSSetShader` waits, and a 5 to 7 ms drain at `kMessage_DataLoaded`.
- `NvapiDrsPool` hit 28 of 29 DRS loads in `1.0.1` testing on LoreRim, cutting real `nvdrsdb0.bin` loads from 5.2 to 5.6 s down to 1 real load in 0.19 s. On `1.0.0`, the earlier exclusive-checkout pool hit 23 of 29 loads in 1.17 to 1.21 s.

On LoreRim with Community Shaders instead of ENB, `AsyncPixelShader` offloaded 14,404 of 14,404 pixel shaders with 0 failures and `NvapiDrsPool` hit 14 of 18 DRS loads, cutting real NVAPI loads from 3.9 to 4.1 s down to 0.82 to 0.87 s. Main Menu moved from 176.3 s off to 168.8 and 172.1 s on, a small share of a launch dominated by Community Shaders' own cache work.

Every test launch finished with zero crashes, zero shader failures, and zero DRS mutations. On LoreRim, total time to Main Menu can swing by several seconds after `kDataLoaded` from unrelated main-menu and renderer stalls, while the targeted `kPostPostLoad` to `kDataLoaded` window stays a consistent 6.6 s faster on LoreRim and 8.1 s faster on Nolvus. Heavy shader lists on NVIDIA Streamline see the clearest drop. Setups with few pixel shaders and no Streamline see smaller gains.

## Configuration

Settings live in `Data\SKSE\Plugins\AsyncShaderStartup.ini`. The release archive ships a default INI so Mod Organizer 2's `overwrite` folder stays empty.

```ini
[General]
Enabled=1

[AsyncPixelShader]
Enabled=1
WorkerThreads=0
MaxQueuedMB=256
AllowAmdDxnavi=0

[NvapiDrsPool]
Enabled=1

[D3dCompileCache]
Enabled=0
CompareFirst=8
SampleEvery=64
MaxEntries=1024
MaxCacheMB=32
```

Logs and the optional `D3dCompileCache` file live in your SKSE user directory:
- Steam: `Documents\My Games\Skyrim Special Edition\SKSE\AsyncShaderStartup.log`
- GOG: `Documents\My Games\Skyrim Special Edition GOG\SKSE\AsyncShaderStartup.log`
- Epic: `Documents\My Games\Skyrim Special Edition EPIC\SKSE\AsyncShaderStartup.log`
- VR: `Documents\My Games\Skyrim VR\SKSE\AsyncShaderStartup.log`

## Compatibility

- **Skyrim versions.** One DLL covers SE `1.5.97`, AE `1.6.x`, AE `1.7.x`, GOG, and VR with no Address Library.
- **ENB and Community Shaders.** Works with both. The plugin hooks only System32 DLLs and never patches ENB or Community Shaders binaries in memory.
- **ReShade, SkyLine, and Hardware Texture Streaming.** `AsyncPixelShader` chains existing `E9` and `FF 25` hooks on System32 `d3d11.dll` and unwraps proxy devices back to the real System32 `CDevice`.
- **AMD and Intel GPUs.** `NvapiDrsPool` checks System32 `nvapi64.dll` and `NvAPI_Initialize` before patching anything and disables itself on non-NVIDIA hardware. `AsyncPixelShader` also checks the device adapter via `IDXGIDevice` and auto-skips AMD DXNAVI GPUs running `amdxx64.dll`, because concurrent `CreatePixelShader` calls crash an internal `amdxx64.dll` worker thread on current Adrenalin drivers. NVIDIA rigs with an active Ryzen iGPU are unaffected, and AMD users can set `AllowAmdDxnavi=1` in the INI to test future drivers.
- **UpscalerBasePlugin and Streamline.** `NvapiDrsPool` targets the repeated startup DRS loads made by Streamline and `_nvngx.dll`.

## Building and testing

You need Visual Studio 2022 with C++ desktop tools, CMake 3.21+, and Python 3 with `pefile` for the packaging script.

```powershell
# Build Release DLL (/W4 /WX, static /MT) and run all 3 CTest + D3D11 WARP suites
.\build.ps1

# Verify AMD64 PE32+ exports, SKSEPlugin_Version flags, and PDB GUID, then build dist\ ZIPs
.\package.ps1
```

The test suite runs three binaries:

- `test_async_pixel_shader_warp` exercises a real D3D11 WARP device across concurrent compilation, private-data replay, COM refcount leaks, lazy `SetMultithreadProtected` vtable transitions, `SwapDeviceContextState` across `FL 11_0`, `10_1`, and `9_3`, 20 `CreateDeferredContext1` instances, `SINGLETHREADED` isolation, direct and ReShade-style proxy unwrapping, dummy swapchain and secondary-proxy guards, AMD DXNAVI adapter skip rules, and a fullscreen triangle render target readback.
- `test_nvapi_drs_pool` tests multi-holder refcounting, concurrent load deduplication, mutating and `Enum*` bailout, teardown with open refs, and live `nvapi64.dll` when present.
- `test_d3d_compiler_cache` checks `D3DCOMPILER_47.dll` compile caching, post-`kDataLoaded` persistence through `kPreLoadGame`, CRC and SHA-256 pinning, cache quarantine, and `E9` and `FF 25` detour chaining.

## License

MIT. See [LICENSE](LICENSE).
