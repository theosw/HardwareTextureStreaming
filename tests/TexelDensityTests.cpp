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
