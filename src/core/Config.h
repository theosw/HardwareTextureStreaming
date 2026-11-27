#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace stt
{
    struct Config
    {
        // [General]
        bool enabled = true;
        std::string logLevel = "info";
        double statsIntervalSeconds = 15.0;

        // [TilePool]
        std::uint32_t poolBudgetMB = 0; // 0 = auto-size from dedicated VRAM
        std::uint32_t chunkSizeMB = 64;

        // [Streaming]
        std::uint32_t minStreamDimension = 1024;
        std::uint32_t minResidentDimension = 256;
        std::uint32_t maxResidentDimension = 0; // 0 = uncapped
        float safetyMultiplier = 1.35f;
        float lodBias = 0.0f;
        float fadeDurationMs = 150.0f;
        double evictDelaySeconds = 4.0;
        double uploadBudgetMBPerFrame = 8.0;
        double sceneScanBudgetMs = 0.35;
        std::uint32_t workerThreads = 1;
        bool verifyDdsBeforeEvict = true;

        // [Exclusions]
        std::vector<std::string> exclusionSubstrings = {
            "interface\\",
            "menus\\",
            "fonts\\",
            "maps\\",
            "\\lod\\",
            "\\terrain\\",
            "\\sky\\",
            "cubemaps\\",
            "effects\\",
            "water\\",
            "actors\\character\\facegendata\\",
        };

        // [Debug]
        bool compatibilityProbeOnly = false;
        bool requireCtrlShift = true;
        std::uint32_t toggleHotkey = 0x78;       // VK_F9  (Ctrl+Shift+F9)
        std::uint32_t fadeTestHotkey = 0x79;     // VK_F10 (Ctrl+Shift+F10)
        std::uint32_t reloadConfigHotkey = 0x7A; // VK_F11 (Ctrl+Shift+F11)
        std::uint32_t statusHotkey = 0x77;       // VK_F8  (Ctrl+Shift+F8)

        [[nodiscard]] bool IsExcludedPath(std::string_view path) const;
    };

    [[nodiscard]] std::string NormalizeTexturePath(std::string_view rawPath);
    [[nodiscard]] Config LoadConfigFromFile(const std::filesystem::path& iniPath, std::string* warningOut = nullptr);
    [[nodiscard]] Config LoadConfigFromString(std::string_view iniText, std::string* warningOut = nullptr);
    [[nodiscard]] std::uint32_t ComputeAutoPoolBudgetMB(std::uint64_t dedicatedVramBytes);
}
