#pragma once

#include "core/Config.h"

#include <filesystem>

namespace stt::skse
{
    // Installs D3D11CreateDeviceAndSwapChain pass-through hook (kPostLoad),
    // BSResource::Stream::DoRead load-time DDS path capture, and
    // BSGraphics::Renderer::Begin/End per-frame hooks (swapchain-free for full TRP/ENB/CS compatibility).
    void InstallEarlyHooks(const Config& config, std::uint32_t mainThreadId, std::filesystem::path iniPath);

    // Fallback attach at kDataLoaded if the D3D11 device already existed before kPostLoad.
    void EnsureLateAttach();

    // Resets transient scene scanner state on save load / new game.
    void OnGameStateReset();
}
