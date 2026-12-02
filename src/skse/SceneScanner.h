#pragma once

#include "core/Config.h"
#include "core/FastPtrTable.h"
#include "core/TexelDensity.h"
#include "core/TiledTextureManager.h"

#include <chrono>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace stt::skse
{
    // Main-thread snapshot of a live 3D loadscreen texture (owning ComPtr + path) so the
    // loading render thread can pin it without touching Skyrim's UI/menu objects or risking address reuse.
    struct LoadScreenTextureRef
    {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        std::string ddsPath;
    };

    // Time-sliced Skyrim scene graph walker that computes Unreal-style per-mesh UV texel density
    // and feeds screen-space pixel demand + DDS path bindings into TiledTextureManager.
    class SceneScanner
    {
    public:
        void Configure(const Config& config) noexcept { m_config = config; }

        // Performs up to config.sceneScanBudgetMs milliseconds of scene-graph scanning.
        void Step(TiledTextureManager& manager, bool previewMenuOpen = false);

        // Main-thread ONLY: walks RE::MistMenu::loadScreenModel and logoShaderProperty while
        // LoadingMenu/MistMenu is open and snapshots live texture keys for pinned promotion.
        static void CaptureLoadScreenTextures(std::vector<LoadScreenTextureRef>& outTextures);

        // Resets in-progress traversal (e.g. on game load / cell transition).
        void Reset();

        // Requests one detailed diagnostic log line on completion of the next scan pass.
        void RequestDiagnosticLog() noexcept { m_diagLogPending = true; }

        // Logs the currently aimed crosshair reference's textures and TiledTextureManager residency state.
        void LogCrosshairDiagnostic(TiledTextureManager& manager) const;

        [[nodiscard]] std::uint64_t CompletedPasses() const noexcept { return m_completedPasses; }
        [[nodiscard]] double LastStepMs() const noexcept { return m_lastStepMs; }
        [[nodiscard]] bool IsInPostResetBurst() const noexcept { return m_postResetBurst; }

    private:
        struct CameraDiagnostics
        {
            bool usedCenterRay = false;
            float frustumTop = 0.0f;
            float frustumNear = 0.0f;
            float worldFovDeg = 0.0f;
            float screenW = 0.0f;
            float screenH = 0.0f;
            float dotCol0 = 0.0f;
            float dotCol1 = 0.0f;
            float dotCol2 = 0.0f;
        };

        [[nodiscard]] bool ReadActiveCamera(CameraView& outCamera, CameraDiagnostics* outDiag = nullptr) const;
        void BeginNewPass();
        void ScanInventoryPreviews(TiledTextureManager& manager, bool previewMenuOpen);
        void ProcessGeometry(
            RE::BSGeometry* geom,
            const CameraView& camera,
            bool pinnedFullRes);
        [[nodiscard]] float GetOrComputeTexelFactor(RE::BSGeometry* geom);
        void GatherAndSubmitTextures(
            RE::BSGeometry* geom,
            const DemandEstimate& demand,
            bool pinnedFullRes);
        void FlushStepBatch(TiledTextureManager& manager);

        Config m_config{};
        std::vector<RE::NiPointer<RE::NiAVObject>> m_stack;
        FlatPtrSet m_visitedThisPass{ 8192u };
        FlatDemandBatch m_stepBatch{ 512u };
        ScanIdleThrottle m_idleThrottle;
        std::unordered_map<const void*, float> m_texelFactorCache; // BSGraphics::TriShape* -> localTexelFactor
        std::chrono::steady_clock::time_point m_passStartTime{};
        std::uint64_t m_completedPasses = 0;
        std::uint32_t m_lastPassTotalNodes = 0;
        double m_lastStepMs = 0.0;
        bool m_diagLogPending = true;
        bool m_postResetBurst = true;
        std::uint32_t m_passNodes = 0;
        std::uint32_t m_passGeoms = 0;
        std::uint32_t m_passInstancedGeoms = 0;
        std::uint32_t m_passPortalRoots = 0;
        std::uint32_t m_passInteriorRefs = 0;
        std::uint32_t m_passSkinnedGeoms = 0;
        std::uint32_t m_passSkinnedAnchorFixes = 0;
        std::uint32_t m_passZeroBounds = 0;
        std::uint32_t m_passTexelHits = 0;
        std::uint32_t m_passTexSubmits = 0;
        std::uint32_t m_passBatchFlushes = 0;
    };
}
