#include "core/Config.h"

#include <catch2/catch_test_macros.hpp>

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
    REQUIRE(cfg.compatibilityProbeOnly);
    REQUIRE(cfg.toggleHotkey == 0x7Au);

    REQUIRE(cfg.IsExcludedPath("Data/Interface/Map.dds"));
    REQUIRE(cfg.IsExcludedPath("textures/custom/hero/shield.dds"));
    REQUIRE_FALSE(cfg.IsExcludedPath("textures/architecture/khajiit_post.dds"));

    // Default exclusions pin loading screens to full resolution.
    const stt::Config defaults{};
    REQUIRE(defaults.IsExcludedPath("textures/loadscreenart/dragon.dds"));
    REQUIRE(defaults.IsExcludedPath("textures/tesl-loadingscreens/dragonborn.dds"));
    REQUIRE(defaults.IsExcludedPath("textures/loading/card01.dds"));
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
