#include "core/FastPtrTable.h"
#include "core/TexelDensity.h"

#include <DirectXPackedVector.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <vector>

namespace
{
    struct PackedVertex
    {
        float x, y, z;
        std::uint16_t u, v;
    };

    std::uint16_t FloatToHalf(float f)
    {
        return static_cast<std::uint16_t>(DirectX::PackedVector::XMConvertFloatToHalf(f));
    }
}

TEST_CASE("ComputeMeshTexelFactor distinguishes stretched vs tiled UVs and ignores slivers", "[texel]")
{
    // A 100x100 quad mapped to UV [0..1] has worldArea=10000, uvArea=1 -> texelFactor = 100.
    std::vector<PackedVertex> stretchedVerts = {
        { 0.0f, 0.0f, 0.0f, FloatToHalf(0.0f), FloatToHalf(0.0f) },
        { 100.0f, 0.0f, 0.0f, FloatToHalf(1.0f), FloatToHalf(0.0f) },
        { 100.0f, 100.0f, 0.0f, FloatToHalf(1.0f), FloatToHalf(1.0f) },
        { 0.0f, 100.0f, 0.0f, FloatToHalf(0.0f), FloatToHalf(1.0f) },
        // Add a degenerate zero-UV sliver triangle that should be ignored
        { 0.0f, 0.0f, 0.0f, FloatToHalf(0.0f), FloatToHalf(0.0f) },
        { 100.0f, 0.0f, 0.0f, FloatToHalf(0.0f), FloatToHalf(0.0f) },
        { 100.0f, 100.0f, 0.0f, FloatToHalf(0.0f), FloatToHalf(0.0f) },
    };
    std::vector<std::uint16_t> indices = { 0, 1, 2, 0, 2, 3, 4, 5, 6 };

    const auto stretchedFactor = stt::ComputeMeshTexelFactor(
        reinterpret_cast<const std::uint8_t*>(stretchedVerts.data()),
        sizeof(PackedVertex),
        static_cast<std::uint32_t>(stretchedVerts.size()),
        0,
        true,
        12,
        true,
        indices.data(),
        3);
    REQUIRE(stretchedFactor.has_value());
    REQUIRE(*stretchedFactor == Catch::Approx(100.0f).margin(1.0f));

    // Same 100x100 quad with 4x4 tiled UV [0..4] -> worldArea=10000, uvArea=16 -> texelFactor = 25.
    std::vector<PackedVertex> tiledVerts = {
        { 0.0f, 0.0f, 0.0f, FloatToHalf(0.0f), FloatToHalf(0.0f) },
        { 100.0f, 0.0f, 0.0f, FloatToHalf(4.0f), FloatToHalf(0.0f) },
        { 100.0f, 100.0f, 0.0f, FloatToHalf(4.0f), FloatToHalf(4.0f) },
        { 0.0f, 100.0f, 0.0f, FloatToHalf(0.0f), FloatToHalf(4.0f) },
    };
    std::vector<std::uint16_t> quadIndices = { 0, 1, 2, 0, 2, 3 };
    const auto tiledFactor = stt::ComputeMeshTexelFactor(
        reinterpret_cast<const std::uint8_t*>(tiledVerts.data()),
        sizeof(PackedVertex),
        static_cast<std::uint32_t>(tiledVerts.size()),
        0,
        true,
        12,
        true,
        quadIndices.data(),
        2);
    REQUIRE(tiledFactor.has_value());
    REQUIRE(*tiledFactor == Catch::Approx(25.0f).margin(1.0f));
    REQUIRE(*stretchedFactor > *tiledFactor * 3.5f);
}

TEST_CASE("ComputeDemandEstimate prioritizes close in-front objects over far or behind objects", "[texel]")
{
    stt::CameraView cam{};
    cam.position = { 0.0f, 0.0f, 0.0f };
    cam.forward = { 0.0f, 1.0f, 0.0f };
    cam.verticalFovRadians = 1.134464f;
    cam.viewportHeightPx = 1440.0f;

    stt::MeshDemandInput closePost{ { 0.0f, 80.0f, 0.0f }, 30.0f, 1.0f, 90.0f };
    stt::MeshDemandInput farPost{ { 0.0f, 2000.0f, 0.0f }, 30.0f, 1.0f, 90.0f };
    stt::MeshDemandInput behindPost{ { 0.0f, -80.0f, 0.0f }, 30.0f, 1.0f, 90.0f };

    const auto dClose = stt::ComputeDemandEstimate(cam, closePost, 1.35f);
    const auto dFar = stt::ComputeDemandEstimate(cam, farPost, 1.35f);
    const auto dBehind = stt::ComputeDemandEstimate(cam, behindPost, 1.35f);

    REQUIRE(dClose.inFront);
    REQUIRE_FALSE(dBehind.inFront);
    REQUIRE(dClose.requiredPixels > 2000.0f);
    REQUIRE(dFar.requiredPixels < 250.0f);
    REQUIRE(dClose.priority > dBehind.priority);
    REQUIRE(dClose.priority > dFar.priority);
}

TEST_CASE("ComputeTargetMip maps required pixels to mip tiers and respects floor/ceiling", "[texel]")
{
    // 4096 texture, alwaysResidentMip=4 (256px), minAllowedMip=0
    REQUIRE(stt::ComputeTargetMip(4096, 4, 0, 4096.0f, 0.0f) == 0);
    REQUIRE(stt::ComputeTargetMip(4096, 4, 0, 2048.0f, 0.0f) == 1);
    REQUIRE(stt::ComputeTargetMip(4096, 4, 0, 1024.0f, 0.0f) == 2);
    REQUIRE(stt::ComputeTargetMip(4096, 4, 0, 64.0f, 0.0f) == 4);

    // Optional MaxResidentDimension cap (minAllowedMip=1 -> 2048 max)
    REQUIRE(stt::ComputeTargetMip(4096, 4, 1, 8192.0f, 0.0f) == 1);

    // Negative LOD bias streams 1 tier sharper
    REQUIRE(stt::ComputeTargetMip(4096, 4, 0, 1024.0f, -1.0f) == 1);

    // Hysteresis deadband: once at Mip 0, slight demand dip past promotion edge (e.g. 2100 px -> rawMip=0.96)
    // must hold Mip 0 instead of ping-ponging to Mip 1, until demand drops clearly past 1.20 mips (< ~1780 px).
    REQUIRE(stt::ComputeTargetMip(4096, 4, 0, 2100.0f, 0.0f) == 1);     // Without hysteresis -> Mip 1
    REQUIRE(stt::ComputeTargetMip(4096, 4, 0, 2100.0f, 0.0f, 0u) == 0); // Already at Mip 0 -> stays Mip 0
    REQUIRE(stt::ComputeTargetMip(4096, 4, 0, 1600.0f, 0.0f, 0u) == 1); // Clear drop -> demotes to Mip 1
    // Promotions remain immediate regardless of currentMip
    REQUIRE(stt::ComputeTargetMip(4096, 4, 0, 2400.0f, 0.0f, 2u) == 0);
}

TEST_CASE("ComputeVerticalFovRadians handles both unit-plane and near-plane-scaled NiFrustum::fTop", "[texel]")
{
    constexpr float kRadToDeg = 180.0f / 3.14159265358979323846f;

    // 80 deg horizontal FOV at 16:9 -> exact vertical FOV is ~50.53 deg (tan(vFov/2) = 0.47198).
    const float vFovUnit = stt::ComputeVerticalFovRadians(0.472f, 15.0f, 80.0f, 2560.0f, 1440.0f) * kRadToDeg;
    REQUIRE(vFovUnit == Catch::Approx(50.53f).margin(0.5f));

    // Near-plane scaled fTop = fNear * tan(vFov/2) = 15 * 0.472 = 7.08 must NOT produce 160 deg FOV!
    const float vFovScaled = stt::ComputeVerticalFovRadians(7.08f, 15.0f, 80.0f, 2560.0f, 1440.0f) * kRadToDeg;
    REQUIRE(vFovScaled == Catch::Approx(50.53f).margin(0.5f));

    // Uninitialized frustum falls back cleanly to exact worldFOV / aspect.
    const float vFovFallback = stt::ComputeVerticalFovRadians(0.0f, 0.0f, 80.0f, 2560.0f, 1440.0f) * kRadToDeg;
    REQUIRE(vFovFallback == Catch::Approx(50.53f).margin(0.5f));

    // Verify a nearby door/wall (2m behind player) demands Mip 0/1 at 1440p, never 256px.
    stt::CameraView cam{};
    cam.position = { 0.0f, 0.0f, 0.0f };
    cam.forward = { 0.0f, 1.0f, 0.0f };
    cam.verticalFovRadians = stt::ComputeVerticalFovRadians(7.08f, 15.0f, 80.0f, 2560.0f, 1440.0f);
    cam.viewportHeightPx = 1440.0f;

    stt::MeshDemandInput nearbyDoor{ { 20.0f, 200.0f, 0.0f }, 90.0f, 1.0f, 128.0f };
    const auto demand = stt::ComputeDemandEstimate(cam, nearbyDoor, 1.35f);
    REQUIRE(demand.inFront);
    const auto targetMip = stt::ComputeTargetMip(4096, 4, 0, demand.requiredPixels, 0.0f);
    REQUIRE(targetMip <= 1u);
}

TEST_CASE("FlatPtrSet deduplicates pointers across growth and O(1) generation clears", "[scanner]")
{
    stt::FlatPtrSet set(64u);
    REQUIRE_FALSE(set.Insert(nullptr));
    REQUIRE(set.Size() == 0u);

    std::vector<int> dummyNodes(500);
    for (int i = 0; i < 500; ++i) {
        REQUIRE(set.Insert(&dummyNodes[i]));
        REQUIRE_FALSE(set.Insert(&dummyNodes[i]));
        REQUIRE(set.Contains(&dummyNodes[i]));
    }
    REQUIRE(set.Size() == 500u);
    const std::size_t grownCap = set.Capacity();
    REQUIRE(grownCap >= 1024u);

    // Clear() resets logical membership in O(1) while preserving capacity (zero reallocs).
    set.Clear();
    REQUIRE(set.Size() == 0u);
    REQUIRE(set.Capacity() == grownCap);
    REQUIRE_FALSE(set.Contains(&dummyNodes[0]));
    REQUIRE(set.Insert(&dummyNodes[0]));
    REQUIRE(set.Size() == 1u);
}

TEST_CASE("FlatDemandBatch deduplicates textures keeping max demand, priority, pin, and non-empty path", "[scanner]")
{
    stt::FlatDemandBatch batch(64u);
    int texA = 0;
    int texB = 0;

    batch.Add(&texA, "", 512.0f, 100.0f, false);
    batch.Add(&texA, "textures\\wall01.dds", 2048.0f, 50.0f, false);
    batch.Add(&texA, "textures\\ignored_dup.dds", 1024.0f, 400.0f, true);
    batch.Add(&texB, "textures\\floor01.dds", 768.0f, 200.0f, false);

    REQUIRE(batch.Size() == 2u);
    const auto items = batch.Items();
    REQUIRE(items[0].texture == &texA);
    REQUIRE(items[0].rawDdsPath == "textures\\wall01.dds");
    REQUIRE(items[0].requiredPixels == Catch::Approx(2048.0f));
    REQUIRE(items[0].priority == Catch::Approx(400.0f));
    REQUIRE(items[0].pinnedFullRes);

    REQUIRE(items[1].texture == &texB);
    REQUIRE(items[1].rawDdsPath == "textures\\floor01.dds");
    REQUIRE(items[1].requiredPixels == Catch::Approx(768.0f));
    REQUIRE_FALSE(items[1].pinnedFullRes);

    batch.Clear();
    REQUIRE(batch.Empty());
    batch.Add(&texA, "textures\\wall01.dds", 256.0f, 10.0f, false);
    REQUIRE(batch.Size() == 1u);
    REQUIRE(batch.Items()[0].requiredPixels == Catch::Approx(256.0f));
    REQUIRE_FALSE(batch.Items()[0].pinnedFullRes);
}

TEST_CASE("ScanIdleThrottle skips redundant passes when stationary and wakes on move, turn, or refresh", "[scanner]")
{
    stt::ScanIdleThrottle throttle;
    stt::CameraView cam{};
    cam.position = { 100.0f, 200.0f, 50.0f };
    cam.forward = { 0.0f, 1.0f, 0.0f };

    // First pass always starts immediately.
    REQUIRE(throttle.ShouldStartPass(cam, 10.0, false));
    throttle.RecordPassCompleted(cam, 10.0);

    // Completely stationary within 0.50s -> throttled.
    REQUIRE_FALSE(throttle.ShouldStartPass(cam, 10.10, false));
    REQUIRE_FALSE(throttle.ShouldStartPass(cam, 10.45, false));

    // Tiny sub-threshold jitter (< 24 units) still throttled.
    stt::CameraView tinyMove = cam;
    tinyMove.position.x += 5.0f;
    REQUIRE_FALSE(throttle.ShouldStartPass(tinyMove, 10.20, false));

    // Forced immediate (post-reset burst / diag pending) wakes immediately.
    REQUIRE(throttle.ShouldStartPass(cam, 10.10, true));

    // Moving >= 24 units wakes immediately.
    stt::CameraView moved = cam;
    moved.position.y += 30.0f;
    REQUIRE(throttle.ShouldStartPass(moved, 10.05, false));

    // Rotating > ~2.6 deg wakes immediately.
    stt::CameraView turned = cam;
    turned.forward = { 0.1f, 0.994987f, 0.0f }; // ~5.7 deg
    REQUIRE(throttle.ShouldStartPass(turned, 10.05, false));

    // Periodic 0.50s refresh catches moving NPCs even when camera is completely still.
    REQUIRE(throttle.ShouldStartPass(cam, 10.55, false));

    // Reset clears stored pose.
    throttle.Reset();
    REQUIRE(throttle.ShouldStartPass(cam, 10.05, false));
}

TEST_CASE("LoadingFrameYieldController adapts to 60 FPS cap, 144 Hz VSync, uncapped loads, stalls, and idle", "[loading_yield]")
{
    SECTION("60 FPS capped loading screen converges to 12..13 ms outside sleep without overshooting vblank")
    {
        stt::LoadingFrameYieldController ctrl;
        constexpr double kPeriodMs = 16.67;
        constexpr double kPreEndWorkMs = 1.0;
        std::uint32_t prevSleepMs = 0u;
        double lastEndMs = 0.0;

        for (int frame = 0; frame < 12; ++frame) {
            const double totalFrameMs = (frame == 0) ? 0.0 : kPeriodMs;
            const double endMs = std::max(0.2, kPeriodMs - static_cast<double>(prevSleepMs) - kPreEndWorkMs);
            lastEndMs = endMs;
            prevSleepMs = ctrl.OnLoadingFrameEnd(endMs, totalFrameMs, true);
            REQUIRE(prevSleepMs <= 13u);
        }

        REQUIRE(prevSleepMs >= 12u);
        REQUIRE(prevSleepMs <= 13u);
        REQUIRE(lastEndMs >= 2.0);
        REQUIRE(lastEndMs <= 4.0);

        // Immediately drops to 0 when loaders go idle.
        REQUIRE(ctrl.OnLoadingFrameEnd(3.0, kPeriodMs, false) == 0u);
        REQUIRE(ctrl.CurrentOutsideSleepMs() == Catch::Approx(0.0));
    }

    SECTION("144 Hz VSync stays within safety margin and backs off when end margin shrinks")
    {
        stt::LoadingFrameYieldController ctrl;
        constexpr double kPeriodMs = 6.94;
        constexpr double kPreEndWorkMs = 1.0;
        std::uint32_t prevSleepMs = 0u;

        for (int frame = 0; frame < 10; ++frame) {
            const double totalFrameMs = (frame == 0) ? 0.0 : kPeriodMs;
            const double endMs = std::max(0.2, kPeriodMs - static_cast<double>(prevSleepMs) - kPreEndWorkMs);
            prevSleepMs = ctrl.OnLoadingFrameEnd(endMs, totalFrameMs, true);
            REQUIRE(prevSleepMs <= 3u);
        }

        REQUIRE(prevSleepMs == 3u);

        // Simulated heavier GPU work leaves only 1.1 ms inside Renderer::End -> immediate backoff.
        const std::uint32_t backedOff = ctrl.OnLoadingFrameEnd(1.1, kPeriodMs, true);
        REQUIRE(backedOff < prevSleepMs);
    }

    SECTION("Uncapped high-FPS loading screen applies 4 ms yield floor while loaders are active")
    {
        stt::LoadingFrameYieldController ctrl;
        // Frame 0 has unknown totalFrameMs (0.0); frame 1 observes 1.5 ms frame -> engages 4 ms floor.
        REQUIRE(ctrl.OnLoadingFrameEnd(0.5, 0.0, true) == 0u);
        const std::uint32_t sleep1 = ctrl.OnLoadingFrameEnd(0.5, 1.5, true);
        REQUIRE(sleep1 == 4u);
        // Steady state with 4 ms sleep + 1.5 ms active work = 5.5 ms total frame keeps the 4 ms floor.
        const std::uint32_t sleep2 = ctrl.OnLoadingFrameEnd(0.5, 5.5, true);
        REQUIRE(sleep2 == 4u);
    }

    SECTION("Outlier stall frames are ignored without ramping sleep")
    {
        stt::LoadingFrameYieldController ctrl;
        REQUIRE(ctrl.OnLoadingFrameEnd(50.0, 55.0, true) == 0u);
        REQUIRE(ctrl.CurrentOutsideSleepMs() == Catch::Approx(0.0));

        // Establish steady-state sleep, then inject a 50 ms shader-compile stall:
        // returns 0 for that stall frame without inflating stored sleep.
        (void)ctrl.OnLoadingFrameEnd(15.6, 16.67, true);
        const double beforeStall = ctrl.CurrentOutsideSleepMs();
        REQUIRE(beforeStall > 8.0);
        REQUIRE(ctrl.OnLoadingFrameEnd(50.0, 60.0, true) == 0u);
        REQUIRE(ctrl.CurrentOutsideSleepMs() == Catch::Approx(beforeStall));

        ctrl.Reset();
        REQUIRE(ctrl.CurrentOutsideSleepMs() == Catch::Approx(0.0));
    }

    SECTION("30 FPS cap clamps safely at 24 ms max outside sleep")
    {
        stt::LoadingFrameYieldController ctrl;
        std::uint32_t sleepMs = 0u;
        for (int frame = 0; frame < 8; ++frame) {
            const double totalFrameMs = (frame == 0) ? 0.0 : 33.33;
            const double endMs = std::max(0.2, 33.33 - static_cast<double>(sleepMs) - 1.0);
            sleepMs = ctrl.OnLoadingFrameEnd(endMs, totalFrameMs, true);
            REQUIRE(sleepMs <= 24u);
        }
        REQUIRE(sleepMs == 24u);
    }
}
