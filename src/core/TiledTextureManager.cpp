#include "core/TiledTextureManager.h"

#include "core/GpuMemory.h"
#include "core/TexelDensity.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace stt
{
    namespace
    {
        // {6D8B4C93-4A72-4F55-9B3C-17C2E45F89A1}
        constexpr GUID kDestroySentinelGuid = {
            0x6d8b4c93, 0x4a72, 0x4f55, { 0x9b, 0x3c, 0x17, 0xc2, 0xe4, 0x5f, 0x89, 0xa1 }
        };

        // Keep freed/relocated tiles fenced for at least 8 frames AND until a hardware
        // D3D11_QUERY_EVENT confirms GPU retirement (safely exceeding DLSS-G's
        // SetMaximumFrameLatency=4 + generated frames and Alt-Tab stalls).
        constexpr std::uint64_t kTileReclaimFenceFrames = 8;
        constexpr std::uint64_t kTrimShrinkCooldownFrames = 120;
        constexpr std::uint64_t kCompactPostPromoCooldownFrames = 120;
        constexpr std::uint32_t kMaxTrimChunksPerStep = 2;

        class DestroySentinel final : public IUnknown
        {
        public:
            DestroySentinel(
                std::shared_ptr<std::function<void(std::uint64_t)>> onDestroy,
                std::uint64_t entryId)
                : m_onDestroy(std::move(onDestroy))
                , m_entryId(entryId)
            {
            }

            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
            {
                if (!ppvObject) {
                    return E_POINTER;
                }
                if (riid == __uuidof(IUnknown)) {
                    *ppvObject = static_cast<IUnknown*>(this);
                    AddRef();
                    return S_OK;
                }
                *ppvObject = nullptr;
                return E_NOINTERFACE;
            }

            ULONG STDMETHODCALLTYPE AddRef() override
            {
                return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
            }

            void Arm() noexcept
            {
                m_armed.store(true, std::memory_order_release);
            }

            ULONG STDMETHODCALLTYPE Release() override
            {
                const auto remaining = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
                if (remaining == 0) {
                    if (m_armed.load(std::memory_order_acquire) && m_onDestroy && *m_onDestroy) {
                        (*m_onDestroy)(m_entryId);
                    }
                    delete this;
                    return 0;
                }
                return static_cast<ULONG>(remaining);
            }

        private:
            std::atomic<std::uint32_t> m_refCount{ 1 };
            std::atomic<bool> m_armed{ false };
            std::shared_ptr<std::function<void(std::uint64_t)>> m_onDestroy;
            std::uint64_t m_entryId = 0;
        };

        std::uint64_t ComputeMappedLogicalBytes(
            DXGI_FORMAT format,
            std::uint32_t width,
            std::uint32_t height,
            std::uint32_t mipLevels,
            std::uint32_t mappedTopMip) noexcept
        {
            std::uint64_t total = 0;
            for (std::uint32_t m = mappedTopMip; m < mipLevels; ++m) {
                total += ComputeMipLayout(format, width, height, m, 0).byteSize;
            }
            return total;
        }
    }

    TiledTextureManager::TiledTextureManager()
        : m_lifetimeHub(std::make_shared<LifetimeHub>())
    {
    }

    TiledTextureManager::~TiledTextureManager()
    {
        Shutdown();
    }

    bool TiledTextureManager::Initialize(
        ID3D11Device* device,
        ID3D11DeviceContext* immediateContext,
        const Config& config,
        std::shared_ptr<IDDSFileReader> reader)
    {
        Shutdown();
        m_shutdown.store(false, std::memory_order_release);
        m_deviceRemoved.store(false, std::memory_order_release);
        m_lifetimeHub = std::make_shared<LifetimeHub>();
        m_config = config;
        m_reader = std::move(reader);
        m_streamingEnabled.store(config.enabled && !config.compatibilityProbeOnly, std::memory_order_release);
        m_renderThreadId.store(::GetCurrentThreadId(), std::memory_order_relaxed);

        if (!device || !immediateContext) {
            return false;
        }

        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&m_device2))) || !m_device2 ||
            FAILED(immediateContext->QueryInterface(IID_PPV_ARGS(&m_context2))) || !m_context2) {
            spdlog::warn("[TiledTextures] ID3D11Device2/ID3D11DeviceContext2 unavailable; tiled streaming disabled");
            return false;
        }

        D3D11_FEATURE_DATA_D3D11_OPTIONS1 opts1{};
        if (FAILED(m_device2->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS1, &opts1, sizeof(opts1))) ||
            opts1.TiledResourcesTier == D3D11_TILED_RESOURCES_NOT_SUPPORTED) {
            spdlog::warn("[TiledTextures] GPU/driver does not support D3D11.2 Tiled Resources; streaming disabled");
            m_device2.Reset();
            m_context2.Reset();
            return false;
        }

        m_tiledTier = opts1.TiledResourcesTier;
        m_supported = true;

        // Auto-size tile pool budget from adapter dedicated VRAM when poolBudgetMB == 0,
        // and retain IDXGIAdapter3 + adapter LUID for live DXGI/D3DKMT VRAM-reserve monitoring.
        m_dxgiAdapter3.Reset();
        m_hasAdapterLuid = false;
        std::uint64_t dedicatedVram = 0;
        {
            Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
            Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
            if (SUCCEEDED(m_device2->QueryInterface(IID_PPV_ARGS(&dxgiDev))) &&
                SUCCEEDED(dxgiDev->GetAdapter(&adapter)) && adapter) {
                (void)adapter.As(&m_dxgiAdapter3);
                DXGI_ADAPTER_DESC desc{};
                if (SUCCEEDED(adapter->GetDesc(&desc))) {
                    m_adapterLuid = desc.AdapterLuid;
                    m_hasAdapterLuid = true;
                    if (const auto kmt = gpu_memory::QueryDedicatedVram(desc.AdapterLuid); kmt && kmt->adapterLimit > 0) {
                        dedicatedVram = kmt->adapterLimit;
                    } else {
                        dedicatedVram = static_cast<std::uint64_t>(desc.DedicatedVideoMemory);
                    }
                }
            }
        }
        std::uint32_t budgetMB = m_config.poolBudgetMB;
        if (budgetMB == 0) {
            budgetMB = ComputeAutoPoolBudgetMB(dedicatedVram);
        }

        m_tilePool.Initialize(m_device2.Get(), m_context2.Get(), budgetMB, m_config.chunkSizeMB);
        m_cachedPoolBudgetTiles.store(m_tilePool.GetStats().budgetTiles, std::memory_order_relaxed);
        m_cachedPoolUsedTiles.store(0, std::memory_order_relaxed);
        m_reservedInitTiles = 0;
        m_lastPassEndElapsed = 0.0;
        m_lastPassDurationSec = 0.0;
        m_lastVramPollElapsed = -10.0;
        m_lastReserveStateChangeElapsed = -60.0;
        m_vramReserveEngaged.store(m_config.vramReserveMB == 0, std::memory_order_release);
        UpdateVramReserveState(/*forceQuery=*/true);

        // Start background DDS reader worker pool (disabled in CompatibilityProbeOnly mode).
        const std::uint32_t numWorkers = m_config.compatibilityProbeOnly
            ? 0u
            : std::clamp<std::uint32_t>(m_config.workerThreads, 1u, 8u);
        m_workers.reserve(numWorkers);
        for (std::uint32_t i = 0; i < numWorkers; ++i) {
            m_workers.emplace_back([this] { WorkerLoop(); });
        }

        spdlog::info(
            "[TiledTextures] Initialized D3D11.2 Tiled Resources (Tier {}), poolBudget={} MiB, chunk={} MiB, workers={}, probeOnly={}",
            static_cast<int>(m_tiledTier),
            budgetMB,
            m_config.chunkSizeMB,
            numWorkers,
            m_config.compatibilityProbeOnly);
        return true;
    }

    void TiledTextureManager::Shutdown()
    {
        {
            std::scoped_lock lk(m_workerMutex);
            m_shutdown.store(true, std::memory_order_release);
            m_workerCv.notify_all();
        }
        for (auto& t : m_workers) {
            if (t.joinable()) {
                t.join();
            }
        }
        m_workers.clear();

        if (m_lifetimeHub) {
            std::scoped_lock lk(m_lifetimeHub->mutex);
            m_lifetimeHub->managerAlive = false;
            m_lifetimeHub->destroyedIds.clear();
        }

        {
            std::scoped_lock gpuLk(m_gpuMutex);
            {
                std::scoped_lock lk(m_entriesMutex);
                m_entries.clear();
                m_ptrToId.clear();
                m_fadingEntryIds.clear();
                m_destroyProbeIds.clear();
                m_destroyProbeCursor = 0;
                m_reservedInitTiles = 0;
            }
            m_readDispatchDirty.store(true, std::memory_order_release);
            m_nextReadRetryFrame = UINT64_MAX;
            m_lastEvictionEvalElapsed = -10.0;
            m_evictionBacklog = false;
            {
                std::scoped_lock lk(m_pendingInitMutex);
                m_pendingInits.clear();
            }
            {
                std::scoped_lock lk(m_workerMutex);
                m_readQueue.clear();
            }
            {
                std::scoped_lock lk(m_completedMutex);
                m_completedReads.clear();
                m_completedReadBytes.store(0, std::memory_order_release);
            }

            m_gpuFences.clear();
            m_freeGpuQueries.clear();
            m_gpuCompletedFrame = 0;
            m_lastFencedFrame = 0;
            m_lastTrimFrame = 0;
            m_compactScratchBuffer.Reset();
            m_compactScratchTiles = 0;
            m_tilePool.Reset();
            m_cachedPoolUsedTiles.store(0, std::memory_order_relaxed);
            m_cachedPoolBudgetTiles.store(0, std::memory_order_relaxed);
            m_dxgiAdapter3.Reset();
            m_hasAdapterLuid = false;
            m_lastVramSnapshot = {};
            m_lastVramPollElapsed = -10.0;
            m_lastReserveStateChangeElapsed = -60.0;
            m_vramReserveEngaged.store(true, std::memory_order_release);
            m_lastPassPinnedCount.store(0, std::memory_order_relaxed);
            m_context2.Reset();
            m_device2.Reset();
        }
        m_reader.reset();
        m_supported = false;
    }

    bool TiledTextureManager::IsCandidateForTiled(
        const D3D11_TEXTURE2D_DESC* desc,
        const D3D11_SUBRESOURCE_DATA* initialData) const noexcept
    {
        return desc && initialData && IsCandidateDesc(*desc);
    }

    bool TiledTextureManager::IsCandidateDesc(const D3D11_TEXTURE2D_DESC& desc) const noexcept
    {
        if (!m_supported || !m_config.enabled || m_deviceRemoved.load(std::memory_order_acquire)) {
            return false;
        }
        if (desc.ArraySize != 1 || desc.SampleDesc.Count != 1 || desc.MipLevels <= 1) {
            return false;
        }
        if (desc.BindFlags != D3D11_BIND_SHADER_RESOURCE) {
            return false;
        }
        if (desc.Usage != D3D11_USAGE_IMMUTABLE && desc.Usage != D3D11_USAGE_DEFAULT) {
            return false;
        }
        if (desc.CPUAccessFlags != 0 || desc.MiscFlags != 0) {
            return false;
        }
        const std::uint32_t maxDim = std::max(desc.Width, desc.Height);
        if (maxDim < m_config.minStreamDimension) {
            return false;
        }
        if (!IsTiledStreamingFormat(desc.Format)) {
            return false;
        }
        // D3D11 tiled textures require dimensions to be multiples of the format block size (4 for BC).
        const auto layout = GetFormatLayout(desc.Format);
        if (layout.blockCompressed && ((desc.Width % 4u) != 0 || (desc.Height % 4u) != 0)) {
            return false;
        }
        return true;
    }

    std::uint32_t TiledTextureManager::ComputeAlwaysResidentMip(
        std::uint32_t width,
        std::uint32_t height,
        std::uint32_t numStandardMips,
        std::uint32_t numTilesForPackedMips) const noexcept
    {
        if (numStandardMips == 0) {
            return 0;
        }
        const std::uint32_t maxDim = std::max(width, height);
        for (std::uint32_t m = 0; m < numStandardMips; ++m) {
            const std::uint32_t dim = std::max<std::uint32_t>(1u, maxDim >> m);
            if (dim <= m_config.minResidentDimension) {
                return m;
            }
        }
        // If there is a packed mip tail, it holds mips [numStandardMips .. mipLevels - 1].
        // For truncated mip chains with no packed tail (NumTilesForPackedMips == 0), keep at least
        // the coarsest standard mip (numStandardMips - 1) resident so the texture is never unmapped.
        return numTilesForPackedMips > 0u ? numStandardMips : (numStandardMips - 1u);
    }

    std::uint32_t TiledTextureManager::ComputeMinAllowedMip(
        std::uint32_t width,
        std::uint32_t height,
        std::uint32_t alwaysResidentMip) const noexcept
    {
        if (m_config.maxResidentDimension == 0) {
            return 0;
        }
        const std::uint32_t maxDim = std::max(width, height);
        for (std::uint32_t m = 0; m < alwaysResidentMip; ++m) {
            const std::uint32_t dim = std::max<std::uint32_t>(1u, maxDim >> m);
            if (dim <= m_config.maxResidentDimension) {
                return m;
            }
        }
        return alwaysResidentMip;
    }

    bool TiledTextureManager::AttachDestroySentinel(ID3D11Texture2D* tex, std::uint64_t entryId)
    {
        if (!tex) {
            return false;
        }
        auto hub = m_lifetimeHub;
        auto cb = std::make_shared<std::function<void(std::uint64_t)>>([hub](std::uint64_t id) {
            std::scoped_lock lk(hub->mutex);
            if (hub->managerAlive) {
                hub->destroyedIds.push_back(id);
            }
        });
        auto* sentinel = new DestroySentinel(std::move(cb), entryId);
        const HRESULT hr = tex->SetPrivateDataInterface(kDestroySentinelGuid, sentinel);
        if (SUCCEEDED(hr)) {
            sentinel->Arm();
        }
        sentinel->Release(); // On success, texture now owns the sole reference; on failure, unarmed sentinel deletes cleanly.
        return SUCCEEDED(hr);
    }

    bool TiledTextureManager::TryCreateTiledTexture(
        CreateTexture2DFn originalCreateTexture2D,
        ID3D11Device* device,
        const D3D11_TEXTURE2D_DESC* desc,
        const D3D11_SUBRESOURCE_DATA* initialData,
        ID3D11Texture2D** ppTexture2D,
        std::string_view knownDdsPath,
        const DDSHeaderInfo* knownDdsHeader,
        bool forceInitialFullRes,
        FrameCommitLockFn frameCommitLock)
    {
        if (!originalCreateTexture2D || !device || !desc || !initialData || !ppTexture2D) {
            return false;
        }
        if (!IsCandidateDesc(*desc)) {
            m_totalSkipped.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        {
            std::scoped_lock cfgLk(m_entriesMutex);
            if ((!knownDdsPath.empty() && m_config.IsExcludedPath(knownDdsPath)) ||
                m_config.ShouldExcludeComplexGrass(knownDdsPath, desc->Width, desc->Height)) {
                m_totalSkipped.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }

        // Verify device supports tiled resources for this exact format.
        UINT formatSupport = 0;
        if (FAILED(device->CheckFormatSupport(desc->Format, &formatSupport)) ||
            (formatSupport & D3D11_FORMAT_SUPPORT_TEXTURE2D) == 0 ||
            (formatSupport & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) == 0) {
            m_totalSkipped.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        D3D11_TEXTURE2D_DESC tiledDesc = *desc;
        tiledDesc.Usage = D3D11_USAGE_DEFAULT;
        tiledDesc.MiscFlags = D3D11_RESOURCE_MISC_TILED | D3D11_RESOURCE_MISC_RESOURCE_CLAMP;

        ID3D11Texture2D* tiledTex = nullptr;
        const HRESULT hr = originalCreateTexture2D(device, &tiledDesc, nullptr, &tiledTex);
        if (FAILED(hr) || !tiledTex) {
            m_totalSkipped.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        // Query hardware tiling layout (free-threaded in D3D11.2).
        UINT totalTiles = 0;
        D3D11_PACKED_MIP_DESC packedDesc{};
        D3D11_TILE_SHAPE tileShape{};
        UINT subresourceCount = tiledDesc.MipLevels;
        std::vector<D3D11_SUBRESOURCE_TILING> tilings(subresourceCount);
        m_device2->GetResourceTiling(
            tiledTex,
            &totalTiles,
            &packedDesc,
            &tileShape,
            &subresourceCount,
            0,
            tilings.data());

        if (totalTiles == 0 || packedDesc.NumStandardMips == 0) {
            // Texture fits entirely in packed mips (no benefit to streaming); fall back to normal texture.
            tiledTex->Release();
            m_totalSkipped.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        auto entry = std::make_unique<TiledTextureEntry>();
        entry->texture = tiledTex;
        entry->textureRef = tiledTex; // Strong ref keeps ID3D11Texture2D alive until render-thread refcount probe sees rc==1
        entry->width = tiledDesc.Width;
        entry->height = tiledDesc.Height;
        entry->mipLevels = tiledDesc.MipLevels;
        entry->format = tiledDesc.Format;
        entry->fullChainBytes = ComputeMipChainBytes(tiledDesc.Format, tiledDesc.Width, tiledDesc.Height, tiledDesc.MipLevels);
        entry->packedMipDesc = packedDesc;
        entry->standardMips.resize(packedDesc.NumStandardMips);
        for (UINT m = 0; m < packedDesc.NumStandardMips; ++m) {
            entry->standardMips[m].tiling = tilings[m];
        }
        bool probeOnly = false;
        std::uint32_t vramReserveMB = 0;
        {
            std::scoped_lock cfgLk(m_entriesMutex);
            probeOnly = m_config.compatibilityProbeOnly;
            vramReserveMB = m_config.vramReserveMB;
            entry->alwaysResidentMip = ComputeAlwaysResidentMip(
                tiledDesc.Width, tiledDesc.Height, packedDesc.NumStandardMips, packedDesc.NumTilesForPackedMips);
            entry->minAllowedMip = ComputeMinAllowedMip(tiledDesc.Width, tiledDesc.Height, entry->alwaysResidentMip);
            if (!knownDdsPath.empty()) {
                entry->ddsPath = NormalizeTexturePath(knownDdsPath);
                entry->excluded = m_config.IsExcludedPath(entry->ddsPath);
            }
        }
        entry->lastNeededHighTime = m_elapsedSecondsAtomic.load(std::memory_order_relaxed);

        // Compute full-res tile count upfront so VRAM-reserve mode can keep newly loaded textures full-res
        // while free VRAM is abundant and the tile pool still has comfortable headroom (< 75%).
        std::uint32_t fullResTiles = packedDesc.NumTilesForPackedMips;
        for (UINT m = entry->minAllowedMip; m < packedDesc.NumStandardMips; ++m) {
            fullResTiles +=
                tilings[m].WidthInTiles * tilings[m].HeightInTiles * std::max<UINT>(1u, tilings[m].DepthInTiles);
        }
        const bool reserveDisengagedWithHeadroom =
            (vramReserveMB > 0u) &&
            !m_vramReserveEngaged.load(std::memory_order_relaxed) &&
            ((m_cachedPoolUsedTiles.load(std::memory_order_relaxed) + fullResTiles) * 4u <
             m_cachedPoolBudgetTiles.load(std::memory_order_relaxed) * 3u);
        const bool allowLoadCap =
            m_streamingEnabled.load(std::memory_order_relaxed) &&
            !forceInitialFullRes &&
            !reserveDisengagedWithHeadroom;

        // If a known path (and optionally already-parsed header from load-time capture) is provided,
        // skip uploading top mips right away (saving VRAM & upload time on load!). Otherwise start with
        // all allowed mips resident until BindTexturePath + DDS verification completes.
        std::uint32_t initialTopMip = entry->minAllowedMip;
        if (!entry->ddsPath.empty() && !entry->excluded && !probeOnly) {
            if (knownDdsHeader != nullptr) {
                if (knownDdsHeader->width == entry->width &&
                    knownDdsHeader->height == entry->height &&
                    knownDdsHeader->mipCount == entry->mipLevels &&
                    AreFormatsCompatible(knownDdsHeader->format, entry->format)) {
                    entry->ddsHeader = *knownDdsHeader;
                    entry->ddsVerified = true;
                    entry->ddsVerifyRequested = true;
                    m_totalLoadCaptured.fetch_add(1, std::memory_order_relaxed);
                    if (allowLoadCap) {
                        initialTopMip = entry->alwaysResidentMip;
                    }
                }
            } else if (m_reader) {
                if (auto hdr = m_reader->ReadHeader(entry->ddsPath)) {
                    if (hdr->width == entry->width &&
                        hdr->height == entry->height &&
                        hdr->mipCount == entry->mipLevels &&
                        AreFormatsCompatible(hdr->format, entry->format)) {
                        entry->ddsHeader = std::move(*hdr);
                        entry->ddsVerified = true;
                        entry->ddsVerifyRequested = true;
                        m_totalLoadCaptured.fetch_add(1, std::memory_order_relaxed);
                        if (allowLoadCap) {
                            initialTopMip = entry->alwaysResidentMip;
                        }
                    }
                }
            }
        }
        if (probeOnly || entry->excluded) {
            initialTopMip = 0;
        }
        if (initialTopMip >= tiledDesc.MipLevels) {
            initialTopMip = tiledDesc.MipLevels - 1u;
        }

        entry->mappedTopMip = initialTopMip;
        entry->targetMip = initialTopMip;
        entry->currentMinLod = static_cast<float>(initialTopMip);

        // Pre-compute initial tile requirement and reserve budget BEFORE exposing tiledTex to the caller.
        // If the pool would exceed its budget (e.g. in probeOnly mode on a huge modlist), fall back cleanly
        // to Skyrim's normal CreateTexture2D instead of ever leaving an unmapped/black tiled texture.
        std::uint32_t neededInitialTiles = packedDesc.NumTilesForPackedMips;
        for (UINT m = initialTopMip; m < packedDesc.NumStandardMips; ++m) {
            neededInitialTiles +=
                tilings[m].WidthInTiles * tilings[m].HeightInTiles * std::max<UINT>(1u, tilings[m].DepthInTiles);
        }
        if (neededInitialTiles == 0u) {
            tiledTex->Release();
            m_totalSkipped.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        // Copy only the mips we intend to upload initially (packed tail + [initialTopMip .. mipLevels-1]).
        PendingInit initPacket{};
        initPacket.initialTopMip = initialTopMip;
        initPacket.reservedTiles = neededInitialTiles;
        initPacket.mips.reserve(tiledDesc.MipLevels - initialTopMip);
        for (UINT m = initialTopMip; m < tiledDesc.MipLevels; ++m) {
            const auto ml = ComputeMipLayout(tiledDesc.Format, tiledDesc.Width, tiledDesc.Height, m, 0);
            const auto& src = initialData[m];
            if (!src.pSysMem || ml.byteSize == 0) {
                tiledTex->Release();
                m_totalSkipped.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            InitialMipUpload upload{};
            upload.mipIndex = m;
            upload.rowPitch = src.SysMemPitch > 0 ? src.SysMemPitch : ml.rowPitch;
            upload.slicePitch = src.SysMemSlicePitch > 0 ? src.SysMemSlicePitch : ml.slicePitch;
            // Copy tightly row-by-row if caller supplied padded SysMemPitch.
            const std::uint32_t rows = GetFormatLayout(tiledDesc.Format).blockCompressed
                ? std::max<std::uint32_t>(1u, (ml.height + 3u) / 4u)
                : ml.height;
            const std::size_t copyBytes = static_cast<std::size_t>(ml.rowPitch) * rows;
            upload.bytes.resize(copyBytes);
            const auto* srcBytes = static_cast<const std::uint8_t*>(src.pSysMem);
            if (upload.rowPitch == ml.rowPitch) {
                std::memcpy(upload.bytes.data(), srcBytes, copyBytes);
            } else {
                for (std::uint32_t r = 0; r < rows; ++r) {
                    std::memcpy(
                        upload.bytes.data() + static_cast<std::size_t>(r) * ml.rowPitch,
                        srcBytes + static_cast<std::size_t>(r) * upload.rowPitch,
                        ml.rowPitch);
                }
                upload.rowPitch = ml.rowPitch;
                upload.slicePitch = static_cast<std::uint32_t>(copyBytes);
            }
            initPacket.mips.push_back(std::move(upload));
        }

        const bool syncInit =
            !m_deferAllGpuInits.load(std::memory_order_acquire) &&
            (::GetCurrentThreadId() == m_renderThreadId.load(std::memory_order_relaxed));

        std::uint64_t entryId = 0;
        if (syncInit) {
            std::scoped_lock gpuLk(m_gpuMutex);
            std::scoped_lock entriesLk(m_entriesMutex);
            const auto poolStats = m_tilePool.GetStats();
            const std::uint32_t used = poolStats.liveTiles + poolStats.pendingFreeTiles + m_reservedInitTiles;
            if (neededInitialTiles > poolStats.budgetTiles ||
                (m_config.compatibilityProbeOnly && used + neededInitialTiles > poolStats.budgetTiles)) {
                tiledTex->Release();
                m_totalSkipped.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            entryId = m_nextEntryId++;
            entry->id = entryId;
            if (!AttachDestroySentinel(tiledTex, entryId)) {
                tiledTex->Release();
                m_totalSkipped.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            TiledTextureEntry* rawEntry = entry.get();
            m_ptrToId[tiledTex] = entryId;
            m_entries.emplace(entryId, std::move(entry));
            initPacket.entryId = entryId;

            if (!InitializeEntryOnGpu(*rawEntry, initPacket)) {
                m_ptrToId.erase(tiledTex);
                m_entries.erase(entryId);
                tiledTex->Release();
                m_totalSkipped.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            const auto afterStats = m_tilePool.GetStats();
            m_cachedPoolUsedTiles.store(afterStats.liveTiles + afterStats.pendingFreeTiles, std::memory_order_relaxed);
        } else {
            struct DeferredCommitCtx
            {
                TiledTextureManager* self;
                ID3D11Texture2D* tiledTex;
                std::unique_ptr<TiledTextureEntry>* entry;
                PendingInit* initPacket;
                std::uint32_t neededInitialTiles;
                std::uint64_t* entryIdOut;
            };
            DeferredCommitCtx commitCtx{ this, tiledTex, &entry, &initPacket, neededInitialTiles, &entryId };
            auto doCommit = [](void* rawCtx) -> bool {
                auto& c = *static_cast<DeferredCommitCtx*>(rawCtx);
                std::uint64_t id = 0;
                {
                    std::scoped_lock entriesLk(c.self->m_entriesMutex);
                    const std::uint32_t used =
                        c.self->m_cachedPoolUsedTiles.load(std::memory_order_relaxed) + c.self->m_reservedInitTiles;
                    const std::uint32_t budget = c.self->m_cachedPoolBudgetTiles.load(std::memory_order_relaxed);
                    if (used + c.neededInitialTiles > budget) {
                        return false;
                    }
                    id = c.self->m_nextEntryId++;
                    if (!c.self->AttachDestroySentinel(c.tiledTex, id)) {
                        return false;
                    }
                    (*c.entry)->id = id;
                    (*c.entry)->reservedTiles = c.neededInitialTiles;
                    c.self->m_reservedInitTiles += c.neededInitialTiles;
                    c.self->m_ptrToId[c.tiledTex] = id;
                    c.self->m_entries.emplace(id, std::move(*c.entry));
                }
                c.initPacket->entryId = id;
                c.initPacket->textureRef = c.tiledTex; // Keep alive until DrainPendingInits finishes GPU upload
                {
                    std::scoped_lock pendingLk(c.self->m_pendingInitMutex);
                    c.self->m_pendingInits.push_back(std::move(*c.initPacket));
                }
                *c.entryIdOut = id;
                return true;
            };

            // Acquire the render-frame mutex strictly around committing m_pendingInits so this loader
            // cannot return an uninitialized Tier-1 tiled texture mid-frame after Renderer::Begin has
            // already drained m_pendingInits for the current frame.
            const bool committed = frameCommitLock ? frameCommitLock(doCommit, &commitCtx) : doCommit(&commitCtx);
            if (!committed) {
                tiledTex->Release();
                m_totalSkipped.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }

        *ppTexture2D = tiledTex;
        m_totalCreatedTiled.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    bool TiledTextureManager::MapPackedTail(
        TiledTextureEntry& entry,
        TileAllocation& allocation,
        bool noOverwrite,
        bool* outAnySpanMapped)
    {
        if (outAnySpanMapped) {
            *outAnySpanMapped = false;
        }
        if (entry.packedMipDesc.NumTilesForPackedMips == 0 || allocation.spans.empty()) {
            return true;
        }
        ID3D11Buffer* poolBuf = m_tilePool.GetPoolBuffer();
        if (!poolBuf) {
            return false;
        }

        // Submit all spans for the packed tail in a single atomic UpdateTileMappings call
        // so partial-span failures cannot leave the subresource half-remapped.
        const std::size_t rangeCount = allocation.spans.size();
        std::vector<UINT> rangeFlags(rangeCount, 0u);
        std::vector<UINT> poolStarts(rangeCount, 0u);
        std::vector<UINT> tileCounts(rangeCount, 0u);
        std::uint32_t totalTiles = 0;
        for (std::size_t i = 0; i < rangeCount; ++i) {
            poolStarts[i] = allocation.spans[i].startTile;
            tileCounts[i] = allocation.spans[i].tileCount;
            totalTiles += allocation.spans[i].tileCount;
        }

        D3D11_TILED_RESOURCE_COORDINATE coord{};
        coord.X = 0;
        coord.Y = 0;
        coord.Z = 0;
        coord.Subresource = entry.packedMipDesc.NumStandardMips;

        D3D11_TILE_REGION_SIZE region{};
        region.NumTiles = totalTiles;
        region.bUseBox = FALSE;

        const UINT mapFlags = noOverwrite ? D3D11_TILE_MAPPING_NO_OVERWRITE : 0u;
        if (FAILED(m_context2->UpdateTileMappings(
                entry.texture,
                1,
                &coord,
                &region,
                poolBuf,
                static_cast<UINT>(rangeCount),
                rangeFlags.data(),
                poolStarts.data(),
                tileCounts.data(),
                mapFlags))) {
            return false;
        }

        if (outAnySpanMapped) {
            *outAnySpanMapped = totalTiles > 0;
        }
        entry.packedTailAllocation = std::move(allocation);
        entry.packedTailMapped = true;
        return true;
    }

    bool TiledTextureManager::MapStandardMip(
        TiledTextureEntry& entry,
        std::uint32_t mipIndex,
        TileAllocation& allocation,
        bool noOverwrite,
        bool* outAnySpanMapped)
    {
        if (outAnySpanMapped) {
            *outAnySpanMapped = false;
        }
        if (mipIndex >= entry.standardMips.size() || allocation.spans.empty()) {
            return false;
        }
        ID3D11Buffer* poolBuf = m_tilePool.GetPoolBuffer();
        if (!poolBuf) {
            return false;
        }

        auto& ms = entry.standardMips[mipIndex];
        const std::size_t rangeCount = allocation.spans.size();
        std::vector<UINT> rangeFlags(rangeCount, 0u);
        std::vector<UINT> poolStarts(rangeCount, 0u);
        std::vector<UINT> tileCounts(rangeCount, 0u);
        std::uint32_t totalTiles = 0;
        for (std::size_t i = 0; i < rangeCount; ++i) {
            poolStarts[i] = allocation.spans[i].startTile;
            tileCounts[i] = allocation.spans[i].tileCount;
            totalTiles += allocation.spans[i].tileCount;
        }

        D3D11_TILED_RESOURCE_COORDINATE coord{};
        coord.X = 0;
        coord.Y = 0;
        coord.Z = 0;
        coord.Subresource = mipIndex;

        D3D11_TILE_REGION_SIZE region{};
        region.NumTiles = totalTiles;
        region.bUseBox = FALSE;

        const UINT mapFlags = noOverwrite ? D3D11_TILE_MAPPING_NO_OVERWRITE : 0u;
        if (FAILED(m_context2->UpdateTileMappings(
                entry.texture,
                1,
                &coord,
                &region,
                poolBuf,
                static_cast<UINT>(rangeCount),
                rangeFlags.data(),
                poolStarts.data(),
                tileCounts.data(),
                mapFlags))) {
            return false;
        }

        if (outAnySpanMapped) {
            *outAnySpanMapped = totalTiles > 0;
        }
        ms.allocation = std::move(allocation);
        ms.mapped = true;
        return true;
    }

    bool TiledTextureManager::UnmapStandardMip(TiledTextureEntry& entry, std::uint32_t mipIndex)
    {
        if (mipIndex >= entry.standardMips.size()) {
            return false;
        }
        auto& ms = entry.standardMips[mipIndex];
        if (!ms.mapped) {
            return true;
        }
        const std::uint32_t mipTiles = ms.tiling.WidthInTiles * ms.tiling.HeightInTiles * std::max<UINT>(1u, ms.tiling.DepthInTiles);
        if (!entry.destroyed.load(std::memory_order_acquire) && entry.texture && mipTiles > 0) {
            D3D11_TILED_RESOURCE_COORDINATE coord{};
            coord.X = 0;
            coord.Y = 0;
            coord.Z = 0;
            coord.Subresource = mipIndex;

            D3D11_TILE_REGION_SIZE region{};
            region.NumTiles = mipTiles;
            region.bUseBox = FALSE;

            UINT rangeFlag = D3D11_TILE_RANGE_NULL;
            UINT rangeCount = mipTiles;

            const HRESULT hr = m_context2->UpdateTileMappings(
                entry.texture,
                1,
                &coord,
                &region,
                // Must name the pool the texture is already mapped to: a different or null pool clears ALL its mappings.
                m_tilePool.GetPoolBuffer(),
                1,
                &rangeFlag,
                nullptr,
                &rangeCount,
                0);
            if (FAILED(hr)) {
                if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
                    m_deviceRemoved.store(true, std::memory_order_release);
                }
                return false;
            }
        }

        m_tilePool.ScheduleFree(std::move(ms.allocation), m_frameIndex + kTileReclaimFenceFrames);
        ms.allocation = {};
        ms.mapped = false;
        return true;
    }

    bool TiledTextureManager::InitializeEntryOnGpu(TiledTextureEntry& entry, const PendingInit& init)
    {
        if (entry.destroyed.load(std::memory_order_acquire) || !entry.texture) {
            return false;
        }

        auto rollbackPartialInit = [&]() {
            for (std::uint32_t m = 0; m < entry.standardMips.size(); ++m) {
                auto& ms = entry.standardMips[m];
                if (!ms.mapped) {
                    continue;
                }
                if (!UnmapStandardMip(entry, m)) {
                    // Unmap failed: keep ownership quarantined until texture destruction so tiles cannot alias.
                    entry.quarantinedAllocations.push_back(std::move(ms.allocation));
                    ms.allocation = {};
                    ms.mapped = false;
                }
            }
            if (entry.packedTailMapped) {
                bool unmapOk = true;
                if (!entry.destroyed.load(std::memory_order_acquire) && entry.texture &&
                    entry.packedMipDesc.NumTilesForPackedMips > 0) {
                    D3D11_TILED_RESOURCE_COORDINATE coord{};
                    coord.Subresource = entry.packedMipDesc.NumStandardMips;
                    D3D11_TILE_REGION_SIZE region{};
                    region.NumTiles = entry.packedMipDesc.NumTilesForPackedMips;
                    region.bUseBox = FALSE;
                    UINT rangeFlag = D3D11_TILE_RANGE_NULL;
                    UINT rangeCount = entry.packedMipDesc.NumTilesForPackedMips;
                    const HRESULT hr = m_context2->UpdateTileMappings(
                        entry.texture,
                        1,
                        &coord,
                        &region,
                        m_tilePool.GetPoolBuffer(),
                        1,
                        &rangeFlag,
                        nullptr,
                        &rangeCount,
                        0);
                    unmapOk = SUCCEEDED(hr);
                    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
                        m_deviceRemoved.store(true, std::memory_order_release);
                    }
                }
                if (unmapOk) {
                    // Never-initialized entry: no draw could sit between map and unmap in the same tick.
                    m_tilePool.FreeImmediate(entry.packedTailAllocation);
                } else {
                    entry.quarantinedAllocations.push_back(std::move(entry.packedTailAllocation));
                }
                entry.packedTailAllocation = {};
                entry.packedTailMapped = false;
            }
        };

        // Pre-check that at least the minimum resident floor (tail + [alwaysResidentMip..]) fits
        // BEFORE mapping any tiles, avoiding partial-map -> ScheduleFree retry churn under pressure.
        std::uint32_t minFloorTiles = entry.packedTailMapped ? 0u : entry.packedMipDesc.NumTilesForPackedMips;
        for (UINT m = entry.alwaysResidentMip; m < entry.packedMipDesc.NumStandardMips; ++m) {
            const auto& t = entry.standardMips[m].tiling;
            minFloorTiles += t.WidthInTiles * t.HeightInTiles * std::max<UINT>(1u, t.DepthInTiles);
        }
        if (minFloorTiles > 0u && m_tilePool.AvailableTiles() < minFloorTiles) {
            EvictColdestForTiles(minFloorTiles, entry.id, /*allowDuringLoading=*/true);
            return false;
        }

        // 1. Allocate & map packed mip tail.
        if (entry.packedMipDesc.NumTilesForPackedMips > 0 && !entry.packedTailMapped) {
            auto alloc = m_tilePool.Allocate(entry.packedMipDesc.NumTilesForPackedMips);
            if (!alloc) {
                EvictColdestForTiles(
                    entry.packedMipDesc.NumTilesForPackedMips,
                    entry.id,
                    /*allowDuringLoading=*/true);
                return false;
            }
            bool anySpanMapped = false;
            if (!MapPackedTail(entry, *alloc, /*noOverwrite=*/false, &anySpanMapped)) {
                m_tilePool.ScheduleFree(std::move(*alloc), m_frameIndex + kTileReclaimFenceFrames);
                return false;
            }
        }

        // 2. Allocate & map standard mips from [init.initialTopMip .. NumStandardMips - 1].
        std::uint32_t actualTopMip = entry.packedMipDesc.NumStandardMips;
        for (int m = static_cast<int>(entry.packedMipDesc.NumStandardMips) - 1; m >= static_cast<int>(init.initialTopMip); --m) {
            const auto um = static_cast<std::uint32_t>(m);
            const auto& tiling = entry.standardMips[um].tiling;
            const std::uint32_t mipTiles = tiling.WidthInTiles * tiling.HeightInTiles * std::max<UINT>(1u, tiling.DepthInTiles);
            auto alloc = m_tilePool.Allocate(mipTiles);
            if (!alloc) {
                // If we at least mapped alwaysResidentMip (and at least one real mip exists), stop here for now.
                const bool hasAnyMappedMip = entry.packedTailMapped || (actualTopMip < entry.packedMipDesc.NumStandardMips);
                if (hasAnyMappedMip && actualTopMip <= entry.alwaysResidentMip) {
                    break;
                }
                EvictColdestForTiles(mipTiles, entry.id, /*allowDuringLoading=*/true);
                rollbackPartialInit();
                return false;
            }
            bool anySpanMapped = false;
            if (!MapStandardMip(entry, um, *alloc, /*noOverwrite=*/false, &anySpanMapped)) {
                m_tilePool.ScheduleFree(std::move(*alloc), m_frameIndex + kTileReclaimFenceFrames);
                rollbackPartialInit();
                return false;
            }
            actualTopMip = um;
        }

        // Invariant: never mark a texture initialized on GPU with zero mapped mips (Tier 1 safety).
        if (!entry.packedTailMapped && actualTopMip >= entry.packedMipDesc.NumStandardMips) {
            rollbackPartialInit();
            return false;
        }

        // 3. Barrier before writing into newly mapped (potentially reclaimed) pool tiles,
        //    upload subresource payloads, then barrier before shaders sample the texture.
        m_context2->TiledResourceBarrier(nullptr, entry.texture);
        for (const auto& up : init.mips) {
            if (up.mipIndex < actualTopMip) {
                continue;
            }
            m_context2->UpdateSubresource(
                entry.texture,
                up.mipIndex,
                nullptr,
                up.bytes.data(),
                up.rowPitch,
                up.slicePitch);
        }
        m_context2->TiledResourceBarrier(entry.texture, entry.texture);

        entry.mappedTopMip = actualTopMip;
        entry.targetMip = actualTopMip;
        entry.currentMinLod = static_cast<float>(actualTopMip);
        entry.initializedOnGpu = true;
        m_context2->SetResourceMinLOD(entry.texture, entry.currentMinLod);
        m_readDispatchDirty.store(true, std::memory_order_release);
        return true;
    }

    void TiledTextureManager::MarkEntryFadingLocked(TiledTextureEntry& entry)
    {
        if (!entry.inFadeList) {
            entry.inFadeList = true;
            m_fadingEntryIds.push_back(entry.id);
        }
    }

    void TiledTextureManager::BindTexturePathLocked(TiledTextureEntry& entry, std::string_view rawDdsPath)
    {
        if (rawDdsPath.empty() || entry.releasedByOwner || entry.destroyed.load(std::memory_order_acquire)) {
            return;
        }
        std::string normPath = NormalizeTexturePath(rawDdsPath);
        if (normPath.empty()) {
            return;
        }
        entry.pathBoundByScene = true;
        if (!entry.ddsPath.empty()) {
            if (entry.ddsPath == normPath) {
                return;
            }
            // Authoritative NiSourceTexture name disagreed with a load-captured path (fingerprint collision):
            // rebind and force re-verification so promotions never pull mips from the wrong DDS file.
            if (m_pathMismatchLogCount < 12u) {
                ++m_pathMismatchLogCount;
                spdlog::warn(
                    "[TiledTextures] Load-captured path mismatch: '{}' -> authoritative '{}'; rebinding",
                    entry.ddsPath,
                    normPath);
            }
            entry.ddsPath = std::move(normPath);
            ++entry.pathGeneration;
            entry.excluded = m_config.IsExcludedPath(entry.ddsPath) ||
                             m_config.IsGrassExclusionPath(entry.ddsPath);
            entry.ddsVerified = false;
            entry.ddsVerifyRequested = false;
            entry.ddsVerifyFailed = false;
            entry.readInFlight = false;
            entry.readFailureCount = 0;
            entry.nextRetryFrame = 0;
            m_readDispatchDirty.store(true, std::memory_order_release);
            return;
        }
        entry.ddsPath = std::move(normPath);
        entry.excluded = m_config.IsExcludedPath(entry.ddsPath) ||
                         m_config.IsGrassExclusionPath(entry.ddsPath);
        m_readDispatchDirty.store(true, std::memory_order_release);
        if (m_lateBoundLogCount < 12u) {
            ++m_lateBoundLogCount;
            spdlog::info(
                "[TiledTextures] Late-bound (missed loadCap): '{}' ({}x{}, mips={}, fmt={})",
                entry.ddsPath,
                entry.width,
                entry.height,
                entry.mipLevels,
                static_cast<std::uint32_t>(entry.format));
        }
    }

    void TiledTextureManager::BindTexturePath(ID3D11Texture2D* texture, std::string_view rawDdsPath)
    {
        if (!texture || rawDdsPath.empty()) {
            return;
        }
        std::scoped_lock lk(m_entriesMutex);
        const auto it = m_ptrToId.find(texture);
        if (it == m_ptrToId.end()) {
            return;
        }
        auto entryIt = m_entries.find(it->second);
        if (entryIt == m_entries.end()) {
            return;
        }
        BindTexturePathLocked(*entryIt->second, rawDdsPath);
    }

    void TiledTextureManager::RecordDemandLocked(
        TiledTextureEntry& entry,
        float requiredPixels,
        float priority,
        bool pinnedFullRes,
        bool streamingActive)
    {
        entry.seenThisPass = true;
        if (pinnedFullRes) {
            entry.passPinnedFullRes = true;
            entry.snapNextFade = true;
            entry.pinnedLiveFrame = m_frameIndex + 1;
        }
        if (requiredPixels > entry.passMaxRequiredPx) {
            entry.passMaxRequiredPx = requiredPixels;
        }
        if (priority > entry.passMaxPriority) {
            entry.passMaxPriority = priority;
        }

        // Eager promotion: lower targetMip immediately on the first frame a close texture is spotted
        // (instead of waiting seconds for a full 25k-node exterior scan pass to finish before queueing
        // the first promotion read). Evictions still only occur after complete passes + evictDelay.
        if (entry.initializedOnGpu &&
            !entry.destroyed.load(std::memory_order_acquire) &&
            streamingActive) {
            std::uint32_t desired = entry.minAllowedMip;
            if (!entry.excluded && !entry.passPinnedFullRes) {
                const std::uint32_t maxDim = std::max(entry.width, entry.height);
                desired = ComputeTargetMip(
                    maxDim,
                    entry.alwaysResidentMip,
                    entry.minAllowedMip,
                    entry.passMaxRequiredPx,
                    m_config.lodBias,
                    entry.mappedTopMip);
            }
            if (desired < entry.targetMip) {
                entry.targetMip = desired;
                if (desired < entry.mappedTopMip) {
                    m_readDispatchDirty.store(true, std::memory_order_release);
                }
            }
            if (pinnedFullRes && entry.mappedTopMip > entry.minAllowedMip) {
                m_readDispatchDirty.store(true, std::memory_order_release);
            }
            if (desired <= entry.mappedTopMip) {
                entry.lastNeededHighTime = m_elapsedSeconds;
            }
        }
    }

    void TiledTextureManager::RecordDemand(
        ID3D11Texture2D* texture,
        float requiredPixels,
        float priority,
        bool pinnedFullRes)
    {
        if (!texture) {
            return;
        }
        std::scoped_lock lk(m_entriesMutex);
        const auto it = m_ptrToId.find(texture);
        if (it == m_ptrToId.end()) {
            return;
        }
        auto entryIt = m_entries.find(it->second);
        if (entryIt == m_entries.end()) {
            return;
        }
        const bool streamingActive =
            !m_config.compatibilityProbeOnly && m_streamingEnabled.load(std::memory_order_relaxed);
        RecordDemandLocked(*entryIt->second, requiredPixels, priority, pinnedFullRes, streamingActive);
    }

    void TiledTextureManager::SubmitDemandBatch(std::span<const DemandBatchItem> items)
    {
        if (items.empty()) {
            return;
        }
        std::scoped_lock lk(m_entriesMutex);
        const bool streamingActive =
            !m_config.compatibilityProbeOnly && m_streamingEnabled.load(std::memory_order_relaxed);
        for (const auto& item : items) {
            if (!item.texture) {
                continue;
            }
            auto* tex2d = static_cast<ID3D11Texture2D*>(item.texture);
            const auto it = m_ptrToId.find(tex2d);
            if (it == m_ptrToId.end()) {
                continue;
            }
            auto entryIt = m_entries.find(it->second);
            if (entryIt == m_entries.end()) {
                continue;
            }
            auto& entry = *entryIt->second;
            if (!item.rawDdsPath.empty() && (!entry.pathBoundByScene || entry.ddsPath.empty())) {
                BindTexturePathLocked(entry, item.rawDdsPath);
            }
            RecordDemandLocked(entry, item.requiredPixels, item.priority, item.pinnedFullRes, streamingActive);
        }
    }

    void TiledTextureManager::EndSceneScanPass(ScanPassSummary* outSummary, double activePassDurationSec)
    {
        std::scoped_lock lk(m_entriesMutex);
        double passDt = -1.0;
        if (activePassDurationSec >= 0.0) {
            passDt = activePassDurationSec;
        } else if (m_lastPassEndElapsed > 0.0 && m_elapsedSeconds > m_lastPassEndElapsed) {
            passDt = m_elapsedSeconds - m_lastPassEndElapsed;
        }
        if (passDt > 0.0 && passDt <= 20.0) {
            m_lastPassDurationSec = (m_lastPassDurationSec > 0.0)
                ? (m_lastPassDurationSec * 0.5 + passDt * 0.5)
                : passDt;
        }
        m_lastPassEndElapsed = m_elapsedSeconds;
        const bool active = m_streamingEnabled.load(std::memory_order_relaxed) && !m_config.compatibilityProbeOnly;
        const bool reserveIdle =
            (m_config.vramReserveMB > 0u) && !m_vramReserveEngaged.load(std::memory_order_relaxed);
        const std::uint32_t poolUsed = m_cachedPoolUsedTiles.load(std::memory_order_relaxed);
        const std::uint32_t poolBudget = m_cachedPoolBudgetTiles.load(std::memory_order_relaxed);
        const bool poolCanBoost =
            (poolBudget > 0u) && (static_cast<std::uint64_t>(poolUsed) * 100ull < static_cast<std::uint64_t>(poolBudget) * 65ull);
        ScanPassSummary summary{};
        std::uint32_t pinnedPreviewCount = 0;

        for (auto& [id, entryPtr] : m_entries) {
            auto& e = *entryPtr;
            if (e.destroyed.load(std::memory_order_acquire) || !e.initializedOnGpu) {
                continue;
            }
            ++summary.totalActive;
            if (e.passPinnedFullRes && !e.excluded) {
                ++pinnedPreviewCount;
            }

            if (!active || e.excluded || e.passPinnedFullRes) {
                e.targetMip = e.minAllowedMip;
                e.lastNeededHighTime = m_elapsedSeconds;
                ++summary.pinnedOrExcluded;
                if (e.seenThisPass) {
                    ++summary.seenTextures;
                }
            } else if (e.seenThisPass) {
                ++summary.seenTextures;
                const std::uint32_t maxDim = std::max(e.width, e.height);
                // In VRAM-reserve idle mode, apply a gentle quality boost (-0.5 LOD bias) when pool
                // headroom is abundant (< 65%) and NEVER request evictions—avoiding blindly cramming
                // 6-8 GiB of distant Mip-0 textures into the 3840 MiB D3D11 single tile pool.
                const float effectiveLodBias = (reserveIdle && poolCanBoost)
                    ? (m_config.lodBias - 0.5f)
                    : m_config.lodBias;
                std::uint32_t desired = ComputeTargetMip(
                    maxDim,
                    e.alwaysResidentMip,
                    e.minAllowedMip,
                    e.passMaxRequiredPx,
                    effectiveLodBias,
                    e.mappedTopMip);
                if (reserveIdle) {
                    desired = std::min(desired, e.mappedTopMip);
                    e.lastNeededHighTime = m_elapsedSeconds;
                }
                e.targetMip = desired;
                if (desired <= e.mappedTopMip) {
                    e.lastNeededHighTime = m_elapsedSeconds;
                }
                if (desired == 0u) ++summary.targetMip0;
                else if (desired == 1u) ++summary.targetMip1;
                else if (desired == 2u) ++summary.targetMip2;
                else ++summary.targetMip3Plus;
            } else {
                // Not referenced anywhere in the loaded scene graph during this complete pass.
                ++summary.unseenTextures;
                if (reserveIdle) {
                    // Hold current residency steady while free VRAM is comfortably above the reserve.
                    e.targetMip = e.mappedTopMip;
                    e.lastNeededHighTime = m_elapsedSeconds;
                } else {
                    e.targetMip = e.alwaysResidentMip;
                }
            }

            // Reset pass accumulators for next pass.
            e.seenThisPass = false;
            e.passPinnedFullRes = false;
            e.passMaxRequiredPx = 0.0f;
            // Retain decayed priority slightly so promotions keep ordering between passes.
            e.passMaxPriority *= 0.5f;
        }
        m_lastPassPinnedCount.store(pinnedPreviewCount, std::memory_order_relaxed);
        m_readDispatchDirty.store(true, std::memory_order_release);

        if (outSummary) {
            *outSummary = summary;
        }
    }

    void TiledTextureManager::ProcessDestroyedEntries(bool fullSweep)
    {
        // Phase A: Probe strong texture references on the render thread. When public COM refcount
        // drops to 1, only TiledTextureEntry still holds it (Skyrim/caller released its reference).
        // Dropping textureRef here guarantees e.texture can NEVER become dangling mid-tick due to
        // an off-thread Release, while DestroySentinel keeps tiles alive until any SRVs/GPU work finish.
        // Amortize large scenes (>512 tracked textures) at 512 probes/frame (~4-frame full cycle) so
        // steady-state gameplay avoids ~3,800 COM AddRef/Release virtual calls every single frame.
        constexpr std::size_t kMaxProbesPerFrame = 512u;
        std::vector<Microsoft::WRL::ComPtr<ID3D11Texture2D>> toRelease;
        {
            std::scoped_lock lk(m_entriesMutex);
            auto probeEntry = [&](std::uint64_t id, TiledTextureEntry& e) {
                if (e.releasedByOwner || (!e.initializedOnGpu && !e.initAbandoned) || !e.textureRef) {
                    return;
                }
                e.textureRef->AddRef();
                const ULONG rc = e.textureRef->Release();
                if (rc <= 1u) {
                    e.releasedByOwner = true;
                    if (const auto pit = m_ptrToId.find(e.texture); pit != m_ptrToId.end() && pit->second == id) {
                        m_ptrToId.erase(pit);
                    }
                    toRelease.push_back(std::move(e.textureRef));
                }
            };

            if (fullSweep || m_entries.size() <= kMaxProbesPerFrame) {
                for (auto& [id, entryPtr] : m_entries) {
                    probeEntry(id, *entryPtr);
                }
                m_destroyProbeIds.clear();
                m_destroyProbeCursor = 0;
            } else {
                if (m_destroyProbeCursor >= m_destroyProbeIds.size()) {
                    m_destroyProbeIds.clear();
                    m_destroyProbeIds.reserve(m_entries.size());
                    for (const auto& [id, entryPtr] : m_entries) {
                        if (!entryPtr->releasedByOwner && entryPtr->textureRef &&
                            (entryPtr->initializedOnGpu || entryPtr->initAbandoned)) {
                            m_destroyProbeIds.push_back(id);
                        }
                    }
                    m_destroyProbeCursor = 0;
                }
                const std::size_t endIdx = std::min(m_destroyProbeCursor + kMaxProbesPerFrame, m_destroyProbeIds.size());
                for (; m_destroyProbeCursor < endIdx; ++m_destroyProbeCursor) {
                    const std::uint64_t id = m_destroyProbeIds[m_destroyProbeCursor];
                    if (const auto it = m_entries.find(id); it != m_entries.end()) {
                        probeEntry(id, *it->second);
                    }
                }
            }
        }
        // Release strong COM refs outside m_entriesMutex so synchronous DestroySentinel callbacks
        // can acquire m_lifetimeHub->mutex without lock nesting.
        toRelease.clear();

        // Phase B: Drain DestroySentinel callbacks (fires once both texture and all SRVs/GPU refs finish).
        std::vector<std::uint64_t> ids;
        {
            std::scoped_lock lk(m_lifetimeHub->mutex);
            ids.swap(m_lifetimeHub->destroyedIds);
        }
        if (ids.empty()) {
            return;
        }

        std::scoped_lock lk(m_entriesMutex);
        for (std::uint64_t id : ids) {
            const auto it = m_entries.find(id);
            if (it == m_entries.end()) {
                continue;
            }
            auto& e = *it->second;
            e.destroyed.store(true, std::memory_order_release);
            e.releasedByOwner = true;
            // Only erase m_ptrToId if it still points to this exact entry id (guards address reuse).
            if (const auto pit = m_ptrToId.find(e.texture); pit != m_ptrToId.end() && pit->second == id) {
                m_ptrToId.erase(pit);
            }

            // Release any pre-reserved init tiles if texture was destroyed before GPU init.
            if (e.reservedTiles > 0) {
                m_reservedInitTiles = (m_reservedInitTiles >= e.reservedTiles) ? (m_reservedInitTiles - e.reservedTiles) : 0;
                e.reservedTiles = 0;
            }

            // Reclaim all tiles behind the GPU frame fence (do NOT touch dead ID3D11Texture2D).
            if (e.packedTailMapped) {
                m_tilePool.ScheduleFree(std::move(e.packedTailAllocation), m_frameIndex + kTileReclaimFenceFrames);
                e.packedTailMapped = false;
            }
            for (auto& ms : e.standardMips) {
                if (ms.mapped) {
                    m_tilePool.ScheduleFree(std::move(ms.allocation), m_frameIndex + kTileReclaimFenceFrames);
                    ms.mapped = false;
                }
            }
            for (auto& q : e.quarantinedAllocations) {
                m_tilePool.ScheduleFree(std::move(q), m_frameIndex + kTileReclaimFenceFrames);
            }
            e.quarantinedAllocations.clear();
            m_entries.erase(it);
        }
    }

    bool TiledTextureManager::DrainPendingInits()
    {
        std::deque<PendingInit> local;
        {
            std::scoped_lock lk(m_pendingInitMutex);
            local.swap(m_pendingInits);
        }
        if (local.empty()) {
            return false;
        }

        std::deque<PendingInit> retryLater;
        std::vector<Microsoft::WRL::ComPtr<ID3D11Texture2D>> releasedOwnerRefs;
        {
            std::scoped_lock lk(m_entriesMutex);
            for (auto& init : local) {
                const auto it = m_entries.find(init.entryId);
                if (it == m_entries.end()) {
                    continue;
                }
                auto& entry = *it->second;
                if (entry.destroyed.load(std::memory_order_acquire)) {
                    if (entry.reservedTiles > 0) {
                        m_reservedInitTiles = (m_reservedInitTiles >= entry.reservedTiles) ? (m_reservedInitTiles - entry.reservedTiles) : 0;
                        entry.reservedTiles = 0;
                    }
                    continue;
                }

                // Check whether Skyrim already released this pending texture before GPU init:
                // entry.textureRef + init.textureRef account for 2 internal COM refs (1 if init.textureRef is null).
                if (entry.textureRef) {
                    const ULONG internalRefs = init.textureRef ? 2u : 1u;
                    entry.textureRef->AddRef();
                    const ULONG rc = entry.textureRef->Release();
                    if (rc <= internalRefs) {
                        if (entry.reservedTiles > 0) {
                            m_reservedInitTiles = (m_reservedInitTiles >= entry.reservedTiles) ? (m_reservedInitTiles - entry.reservedTiles) : 0;
                            entry.reservedTiles = 0;
                        }
                        entry.releasedByOwner = true;
                        if (const auto pit = m_ptrToId.find(entry.texture); pit != m_ptrToId.end() && pit->second == entry.id) {
                            m_ptrToId.erase(pit);
                        }
                        releasedOwnerRefs.push_back(std::move(entry.textureRef));
                        if (init.textureRef) {
                            releasedOwnerRefs.push_back(std::move(init.textureRef));
                        }
                        continue;
                    }
                }

                if (!InitializeEntryOnGpu(entry, init)) {
                    // Never abandon a live tiled texture still owned by Skyrim (Tier 1 safety):
                    // if we have a verified DDS on disk/BSA to restore from later, drop to the
                    // minimal always-resident floor and free discarded CPU mip buffers while waiting
                    // for tiles to reclaim. Keep CPU mips intact for unverified textures so they are
                    // never stranded coarse without a disk source.
                    if (entry.ddsVerified && init.initialTopMip < entry.alwaysResidentMip) {
                        init.initialTopMip = entry.alwaysResidentMip;
                        std::erase_if(init.mips, [&](const InitialMipUpload& up) {
                            return up.mipIndex < init.initialTopMip;
                        });
                        std::uint32_t minTiles = entry.packedMipDesc.NumTilesForPackedMips;
                        for (UINT m = init.initialTopMip; m < entry.packedMipDesc.NumStandardMips; ++m) {
                            const auto& t = entry.standardMips[m].tiling;
                            minTiles += t.WidthInTiles * t.HeightInTiles * std::max<UINT>(1u, t.DepthInTiles);
                        }
                        if (entry.reservedTiles > minTiles) {
                            const std::uint32_t diff = entry.reservedTiles - minTiles;
                            m_reservedInitTiles = (m_reservedInitTiles >= diff) ? (m_reservedInitTiles - diff) : 0;
                            entry.reservedTiles = minTiles;
                            init.reservedTiles = minTiles;
                        }
                    }
                    ++init.retryCount;
                    if (init.retryCount == 10u || init.retryCount == 60u || init.retryCount == 300u) {
                        spdlog::warn(
                            "[TiledTextures] Deferred GPU init still waiting for tiles on entry {} ({}x{}, retry={}); keeping queued for Tier 1 safety",
                            entry.id, entry.width, entry.height, init.retryCount);
                    }
                    retryLater.push_back(std::move(init));
                    continue;
                } else if (entry.reservedTiles > 0) {
                    m_reservedInitTiles = (m_reservedInitTiles >= entry.reservedTiles) ? (m_reservedInitTiles - entry.reservedTiles) : 0;
                    entry.reservedTiles = 0;
                }
                const auto stats = m_tilePool.GetStats();
                m_cachedPoolUsedTiles.store(stats.liveTiles + stats.pendingFreeTiles, std::memory_order_relaxed);
                m_cachedPoolBudgetTiles.store(stats.budgetTiles, std::memory_order_relaxed);
            }
        }
        // Release dead owner COM refs outside m_entriesMutex so DestroySentinel callbacks cannot nest locks.
        releasedOwnerRefs.clear();

        if (!retryLater.empty()) {
            std::scoped_lock lk(m_pendingInitMutex);
            for (auto it = retryLater.rbegin(); it != retryLater.rend(); ++it) {
                m_pendingInits.push_front(std::move(*it));
            }
        }
        return true;
    }

    void TiledTextureManager::ApplyCompletedReads(bool pinnedLiveOnly)
    {
        std::deque<CompletedRead> ready;
        std::uint64_t readyBytes = 0;
        {
            std::scoped_lock lk(m_completedMutex);
            ready.swap(m_completedReads);
        }
        if (ready.empty()) {
            return;
        }
        for (const auto& r : ready) {
            readyBytes += r.payloadBytes;
        }

        const double effectiveUploadMB = (m_loadBurstMode.load(std::memory_order_relaxed) || pinnedLiveOnly)
            ? std::max(m_config.uploadBudgetMBPerFrame, 24.0)
            : m_config.uploadBudgetMBPerFrame;
        const auto budgetBytes = static_cast<std::uint64_t>(effectiveUploadMB * 1024.0 * 1024.0);
        const bool snapAllFades = m_snapFades.load(std::memory_order_relaxed) || pinnedLiveOnly;
        std::uint64_t uploadedBytes = 0;
        std::deque<CompletedRead> deferred;

        std::scoped_lock lk(m_entriesMutex);
        for (auto& item : ready) {
            const auto it = m_entries.find(item.entryId);
            if (it == m_entries.end()) {
                continue;
            }
            auto& e = *it->second;
            if (item.pathGeneration != e.pathGeneration) {
                // Stale verification or promotion read from an earlier bound path; drop without touching current state.
                continue;
            }
            if (e.releasedByOwner || e.destroyed.load(std::memory_order_acquire) || !e.initializedOnGpu) {
                e.readInFlight = false;
                continue;
            }
            if (pinnedLiveOnly && e.pinnedLiveFrame < m_frameIndex) {
                deferred.push_back(std::move(item));
                continue;
            }

            if (item.headerVerifyOnly) {
                if (item.success) {
                    e.ddsHeader = std::move(item.verifiedHeader);
                    e.ddsVerified = true;
                    if (e.targetMip < e.mappedTopMip) {
                        m_readDispatchDirty.store(true, std::memory_order_release);
                    }
                } else {
                    e.ddsVerifyFailed = true;
                    e.ddsVerified = false;
                    if (m_verifyFailureLogCount < 10u) {
                        ++m_verifyFailureLogCount;
                        spdlog::warn(
                            "[TiledTextures] DDS verify failed: '{}' ({}x{}, mips={}, fmt={}): {}",
                            e.ddsPath,
                            e.width,
                            e.height,
                            e.mipLevels,
                            static_cast<std::uint32_t>(e.format),
                            item.error);
                    }
                }
                continue;
            }

            // H1: Reject stale promotion reads whose coarsest mip no longer meets e.mappedTopMip - 1
            // or that are no longer desired (e.g. after F10 resume or targetMip raised).
            if (item.success && !item.payloads.empty() &&
                (item.lastMip + 1u != e.mappedTopMip || e.targetMip >= e.mappedTopMip)) {
                e.readInFlight = false;
                continue;
            }

            // Budget check: always allow at least one promotion upload per frame so huge 4K mips never starve.
            std::uint64_t payloadBytes = 0;
            for (const auto& p : item.payloads) {
                payloadBytes += p.bytes.size();
            }
            if (uploadedBytes > 0 && (uploadedBytes + payloadBytes) > budgetBytes) {
                deferred.push_back(std::move(item));
                continue;
            }

            if (!item.success || item.payloads.empty()) {
                e.readInFlight = false;
                if (!item.success) {
                    ++e.readFailureCount;
                    e.nextRetryFrame = m_frameIndex + 60ull * e.readFailureCount;
                    if (e.readFailureCount >= 3u) {
                        // Permanently stop both future promotions AND future evictions so we never strand this texture coarse.
                        e.ddsVerifyFailed = true;
                        e.ddsVerified = false;
                    } else if (e.nextRetryFrame < m_nextReadRetryFrame) {
                        m_nextReadRetryFrame = e.nextRetryFrame;
                    }
                    if (m_readFailureLogCount < 10u) {
                        ++m_readFailureLogCount;
                        spdlog::warn("[TiledTextures] Promotion ReadMips failed for '{}' ({}x{}, attempt {}): {}",
                            e.ddsPath, e.width, e.height, static_cast<unsigned>(e.readFailureCount), item.error);
                    }
                }
                continue;
            }

            // Map & upload mips strictly contiguously from coarsest-needed (mappedTopMip - 1) up to finest-needed.
            std::uint32_t newTopMip = e.mappedTopMip;
            bool deferForPendingReclaim = false;
            bool hitAllocationFailure = false;
            for (auto pit = item.payloads.rbegin(); pit != item.payloads.rend(); ++pit) {
                const std::uint32_t mip = pit->mipIndex;
                if (mip >= e.standardMips.size() || mip >= newTopMip) {
                    continue;
                }
                if (mip + 1u != newTopMip) {
                    break; // Strict contiguity invariant: never skip a mip and leave NULL tiles behind
                }
                const auto& tiling = e.standardMips[mip].tiling;
                const std::uint32_t mipTiles = tiling.WidthInTiles * tiling.HeightInTiles * std::max<UINT>(1u, tiling.DepthInTiles);

                auto alloc = m_tilePool.Allocate(mipTiles);
                if (!alloc && !pinnedLiveOnly) {
                    // Only evict additional cold or strictly lower-priority textures if pending
                    // GPU-fenced frees don't already cover mipTiles (prevents ping-pong thrashing
                    // between equal/higher-priority visible textures on tight pools).
                    if (m_tilePool.GetStats().pendingFreeTiles < mipTiles) {
                        if (EvictColdestForTiles(mipTiles, e.id, /*allowDuringLoading=*/false, e.passMaxPriority)) {
                            alloc = m_tilePool.Allocate(mipTiles);
                        }
                    }
                }
                if (!alloc) {
                    // M1: Freed tiles wait >= 8 frames + GPU fence before becoming allocatable.
                    // Keep the already-read payload deferred rather than discarding it and re-reading from disk.
                    if (newTopMip == e.mappedTopMip &&
                        m_tilePool.GetStats().pendingFreeTiles > 0 &&
                        item.requeueCount < 24u) {
                        ++item.requeueCount;
                        deferForPendingReclaim = true;
                    } else {
                        hitAllocationFailure = true;
                    }
                    break;
                }
                bool anySpanMapped = false;
                if (!MapStandardMip(e, mip, *alloc, /*noOverwrite=*/false, &anySpanMapped)) {
                    if (anySpanMapped) {
                        m_tilePool.ScheduleFree(std::move(*alloc), m_frameIndex + kTileReclaimFenceFrames);
                    } else {
                        m_tilePool.FreeImmediate(*alloc);
                    }
                    break;
                }
                m_context2->TiledResourceBarrier(nullptr, e.texture);
                m_context2->UpdateSubresource(
                    e.texture,
                    mip,
                    nullptr,
                    pit->bytes.data(),
                    pit->rowPitch,
                    pit->slicePitch);
                uploadedBytes += pit->bytes.size();
                newTopMip = mip;
            }

            if (deferForPendingReclaim) {
                deferred.push_back(std::move(item));
                continue;
            }

            e.readInFlight = false;
            e.readFailureCount = 0;
            if (newTopMip < e.mappedTopMip) {
                m_context2->TiledResourceBarrier(e.texture, e.texture);
                e.mappedTopMip = newTopMip;
                // Keep currentMinLod where it was so AdvanceMinLodFades smoothly interpolates down to newTopMip!
                // If fadeDurationMs == 0, FaderMenu is fading from black, or this texture was pinned by a 3D menu preview, snap sharp immediately.
                if (m_config.fadeDurationMs <= 0.0f || snapAllFades || e.snapNextFade) {
                    e.currentMinLod = static_cast<float>(e.mappedTopMip);
                    m_context2->SetResourceMinLOD(e.texture, e.currentMinLod);
                    if (e.mappedTopMip <= e.minAllowedMip) {
                        e.snapNextFade = false;
                    }
                } else if (e.currentMinLod > static_cast<float>(e.mappedTopMip)) {
                    MarkEntryFadingLocked(e);
                }
                m_lastPromotionFrame = m_frameIndex;
                m_totalPromotions.fetch_add(1, std::memory_order_relaxed);
            }
            if (e.targetMip < e.mappedTopMip) {
                if (hitAllocationFailure) {
                    // Saturated pool with no evictable victims: back off before re-reading from disk
                    // so we do not thrash disk I/O every frame while waiting for capacity to free up.
                    constexpr std::uint64_t kPoolStarvedBackoffFrames = 45ull;
                    e.nextRetryFrame = m_frameIndex + kPoolStarvedBackoffFrames;
                    m_nextReadRetryFrame = std::min(m_nextReadRetryFrame, e.nextRetryFrame);
                } else {
                    m_readDispatchDirty.store(true, std::memory_order_release);
                }
            }
        }

        std::uint64_t deferredBytes = 0;
        if (!deferred.empty()) {
            std::scoped_lock cl(m_completedMutex);
            for (auto it = deferred.rbegin(); it != deferred.rend(); ++it) {
                deferredBytes += it->payloadBytes;
                m_completedReads.push_front(std::move(*it));
            }
        }
        const std::uint64_t consumedBytes = (readyBytes > deferredBytes) ? (readyBytes - deferredBytes) : 0u;
        if (consumedBytes > 0u) {
            std::scoped_lock wl(m_workerMutex);
            const std::uint64_t cur = m_completedReadBytes.load(std::memory_order_acquire);
            m_completedReadBytes.store(cur > consumedBytes ? (cur - consumedBytes) : 0u, std::memory_order_release);
            m_workerCv.notify_all();
        }
    }

    void TiledTextureManager::AdvanceMinLodFades(double deltaSeconds)
    {
        const float fadeDurationSec = std::max(0.001f, m_config.fadeDurationMs * 0.001f);
        // Smooth step in LOD units per frame (fade covers 1 mip tier per fadeDurationSec, or faster for multi-mip jumps).
        const float maxStep = static_cast<float>(deltaSeconds) / fadeDurationSec;

        std::scoped_lock lk(m_entriesMutex);
        if (m_fadingEntryIds.empty()) {
            return;
        }

        std::size_t i = 0;
        while (i < m_fadingEntryIds.size()) {
            const std::uint64_t id = m_fadingEntryIds[i];
            const auto it = m_entries.find(id);
            if (it == m_entries.end()) {
                m_fadingEntryIds[i] = m_fadingEntryIds.back();
                m_fadingEntryIds.pop_back();
                continue;
            }
            auto& e = *it->second;
            if (e.releasedByOwner || e.destroyed.load(std::memory_order_acquire) || !e.initializedOnGpu) {
                e.inFadeList = false;
                m_fadingEntryIds[i] = m_fadingEntryIds.back();
                m_fadingEntryIds.pop_back();
                continue;
            }
            const float goalLod = static_cast<float>(e.mappedTopMip);
            if (e.currentMinLod > goalLod) {
                if (e.snapNextFade) {
                    e.currentMinLod = goalLod;
                    if (e.mappedTopMip <= e.minAllowedMip) {
                        e.snapNextFade = false;
                    }
                } else {
                    const float diff = e.currentMinLod - goalLod;
                    const float step = std::max(maxStep, diff * maxStep);
                    e.currentMinLod = std::max(goalLod, e.currentMinLod - step);
                }
                m_context2->SetResourceMinLOD(e.texture, e.currentMinLod);
            } else if (e.currentMinLod < goalLod) {
                // Safety clamp: NEVER allow MinLOD below mappedTopMip!
                e.currentMinLod = goalLod;
                m_context2->SetResourceMinLOD(e.texture, e.currentMinLod);
            } else if (e.snapNextFade && e.mappedTopMip <= e.minAllowedMip) {
                e.snapNextFade = false;
            }

            if (e.currentMinLod <= goalLod) {
                e.inFadeList = false;
                m_fadingEntryIds[i] = m_fadingEntryIds.back();
                m_fadingEntryIds.pop_back();
            } else {
                ++i;
            }
        }
    }

    bool TiledTextureManager::EvictEntryToMip(
        TiledTextureEntry& entry,
        std::uint32_t newTopMip,
        bool allowDuringLoading)
    {
        if (!allowDuringLoading && !m_allowExistingTextureOps.load(std::memory_order_acquire)) {
            return false;
        }
        if (entry.releasedByOwner || entry.readInFlight) {
            return false;
        }
        newTopMip = std::min(newTopMip, entry.alwaysResidentMip);
        if (newTopMip <= entry.mappedTopMip) {
            return false;
        }
        // Safety invariant: never evict unless we have a verified, readable DDS on disk/BSA to restore from.
        if (entry.ddsVerifyFailed || (m_config.verifyDdsBeforeEvict && !entry.ddsVerified)) {
            return false;
        }
        if (entry.excluded || m_config.compatibilityProbeOnly) {
            return false;
        }

        // 1. Clamp MinLOD UP before unmapping so GPU never samples NULL tiles!
        entry.currentMinLod = static_cast<float>(newTopMip);
        if (!entry.destroyed.load(std::memory_order_acquire) && entry.texture) {
            m_context2->SetResourceMinLOD(entry.texture, entry.currentMinLod);
        }

        // 2. Unmap evicted standard mips and schedule tile reclamation behind GPU fence.
        std::uint32_t actualTopMip = entry.mappedTopMip;
        for (std::uint32_t m = entry.mappedTopMip; m < newTopMip; ++m) {
            if (!UnmapStandardMip(entry, m)) {
                break;
            }
            actualTopMip = m + 1u;
        }
        if (actualTopMip == entry.mappedTopMip) {
            return false;
        }
        entry.mappedTopMip = actualTopMip;
        if (entry.currentMinLod > static_cast<float>(entry.mappedTopMip)) {
            MarkEntryFadingLocked(entry);
        }
        m_totalEvictions.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    bool TiledTextureManager::EvictColdestForTiles(
        std::uint32_t neededTiles,
        std::uint64_t excludeEntryId,
        bool allowDuringLoading,
        float maxVictimPriority)
    {
        if ((!allowDuringLoading && !m_allowExistingTextureOps.load(std::memory_order_acquire)) ||
            !m_streamingEnabled.load(std::memory_order_relaxed)) {
            return false;
        }
        const auto poolStats = m_tilePool.GetStats();
        const std::uint32_t committedPlusPending = m_tilePool.CommittedFreeTiles() + poolStats.pendingFreeTiles;
        if (committedPlusPending >= neededTiles) {
            return false;
        }
        const std::uint32_t shortfallTiles = neededTiles - committedPlusPending;

        struct Candidate
        {
            TiledTextureEntry* entry = nullptr;
            double coldAge = 0.0;
            float priority = 0.0f;
        };
        std::vector<Candidate> candidates;
        candidates.reserve(m_entries.size());
        for (auto& [id, ptr] : m_entries) {
            auto& e = *ptr;
            if (id == excludeEntryId || e.releasedByOwner || e.readInFlight ||
                e.destroyed.load(std::memory_order_acquire) || !e.initializedOnGpu) {
                continue;
            }
            if (e.excluded || e.passPinnedFullRes || e.pinnedLiveFrame >= m_frameIndex ||
                e.mappedTopMip >= e.alwaysResidentMip) {
                continue;
            }
            if (e.ddsVerifyFailed || (m_config.verifyDdsBeforeEvict && !e.ddsVerified)) {
                continue;
            }
            // During promotions (maxVictimPriority >= 0), never evict a still-demanded texture
            // whose priority is equal to or higher than the requester (prevents ping-pong thrashing).
            if (maxVictimPriority >= 0.0f &&
                e.targetMip <= e.mappedTopMip &&
                e.passMaxPriority >= maxVictimPriority) {
                continue;
            }
            candidates.push_back(Candidate{ &e, m_elapsedSeconds - e.lastNeededHighTime, e.passMaxPriority });
        }

        // Evict coldest / lowest-priority textures first using strictly transitive 0.5s age buckets.
        std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
            const auto bucketA = static_cast<std::int64_t>(std::floor(a.coldAge * 2.0));
            const auto bucketB = static_cast<std::int64_t>(std::floor(b.coldAge * 2.0));
            if (bucketA != bucketB) {
                return bucketA > bucketB;
            }
            return a.priority < b.priority;
        });

        std::uint32_t freedTiles = 0;
        for (const auto& c : candidates) {
            const std::uint32_t targetEvict = std::max(c.entry->targetMip, std::min(c.entry->alwaysResidentMip, c.entry->mappedTopMip + 1u));
            const std::uint32_t beforeLive = m_tilePool.GetStats().liveTiles;
            if (EvictEntryToMip(*c.entry, targetEvict, allowDuringLoading)) {
                const std::uint32_t afterLive = m_tilePool.GetStats().liveTiles;
                freedTiles += (beforeLive >= afterLive) ? (beforeLive - afterLive) : 0;
                if (freedTiles >= shortfallTiles) {
                    return true;
                }
            }
        }
        return freedTiles > 0;
    }

    void TiledTextureManager::EvaluateEvictions()
    {
        if (!m_streamingEnabled.load(std::memory_order_relaxed) || m_config.compatibilityProbeOnly) {
            return;
        }
        // In optional VRAM-reserve mode, pause cold distance-based evictions whenever free dedicated VRAM
        // is comfortably above the reserve (EvictColdestForTiles still protects the 3840 MiB tile pool cap).
        if (m_config.vramReserveMB > 0u && !m_vramReserveEngaged.load(std::memory_order_relaxed)) {
            m_evictionBacklog = false;
            return;
        }

        // Cold eviction delays are multi-second (default 8s); polling at 4 Hz (0.25s) avoids scanning
        // thousands of entries every single frame while still draining multi-frame backlogs at full speed.
        const double minEvalInterval = std::min(0.25, std::max(0.0, m_config.evictDelaySeconds * 0.25));
        if (!m_evictionBacklog && (m_elapsedSeconds - m_lastEvictionEvalElapsed) < minEvalInterval) {
            return;
        }
        m_lastEvictionEvalElapsed = m_elapsedSeconds;

        // Scale eviction delay by pool pressure: keep textures warm 2x longer when >50% of pool budget
        // is free, 1x at 75%, and tighten smoothly to 0.6x only above 90% usage.
        // Also floor effectiveEvictDelay at 2.0x the measured scene-pass duration so huge 55k-node
        // cities (Solitude/Whiterun) keep textures warm across at least two full scan passes.
        const auto poolStats = m_tilePool.GetStats();
        const double pressure = (poolStats.budgetTiles > 0)
            ? static_cast<double>(poolStats.liveTiles + poolStats.pendingFreeTiles) / static_cast<double>(poolStats.budgetTiles)
            : 1.0;
        double delayScale = 1.0;
        if (pressure <= 0.50) {
            delayScale = 2.0;
        } else if (pressure <= 0.75) {
            const double t = (pressure - 0.50) / (0.75 - 0.50);
            delayScale = 2.0 - 1.0 * t;
        } else if (pressure >= 0.90) {
            delayScale = 0.6;
        } else {
            const double t = (pressure - 0.75) / (0.90 - 0.75);
            delayScale = 1.0 - 0.4 * t;
        }
        const double passFloorSec = std::clamp(m_lastPassDurationSec * 2.0, 0.0, 20.0);
        double effectiveEvictDelay = std::max(m_config.evictDelaySeconds * delayScale, passFloorSec);
        // When VRAM-reserve mode is actively engaged and live free VRAM is still below the reserve,
        // ramp evictions in quickly (~2s) instead of waiting 10-16s while WDDM demotes memory.
        if (m_config.vramReserveMB > 0u && m_vramReserveEngaged.load(std::memory_order_relaxed) && m_lastVramSnapshot.valid) {
            const std::uint64_t reserveBytes = static_cast<std::uint64_t>(m_config.vramReserveMB) * 1024ull * 1024ull;
            if (m_lastVramSnapshot.freeBytes < reserveBytes || m_lastVramSnapshot.demotedBytes > 0u) {
                effectiveEvictDelay = std::min(effectiveEvictDelay, 2.0);
            }
        }

        // Spread cold evictions across frames (<= 8 textures/frame) so EndSceneScanPass in dense cities
        // never triggers a single-frame burst of 100+ UpdateTileMappings calls.
        constexpr std::uint32_t kMaxEvictionsPerFrame = 8u;
        std::uint32_t evictedThisFrame = 0;

        std::scoped_lock lk(m_entriesMutex);
        for (auto& [id, entryPtr] : m_entries) {
            if (evictedThisFrame >= kMaxEvictionsPerFrame) {
                break;
            }
            auto& e = *entryPtr;
            if (e.releasedByOwner || e.destroyed.load(std::memory_order_acquire) || !e.initializedOnGpu || e.excluded) {
                continue;
            }
            if (e.targetMip > e.mappedTopMip &&
                (m_elapsedSeconds - e.lastNeededHighTime) >= effectiveEvictDelay) {
                if (EvictEntryToMip(e, e.targetMip)) {
                    ++evictedThisFrame;
                }
            }
        }
        m_evictionBacklog = (evictedThisFrame >= kMaxEvictionsPerFrame);
    }

    bool TiledTextureManager::EnsureCompactScratchBuffer(std::uint32_t neededTiles)
    {
        if (neededTiles == 0) {
            return true;
        }
        if (m_compactScratchBuffer && m_compactScratchTiles >= neededTiles) {
            return true;
        }
        const std::uint32_t allocTiles = std::max<std::uint32_t>(neededTiles, 64u);
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = allocTiles * kD3D11TileSizeBytes;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = 0;
        desc.MiscFlags = 0;

        Microsoft::WRL::ComPtr<ID3D11Buffer> buf;
        if (FAILED(m_device2->CreateBuffer(&desc, nullptr, &buf)) || !buf) {
            return false;
        }
        m_compactScratchBuffer = std::move(buf);
        m_compactScratchTiles = allocTiles;
        return true;
    }

    bool TiledTextureManager::RelocateStandardMip(
        TiledTextureEntry& entry,
        std::uint32_t mipIndex,
        std::uint32_t targetEndTile)
    {
        if (mipIndex >= entry.standardMips.size()) {
            return false;
        }
        auto& ms = entry.standardMips[mipIndex];
        if (!ms.mapped || ms.allocation.Empty() || ms.allocation.MaxEndTile() <= targetEndTile) {
            return false;
        }
        const std::uint32_t mipTiles =
            ms.tiling.WidthInTiles * ms.tiling.HeightInTiles * std::max<UINT>(1u, ms.tiling.DepthInTiles);
        if (mipTiles == 0 || !EnsureCompactScratchBuffer(mipTiles)) {
            return false;
        }

        auto newAlloc = m_tilePool.AllocateBelow(mipTiles, targetEndTile);
        if (!newAlloc) {
            return false;
        }

        D3D11_TILED_RESOURCE_COORDINATE coord{};
        coord.X = 0;
        coord.Y = 0;
        coord.Z = 0;
        coord.Subresource = mipIndex;

        D3D11_TILE_REGION_SIZE region{};
        region.NumTiles = mipTiles;
        region.bUseBox = TRUE;
        region.Width = ms.tiling.WidthInTiles;
        region.Height = static_cast<UINT16>(ms.tiling.HeightInTiles);
        region.Depth = static_cast<UINT16>(std::max<UINT>(1u, ms.tiling.DepthInTiles));

        // 1. Copy current texels out of the tail tiles into the scratch buffer.
        m_context2->CopyTiles(
            entry.texture,
            &coord,
            &region,
            m_compactScratchBuffer.Get(),
            0,
            D3D11_TILE_COPY_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER);

        // 2. Atomically remap this subresource to the low-offset tiles (Flags=0 preserves ordering)
        //    and issue a D3D11.2 TiledResourceBarrier before writing into reclaimed backing tiles.
        TileAllocation oldAlloc = std::move(ms.allocation);
        if (!MapStandardMip(entry, mipIndex, *newAlloc, /*noOverwrite=*/false)) {
            // Treat any failed relocation UpdateTileMappings as uncertain (D3D11 does not guarantee
            // atomicity on E_OUTOFMEMORY): attempt to restore oldAlloc and fence/quarantine newAlloc.
            TileAllocation restoreCopy = oldAlloc;
            if (!MapStandardMip(entry, mipIndex, restoreCopy, /*noOverwrite=*/false)) {
                if (mipIndex + 1u > entry.mappedTopMip) {
                    entry.mappedTopMip = std::min(mipIndex + 1u, entry.alwaysResidentMip);
                    entry.currentMinLod = std::max(entry.currentMinLod, static_cast<float>(entry.mappedTopMip));
                    m_context2->SetResourceMinLOD(entry.texture, entry.currentMinLod);
                }
                ms.mapped = false;
                entry.quarantinedAllocations.push_back(std::move(oldAlloc));
                entry.quarantinedAllocations.push_back(std::move(*newAlloc));
            } else {
                ms.allocation = std::move(oldAlloc);
                m_tilePool.ScheduleFree(std::move(*newAlloc), m_frameIndex + kTileReclaimFenceFrames);
            }
            return false;
        }
        m_context2->TiledResourceBarrier(nullptr, entry.texture);

        // 3. Copy texels from the scratch buffer into the newly mapped low-offset tiles,
        //    then barrier so subsequent shader reads observe the relocated tiles cleanly.
        m_context2->CopyTiles(
            entry.texture,
            &coord,
            &region,
            m_compactScratchBuffer.Get(),
            0,
            D3D11_TILE_COPY_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE);
        m_context2->TiledResourceBarrier(entry.texture, entry.texture);

        m_tilePool.ScheduleFree(std::move(oldAlloc), m_frameIndex + kTileReclaimFenceFrames);
        m_totalCompactedTiles.fetch_add(mipTiles, std::memory_order_relaxed);
        return true;
    }

    bool TiledTextureManager::RelocatePackedTail(
        TiledTextureEntry& entry,
        std::uint32_t targetEndTile)
    {
        if (!entry.packedTailMapped ||
            entry.packedMipDesc.NumTilesForPackedMips == 0 ||
            entry.packedTailAllocation.Empty() ||
            entry.packedTailAllocation.MaxEndTile() <= targetEndTile) {
            return false;
        }

        const UINT firstPacked = entry.packedMipDesc.NumStandardMips;
        if (firstPacked >= entry.mipLevels) {
            return false;
        }
        const UINT packedMipCount = entry.mipLevels - firstPacked;
        const UINT packedW = std::max<UINT>(1u, entry.width >> firstPacked);
        const UINT packedH = std::max<UINT>(1u, entry.height >> firstPacked);
        const auto layout = GetFormatLayout(entry.format);
        if (layout.blockCompressed && (packedW < 4u || packedH < 4u)) {
            return false;
        }

        const std::uint32_t tailTiles = entry.packedMipDesc.NumTilesForPackedMips;
        auto newAlloc = m_tilePool.AllocateBelow(tailTiles, targetEndTile);
        if (!newAlloc) {
            return false;
        }

        // D3D11 CopyTiles does not support packed mips; preserve packed mip contents via a tiny
        // temporary non-tiled Texture2D and CopySubresourceRegion (works on all D3D11.2 tiers).
        D3D11_TEXTURE2D_DESC tmpDesc{};
        tmpDesc.Width = packedW;
        tmpDesc.Height = packedH;
        tmpDesc.MipLevels = packedMipCount;
        tmpDesc.ArraySize = 1;
        tmpDesc.Format = entry.format;
        tmpDesc.SampleDesc.Count = 1;
        tmpDesc.Usage = D3D11_USAGE_DEFAULT;
        tmpDesc.BindFlags = 0;

        Microsoft::WRL::ComPtr<ID3D11Texture2D> tmpTex;
        if (FAILED(m_device2->CreateTexture2D(&tmpDesc, nullptr, &tmpTex)) || !tmpTex) {
            m_tilePool.FreeImmediate(*newAlloc);
            return false;
        }

        for (UINT i = 0; i < packedMipCount; ++i) {
            m_context2->CopySubresourceRegion(tmpTex.Get(), i, 0, 0, 0, entry.texture, firstPacked + i, nullptr);
        }

        TileAllocation oldAlloc = std::move(entry.packedTailAllocation);
        if (!MapPackedTail(entry, *newAlloc, /*noOverwrite=*/false)) {
            // Treat any failed packed-tail remap as uncertain: restore oldAlloc and fence/quarantine newAlloc.
            TileAllocation restoreCopy = oldAlloc;
            if (!MapPackedTail(entry, restoreCopy, /*noOverwrite=*/false)) {
                entry.packedTailMapped = false;
                entry.quarantinedAllocations.push_back(std::move(oldAlloc));
                entry.quarantinedAllocations.push_back(std::move(*newAlloc));
            } else {
                entry.packedTailAllocation = std::move(oldAlloc);
                m_tilePool.ScheduleFree(std::move(*newAlloc), m_frameIndex + kTileReclaimFenceFrames);
            }
            return false;
        }
        m_context2->TiledResourceBarrier(nullptr, entry.texture);

        for (UINT i = 0; i < packedMipCount; ++i) {
            m_context2->CopySubresourceRegion(entry.texture, firstPacked + i, 0, 0, 0, tmpTex.Get(), i, nullptr);
        }
        m_context2->TiledResourceBarrier(entry.texture, entry.texture);

        m_tilePool.ScheduleFree(std::move(oldAlloc), m_frameIndex + kTileReclaimFenceFrames);
        m_totalCompactedTiles.fetch_add(tailTiles, std::memory_order_relaxed);
        return true;
    }

    void TiledTextureManager::PollGpuFences()
    {
        if (!m_context2) {
            return;
        }
        while (!m_gpuFences.empty()) {
            auto& front = m_gpuFences.front();
            BOOL done = FALSE;
            // GetData is always non-blocking (returns S_FALSE if GPU hasn't retired the query yet).
            // Allow D3D11 to submit an otherwise-empty command buffer once the query is at least 1 frame old
            // (NVIDIA's D3D11 driver can defer empty-cmdbuf query retirement under DONOTFLUSH).
            const UINT flags = (m_frameIndex > front.frameIndex) ? 0u : D3D11_ASYNC_GETDATA_DONOTFLUSH;
            const HRESULT hr = m_context2->GetData(
                front.query.Get(),
                &done,
                sizeof(done),
                flags);
            if (hr == S_OK && done) {
                m_gpuCompletedFrame = std::max(m_gpuCompletedFrame, front.frameIndex);
                if (m_freeGpuQueries.size() < 32u) {
                    m_freeGpuQueries.push_back(std::move(front.query));
                }
                m_gpuFences.pop_front();
                continue;
            }
            if (FAILED(hr)) {
                // Device removed or query error; drop broken query without advancing completion.
                m_gpuFences.pop_front();
                continue;
            }
            break; // S_FALSE: GPU has not retired this frame yet
        }
    }

    void TiledTextureManager::IssueGpuFenceIfNeeded()
    {
        if (!m_device2 || !m_context2 || m_lastFencedFrame >= m_frameIndex) {
            return;
        }
        if (m_tilePool.GetStats().pendingFreeTiles == 0) {
            return;
        }
        if (m_gpuFences.size() >= 32u) {
            return;
        }
        Microsoft::WRL::ComPtr<ID3D11Query> query;
        if (!m_freeGpuQueries.empty()) {
            query = std::move(m_freeGpuQueries.back());
            m_freeGpuQueries.pop_back();
        } else {
            D3D11_QUERY_DESC qd{};
            qd.Query = D3D11_QUERY_EVENT;
            if (FAILED(m_device2->CreateQuery(&qd, &query)) || !query) {
                return;
            }
        }
        m_context2->End(query.Get());
        m_gpuFences.push_back(GpuFrameFence{ m_frameIndex, std::move(query) });
        m_lastFencedFrame = m_frameIndex;
    }

    VramSnapshot TiledTextureManager::QueryLiveVram() const
    {
        if (m_vramQueryOverride) {
            return m_vramQueryOverride();
        }

        VramSnapshot snap{};
        bool haveDxgi = false;
        std::uint64_t dxgiFree = 0;
        if (m_dxgiAdapter3) {
            DXGI_QUERY_VIDEO_MEMORY_INFO memInfo{};
            if (SUCCEEDED(m_dxgiAdapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memInfo)) &&
                memInfo.Budget > 0) {
                snap.budgetBytes = memInfo.Budget;
                snap.usageBytes = memInfo.CurrentUsage;
                dxgiFree = (memInfo.Budget > memInfo.CurrentUsage) ? (memInfo.Budget - memInfo.CurrentUsage) : 0;
                snap.freeBytes = dxgiFree;
                snap.valid = true;
                haveDxgi = true;
            }
        }

        if (m_hasAdapterLuid) {
            if (const auto kmt = gpu_memory::QueryDedicatedVram(m_adapterLuid)) {
                snap.demotedBytes = kmt->processDemoted;
                const std::uint64_t adapterFree = kmt->AdapterFree();
                if (haveDxgi) {
                    // Use the tighter of Windows process budget headroom and adapter-wide free VRAM.
                    snap.freeBytes = std::min(dxgiFree, adapterFree);
                } else if (kmt->adapterLimit > 0) {
                    snap.budgetBytes = kmt->adapterLimit;
                    snap.usageBytes = kmt->adapterResident;
                    snap.freeBytes = adapterFree;
                    snap.valid = true;
                }
            }
        }
        return snap;
    }

    void TiledTextureManager::UpdateVramReserveState(bool forceQuery)
    {
        constexpr double kVramPollIntervalSec = 0.5;
        if (!forceQuery && (m_elapsedSeconds - m_lastVramPollElapsed) < kVramPollIntervalSec) {
            return;
        }
        m_lastVramPollElapsed = m_elapsedSeconds;

        const VramSnapshot snap = QueryLiveVram();
        m_lastVramSnapshot = snap;

        if (m_config.vramReserveMB == 0u) {
            m_vramReserveEngaged.store(true, std::memory_order_release);
            return;
        }

        const bool wasEngaged = m_vramReserveEngaged.load(std::memory_order_relaxed);
        bool nextEngaged = wasEngaged;
        if (!snap.valid) {
            // Fail safe: if VRAM metrics are unavailable, stay engaged to prevent VRAM exhaustion.
            nextEngaged = true;
        } else {
            const std::uint64_t reserveBytes = static_cast<std::uint64_t>(m_config.vramReserveMB) * 1024ull * 1024ull;
            const std::uint64_t refillGapBytes = static_cast<std::uint64_t>(m_config.vramRefillGapMB) * 1024ull * 1024ull;
            const auto poolStats = m_tilePool.GetStats();
            const double poolPressure = (poolStats.budgetTiles > 0u)
                ? static_cast<double>(poolStats.liveTiles + poolStats.pendingFreeTiles) / static_cast<double>(poolStats.budgetTiles)
                : 0.0;

            if (!wasEngaged) {
                if (snap.freeBytes < reserveBytes || snap.demotedBytes > 0u || poolPressure >= 0.85) {
                    nextEngaged = true;
                }
            } else {
                // Hold engaged for at least 10 seconds (unless forceQuery from config change / test init)
                // and require wider pool headroom (< 60%) so the gate never oscillates near the pool cap.
                constexpr double kMinEngageHoldSeconds = 10.0;
                const bool holdElapsed =
                    forceQuery || ((m_elapsedSeconds - m_lastReserveStateChangeElapsed) >= kMinEngageHoldSeconds);
                if (holdElapsed &&
                    snap.freeBytes >= (reserveBytes + refillGapBytes) &&
                    snap.demotedBytes == 0u &&
                    poolPressure < 0.60) {
                    nextEngaged = false;
                }
            }
        }

        m_vramReserveEngaged.store(nextEngaged, std::memory_order_release);
        if (nextEngaged != wasEngaged) {
            m_lastReserveStateChangeElapsed = m_elapsedSeconds;
            if (nextEngaged) {
                m_evictionBacklog = true;
            }
            m_readDispatchDirty.store(true, std::memory_order_release);
            if (snap.valid) {
                constexpr double kMiB = 1024.0 * 1024.0;
                spdlog::info(
                    "[TiledTextures] VRAM-reserve gate {} (free={:.0f} MiB, usage={:.0f}/{:.0f} MiB, demoted={:.0f} MiB, reserve={} MiB +{} MiB gap)",
                    nextEngaged ? "ENGAGED" : "DISENGAGED",
                    static_cast<double>(snap.freeBytes) / kMiB,
                    static_cast<double>(snap.usageBytes) / kMiB,
                    static_cast<double>(snap.budgetBytes) / kMiB,
                    static_cast<double>(snap.demotedBytes) / kMiB,
                    m_config.vramReserveMB,
                    m_config.vramRefillGapMB);
            }
        }
    }

    void TiledTextureManager::SetVramQueryCallback(VramQueryCallback callback)
    {
        std::scoped_lock gpuLk(m_gpuMutex);
        m_vramQueryOverride = std::move(callback);
        UpdateVramReserveState(/*forceQuery=*/true);
    }

    void TiledTextureManager::CompactTilePool()
    {
        if (!m_allowExistingTextureOps.load(std::memory_order_acquire) || !m_config.enableCompaction) {
            return;
        }

        // Hold off compaction/shrinking right after active promotion bursts so we don't pay CopyTiles +
        // ResizeTilePool churn while the player is actively turning or loading into a busy area.
        if (m_lastPromotionFrame > 0 && m_frameIndex < m_lastPromotionFrame + kCompactPostPromoCooldownFrames) {
            return;
        }

        // Trim completely free trailing chunks gradually (at most kMaxTrimChunksPerStep = 128 MiB per step)
        // when no deferred frees are pending so ResizeTilePool returns VRAM smoothly without driver hitches.
        if (m_tilePool.GetStats().pendingFreeTiles == 0 &&
            (m_lastTrimFrame == 0 || m_frameIndex >= m_lastTrimFrame + kTrimShrinkCooldownFrames)) {
            if (m_tilePool.TrimIdleChunks(1, kMaxTrimChunksPerStep) > 0) {
                m_lastTrimFrame = m_frameIndex;
            }
        }

        std::uint32_t targetEndTile = 0;
        if (!m_tilePool.ShouldCompact(targetEndTile, 3u)) {
            if (m_compactScratchBuffer && m_frameIndex > m_lastCompactionFrame + 120u) {
                m_compactScratchBuffer.Reset();
                m_compactScratchTiles = 0;
            }
            return;
        }

        // Budget compaction to <= 256 tiles (16 MiB) per frame so ResizeTilePool shrinks smoothly with no hitches.
        constexpr std::uint32_t kMaxCompactTilesPerFrame = 256u;
        std::uint32_t relocatedThisFrame = 0;

        std::scoped_lock lk(m_entriesMutex);
        for (auto& [id, entryPtr] : m_entries) {
            if (relocatedThisFrame >= kMaxCompactTilesPerFrame) {
                break;
            }
            auto& e = *entryPtr;
            if (e.releasedByOwner || e.destroyed.load(std::memory_order_acquire) || !e.initializedOnGpu || !e.texture) {
                continue;
            }

            if (e.packedTailMapped && e.packedTailAllocation.MaxEndTile() > targetEndTile) {
                const std::uint32_t tiles = e.packedMipDesc.NumTilesForPackedMips;
                if (RelocatePackedTail(e, targetEndTile)) {
                    relocatedThisFrame += tiles;
                    m_lastCompactionFrame = m_frameIndex;
                }
            }

            for (std::uint32_t m = 0; m < e.standardMips.size() && relocatedThisFrame < kMaxCompactTilesPerFrame; ++m) {
                const auto& ms = e.standardMips[m];
                if (ms.mapped && ms.allocation.MaxEndTile() > targetEndTile) {
                    const std::uint32_t tiles = ms.allocation.totalTiles;
                    if (relocatedThisFrame > 0 && (relocatedThisFrame + tiles) > kMaxCompactTilesPerFrame) {
                        continue;
                    }
                    if (RelocateStandardMip(e, m, targetEndTile)) {
                        relocatedThisFrame += tiles;
                        m_lastCompactionFrame = m_frameIndex;
                    }
                }
            }
        }
    }

    void TiledTextureManager::DispatchReadRequests(bool pinnedLiveOnly)
    {
        if (!m_reader || m_config.compatibilityProbeOnly ||
            (!pinnedLiveOnly && m_ioPaused.load(std::memory_order_acquire))) {
            return;
        }
        if (!pinnedLiveOnly &&
            !m_readDispatchDirty.load(std::memory_order_acquire) &&
            m_frameIndex < m_nextReadRetryFrame) {
            return;
        }

        std::vector<ReadRequest> toQueue;
        std::vector<std::uint64_t> urgentUpgradeIds;
        {
            std::scoped_lock lk(m_entriesMutex);
            std::uint64_t earliestRetry = UINT64_MAX;
            bool anyDeferredByPool = false;
            if (!pinnedLiveOnly) {
                m_readDispatchDirty.store(false, std::memory_order_relaxed);
            }
            for (auto& [id, entryPtr] : m_entries) {
                auto& e = *entryPtr;
                if (e.releasedByOwner || e.destroyed.load(std::memory_order_acquire) || !e.initializedOnGpu) {
                    continue;
                }
                if (pinnedLiveOnly && e.pinnedLiveFrame < m_frameIndex) {
                    continue;
                }
                if (pinnedLiveOnly &&
                    ((e.ddsVerifyRequested && !e.ddsVerified && !e.ddsVerifyFailed) || e.readInFlight)) {
                    urgentUpgradeIds.push_back(e.id);
                }

                // 1. Queue one-time DDS header verification for newly bound paths so eviction becomes safe,
                //    or if a coarse texture was rebound to an excluded path and needs verification to promote to full-res.
                if (!e.ddsPath.empty() &&
                    (!e.excluded || e.mappedTopMip > e.minAllowedMip) &&
                    !e.ddsVerified && !e.ddsVerifyFailed && !e.ddsVerifyRequested) {
                    e.ddsVerifyRequested = true;
                    ReadRequest req{};
                    req.entryId = e.id;
                    req.pathGeneration = e.pathGeneration;
                    req.ddsPath = e.ddsPath;
                    req.verifyHeaderOnly = true;
                    req.urgentPinned = pinnedLiveOnly;
                    req.priority = pinnedLiveOnly ? 1e9f : 1.0f;
                    req.expectedWidth = e.width;
                    req.expectedHeight = e.height;
                    req.expectedMips = e.mipLevels;
                    req.expectedFormat = e.format;
                    toQueue.push_back(std::move(req));
                    continue;
                }

                // 2. Queue async mip promotion reads when demand exceeds currently mapped resolution.
                // Respect per-entry failure backoff/cap (M2), and when streaming is paused (forced full-res),
                // verify enough pool tiles are available for at least the next missing mip so reads don't loop.
                if (e.ddsVerified && !e.ddsVerifyFailed && !e.readInFlight &&
                    e.targetMip < e.mappedTopMip &&
                    e.readFailureCount < 3u) {
                    if (m_frameIndex < e.nextRetryFrame) {
                        earliestRetry = std::min(earliestRetry, e.nextRetryFrame);
                        continue;
                    }
                    if (pinnedLiveOnly || !m_streamingEnabled.load(std::memory_order_relaxed)) {
                        const std::uint32_t nextMip = e.mappedTopMip - 1u;
                        std::uint32_t neededTiles = 1u;
                        if (nextMip < e.standardMips.size()) {
                            const auto& t = e.standardMips[nextMip].tiling;
                            neededTiles = t.WidthInTiles * t.HeightInTiles * std::max<UINT>(1u, t.DepthInTiles);
                        }
                        if (m_tilePool.AvailableTiles() < neededTiles) {
                            anyDeferredByPool = true;
                            continue;
                        }
                    }
                    e.readInFlight = true;
                    e.requestedTopMip = e.targetMip;
                    ReadRequest req{};
                    req.entryId = e.id;
                    req.pathGeneration = e.pathGeneration;
                    req.ddsPath = e.ddsPath;
                    req.ddsHeader = e.ddsHeader;
                    req.firstMip = e.targetMip;
                    req.lastMip = e.mappedTopMip - 1u;
                    req.priority = pinnedLiveOnly
                        ? 1e9f
                        : (e.passMaxPriority + static_cast<float>(e.mappedTopMip - e.targetMip) * 200.0f);
                    req.verifyHeaderOnly = false;
                    req.urgentPinned = pinnedLiveOnly;
                    toQueue.push_back(std::move(req));
                }
            }
            if (!pinnedLiveOnly) {
                m_nextReadRetryFrame = earliestRetry;
                if (anyDeferredByPool) {
                    m_readDispatchDirty.store(true, std::memory_order_release);
                }
            }
        }

        if (toQueue.empty() && urgentUpgradeIds.empty()) {
            return;
        }

        bool wakeWorker = !toQueue.empty();
        {
            std::scoped_lock lk(m_workerMutex);
            for (auto& r : toQueue) {
                m_readQueue.push_back(std::move(r));
            }
            if (!urgentUpgradeIds.empty()) {
                for (auto& queued : m_readQueue) {
                    if (!queued.urgentPinned &&
                        std::find(urgentUpgradeIds.begin(), urgentUpgradeIds.end(), queued.entryId) != urgentUpgradeIds.end()) {
                        queued.urgentPinned = true;
                        queued.priority = 1e9f;
                        wakeWorker = true;
                    }
                }
            }
            if (!wakeWorker) {
                return;
            }
            // Keep highest-priority promotion reads at the back (pop_back = highest priority).
            // Urgent pinned loadscreen requests always sit at the very back so WorkerLoop can service
            // them even while regular world I/O is paused during LoadingMenu.
            std::sort(m_readQueue.begin(), m_readQueue.end(), [](const ReadRequest& a, const ReadRequest& b) {
                if (a.urgentPinned != b.urgentPinned) {
                    return !a.urgentPinned && b.urgentPinned;
                }
                if (a.verifyHeaderOnly != b.verifyHeaderOnly) {
                    return a.verifyHeaderOnly; // Promotions pop before background verifications
                }
                return a.priority < b.priority;
            });
        }
        m_workerCv.notify_all();
    }

    void TiledTextureManager::SetIoPaused(bool paused) noexcept
    {
        const bool prev = m_ioPaused.exchange(paused, std::memory_order_acq_rel);
        if (prev && !paused) {
            m_readDispatchDirty.store(true, std::memory_order_release);
            std::scoped_lock lk(m_workerMutex);
            m_workerCv.notify_all();
        }
    }

    void TiledTextureManager::SetAllowPinnedPromotionsOnly(bool allow) noexcept
    {
        const bool prev = m_allowPinnedPromotionsOnly.exchange(allow, std::memory_order_acq_rel);
        if (!prev && allow) {
            std::scoped_lock lk(m_workerMutex);
            m_workerCv.notify_all();
        }
    }

    void TiledTextureManager::WorkerLoop()
    {
        constexpr std::uint64_t kMaxCompletedReadBytes = 64ull * 1024ull * 1024ull;
        auto estimateReqBytes = [](const ReadRequest& r) noexcept -> std::uint64_t {
            if (r.verifyHeaderOnly) {
                return 0u;
            }
            std::uint64_t est = 0;
            for (std::uint32_t m = r.firstMip; m <= r.lastMip && m < r.ddsHeader.mips.size(); ++m) {
                const auto& ml = r.ddsHeader.mips[m];
                est += r.ddsHeader.expand24To32
                    ? (static_cast<std::uint64_t>(ml.width) * ml.height * 4ull)
                    : ml.byteSize;
            }
            return est;
        };
        auto findEligibleIndex = [this]() noexcept -> std::optional<std::size_t> {
            const bool allowPinned = m_allowPinnedPromotionsOnly.load(std::memory_order_acquire);
            const bool ioPaused = m_ioPaused.load(std::memory_order_acquire);
            const std::uint64_t outstanding = m_completedReadBytes.load(std::memory_order_acquire);
            // Scan from the back (highest priority) so header verifications and urgent pinned reads
            // are never head-of-line blocked behind regular promotions when the 64 MiB cap is full.
            for (std::size_t i = m_readQueue.size(); i > 0; --i) {
                const auto& cand = m_readQueue[i - 1];
                if (cand.urgentPinned && allowPinned) {
                    return i - 1;
                }
                if (ioPaused) {
                    continue;
                }
                if (cand.verifyHeaderOnly || cand.urgentPinned) {
                    return i - 1;
                }
                if (outstanding < kMaxCompletedReadBytes) {
                    return i - 1;
                }
            }
            return std::nullopt;
        };

        while (!m_shutdown.load(std::memory_order_acquire)) {
            ReadRequest req{};
            std::uint64_t reservedBytes = 0;
            {
                std::unique_lock lk(m_workerMutex);
                m_workerCv.wait(lk, [&] {
                    return m_shutdown.load(std::memory_order_acquire) || findEligibleIndex().has_value();
                });
                if (m_shutdown.load(std::memory_order_acquire)) {
                    break;
                }
                const auto idxOpt = findEligibleIndex();
                if (!idxOpt) {
                    continue;
                }
                req = std::move(m_readQueue[*idxOpt]);
                m_readQueue.erase(m_readQueue.begin() + static_cast<std::ptrdiff_t>(*idxOpt));
                // Pre-reserve estimated payload bytes under m_workerMutex before disk I/O so two
                // workers cannot both pass the 64 MiB cap simultaneously.
                reservedBytes = estimateReqBytes(req);
                if (reservedBytes > 0u) {
                    m_completedReadBytes.fetch_add(reservedBytes, std::memory_order_acq_rel);
                }
            }

            // Stale-read cancellation: check live entry state BEFORE hitting disk/BSA so textures
            // the player already walked past or unloaded waste zero I/O bandwidth.
            if (!req.verifyHeaderOnly) {
                bool stillNeeded = false;
                {
                    std::scoped_lock lk(m_entriesMutex);
                    if (const auto it = m_entries.find(req.entryId); it != m_entries.end()) {
                        auto& e = *it->second;
                        const bool alive = !e.releasedByOwner &&
                                           !e.destroyed.load(std::memory_order_acquire) &&
                                           e.initializedOnGpu &&
                                           e.pathGeneration == req.pathGeneration;
                        if (alive && e.targetMip < e.mappedTopMip && req.lastMip + 1u == e.mappedTopMip) {
                            stillNeeded = true;
                        } else if (e.pathGeneration == req.pathGeneration) {
                            e.readInFlight = false;
                            if (alive && e.targetMip < e.mappedTopMip) {
                                m_readDispatchDirty.store(true, std::memory_order_release);
                            }
                        }
                    }
                }
                if (!stillNeeded) {
                    if (reservedBytes > 0u) {
                        std::scoped_lock wl(m_workerMutex);
                        const std::uint64_t cur = m_completedReadBytes.load(std::memory_order_acquire);
                        m_completedReadBytes.store(cur > reservedBytes ? (cur - reservedBytes) : 0u, std::memory_order_release);
                        m_workerCv.notify_all();
                    }
                    m_cancelledStaleReads.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
            }

            CompletedRead result{};
            result.entryId = req.entryId;
            result.pathGeneration = req.pathGeneration;
            result.headerVerifyOnly = req.verifyHeaderOnly;
            result.firstMip = req.firstMip;
            result.lastMip = req.lastMip;

            if (req.verifyHeaderOnly) {
                std::string err;
                if (auto hdr = m_reader->ReadHeader(req.ddsPath, &err)) {
                    if (hdr->width == req.expectedWidth &&
                        hdr->height == req.expectedHeight &&
                        hdr->mipCount == req.expectedMips &&
                        AreFormatsCompatible(hdr->format, req.expectedFormat)) {
                        result.verifiedHeader = std::move(*hdr);
                        result.success = true;
                    } else {
                        result.error = "DDS header mismatch with live D3D11 texture";
                    }
                } else {
                    result.error = std::move(err);
                }
            } else {
                result.success = m_reader->ReadMips(
                    req.ddsPath,
                    req.ddsHeader,
                    req.firstMip,
                    req.lastMip,
                    result.payloads,
                    &result.error);
                for (const auto& p : result.payloads) {
                    result.payloadBytes += p.bytes.size();
                }
            }

            // Reconcile pre-reserved estimate with actual payload bytes under m_workerMutex.
            if (result.payloadBytes != reservedBytes) {
                std::scoped_lock wl(m_workerMutex);
                const std::uint64_t cur = m_completedReadBytes.load(std::memory_order_acquire);
                const std::uint64_t base = (cur > reservedBytes) ? (cur - reservedBytes) : 0u;
                m_completedReadBytes.store(base + result.payloadBytes, std::memory_order_release);
                if (result.payloadBytes < reservedBytes) {
                    m_workerCv.notify_all();
                }
            }

            {
                std::scoped_lock lk(m_completedMutex);
                m_completedReads.push_back(std::move(result));
            }
        }
    }

    void TiledTextureManager::TickRenderThread(double deltaSeconds)
    {
        if (!m_supported || m_deviceRemoved.load(std::memory_order_acquire)) {
            return;
        }
        std::scoped_lock gpuLk(m_gpuMutex);
        if (!m_device2 || !m_context2) {
            return;
        }
        const HRESULT removedReason = m_device2->GetDeviceRemovedReason();
        if (FAILED(removedReason)) {
            if (!m_deviceRemoved.exchange(true, std::memory_order_acq_rel)) {
                spdlog::error(
                    "[TiledTextures] D3D11 device removed (reason={:#010x}); pausing all tiled texture GPU operations",
                    static_cast<std::uint32_t>(removedReason));
            }
            return;
        }

        m_renderThreadId.store(::GetCurrentThreadId(), std::memory_order_relaxed);
        const double clampedDt = std::clamp(deltaSeconds, 0.0, 0.25);
        ++m_frameIndex;
        m_elapsedSeconds += clampedDt;
        m_elapsedSecondsAtomic.store(m_elapsedSeconds, std::memory_order_relaxed);

        PollGpuFences();
        UpdateVramReserveState(/*forceQuery=*/false);
        ProcessDestroyedEntries(/*fullSweep=*/false);
        // Advance growth-cooldown clock on the real render-frame counter even when no GPU-fenced
        // frees are pending, while still gating tile reclamation on BOTH CPU frames AND GPU event retirement.
        m_tilePool.AdvanceFrame(m_frameIndex);
        const std::uint64_t safeReclaimFrame =
            std::min(m_frameIndex, m_gpuCompletedFrame + kTileReclaimFenceFrames);
        m_tilePool.Reclaim(safeReclaimFrame);
        if (DrainPendingInits()) {
            // Catch any ephemeral texture whose owner already released it before DrainPendingInits finished
            // so CompactTilePool cannot touch it later in the same tick.
            ProcessDestroyedEntries(/*fullSweep=*/true);
        }

        // Only touch existing raw ID3D11Texture2D pointers (SetResourceMinLOD, UpdateTileMappings,
        // UpdateSubresource) when no other thread is concurrently unloading cells and releasing textures.
        // During LoadingMenu, allowPinnedOnly narrowly promotes ONLY textures pinned live on THIS frame
        // (e.g. MistMenu::loadScreenModel) without evicting, compacting, or touching world textures.
        if (m_allowExistingTextureOps.load(std::memory_order_acquire)) {
            ApplyCompletedReads(/*pinnedLiveOnly=*/false);
            AdvanceMinLodFades(clampedDt);
            EvaluateEvictions();
            CompactTilePool();
            DispatchReadRequests(/*pinnedLiveOnly=*/false);
        } else if (m_allowPinnedPromotionsOnly.load(std::memory_order_acquire)) {
            ApplyCompletedReads(/*pinnedLiveOnly=*/true);
            // Snap SetResourceMinLOD immediately for any live-pinned loadscreen texture whose
            // top mip is already mapped (e.g. entered LoadingMenu mid-fade) without touching world textures.
            {
                std::scoped_lock lk(m_entriesMutex);
                for (auto& [id, entryPtr] : m_entries) {
                    auto& e = *entryPtr;
                    if (e.pinnedLiveFrame < m_frameIndex ||
                        e.releasedByOwner || e.destroyed.load(std::memory_order_acquire) || !e.initializedOnGpu) {
                        continue;
                    }
                    const float goalLod = static_cast<float>(e.mappedTopMip);
                    if (e.currentMinLod > goalLod) {
                        e.currentMinLod = goalLod;
                        e.snapNextFade = false;
                        m_context2->SetResourceMinLOD(e.texture, e.currentMinLod);
                    }
                }
            }
            DispatchReadRequests(/*pinnedLiveOnly=*/true);
        }

        IssueGpuFenceIfNeeded();

        const auto poolStats = m_tilePool.GetStats();
        m_cachedPoolUsedTiles.store(poolStats.liveTiles + poolStats.pendingFreeTiles, std::memory_order_relaxed);
        m_cachedPoolBudgetTiles.store(poolStats.budgetTiles, std::memory_order_relaxed);
    }

    void TiledTextureManager::ApplyRuntimeConfig(const Config& newConfig)
    {
        std::scoped_lock gpuLk(m_gpuMutex);
        std::scoped_lock lk(m_entriesMutex);
        m_config.statsIntervalSeconds = newConfig.statsIntervalSeconds;
        m_config.enableCompaction = newConfig.enableCompaction;
        m_config.minResidentDimension = newConfig.minResidentDimension;
        m_config.maxResidentDimension = newConfig.maxResidentDimension;
        m_config.safetyMultiplier = newConfig.safetyMultiplier;
        m_config.lodBias = newConfig.lodBias;
        m_config.fadeDurationMs = newConfig.fadeDurationMs;
        m_config.evictDelaySeconds = newConfig.evictDelaySeconds;
        m_config.uploadBudgetMBPerFrame = newConfig.uploadBudgetMBPerFrame;
        m_config.sceneScanBudgetMs = newConfig.sceneScanBudgetMs;
        const bool reserveSettingsChanged =
            (m_config.vramReserveMB != newConfig.vramReserveMB) ||
            (m_config.vramRefillGapMB != newConfig.vramRefillGapMB);
        m_config.vramReserveMB = newConfig.vramReserveMB;
        m_config.vramRefillGapMB = newConfig.vramRefillGapMB;
        m_config.pin3DPreviewsFullRes = newConfig.pin3DPreviewsFullRes;
        m_config.exclusionSubstrings = newConfig.exclusionSubstrings;
        m_config.grassExclusionSubstrings = newConfig.grassExclusionSubstrings;
        m_config.requireCtrlShift = newConfig.requireCtrlShift;
        m_config.toggleHotkey = newConfig.toggleHotkey;
        m_config.fadeTestHotkey = newConfig.fadeTestHotkey;
        m_config.reloadConfigHotkey = newConfig.reloadConfigHotkey;
        m_config.statusHotkey = newConfig.statusHotkey;

        for (auto& [id, ptr] : m_entries) {
            auto& e = *ptr;
            e.alwaysResidentMip = ComputeAlwaysResidentMip(
                e.width, e.height, e.packedMipDesc.NumStandardMips, e.packedMipDesc.NumTilesForPackedMips);
            e.minAllowedMip = ComputeMinAllowedMip(e.width, e.height, e.alwaysResidentMip);
            if (!e.ddsPath.empty()) {
                e.excluded = m_config.IsExcludedPath(e.ddsPath) ||
                             m_config.IsGrassExclusionPath(e.ddsPath);
            }
            if (e.targetMip < e.minAllowedMip) {
                e.targetMip = e.minAllowedMip;
            }
            if (e.targetMip > e.alwaysResidentMip) {
                e.targetMip = e.alwaysResidentMip;
            }
        }
        if (reserveSettingsChanged) {
            UpdateVramReserveState(/*forceQuery=*/true);
        }
        m_evictionBacklog = true;
        m_readDispatchDirty.store(true, std::memory_order_release);
    }

    void TiledTextureManager::SetStreamingEnabled(bool enabled)
    {
        m_streamingEnabled.store(enabled && !m_config.compatibilityProbeOnly, std::memory_order_release);
        if (!enabled) {
            // Promote all tracked textures to full allowed resolution.
            std::scoped_lock lk(m_entriesMutex);
            for (auto& [id, ptr] : m_entries) {
                ptr->targetMip = ptr->minAllowedMip;
                ptr->lastNeededHighTime = m_elapsedSeconds;
            }
            m_readDispatchDirty.store(true, std::memory_order_release);
        } else {
            // Drop any queued or already-completed full-res promotion reads left over from F10 PAUSED mode
            // and stop re-requesting full-res promotions until the next scene scan pass establishes real demand.
            std::vector<std::uint64_t> cancelledIds;
            {
                std::scoped_lock wl(m_workerMutex);
                auto it = m_readQueue.begin();
                while (it != m_readQueue.end()) {
                    if (!it->verifyHeaderOnly) {
                        cancelledIds.push_back(it->entryId);
                        it = m_readQueue.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            std::uint64_t removedBytes = 0;
            {
                std::scoped_lock cl(m_completedMutex);
                auto it = m_completedReads.begin();
                while (it != m_completedReads.end()) {
                    if (!it->headerVerifyOnly) {
                        cancelledIds.push_back(it->entryId);
                        removedBytes += it->payloadBytes;
                        it = m_completedReads.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            if (removedBytes > 0) {
                std::scoped_lock wl(m_workerMutex);
                const std::uint64_t cur = m_completedReadBytes.load(std::memory_order_acquire);
                m_completedReadBytes.store(cur > removedBytes ? (cur - removedBytes) : 0u, std::memory_order_release);
                m_workerCv.notify_all();
            }
            {
                std::scoped_lock lk(m_entriesMutex);
                for (std::uint64_t id : cancelledIds) {
                    if (const auto eit = m_entries.find(id); eit != m_entries.end()) {
                        eit->second->readInFlight = false;
                    }
                }
                for (auto& [id, ptr] : m_entries) {
                    if (!ptr->excluded && ptr->targetMip < ptr->mappedTopMip) {
                        ptr->targetMip = ptr->mappedTopMip;
                    }
                }
            }
        }
    }

    bool TiledTextureManager::IsStreamingEnabled() const noexcept
    {
        return m_streamingEnabled.load(std::memory_order_relaxed);
    }

    void TiledTextureManager::TriggerFadeTestSweep()
    {
        if (!m_supported || !m_allowExistingTextureOps.load(std::memory_order_acquire)) {
            return;
        }
        std::scoped_lock gpuLk(m_gpuMutex);
        std::scoped_lock lk(m_entriesMutex);
        for (auto& [id, ptr] : m_entries) {
            auto& e = *ptr;
            if (e.releasedByOwner || e.destroyed.load(std::memory_order_acquire) || !e.initializedOnGpu || !e.texture) {
                continue;
            }
            // Start all textures visually soft at the coarsest safely-mapped mip (>= mappedTopMip)
            // and smoothly fade them back to mappedTopMip (never expose unmapped mips after live
            // MinResidentDimension increases).
            const std::uint32_t startMip = std::max(e.alwaysResidentMip, e.mappedTopMip);
            e.currentMinLod = static_cast<float>(startMip);
            m_context2->SetResourceMinLOD(e.texture, e.currentMinLod);
            if (e.currentMinLod > static_cast<float>(e.mappedTopMip)) {
                MarkEntryFadingLocked(e);
            }
        }
    }

    std::optional<float> TiledTextureManager::GetTextureCurrentMinLod(ID3D11Texture2D* texture) const
    {
        std::scoped_lock lk(m_entriesMutex);
        const auto it = m_ptrToId.find(texture);
        if (it == m_ptrToId.end()) {
            return std::nullopt;
        }
        const auto eit = m_entries.find(it->second);
        return (eit != m_entries.end()) ? std::optional<float>(eit->second->currentMinLod) : std::nullopt;
    }

    std::optional<std::uint32_t> TiledTextureManager::GetTextureMappedTopMip(ID3D11Texture2D* texture) const
    {
        std::scoped_lock lk(m_entriesMutex);
        const auto it = m_ptrToId.find(texture);
        if (it == m_ptrToId.end()) {
            return std::nullopt;
        }
        const auto eit = m_entries.find(it->second);
        return (eit != m_entries.end()) ? std::optional<std::uint32_t>(eit->second->mappedTopMip) : std::nullopt;
    }

    std::optional<TextureDiagInfo> TiledTextureManager::GetTextureDiagInfo(ID3D11Texture2D* texture) const
    {
        if (!texture) {
            return std::nullopt;
        }
        std::scoped_lock lk(m_entriesMutex);
        const auto it = m_ptrToId.find(texture);
        if (it == m_ptrToId.end()) {
            return std::nullopt;
        }
        const auto eit = m_entries.find(it->second);
        if (eit == m_entries.end()) {
            return std::nullopt;
        }
        const auto& e = *eit->second;
        TextureDiagInfo info{};
        info.entryId = e.id;
        info.ddsPath = e.ddsPath;
        info.width = e.width;
        info.height = e.height;
        info.mappedTopMip = e.mappedTopMip;
        info.targetMip = e.targetMip;
        info.alwaysResidentMip = e.alwaysResidentMip;
        info.currentMinLod = e.currentMinLod;
        info.passMaxRequiredPx = e.passMaxRequiredPx;
        info.initializedOnGpu = e.initializedOnGpu;
        info.ddsVerified = e.ddsVerified;
        info.ddsVerifyFailed = e.ddsVerifyFailed;
        info.excluded = e.excluded;
        info.seenThisPass = e.seenThisPass;
        info.readInFlight = e.readInFlight;
        return info;
    }

    StreamerTelemetry TiledTextureManager::GetTelemetry() const
    {
        StreamerTelemetry t{};
        std::scoped_lock gpuLk(m_gpuMutex);
        t.tiledResourcesSupported = m_supported;
        t.tiledTier = m_tiledTier;
        t.streamingActive = m_streamingEnabled.load(std::memory_order_relaxed);
        t.vramReserveMode = (m_config.vramReserveMB > 0u);
        t.vramReserveEngaged = m_vramReserveEngaged.load(std::memory_order_relaxed);
        t.pinnedPreviewTextures = m_lastPassPinnedCount.load(std::memory_order_relaxed);
        t.vram = m_lastVramSnapshot;
        t.frameIndex = m_frameIndex;
        t.totalPromotions = m_totalPromotions.load(std::memory_order_relaxed);
        t.totalEvictions = m_totalEvictions.load(std::memory_order_relaxed);
        t.totalCreatedTiled = m_totalCreatedTiled.load(std::memory_order_relaxed);
        t.totalSkipped = m_totalSkipped.load(std::memory_order_relaxed);
        t.totalLoadCaptured = m_totalLoadCaptured.load(std::memory_order_relaxed);
        t.totalCompactedTiles = m_totalCompactedTiles.load(std::memory_order_relaxed);
        t.totalCancelledStaleReads = m_cancelledStaleReads.load(std::memory_order_relaxed);
        t.completedReadQueueBytes = m_completedReadBytes.load(std::memory_order_relaxed);
        t.pool = m_tilePool.GetStats();

        {
            std::scoped_lock lk(m_entriesMutex);
            for (const auto& [id, ptr] : m_entries) {
                const auto& e = *ptr;
                if (e.destroyed.load(std::memory_order_acquire)) {
                    continue;
                }
                ++t.trackedTextures;
                if (!e.ddsPath.empty()) ++t.boundPathTextures;
                if (e.ddsVerified) ++t.verifiedDdsTextures;
                if (e.readInFlight) ++t.inFlightReads;
                if (e.currentMinLod > static_cast<float>(e.mappedTopMip) + 0.01f) ++t.activeFadingTextures;
                t.fullMipChainBytes += e.fullChainBytes;
                t.residentMipBytes += ComputeMappedLogicalBytes(e.format, e.width, e.height, e.mipLevels, e.mappedTopMip);
            }
        }
        {
            std::scoped_lock lk(m_pendingInitMutex);
            t.pendingInitCount = static_cast<std::uint32_t>(m_pendingInits.size());
        }
        return t;
    }
}
