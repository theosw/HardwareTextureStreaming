#pragma once

#include "core/Config.h"
#include "core/TexelDensity.h"
#include "core/TiledTextureManager.h"

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace stt::skse
{
    // Time-sliced Skyrim scene graph walker that computes Unreal-style per-mesh UV texel density
    // and feeds screen-space pixel demand + DDS path bindings into TiledTextureManager.
    class SceneScanner
    {
    public:
        void Configure(const Config& config) noexcept { m_config = config; }

        // Performs up to config.sceneScanBudgetMs milliseconds of scene-graph scanning.
        void Step(TiledTextureManager& manager);

        // Resets in-progress traversal (e.g. on game load / cell transition).
        void Reset();

        [[nodiscard]] std::uint64_t CompletedPasses() const noexcept { return m_completedPasses; }
        [[nodiscard]] double LastStepMs() const noexcept { return m_lastStepMs; }

    private:
        [[nodiscard]] bool ReadActiveCamera(CameraView& outCamera) const;
        void BeginNewPass();
        void ScanInventoryPreviews(TiledTextureManager& manager);
        void ProcessGeometry(
            RE::BSGeometry* geom,
            const CameraView& camera,
            TiledTextureManager& manager,
            bool pinnedFullRes);
        [[nodiscard]] float GetOrComputeTexelFactor(RE::BSGeometry* geom);
        void GatherAndSubmitTextures(
            RE::BSGeometry* geom,
            const DemandEstimate& demand,
            TiledTextureManager& manager,
            bool pinnedFullRes);

        Config m_config{};
        std::vector<RE::NiPointer<RE::NiAVObject>> m_stack;
        std::unordered_map<const void*, float> m_texelFactorCache; // BSGraphics::TriShape* -> localTexelFactor
        std::uint64_t m_completedPasses = 0;
        double m_lastStepMs = 0.0;
    };
}
