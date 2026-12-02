#include "core/Config.h"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <sstream>

TEST_CASE("NormalizeTexturePath canonicalizes slashes, case, and data prefix", "[config]")
{
    REQUIRE(stt::NormalizeTexturePath("Data/Textures/Architecture/WoodPost.DDS") ==
            "textures\\architecture\\woodpost.dds");
    REQUIRE(stt::NormalizeTexturePath("textures//clutter\\\\rope.dds") ==
            "textures\\clutter\\rope.dds");
    REQUIRE(stt::NormalizeTexturePath("INTERFACE/HUDMenu.dds") ==
            "interface\\hudmenu.dds");
    // Preserve legitimate inner "\data\" folders under textures\ while stripping rooted "...\data\textures\" prefixes.
    REQUIRE(stt::NormalizeTexturePath("textures/mymod/data/panel.dds") ==
            "textures\\mymod\\data\\panel.dds");
    REQUIRE(stt::NormalizeTexturePath("D:\\Games\\LoreRim\\Data\\Textures\\MyMod\\Data\\Panel.dds") ==
            "textures\\mymod\\data\\panel.dds");
}

TEST_CASE("Config parses INI overrides, hex hotkeys, clamping, and exclusions", "[config]")
{
    constexpr std::string_view kIni = R"(
[General]
Enabled = true
LogLevel = DEBUG
StatsIntervalSeconds = 5

[TilePool]
PoolBudgetMB = 1536
ChunkSizeMB = 50
EnableCompaction = false

[Streaming]
MinStreamDimension = 2048
MinResidentDimension = 128
MaxResidentDimension = 2048
SafetyMultiplier = 1.5
LodBias = -0.25
FadeDurationMs = 200.0
EvictDelaySeconds = 6.0
UploadBudgetMBPerFrame = 12.0
WorkerThreads = 4
VramReserveMB = 1536
VramRefillGapMB = 768
Pin3DPreviewsFullRes = false

[Exclusions]
PathSubstrings = interface/;custom\hero\

[Debug]
CompatibilityProbeOnly = true
ToggleHotkey = 0x7A
)";

    std::string warn;
    const auto cfg = stt::LoadConfigFromString(kIni, &warn);
    REQUIRE(warn.empty());
    REQUIRE(cfg.enabled);
    REQUIRE(cfg.logLevel == "debug");
    REQUIRE(cfg.statsIntervalSeconds == 5.0);
    REQUIRE(cfg.poolBudgetMB == 1536);
    REQUIRE(cfg.chunkSizeMB == 48); // Rounded down to multiple of 16
    REQUIRE_FALSE(cfg.enableCompaction);
    REQUIRE(cfg.minStreamDimension == 2048);
    REQUIRE(cfg.minResidentDimension == 128);
    REQUIRE(cfg.maxResidentDimension == 2048);
    REQUIRE(cfg.safetyMultiplier == 1.5f);
    REQUIRE(cfg.lodBias == -0.25f);
    REQUIRE(cfg.fadeDurationMs == 200.0f);
    REQUIRE(cfg.evictDelaySeconds == 6.0);
    REQUIRE(cfg.uploadBudgetMBPerFrame == 12.0);
    REQUIRE(cfg.workerThreads == 4);
    REQUIRE(cfg.vramReserveMB == 1536);
    REQUIRE(cfg.vramRefillGapMB == 768);
    REQUIRE_FALSE(cfg.pin3DPreviewsFullRes);
    REQUIRE(cfg.compatibilityProbeOnly);
    REQUIRE(cfg.toggleHotkey == 0x7Au);

    REQUIRE(cfg.IsExcludedPath("Data/Interface/Map.dds"));
    REQUIRE(cfg.IsExcludedPath("textures/custom/hero/shield.dds"));
    REQUIRE_FALSE(cfg.IsExcludedPath("textures/architecture/khajiit_post.dds"));

    // Default exclusions pin loading screens and character face/body overlays to full resolution.
    const stt::Config defaults{};
    REQUIRE(defaults.IsExcludedPath("textures/loadscreenart/dragon.dds"));
    REQUIRE(defaults.IsExcludedPath("textures/tesl-loadingscreens/dragonborn.dds"));
    REQUIRE(defaults.IsExcludedPath("textures/loading/card01.dds"));
    REQUIRE(defaults.IsExcludedPath("textures/actors/character/character assets/tintmasks/femaleheadnord_warpaint_01.dds"));
    REQUIRE(defaults.IsExcludedPath("textures/communityoverlays/face_tat_01.dds"));
    REQUIRE(defaults.IsExcludedPath("textures/actors/character/slavetats/dragon_tat.dds"));
    REQUIRE(defaults.IsExcludedPath("textures/koralina/makeup/eyeliner.dds"));
    REQUIRE(defaults.IsExcludedPath("textures/mymod/tattoo/tribal_face.dds"));
}

TEST_CASE("ComputeAutoPoolBudgetMB scales and clamps sensibly", "[config]")
{
    REQUIRE(stt::ComputeAutoPoolBudgetMB(0) == 1024);
    // 8 GiB VRAM -> 35% = 2867 MiB -> 64 MiB aligned = 2816 MiB
    REQUIRE(stt::ComputeAutoPoolBudgetMB(8ULL * 1024 * 1024 * 1024) == 2816);
    // 24 GiB VRAM -> clamped to 3840 MiB (strictly below D3D11's 4 GiB single tile pool limit)
    REQUIRE(stt::ComputeAutoPoolBudgetMB(24ULL * 1024 * 1024 * 1024) == 3840);
    // 1 GiB VRAM -> clamped to 512 MiB
    REQUIRE(stt::ComputeAutoPoolBudgetMB(1ULL * 1024 * 1024 * 1024) == 512);
}

TEST_CASE("SaveConfigToFile round-trips runtime settings while preserving custom exclusions", "[config]")
{
    const auto tmpPath = std::filesystem::temp_directory_path() / "stt_config_roundtrip_test.ini";
    {
        std::ofstream out(tmpPath, std::ios::trunc);
        out << "; User comment header\n"
            << "[Exclusions]\n"
            << "PathSubstrings = interface\\;mycustomfolder\\\n";
    }

    stt::Config toSave{};
    toSave.vramReserveMB = 2048;
    toSave.vramRefillGapMB = 512;
    toSave.pin3DPreviewsFullRes = false;
    toSave.minResidentDimension = 512;
    toSave.maxResidentDimension = 2048;
    toSave.lodBias = -0.5f;
    toSave.fadeDurationMs = 75.0f;
    toSave.evictDelaySeconds = 12.5;
    toSave.requireCtrlShift = false;

    std::string err;
    REQUIRE(stt::SaveConfigToFile(tmpPath, toSave, &err));
    REQUIRE(err.empty());

    std::string warn;
    const auto reloaded = stt::LoadConfigFromFile(tmpPath, &warn);
    std::error_code ec;
    std::filesystem::remove(tmpPath, ec);

    REQUIRE(warn.empty());
    REQUIRE(reloaded.vramReserveMB == 2048);
    REQUIRE(reloaded.vramRefillGapMB == 512);
    REQUIRE_FALSE(reloaded.pin3DPreviewsFullRes);
    REQUIRE(reloaded.minResidentDimension == 512);
    REQUIRE(reloaded.maxResidentDimension == 2048);
    REQUIRE(reloaded.lodBias == -0.5f);
    REQUIRE(reloaded.fadeDurationMs == 75.0f);
    REQUIRE(reloaded.evictDelaySeconds == 12.5);
    REQUIRE_FALSE(reloaded.requireCtrlShift);
    REQUIRE(reloaded.IsExcludedPath("textures/mycustomfolder/sword.dds"));

    // Complex Grass exclusion detection: \grass\, complexgrass, custom TESGrass folders, and 2:1 tall atlases.
    stt::Config grassCfg{};
    REQUIRE(grassCfg.ShouldExcludeComplexGrass("textures/landscape/grass/v_clover.dds", 1024, 1024));
    REQUIRE(grassCfg.ShouldExcludeComplexGrass("textures/plants/complexgrass_fern.dds", 1024, 1024));
    REQUIRE(grassCfg.ShouldExcludeComplexGrass("textures/folkvangr/fg_clover.dds", 1024, 2048)); // 2:1 tall atlas
    REQUIRE_FALSE(grassCfg.ShouldExcludeComplexGrass("textures/architecture/whiterun/wrwall01.dds", 2048, 2048));
    REQUIRE_FALSE(grassCfg.ShouldExcludeComplexGrass("textures/architecture/whiterun/wrbanner.dds", 2048, 1024)); // wide, not 2:1 tall
    grassCfg.grassExclusionSubstrings.push_back("textures\\folkvangr\\");
    REQUIRE(grassCfg.ShouldExcludeComplexGrass("textures/folkvangr/fg_clover_sq.dds", 1024, 1024));
}
