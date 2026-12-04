#include "skse/SceneScanner.h"

#include <bit>
#include <chrono>
#include <cmath>
#include <unordered_set>

// CommonLibSSE-NG declares this virtual destructor but never defines it; our visitor subclass needs it.
RE::BSShaderProperty::ForEachVisitor::~ForEachVisitor() = default;

namespace stt::skse
{
    namespace
    {
        constexpr std::size_t kMaxTexelFactorCacheEntries = 8192;
        constexpr float kRadToDeg = 180.0f / 3.14159265358979323846f;

        // Verified VR runtime-data offsets (matching upstream CharmedBaryon/CommonLibSSE-NG):
        // In Skyrim VR 1.4.15, sizeof(BSGeometry) is 0x1A0 (not 0x198), shifting BSTriShape
        // to +0x1A0 and BSMultiIndexTriShape / BSMultiStreamInstanceTriShape to +0x1A8.
        // Using explicit RelocateMember helpers avoids depending on older CommonLibSSE-NG
        // forks whose VR offsets are 8 bytes short (which landed additionalShaderProperty on
        // the last float of materialProjection).
        [[nodiscard]] const RE::BSTriShape::TRISHAPE_RUNTIME_DATA& GetTriShapeRuntimeDataSafe(
            const RE::BSTriShape* tri) noexcept
        {
            return REL::RelocateMember<RE::BSTriShape::TRISHAPE_RUNTIME_DATA>(tri, 0x158, 0x1A0);
        }

        [[nodiscard]] const RE::BSMultiIndexTriShape::MULTI_INDEX_TRISHAPE_RUNTIME_DATA& GetMultiIndexRuntimeDataSafe(
            const RE::BSMultiIndexTriShape* multi) noexcept
        {
            return REL::RelocateMember<RE::BSMultiIndexTriShape::MULTI_INDEX_TRISHAPE_RUNTIME_DATA>(multi, 0x160, 0x1A8);
        }

        [[nodiscard]] const RE::BSMultiStreamInstanceTriShape::MULTISTREAM_TRISHAPE_RUNTIME_DATA& GetMultiStreamRuntimeDataSafe(
            const RE::BSMultiStreamInstanceTriShape* multi) noexcept
        {
            return REL::RelocateMember<RE::BSMultiStreamInstanceTriShape::MULTISTREAM_TRISHAPE_RUNTIME_DATA>(multi, 0x160, 0x1A8);
        }

        bool IsReachableFrom(RE::NiAVObject* obj, RE::NiAVObject* ancestor) noexcept
        {
            if (!obj || !ancestor) {
                return false;
            }
            std::uint32_t depth = 0;
            for (RE::NiAVObject* cur = obj; cur && depth < 64u; cur = cur->parent, ++depth) {
                if (cur == ancestor) {
                    return true;
                }
                if (cur != obj && cur->GetAppCulled()) {
                    return false;
                }
            }
            return false;
        }

        bool SubmitSourceTexture(
            RE::NiSourceTexture* src,
            const DemandEstimate& demand,
            FlatDemandBatch& batch,
            bool pinnedFullRes)
        {
            if (!src || !src->rendererTexture || !src->rendererTexture->texture) {
                return false;
            }
            const std::string_view rawPath = src->name.empty()
                ? std::string_view{}
                : std::string_view(src->name.c_str(), src->name.size());
            batch.Add(
                src->rendererTexture->texture,
                rawPath,
                demand.requiredPixels,
                demand.priority,
                pinnedFullRes);
            return true;
        }

        class TextureGatherVisitor final : public RE::BSShaderProperty::ForEachVisitor
        {
        public:
            TextureGatherVisitor(
                const DemandEstimate& demand,
                FlatDemandBatch& batch,
                bool pinnedFullRes,
                std::uint32_t& submitCount)
                : m_demand(demand)
                , m_batch(batch)
                , m_pinned(pinnedFullRes)
                , m_submitCount(submitCount)
            {
            }

            std::uint32_t Accept(RE::NiSourceTexture* a_texture) override
            {
                if (SubmitSourceTexture(a_texture, m_demand, m_batch, m_pinned)) {
                    ++m_submitCount;
                }
                return 1;
            }

        private:
            const DemandEstimate& m_demand;
            FlatDemandBatch& m_batch;
            bool m_pinned;
            std::uint32_t& m_submitCount;
        };

        void GatherShaderPropertyTextures(
            RE::BSShaderProperty* shaderProp,
            const DemandEstimate& demand,
            FlatDemandBatch& batch,
            bool pinnedFullRes,
            std::uint32_t& submitCount)
        {
            if (!shaderProp) {
                return;
            }

            if (auto* mat = shaderProp->material) {
                const auto type = mat->GetType();
                if (type == RE::BSShaderMaterial::Type::kLighting) {
                    auto* lmat = static_cast<RE::BSLightingShaderMaterialBase*>(mat);
                    RE::NiSourceTexture* textures[32]{};
                    lmat->GetTextures(textures);
                    RE::NiSourceTexture* seen[16]{};
                    std::size_t seenCount = 0u;
                    auto submitUnique = [&](RE::NiSourceTexture* tex) {
                        if (!tex) {
                            return;
                        }
                        for (std::size_t i = 0u; i < seenCount; ++i) {
                            if (seen[i] == tex) {
                                return;
                            }
                        }
                        if (seenCount < std::size(seen)) {
                            seen[seenCount++] = tex;
                        }
                        if (SubmitSourceTexture(tex, demand, batch, pinnedFullRes)) {
                            ++submitCount;
                        }
                    };
                    for (auto* tex : textures) {
                        if (tex) {
                            submitUnique(tex);
                        }
                    }
                    // Also check base lighting slots directly in case a custom/ENB material override omits any.
                    submitUnique(lmat->diffuseTexture.get());
                    submitUnique(lmat->normalTexture.get());
                    submitUnique(lmat->rimSoftLightingTexture.get());
                    submitUnique(lmat->specularBackLightingTexture.get());
                    return;
                }
                if (type == RE::BSShaderMaterial::Type::kEffect) {
                    auto* emat = static_cast<RE::BSEffectShaderMaterial*>(mat);
                    if (SubmitSourceTexture(emat->sourceTexture.get(), demand, batch, pinnedFullRes)) {
                        ++submitCount;
                    }
                    if (SubmitSourceTexture(emat->greyscaleTexture.get(), demand, batch, pinnedFullRes)) {
                        ++submitCount;
                    }
                    return;
                }
            }

            // Fallback visitor for any other BSShaderProperty subclass.
            TextureGatherVisitor visitor(demand, batch, pinnedFullRes, submitCount);
            shaderProp->ForEachTexture(visitor);
        }
    }

    void SceneScanner::Reset()
    {
        m_stack.clear();
        m_visitedThisPass.Clear();
        m_stepBatch.Clear();
        m_idleThrottle.Reset();
        m_texelFactorCache.clear();
        m_passStartTime = {};
        m_lastPassTotalNodes = 0;
        m_passNodes = 0;
        m_passGeoms = 0;
        m_passZeroBounds = 0;
        m_passInstancedGeoms = 0;
        m_passPortalRoots = 0;
        m_passInteriorRefs = 0;
        m_passSkinnedGeoms = 0;
        m_passSkinnedAnchorFixes = 0;
        m_passTexelHits = 0;
        m_passTexSubmits = 0;
        m_passBatchFlushes = 0;
        m_diagLogPending = true;
        m_postResetBurst = true;
    }

    bool SceneScanner::ReadActiveCamera(CameraView& outCamera, CameraDiagnostics* outDiag) const
    {
        auto* worldCam = RE::Main::WorldRootCamera();
        if (!worldCam) {
            return false;
        }
        const auto& pos = worldCam->world.translate;
        outCamera.position = { pos.x, pos.y, pos.z };

        const auto screenSize = RE::BSGraphics::Renderer::GetScreenSize();
        float screenW = screenSize.width > 0 ? static_cast<float>(screenSize.width) : 1920.0f;
        float screenH = screenSize.height > 0 ? static_cast<float>(screenSize.height) : 1080.0f;

#ifdef ENABLE_SKYRIM_VR
        // On Skyrim VR, BSGraphics::State::screenWidth/Height reflects the small desktop mirror window
        // (often 800x600), NOT the HMD eye render target. Match Community Shaders VR by querying the
        // actual kMAIN render target dimensions so texel density matches HMD eye resolution.
        if (REL::Module::IsVR()) {
            if (auto* rd = RE::BSGraphics::Renderer::GetRendererDataSingleton()) {
                if (auto* mainTex = reinterpret_cast<ID3D11Texture2D*>(rd->renderTargets[RE::RENDER_TARGETS::kMAIN].texture)) {
                    D3D11_TEXTURE2D_DESC mainDesc{};
                    mainTex->GetDesc(&mainDesc);
                    if (mainDesc.Width > 0u && mainDesc.Height > 0u) {
                        screenW = static_cast<float>(mainDesc.Width);
                        screenH = static_cast<float>(mainDesc.Height);
                    }
                }
            }
        }
#endif
        outCamera.viewportHeightPx = screenH;

        // Primary forward axis: on flatscreen SE/AE, ask Skyrim's NiCamera for the world-space
        // center-screen ray. On Skyrim VR, prefer RendererShadowState's live HMD eye ViewData
        // (posAdjust midpoint, viewForward, and projMat._22), falling back to NiCamera world.rotate
        // and per-eye viewFrustumArray.
        bool usedCenterRay = false;
        bool usedVrProjFov = false;
        float vrProjFovRad = 0.0f;

#ifdef ENABLE_SKYRIM_VR
        if (REL::Module::IsVR()) {
            if (auto* shadowState = RE::BSGraphics::RendererShadowState::GetSingleton()) {
                auto& vrShadow = shadowState->GetVRRuntimeData();
                const auto eye0Pos = vrShadow.posAdjust.getEye(0);
                const auto eye1Pos = vrShadow.posAdjust.getEye(1);
                if (std::isfinite(eye0Pos.x) && std::isfinite(eye0Pos.y) && std::isfinite(eye0Pos.z) &&
                    std::isfinite(eye1Pos.x) && std::isfinite(eye1Pos.y) && std::isfinite(eye1Pos.z) &&
                    (std::fabs(eye0Pos.x) + std::fabs(eye0Pos.y) + std::fabs(eye0Pos.z)) > 1e-2f) {
                    outCamera.position = {
                        0.5f * (eye0Pos.x + eye1Pos.x),
                        0.5f * (eye0Pos.y + eye1Pos.y),
                        0.5f * (eye0Pos.z + eye1Pos.z) };
                }
                const auto eye0View = vrShadow.cameraData.getEye(0);
                const float fx = eye0View.viewForward.x;
                const float fy = eye0View.viewForward.y;
                const float fz = eye0View.viewForward.z;
                const float flen = std::sqrt(fx * fx + fy * fy + fz * fz);
                if (std::isfinite(flen) && flen > 1e-4f) {
                    outCamera.forward = { fx / flen, fy / flen, fz / flen };
                    usedCenterRay = true;
                }
                const float m11 = std::fabs(eye0View.projMat._22);
                if (std::isfinite(m11) && m11 > 0.1f && m11 < 20.0f) {
                    const float fov = 2.0f * std::atan(1.0f / m11);
                    if (std::isfinite(fov) && fov >= 0.35f && fov <= 2.8f) {
                        vrProjFovRad = fov;
                        usedVrProjFov = true;
                    }
                }
            }
        }
#endif

        if (!REL::Module::IsVR()) {
            RE::NiPoint3 rayOrigin{};
            RE::NiPoint3 rayDir{};
            if (worldCam->WindowPointToRay(
                    static_cast<std::int32_t>(screenW * 0.5f),
                    static_cast<std::int32_t>(screenH * 0.5f),
                    rayOrigin,
                    rayDir,
                    screenW,
                    screenH)) {
                const float rayLen = std::sqrt(rayDir.x * rayDir.x + rayDir.y * rayDir.y + rayDir.z * rayDir.z);
                if (std::isfinite(rayLen) && rayLen > 1e-4f) {
                    outCamera.forward = { rayDir.x / rayLen, rayDir.y / rayLen, rayDir.z / rayLen };
                    usedCenterRay = true;
                }
            }
        }

        const auto& rot = worldCam->world.rotate;
        if (!usedCenterRay) {
            float fx = rot.entry[0][0];
            float fy = rot.entry[1][0];
            float fz = rot.entry[2][0];
            const float len = std::sqrt(fx * fx + fy * fy + fz * fz);
            if (len > 1e-4f) {
                outCamera.forward = { fx / len, fy / len, fz / len };
            } else {
                outCamera.forward = { 0.0f, 1.0f, 0.0f };
            }
        }

        // Resolve vertical FOV robustly whether NiFrustum::fTop is unit-plane tan(vFov/2) or near-plane scaled.
        // On Skyrim VR, prefer the live eye projection matrix, falling back to per-eye viewFrustumArray.
        const auto& rd2 = worldCam->GetRuntimeData2();
        RE::NiFrustum activeFrustum = rd2.viewFrustum;
#ifdef ENABLE_SKYRIM_VR
        if (REL::Module::IsVR()) {
            const auto& vrd = worldCam->GetVRRuntimeData();
            if (vrd.viewFrustumArray &&
                std::isfinite(vrd.viewFrustumArray[0].fTop) &&
                std::isfinite(vrd.viewFrustumArray[0].fBottom) &&
                (vrd.viewFrustumArray[0].fTop - vrd.viewFrustumArray[0].fBottom) > 1e-3f) {
                activeFrustum = vrd.viewFrustumArray[0];
            }
        }
#endif
        const float effectiveFTop =
            (std::isfinite(activeFrustum.fTop) && std::isfinite(activeFrustum.fBottom) &&
             activeFrustum.fTop > 0.0f && activeFrustum.fBottom < 0.0f)
                ? 0.5f * (std::fabs(activeFrustum.fTop) + std::fabs(activeFrustum.fBottom))
                : activeFrustum.fTop;

        float worldFovDeg = REL::Module::IsVR() ? 100.0f : 80.0f;
        if (!REL::Module::IsVR()) {
            if (auto* playerCam = RE::PlayerCamera::GetSingleton()) {
                const float rawFov = playerCam->GetRuntimeData2().worldFOV;
                if (std::isfinite(rawFov) && rawFov >= 20.0f && rawFov <= 150.0f) {
                    worldFovDeg = rawFov;
                }
            }
        }
        outCamera.verticalFovRadians = usedVrProjFov
            ? vrProjFovRad
            : ComputeVerticalFovRadians(
                  effectiveFTop,
                  activeFrustum.fNear,
                  worldFovDeg,
                  screenW,
                  screenH);

        if (outDiag) {
            outDiag->usedCenterRay = usedCenterRay;
            outDiag->frustumTop = effectiveFTop;
            outDiag->frustumNear = activeFrustum.fNear;
            outDiag->worldFovDeg = worldFovDeg;
            outDiag->screenW = screenW;
            outDiag->screenH = screenH;
            outDiag->dotCol0 = outCamera.forward.x * rot.entry[0][0] + outCamera.forward.y * rot.entry[1][0] + outCamera.forward.z * rot.entry[2][0];
            outDiag->dotCol1 = outCamera.forward.x * rot.entry[0][1] + outCamera.forward.y * rot.entry[1][1] + outCamera.forward.z * rot.entry[2][1];
            outDiag->dotCol2 = outCamera.forward.x * rot.entry[0][2] + outCamera.forward.y * rot.entry[1][2] + outCamera.forward.z * rot.entry[2][2];
        }
        return true;
    }

    void SceneScanner::BeginNewPass()
    {
        m_stack.clear();
        m_visitedThisPass.Clear();
        m_passNodes = 0;
        m_passGeoms = 0;
        m_passZeroBounds = 0;
        m_passInstancedGeoms = 0;
        m_passPortalRoots = 0;
        m_passInteriorRefs = 0;
        m_passSkinnedGeoms = 0;
        m_passSkinnedAnchorFixes = 0;
        m_passTexelHits = 0;
        m_passTexSubmits = 0;
        m_passBatchFlushes = 0;

        auto* worldRoot = RE::Main::WorldRootNode();
        if (worldRoot) {
            m_stack.emplace_back(worldRoot);
        }

        // Helper to push interior roombound/portal roots without duplicating anything already pushed.
        std::vector<RE::NiAVObject*> addedExtraRoots;
        auto pushExtraRoot = [&](RE::NiAVObject* root) {
            if (!root) {
                return;
            }
            for (auto* existing : addedExtraRoots) {
                if (existing == root) {
                    return;
                }
            }
            addedExtraRoots.push_back(root);
            ++m_passPortalRoots;
            // Some BSPortalGraph rooms/shared nodes may have kHidden set on the room container while
            // Skyrim's ShadowSceneNode::OnVisible traverses them directly; expand their children if so.
            // Note: NiNode::GetChildren() is a sparse NiTObjectArray where size() counts non-null entries
            // and holes shift live children past size(). Always use range-for (0..capacity) with null checks.
            if (root->GetAppCulled()) {
                if (auto* node = root->AsNode()) {
                    for (const auto& childPtr : node->GetChildren()) {
                        if (auto* child = childPtr.get()) {
                            m_stack.emplace_back(child);
                        }
                    }
                }
                return;
            }
            m_stack.emplace_back(root);
        };

        auto scanPortalGraph = [&](RE::BSPortalGraph* graph) {
            if (!graph) {
                return;
            }
            for (const auto& room : graph->rooms) {
                pushExtraRoot(room.get());
            }
            for (const auto& alwaysChild : graph->alwaysRenderChildren) {
                pushExtraRoot(alwaysChild.get());
            }
            if (graph->portalSharedNode) {
                pushExtraRoot(graph->portalSharedNode.get());
            }
        };

        // Critical for interiors with Roombounds & Portals (e.g. College of Winterhold / Arcanaeum,
        // Dragonsreach, dungeons): Skyrim renders rooms via BSPortalGraph::rooms / alwaysRenderChildren /
        // portalSharedNode and loadedData->multiBoundNode, NOT as normal children of WorldRootNode!
        if (auto* tes = RE::TES::GetSingleton(); tes && tes->interiorCell && tes->interiorCell->IsAttached()) {
            if (auto* loaded = tes->interiorCell->GetRuntimeData().loadedData) {
                if (loaded->cell3D &&
                    (!worldRoot || !IsReachableFrom(loaded->cell3D.get(), worldRoot) || loaded->cell3D->GetAppCulled())) {
                    pushExtraRoot(loaded->cell3D.get());
                }
                if (loaded->multiBoundNode &&
                    (!worldRoot || !IsReachableFrom(loaded->multiBoundNode.get(), worldRoot) || loaded->multiBoundNode->GetAppCulled())) {
                    pushExtraRoot(loaded->multiBoundNode.get());
                }
                scanPortalGraph(loaded->portalGraph.get());
            }
        }
        // Also inspect ShadowSceneNode::portalGraph if attached beneath WorldRootNode (covers any cell).
        if (worldRoot) {
            for (const auto& childPtr : worldRoot->GetChildren()) {
                if (auto* child = childPtr.get()) {
                    if (auto* ssn = netimmerse_cast<RE::ShadowSceneNode*>(child)) {
                        scanPortalGraph(ssn->GetRuntimeData().portalGraph);
                    }
                }
            }
        }
        // Safety net for interior cells: snapshot active references (both dynamic references and persistent
        // objectList) under the cell spinlock with zero virtual calls, then enqueue their visible 3D roots.
        // Per-pass m_visitedThisPass deduplication in Step() prevents double-visiting already-traversed nodes.
        if (auto* tes = RE::TES::GetSingleton(); tes && tes->interiorCell && tes->interiorCell->IsAttached()) {
            std::vector<RE::NiPointer<RE::TESObjectREFR>> interiorRefs;
            {
                auto& cellRd = tes->interiorCell->GetRuntimeData();
                RE::BSSpinLockGuard lk(cellRd.spinLock);
                interiorRefs.reserve(cellRd.references.size() + cellRd.objectList.size());
                for (const auto& ref : cellRd.references) {
                    if (ref && !ref->IsDeleted() && !ref->IsDisabled()) {
                        interiorRefs.push_back(ref);
                    }
                }
                for (auto* ref : cellRd.objectList) {
                    if (ref && !ref->IsDeleted() && !ref->IsDisabled()) {
                        interiorRefs.emplace_back(ref);
                    }
                }
            }
            for (const auto& ref : interiorRefs) {
                auto* obj3d = ref->Get3D();
                if (!obj3d || obj3d->GetAppCulled()) {
                    continue;
                }
                if (auto* node = obj3d->AsNode(); node && node->GetChildren().size() == 0) {
                    continue;
                }
                m_stack.emplace_back(obj3d);
                ++m_passInteriorRefs;
            }
        }

        // Explicitly prioritize active high-process NPCs (carriage drivers, followers, merchants, combatants)
        // near the top of the LIFO stack so nearby NPCs are always scanned early and never missed.
        if (auto* procLists = RE::ProcessLists::GetSingleton()) {
            for (const auto& handle : procLists->highActorHandles) {
                if (auto actorPtr = handle.get()) {
                    if (auto* npc3d = actorPtr->Get3D(false)) {
                        m_stack.emplace_back(npc3d);
                    }
                }
            }
        }
        // Push grass root and player LAST onto the LIFO stack so nearby grass and player textures
        // are scanned and eagerly promoted on Frame 1 right after a load screen!
        if (auto* grassMgr = RE::BGSGrassManager::GetSingleton(); grassMgr && grassMgr->enableGrass && grassMgr->grassNode) {
            m_stack.emplace_back(grassMgr->grassNode.get());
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

    void SceneScanner::ScanInventoryPreviews(TiledTextureManager& manager, bool previewMenuOpen)
    {
        if (!m_config.pin3DPreviewsFullRes) {
            return;
        }

        // Fast-path during open-world gameplay: skip allocating sets and acquiring ui3d->lock
        // when no 3D preview menu is open and Inventory3DManager has no loaded preview models.
        // On Skyrim VR, avoid touching Inventory3DManager::GetRuntimeData() on every gameplay frame
        // when no preview menu is open (its VR offset is unverified relative to SE 1.5.97).
        if (REL::Module::IsVR() && !previewMenuOpen) {
            return;
        }
        auto* inv3d = RE::Inventory3DManager::GetSingleton();
        const bool hasInvModels = inv3d && !inv3d->GetRuntimeData().loadedModels.empty();
        if (!previewMenuOpen && !hasInvModels) {
            return;
        }

        // Synchronous single-frame main-thread traversal: use raw pointers (NEVER NiPointer)
        // because engine-owned singletons like UI3DSceneManager::shadowSceneNode and BookMenu::pageTexture
        // are raw non-refcounted pointers (refCount == 0), so wrapping them in NiPointer would
        // IncRefCount (0 -> 1) and then DecRefCount (1 -> 0 -> DeleteThis())!
        CameraView dummyCam{};
        std::unordered_set<const RE::NiAVObject*> visitedPreview;
        auto traverseRawRoot = [&](RE::NiAVObject* root) {
            if (!root) {
                return;
            }
            std::vector<RE::NiAVObject*> stack;
            stack.push_back(root);
            while (!stack.empty()) {
                RE::NiAVObject* obj = stack.back();
                stack.pop_back();
                if (!obj || !visitedPreview.insert(obj).second) {
                    continue;
                }
                if (auto* geom = obj->AsGeometry()) {
                    ProcessGeometry(geom, dummyCam, true);
                } else if (auto* node = obj->AsNode()) {
                    for (const auto& childPtr : node->GetChildren()) {
                        if (auto* child = childPtr.get()) {
                            stack.push_back(child);
                        }
                    }
                }
            }
        };

        if (inv3d) {
            const auto& rd = inv3d->GetRuntimeData();
            for (const auto& model : rd.loadedModels) {
                if (model.spModel) {
                    traverseRawRoot(model.spModel.get());
                }
            }
            if (!rd.loadedModels.empty() && inv3d->tempRef) {
                if (auto* temp3d = inv3d->tempRef->Get3D()) {
                    traverseRawRoot(temp3d);
                }
            }
        }
        // Hold ui3d->lock ONLY while collecting texture refs from ui3d's scene graph, then release
        // ui3d->lock BEFORE calling into TiledTextureManager (avoids nested lock holds).
        std::vector<LoadScreenTextureRef> ui3dCaptured;
        if (auto* ui3d = RE::UI3DSceneManager::GetSingleton()) {
            std::unordered_set<ID3D11Texture2D*> seenUi3dTex;
            auto recordUi3dSource = [&](RE::NiSourceTexture* src) {
                if (!src || !src->rendererTexture || !src->rendererTexture->texture) {
                    return;
                }
                auto* tex2d = reinterpret_cast<ID3D11Texture2D*>(src->rendererTexture->texture);
                if (!seenUi3dTex.insert(tex2d).second) {
                    return;
                }
                LoadScreenTextureRef ref{};
                ref.texture = tex2d;
                if (!src->name.empty()) {
                    ref.ddsPath.assign(src->name.c_str(), src->name.size());
                }
                ui3dCaptured.push_back(std::move(ref));
            };
            class Ui3dVisitor final : public RE::BSShaderProperty::ForEachVisitor
            {
            public:
                explicit Ui3dVisitor(std::function<void(RE::NiSourceTexture*)> fn)
                    : m_fn(std::move(fn))
                {
                }
                std::uint32_t Accept(RE::NiSourceTexture* a_texture) override
                {
                    m_fn(a_texture);
                    return 1;
                }
            private:
                std::function<void(RE::NiSourceTexture*)> m_fn;
            };
            auto gatherUi3dProp = [&](RE::NiProperty* prop) {
                auto* shaderProp = prop ? netimmerse_cast<RE::BSShaderProperty*>(prop) : nullptr;
                if (!shaderProp) {
                    return;
                }
                if (auto* mat = shaderProp->material) {
                    if (auto* lmat = skyrim_cast<RE::BSLightingShaderMaterialBase*>(mat)) {
                        recordUi3dSource(lmat->diffuseTexture.get());
                        recordUi3dSource(lmat->normalTexture.get());
                        recordUi3dSource(lmat->rimSoftLightingTexture.get());
                        recordUi3dSource(lmat->specularBackLightingTexture.get());
                    } else if (auto* emat = skyrim_cast<RE::BSEffectShaderMaterial*>(mat)) {
                        recordUi3dSource(emat->sourceTexture.get());
                        recordUi3dSource(emat->greyscaleTexture.get());
                    }
                }
                Ui3dVisitor visitor(recordUi3dSource);
                shaderProp->ForEachTexture(visitor);
            };
            auto collectUi3dRoot = [&](RE::NiAVObject* root) {
                if (!root) {
                    return;
                }
                std::vector<RE::NiAVObject*> stack;
                stack.push_back(root);
                while (!stack.empty()) {
                    RE::NiAVObject* obj = stack.back();
                    stack.pop_back();
                    if (!obj || !visitedPreview.insert(obj).second) {
                        continue;
                    }
                    if (auto* geom = obj->AsGeometry()) {
                        const auto& grd = geom->GetGeometryRuntimeData();
                        gatherUi3dProp(grd.shaderProperty.get());
                        if (auto* multi = geom->AsMultiIndexTriShape()) {
                            const auto& mrd = GetMultiIndexRuntimeDataSafe(multi);
                            if (mrd.additionalShaderProperty && mrd.additionalShaderProperty.get() != grd.shaderProperty.get()) {
                                gatherUi3dProp(mrd.additionalShaderProperty.get());
                            }
                        }
                    } else if (auto* node = obj->AsNode()) {
                        for (const auto& childPtr : node->GetChildren()) {
                            if (auto* child = childPtr.get()) {
                                stack.push_back(child);
                            }
                        }
                    }
                }
            };
            {
                RE::BSSpinLockGuard lk(ui3d->lock);
                if (ui3d->shadowSceneNode) {
                    collectUi3dRoot(ui3d->shadowSceneNode);
                }
                for (const auto& menuObj : ui3d->menuObjects) {
                    if (menuObj) {
                        collectUi3dRoot(menuObj.get());
                    }
                }
            }
            if (!ui3dCaptured.empty()) {
                std::vector<DemandBatchItem> ui3dBatch;
                ui3dBatch.reserve(ui3dCaptured.size());
                for (const auto& item : ui3dCaptured) {
                    if (!item.texture) {
                        continue;
                    }
                    ui3dBatch.push_back(DemandBatchItem{
                        item.texture.Get(),
                        item.ddsPath,
                        16384.0f,
                        1e7f,
                        true });
                    ++m_passTexSubmits;
                }
                manager.SubmitDemandBatch(ui3dBatch);
            }
        }
        if (auto* ui = RE::UI::GetSingleton(); ui && ui->IsMenuOpen(RE::BookMenu::MENU_NAME)) {
            if (auto bookMenu = ui->GetMenu<RE::BookMenu>(RE::BookMenu::MENU_NAME)) {
                const auto& brd = bookMenu->GetRuntimeData();
                if (brd.bookModel) {
                    traverseRawRoot(brd.bookModel.get());
                }
                if (brd.pageTextGeo) {
                    traverseRawRoot(brd.pageTextGeo.get());
                }
                if (brd.pageTexture) {
                    DemandEstimate bookDemand{};
                    bookDemand.requiredPixels = 16384.0f;
                    bookDemand.priority = 1e7f;
                    bookDemand.inFront = true;
                    if (SubmitSourceTexture(brd.pageTexture, bookDemand, m_stepBatch, true)) {
                        ++m_passTexSubmits;
                    }
                }
            }
        }
    }

    void SceneScanner::CaptureLoadScreenTextures(std::vector<LoadScreenTextureRef>& outTextures)
    {
        outTextures.clear();

        auto* ui = RE::UI::GetSingleton();
        if (!ui || (!ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) && !ui->IsMenuOpen(RE::MistMenu::MENU_NAME))) {
            return;
        }

        auto mistMenu = ui->GetMenu<RE::MistMenu>(RE::MistMenu::MENU_NAME);
        if (!mistMenu || !mistMenu->OnStack()) {
            return;
        }

        std::unordered_set<ID3D11Texture2D*> seenTex;
        auto recordSource = [&](RE::NiSourceTexture* src) {
            if (!src || !src->rendererTexture || !src->rendererTexture->texture) {
                return;
            }
            auto* tex2d = reinterpret_cast<ID3D11Texture2D*>(src->rendererTexture->texture);
            if (!seenTex.insert(tex2d).second) {
                return;
            }
            LoadScreenTextureRef ref{};
            ref.texture = tex2d;
            if (!src->name.empty()) {
                ref.ddsPath.assign(src->name.c_str(), src->name.size());
            }
            outTextures.push_back(std::move(ref));
        };

        class SnapshotVisitor final : public RE::BSShaderProperty::ForEachVisitor
        {
        public:
            explicit SnapshotVisitor(std::function<void(RE::NiSourceTexture*)> fn)
                : m_fn(std::move(fn))
            {
            }
            std::uint32_t Accept(RE::NiSourceTexture* a_texture) override
            {
                m_fn(a_texture);
                return 1;
            }
        private:
            std::function<void(RE::NiSourceTexture*)> m_fn;
        };

        auto gatherShaderProp = [&](RE::NiProperty* prop) {
            if (!prop) {
                return;
            }
            auto* shaderProp = netimmerse_cast<RE::BSShaderProperty*>(prop);
            if (!shaderProp) {
                return;
            }
            if (auto* mat = shaderProp->material) {
                // Enumerate ONLY already-bound material textures (never call BSTextureSet::SetTexture,
                // which invokes BSShaderManager::GetTexture(a_demand=true) and can stall UI event dispatch).
                if (auto* lmat = skyrim_cast<RE::BSLightingShaderMaterialBase*>(mat)) {
                    recordSource(lmat->diffuseTexture.get());
                    recordSource(lmat->normalTexture.get());
                    recordSource(lmat->rimSoftLightingTexture.get());
                    recordSource(lmat->specularBackLightingTexture.get());
                } else if (auto* emat = skyrim_cast<RE::BSEffectShaderMaterial*>(mat)) {
                    recordSource(emat->sourceTexture.get());
                    recordSource(emat->greyscaleTexture.get());
                }
            }
            SnapshotVisitor visitor(recordSource);
            shaderProp->ForEachTexture(visitor);
        };

        const auto& rd = mistMenu->GetRuntimeData();
        if (rd.logoShaderProperty) {
            gatherShaderProp(rd.logoShaderProperty);
        }

        if (rd.loadScreenModel) {
            std::vector<RE::NiAVObject*> localStack;
            localStack.push_back(rd.loadScreenModel.get());
            std::unordered_set<const RE::NiAVObject*> visited;
            while (!localStack.empty()) {
                RE::NiAVObject* obj = localStack.back();
                localStack.pop_back();
                if (!obj || !visited.insert(obj).second) {
                    continue;
                }
                if (auto* geom = obj->AsGeometry()) {
                    const auto& grd = geom->GetGeometryRuntimeData();
                    gatherShaderProp(grd.shaderProperty.get());
                    if (auto* multi = geom->AsMultiIndexTriShape()) {
                        const auto& mrd = GetMultiIndexRuntimeDataSafe(multi);
                        if (mrd.additionalShaderProperty && mrd.additionalShaderProperty.get() != grd.shaderProperty.get()) {
                            gatherShaderProp(mrd.additionalShaderProperty.get());
                        }
                    }
                } else if (auto* node = obj->AsNode()) {
                    for (const auto& childPtr : node->GetChildren()) {
                        if (auto* child = childPtr.get()) {
                            localStack.push_back(child);
                        }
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
        const auto& trd = GetTriShapeRuntimeDataSafe(tri);

        RE::BSGraphics::TriShape* shapeData = grd.rendererData;
        RE::BSGraphics::VertexDesc fallbackDesc = grd.vertexDesc;
        std::uint32_t vertCount = trd.vertexCount;
        std::uint32_t triCount = trd.triangleCount;

        // Skinned armor/clothing/body meshes store vertex/index buffers inside NiSkinPartition::Partition::buffData
        // rather than BSGeometry::rendererData.
        if ((!shapeData || !shapeData->rawVertexData || !shapeData->rawIndexData) &&
            grd.skinInstance && grd.skinInstance->skinPartition) {
            const auto* skinPart = grd.skinInstance->skinPartition.get();
            for (std::uint32_t i = 0; i < skinPart->numPartitions; ++i) {
                const auto& part = skinPart->partitions[i];
                if (part.buffData && part.buffData->rawVertexData && part.buffData->rawIndexData &&
                    part.vertices >= 3u && part.triangles > 0u) {
                    shapeData = part.buffData;
                    fallbackDesc = part.vertexDesc;
                    vertCount = part.vertices;
                    triCount = part.triangles;
                    break;
                }
            }
        }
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
            auto vdesc = shapeData->vertexDesc;
            auto rawDesc = std::bit_cast<std::uint64_t>(vdesc);
            if ((rawDesc & 0xFu) == 0u) {
                vdesc = fallbackDesc;
                rawDesc = std::bit_cast<std::uint64_t>(vdesc);
            }
            if (vdesc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) &&
                vdesc.HasFlag(RE::BSGraphics::Vertex::VF_UV)) {
                // Skyrim SSE VertexDesc low nibble stores vertex stride in 4-byte dwords.
                // VA_POSITION is ALWAYS at byte offset 0 (CommonLibSSE-NG's GetAttributeOffset(VA_POSITION)
                // actually reads bits 4..7 = DynamicVertexSize/4, NOT position offset!).
                const std::uint32_t stride = static_cast<std::uint32_t>((rawDesc & 0xFu) * 4u);
                const bool fullPrec = vdesc.HasFlag(RE::BSGraphics::Vertex::VF_FULLPREC);
                const std::uint32_t posOffset = 0u;
                const std::uint32_t minPosBytes = fullPrec ? 12u : 6u;
                const std::uint32_t uvOffset = vdesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_TEXCOORD0);

                if (stride >= minPosBytes + 4u &&
                    uvOffset >= minPosBytes &&
                    uvOffset + 4u <= stride &&
                    vertCount >= 3u &&
                    triCount > 0u) {
                    if (const auto computed = ComputeMeshTexelFactor(
                            shapeData->rawVertexData,
                            stride,
                            vertCount,
                            posOffset,
                            fullPrec,
                            uvOffset,
                            true, // Skyrim SSE stores VA_TEXCOORD0 as HALF2
                            shapeData->rawIndexData,
                            triCount,
                            192u)) {
                        factor = *computed;
                    }
                }
            }
        }

        if (factor > 0.0f) {
            m_texelFactorCache.emplace(shapeData, factor);
        }
        return factor;
    }

    void SceneScanner::GatherAndSubmitTextures(
        RE::BSGeometry* geom,
        const DemandEstimate& demand,
        bool pinnedFullRes)
    {
        const auto& grd = geom->GetGeometryRuntimeData();
        GatherShaderPropertyTextures(grd.shaderProperty.get(), demand, m_stepBatch, pinnedFullRes, m_passTexSubmits);

        // Multi-index meshes (e.g. snow/moss/blended stone architecture) carry a second shader property.
        if (auto* multi = geom->AsMultiIndexTriShape()) {
            const auto& mrd = GetMultiIndexRuntimeDataSafe(multi);
            if (mrd.additionalShaderProperty && mrd.additionalShaderProperty.get() != grd.shaderProperty.get()) {
                GatherShaderPropertyTextures(mrd.additionalShaderProperty.get(), demand, m_stepBatch, pinnedFullRes, m_passTexSubmits);
            }
        }
    }

    void SceneScanner::FlushStepBatch(TiledTextureManager& manager)
    {
        if (m_stepBatch.Empty()) {
            return;
        }
        manager.SubmitDemandBatch(m_stepBatch.Items());
        m_stepBatch.Clear();
        ++m_passBatchFlushes;
    }

    void SceneScanner::ProcessGeometry(
        RE::BSGeometry* geom,
        const CameraView& camera,
        bool pinnedFullRes)
    {
        if (!geom || geom->GetAppCulled()) {
            return;
        }

        // RaceMenu attaches character tattoo/makeup overlays as meshes named "Face [Ovl0]",
        // "Body [Ovl0]", "Hands [Ovl0]", "Feet [Ovl0]", etc. Auto-pin them to full resolution
        // even if the overlay pack stores textures in a custom folder outside PathSubstrings.
        if (!pinnedFullRes && !geom->name.empty()) {
            const std::string_view gname(geom->name.c_str(), geom->name.size());
            if (gname.size() >= 4u) {
                for (std::size_t i = 0; i + 4u <= gname.size(); ++i) {
                    if (gname[i] == '[' &&
                        (gname[i + 1] == 'O' || gname[i + 1] == 'o') &&
                        (gname[i + 2] == 'V' || gname[i + 2] == 'v') &&
                        (gname[i + 3] == 'L' || gname[i + 3] == 'l')) {
                        pinnedFullRes = true;
                        break;
                    }
                }
            }
        }

        // Instanced grass clusters (BSMultiStreamInstanceTriShape): pin to Mip 0 as a safety net
        // for any square Complex Grass texture stored in a generic folder (e.g. textures\plants\)
        // that slipped past creation-time grass exclusion, since D3D11 SetResourceMinLOD > 0 zeroes
        // CS RunGrass.hlsl's `TexBaseSampler.Load(int3(0, y - 1, 0))` detection pixel.
        if (!pinnedFullRes && geom->GetType() == RE::BSGeometry::Type::kMultiStreamInstanceTriShape) {
            pinnedFullRes = true;
            ++m_passInstancedGeoms;
        }

        ++m_passGeoms;

        DemandEstimate demand{};
        if (pinnedFullRes) {
            demand.requiredPixels = 16384.0f;
            demand.priority = 1e7f;
            demand.inFront = true;
        } else {
            const float worldScale = std::max(0.01f, std::isfinite(geom->world.scale) ? geom->world.scale : 1.0f);
            float localTexelFactor = GetOrComputeTexelFactor(geom);
            if (localTexelFactor > 0.0f) {
                // Incorporate material UV tiling scale (BSShaderMaterial::texCoordScale[0]):
                // localTexelFactor is world units per 1.0 UV tile, so UV scale > 1 repeats the texture
                // more frequently across the surface (smaller world span per tile -> divide by scale),
                // while UV scale < 1 stretches the texture across more world units (needs higher res).
                if (auto* sp = geom->GetGeometryRuntimeData().shaderProperty.get(); sp && sp->material) {
                    const auto& uvScale = sp->material->texCoordScale[0];
                    if (std::isfinite(uvScale.x) && std::isfinite(uvScale.y)) {
                        const float maxUvScale = std::max(std::fabs(uvScale.x), std::fabs(uvScale.y));
                        if (maxUvScale > 0.01f) {
                            localTexelFactor /= std::clamp(maxUvScale, 0.25f, 32.0f);
                        }
                    }
                }
                ++m_passTexelHits;
            }

            // Instanced clusters (all Skyrim grass via BSMultiStreamInstanceTriShape) sit at world origin (0,0,0)
            // with zero/local worldBound while their real world-space clusters live in instanceGroups (BSMultiBoundAABB).
            // Prefer visible active InstanceGroups first; fall back to all populated groups if none flagged yet.
            bool usedInstanceGroups = false;
            if (geom->GetType() == RE::BSGeometry::Type::kMultiStreamInstanceTriShape) {
                auto* multi = static_cast<RE::BSMultiStreamInstanceTriShape*>(geom);
                const auto& mrd = GetMultiStreamRuntimeDataSafe(multi);
                if (!mrd.instanceGroups.empty()) {
                    bool anyVisible = false;
                    for (auto* grp : mrd.instanceGroups) {
                        if (grp && grp->instanceCount > 0u && grp->isVisible) {
                            anyVisible = true;
                            break;
                        }
                    }
                    DemandEstimate best{};
                    bool foundAny = false;
                    for (auto* grp : mrd.instanceGroups) {
                        if (!grp || grp->instanceCount == 0u) {
                            continue;
                        }
                        if (anyVisible && !grp->isVisible) {
                            continue;
                        }
                        if (!std::isfinite(grp->center.x) || !std::isfinite(grp->center.y) || !std::isfinite(grp->center.z)) {
                            continue;
                        }
                        const float sx = std::isfinite(grp->size.x) ? std::fabs(grp->size.x) : 64.0f;
                        const float sy = std::isfinite(grp->size.y) ? std::fabs(grp->size.y) : 64.0f;
                        const float sz = std::isfinite(grp->size.z) ? std::fabs(grp->size.z) : 32.0f;
                        const float radius = std::max(16.0f, std::sqrt(sx * sx + sy * sy + sz * sz));

                        MeshDemandInput grpInput{};
                        grpInput.worldCenter = { grp->center.x, grp->center.y, grp->center.z };
                        grpInput.worldRadius = radius;
                        grpInput.worldScale = worldScale;
                        grpInput.localTexelFactor = localTexelFactor;
                        const auto d = ComputeDemandEstimate(camera, grpInput, m_config.safetyMultiplier);
                        if (!foundAny || d.requiredPixels > best.requiredPixels) {
                            best = d;
                            foundAny = true;
                        }
                    }
                    if (foundAny) {
                        demand = best;
                        usedInstanceGroups = true;
                        ++m_passInstancedGeoms;
                    }
                }
            }

            if (!usedInstanceGroups) {
                MeshDemandInput input{};
                input.worldScale = worldScale;
                input.localTexelFactor = localTexelFactor;

                // Prefer live worldBound, but fall back cleanly if a static/modded NIF has zero/uninitialized worldBound
                // (otherwise center=(0,0,0), radius=1 would pin nearby architecture/doors at 256px forever!).
                if (std::isfinite(geom->worldBound.radius) && geom->worldBound.radius > 0.01f &&
                    std::isfinite(geom->worldBound.center.x) && std::isfinite(geom->worldBound.center.y) && std::isfinite(geom->worldBound.center.z)) {
                    input.worldCenter = { geom->worldBound.center.x, geom->worldBound.center.y, geom->worldBound.center.z };
                    input.worldRadius = geom->worldBound.radius;
                } else {
                    ++m_passZeroBounds;
                    const auto& mb = geom->GetModelData().modelBound;
                    if (std::isfinite(mb.radius) && mb.radius > 0.01f) {
                        const RE::NiPoint3 wc = geom->world * mb.center;
                        input.worldCenter = { wc.x, wc.y, wc.z };
                        input.worldRadius = std::max(1.0f, mb.radius * worldScale);
                    } else {
                        bool foundParentBound = false;
                        RE::NiNode* p = geom->parent;
                        for (int depth = 0; p && depth < 4; ++depth, p = p->parent) {
                            if (std::isfinite(p->worldBound.radius) && p->worldBound.radius > 0.01f) {
                                input.worldCenter = { p->worldBound.center.x, p->worldBound.center.y, p->worldBound.center.z };
                                input.worldRadius = p->worldBound.radius;
                                foundParentBound = true;
                                break;
                            }
                        }
                        if (!foundParentBound) {
                            input.worldCenter = { geom->world.translate.x, geom->world.translate.y, geom->world.translate.z };
                            input.worldRadius = 128.0f * worldScale;
                        }
                    }
                }

                // Skinned NPC armor/clothing/body/hands/boots (NiSkinInstance / BSDismemberSkinInstance) frequently
                // keep stale bind-pose worldBound (e.g. near (0,0,0) when seated/animated on a carriage) or tiny
                // per-part bounding radii (15-25 units) even though their textures are full-body 2K/4K atlases.
                const auto& grd = geom->GetGeometryRuntimeData();
                auto* skin = grd.skinInstance.get();
                if (skin) {
                    ++m_passSkinnedGeoms;
                    Vec3 anchorPos{};
                    bool hasAnchor = false;
                    if (skin->rootParent &&
                        std::isfinite(skin->rootParent->world.translate.x) &&
                        std::isfinite(skin->rootParent->world.translate.y) &&
                        std::isfinite(skin->rootParent->world.translate.z)) {
                        const auto& t = skin->rootParent->world.translate;
                        if (std::fabs(t.x) + std::fabs(t.y) + std::fabs(t.z) > 1.0f) {
                            anchorPos = { t.x, t.y, t.z };
                            hasAnchor = true;
                        }
                    }
                    if (!hasAnchor) {
                        if (auto* ref = geom->GetUserData()) {
                            const auto p = ref->GetPosition();
                            if (std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z)) {
                                anchorPos = { p.x, p.y, p.z + 64.0f * worldScale };
                                hasAnchor = true;
                            }
                        }
                    }
                    if (hasAnchor) {
                        const float adx = input.worldCenter.x - anchorPos.x;
                        const float ady = input.worldCenter.y - anchorPos.y;
                        const float adz = input.worldCenter.z - anchorPos.z;
                        const float driftSq = adx * adx + ady * ady + adz * adz;
                        if (driftSq > 200.0f * 200.0f) {
                            input.worldCenter = anchorPos;
                            ++m_passSkinnedAnchorFixes;
                        }
                    }
                    // Ensure armor/clothing sub-parts (gloves, boots, pauldrons, cuirass) project at full-actor scale.
                    input.worldRadius = std::max(input.worldRadius, 68.0f * worldScale);
                }

                demand = ComputeDemandEstimate(camera, input, m_config.safetyMultiplier);

                // Close-up NPCs in front of the camera (dialogue, carriage driver, followers within ~3.5m)
                // should always present crisp full-res armor/clothing/hands/skin.
                if (skin && demand.inFront && demand.surfaceDistance <= 260.0f) {
                    demand.requiredPixels = std::max(demand.requiredPixels, 4096.0f);
                    demand.priority = std::max(demand.priority, 10000.0f);
                }
            }
        }

        GatherAndSubmitTextures(geom, demand, pinnedFullRes);
    }

    void SceneScanner::Step(TiledTextureManager& manager, bool previewMenuOpen)
    {
        const auto start = std::chrono::steady_clock::now();

        // Always pin active 3D inventory / crafting / barter / book preview models to Mip 0
        // (fast-pathed to ~0 cost during open-world gameplay when no preview menu is open).
        ScanInventoryPreviews(manager, previewMenuOpen);

        CameraView camera{};
        CameraDiagnostics camDiag{};
        if (!ReadActiveCamera(camera, m_diagLogPending ? &camDiag : nullptr)) {
            FlushStepBatch(manager);
            m_lastStepMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start).count();
            return;
        }

        const double nowSec = std::chrono::duration<double>(start.time_since_epoch()).count();
        if (m_stack.empty()) {
            // Skip starting a redundant full scene-graph pass when the camera is stationary
            // (wakes immediately on any movement/turn, and refreshes every 0.5s for walking NPCs).
            if (!m_idleThrottle.ShouldStartPass(camera, nowSec, m_postResetBurst || m_diagLogPending)) {
                FlushStepBatch(manager);
                m_lastStepMs = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - start).count();
                return;
            }
            m_passStartTime = start;
            BeginNewPass();
            if (m_stack.empty()) {
                FlushStepBatch(manager);
                m_lastStepMs = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - start).count();
                return;
            }
        }

        // First pass after a load/cell transition gets a 4.0 ms/frame burst (mostly hidden behind
        // Skyrim's post-load FaderMenu fade-in) so nearby textures sharpen before the fade clears.
        // Steady-state gameplay strictly respects SceneScanBudgetMs (default 0.35 ms/frame).
        const double stepBudgetMs = m_postResetBurst
            ? std::max(m_config.sceneScanBudgetMs, 4.0)
            : m_config.sceneScanBudgetMs;
        const auto budgetNs = static_cast<std::int64_t>(stepBudgetMs * 1'000'000.0);
        std::uint32_t visited = 0;
        bool budgetExceeded = false;

        while (!m_stack.empty() && !budgetExceeded) {
            auto obj = std::move(m_stack.back());
            m_stack.pop_back();
            // Skip orphaned nodes kept alive solely by m_stack (refCount <= 1): they are no longer
            // attached to the live scene graph, so their userData (TESObjectREFR*) or texture names
            // may be stale or destroyed as soon as `obj` goes out of scope before FlushStepBatch().
            if (!obj || obj->GetRefCount() <= 1u || obj->GetAppCulled()) {
                continue;
            }
            if (!m_visitedThisPass.Insert(obj.get())) {
                continue;
            }
            ++m_passNodes;

            if (auto* geom = obj->AsGeometry()) {
                ProcessGeometry(geom, camera, false);
            } else if (auto* node = obj->AsNode()) {
                // NiTObjectArray::size() counts occupied slots only; range-for iterates 0..capacity
                // so null holes left by detached children never truncate live subtrees.
                for (const auto& childPtr : node->GetChildren()) {
                    auto* child = childPtr.get();
                    if (!child || child->GetAppCulled()) {
                        continue;
                    }
                    // Process leaf BSGeometry children inline while parent 'obj' keeps them alive,
                    // avoiding ~30k atomic NiPointer IncRef/DecRef ops per pass.
                    if (auto* childGeom = child->AsGeometry()) {
                        if (!budgetExceeded) {
                            if (m_visitedThisPass.Insert(childGeom)) {
                                ++m_passNodes;
                                ProcessGeometry(childGeom, camera, false);
                                ++visited;
                                if ((visited & 31u) == 0u) {
                                    const auto elapsedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now() - start).count();
                                    if (elapsedNs >= budgetNs) {
                                        budgetExceeded = true;
                                    }
                                }
                            }
                        } else if (!m_visitedThisPass.Contains(childGeom)) {
                            // Budget hit mid-node: defer remaining sibling geometries safely to next frame.
                            m_stack.emplace_back(childGeom);
                        }
                        continue;
                    }
                    if (auto* childNode = child->AsNode(); childNode && childNode->GetChildren().size() == 0) {
                        continue;
                    }
                    if (!m_visitedThisPass.Contains(child)) {
                        m_stack.emplace_back(child);
                    }
                }
            }

            ++visited;
            if (!budgetExceeded && (visited & 31u) == 0u) {
                const auto elapsedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - start).count();
                if (elapsedNs >= budgetNs) {
                    budgetExceeded = true;
                }
            }
        }

        // Flush this frame slice's deduplicated texture hits under a single entries mutex acquisition.
        FlushStepBatch(manager);

        if (m_stack.empty()) {
            m_postResetBurst = false;
            m_lastPassTotalNodes = m_passNodes;
            const auto finishNow = std::chrono::steady_clock::now();
            const double activePassSec = (m_passStartTime.time_since_epoch().count() != 0)
                ? std::chrono::duration<double>(finishNow - m_passStartTime).count()
                : -1.0;
            const double finishSec = std::chrono::duration<double>(finishNow.time_since_epoch()).count();
            m_idleThrottle.RecordPassCompleted(camera, finishSec);

            ScanPassSummary summary{};
            manager.EndSceneScanPass(m_diagLogPending ? &summary : nullptr, activePassSec);
            ++m_completedPasses;
            if ((m_completedPasses & 255u) == 0u) {
                m_texelFactorCache.clear();
            }
            if (m_diagLogPending) {
                m_diagLogPending = false;
                logger::info(
                    "[SceneScanner] Pass #{} diag: pos=({:.0f},{:.0f},{:.0f}) fwd=({:.2f},{:.2f},{:.2f}) ray={} dotCol=({:.2f},{:.2f},{:.2f}) | "
                    "fTop={:.3f} fNear={:.2f} worldFOV={:.1f} -> vFov={:.1f}deg screen={:.0f}x{:.0f} | "
                    "nodes={} geoms={} portalRoots={} interiorRefs={} instanced={} skinned={} (anchorFix={}) zeroBound={} texelHits={} submits={} flushes={} | "
                    "seen={}/{} (mip0={} mip1={} mip2={} mip3+={} pinned={} unseen={})",
                    m_completedPasses,
                    camera.position.x,
                    camera.position.y,
                    camera.position.z,
                    camera.forward.x,
                    camera.forward.y,
                    camera.forward.z,
                    camDiag.usedCenterRay,
                    camDiag.dotCol0,
                    camDiag.dotCol1,
                    camDiag.dotCol2,
                    camDiag.frustumTop,
                    camDiag.frustumNear,
                    camDiag.worldFovDeg,
                    camera.verticalFovRadians * kRadToDeg,
                    camDiag.screenW,
                    camDiag.screenH,
                    m_passNodes,
                    m_passGeoms,
                    m_passPortalRoots,
                    m_passInteriorRefs,
                    m_passInstancedGeoms,
                    m_passSkinnedGeoms,
                    m_passSkinnedAnchorFixes,
                    m_passZeroBounds,
                    m_passTexelHits,
                    m_passTexSubmits,
                    m_passBatchFlushes,
                    summary.seenTextures,
                    summary.totalActive,
                    summary.targetMip0,
                    summary.targetMip1,
                    summary.targetMip2,
                    summary.targetMip3Plus,
                    summary.pinnedOrExcluded,
                    summary.unseenTextures);
            }
        }

        m_lastStepMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
    }

    void SceneScanner::LogCrosshairDiagnostic(TiledTextureManager& manager) const
    {
        auto* pick = RE::CrosshairPickData::GetSingleton();
        if (!pick) {
            return;
        }
        auto refPtr = pick->GetActiveTarget().get();
        if (!refPtr) {
            logger::info("[SceneScanner] Crosshair diag: no active target");
            return;
        }
        auto* cell = refPtr->GetParentCell();
        const auto pos = refPtr->GetPosition();
        auto* root3d = refPtr->Get3D();
        logger::info(
            "[SceneScanner] Crosshair diag: ref={:#010x} '{}' cell={:#010x} pos=({:.0f},{:.0f},{:.0f}) has3D={} culled={}",
            refPtr->GetFormID(),
            refPtr->GetName() ? refPtr->GetName() : "",
            cell ? cell->GetFormID() : 0u,
            pos.x,
            pos.y,
            pos.z,
            root3d != nullptr,
            root3d ? root3d->GetAppCulled() : false);

        if (!root3d) {
            return;
        }

        std::vector<RE::NiPointer<RE::NiAVObject>> stack;
        stack.emplace_back(root3d);
        std::unordered_set<const void*> loggedTextures;
        std::uint32_t loggedCount = 0;

        auto inspectTex = [&](RE::NiSourceTexture* src, const char* slot) {
            if (!src || !src->rendererTexture || !src->rendererTexture->texture || loggedCount >= 6u) {
                return;
            }
            auto* tex2d = reinterpret_cast<ID3D11Texture2D*>(src->rendererTexture->texture);
            if (!loggedTextures.insert(tex2d).second) {
                return;
            }
            bool srvMatchesTex = true;
            if (auto* srv = reinterpret_cast<ID3D11ShaderResourceView*>(src->rendererTexture->resourceView)) {
                Microsoft::WRL::ComPtr<ID3D11Resource> res;
                srv->GetResource(&res);
                srvMatchesTex = (res.Get() == static_cast<ID3D11Resource*>(tex2d));
            }
            const auto diag = manager.GetTextureDiagInfo(tex2d);
            if (diag) {
                logger::info(
                    "[SceneScanner]   tex[{}] '{}' srvMatch={} | id={} {}x{} mappedMip={} targetMip={} minLod={:.2f} reqPx={:.0f} seen={} init={} ver={} fail={} excl={} inFlight={}",
                    slot,
                    src->name.empty() ? diag->ddsPath.c_str() : src->name.c_str(),
                    srvMatchesTex,
                    diag->entryId,
                    diag->width,
                    diag->height,
                    diag->mappedTopMip,
                    diag->targetMip,
                    diag->currentMinLod,
                    diag->passMaxRequiredPx,
                    diag->seenThisPass,
                    diag->initializedOnGpu,
                    diag->ddsVerified,
                    diag->ddsVerifyFailed,
                    diag->excluded,
                    diag->readInFlight);
            } else {
                logger::info(
                    "[SceneScanner]   tex[{}] '{}' srvMatch={} | NOT tracked by TiledTextureManager (ptr={:p})",
                    slot,
                    src->name.c_str(),
                    srvMatchesTex,
                    static_cast<const void*>(tex2d));
            }
            ++loggedCount;
        };

        while (!stack.empty() && loggedCount < 6u) {
            auto obj = std::move(stack.back());
            stack.pop_back();
            if (!obj) {
                continue;
            }
            if (auto* geom = obj->AsGeometry()) {
                if (auto* sp = geom->GetGeometryRuntimeData().shaderProperty.get(); sp && sp->material) {
                    if (sp->material->GetType() == RE::BSShaderMaterial::Type::kLighting) {
                        auto* lmat = static_cast<RE::BSLightingShaderMaterialBase*>(sp->material);
                        inspectTex(lmat->diffuseTexture.get(), "diffuse");
                        inspectTex(lmat->normalTexture.get(), "normal");
                    } else if (sp->material->GetType() == RE::BSShaderMaterial::Type::kEffect) {
                        auto* emat = static_cast<RE::BSEffectShaderMaterial*>(sp->material);
                        inspectTex(emat->sourceTexture.get(), "effect");
                    }
                }
            } else if (auto* node = obj->AsNode()) {
                for (const auto& childPtr : node->GetChildren()) {
                    if (auto* child = childPtr.get()) {
                        stack.emplace_back(child);
                    }
                }
            }
        }
    }
}
