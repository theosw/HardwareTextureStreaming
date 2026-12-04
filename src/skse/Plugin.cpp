#include "core/Config.h"
#include "skse/D3D11Hooks.h"
#include "skse/MenuIntegration.h"

namespace
{
    stt::Config g_startupConfig{};
    std::filesystem::path g_iniPath{};
    std::uint32_t g_mainThreadId = 0;

    spdlog::level::level_enum ParseLogLevel(std::string_view lvl) noexcept
    {
        if (lvl == "trace") return spdlog::level::trace;
        if (lvl == "debug") return spdlog::level::debug;
        if (lvl == "warn" || lvl == "warning") return spdlog::level::warn;
        if (lvl == "error") return spdlog::level::err;
        if (lvl == "critical") return spdlog::level::critical;
        if (lvl == "off") return spdlog::level::off;
        return spdlog::level::info;
    }

    std::filesystem::path GetIniPath()
    {
        wchar_t modulePath[MAX_PATH]{};
        HMODULE self = nullptr;
        if (::GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&GetIniPath),
                &self) &&
            ::GetModuleFileNameW(self, modulePath, MAX_PATH) > 0) {
            auto p = std::filesystem::path(modulePath);
            return p.parent_path() / L"HardwareTextureStreaming.ini";
        }
        return std::filesystem::path(L"Data\\SKSE\\Plugins\\HardwareTextureStreaming.ini");
    }

    void InitializeLogging(std::string_view logLevel)
    {
        auto logDir = logger::log_directory();
        if (!logDir) {
            return;
        }
        *logDir /= std::format("{}.log", Plugin::NAME);

        std::vector<spdlog::sink_ptr> sinks;
        sinks.push_back(std::make_shared<spdlog::sinks::basic_file_sink_mt>(logDir->string(), true));
#ifndef NDEBUG
        sinks.push_back(std::make_shared<spdlog::sinks::msvc_sink_mt>());
#endif
        auto log = std::make_shared<spdlog::logger>("global log", sinks.begin(), sinks.end());
        log->set_level(ParseLogLevel(logLevel));
        log->flush_on(spdlog::level::info);
        spdlog::set_default_logger(std::move(log));
        spdlog::set_pattern("[%H:%M:%S.%e] [%l] %v");
    }

    void OnSKSEMessage(SKSE::MessagingInterface::Message* msg)
    {
        if (!msg) {
            return;
        }
        switch (msg->type) {
        case SKSE::MessagingInterface::kPostLoad:
            stt::skse::InstallEarlyHooks(g_startupConfig, g_mainThreadId, g_iniPath);
            break;
        case SKSE::MessagingInterface::kDataLoaded:
            stt::skse::EnsureLateAttach();
            stt::skse::RegisterMenuFrameworkUI();
            break;
        case SKSE::MessagingInterface::kPreLoadGame:
        case SKSE::MessagingInterface::kNewGame:
            stt::skse::OnGameStateReset();
            break;
        default:
            break;
        }
    }
}

extern "C" DLLEXPORT constinit auto SKSEPlugin_Version = []() noexcept {
    SKSE::PluginVersionData v{};
    v.PluginName(Plugin::NAME.data());
    v.PluginVersion(Plugin::VERSION);
    v.UsesAddressLibrary();
    v.UsesNoStructs();
    return v;
}();

extern "C" DLLEXPORT bool __cdecl SKSEPlugin_Query(const SKSE::QueryInterface* a_skse, SKSE::PluginInfo* a_info)
{
    a_info->infoVersion = SKSE::PluginInfo::kVersion;
    a_info->name = SKSEPlugin_Version.pluginName;
    a_info->version = SKSEPlugin_Version.pluginVersion;
    return a_skse && !a_skse->IsEditor();
}

extern "C" DLLEXPORT bool __cdecl SKSEPlugin_Load(const SKSE::LoadInterface* a_skse)
{
    g_mainThreadId = ::GetCurrentThreadId();
    std::string iniWarning;
    g_iniPath = GetIniPath();
    g_startupConfig = stt::LoadConfigFromFile(g_iniPath, &iniWarning);

    SKSE::Init(a_skse, SKSE::InitInfo{ .log = false });
    InitializeLogging(g_startupConfig.logLevel);
    const char* runtimeEdition = REL::Module::IsVR() ? "VR" : (REL::Module::IsAE() ? "AE" : "SE");
    logger::info("{} {} starting (Skyrim {} {})", Plugin::NAME, Plugin::VERSION_STRING, runtimeEdition, a_skse->RuntimeVersion().string());

    // Guard against stale pre-rename SkyrimTiledTextures.dll left in SKSE\Plugins (e.g. from MO2 Merge):
    // both DLLs hooking D3D11CreateDeviceAndSwapChain / Renderer::Begin simultaneously would collide.
    const auto legacyDllPath = g_iniPath.parent_path() / L"SkyrimTiledTextures.dll";
    if (::GetModuleHandleW(L"SkyrimTiledTextures.dll") != nullptr ||
        std::filesystem::exists(legacyDllPath)) {
        logger::error(
            "[Startup] Legacy 'SkyrimTiledTextures.dll' detected alongside 'HardwareTextureStreaming.dll'. "
            "Staying inactive to prevent a double-hook crash. Delete SkyrimTiledTextures.dll (or reinstall using Replace, not Merge).");
        return false;
    }

    if (!iniWarning.empty()) {
        logger::warn("[Config] {}", iniWarning);
    } else {
        logger::info("[Config] Loaded {}", g_iniPath.string());
    }

    if (auto* messaging = SKSE::GetMessagingInterface()) {
        messaging->RegisterListener(OnSKSEMessage);
    }

    return true;
}
