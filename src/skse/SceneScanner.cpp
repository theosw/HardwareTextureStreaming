#include "skse/SceneScanner.h"

#include <bit>
#include <chrono>
#include <cmath>

// CommonLibSSE-NG declares this virtual destructor but never defines it; our visitor subclass needs it.
RE::BSShaderProperty::ForEachVisitor::~ForEachVisitor() = default;

namespace stt::skse
{
    namespace
    {
        constexpr std::size_t kMaxTexelFactorCacheEntries = 8192;
        constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;

        void SubmitSourceTexture(
            RE::NiSourceTexture* src,
            const DemandEstimate& demand,
            TiledTextureManager& manager,
            bool pinnedFullRes)
        {
            if (!src || !src->rendererTexture || !src->rendererTexture->texture) {
                return;
            }
            auto* tex2d = reinterpret_cast<ID3D11Texture2D*>(src->rendererTexture->texture);
            if (!src->name.empty()) {
                manager.BindTexturePath(tex2d, std::string_view(src->name.c_str(), src->name.size()));
            }
            manager.RecordDemand(tex2d, demand.requiredPixels, demand.priority, pinnedFullRes);
        }

        class TextureGatherVisitor final : public RE::BSShaderProperty::ForEachVisitor
        {
        public:
            TextureGatherVisitor(
                const DemandEstimate& demand,
                TiledTextureManager& manager,
                bool pinnedFullRes)
                : m_demand(demand)
                , m_manager(manager)
                , m_pinned(pinnedFullRes)
            {
            }

            std::uint32_t Accept(RE::NiSourceTexture* a_texture) override
            {
                SubmitSourceTexture(a_texture, m_demand, m_manager, m_pinned);
                return 1;
            }

        private:
            const DemandEstimate& m_demand;
            TiledTextureManager& m_manager;
            bool m_pinned;
        };
    }

    void SceneScanner::Reset()
    {
        m_stack.clear();
        m_texelFactorCache.clear();
    }

    bool SceneScanner::ReadActiveCamera(CameraView& outCamera) const
    {
        auto* worldCam = RE::Main::WorldRootCamera();
        if (!worldCam) {
            return false;
        }
        const auto& pos = worldCam->world.translate;
        outCamera.position = { pos.x, pos.y, pos.z };

        // In Skyrim's NiCamera world transform, column 0 (entry[0][0], entry[1][0], entry[2][0]) is camera forward.
        const auto& rot = worldCam->world.rotate;
        float fx = rot.entry[0][0];
        float fy = rot.entry[1][0];
        float fz = rot.entry[2][0];
        const float len = std::sqrt(fx * fx + fy * fy + fz * fz);
        if (len > 1e-4f) {
            outCamera.forward = { fx / len, fy / len, fz / len };
        } else {
            outCamera.forward = { 0.0f, 1.0f, 0.0f };
        }

        // Compute vertical FOV from NiFrustum (top - bottom) when available, else PlayerCamera::worldFOV.
        const auto& rd2 = worldCam->GetRuntimeData2();
        const float frustumTop = std::fabs(rd2.viewFrustum.fTop);
        if (frustumTop > 0.05f && frustumTop < 10.0f) {
            outCamera.verticalFovRadians = 2.0f * std::atan(frustumTop);
        } else if (auto* playerCam = RE::PlayerCamera::GetSingleton()) {
            const float hFovDeg = std::clamp(playerCam->GetRuntimeData2().worldFOV, 30.0f, 130.0f);
            outCamera.verticalFovRadians = hFovDeg * kDegToRad * 0.65f;
        } else {
            outCamera.verticalFovRadians = 65.0f * kDegToRad;
        }

        const auto screenSize = RE::BSGraphics::Renderer::GetScreenSize();
        outCamera.viewportHeightPx = screenSize.height > 0 ? static_cast<float>(screenSize.height) : 1080.0f;
        return true;
    }

    void SceneScanner::BeginNewPass()
    {
        m_stack.clear();

        if (auto* worldRoot = RE::Main::WorldRootNode()) {
            m_stack.emplace_back(worldRoot);
        }
        if (auto* player = RE::PlayerCharacter::GetSingleton()) {
            if (auto* fp = player->Get3D(true)) {
                m_stack.emplace_back(fp);
            }
            if (auto* tp = player->Get3D(false)) {
                m_stack.emplace_back(tp);
            }
        }
    }

    void SceneScanner::ScanInventoryPreviews(TiledTextureManager& manager)
    {
        auto* inv3d = RE::Inventory3DManager::GetSingleton();
        if (!inv3d) {
            return;
        }
        const auto& rd = inv3d->GetRuntimeData();
        if (rd.loadedModels.empty()) {
            return;
        }

        CameraView dummyCam{};
        std::vector<RE::NiAVObject*> localStack;
        for (const auto& model : rd.loadedModels) {
            if (model.spModel) {
                localStack.push_back(model.spModel.get());
            }
        }
        while (!localStack.empty()) {
            auto* obj = localStack.back();
            localStack.pop_back();
            if (!obj) continue;
            if (auto* geom = obj->AsGeometry()) {
                ProcessGeometry(geom, dummyCam, manager, true);
            } else if (auto* node = obj->AsNode()) {
                const auto& children = node->GetChildren();
                for (std::uint16_t i = 0; i < children.size(); ++i) {
                    if (auto* child = children[i].get()) {
                        localStack.push_back(child);
                    }
                }
            }
        }
    }

    float SceneScanner::GetOrComputeTexelFactor(RE::BSGeometry* geom)
    {
        if (!geom) {
            return 0.0f;
        }
        auto* tri = geom->AsTriShape();
        if (!tri) {
            return 0.0f;
        }
        const auto& grd = geom->GetGeometryRuntimeData();
        auto* shapeData = grd.rendererData;
        if (!shapeData) {
            return 0.0f;
        }

        if (const auto it = m_texelFactorCache.find(shapeData); it != m_texelFactorCache.end()) {
            return it->second;
        }

        if (m_texelFactorCache.size() >= kMaxTexelFactorCacheEntries) {
            m_texelFactorCache.clear();
        }

        float factor = 0.0f;
        if (shapeData->rawVertexData && shapeData->rawIndexData) {
            const auto& vdesc = shapeData->vertexDesc;
            if (vdesc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) &&
                vdesc.HasFlag(RE::BSGraphics::Vertex::VF_UV)) {
                // Skyrim SSE VertexDesc low nibble stores vertex stride in 4-byte dwords.
                const auto rawDesc = std::bit_cast<std::uint64_t>(vdesc);
                const std::uint32_t stride = static_cast<std::uint32_t>((rawDesc & 0xFu) * 4u);
                const std::uint32_t posOffset = vdesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_POSITION);
                const std::uint32_t uvOffset = vdesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_TEXCOORD0);
                const bool fullPrec = vdesc.HasFlag(RE::BSGraphics::Vertex::VF_FULLPREC);

                const auto& trd = tri->GetTrishapeRuntimeData();
                if (stride >= 12u && trd.vertexCount >= 3u && trd.triangleCount > 0u) {
                    if (const auto computed = ComputeMeshTexelFactor(
                            shapeData->rawVertexData,
                            stride,
                            trd.vertexCount,
                            posOffset,
                            fullPrec,
                            uvOffset,
                            true, // Skyrim SSE stores VA_TEXCOORD0 as HALF2
                            shapeData->rawIndexData,
                            trd.triangleCount,
                            192u)) {
                        factor = *computed;
                    }
                }
            }
        }

        m_texelFactorCache.emplace(shapeData, factor);
        return factor;
    }

    void SceneScanner::GatherAndSubmitTextures(
        RE::BSGeometry* geom,
        const DemandEstimate& demand,
        TiledTextureManager& manager,
        bool pinnedFullRes)
    {
        const auto& grd = geom->GetGeometryRuntimeData();
        auto* shaderProp = grd.shaderProperty.get();
        if (!shaderProp) {
            return;
        }

        // Fast direct material inspection covers Lighting and Effect shaders cleanly.
        if (auto* mat = shaderProp->material) {
            const auto type = mat->GetType();
            if (type == RE::BSShaderMaterial::Type::kLighting) {
                auto* lmat = static_cast<RE::BSLightingShaderMaterialBase*>(mat);
                RE::NiSourceTexture* textures[16]{};
                lmat->GetTextures(textures);
                for (auto* tex : textures) {
                    if (tex) {
                        SubmitSourceTexture(tex, demand, manager, pinnedFullRes);
                    }
                }
                return;
            }
            if (type == RE::BSShaderMaterial::Type::kEffect) {
                auto* emat = static_cast<RE::BSEffectShaderMaterial*>(mat);
                SubmitSourceTexture(emat->sourceTexture.get(), demand, manager, pinnedFullRes);
                SubmitSourceTexture(emat->greyscaleTexture.get(), demand, manager, pinnedFullRes);
                return;
            }
        }

        // Fallback visitor for any other BSShaderProperty subclass.
        TextureGatherVisitor visitor(demand, manager, pinnedFullRes);
        shaderProp->ForEachTexture(visitor);
    }

    void SceneScanner::ProcessGeometry(
        RE::BSGeometry* geom,
        const CameraView& camera,
        TiledTextureManager& manager,
        bool pinnedFullRes)
    {
        if (!geom || geom->GetAppCulled()) {
            return;
        }

        DemandEstimate demand{};
        if (pinnedFullRes) {
            demand.requiredPixels = 8192.0f;
            demand.priority = 1e6f;
            demand.inFront = true;
        } else {
            MeshDemandInput input{};
            input.worldCenter = { geom->worldBound.center.x, geom->worldBound.center.y, geom->worldBound.center.z };
            input.worldRadius = std::max(1.0f, geom->worldBound.radius);
            input.worldScale = std::max(0.01f, geom->world.scale);
            input.localTexelFactor = GetOrComputeTexelFactor(geom);
            demand = ComputeDemandEstimate(camera, input, m_config.safetyMultiplier);
        }

        GatherAndSubmitTextures(geom, demand, manager, pinnedFullRes);
    }

    void SceneScanner::Step(TiledTextureManager& manager)
    {
        const auto start = std::chrono::steady_clock::now();

        // Always pin active 3D inventory / crafting / barter preview models to Mip 0.
        ScanInventoryPreviews(manager);

        CameraView camera{};
        if (!ReadActiveCamera(camera)) {
            m_lastStepMs = 0.0;
            return;
        }

        if (m_stack.empty()) {
            BeginNewPass();
            if (m_stack.empty()) {
                m_lastStepMs = 0.0;
                return;
            }
        }

        const auto budgetNs = static_cast<std::int64_t>(m_config.sceneScanBudgetMs * 1'000'000.0);
        std::uint32_t visited = 0;

        while (!m_stack.empty()) {
            auto obj = std::move(m_stack.back());
            m_stack.pop_back();
            if (!obj || obj->GetAppCulled()) {
                continue;
            }

            if (auto* geom = obj->AsGeometry()) {
                ProcessGeometry(geom, camera, manager, false);
            } else if (auto* node = obj->AsNode()) {
                const auto& children = node->GetChildren();
                for (std::uint16_t i = 0; i < children.size(); ++i) {
                    if (auto* child = children[i].get()) {
                        m_stack.emplace_back(child);
                    }
                }
            }

            ++visited;
            if ((visited & 31u) == 0) {
                const auto elapsedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - start).count();
                if (elapsedNs >= budgetNs) {
                    break;
                }
            }
        }

        if (m_stack.empty()) {
            manager.EndSceneScanPass();
            ++m_completedPasses;
        }

        m_lastStepMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
    }
}
