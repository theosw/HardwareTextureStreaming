#include "skse/MenuIntegration.h"

#include "skse/D3D11Hooks.h"

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <format>
#include <string>

namespace stt::skse
{
    namespace smf
    {
        using RenderFunction = void(__stdcall*)();

        struct Vec2
        {
            float x = 0.0f;
            float y = 0.0f;
        };

        inline HMODULE Module() noexcept
        {
            static HMODULE mod = ::GetModuleHandleW(L"SKSEMenuFramework.dll");
            return mod;
        }

        template <typename Fn>
        Fn GetProc(const char* name) noexcept
        {
            const HMODULE mod = Module();
            return mod ? reinterpret_cast<Fn>(::GetProcAddress(mod, name)) : nullptr;
        }

        inline bool IsInstalled() noexcept
        {
            return ::GetModuleHandleW(L"SKSEMenuFramework.dll") != nullptr;
        }

        inline float Version() noexcept
        {
            static const auto fn = GetProc<float (*)()>("GetMenuFrameworkVersion");
            return fn ? fn() : 0.0f;
        }

        inline bool AddSectionItem(const char* path, RenderFunction renderFn) noexcept
        {
            static const auto fn = GetProc<void (*)(const char*, RenderFunction)>("AddSectionItem");
            if (!fn) {
                return false;
            }
            fn(path, renderFn);
            return true;
        }

        inline bool Button(const char* label) noexcept
        {
            static const auto fn = GetProc<bool (*)(const char*, Vec2)>("igButton");
            return fn && fn(label, Vec2{});
        }

        inline bool Checkbox(const char* label, bool* value) noexcept
        {
            static const auto fn = GetProc<bool (*)(const char*, bool*)>("igCheckbox");
            return fn && fn(label, value);
        }

        inline bool SliderFloat(const char* label, float* value, float minVal, float maxVal, const char* fmt) noexcept
        {
            static const auto fn = GetProc<bool (*)(const char*, float*, float, float, const char*, int)>("igSliderFloat");
            return fn && fn(label, value, minVal, maxVal, fmt, 0);
        }

        inline bool SliderInt(const char* label, int* value, int minVal, int maxVal, const char* fmt) noexcept
        {
            static const auto fn = GetProc<bool (*)(const char*, int*, int, int, const char*, int)>("igSliderInt");
            return fn && fn(label, value, minVal, maxVal, fmt, 0);
        }

        inline bool Combo(const char* label, int* currentItem, const char* const* items, int itemCount) noexcept
        {
            static const auto fn = GetProc<bool (*)(const char*, int*, const char* const*, int, int)>("igCombo_Str_arr");
            return fn && fn(label, currentItem, items, itemCount, -1);
        }

        inline void ProgressBar(float fraction, const char* overlay) noexcept
        {
            static const auto fn = GetProc<void (*)(float, Vec2, const char*)>("igProgressBar");
            if (fn) {
                fn(std::clamp(fraction, 0.0f, 1.0f), Vec2{ -1.0f, 0.0f }, overlay);
            }
        }

        inline void SameLine() noexcept
        {
            static const auto fn = GetProc<void (*)(float, float)>("igSameLine");
            if (fn) {
                fn(0.0f, -1.0f);
            }
        }

        inline void Spacing() noexcept
        {
            static const auto fn = GetProc<void (*)()>("igSpacing");
            if (fn) {
                fn();
            }
        }

        inline void Separator() noexcept
        {
            static const auto fn = GetProc<void (*)()>("igSeparator");
            if (fn) {
                fn();
            }
        }

        inline void SeparatorText(const char* label) noexcept
        {
            static const auto fn = GetProc<void (*)(const char*)>("igSeparatorText");
            if (fn) {
                fn(label);
            }
        }

        inline void PushStyleColorText(std::uint32_t abgr) noexcept
        {
            static const auto fn = GetProc<void (*)(int, std::uint32_t)>("igPushStyleColor_U32");
            if (fn) {
                fn(0 /* ImGuiCol_Text */, abgr);
            }
        }

        inline void PopStyleColor() noexcept
        {
            static const auto fn = GetProc<void (*)(int)>("igPopStyleColor");
            if (fn) {
                fn(1);
            }
        }

        inline void BeginDisabled(bool disabled) noexcept
        {
            static const auto fn = GetProc<void (*)(bool)>("igBeginDisabled");
            if (fn) {
                fn(disabled);
            }
        }

        inline void EndDisabled() noexcept
        {
            static const auto fn = GetProc<void (*)()>("igEndDisabled");
            if (fn) {
                fn();
            }
        }

        inline void Text(const char* fmt, ...) noexcept
        {
            static const auto fn = GetProc<void (*)(const char*, va_list)>("igTextV");
            if (!fn) {
                return;
            }
            va_list args;
            va_start(args, fmt);
            fn(fmt, args);
            va_end(args);
        }

        inline void TextDisabled(const char* fmt, ...) noexcept
        {
            static const auto fn = GetProc<void (*)(const char*, va_list)>("igTextDisabledV");
            if (!fn) {
                return;
            }
            va_list args;
            va_start(args, fmt);
            fn(fmt, args);
            va_end(args);
        }

        inline void TextWrapped(const char* fmt, ...) noexcept
        {
            static const auto fn = GetProc<void (*)(const char*, va_list)>("igTextWrappedV");
            if (!fn) {
                return;
            }
            va_list args;
            va_start(args, fmt);
            fn(fmt, args);
            va_end(args);
        }

        inline void BulletText(const char* fmt, ...) noexcept
        {
            static const auto fn = GetProc<void (*)(const char*, va_list)>("igBulletTextV");
            if (!fn) {
                return;
            }
            va_list args;
            va_start(args, fmt);
            fn(fmt, args);
            va_end(args);
        }

        inline bool IsItemHovered() noexcept
        {
            static const auto fn = GetProc<bool (*)(int)>("igIsItemHovered");
            return fn && fn(0);
        }

        inline void SetTooltip(const char* fmt, ...) noexcept
        {
            static const auto fn = GetProc<void (*)(const char*, va_list)>("igSetTooltipV");
            if (!fn) {
                return;
            }
            va_list args;
            va_start(args, fmt);
            fn(fmt, args);
            va_end(args);
        }

        inline void TooltipOnHover(const char* text) noexcept
        {
            if (IsItemHovered()) {
                SetTooltip("%s", text);
            }
        }
    }

    namespace
    {
        constexpr std::uint32_t kColGreen = 0xFF66E080;  // ABGR
        constexpr std::uint32_t kColYellow = 0xFF55D4FF; // ABGR
        constexpr std::uint32_t kColRed = 0xFF5C6BFF;    // ABGR
        constexpr std::uint32_t kColCyan = 0xFFFFD866;   // ABGR

        std::string g_statusBanner;
        std::uint32_t g_lastReserveNonZeroMB = 1024;
        bool g_registered = false;

        void RenderActionButtons()
        {
            smf::Spacing();
            smf::Separator();
            if (smf::Button("Save to INI")) {
                std::string err;
                if (SaveCurrentConfigToIni(&err)) {
                    g_statusBanner = "Saved settings to HardwareTextureStreaming.ini.";
                } else {
                    g_statusBanner = "Save failed: " + err;
                }
            }
            smf::TooltipOnHover("Write current settings to HardwareTextureStreaming.ini (preserves comments and custom exclusions).");
            smf::SameLine();
            if (smf::Button("Reload INI")) {
                std::string status;
                if (ReloadConfigFromIni(&status)) {
                    g_statusBanner = status;
                } else {
                    g_statusBanner = "Reload failed: " + status;
                }
            }
            smf::SameLine();
            if (smf::Button("Reset Defaults")) {
                ResetRuntimeDefaults();
                g_statusBanner = "Reset runtime settings to defaults (click Save to INI to persist).";
            }

            if (!g_statusBanner.empty()) {
                smf::Spacing();
                smf::PushStyleColorText(kColCyan);
                smf::TextWrapped("%s", g_statusBanner.c_str());
                smf::PopStyleColor();
            }
        }

        void __stdcall RenderOverview()
        {
            const auto t = GetTelemetrySnapshot();
            const auto s = GetScannerTelemetry();
            const auto cfg = GetRuntimeConfig();
            const auto compat = GetCoexistenceStatus();

            if (compat.deviceMismatchSuspected) {
                smf::PushStyleColorText(kColRed);
                smf::TextWrapped(
                    "WARNING: Attached D3D11 device has seen 0 textures while another device created textures. "
                    "An overlay or graphics helper may have created an earlier device before Skyrim; check HardwareTextureStreaming.log.");
                smf::PopStyleColor();
                smf::Spacing();
            }
            if (compat.spsTextureStreamActive) {
                smf::PushStyleColorText(kColRed);
                smf::TextWrapped(
                    "WARNING: Skyrim Performance Solution (SPS) Texture Streaming is enabled. "
                    "Disable Texture Streaming in the SPS menu (or set bEnabled = false and bLoadReduced = false under [TextureStream] in SPS.ini) so both streamers do not conflict.");
                smf::PopStyleColor();
                smf::Spacing();
            }
            if (compat.textureDownscalerLoaded) {
                smf::PushStyleColorText(kColYellow);
                smf::TextWrapped(
                    "WARNING: TextureDownscaler.dll is also loaded. Running two runtime texture downscalers/streamers together can cause broken textures or wasted VRAM.");
                smf::PopStyleColor();
                smf::Spacing();
            }

            smf::SeparatorText("Status");
            if (!t.tiledResourcesSupported) {
                smf::PushStyleColorText(kColRed);
                smf::Text("D3D11.2 Tiled Resources: INACTIVE / UNSUPPORTED");
                smf::PopStyleColor();
                smf::TextWrapped("Check HardwareTextureStreaming.log for initialization details.");
                return;
            }

            const std::uint32_t stateCol = t.streamingActive
                ? (t.vramReserveMode && !t.vramReserveEngaged ? kColCyan : kColGreen)
                : kColYellow;
            const char* stateLabel = !t.streamingActive
                ? "PAUSED (Forced Full-Res A/B Mode)"
                : (t.vramReserveMode
                       ? (t.vramReserveEngaged ? "ACTIVE (VRAM-Reserve Engaged)" : "IDLE (VRAM-Reserve Headroom OK)")
                       : "ACTIVE (Always-On Streaming)");
            smf::PushStyleColorText(stateCol);
            smf::Text("State: %s  |  D3D11.2 Tiled Tier %d", stateLabel, static_cast<int>(t.tiledTier));
            smf::PopStyleColor();

            bool streamingOn = t.streamingActive;
            if (smf::Checkbox("Enable Live Texture Streaming (A/B Toggle)", &streamingOn)) {
                SetStreamingEnabledLive(streamingOn);
                g_statusBanner = streamingOn
                    ? "Streaming enabled."
                    : "Streaming paused (promoting tracked textures to full resolution).";
            }
            smf::TooltipOnHover("Uncheck to force all tracked textures back to full allowed resolution for instant visual A/B comparison.");

            smf::Spacing();
            smf::SeparatorText("VRAM & Tile Pool");
            constexpr double kMiB = 1024.0 * 1024.0;
            const double fullMB = static_cast<double>(t.fullMipChainBytes) / kMiB;
            const double residentMB = static_cast<double>(t.residentMipBytes) / kMiB;
            const double savedMB = std::max(0.0, fullMB - residentMB);

            if (t.vram.valid && t.vram.budgetBytes > 0) {
                const double useMB = static_cast<double>(t.vram.usageBytes) / kMiB;
                const double budMB = static_cast<double>(t.vram.budgetBytes) / kMiB;
                const double freeMB = static_cast<double>(t.vram.freeBytes) / kMiB;
                const double demotedMB = static_cast<double>(t.vram.demotedBytes) / kMiB;
                const float frac = static_cast<float>(useMB / std::max(1.0, budMB));
                const auto overlay = std::format(
                    "GPU VRAM: {:.0f} / {:.0f} MiB (Free: {:.0f} MiB)",
                    useMB,
                    budMB,
                    freeMB);
                smf::ProgressBar(frac, overlay.c_str());
                if (demotedMB > 0.5) {
                    smf::PushStyleColorText(kColRed);
                    smf::Text("WDDM Demoted VRAM: %.1f MiB (VRAM pressure detected)", demotedMB);
                    smf::PopStyleColor();
                }
            } else {
                smf::TextDisabled("GPU VRAM metrics pending first render tick...");
            }

            const double poolLive = t.pool.LiveMB();
            const double poolAlloc = t.pool.PoolMB();
            const double poolBudget = std::max(1.0, t.pool.BudgetMB());
            const auto poolOverlay = std::format(
                "Tile Pool: {:.0f} MiB live / {:.0f} MiB alloc (Cap: {:.0f} MiB, Peak: {:.0f} MiB)",
                poolLive,
                poolAlloc,
                poolBudget,
                t.pool.PeakLiveMB());
            smf::ProgressBar(static_cast<float>(poolLive / poolBudget), poolOverlay.c_str());

            smf::PushStyleColorText(kColGreen);
            smf::Text(
                "Estimated Texture VRAM Saved: %.0f MiB (%.2f GiB)  [Resident %.0f / Full %.0f MiB]",
                savedMB,
                savedMB / 1024.0,
                residentMB,
                fullMB);
            smf::PopStyleColor();

            smf::Spacing();
            smf::SeparatorText("Streaming Telemetry");
            smf::BulletText(
                "Tracked Textures: %u  (Bound: %u, Verified: %u, Load-Captured: %llu)",
                t.trackedTextures,
                t.boundPathTextures,
                t.verifiedDdsTextures,
                static_cast<unsigned long long>(t.totalLoadCaptured));
            smf::BulletText(
                "Promotions: %llu  |  Evictions: %llu  |  Active Fades: %u  |  In-Flight Reads: %u",
                static_cast<unsigned long long>(t.totalPromotions),
                static_cast<unsigned long long>(t.totalEvictions),
                t.activeFadingTextures,
                t.inFlightReads);
            smf::BulletText(
                "Pinned 3D Previews: %u  |  Pool Chunks: %u  |  Compacted Tiles: %llu",
                t.pinnedPreviewTextures,
                t.pool.chunkCount,
                static_cast<unsigned long long>(t.totalCompactedTiles));
            smf::BulletText(
                "Scene Scanner: %llu passes  (%.2f ms/frame, budget %.2f ms)  |  Auto-Excluded Load Screens: %u",
                static_cast<unsigned long long>(s.completedPasses),
                s.lastStepMs,
                cfg.sceneScanBudgetMs,
                s.autoExcludedLoadScreenFolders);

            RenderActionButtons();
        }

        void __stdcall RenderStreamingSettings()
        {
            Config cfg = GetRuntimeConfig();
            bool changed = false;

            if (cfg.vramReserveMB > 0) {
                g_lastReserveNonZeroMB = cfg.vramReserveMB;
            }

            smf::SeparatorText("VRAM-Reserve Gate");
            bool reserveMode = (cfg.vramReserveMB > 0);
            if (smf::Checkbox("Only Stream / Evict When Free VRAM Drops Below Reserve", &reserveMode)) {
                cfg.vramReserveMB = reserveMode ? std::max<std::uint32_t>(256u, g_lastReserveNonZeroMB) : 0u;
                changed = true;
            }
            smf::TooltipOnHover(
                "OFF (default): Always-active streaming for maximum VRAM headroom.\n"
                "ON: Stays idle and keeps textures sharp while free GPU VRAM exceeds the reserve; engages automatically under pressure.");

            smf::BeginDisabled(!reserveMode);
            int reserveMB = static_cast<int>(std::clamp<std::uint32_t>(
                reserveMode ? cfg.vramReserveMB : g_lastReserveNonZeroMB, 256u, 6144u));
            if (smf::SliderInt("Free VRAM Reserve", &reserveMB, 256, 6144, "%d MiB")) {
                reserveMB = std::clamp(((reserveMB + 128) / 256) * 256, 256, 6144);
                cfg.vramReserveMB = static_cast<std::uint32_t>(reserveMB);
                g_lastReserveNonZeroMB = cfg.vramReserveMB;
                changed = true;
            }
            smf::TooltipOnHover("Engage streaming and evictions whenever free dedicated VRAM drops below this amount (256 MiB steps).");

            int refillMB = static_cast<int>(std::clamp<std::uint32_t>(cfg.vramRefillGapMB, 256u, 4096u));
            if (smf::SliderInt("Refill Hysteresis Gap", &refillMB, 256, 4096, "+%d MiB")) {
                refillMB = std::clamp(((refillMB + 128) / 256) * 256, 256, 4096);
                cfg.vramRefillGapMB = static_cast<std::uint32_t>(refillMB);
                changed = true;
            }
            smf::TooltipOnHover("Extra free VRAM required above the reserve before disengaging and smoothly refilling visible textures.");
            smf::EndDisabled();

            smf::Spacing();
            smf::SeparatorText("Resolution & Quality");

            constexpr std::array<std::uint32_t, 4> kMinResVals = { 128u, 256u, 512u, 1024u };
            constexpr const char* kMinResLabels[] = { "128 px", "256 px (Default)", "512 px", "1024 px" };
            int minResIdx = 1;
            for (int i = 0; i < static_cast<int>(kMinResVals.size()); ++i) {
                if (cfg.minResidentDimension <= kMinResVals[i]) {
                    minResIdx = i;
                    break;
                }
                minResIdx = i;
            }
            if (smf::Combo("Min Resident Resolution", &minResIdx, kMinResLabels, static_cast<int>(kMinResVals.size()))) {
                cfg.minResidentDimension = kMinResVals[minResIdx];
                changed = true;
            }
            smf::TooltipOnHover("Coarsest mip always kept resident in VRAM. Lower saves more VRAM on distant/unseen textures.");

            constexpr std::array<std::uint32_t, 4> kMaxResVals = { 0u, 1024u, 2048u, 4096u };
            constexpr const char* kMaxResLabels[] = { "Unlimited (Default)", "1024 px (1K Cap)", "2048 px (2K Cap)", "4096 px (4K Cap)" };
            int maxResIdx = 0;
            for (int i = 1; i < static_cast<int>(kMaxResVals.size()); ++i) {
                if (cfg.maxResidentDimension == kMaxResVals[i]) {
                    maxResIdx = i;
                    break;
                }
            }
            if (smf::Combo("Max Resident Resolution", &maxResIdx, kMaxResLabels, static_cast<int>(kMaxResVals.size()))) {
                cfg.maxResidentDimension = kMaxResVals[maxResIdx];
                changed = true;
            }
            smf::TooltipOnHover("Optional global ceiling on streamed texture resolution (even close-up). 0 = full original resolution.");

            if (smf::SliderFloat("LOD Bias", &cfg.lodBias, -2.0f, 2.0f, "%.2f")) {
                changed = true;
            }
            smf::TooltipOnHover("Negative (-0.5) streams higher detail sooner; positive (+0.5) saves more VRAM.");

            if (smf::SliderFloat("UV Safety Multiplier", &cfg.safetyMultiplier, 0.75f, 3.0f, "%.2fx")) {
                changed = true;
            }
            smf::TooltipOnHover("Screen-space texel margin so textures sharpen slightly before reaching full close-up.");

            if (smf::SliderFloat("Smooth MinLOD Fade (ms)", &cfg.fadeDurationMs, 0.0f, 500.0f, "%.0f ms")) {
                changed = true;
            }
            smf::TooltipOnHover("Hardware SetResourceMinLOD fade duration when promoting mips (0 = instant snap).");

            smf::Spacing();
            smf::SeparatorText("3D Previews, Eviction & Budgets");

            if (smf::Checkbox("Keep 3D Menu Previews Full-Res", &cfg.pin3DPreviewsFullRes)) {
                changed = true;
            }
            smf::TooltipOnHover(
                "Forces full resolution with instant MinLOD snap for 3D previews in Inventory, Barter, Container, Crafting, Magic, Book, and Lockpicking menus.");

            if (smf::Checkbox("Enable Tile Pool Compaction & Shrink", &cfg.enableCompaction)) {
                changed = true;
            }
            smf::TooltipOnHover("Gradually relocates trailing tiles and shrinks the D3D11 tile pool to return freed VRAM to Windows.");

            float evictDelay = static_cast<float>(cfg.evictDelaySeconds);
            if (smf::SliderFloat("Base Evict Delay (sec)", &evictDelay, 1.0f, 30.0f, "%.1f s")) {
                cfg.evictDelaySeconds = static_cast<double>(evictDelay);
                changed = true;
            }
            smf::TooltipOnHover("Seconds a texture stays warm before evicting unused top mips (scales 0.5x..2.0x with pool pressure).");

            float uploadBudget = static_cast<float>(cfg.uploadBudgetMBPerFrame);
            if (smf::SliderFloat("Upload Budget / Frame (MiB)", &uploadBudget, 1.0f, 32.0f, "%.1f MiB")) {
                cfg.uploadBudgetMBPerFrame = static_cast<double>(uploadBudget);
                changed = true;
            }
            smf::TooltipOnHover("Maximum GPU mip upload traffic per frame during streaming promotions.");

            float scanBudget = static_cast<float>(cfg.sceneScanBudgetMs);
            if (smf::SliderFloat("Scene Scan Budget / Frame (ms)", &scanBudget, 0.10f, 2.0f, "%.2f ms")) {
                cfg.sceneScanBudgetMs = static_cast<double>(scanBudget);
                changed = true;
            }
            smf::TooltipOnHover(
                "Max main-thread CPU time per frame spent scanning scene geometry while moving (drops to ~0 ms when stationary).\n"
                "Lower (0.20-0.35 ms) reduces CPU load in dense cities; higher (0.50-1.0 ms) finishes full passes faster when sprinting.");

            if (changed) {
                ApplyRuntimeConfigLive(cfg);
            }

            RenderActionButtons();
        }

        void __stdcall RenderDiagnostics()
        {
            Config cfg = GetRuntimeConfig();
            const auto s = GetScannerTelemetry();
            bool changed = false;

            smf::SeparatorText("Hotkeys & Logging");
            if (smf::Checkbox("Require Ctrl+Shift for Debug Hotkeys", &cfg.requireCtrlShift)) {
                changed = true;
            }
            smf::TooltipOnHover("Prevents F8/F10/PgUp/PgDn from conflicting with Skyrim, ENB, Community Shaders, or screenshot tools.");

            int statsInterval = static_cast<int>(cfg.statsIntervalSeconds);
            if (smf::SliderInt("Telemetry Log Interval (sec, 0=Off)", &statsInterval, 0, 300, "%d s")) {
                cfg.statsIntervalSeconds = static_cast<double>(statsInterval);
                changed = true;
            }

            if (changed) {
                ApplyRuntimeConfigLive(cfg);
            }

            smf::Spacing();
            smf::SeparatorText("Live Diagnostic Tools");
            if (smf::Button("Log Crosshair Object Textures")) {
                LogCrosshairDiagnosticLive();
                g_statusBanner = "Wrote crosshair target textures & residency state to HardwareTextureStreaming.log.";
            }
            smf::TooltipOnHover("Inspects the object under your crosshair and logs each texture's mip state, MinLOD, and SRV match.");
            smf::SameLine();
            if (smf::Button("Trigger Smooth MinLOD Fade Sweep")) {
                TriggerFadeTestLive();
                g_statusBanner = "Triggered smooth SetResourceMinLOD fade test sweep across all tracked textures.";
            }

            smf::Spacing();
            smf::SeparatorText("Runtime Info");
            const char* modPrefix = cfg.requireCtrlShift ? "Ctrl+Shift+" : "";
            smf::BulletText("Status Toast + Crosshair Log: %sF8 (VK 0x%X)", modPrefix, cfg.statusHotkey);
            smf::BulletText("Streaming A/B Toggle: %sF10 (VK 0x%X)", modPrefix, cfg.toggleHotkey);
            smf::BulletText("Smooth MinLOD Fade Test: %sPage Up (VK 0x%X)", modPrefix, cfg.fadeTestHotkey);
            smf::BulletText("Hot-Reload INI: %sPage Down (VK 0x%X)", modPrefix, cfg.reloadConfigHotkey);
            smf::BulletText("3D Preview Menu Detected: %s", s.previewMenuOpen ? "Yes" : "No");
            smf::BulletText("Auto-Excluded TESLoadScreen Mod Folders: %u", s.autoExcludedLoadScreenFolders);

            RenderActionButtons();
        }
    }

    void RegisterMenuFrameworkUI()
    {
        if (g_registered) {
            return;
        }
        if (!smf::IsInstalled()) {
            logger::info("[Menu] SKSE Menu Framework not loaded; configure via HardwareTextureStreaming.ini / hotkeys");
            return;
        }

        const bool ok1 = smf::AddSectionItem("Hardware Texture Streaming/Overview", &RenderOverview);
        const bool ok2 = smf::AddSectionItem("Hardware Texture Streaming/Streaming & VRAM", &RenderStreamingSettings);
        const bool ok3 = smf::AddSectionItem("Hardware Texture Streaming/Diagnostics", &RenderDiagnostics);
        if (ok1 && ok2 && ok3) {
            g_registered = true;
            logger::info("[Menu] Registered SKSE Menu Framework UI (SMF v{:.1f})", smf::Version());
        } else {
            logger::warn("[Menu] SKSEMenuFramework.dll loaded, but AddSectionItem export was unavailable");
        }
    }
}
