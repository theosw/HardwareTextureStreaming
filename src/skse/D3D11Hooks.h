#pragma once

#include "core/Config.h"

namespace stt::skse
{
    // Installs D3D11CreateDeviceAndSwapChain pass-through hook (kPostLoad) and
    // BSGraphics::Renderer::Begin per-frame hook (swapchain-free for full TRP/ENB/CS compatibility).
    void InstallEarlyHooks(const Config& config, std::uint32_t mainThreadId);

    // Fallback attach at kDataLoaded if the D3D11 device already existed before kPostLoad.
    void EnsureLateAttach();

    // Resets transient scene scanner state on save load / new game.
    void OnGameStateReset();
}
