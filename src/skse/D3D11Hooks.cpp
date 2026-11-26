#include "skse/D3D11Hooks.h"

#include "core/TiledTextureManager.h"
#include "skse/SceneScanner.h"
#include "skse/SkyrimDDSReader.h"

#include <chrono>
#include <mutex>

namespace stt::skse
{
    namespace
    {
        Config g_config{};
        TiledTextureManager g_manager;
        SceneScanner g_scanner;

        std::mutex g_attachMutex;
        bool g_deviceAttached = false;
        bool g_rendererBeginHooked = false;

        using D3D11CreateDeviceAndSwapChainFn = HRESULT(WINAPI*)(
            IDXGIAdapter*,
            D3D_DRIVER_TYPE,
            HMODULE,
            UINT,
            const D3D_FEATURE_LEVEL*,
            UINT,
            UINT,
            const DXGI_SWAP_CHAIN_DESC*,
            IDXGISwapChain**,
            ID3D11Device**,
            D3D_FEATURE_LEVEL*,
            ID3D11DeviceContext**);

        D3D11CreateDeviceAndSwapChainFn g_origD3D11CreateDeviceAndSwapChain = nullptr;
        CreateTexture2DFn g_origCreateTexture2D = nullptr;

        using RendererBeginFn = void (*)(RE::BSGraphics::Renderer*, std::uint32_t);
        RendererBeginFn g_origRendererBegin = nullptr;

        std::chrono::steady_clock::time_point g_lastFrameTime{};
        std::chrono::steady_clock::time_point g_lastStatsLogTime{};
        bool g_prevToggleKeyDown = false;
        bool g_prevFadeTestKeyDown = false;

        bool PatchVTableSlot(void* instance, std::size_t index, void* replacement, void** outOriginal)
        {
            if (!instance || !replacement || !outOriginal) {
                return false;
            }
            auto** vtable = *reinterpret_cast<void***>(instance);
            if (!vtable) {
                return false;
            }
            DWORD oldProtect = 0;
            if (!::VirtualProtect(&vtable[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect)) {
                return false;
            }
            *outOriginal = vtable[index];
            vtable[index] = replacement;
            ::VirtualProtect(&vtable[index], sizeof(void*), oldProtect, &oldProtect);
            return true;
        }

        HRESULT STDMETHODCALLTYPE hk_CreateTexture2D(
            ID3D11Device* device,
            const D3D11_TEXTURE2D_DESC* desc,
            const D3D11_SUBRESOURCE_DATA* initialData,
            ID3D11Texture2D** ppTexture2D)
        {
            if (g_manager.IsSupported() &&
                g_manager.TryCreateTiledTexture(g_origCreateTexture2D, device, desc, initialData, ppTexture2D)) {
                return S_OK;
            }
            return g_origCreateTexture2D(device, desc, initialData, ppTexture2D);
        }

        void AttachToDevice(ID3D11Device* device, ID3D11DeviceContext* context)
        {
            std::scoped_lock lk(g_attachMutex);
            if (g_deviceAttached || !device || !context) {
                return;
            }

            auto reader = std::make_shared<SkyrimDDSFileReader>();
            if (!g_manager.Initialize(device, context, g_config, std::move(reader))) {
                logger::warn("[D3D11Hooks] TiledTextureManager initialization declined; plugin inactive");
                g_deviceAttached = true;
                return;
            }

            g_scanner.Configure(g_config);

            // Hook ID3D11Device::CreateTexture2D (vtable slot 5).
            void* origPtr = nullptr;
            if (PatchVTableSlot(device, 5, reinterpret_cast<void*>(&hk_CreateTexture2D), &origPtr) && origPtr) {
                g_origCreateTexture2D = reinterpret_cast<CreateTexture2DFn>(origPtr);
                logger::info("[D3D11Hooks] Hooked ID3D11Device::CreateTexture2D (vtable slot 5)");
            } else {
                logger::error("[D3D11Hooks] Failed to hook ID3D11Device::CreateTexture2D");
                g_manager.Shutdown();
            }

            g_deviceAttached = true;
        }

        HRESULT WINAPI hk_D3D11CreateDeviceAndSwapChain(
            IDXGIAdapter* pAdapter,
            D3D_DRIVER_TYPE DriverType,
            HMODULE Software,
            UINT Flags,
            const D3D_FEATURE_LEVEL* pFeatureLevels,
            UINT FeatureLevels,
            UINT SDKVersion,
            const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc,
            IDXGISwapChain** ppSwapChain,
            ID3D11Device** ppDevice,
            D3D_FEATURE_LEVEL* pFeatureLevel,
            ID3D11DeviceContext** ppImmediateContext)
        {
            // Pure pass-through: never touch or wrap the swapchain so TRP/ENB/CS/ReShade own it undisturbed.
            const HRESULT hr = g_origD3D11CreateDeviceAndSwapChain(
                pAdapter,
                DriverType,
                Software,
                Flags,
                pFeatureLevels,
                FeatureLevels,
                SDKVersion,
                pSwapChainDesc,
                ppSwapChain,
                ppDevice,
                pFeatureLevel,
                ppImmediateContext);

            if (SUCCEEDED(hr) && ppDevice && *ppDevice && ppImmediateContext && *ppImmediateContext) {
                AttachToDevice(*ppDevice, *ppImmediateContext);
            }
            return hr;
        }

        void PollDebugHotkeys()
        {
            if (g_config.toggleHotkey != 0) {
                const bool down = (::GetAsyncKeyState(static_cast<int>(g_config.toggleHotkey)) & 0x8000) != 0;
                if (down && !g_prevToggleKeyDown) {
                    const bool next = !g_manager.IsStreamingEnabled();
                    g_manager.SetStreamingEnabled(next);
                    logger::info("[Hotkey] Tiled streaming {}", next ? "ENABLED" : "PAUSED (forcing full resolution)");
                }
                g_prevToggleKeyDown = down;
            }
            if (g_config.fadeTestHotkey != 0) {
                const bool down = (::GetAsyncKeyState(static_cast<int>(g_config.fadeTestHotkey)) & 0x8000) != 0;
                if (down && !g_prevFadeTestKeyDown) {
                    g_manager.TriggerFadeTestSweep();
                    logger::info("[Hotkey] Triggered smooth SetResourceMinLOD fade test sweep");
                }
                g_prevFadeTestKeyDown = down;
            }
        }

        void MaybeLogTelemetry(std::chrono::steady_clock::time_point now)
        {
            if (g_config.statsIntervalSeconds <= 0.0) {
                return;
            }
            if (g_lastStatsLogTime.time_since_epoch().count() == 0) {
                g_lastStatsLogTime = now;
                return;
            }
            const double sinceLog = std::chrono::duration<double>(now - g_lastStatsLogTime).count();
            if (sinceLog < g_config.statsIntervalSeconds) {
                return;
            }
            g_lastStatsLogTime = now;

            const auto t = g_manager.GetTelemetry();
            const double fullMB = static_cast<double>(t.fullMipChainBytes) / (1024.0 * 1024.0);
            const double residentMB = static_cast<double>(t.residentMipBytes) / (1024.0 * 1024.0);
            const double savedMB = std::max(0.0, fullMB - residentMB);
            logger::info(
                "[Telemetry] active={} tracked={} (bound={}, verified={}) fading={} inFlight={} | "
                "pool={:.1f}/{:.1f} MiB (peak={:.1f}, budget={:.0f}, chunks={}) | "
                "logical={:.1f}/{:.1f} MiB (saved={:.1f} MiB) | promo={} evict={} passes={} scan={:.2f}ms",
                t.streamingActive,
                t.trackedTextures,
                t.boundPathTextures,
                t.verifiedDdsTextures,
                t.activeFadingTextures,
                t.inFlightReads,
                t.pool.LiveMB(),
                t.pool.PoolMB(),
                t.pool.PeakLiveMB(),
                t.pool.BudgetMB(),
                t.pool.chunkCount,
                residentMB,
                fullMB,
                savedMB,
                t.totalPromotions,
                t.totalEvictions,
                g_scanner.CompletedPasses(),
                g_scanner.LastStepMs());
        }

        void hk_RendererBegin(RE::BSGraphics::Renderer* renderer, std::uint32_t windowID)
        {
            g_origRendererBegin(renderer, windowID);

            if (!g_manager.IsSupported()) {
                return;
            }

            const auto now = std::chrono::steady_clock::now();
            double dtSec = 1.0 / 60.0;
            if (g_lastFrameTime.time_since_epoch().count() != 0) {
                dtSec = std::chrono::duration<double>(now - g_lastFrameTime).count();
            }
            g_lastFrameTime = now;

            PollDebugHotkeys();
            g_scanner.Step(g_manager);
            g_manager.TickRenderThread(dtSec);
            MaybeLogTelemetry(now);
        }

        void InstallRendererBeginHook()
        {
            if (g_rendererBeginHooked) {
                return;
            }
            const REL::RelocationID beginId{ 75460, 77245 };
            const auto targetAddr = beginId.address();
            if (!targetAddr) {
                logger::error("[D3D11Hooks] Could not resolve BSGraphics::Renderer::Begin");
                return;
            }
            const auto trampoline = Detours::X64::DetourFunction(
                targetAddr,
                reinterpret_cast<std::uintptr_t>(&hk_RendererBegin));
            if (!trampoline) {
                logger::error("[D3D11Hooks] Failed to detour BSGraphics::Renderer::Begin");
                return;
            }
            g_origRendererBegin = reinterpret_cast<RendererBeginFn>(trampoline);
            g_rendererBeginHooked = true;
            logger::info("[D3D11Hooks] Hooked BSGraphics::Renderer::Begin (swapchain-free per-frame tick)");
        }
    }

    void InstallEarlyHooks(const Config& config)
    {
        g_config = config;
        if (!g_config.enabled) {
            logger::info("[D3D11Hooks] Disabled via INI");
            return;
        }

        if (HMODULE d3d11 = ::GetModuleHandleW(L"d3d11.dll"); !d3d11) {
            d3d11 = ::LoadLibraryW(L"d3d11.dll");
            if (d3d11) {
                const auto proc = reinterpret_cast<std::uintptr_t>(::GetProcAddress(d3d11, "D3D11CreateDeviceAndSwapChain"));
                if (proc) {
                    const auto tramp = Detours::X64::DetourFunction(
                        proc,
                        reinterpret_cast<std::uintptr_t>(&hk_D3D11CreateDeviceAndSwapChain));
                    if (tramp) {
                        g_origD3D11CreateDeviceAndSwapChain = reinterpret_cast<D3D11CreateDeviceAndSwapChainFn>(tramp);
                        logger::info("[D3D11Hooks] Installed pass-through hook on d3d11!D3D11CreateDeviceAndSwapChain");
                    }
                }
            }
        } else {
            const auto proc = reinterpret_cast<std::uintptr_t>(::GetProcAddress(d3d11, "D3D11CreateDeviceAndSwapChain"));
            if (proc) {
                const auto tramp = Detours::X64::DetourFunction(
                    proc,
                    reinterpret_cast<std::uintptr_t>(&hk_D3D11CreateDeviceAndSwapChain));
                if (tramp) {
                    g_origD3D11CreateDeviceAndSwapChain = reinterpret_cast<D3D11CreateDeviceAndSwapChainFn>(tramp);
                    logger::info("[D3D11Hooks] Installed pass-through hook on d3d11!D3D11CreateDeviceAndSwapChain");
                }
            }
        }

        InstallRendererBeginHook();
    }

    void EnsureLateAttach()
    {
        if (!g_config.enabled) {
            return;
        }
        if (!g_deviceAttached) {
            if (auto* rd = RE::BSGraphics::Renderer::GetRendererDataSingleton()) {
                auto* dev = reinterpret_cast<ID3D11Device*>(rd->forwarder);
                auto* ctx = reinterpret_cast<ID3D11DeviceContext*>(rd->context);
                if (dev && ctx) {
                    logger::info("[D3D11Hooks] Performing late attach via BSGraphics::RendererData");
                    AttachToDevice(dev, ctx);
                }
            }
        }
        InstallRendererBeginHook();
    }

    void OnGameStateReset()
    {
        g_scanner.Reset();
    }
}
