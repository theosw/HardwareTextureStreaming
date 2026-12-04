#include "skse/D3D11Hooks.h"

#include "core/FastPtrTable.h"
#include "core/SafeDetour.h"
#include "core/TiledTextureManager.h"
#include "skse/BSResourceHooks.h"
#include "skse/SceneScanner.h"
#include "skse/SkyrimDDSReader.h"

#include <SimpleIni.h>

#include <chrono>
#include <mutex>

namespace stt::skse
{
    namespace
    {
        Config g_config{};
        std::filesystem::path g_iniPath{};
        TiledTextureManager g_manager;
        SceneScanner g_scanner;

        std::mutex g_attachMutex;
        bool g_deviceAttached = false;
        std::atomic<ID3D11Device*> g_attachedDevice{ nullptr };
        std::atomic<ID3D11DeviceContext*> g_attachedContext{ nullptr };
        std::atomic<bool> g_acceptTiledCreations{ true };
        bool g_rendererBeginHooked = false;
        bool g_rendererEndHooked = false;

        // Serializes background CreateTexture2D(MISC_TILED) against the active D3D11 frame window
        // (Renderer::Begin .. Renderer::End, including ENB/TRP Present) AND out-of-frame
        // ID3D11DeviceContext::Flush() calls (e.g. Hitch Hunter IdleGeometrySubmit) to avoid a
        // cross-thread deadlock inside NVIDIA's nvwgf2umx D3D11 driver.
        std::recursive_timed_mutex g_renderFrameMutex;
        thread_local bool t_holdsRenderFrameLock = false;
        std::atomic<std::uint32_t> g_frameLockWaiters{ 0 };
        std::atomic<std::uint64_t> g_lastLoaderLockTouchMs{ 0 };
        LoadingFrameYieldController g_loadingYieldController{};
        std::chrono::steady_clock::time_point g_lastLoadingEndTime{};
        std::atomic<std::uint64_t> g_createFrameLockTimeouts{ 0 };
        std::atomic<std::uint64_t> g_serializedOutOfFrameFlushes{ 0 };
        std::atomic<std::uint64_t> g_attachedDeviceCreates{ 0 };
        std::atomic<std::uint64_t> g_otherDeviceCreates{ 0 };
        std::atomic<bool> g_deviceMismatchLogged{ false };
        std::mutex g_coexistenceCacheMutex;
        CoexistenceStatus g_cachedCoexistence{};
        std::chrono::steady_clock::time_point g_coexistenceCachedAt{};

        std::uint32_t g_mainThreadId = 0;
        std::atomic<std::uint32_t> g_lastRenderThreadId{ 0 };
        std::atomic<std::uint32_t> g_loadingRenderThreadId{ 0 };
        std::atomic<bool> g_loadingRenderThreadActive{ false };
        std::atomic<bool> g_previewMenuOpen{ false };
        std::atomic<bool> g_pin3DPreviewsFullRes{ true };
        std::atomic<bool> g_scannerResetRequested{ false };
        std::mutex g_configMutex;
        std::mutex g_loadScreenPinMutex;
        std::vector<LoadScreenTextureRef> g_loadScreenPinnedTextures;
        std::atomic<bool> g_loadScreenSnapshotRefreshPending{ false };
        std::atomic<bool> g_dataLoaded{ false };
        bool g_loadScreenSinkRegistered = false;
        std::vector<std::string> g_autoLoadScreenExclusions;
        std::vector<std::string> g_autoGrassExclusions;
        constexpr double kPostLoadSettleSec = 0.10;
        double g_postLoadSettleRemainingSec = kPostLoadSettleSec;
        std::chrono::steady_clock::time_point g_focusSettleUntil{};
        bool g_wasScanningAllowed = false;
        bool g_wasForeground = true;

        bool IsLoadingOrMenuTransition()
        {
            if (!g_dataLoaded.load(std::memory_order_acquire)) {
                return true;
            }
            auto* ui = RE::UI::GetSingleton();
            if (!ui) {
                return true;
            }
            // Do NOT pause during FaderMenu: LoadingMenu has already finished and the world is live
            // behind the fade-from-black overlay, making it the ideal window to promote nearby textures.
            return ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) ||
                   ui->IsMenuOpen(RE::MainMenu::MENU_NAME);
        }

        bool IsFaderMenuOpen()
        {
            auto* ui = RE::UI::GetSingleton();
            return ui && ui->IsMenuOpen(RE::FaderMenu::MENU_NAME);
        }

        bool Is3DPreviewMenuOpen()
        {
            auto* ui = RE::UI::GetSingleton();
            if (!ui) {
                return false;
            }
            return ui->IsMenuOpen(RE::InventoryMenu::MENU_NAME) ||
                   ui->IsMenuOpen(RE::BarterMenu::MENU_NAME) ||
                   ui->IsMenuOpen(RE::ContainerMenu::MENU_NAME) ||
                   ui->IsMenuOpen(RE::GiftMenu::MENU_NAME) ||
                   ui->IsMenuOpen(RE::CraftingMenu::MENU_NAME) ||
                   ui->IsMenuOpen(RE::MagicMenu::MENU_NAME) ||
                   ui->IsMenuOpen(RE::BookMenu::MENU_NAME) ||
                   ui->IsMenuOpen(RE::LockpickingMenu::MENU_NAME) ||
                   ui->IsMenuOpen(RE::FavoritesMenu::MENU_NAME) ||
                   ui->IsMenuOpen(RE::StatsMenu::MENU_NAME) ||
                   ui->IsMenuOpen(RE::RaceSexMenu::MENU_NAME);
        }

        void AppendAutoLoadScreenExclusions(Config& cfg)
        {
            for (const auto& ex : g_autoLoadScreenExclusions) {
                if (std::find(cfg.exclusionSubstrings.begin(), cfg.exclusionSubstrings.end(), ex) ==
                    cfg.exclusionSubstrings.end()) {
                    cfg.exclusionSubstrings.push_back(ex);
                }
            }
        }

        void AppendAutoGrassExclusions(Config& cfg)
        {
            for (const auto& sub : g_autoGrassExclusions) {
                if (std::find(cfg.grassExclusionSubstrings.begin(), cfg.grassExclusionSubstrings.end(), sub) ==
                    cfg.grassExclusionSubstrings.end()) {
                    cfg.grassExclusionSubstrings.push_back(sub);
                }
            }
        }

        // Automatically discovers dedicated loading-screen texture folders from all loaded TESLoadScreen
        // records (e.g. Echoes of Tamriel, TESL-LoadingScreens, Dear Diary, etc.) so loading screens
        // always load at full resolution without hardcoding mod names or over-excluding regular world
        // armor/creature/clutter mods that only contribute 1-3 3D loading-screen entries.
        void HarvestLoadScreenExclusions()
        {
            auto* dataHandler = RE::TESDataHandler::GetSingleton();
            if (!dataHandler) {
                return;
            }

            static constexpr std::string_view kGenericWorldFolders[] = {
                "actors", "animobjects", "architecture", "armor", "characters", "clothes", "clutter",
                "creatures", "dlc01", "dlc02", "dungeons", "effects", "furniture", "landscape",
                "magic", "markers", "plants", "props", "rocks", "scb", "sky", "terrain", "traps",
                "trees", "water", "weapons", "worldobjects"
            };
            constexpr std::uint32_t kDedicatedPackMinForms = 15u;

            std::unordered_map<std::string, std::uint32_t> folderCounts;
            for (auto* ls : dataHandler->GetFormArray<RE::TESLoadScreen>()) {
                if (!ls || !ls->loadNIFData || !ls->loadNIFData->loadNIF) {
                    continue;
                }
                auto* model = ls->loadNIFData->loadNIF->As<RE::TESModel>();
                if (!model) {
                    continue;
                }
                std::string path = model->GetModel();
                if (path.empty()) {
                    continue;
                }
                for (char& c : path) {
                    if (c == '/') c = '\\';
                    else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                }
                while (!path.empty() && path.front() == '\\') {
                    path.erase(path.begin());
                }
                if (path.rfind("meshes\\", 0) == 0) {
                    path.erase(0, 7);
                }
                const auto slash = path.find('\\');
                if (slash == std::string::npos || slash < 3u) {
                    continue;
                }
                const std::string_view topFolder(path.data(), slash);
                bool isGeneric = false;
                for (const auto generic : kGenericWorldFolders) {
                    if (topFolder == generic) {
                        isGeneric = true;
                        break;
                    }
                }
                if (isGeneric) {
                    continue;
                }
                ++folderCounts[std::string(topFolder)];
            }

            g_autoLoadScreenExclusions.clear();
            for (const auto& [folder, count] : folderCounts) {
                const bool nameLooksLoadScreen =
                    (folder.find("load") != std::string::npos) ||
                    (folder.find("screen") != std::string::npos);
                if (count < kDedicatedPackMinForms && !nameLooksLoadScreen) {
                    continue;
                }
                std::string texSub = "textures\\";
                texSub.append(folder);
                texSub.push_back('\\');
                g_autoLoadScreenExclusions.push_back(std::move(texSub));
            }
            std::sort(g_autoLoadScreenExclusions.begin(), g_autoLoadScreenExclusions.end());

            if (!g_autoLoadScreenExclusions.empty()) {
                Config cfgCopy{};
                {
                    std::scoped_lock lk(g_configMutex);
                    AppendAutoLoadScreenExclusions(g_config);
                    cfgCopy = g_config;
                }
                if (g_manager.IsSupported()) {
                    g_manager.ApplyRuntimeConfig(cfgCopy);
                }
                std::string joined;
                for (std::size_t i = 0; i < g_autoLoadScreenExclusions.size(); ++i) {
                    if (i > 0) joined += ", ";
                    joined += g_autoLoadScreenExclusions[i];
                }
                logger::info(
                    "[D3D11Hooks] Auto-excluded {} loading-screen texture folder(s): {}",
                    g_autoLoadScreenExclusions.size(),
                    joined);
            }
        }

        // Auto-discovers custom grass mod folders from loaded RE::TESGrass records (e.g. Folkvangr,
        // Skoglendi, Origins of Forest, Veydosebrom) so Complex Grass textures in non-standard folders
        // stay non-tiled (MinLOD = 0) and never break CS RunGrass.hlsl .Load(int3(0, y - 1, 0)) / ENB.
        void HarvestGrassExclusions()
        {
            auto* dataHandler = RE::TESDataHandler::GetSingleton();
            if (!dataHandler) {
                return;
            }

            static constexpr std::string_view kGenericWorldFolders[] = {
                "actors", "animobjects", "architecture", "armor", "characters", "clothes", "clutter",
                "creatures", "dlc01", "dlc02", "dungeons", "effects", "furniture", "landscape",
                "magic", "markers", "plants", "props", "rocks", "scb", "sky", "terrain", "traps",
                "trees", "water", "weapons", "worldobjects"
            };

            std::vector<std::string> folders;
            for (auto* grass : dataHandler->GetFormArray<RE::TESGrass>()) {
                if (!grass) {
                    continue;
                }
                const char* rawModel = grass->GetModel();
                if (!rawModel || !*rawModel) {
                    continue;
                }
                std::string path = rawModel;
                for (char& c : path) {
                    if (c == '/') c = '\\';
                    else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                }
                while (!path.empty() && path.front() == '\\') {
                    path.erase(path.begin());
                }
                if (path.rfind("meshes\\", 0) == 0) {
                    path.erase(0, 7);
                }
                const auto slash = path.find('\\');
                if (slash == std::string::npos || slash < 2u) {
                    continue;
                }
                const std::string_view topFolder(path.data(), slash);
                if (topFolder == "grass") {
                    continue; // Already covered by default "\grass\" rule
                }
                bool isGeneric = false;
                for (const auto generic : kGenericWorldFolders) {
                    if (topFolder == generic) {
                        isGeneric = true;
                        break;
                    }
                }
                if (isGeneric) {
                    continue;
                }
                std::string texSub = "textures\\";
                texSub.append(topFolder);
                texSub.push_back('\\');
                if (std::find(folders.begin(), folders.end(), texSub) == folders.end()) {
                    folders.push_back(std::move(texSub));
                }
            }
            std::sort(folders.begin(), folders.end());
            g_autoGrassExclusions = std::move(folders);

            if (!g_autoGrassExclusions.empty()) {
                Config cfgCopy{};
                {
                    std::scoped_lock lk(g_configMutex);
                    AppendAutoGrassExclusions(g_config);
                    cfgCopy = g_config;
                }
                if (g_manager.IsSupported()) {
                    g_manager.ApplyRuntimeConfig(cfgCopy);
                }
                std::string joined;
                for (std::size_t i = 0; i < g_autoGrassExclusions.size(); ++i) {
                    if (i > 0) joined += ", ";
                    joined += g_autoGrassExclusions[i];
                }
                logger::info(
                    "[D3D11Hooks] Auto-excluded {} grass mod folder(s) for Complex Grass compatibility: {}",
                    g_autoGrassExclusions.size(),
                    joined);
            }
        }

        bool IsSkyrimForeground() noexcept
        {
            const HWND fg = ::GetForegroundWindow();
            DWORD fgPid = 0;
            return fg && ::GetWindowThreadProcessId(fg, &fgPid) != 0 && fgPid == ::GetCurrentProcessId();
        }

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

        using D3D11CreateDeviceFn = HRESULT(WINAPI*)(
            IDXGIAdapter*,
            D3D_DRIVER_TYPE,
            HMODULE,
            UINT,
            const D3D_FEATURE_LEVEL*,
            UINT,
            UINT,
            ID3D11Device**,
            D3D_FEATURE_LEVEL*,
            ID3D11DeviceContext**);

        using ContextFlushFn = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*);

        D3D11CreateDeviceAndSwapChainFn g_origD3D11CreateDeviceAndSwapChain = nullptr;
        D3D11CreateDeviceFn g_origD3D11CreateDevice = nullptr;
        thread_local bool t_inCreateDeviceAndSwapChain = false;
        std::atomic<CreateTexture2DFn> g_origCreateTexture2D{ nullptr };
        std::atomic<ContextFlushFn> g_origContextFlush{ nullptr };

        using RendererBeginFn = void (*)(RE::BSGraphics::Renderer*, std::uint32_t);
        using RendererEndFn = void (*)(RE::BSGraphics::Renderer*);
        RendererBeginFn g_origRendererBegin = nullptr;
        RendererEndFn g_origRendererEnd = nullptr;

        std::chrono::steady_clock::time_point g_lastFrameTime{};
        std::chrono::steady_clock::time_point g_lastStatsLogTime{};
        bool g_prevToggleKeyDown = false;
        bool g_prevFadeTestKeyDown = false;
        bool g_prevReloadKeyDown = false;
        bool g_prevStatusKeyDown = false;

        void ShowToast(const std::string& message)
        {
            RE::SendHUDMessage::ShowHUDMessage(message.c_str(), nullptr, true);
        }

        template <typename Fn>
        bool PatchVTableSlotAtomic(void* instance, std::size_t index, Fn replacement, std::atomic<Fn>& outOriginal)
        {
            if (!instance || !replacement) {
                return false;
            }
            auto** vtable = *reinterpret_cast<void***>(instance);
            if (!vtable || !vtable[index]) {
                return false;
            }
            DWORD oldProtect = 0;
            if (!::VirtualProtect(&vtable[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect)) {
                return false;
            }
            // Publish original pointer with release semantics BEFORE overwriting the vtable slot
            // so concurrent callers entering the hook never observe a null original pointer.
            outOriginal.store(reinterpret_cast<Fn>(vtable[index]), std::memory_order_release);
            ::InterlockedExchangePointer(&vtable[index], reinterpret_cast<void*>(replacement));
            ::VirtualProtect(&vtable[index], sizeof(void*), oldProtect, &oldProtect);
            return true;
        }

        void RefreshLoadScreenSnapshotOnMainThread()
        {
            if (!g_pin3DPreviewsFullRes.load(std::memory_order_relaxed)) {
                std::scoped_lock lk(g_loadScreenPinMutex);
                g_loadScreenPinnedTextures.clear();
                return;
            }
            std::vector<LoadScreenTextureRef> captured;
            SceneScanner::CaptureLoadScreenTextures(captured);
            // Bind paths ONLY on the main thread right when capturing the live MistMenu snapshot
            // (never re-bind from the loading render thread later).
            for (const auto& item : captured) {
                if (item.texture && !item.ddsPath.empty()) {
                    g_manager.BindTexturePath(item.texture.Get(), item.ddsPath);
                }
            }
            std::scoped_lock lk(g_loadScreenPinMutex);
            g_loadScreenPinnedTextures = std::move(captured);
        }

        void ClearLoadScreenSnapshot()
        {
            std::scoped_lock lk(g_loadScreenPinMutex);
            g_loadScreenPinnedTextures.clear();
        }

        // Thread-safe on the loading render thread: holds owning ComPtr<ID3D11Texture2D> copies
        // captured on the main thread (never touches RE::UI, MistMenu, or NiAVObject off-thread
        // and never risks raw-pointer address reuse).
        bool SubmitLoadScreenSnapshotPins()
        {
            if (!g_pin3DPreviewsFullRes.load(std::memory_order_relaxed)) {
                return false;
            }
            std::vector<LoadScreenTextureRef> local;
            {
                std::scoped_lock lk(g_loadScreenPinMutex);
                local = g_loadScreenPinnedTextures;
            }
            if (local.empty()) {
                return false;
            }
            for (const auto& item : local) {
                if (!item.texture) {
                    continue;
                }
                g_manager.RecordDemand(item.texture.Get(), 16384.0f, 1e7f, /*pinnedFullRes=*/true);
            }
            return true;
        }

        class LoadScreenMenuEventSink final : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
        {
        public:
            RE::BSEventNotifyControl ProcessEvent(
                const RE::MenuOpenCloseEvent* event,
                RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
            {
                if (!event) {
                    return RE::BSEventNotifyControl::kContinue;
                }
                if (event->menuName == RE::LoadingMenu::MENU_NAME || event->menuName == RE::MistMenu::MENU_NAME) {
                    if (event->opening) {
                        if (g_mainThreadId != 0 && ::GetCurrentThreadId() == g_mainThreadId) {
                            RefreshLoadScreenSnapshotOnMainThread();
                        } else {
                            g_loadScreenSnapshotRefreshPending.store(true, std::memory_order_release);
                        }
                    } else {
                        g_loadScreenSnapshotRefreshPending.store(false, std::memory_order_release);
                        ClearLoadScreenSnapshot();
                    }
                }
                return RE::BSEventNotifyControl::kContinue;
            }
        };

        LoadScreenMenuEventSink g_loadScreenMenuSink;

        std::chrono::milliseconds RenderFrameLockTimeoutForCurrentThread() noexcept
        {
            const std::uint32_t curTid = ::GetCurrentThreadId();
            // Async BSResource loader threads—and the main thread while the loading render thread
            // is driving LoadingMenu—can wait across a heavy ENB frame (up to 200ms) instead of
            // falling back permanently to non-tiled full-res textures.
            const bool isLoaderContext =
                (g_mainThreadId != 0 && curTid != g_mainThreadId) ||
                g_loadingRenderThreadActive.load(std::memory_order_acquire);
            return isLoaderContext
                ? std::chrono::milliseconds(200)
                : std::chrono::milliseconds(25);
        }

        struct ScopedFrameLockWaiter
        {
            ScopedFrameLockWaiter() noexcept
            {
                g_lastLoaderLockTouchMs.store(::GetTickCount64(), std::memory_order_relaxed);
                g_frameLockWaiters.fetch_add(1, std::memory_order_acq_rel);
            }
            ~ScopedFrameLockWaiter() noexcept { g_frameLockWaiters.fetch_sub(1, std::memory_order_acq_rel); }
        };

        // Acquires g_renderFrameMutex ONLY around the raw driver CreateTexture2D(MISC_TILED) call
        // (not across TryCreateTiledTexture's multi-MB initialData memcpy), keeping lock hold time ~10 us.
        HRESULT STDMETHODCALLTYPE LockedCreateTiledTexture2D(
            ID3D11Device* device,
            const D3D11_TEXTURE2D_DESC* desc,
            const D3D11_SUBRESOURCE_DATA* initialData,
            ID3D11Texture2D** ppTexture2D)
        {
            const auto origFn = g_origCreateTexture2D.load(std::memory_order_acquire);
            if (!origFn) {
                return E_FAIL;
            }
            ScopedFrameLockWaiter waiter;
            std::unique_lock<std::recursive_timed_mutex> frameLock(g_renderFrameMutex, std::defer_lock);
            if (!frameLock.try_lock_for(RenderFrameLockTimeoutForCurrentThread())) {
                g_createFrameLockTimeouts.fetch_add(1, std::memory_order_relaxed);
                return E_PENDING;
            }
            return origFn(device, desc, initialData, ppTexture2D);
        }

        // Acquires g_renderFrameMutex strictly around committing a deferred PendingInit packet so a
        // loader can never return an uninitialized Tier-1 tiled texture mid-frame after Renderer::Begin.
        bool FrameCommitWithRenderLock(bool (*commitFn)(void*), void* ctx)
        {
            if (!commitFn) {
                return false;
            }
            ScopedFrameLockWaiter waiter;
            std::unique_lock<std::recursive_timed_mutex> frameLock(g_renderFrameMutex, std::defer_lock);
            if (!frameLock.try_lock_for(RenderFrameLockTimeoutForCurrentThread())) {
                g_createFrameLockTimeouts.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            return commitFn(ctx);
        }

        HRESULT STDMETHODCALLTYPE hk_CreateTexture2D(
            ID3D11Device* device,
            const D3D11_TEXTURE2D_DESC* desc,
            const D3D11_SUBRESOURCE_DATA* initialData,
            ID3D11Texture2D** ppTexture2D)
        {
            const auto origFn = g_origCreateTexture2D.load(std::memory_order_acquire);
            const auto* attachedDev = g_attachedDevice.load(std::memory_order_acquire);
            if (attachedDev != nullptr) {
                if (device == attachedDev) {
                    g_attachedDeviceCreates.fetch_add(1, std::memory_order_relaxed);
                } else {
                    g_otherDeviceCreates.fetch_add(1, std::memory_order_relaxed);
                }
            }
            const std::uint32_t curTid = ::GetCurrentThreadId();
            const bool onLoadingRenderThread =
                (curTid != 0 && curTid == g_loadingRenderThreadId.load(std::memory_order_relaxed));
            const bool loadingMenuOpeningOnMain =
                (curTid == g_mainThreadId &&
                 !g_loadingRenderThreadActive.load(std::memory_order_acquire) &&
                 IsLoadingOrMenuTransition());

            // M5: Only intercept textures created on our attached Skyrim D3D11 device.
            // H4: Decline new tiled creations while unfocused or in Alt-Tab cooldown.
            // Tier-1 safety: Decline mid-frame synchronous creates on the active render thread
            // (t_holdsRenderFrameLock == true) so a texture created and immediately sampled in the
            // same frame before the next Renderer::Begin DrainPendingInits can never read NULL tiles.
            // Loading-screen fidelity: Decline tiling for textures created on the loading render thread
            // or on the main thread while LoadingMenu/MainMenu is opening so loading screens stay full-res.
            if (!t_holdsRenderFrameLock &&
                !onLoadingRenderThread &&
                !loadingMenuOpeningOnMain &&
                device == g_attachedDevice.load(std::memory_order_acquire) &&
                g_acceptTiledCreations.load(std::memory_order_acquire) &&
                g_manager.IsSupported() &&
                g_manager.IsCandidateForTiled(desc, initialData)) {
                // Pure in-memory lookup (zero disk I/O) BEFORE taking any driver lock.
                const auto captured = LookupCapturedDds(desc, initialData);
                const std::string_view knownPath = captured ? std::string_view(captured->normalizedPath) : std::string_view{};
                const DDSHeaderInfo* knownHeader = captured ? &captured->header : nullptr;
                const bool forcePreviewFullRes =
                    g_pin3DPreviewsFullRes.load(std::memory_order_relaxed) &&
                    g_previewMenuOpen.load(std::memory_order_relaxed);

                if (g_manager.TryCreateTiledTexture(
                        &LockedCreateTiledTexture2D,
                        device,
                        desc,
                        initialData,
                        ppTexture2D,
                        knownPath,
                        knownHeader,
                        forcePreviewFullRes,
                        &FrameCommitWithRenderLock)) {
                    return S_OK;
                }
            }
            return origFn ? origFn(device, desc, initialData, ppTexture2D) : E_FAIL;
        }

        void STDMETHODCALLTYPE hk_ContextFlush(ID3D11DeviceContext* context)
        {
            const auto origFn = g_origContextFlush.load(std::memory_order_acquire);
            if (!origFn) {
                return;
            }
            // Inside Renderer::Begin .. Renderer::End we already hold g_renderFrameMutex (zero overhead).
            // Outside the frame window (e.g. Hitch Hunter's IdleGeometrySubmit Flush() on the loading
            // thread, or Community Shaders / ENB flushes), serialize Flush() against concurrent
            // CreateTexture2D(D3D11_RESOURCE_MISC_TILED) to prevent the NVIDIA nvwgf2umx driver deadlock.
            if (!t_holdsRenderFrameLock &&
                context == g_attachedContext.load(std::memory_order_acquire)) {
                std::unique_lock<std::recursive_timed_mutex> frameLock(g_renderFrameMutex, std::defer_lock);
                if (frameLock.try_lock_for(std::chrono::milliseconds(250))) {
                    struct FlagGuard
                    {
                        bool prev;
                        FlagGuard() noexcept : prev(t_holdsRenderFrameLock) { t_holdsRenderFrameLock = true; }
                        ~FlagGuard() noexcept { t_holdsRenderFrameLock = prev; }
                    } guard;
                    g_serializedOutOfFrameFlushes.fetch_add(1, std::memory_order_relaxed);
                    origFn(context);
                    frameLock.unlock();
                    if (g_frameLockWaiters.load(std::memory_order_acquire) > 0u) {
                        ::SwitchToThread();
                    }
                    return;
                }
                static std::atomic<std::uint32_t> s_flushTimeoutLogs{ 0 };
                if (s_flushTimeoutLogs.fetch_add(1, std::memory_order_relaxed) < 5u) {
                    logger::warn("[D3D11Hooks] ID3D11DeviceContext::Flush timed out acquiring frame lock; proceeding unserialized");
                }
            }
            origFn(context);
        }

        void AttachToDevice(ID3D11Device* device, ID3D11DeviceContext* context)
        {
            std::scoped_lock lk(g_attachMutex);
            if (g_deviceAttached || !device || !context) {
                return;
            }
            if (!g_rendererBeginHooked || !g_rendererEndHooked) {
                logger::error("[D3D11Hooks] BSGraphics::Renderer::Begin/End hooks incomplete (begin={}, end={}); deferring device attach",
                    g_rendererBeginHooked, g_rendererEndHooked);
                g_acceptTiledCreations.store(false, std::memory_order_release);
                return;
            }

            auto reader = std::make_shared<SkyrimDDSFileReader>();
            if (!g_manager.Initialize(device, context, g_config, std::move(reader))) {
                logger::warn("[D3D11Hooks] TiledTextureManager initialization declined; plugin inactive");
                g_deviceAttached = true;
                return;
            }

            // Never touch ID3D11DeviceContext directly from CreateTexture2D; drain all GPU tile inits
            // inside hk_RendererBegin on the single active render thread. Start with background I/O and
            // existing-texture streaming ops paused until the game settles into live gameplay.
            g_manager.SetDeferAllGpuInits(true);
            g_manager.SetIoPaused(true);
            g_manager.SetAllowExistingTextureOps(false);
            g_scanner.Configure(g_config);

            // Hook ID3D11Device::CreateTexture2D (vtable slot 5) and
            // ID3D11DeviceContext::Flush (vtable slot 111) so out-of-frame Flush() calls from
            // other mods (e.g. Hitch Hunter IdleGeometrySubmit) serialize with tiled texture creates.
            g_attachedDevice.store(device, std::memory_order_release);
            g_attachedContext.store(context, std::memory_order_release);
            if (PatchVTableSlotAtomic(device, 5, &hk_CreateTexture2D, g_origCreateTexture2D)) {
                logger::info("[D3D11Hooks] Hooked ID3D11Device::CreateTexture2D (vtable slot 5)");
                if (PatchVTableSlotAtomic(context, 111, &hk_ContextFlush, g_origContextFlush)) {
                    logger::info("[D3D11Hooks] Hooked ID3D11DeviceContext::Flush (vtable slot 111; out-of-frame flush serialization active)");
                } else {
                    g_attachedContext.store(nullptr, std::memory_order_release);
                    logger::warn("[D3D11Hooks] Failed to hook ID3D11DeviceContext::Flush (vtable slot 111)");
                }
            } else {
                g_attachedDevice.store(nullptr, std::memory_order_release);
                g_attachedContext.store(nullptr, std::memory_order_release);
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
            struct ScopedCreateFlag
            {
                bool prev;
                ScopedCreateFlag() noexcept : prev(t_inCreateDeviceAndSwapChain) { t_inCreateDeviceAndSwapChain = true; }
                ~ScopedCreateFlag() noexcept { t_inCreateDeviceAndSwapChain = prev; }
            } createGuard;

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

        HRESULT WINAPI hk_D3D11CreateDevice(
            IDXGIAdapter* pAdapter,
            D3D_DRIVER_TYPE DriverType,
            HMODULE Software,
            UINT Flags,
            const D3D_FEATURE_LEVEL* pFeatureLevels,
            UINT FeatureLevels,
            UINT SDKVersion,
            ID3D11Device** ppDevice,
            D3D_FEATURE_LEVEL* pFeatureLevel,
            ID3D11DeviceContext** ppImmediateContext)
        {
            const HRESULT hr = g_origD3D11CreateDevice(
                pAdapter,
                DriverType,
                Software,
                Flags,
                pFeatureLevels,
                FeatureLevels,
                SDKVersion,
                ppDevice,
                pFeatureLevel,
                ppImmediateContext);

            const bool isHardwareDriver =
                (DriverType == D3D_DRIVER_TYPE_HARDWARE) ||
                (DriverType == D3D_DRIVER_TYPE_UNKNOWN && pAdapter != nullptr);
            if (!t_inCreateDeviceAndSwapChain &&
                isHardwareDriver &&
                SUCCEEDED(hr) &&
                ppDevice && *ppDevice &&
                ppImmediateContext && *ppImmediateContext) {
                AttachToDevice(*ppDevice, *ppImmediateContext);
            }
            return hr;
        }

        void PollDebugHotkeys()
        {
            // Only listen to hotkeys while Skyrim is the focused foreground window so single-press keys
            // (F8/F10/PageUp/PageDown) never fire while alt-tabbed into other apps.
            if (!IsSkyrimForeground()) {
                g_prevStatusKeyDown = false;
                g_prevToggleKeyDown = false;
                g_prevFadeTestKeyDown = false;
                g_prevReloadKeyDown = false;
                return;
            }

            const bool modifiersOk = !g_config.requireCtrlShift ||
                (((::GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) &&
                 ((::GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0));

            auto checkRisingEdge = [modifiersOk](std::uint32_t vk, bool& prevDown) -> bool {
                if (vk == 0) {
                    prevDown = false;
                    return false;
                }
                const bool down = modifiersOk && ((::GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0);
                const bool triggered = down && !prevDown;
                prevDown = down;
                return triggered;
            };

            if (checkRisingEdge(g_config.statusHotkey, g_prevStatusKeyDown)) {
                const auto t = g_manager.GetTelemetry();
                const double fullMB = static_cast<double>(t.fullMipChainBytes) / (1024.0 * 1024.0);
                const double residentMB = static_cast<double>(t.residentMipBytes) / (1024.0 * 1024.0);
                const double savedMB = std::max(0.0, fullMB - residentMB);
                const auto toast = std::format(
                    "HardwareTextureStreaming: {} | Pool {:.0f}/{:.0f} MiB | Saved {:.0f} MiB | Tracked {}",
                    t.streamingActive ? "ON" : "PAUSED",
                    t.pool.LiveMB(),
                    t.pool.PoolMB(),
                    savedMB,
                    t.trackedTextures);
                logger::info("[Hotkey] {}", toast);
                g_scanner.RequestDiagnosticLog();
                g_scanner.LogCrosshairDiagnostic(g_manager);
                ShowToast(toast);
            }

            if (checkRisingEdge(g_config.toggleHotkey, g_prevToggleKeyDown)) {
                const bool next = !g_manager.IsStreamingEnabled();
                g_manager.SetStreamingEnabled(next);
                const auto toast = next
                    ? std::string("HardwareTextureStreaming: Streaming ON")
                    : std::string("HardwareTextureStreaming: Streaming PAUSED (Full-Res)");
                logger::info("[Hotkey] {}", toast);
                g_scanner.RequestDiagnosticLog();
                g_scanner.LogCrosshairDiagnostic(g_manager);
                ShowToast(toast);
            }

            if (checkRisingEdge(g_config.fadeTestHotkey, g_prevFadeTestKeyDown)) {
                g_manager.TriggerFadeTestSweep();
                logger::info("[Hotkey] Triggered smooth SetResourceMinLOD fade test sweep");
                ShowToast("HardwareTextureStreaming: Smooth MinLOD fade sweep");
            }

            if (checkRisingEdge(g_config.reloadConfigHotkey, g_prevReloadKeyDown)) {
                std::string status;
                if (!ReloadConfigFromIni(&status)) {
                    logger::warn("[Hotkey] INI reload warning: {}", status);
                    ShowToast("HardwareTextureStreaming: INI reload failed (check log)");
                } else {
                    logger::info("[Hotkey] {}", status);
                    ShowToast(status);
                }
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
            const double vramUseMB = static_cast<double>(t.vram.usageBytes) / (1024.0 * 1024.0);
            const double vramBudMB = static_cast<double>(t.vram.budgetBytes) / (1024.0 * 1024.0);
            const double vramFreeMB = static_cast<double>(t.vram.freeBytes) / (1024.0 * 1024.0);
            logger::info(
                "[Telemetry] active={} reserve={}({}) ioPaused={} tracked={} (bound={}, verified={}, loadCap={}, obs={}, unnamed={}, parseFail={}, asyncDds={}, pending={}, skipped={}, lockTimeouts={}, outFlushes={}) fading={} pinned3D={} inFlight={} | "
                "pool={:.1f}/{:.1f} MiB (peak={:.1f}, budget={:.0f}, chunks={}, compact={}t) | "
                "vram={:.0f}/{:.0f} MiB (free={:.0f}) | "
                "logical={:.1f}/{:.1f} MiB (saved={:.1f} MiB) | promo={} evict={} passes={} scan={:.2f}ms",
                t.streamingActive,
                t.vramReserveMode ? "ON" : "OFF",
                t.vramReserveEngaged ? "engaged" : "idle",
                g_manager.IsIoPaused(),
                t.trackedTextures,
                t.boundPathTextures,
                t.verifiedDdsTextures,
                t.totalLoadCaptured,
                GetLoadPathObservedCount(),
                GetUnnamedDdsStreamCount(),
                GetLoadPathParseFailCount(),
                GetAsyncDdsCreateCount(),
                t.pendingInitCount,
                t.totalSkipped,
                g_createFrameLockTimeouts.load(std::memory_order_relaxed),
                g_serializedOutOfFrameFlushes.load(std::memory_order_relaxed),
                t.activeFadingTextures,
                t.pinnedPreviewTextures,
                t.inFlightReads,
                t.pool.LiveMB(),
                t.pool.PoolMB(),
                t.pool.PeakLiveMB(),
                t.pool.BudgetMB(),
                t.pool.chunkCount,
                t.totalCompactedTiles,
                vramUseMB,
                vramBudMB,
                vramFreeMB,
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
            if (g_rendererEndHooked && !t_holdsRenderFrameLock) {
                if (g_renderFrameMutex.try_lock_for(std::chrono::milliseconds(250))) {
                    t_holdsRenderFrameLock = true;
                } else {
                    static std::atomic<std::uint32_t> s_beginTimeoutLogs{ 0 };
                    if (s_beginTimeoutLogs.fetch_add(1, std::memory_order_relaxed) < 5u) {
                        logger::warn("[D3D11Hooks] Renderer::Begin timed out acquiring frame lock; skipping streaming tick to avoid freeze");
                    }
                    g_origRendererBegin(renderer, windowID);
                    return;
                }
            }

            g_origRendererBegin(renderer, windowID);

            if (!g_manager.IsSupported()) {
                return;
            }

            const std::uint32_t tid = ::GetCurrentThreadId();
            const std::uint32_t prevTid = g_lastRenderThreadId.exchange(tid, std::memory_order_relaxed);
            if (prevTid != 0 && prevTid != tid) {
                logger::info("[D3D11Hooks] Render thread switched: {} -> {}", prevTid, tid);
            }

            const auto now = std::chrono::steady_clock::now();
            double rawDtSec = 1.0 / 60.0;
            if (g_lastFrameTime.time_since_epoch().count() != 0) {
                rawDtSec = std::chrono::duration<double>(now - g_lastFrameTime).count();
            }
            const double dtSec = std::clamp(rawDtSec, 0.0, 0.25);
            g_lastFrameTime = now;

            const bool onMainThread = (g_mainThreadId != 0 && tid == g_mainThreadId);

            // Track foreground focus transitions using real wall-clock time on BOTH the main thread
            // and the loading render thread. Previously g_focusSettleRemainingSec only decremented on
            // the main thread with dt clamped to 0.25s, so alt-tabbing back and immediately loading a
            // save left g_acceptTiledCreations=false for the entire loading screen, forcing thousands
            // of world textures to allocate non-tiled and exhaust VRAM.
            // On VR, players routinely keep the desktop mirror window unfocused or minimized while
            // rendering continuously to the HMD, so do not pause streaming on desktop focus loss.
            const bool isForeground = REL::Module::IsVR() ? true : IsSkyrimForeground();
            if (!isForeground) {
                if (g_wasForeground) {
                    logger::info("[D3D11Hooks] Window lost focus; pausing streaming/compaction until foreground settles");
                    g_wasForeground = false;
                    g_focusSettleUntil = now + std::chrono::milliseconds(3000);
                }
            } else {
                if (!g_wasForeground) {
                    logger::info("[D3D11Hooks] Window regained focus; holding streaming/compaction quiet for 3.0s");
                    g_wasForeground = true;
                    g_focusSettleUntil = now + std::chrono::milliseconds(3000);
                } else if (onMainThread && rawDtSec > 0.5 && g_wasScanningAllowed) {
                    // In-focus stalls (e.g. saves/menus) do not need the 3.0s Alt-Tab DWM cooldown.
                    logger::info("[D3D11Hooks] Detected {:.2f}s frame stall; holding streaming quiet for 0.25s", rawDtSec);
                    const auto stallUntil = now + std::chrono::milliseconds(250);
                    if (stallUntil > g_focusSettleUntil) {
                        g_focusSettleUntil = stallUntil;
                    }
                }
            }
            const bool focusSettled = (now >= g_focusSettleUntil);

            // SceneScanner, BSResource workers, and existing-texture streaming ops (SetResourceMinLOD,
            // evictions, promotions, tile-pool compaction/ResizeTilePool) ONLY run on Skyrim's Main Thread
            // after loading/menu AND Alt-Tab focus transitions have settled—giving WDDM/DWM/Streamline/DLSS-G
            // a completely quiet D3D11 context during fullscreen/iFlip transitions.
            if (!onMainThread) {
                g_loadingRenderThreadId.store(tid, std::memory_order_relaxed);
                g_loadingRenderThreadActive.store(true, std::memory_order_release);
                // Keep tiled texture creation active during loading screens once any brief Alt-Tab
                // DWM mode-switch settle has elapsed, even if the user alt-tabs out during a long load.
                g_acceptTiledCreations.store(focusSettled, std::memory_order_release);
                g_manager.SetAllowExistingTextureOps(false);
                g_manager.SetIoPaused(true);
                g_manager.SetLoadBurstMode(false);
                g_manager.SetSnapFades(false);
                const bool hasLoadScreenModel =
                    !g_config.compatibilityProbeOnly && focusSettled &&
                    SubmitLoadScreenSnapshotPins();
                g_manager.SetAllowPinnedPromotionsOnly(hasLoadScreenModel);
                g_postLoadSettleRemainingSec = kPostLoadSettleSec;
                g_scannerResetRequested.store(true, std::memory_order_release);
                g_wasScanningAllowed = false;
            } else {
                g_loadingRenderThreadActive.store(false, std::memory_order_release);
                if (g_scannerResetRequested.exchange(false, std::memory_order_acq_rel)) {
                    g_scanner.Reset();
                }

                const bool inTransition = IsLoadingOrMenuTransition();
                const bool faderOpen = !inTransition && IsFaderMenuOpen();
                if (!inTransition) {
                    ClearLoadScreenSnapshot();
                }

                // H4: Decline new tiled creations during unfocused gameplay or brief Alt-Tab settle;
                // during LoadingMenu/MainMenu transitions, allow tiled creation once focusSettled.
                g_acceptTiledCreations.store(
                    inTransition ? focusSettled : (isForeground && focusSettled),
                    std::memory_order_release);

                const bool previewMenuOpen = !inTransition && Is3DPreviewMenuOpen();
                g_previewMenuOpen.store(previewMenuOpen, std::memory_order_relaxed);
                if (g_config.compatibilityProbeOnly || inTransition || !isForeground) {
                    g_manager.SetAllowExistingTextureOps(false);
                    g_manager.SetIoPaused(true);
                    g_manager.SetLoadBurstMode(false);
                    g_manager.SetSnapFades(false);
                    bool hasLoadScreenModel = false;
                    if (!g_config.compatibilityProbeOnly && inTransition && focusSettled) {
                        if (g_loadScreenSnapshotRefreshPending.exchange(false, std::memory_order_acq_rel)) {
                            RefreshLoadScreenSnapshotOnMainThread();
                        }
                        hasLoadScreenModel = SubmitLoadScreenSnapshotPins();
                    }
                    g_manager.SetAllowPinnedPromotionsOnly(hasLoadScreenModel);
                    if (inTransition) {
                        g_postLoadSettleRemainingSec = kPostLoadSettleSec;
                        if (g_wasScanningAllowed) {
                            g_scanner.Reset();
                            g_wasScanningAllowed = false;
                        }
                    }
                } else if (g_postLoadSettleRemainingSec > 0.0) {
                    g_postLoadSettleRemainingSec = std::max(0.0, g_postLoadSettleRemainingSec - dtSec);
                    g_manager.SetAllowExistingTextureOps(false);
                    g_manager.SetAllowPinnedPromotionsOnly(false);
                    g_manager.SetIoPaused(true);
                    g_manager.SetLoadBurstMode(false);
                    g_manager.SetSnapFades(false);
                } else if (!focusSettled) {
                    g_manager.SetAllowExistingTextureOps(false);
                    g_manager.SetAllowPinnedPromotionsOnly(false);
                    g_manager.SetIoPaused(true);
                    g_manager.SetLoadBurstMode(false);
                    g_manager.SetSnapFades(false);
                } else {
                    if (!g_wasScanningAllowed) {
                        logger::info("[D3D11Hooks] Gameplay settled on main thread {} (fader={}); enabling scene scanner and async I/O", tid, faderOpen);
                        g_wasScanningAllowed = true;
                        const auto attachedCnt = g_attachedDeviceCreates.load(std::memory_order_relaxed);
                        const auto otherCnt = g_otherDeviceCreates.load(std::memory_order_relaxed);
                        if (attachedCnt == 0u && otherCnt >= 8u &&
                            !g_deviceMismatchLogged.exchange(true, std::memory_order_acq_rel)) {
                            logger::error(
                                "[D3D11Hooks] Attached D3D11 device observed 0 CreateTexture2D calls while another device observed {} calls "
                                "(an overlay or helper may have created an earlier D3D11 device before Skyrim); streaming may be inactive.",
                                otherCnt);
                        }
                    }
                    g_manager.SetAllowExistingTextureOps(true);
                    g_manager.SetAllowPinnedPromotionsOnly(false);
                    g_manager.SetIoPaused(false);
                    g_manager.SetSnapFades(faderOpen);
                    PollDebugHotkeys();
                    g_scanner.Step(g_manager, previewMenuOpen);
                    g_manager.SetLoadBurstMode(faderOpen || g_scanner.IsInPostResetBurst());
                }
            }

            g_manager.TickRenderThread(dtSec);
            MaybeLogTelemetry(now);
        }

        void hk_RendererEnd(RE::BSGraphics::Renderer* renderer)
        {
            const bool onLoadingThread =
                t_holdsRenderFrameLock &&
                g_mainThreadId != 0 &&
                ::GetCurrentThreadId() != g_mainThreadId;

            std::chrono::steady_clock::time_point tEnd0{};
            if (onLoadingThread) {
                tEnd0 = std::chrono::steady_clock::now();
            }

            g_origRendererEnd(renderer);

            if (t_holdsRenderFrameLock) {
                std::uint32_t sleepMs = 0u;
                if (onLoadingThread) {
                    const auto tEnd1 = std::chrono::steady_clock::now();
                    const double endMs = std::chrono::duration<double, std::milli>(tEnd1 - tEnd0).count();
                    double totalFrameMs = 0.0;
                    if (g_lastLoadingEndTime.time_since_epoch().count() != 0) {
                        totalFrameMs = std::chrono::duration<double, std::milli>(tEnd1 - g_lastLoadingEndTime).count();
                    }
                    g_lastLoadingEndTime = tEnd1;

                    constexpr std::uint64_t kLoaderActivityWindowMs = 250u;
                    const std::uint64_t nowTickMs = ::GetTickCount64();
                    const std::uint64_t lastTouchMs = g_lastLoaderLockTouchMs.load(std::memory_order_relaxed);
                    const bool loadersActive =
                        (g_frameLockWaiters.load(std::memory_order_acquire) > 0u) ||
                        (lastTouchMs != 0u && nowTickMs >= lastTouchMs && (nowTickMs - lastTouchMs) <= kLoaderActivityWindowMs);
                    sleepMs = g_loadingYieldController.OnLoadingFrameEnd(endMs, totalFrameMs, loadersActive);
                } else {
                    g_loadingYieldController.Reset();
                    g_lastLoadingEndTime = {};
                }

                t_holdsRenderFrameLock = false;
                g_renderFrameMutex.unlock();

                // On Skyrim's dedicated loading render thread, shift most of any Present /
                // framerate-limiter pacing sleep outside g_renderFrameMutex so async texture
                // loaders aren't starved for ~15ms per 60Hz loading frame. On the main thread
                // (or when sleepMs == 0), only yield the quantum if a loader is actively waiting.
                if (sleepMs > 0u) {
                    ::Sleep(sleepMs);
                } else if (g_frameLockWaiters.load(std::memory_order_acquire) > 0u) {
                    ::SwitchToThread();
                }
            }
        }

        std::uintptr_t NukemDetourFallback(std::uintptr_t target, std::uintptr_t detour)
        {
            return Detours::X64::DetourFunction(target, detour);
        }

        void InstallRendererFrameHooks()
        {
            if (!g_rendererBeginHooked) {
                const REL::RelocationID beginId{ 75460, 77245 };
                const auto targetAddr = beginId.address();
                if (!targetAddr) {
                    logger::error("[D3D11Hooks] Could not resolve BSGraphics::Renderer::Begin");
                } else {
                    const auto res = InstallSafeDetour(
                        targetAddr,
                        reinterpret_cast<std::uintptr_t>(&hk_RendererBegin),
                        &NukemDetourFallback);
                    if (!res.trampoline) {
                        logger::error("[D3D11Hooks] Failed to detour BSGraphics::Renderer::Begin");
                    } else {
                        g_origRendererBegin = reinterpret_cast<RendererBeginFn>(res.trampoline);
                        g_rendererBeginHooked = true;
                        logger::info(
                            "[D3D11Hooks] Hooked BSGraphics::Renderer::Begin (mode={}, swapchain-free per-frame tick)",
                            DetourKindName(res.kind));
                    }
                }
            }

            if (!g_rendererEndHooked) {
                const REL::RelocationID endId{ 75461, 77246 };
                const auto targetAddr = endId.address();
                if (!targetAddr) {
                    logger::error("[D3D11Hooks] Could not resolve BSGraphics::Renderer::End");
                } else {
                    const auto res = InstallSafeDetour(
                        targetAddr,
                        reinterpret_cast<std::uintptr_t>(&hk_RendererEnd),
                        &NukemDetourFallback);
                    if (!res.trampoline) {
                        logger::error("[D3D11Hooks] Failed to detour BSGraphics::Renderer::End");
                    } else {
                        g_origRendererEnd = reinterpret_cast<RendererEndFn>(res.trampoline);
                        g_rendererEndHooked = true;
                        logger::info(
                            "[D3D11Hooks] Hooked BSGraphics::Renderer::End (mode={}, frame-window serialization active)",
                            DetourKindName(res.kind));
                    }
                }
            }
        }
        CoexistenceStatus DetectCoexistenceStatus()
        {
            CoexistenceStatus status{};
            status.textureDownscalerLoaded = (::GetModuleHandleW(L"TextureDownscaler.dll") != nullptr);
            status.hitchHunterLoaded = (::GetModuleHandleW(L"HitchHunter.dll") != nullptr);

            if (HMODULE spsMod = ::GetModuleHandleW(L"SPS.dll")) {
                status.spsLoaded = true;
                // SPS enables [TextureStream] bEnabled=true & bLoadReduced=true by default unless overridden
                // in SPS.ini or SPS_User.ini (saved by SPS's in-game menu).
                bool spsEnabled = true;
                bool spsLoadReduced = true;

                auto parseBool = [](const char* val, bool fallback) -> bool {
                    if (!val) {
                        return fallback;
                    }
                    std::string s(val);
                    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
                    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
                    for (char& c : s) {
                        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    }
                    if (s == "true" || s == "1" || s == "yes") return true;
                    if (s == "false" || s == "0" || s == "no") return false;
                    return fallback;
                };

                auto applySpsIni = [&](const std::filesystem::path& path) {
                    if (!std::filesystem::exists(path)) {
                        return;
                    }
                    CSimpleIniA ini;
                    ini.SetUnicode();
                    if (ini.LoadFile(path.c_str()) < 0) {
                        return;
                    }
                    if (const char* v = ini.GetValue("TextureStream", "bEnabled", nullptr)) {
                        spsEnabled = parseBool(v, spsEnabled);
                    }
                    if (const char* v = ini.GetValue("TextureStream", "bLoadReduced", nullptr)) {
                        spsLoadReduced = parseBool(v, spsLoadReduced);
                    }
                };

                wchar_t spsPathBuf[MAX_PATH]{};
                if (::GetModuleFileNameW(spsMod, spsPathBuf, MAX_PATH) > 0) {
                    const auto spsDir = std::filesystem::path(spsPathBuf).parent_path();
                    applySpsIni(spsDir / L"SPS.ini");
                    applySpsIni(spsDir / L"SPS_User.ini");
                }
                status.spsTextureStreamActive = spsEnabled || spsLoadReduced;
            }
            return status;
        }

        void LogCoexistenceStatusOnce()
        {
            static bool s_logged = false;
            if (s_logged) {
                return;
            }
            s_logged = true;
            const auto status = DetectCoexistenceStatus();
            if (status.spsLoaded) {
                if (status.spsTextureStreamActive) {
                    logger::warn(
                        "[Coexistence] SPS.dll detected with [TextureStream] enabled! "
                        "Disable Texture Streaming in the SPS in-game menu or set bEnabled=false and bLoadReduced=false "
                        "under [TextureStream] in SPS.ini so both texture streamers do not conflict.");
                } else {
                    logger::info("[Coexistence] SPS.dll detected with [TextureStream] disabled (coexistence OK)");
                }
            }
            if (status.textureDownscalerLoaded) {
                logger::warn(
                    "[Coexistence] TextureDownscaler.dll detected alongside HardwareTextureStreaming. "
                    "Use only one runtime texture downscaler/streamer at a time.");
            }
            if (status.hitchHunterLoaded) {
                logger::info(
                    "[Coexistence] HitchHunter.dll detected; ID3D11DeviceContext::Flush serialization active for IdleGeometrySubmit safety");
            }
        }
    }

    void InstallEarlyHooks(const Config& config, std::uint32_t mainThreadId, std::filesystem::path iniPath)
    {
        {
            std::scoped_lock lk(g_configMutex);
            g_config = config;
        }
        g_pin3DPreviewsFullRes.store(config.pin3DPreviewsFullRes, std::memory_order_relaxed);
        g_mainThreadId = mainThreadId;
        g_iniPath = std::move(iniPath);
        if (!g_config.enabled) {
            logger::info("[D3D11Hooks] Disabled via INI");
            return;
        }

        InstallBSResourceReadHooks();

        HMODULE d3d11 = ::GetModuleHandleW(L"d3d11.dll");
        if (!d3d11) {
            d3d11 = ::LoadLibraryW(L"d3d11.dll");
        }
        if (d3d11) {
            const auto proc = reinterpret_cast<std::uintptr_t>(::GetProcAddress(d3d11, "D3D11CreateDeviceAndSwapChain"));
            if (proc) {
                const auto res = InstallSafeDetour(
                    proc,
                    reinterpret_cast<std::uintptr_t>(&hk_D3D11CreateDeviceAndSwapChain),
                    &NukemDetourFallback);
                if (res.trampoline) {
                    g_origD3D11CreateDeviceAndSwapChain = reinterpret_cast<D3D11CreateDeviceAndSwapChainFn>(res.trampoline);
                    logger::info(
                        "[D3D11Hooks] Installed pass-through hook on d3d11!D3D11CreateDeviceAndSwapChain (mode={})",
                        DetourKindName(res.kind));
                } else {
                    logger::error("[D3D11Hooks] Failed to hook d3d11!D3D11CreateDeviceAndSwapChain");
                }
            }
            if (REL::Module::IsVR()) {
                const auto createDevProc = reinterpret_cast<std::uintptr_t>(::GetProcAddress(d3d11, "D3D11CreateDevice"));
                if (createDevProc) {
                    const auto res = InstallSafeDetour(
                        createDevProc,
                        reinterpret_cast<std::uintptr_t>(&hk_D3D11CreateDevice),
                        &NukemDetourFallback);
                    if (res.trampoline) {
                        g_origD3D11CreateDevice = reinterpret_cast<D3D11CreateDeviceFn>(res.trampoline);
                        logger::info(
                            "[D3D11Hooks] Installed VR pass-through hook on d3d11!D3D11CreateDevice (mode={})",
                            DetourKindName(res.kind));
                    } else {
                        logger::warn("[D3D11Hooks] Failed to hook d3d11!D3D11CreateDevice (VR fallback)");
                    }
                }
            }
        }

        InstallRendererFrameHooks();
    }

    void EnsureLateAttach()
    {
        if (!g_config.enabled) {
            return;
        }
        InstallRendererFrameHooks();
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
        g_dataLoaded.store(true, std::memory_order_release);
        HarvestLoadScreenExclusions();
        HarvestGrassExclusions();
        LogCoexistenceStatusOnce();
        if (!g_loadScreenSinkRegistered) {
            if (auto* ui = RE::UI::GetSingleton()) {
                ui->AddEventSink<RE::MenuOpenCloseEvent>(&g_loadScreenMenuSink);
                g_loadScreenSinkRegistered = true;
            }
        }
    }

    void OnGameStateReset()
    {
        g_manager.SetAllowExistingTextureOps(false);
        g_manager.SetIoPaused(true);
        g_scannerResetRequested.store(true, std::memory_order_release);
    }

    StreamerTelemetry GetTelemetrySnapshot()
    {
        return g_manager.GetTelemetry();
    }

    ScannerTelemetry GetScannerTelemetry()
    {
        ScannerTelemetry s{};
        s.completedPasses = g_scanner.CompletedPasses();
        s.lastStepMs = g_scanner.LastStepMs();
        s.previewMenuOpen = g_previewMenuOpen.load(std::memory_order_relaxed);
        s.autoExcludedLoadScreenFolders = static_cast<std::uint32_t>(g_autoLoadScreenExclusions.size());
        return s;
    }

    CoexistenceStatus GetCoexistenceStatus()
    {
        CoexistenceStatus status{};
        {
            std::scoped_lock lk(g_coexistenceCacheMutex);
            const auto now = std::chrono::steady_clock::now();
            if (g_coexistenceCachedAt.time_since_epoch().count() == 0 ||
                (now - g_coexistenceCachedAt) >= std::chrono::seconds(5)) {
                g_cachedCoexistence = DetectCoexistenceStatus();
                g_coexistenceCachedAt = now;
            }
            status = g_cachedCoexistence;
        }
        const auto attachedCnt = g_attachedDeviceCreates.load(std::memory_order_relaxed);
        const auto otherCnt = g_otherDeviceCreates.load(std::memory_order_relaxed);
        status.deviceMismatchSuspected = (attachedCnt == 0u && otherCnt >= 8u);
        return status;
    }

    Config GetRuntimeConfig()
    {
        std::scoped_lock lk(g_configMutex);
        return g_config;
    }

    void ApplyRuntimeConfigLive(const Config& newConfig)
    {
        Config merged = newConfig;
        AppendAutoLoadScreenExclusions(merged);
        AppendAutoGrassExclusions(merged);
        {
            std::scoped_lock lk(g_configMutex);
            g_config.statsIntervalSeconds = merged.statsIntervalSeconds;
            g_config.enableCompaction = merged.enableCompaction;
            g_config.minResidentDimension = merged.minResidentDimension;
            g_config.maxResidentDimension = merged.maxResidentDimension;
            g_config.safetyMultiplier = merged.safetyMultiplier;
            g_config.lodBias = merged.lodBias;
            g_config.fadeDurationMs = merged.fadeDurationMs;
            g_config.evictDelaySeconds = merged.evictDelaySeconds;
            g_config.uploadBudgetMBPerFrame = merged.uploadBudgetMBPerFrame;
            g_config.sceneScanBudgetMs = merged.sceneScanBudgetMs;
            g_config.vramReserveMB = merged.vramReserveMB;
            g_config.vramRefillGapMB = merged.vramRefillGapMB;
            g_config.pin3DPreviewsFullRes = merged.pin3DPreviewsFullRes;
            g_config.exclusionSubstrings = merged.exclusionSubstrings;
            g_config.grassExclusionSubstrings = merged.grassExclusionSubstrings;
            g_config.requireCtrlShift = merged.requireCtrlShift;
            g_config.statusHotkey = merged.statusHotkey;
            g_config.toggleHotkey = merged.toggleHotkey;
            g_config.fadeTestHotkey = merged.fadeTestHotkey;
            g_config.reloadConfigHotkey = merged.reloadConfigHotkey;
            merged = g_config;
        }
        g_pin3DPreviewsFullRes.store(merged.pin3DPreviewsFullRes, std::memory_order_relaxed);
        if (g_manager.IsSupported()) {
            g_manager.ApplyRuntimeConfig(merged);
        }
        g_scanner.Configure(merged);
    }

    bool SaveCurrentConfigToIni(std::string* errorOut)
    {
        const Config cfg = GetRuntimeConfig();
        const bool ok = SaveConfigToFile(g_iniPath, cfg, errorOut);
        if (ok) {
            logger::info("[Config] Saved settings to {}", g_iniPath.string());
        } else if (errorOut) {
            logger::warn("[Config] Failed to save INI: {}", *errorOut);
        }
        return ok;
    }

    bool ReloadConfigFromIni(std::string* statusOut)
    {
        std::string warning;
        const Config reloaded = LoadConfigFromFile(g_iniPath, &warning);
        if (!warning.empty()) {
            if (statusOut) {
                *statusOut = warning;
            }
            return false;
        }
        ApplyRuntimeConfigLive(reloaded);
        if (statusOut) {
            *statusOut = std::format(
                "HardwareTextureStreaming: INI reloaded (LodBias={:.2f}, MinRes={}, MaxRes={}, VramReserve={} MiB)",
                reloaded.lodBias,
                reloaded.minResidentDimension,
                reloaded.maxResidentDimension,
                reloaded.vramReserveMB);
        }
        return true;
    }

    void ResetRuntimeDefaults()
    {
        Config defaults{};
        {
            std::scoped_lock lk(g_configMutex);
            // Keep startup-only fields (poolBudgetMB, chunkSizeMB, workerThreads, etc.) from active session.
            defaults.enabled = g_config.enabled;
            defaults.poolBudgetMB = g_config.poolBudgetMB;
            defaults.chunkSizeMB = g_config.chunkSizeMB;
            defaults.minStreamDimension = g_config.minStreamDimension;
            defaults.workerThreads = g_config.workerThreads;
            defaults.verifyDdsBeforeEvict = g_config.verifyDdsBeforeEvict;
            defaults.compatibilityProbeOnly = g_config.compatibilityProbeOnly;
        }
        ApplyRuntimeConfigLive(defaults);
    }

    void SetStreamingEnabledLive(bool enabled)
    {
        if (g_manager.IsSupported()) {
            g_manager.SetStreamingEnabled(enabled);
        }
    }

    void TriggerFadeTestLive()
    {
        if (g_manager.IsSupported()) {
            g_manager.TriggerFadeTestSweep();
        }
    }

    void LogCrosshairDiagnosticLive()
    {
        if (g_manager.IsSupported()) {
            g_scanner.RequestDiagnosticLog();
            g_scanner.LogCrosshairDiagnostic(g_manager);
        }
    }
}
