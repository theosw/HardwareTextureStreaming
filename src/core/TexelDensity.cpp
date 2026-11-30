#include "core/TexelDensity.h"

#include <DirectXPackedVector.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace stt
{
    namespace
    {
        Vec3 ReadPosition(const std::uint8_t* vertexPtr, std::uint32_t posOffset, bool fullPrecision) noexcept
        {
            const std::uint8_t* p = vertexPtr + posOffset;
            if (fullPrecision) {
                float xyz[3]{};
                std::memcpy(xyz, p, sizeof(xyz));
                return { xyz[0], xyz[1], xyz[2] };
            }
            std::uint16_t h[3]{};
            std::memcpy(h, p, sizeof(h));
            return { HalfToFloat(h[0]), HalfToFloat(h[1]), HalfToFloat(h[2]) };
        }

        Vec2 ReadUV(const std::uint8_t* vertexPtr, std::uint32_t uvOffset, bool halfUV) noexcept
        {
            const std::uint8_t* p = vertexPtr + uvOffset;
            if (halfUV) {
                std::uint16_t h[2]{};
                std::memcpy(h, p, sizeof(h));
                return { HalfToFloat(h[0]), HalfToFloat(h[1]) };
            }
            float uv[2]{};
            std::memcpy(uv, p, sizeof(uv));
            return { uv[0], uv[1] };
        }

        float TriangleArea3D(const Vec3& a, const Vec3& b, const Vec3& c) noexcept
        {
            const float abx = b.x - a.x;
            const float aby = b.y - a.y;
            const float abz = b.z - a.z;
            const float acx = c.x - a.x;
            const float acy = c.y - a.y;
            const float acz = c.z - a.z;
            const float cx = aby * acz - abz * acy;
            const float cy = abz * acx - abx * acz;
            const float cz = abx * acy - aby * acx;
            return 0.5f * std::sqrt(cx * cx + cy * cy + cz * cz);
        }

        float TriangleArea2D(const Vec2& a, const Vec2& b, const Vec2& c) noexcept
        {
            const float abU = b.u - a.u;
            const float abV = b.v - a.v;
            const float acU = c.u - a.u;
            const float acV = c.v - a.v;
            return 0.5f * std::fabs(abU * acV - abV * acU);
        }
    }

    float HalfToFloat(std::uint16_t h) noexcept
    {
        return DirectX::PackedVector::XMConvertHalfToFloat(static_cast<DirectX::PackedVector::HALF>(h));
    }

    float ComputeVerticalFovRadians(
        float frustumTop,
        float frustumNear,
        float horizontalFovDeg,
        float viewportWidthPx,
        float viewportHeightPx) noexcept
    {
        constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
        const float aspect = (viewportWidthPx > 0.0f && viewportHeightPx > 0.0f)
            ? std::clamp(viewportWidthPx / viewportHeightPx, 0.5f, 4.0f)
            : (16.0f / 9.0f);

        float referenceTanHalfV = 0.5f; // ~53 deg fallback
        if (std::isfinite(horizontalFovDeg) && horizontalFovDeg >= 20.0f && horizontalFovDeg <= 150.0f) {
            referenceTanHalfV = std::tan(0.5f * horizontalFovDeg * kDegToRad) / aspect;
        }

        const float absTop = std::fabs(frustumTop);
        if (std::isfinite(absTop) && absTop > 1e-4f) {
            const float candUnit = absTop;
            const float candScaled = (std::isfinite(frustumNear) && frustumNear > 1e-3f)
                ? (absTop / frustumNear)
                : -1.0f;

            const bool unitValid = (candUnit >= 0.12f && candUnit <= 1.8f);
            const bool scaledValid = (candScaled >= 0.12f && candScaled <= 1.8f);

            float chosen = -1.0f;
            if (unitValid && scaledValid) {
                chosen = (std::fabs(candScaled - referenceTanHalfV) < std::fabs(candUnit - referenceTanHalfV))
                    ? candScaled
                    : candUnit;
            } else if (scaledValid) {
                chosen = candScaled;
            } else if (unitValid) {
                chosen = candUnit;
            }

            if (chosen > 0.0f) {
                return std::clamp(2.0f * std::atan(chosen), 0.25f, 2.4f);
            }
        }

        return std::clamp(2.0f * std::atan(referenceTanHalfV), 0.25f, 2.4f);
    }

    std::optional<float> ComputeMeshTexelFactor(
        const std::uint8_t* rawVertexData,
        std::uint32_t vertexStride,
        std::uint32_t vertexCount,
        std::uint32_t posOffset,
        bool fullPrecisionPos,
        std::uint32_t uvOffset,
        bool halfUV,
        const std::uint16_t* rawIndexData,
        std::uint32_t triangleCount,
        std::uint32_t maxSamples)
    {
        if (!rawVertexData || !rawIndexData || vertexCount < 3 || triangleCount == 0 || maxSamples == 0) {
            return std::nullopt;
        }
        const std::uint32_t posBytes = fullPrecisionPos ? 12u : 6u;
        const std::uint32_t uvBytes = halfUV ? 4u : 8u;
        if (vertexStride < posOffset + posBytes || vertexStride < uvOffset + uvBytes) {
            return std::nullopt;
        }

        const std::uint32_t step = std::max<std::uint32_t>(1u, triangleCount / maxSamples);
        std::vector<float> factors;
        factors.reserve(std::min(triangleCount, maxSamples));

        for (std::uint32_t tri = 0; tri < triangleCount; tri += step) {
            const std::uint16_t i0 = rawIndexData[tri * 3u + 0u];
            const std::uint16_t i1 = rawIndexData[tri * 3u + 1u];
            const std::uint16_t i2 = rawIndexData[tri * 3u + 2u];
            if (i0 >= vertexCount || i1 >= vertexCount || i2 >= vertexCount) {
                continue;
            }

            const Vec3 p0 = ReadPosition(rawVertexData + static_cast<std::size_t>(i0) * vertexStride, posOffset, fullPrecisionPos);
            const Vec3 p1 = ReadPosition(rawVertexData + static_cast<std::size_t>(i1) * vertexStride, posOffset, fullPrecisionPos);
            const Vec3 p2 = ReadPosition(rawVertexData + static_cast<std::size_t>(i2) * vertexStride, posOffset, fullPrecisionPos);
            const Vec2 uv0 = ReadUV(rawVertexData + static_cast<std::size_t>(i0) * vertexStride, uvOffset, halfUV);
            const Vec2 uv1 = ReadUV(rawVertexData + static_cast<std::size_t>(i1) * vertexStride, uvOffset, halfUV);
            const Vec2 uv2 = ReadUV(rawVertexData + static_cast<std::size_t>(i2) * vertexStride, uvOffset, halfUV);

            if (!std::isfinite(p0.x) || !std::isfinite(p1.x) || !std::isfinite(p2.x) ||
                !std::isfinite(uv0.u) || !std::isfinite(uv1.u) || !std::isfinite(uv2.u)) {
                continue;
            }

            const float worldArea = TriangleArea3D(p0, p1, p2);
            const float uvArea = TriangleArea2D(uv0, uv1, uv2);
            if (worldArea <= 1e-6f || uvArea <= 1e-8f) {
                continue;
            }

            // World units spanned by 1.0 UV tile along an edge.
            const float factor = std::sqrt(worldArea / uvArea);
            if (std::isfinite(factor) && factor > 1e-3f && factor < 1e6f) {
                factors.push_back(factor);
            }
        }

        if (factors.empty()) {
            return std::nullopt;
        }

        // 85th percentile ignores degenerate sliver UVs while capturing hero flat surfaces
        // (such as wooden doors, posts, or stone wall panels on meshes with dense trim triangles).
        const std::size_t idx = (factors.size() * 85u) / 100u;
        const std::size_t clampedIdx = std::min(idx, factors.size() - 1u);
        std::nth_element(factors.begin(), factors.begin() + static_cast<std::ptrdiff_t>(clampedIdx), factors.end());
        return factors[clampedIdx];
    }

    DemandEstimate ComputeDemandEstimate(
        const CameraView& camera,
        const MeshDemandInput& mesh,
        float safetyMultiplier) noexcept
    {
        DemandEstimate out{};
        const float dx = mesh.worldCenter.x - camera.position.x;
        const float dy = mesh.worldCenter.y - camera.position.y;
        const float dz = mesh.worldCenter.z - camera.position.z;
        const float centerDist = std::sqrt(dx * dx + dy * dy + dz * dz);
        const float radius = std::max(0.0f, mesh.worldRadius);

        // Closest point on bounding sphere to camera (clamped to near-plane floor to avoid division by 0).
        const float surfaceDist = std::max(16.0f, centerDist - radius);
        out.surfaceDistance = surfaceDist;

        // View-cone alignment: objects in front & near screen center get higher streaming priority.
        float forwardDot = 1.0f;
        if (centerDist > 1e-3f) {
            const float invDist = 1.0f / centerDist;
            forwardDot = (dx * camera.forward.x + dy * camera.forward.y + dz * camera.forward.z) * invDist;
        }
        // Account for sphere angular radius so large objects overlapping the camera aren't marked behind.
        const float angularRadius = (centerDist > 1e-3f) ? std::min(1.0f, radius / centerDist) : 1.0f;
        out.inFront = (forwardDot + angularRadius) > 0.0f;

        const float clampedFov = std::clamp(camera.verticalFovRadians, 0.2f, 2.8f);
        const float tanHalfFov = std::tan(0.5f * clampedFov);
        const float screenScale = std::max(1.0f, camera.viewportHeightPx) / (2.0f * std::max(0.05f, tanHalfFov));

        // World units spanned by 1.0 full texture tile:
        // Prefer exact Unreal-style UV texel factor when available; fall back to bounding diameter.
        float effectiveWorldSpan = 2.0f * std::max(1.0f, radius);
        if (mesh.localTexelFactor > 0.0f) {
            const float worldTexelSpan = mesh.localTexelFactor * std::max(0.01f, mesh.worldScale);
            // Blend safely: never underestimate far below half the bounding diameter if UV tiles heavily on tiny patches,
            // and never exceed 4x bounding diameter due to extreme UV clamp edges.
            effectiveWorldSpan = std::clamp(worldTexelSpan, 0.25f * radius, 4.0f * std::max(16.0f, radius));
        }

        const float projectedPx = (effectiveWorldSpan * screenScale) / surfaceDist;
        // Objects behind the camera retain 75% demand so looking around in dense cities does not
        // knock nearby textures across a mip boundary and trigger evict/re-promote ping-pong.
        const float behindWeight = out.inFront ? 1.0f : 0.75f;
        out.requiredPixels = projectedPx * std::max(0.25f, safetyMultiplier) * behindWeight;

        // Priority combines projected pixels with view-center weighting and proximity boost.
        const float centerWeight = out.inFront ? (0.6f + 0.4f * std::clamp(forwardDot, 0.0f, 1.0f)) : 0.15f;
        out.priority = out.requiredPixels * centerWeight + (1000.0f / surfaceDist);
        return out;
    }

    std::uint32_t ComputeTargetMip(
        std::uint32_t textureMaxDim,
        std::uint32_t alwaysResidentMip,
        std::uint32_t minAllowedMip,
        float requiredPixels,
        float lodBias,
        std::uint32_t currentMip) noexcept
    {
        if (textureMaxDim == 0 || alwaysResidentMip == 0) {
            return 0;
        }
        const std::uint32_t floorMip = std::min(minAllowedMip, alwaysResidentMip);
        if (requiredPixels <= 1.0f) {
            return alwaysResidentMip;
        }
        const float ratio = static_cast<float>(textureMaxDim) / requiredPixels;
        const float rawMip = (ratio > 1.0f) ? std::log2(ratio) : 0.0f;
        const float biasedMip = rawMip + lodBias;
        if (biasedMip <= static_cast<float>(floorMip)) {
            return floorMip;
        }
        const auto promoteRounded = std::clamp(
            static_cast<std::uint32_t>(std::floor(biasedMip + 0.15f)),
            floorMip,
            alwaysResidentMip);

        // Hysteresis deadband (0.35 mip levels = ~27% requiredPixels): snappy promotion, resistant to
        // eviction ping-pong when camera distance/angle hovers near a mip transition threshold.
        if (currentMip <= alwaysResidentMip && promoteRounded > currentMip) {
            const float demoteVal = biasedMip - 0.20f;
            const auto demoteRounded = (demoteVal <= static_cast<float>(floorMip))
                ? floorMip
                : std::clamp(static_cast<std::uint32_t>(std::floor(demoteVal)), floorMip, alwaysResidentMip);
            return std::max(currentMip, demoteRounded);
        }
        return promoteRounded;
    }
}
