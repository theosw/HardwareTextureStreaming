#include "core/Config.h"

#include <SimpleIni.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>

namespace stt
{
    namespace
    {
        std::string Trim(std::string_view sv)
        {
            std::size_t first = 0;
            while (first < sv.size() && std::isspace(static_cast<unsigned char>(sv[first]))) {
                ++first;
            }
            std::size_t last = sv.size();
            while (last > first && std::isspace(static_cast<unsigned char>(sv[last - 1]))) {
                --last;
            }
            return std::string(sv.substr(first, last - first));
        }

        std::uint32_t ParseUIntOrHex(const char* value, std::uint32_t fallback)
        {
            if (!value || !*value) {
                return fallback;
            }
            char* end = nullptr;
            const unsigned long parsed = std::strtoul(value, &end, 0);
            if (end == value) {
                return fallback;
            }
            return static_cast<std::uint32_t>(parsed);
        }

        std::vector<std::string> ParseExclusions(const char* raw)
        {
            std::vector<std::string> out;
            if (!raw) {
                return out;
            }
            std::string_view sv(raw);
            std::size_t pos = 0;
            while (pos < sv.size()) {
                const auto sep = sv.find_first_of(";,", pos);
                const auto token = (sep == std::string_view::npos) ? sv.substr(pos) : sv.substr(pos, sep - pos);
                auto normalized = NormalizeTexturePath(Trim(token));
                if (!normalized.empty()) {
                    out.push_back(std::move(normalized));
                }
                if (sep == std::string_view::npos) {
                    break;
                }
                pos = sep + 1;
            }
            return out;
        }

        void PopulateConfig(const CSimpleIniA& ini, Config& cfg)
        {
            cfg.enabled = ini.GetBoolValue("General", "Enabled", cfg.enabled);
            cfg.logLevel = Trim(ini.GetValue("General", "LogLevel", cfg.logLevel.c_str()));
            std::transform(cfg.logLevel.begin(), cfg.logLevel.end(), cfg.logLevel.begin(),
                [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            cfg.statsIntervalSeconds = std::clamp(
                ini.GetDoubleValue("General", "StatsIntervalSeconds", cfg.statsIntervalSeconds), 0.0, 3600.0);

            cfg.poolBudgetMB = static_cast<std::uint32_t>(std::clamp<long>(
                ini.GetLongValue("TilePool", "PoolBudgetMB", static_cast<long>(cfg.poolBudgetMB)), 0L, 3840L));
            const auto rawChunk = static_cast<std::uint32_t>(std::clamp<long>(
                ini.GetLongValue("TilePool", "ChunkSizeMB", static_cast<long>(cfg.chunkSizeMB)), 16L, 512L));
            cfg.chunkSizeMB = std::max<std::uint32_t>(16u, (rawChunk / 16u) * 16u);
            cfg.enableCompaction = ini.GetBoolValue("TilePool", "EnableCompaction", cfg.enableCompaction);

            cfg.minStreamDimension = static_cast<std::uint32_t>(std::clamp<long>(
                ini.GetLongValue("Streaming", "MinStreamDimension", static_cast<long>(cfg.minStreamDimension)), 256L, 16384L));
            cfg.minResidentDimension = static_cast<std::uint32_t>(std::clamp<long>(
                ini.GetLongValue("Streaming", "MinResidentDimension", static_cast<long>(cfg.minResidentDimension)), 64L, 2048L));
            cfg.maxResidentDimension = static_cast<std::uint32_t>(std::clamp<long>(
                ini.GetLongValue("Streaming", "MaxResidentDimension", static_cast<long>(cfg.maxResidentDimension)), 0L, 16384L));

            cfg.safetyMultiplier = static_cast<float>(std::clamp(
                ini.GetDoubleValue("Streaming", "SafetyMultiplier", cfg.safetyMultiplier), 0.5, 4.0));
            cfg.lodBias = static_cast<float>(std::clamp(
                ini.GetDoubleValue("Streaming", "LodBias", cfg.lodBias), -4.0, 4.0));
            cfg.fadeDurationMs = static_cast<float>(std::clamp(
                ini.GetDoubleValue("Streaming", "FadeDurationMs", cfg.fadeDurationMs), 0.0, 2000.0));
            cfg.evictDelaySeconds = std::clamp(
                ini.GetDoubleValue("Streaming", "EvictDelaySeconds", cfg.evictDelaySeconds), 0.25, 120.0);
            cfg.uploadBudgetMBPerFrame = std::clamp(
                ini.GetDoubleValue("Streaming", "UploadBudgetMBPerFrame", cfg.uploadBudgetMBPerFrame), 0.5, 128.0);
            cfg.sceneScanBudgetMs = std::clamp(
                ini.GetDoubleValue("Streaming", "SceneScanBudgetMs", cfg.sceneScanBudgetMs), 0.05, 10.0);
            cfg.workerThreads = static_cast<std::uint32_t>(std::clamp<long>(
                ini.GetLongValue("Streaming", "WorkerThreads", static_cast<long>(cfg.workerThreads)), 1L, 8L));
            cfg.verifyDdsBeforeEvict = ini.GetBoolValue("Streaming", "VerifyDdsBeforeEvict", cfg.verifyDdsBeforeEvict);
            cfg.vramReserveMB = static_cast<std::uint32_t>(std::clamp<long>(
                ini.GetLongValue("Streaming", "VramReserveMB", static_cast<long>(cfg.vramReserveMB)), 0L, 8192L));
            cfg.vramRefillGapMB = static_cast<std::uint32_t>(std::clamp<long>(
                ini.GetLongValue("Streaming", "VramRefillGapMB", static_cast<long>(cfg.vramRefillGapMB)), 256L, 4096L));
            cfg.pin3DPreviewsFullRes = ini.GetBoolValue("Streaming", "Pin3DPreviewsFullRes", cfg.pin3DPreviewsFullRes);

            if (const char* exclusions = ini.GetValue("Exclusions", "PathSubstrings", nullptr)) {
                cfg.exclusionSubstrings = ParseExclusions(exclusions);
            }

            cfg.compatibilityProbeOnly = ini.GetBoolValue("Debug", "CompatibilityProbeOnly", cfg.compatibilityProbeOnly);
            cfg.requireCtrlShift = ini.GetBoolValue("Debug", "RequireCtrlShift", cfg.requireCtrlShift);
            cfg.toggleHotkey = ParseUIntOrHex(ini.GetValue("Debug", "ToggleHotkey", nullptr), cfg.toggleHotkey);
            cfg.fadeTestHotkey = ParseUIntOrHex(ini.GetValue("Debug", "FadeTestHotkey", nullptr), cfg.fadeTestHotkey);
            cfg.reloadConfigHotkey = ParseUIntOrHex(ini.GetValue("Debug", "ReloadConfigHotkey", nullptr), cfg.reloadConfigHotkey);
            cfg.statusHotkey = ParseUIntOrHex(ini.GetValue("Debug", "StatusHotkey", nullptr), cfg.statusHotkey);
        }
    }

    std::string NormalizeTexturePath(std::string_view rawPath)
    {
        std::string out;
        out.reserve(rawPath.size());
        bool prevSlash = false;
        for (char ch : rawPath) {
            if (ch == '/' || ch == '\\') {
                if (!prevSlash) {
                    out.push_back('\\');
                    prevSlash = true;
                }
            } else {
                out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
                prevSlash = false;
            }
        }
        // Strip absolute or relative "...\data\" prefix if present without clobbering
        // legitimate inner "...\data\..." subfolders under "textures\".
        constexpr std::string_view kSlashDataTextures = "\\data\\textures\\";
        constexpr std::string_view kDataPrefix = "data\\";
        constexpr std::string_view kSlashDataSlash = "\\data\\";
        if (const auto dtPos = out.find(kSlashDataTextures); dtPos != std::string::npos) {
            out.erase(0, dtPos + kSlashDataSlash.size());
        } else if (out.size() >= kDataPrefix.size() && out.compare(0, kDataPrefix.size(), kDataPrefix) == 0) {
            out.erase(0, kDataPrefix.size());
        } else {
            // Only strip "\data\" on absolute/rooted paths (e.g. "c:\...\data\foo.dds" or "\data\foo.dds").
            const bool isRooted =
                (!out.empty() && out[0] == '\\') ||
                (out.size() >= 2u && out[1] == ':');
            if (isRooted) {
                if (const auto pos = out.find(kSlashDataSlash); pos != std::string::npos) {
                    out.erase(0, pos + kSlashDataSlash.size());
                }
            }
        }
        return out;
    }

    bool Config::IsExcludedPath(std::string_view path) const
    {
        if (path.empty()) {
            return false;
        }
        const std::string norm = NormalizeTexturePath(path);
        for (const auto& sub : exclusionSubstrings) {
            if (!sub.empty() && norm.find(sub) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    bool Config::IsGrassExclusionPath(std::string_view path) const
    {
        if (path.empty()) {
            return false;
        }
        const std::string norm = NormalizeTexturePath(path);
        for (const auto& sub : grassExclusionSubstrings) {
            if (!sub.empty() && norm.find(sub) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    bool Config::ShouldExcludeComplexGrass(std::string_view path, std::uint32_t width, std::uint32_t height) const
    {
        // Canonical Complex Grass atlases stack diffuse (top) + normal (bottom) vertically (height == 2 * width).
        // Excluding them from tiling keeps MinLOD = 0 so .Load(int3(0, y - 1, 0)) and DetectStaging always succeed.
        if (width >= 512u && height == width * 2u) {
            return true;
        }
        return IsGrassExclusionPath(path);
    }

    Config LoadConfigFromFile(const std::filesystem::path& iniPath, std::string* warningOut)
    {
        Config cfg;
        CSimpleIniA ini;
        ini.SetUnicode();
        const SI_Error rc = ini.LoadFile(iniPath.c_str());
        if (rc < 0) {
            if (warningOut) {
                *warningOut = "Could not load INI file '" + iniPath.string() + "' (rc=" + std::to_string(rc) + "); using defaults";
            }
            return cfg;
        }
        PopulateConfig(ini, cfg);
        return cfg;
    }

    Config LoadConfigFromString(std::string_view iniText, std::string* warningOut)
    {
        Config cfg;
        CSimpleIniA ini;
        ini.SetUnicode();
        const SI_Error rc = ini.LoadData(iniText.data(), iniText.size());
        if (rc < 0) {
            if (warningOut) {
                *warningOut = "Could not parse INI string (rc=" + std::to_string(rc) + "); using defaults";
            }
            return cfg;
        }
        PopulateConfig(ini, cfg);
        return cfg;
    }

    bool SaveConfigToFile(const std::filesystem::path& iniPath, const Config& cfg, std::string* errorOut)
    {
        if (iniPath.empty()) {
            if (errorOut) {
                *errorOut = "INI path is empty";
            }
            return false;
        }
        CSimpleIniA ini;
        ini.SetUnicode();
        // Load existing file if present so comments, exclusions, and unrelated keys are preserved.
        (void)ini.LoadFile(iniPath.c_str());

        auto formatDouble = [](double v, int precision) {
            std::ostringstream oss;
            oss.setf(std::ios::fixed);
            oss.precision(precision);
            oss << v;
            return oss.str();
        };

        ini.SetBoolValue("General", "Enabled", cfg.enabled);
        ini.SetValue("General", "StatsIntervalSeconds", formatDouble(cfg.statsIntervalSeconds, 0).c_str());

        ini.SetLongValue("TilePool", "PoolBudgetMB", static_cast<long>(cfg.poolBudgetMB));
        ini.SetBoolValue("TilePool", "EnableCompaction", cfg.enableCompaction);

        ini.SetLongValue("Streaming", "MinResidentDimension", static_cast<long>(cfg.minResidentDimension));
        ini.SetLongValue("Streaming", "MaxResidentDimension", static_cast<long>(cfg.maxResidentDimension));
        ini.SetValue("Streaming", "SafetyMultiplier", formatDouble(cfg.safetyMultiplier, 2).c_str());
        ini.SetValue("Streaming", "LodBias", formatDouble(cfg.lodBias, 2).c_str());
        ini.SetValue("Streaming", "FadeDurationMs", formatDouble(cfg.fadeDurationMs, 1).c_str());
        ini.SetValue("Streaming", "EvictDelaySeconds", formatDouble(cfg.evictDelaySeconds, 2).c_str());
        ini.SetValue("Streaming", "UploadBudgetMBPerFrame", formatDouble(cfg.uploadBudgetMBPerFrame, 1).c_str());
        ini.SetValue("Streaming", "SceneScanBudgetMs", formatDouble(cfg.sceneScanBudgetMs, 2).c_str());
        ini.SetLongValue("Streaming", "VramReserveMB", static_cast<long>(cfg.vramReserveMB));
        ini.SetLongValue("Streaming", "VramRefillGapMB", static_cast<long>(cfg.vramRefillGapMB));
        ini.SetBoolValue("Streaming", "Pin3DPreviewsFullRes", cfg.pin3DPreviewsFullRes);

        ini.SetBoolValue("Debug", "RequireCtrlShift", cfg.requireCtrlShift);

        const SI_Error rc = ini.SaveFile(iniPath.c_str());
        if (rc < 0) {
            if (errorOut) {
                *errorOut = "Could not save INI file '" + iniPath.string() + "' (rc=" + std::to_string(rc) + ")";
            }
            return false;
        }
        return true;
    }

    std::uint32_t ComputeAutoPoolBudgetMB(std::uint64_t dedicatedVramBytes)
    {
        if (dedicatedVramBytes == 0) {
            return 1024;
        }
        const double totalMB = static_cast<double>(dedicatedVramBytes) / (1024.0 * 1024.0);
        const auto rawTarget = static_cast<std::uint32_t>(totalMB * 0.35);
        // D3D11 single tile pool must stay strictly below 4 GiB (0x100000000 fails ResizeTilePool).
        const auto clamped = std::clamp<std::uint32_t>(rawTarget, 512u, 3840u);
        return (clamped / 64u) * 64u;
    }
}
