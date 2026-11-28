#pragma once

#include <cstdint>
#include <optional>

namespace stt
{
    struct Vec3
    {
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
    };

    struct Vec2
    {
        float u = 0.0f;
        float v = 0.0f;
    };

    struct CameraView
    {
        Vec3 position{};
        Vec3 forward{ 0.0f, 1.0f, 0.0f };
        float verticalFovRadians = 1.134464f; // ~65 deg
        float viewportHeightPx = 1080.0f;
    };

    struct MeshDemandInput
    {
        Vec3 worldCenter{};
        float worldRadius = 1.0f;
        float worldScale = 1.0f;
        // World units per 1.0 UV unit (sqrt(worldTriArea / uvTriArea)), unscaled local space.
        // If <= 0, falls back to bounding-sphere screen diameter.
        float localTexelFactor = 0.0f;
    };

    struct DemandEstimate
    {
        float requiredPixels = 0.0f;
        float priority = 0.0f;
        float surfaceDistance = 0.0f;
        bool inFront = true;
    };

    // Decodes IEEE-754 binary16 (half float) as stored in Skyrim's BSGraphics::TriShape UV attributes.
    [[nodiscard]] float HalfToFloat(std::uint16_t h) noexcept;

    // Resolves vertical FOV in radians robustly regardless of whether NiFrustum::fTop is stored
    // on the unit plane (tan(vFov/2)) or scaled by fNear (fNear * tan(vFov/2)), cross-checked
    // against PlayerCamera::worldFOV (horizontal FOV in degrees) and viewport aspect ratio.
    [[nodiscard]] float ComputeVerticalFovRadians(
        float frustumTop,
        float frustumNear,
        float horizontalFovDeg,
        float viewportWidthPx,
        float viewportHeightPx) noexcept;

    // Computes 75th-percentile local-space world-units-per-UV-unit (Unreal-style texel factor)
    // by stride-sampling up to maxSamples triangles from raw vertex & index buffers.
    // Supports float3 positions (fullPrecisionPos=true) or half3/half4 positions (fullPrecisionPos=false),
    // and half2 UVs (halfUV=true, Skyrim default) or float2 UVs (halfUV=false).
    [[nodiscard]] std::optional<float> ComputeMeshTexelFactor(
        const std::uint8_t* rawVertexData,
        std::uint32_t vertexStride,
        std::uint32_t vertexCount,
        std::uint32_t posOffset,
        bool fullPrecisionPos,
        std::uint32_t uvOffset,
        bool halfUV,
        const std::uint16_t* rawIndexData,
        std::uint32_t triangleCount,
        std::uint32_t maxSamples = 256);

    // Projects required texture pixel size and view-cone priority for one mesh instance.
    [[nodiscard]] DemandEstimate ComputeDemandEstimate(
        const CameraView& camera,
        const MeshDemandInput& mesh,
        float safetyMultiplier) noexcept;

    // Converts required pixel edge length into desired finest mip index [0 .. alwaysResidentMip].
    // When currentMip <= alwaysResidentMip is supplied, applies a 0.35-mip hysteresis deadband
    // against eviction so textures near a distance boundary do not ping-pong between adjacent mips.
    [[nodiscard]] std::uint32_t ComputeTargetMip(
        std::uint32_t textureMaxDim,
        std::uint32_t alwaysResidentMip,
        std::uint32_t minAllowedMip,
        float requiredPixels,
        float lodBias,
        std::uint32_t currentMip = 0xFFFFFFFFu) noexcept;
}
