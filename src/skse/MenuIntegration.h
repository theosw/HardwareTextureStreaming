#pragma once

namespace stt::skse
{
    // Registers the optional in-game UI with SKSE Menu Framework (runtime-only binding via GetModuleHandleW).
    // Safe to call at kDataLoaded even when SKSE Menu Framework is not installed.
    void RegisterMenuFrameworkUI();
}
