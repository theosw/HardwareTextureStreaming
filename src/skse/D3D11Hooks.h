#pragma once

#include "core/Config.h"
#include "core/TiledTextureManager.h"

#include <cstdint>
#include <filesystem>
#include <string>

namespace stt::skse
{
    struct ScannerTelemetry
    {
        std::uint64_t completedPasses = 0;
        double lastStepMs = 0.0;
        bool previewMenuOpen = false;
        std::uint32_t autoExcludedLoadScreenFolders = 0;
    };

    struct CoexistenceStatus
    {
        bool spsLoaded = false;
        bool spsTextureStreamActive = false;
        bool textureDownscalerLoaded = false;
        bool hitchHunterLoaded = false;
        bool deviceMismatchSuspected = false;
    };

    // Installs D3D11CreateDeviceAndSwapChain pass-through hook (kPostLoad),
    // BSResource::Stream::DoRead load-time DDS path capture, and
    // BSGraphics::Renderer::Begin/End per-frame hooks (swapchain-free for full TRP/ENB/CS compatibility).
    void InstallEarlyHooks(const Config& config, std::uint32_t mainThreadId, std::filesystem::path iniPath);

    // Fallback attach at kDataLoaded if the D3D11 device already existed before kPostLoad.
    void EnsureLateAttach();

    // Resets transient scene scanner state on save load / new game.
    void OnGameStateReset();

    // Runtime control & telemetry API for SKSE Menu Framework UI and diagnostics.
    [[nodiscard]] StreamerTelemetry GetTelemetrySnapshot();
    [[nodiscard]] ScannerTelemetry GetScannerTelemetry();
    [[nodiscard]] CoexistenceStatus GetCoexistenceStatus();
    [[nodiscard]] Config GetRuntimeConfig();
    void ApplyRuntimeConfigLive(const Config& newConfig);
    [[nodiscard]] bool SaveCurrentConfigToIni(std::string* errorOut = nullptr);
    [[nodiscard]] bool ReloadConfigFromIni(std::string* statusOut = nullptr);
    void ResetRuntimeDefaults();
    void SetStreamingEnabledLive(bool enabled);
    void TriggerFadeTestLive();
    void LogCrosshairDiagnosticLive();
}
