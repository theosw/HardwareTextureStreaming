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
        double statsIntervalSeconds = 60.0;

        // [TilePool]
        std::uint32_t poolBudgetMB = 0; // 0 = auto-size from dedicated VRAM
        std::uint32_t chunkSizeMB = 64;
        bool enableCompaction = true;

        // [Streaming]
        std::uint32_t minStreamDimension = 1024;
        std::uint32_t minResidentDimension = 256;
        std::uint32_t maxResidentDimension = 0; // 0 = uncapped
        float safetyMultiplier = 1.35f;
        float lodBias = 0.0f;
        float fadeDurationMs = 90.0f;
        double evictDelaySeconds = 8.0;
        double uploadBudgetMBPerFrame = 8.0;
        double sceneScanBudgetMs = 0.35;
        std::uint32_t workerThreads = 2;
        bool verifyDdsBeforeEvict = true;
        std::uint32_t vramReserveMB = 0;       // 0 = always active; >0 = engage eviction only when free VRAM < reserve
        std::uint32_t vramRefillGapMB = 1024;  // Hysteresis gap above VramReserveMB before disengaging & refilling
        bool pin3DPreviewsFullRes = true;      // Keep Inventory/Barter/Crafting/Book/Lockpicking 3D previews full-res

        // [Exclusions]
        std::vector<std::string> exclusionSubstrings = {
            "interface\\",
            "menus\\",
            "fonts\\",
            "maps\\",
            "loadscreen",
            "loadingscreen",
            "\\loading\\",
            "\\lod\\",
            "\\terrain\\",
            "\\sky\\",
            "cubemaps\\",
            "effects\\",
            "water\\",
            "decals\\",
            "actors\\character\\facegendata\\",
            "tintmasks\\",
            "overlay",
            "slavetats\\",
            "tattoo",
            "warpaint",
            "makeup",
            "actors\\character\\eyes\\",
        };

        // Substrings for Complex Grass / grass textures that must remain non-tiled (MinLOD = 0)
        // because CS RunGrass.hlsl (.Load(int3(0, y - 1, 0))), CS GrassOptimizations DetectStaging,
        // and ENB Complex Grass read Mip 0 directly (D3D11 SetResourceMinLOD > 0 zeroes .Load(..., 0)).
        // Populated with defaults + RE::TESGrass auto-discovery at kDataLoaded.
        std::vector<std::string> grassExclusionSubstrings = {
            "\\grass\\",
            "complexgrass",
        };

        // [Debug]
        bool compatibilityProbeOnly = false;
        bool requireCtrlShift = true;
        std::uint32_t statusHotkey = 0x77;       // VK_F8
        std::uint32_t toggleHotkey = 0x79;       // VK_F10
        std::uint32_t fadeTestHotkey = 0x21;     // VK_PRIOR (Page Up)
        std::uint32_t reloadConfigHotkey = 0x22; // VK_NEXT  (Page Down)

        [[nodiscard]] bool IsExcludedPath(std::string_view path) const;
        [[nodiscard]] bool IsGrassExclusionPath(std::string_view path) const;
        [[nodiscard]] bool ShouldExcludeComplexGrass(std::string_view path, std::uint32_t width, std::uint32_t height) const;
    };

    [[nodiscard]] std::string NormalizeTexturePath(std::string_view rawPath);
    [[nodiscard]] Config LoadConfigFromFile(const std::filesystem::path& iniPath, std::string* warningOut = nullptr);
    [[nodiscard]] Config LoadConfigFromString(std::string_view iniText, std::string* warningOut = nullptr);
    [[nodiscard]] bool SaveConfigToFile(
        const std::filesystem::path& iniPath,
        const Config& cfg,
        std::string* errorOut = nullptr);
    [[nodiscard]] std::uint32_t ComputeAutoPoolBudgetMB(std::uint64_t dedicatedVramBytes);
}
