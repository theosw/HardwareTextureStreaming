#pragma once

#include "core/Config.h"
#include "core/DDSParser.h"
#include "core/DDSReader.h"
#include "core/FastPtrTable.h"
#include "core/TilePool.h"

#include <d3d11_2.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace stt
{
    using CreateTexture2DFn = HRESULT(STDMETHODCALLTYPE*)(
        ID3D11Device*,
        const D3D11_TEXTURE2D_DESC*,
        const D3D11_SUBRESOURCE_DATA*,
        ID3D11Texture2D**);

    // Optional callback used on deferred off-thread creations to acquire the render-frame
    // mutex strictly around committing the PendingInit packet (between Renderer::End and the
    // next Renderer::Begin), preventing a loader from returning an uninitialized texture mid-frame.
    using FrameCommitLockFn = bool (*)(bool (*commitFn)(void*), void* ctx);

    struct ScanPassSummary
    {
        std::uint32_t totalActive = 0;
        std::uint32_t seenTextures = 0;
        std::uint32_t unseenTextures = 0;
        std::uint32_t pinnedOrExcluded = 0;
        std::uint32_t targetMip0 = 0;
        std::uint32_t targetMip1 = 0;
        std::uint32_t targetMip2 = 0;
        std::uint32_t targetMip3Plus = 0;
    };

    struct TextureDiagInfo
    {
        std::uint64_t entryId = 0;
        std::string ddsPath;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t mappedTopMip = 0;
        std::uint32_t targetMip = 0;
        std::uint32_t alwaysResidentMip = 0;
        float currentMinLod = 0.0f;
        float passMaxRequiredPx = 0.0f;
        bool initializedOnGpu = false;
        bool ddsVerified = false;
        bool ddsVerifyFailed = false;
        bool excluded = false;
        bool seenThisPass = false;
        bool readInFlight = false;
    };

    struct VramSnapshot
    {
        std::uint64_t budgetBytes = 0;
        std::uint64_t usageBytes = 0;
        std::uint64_t freeBytes = 0;
        std::uint64_t demotedBytes = 0;
        bool valid = false;
    };

    using VramQueryCallback = std::function<VramSnapshot()>;

    struct StreamerTelemetry
    {
        bool tiledResourcesSupported = false;
        D3D11_TILED_RESOURCES_TIER tiledTier = D3D11_TILED_RESOURCES_NOT_SUPPORTED;
        bool streamingActive = true;
        bool vramReserveMode = false;
        bool vramReserveEngaged = true;

        std::uint64_t frameIndex = 0;
        std::uint32_t trackedTextures = 0;
        std::uint32_t boundPathTextures = 0;
        std::uint32_t verifiedDdsTextures = 0;
        std::uint32_t activeFadingTextures = 0;
        std::uint32_t pinnedPreviewTextures = 0;
        std::uint32_t pendingInitCount = 0;
        std::uint32_t inFlightReads = 0;

        std::uint64_t fullMipChainBytes = 0;   // What Skyrim would have used without streaming
        std::uint64_t residentMipBytes = 0;    // Current logical bytes of mapped mips
        std::uint64_t totalPromotions = 0;
        std::uint64_t totalEvictions = 0;
        std::uint64_t totalCreatedTiled = 0;
        std::uint64_t totalSkipped = 0;
        std::uint64_t totalLoadCaptured = 0;
        std::uint64_t totalCompactedTiles = 0;
        std::uint64_t totalCancelledStaleReads = 0;
        std::uint64_t completedReadQueueBytes = 0;

        VramSnapshot vram{};
        TilePoolStats pool{};
    };

    // Core D3D11.2 Tiled Resource texture streaming engine.
    // Owns the TilePool, tracks all tiled textures, runs background DDS reader threads,
    // handles smooth SetResourceMinLOD fades, and reclaims tiles safely on texture destruction.
    class TiledTextureManager
    {
    public:
        TiledTextureManager();
        ~TiledTextureManager();

        TiledTextureManager(const TiledTextureManager&) = delete;
        TiledTextureManager& operator=(const TiledTextureManager&) = delete;

        // Initializes the manager on a live D3D11 device + immediate context.
        // Returns true if D3D11.2 tiled resources are supported and active.
        bool Initialize(
            ID3D11Device* device,
            ID3D11DeviceContext* immediateContext,
            const Config& config,
            std::shared_ptr<IDDSFileReader> reader);

        void Shutdown();

        // Fast lock-free pre-check matching TryCreateTiledTexture's eligibility filter.
        [[nodiscard]] bool IsCandidateForTiled(
            const D3D11_TEXTURE2D_DESC* desc,
            const D3D11_SUBRESOURCE_DATA* initialData) const noexcept;

        // Intercepts CreateTexture2D. Returns true if the texture was created as a tiled resource
        // (and *ppTexture2D was populated); returns false if caller should invoke original CreateTexture2D.
        bool TryCreateTiledTexture(
            CreateTexture2DFn originalCreateTexture2D,
            ID3D11Device* device,
            const D3D11_TEXTURE2D_DESC* desc,
            const D3D11_SUBRESOURCE_DATA* initialData,
            ID3D11Texture2D** ppTexture2D,
            std::string_view knownDdsPath = {},
            const DDSHeaderInfo* knownDdsHeader = nullptr,
            bool forceInitialFullRes = false,
            FrameCommitLockFn frameCommitLock = nullptr);

        // Hot-reloads runtime-tunable streaming config fields (LodBias, MaxResidentDimension,
        // MinResidentDimension, FadeDurationMs, EvictDelaySeconds, Exclusions, etc.) live.
        void ApplyRuntimeConfig(const Config& newConfig);

        // Associates a Skyrim DDS asset path with an already-tracked tiled texture.
        // Safe to call repeatedly from the scene scanner; binds once per texture.
        void BindTexturePath(ID3D11Texture2D* texture, std::string_view rawDdsPath);

        // Records screen-space texel demand for a texture during a scene-scan pass.
        // If pinnedFullRes is true (e.g. inventory 3D preview), demands Mip 0 immediately.
        void RecordDemand(
            ID3D11Texture2D* texture,
            float requiredPixels,
            float priority,
            bool pinnedFullRes = false);

        // Batched scene-scanner handoff: binds authoritative paths (once per texture lifetime)
        // and records demand for an entire frame slice under a single entries mutex acquisition.
        void SubmitDemandBatch(std::span<const DemandBatchItem> items);

        // Marks completion of one full scene-scan pass so cold textures can age toward eviction.
        // activePassDurationSec (when >= 0) supplies the active scanning time excluding idle pauses.
        void EndSceneScanPass(ScanPassSummary* outSummary = nullptr, double activePassDurationSec = -1.0);

        // Executes render-thread work once per frame (inside BSGraphics::Renderer::Begin or test loop):
        // - probes owner refcounts and processes destroyed textures safely on the render thread
        // - reclaims GPU-event-fenced freed tiles (>= 8 frames + hardware query retirement)
        // - drains newly created off-thread tiled textures
        // - applies completed async DDS mip uploads within UploadBudgetMBPerFrame
        // - smoothly interpolates SetResourceMinLOD
        // - evicts cold/over-budget top mips
        // - compacts and trims the tile pool when enabled
        // - queues highest-priority async DDS promotion reads
        void TickRenderThread(double deltaSeconds);

        // A/B debug toggles and runtime gating.
        void SetStreamingEnabled(bool enabled);
        [[nodiscard]] bool IsStreamingEnabled() const noexcept;
        void TriggerFadeTestSweep();

        // When true, TryCreateTiledTexture never touches ID3D11DeviceContext directly;
        // all GPU tile mapping and initial uploads happen exclusively inside TickRenderThread.
        // Enable in Skyrim so CreateTexture2D on any thread can never race with rendering.
        void SetDeferAllGpuInits(bool defer) noexcept { m_deferAllGpuInits.store(defer, std::memory_order_release); }

        // Pauses dispatching and popping background DDS reads (e.g. during Skyrim loading screens).
        void SetIoPaused(bool paused) noexcept;
        [[nodiscard]] bool IsIoPaused() const noexcept { return m_ioPaused.load(std::memory_order_relaxed); }

        // Gates operations on already-live textures (ApplyCompletedReads, AdvanceMinLodFades,
        // EvaluateEvictions, DispatchReadRequests). Must be false whenever another thread may be
        // unloading cells and releasing ID3D11Texture2D objects (e.g. Skyrim's loading screen thread).
        void SetAllowExistingTextureOps(bool allow) noexcept
        {
            m_allowExistingTextureOps.store(allow, std::memory_order_release);
        }
        [[nodiscard]] bool AllowExistingTextureOps() const noexcept
        {
            return m_allowExistingTextureOps.load(std::memory_order_relaxed);
        }

        // Narrower companion to SetAllowExistingTextureOps for LoadingMenu 3D loadscreen models:
        // when AllowExistingTextureOps is false, allows urgent promotion/verification ONLY for
        // textures pinned live on the current render frame (no evictions, no compaction, no
        // touches to arbitrary world textures).
        void SetAllowPinnedPromotionsOnly(bool allow) noexcept;

        [[nodiscard]] bool IsSupported() const noexcept { return m_supported; }
        [[nodiscard]] StreamerTelemetry GetTelemetry() const;
        [[nodiscard]] std::optional<float> GetTextureCurrentMinLod(ID3D11Texture2D* texture) const;
        [[nodiscard]] std::optional<std::uint32_t> GetTextureMappedTopMip(ID3D11Texture2D* texture) const;
        [[nodiscard]] std::optional<TextureDiagInfo> GetTextureDiagInfo(ID3D11Texture2D* texture) const;

        // Enables higher per-frame upload throughput (24 MiB/frame) right after load/cell transitions
        // so visible textures around the player finish sharpening before the post-load fade-in clears.
        void SetLoadBurstMode(bool burst) noexcept { m_loadBurstMode.store(burst, std::memory_order_release); }
        void SetSnapFades(bool snap) noexcept { m_snapFades.store(snap, std::memory_order_release); }

        // Marks the current thread as the render thread (used by Initialize and hooks).
        void SetRenderThreadId(std::uint32_t threadId) noexcept { m_renderThreadId.store(threadId, std::memory_order_relaxed); }

        // Optional override for live VRAM sampling (used by deterministic Catch2 tests).
        void SetVramQueryCallback(VramQueryCallback callback);
        [[nodiscard]] bool IsVramReserveEngaged() const noexcept
        {
            return m_vramReserveEngaged.load(std::memory_order_relaxed);
        }

    private:
        struct LifetimeHub
        {
            std::mutex mutex;
            std::vector<std::uint64_t> destroyedIds;
            bool managerAlive = true;
        };

        struct MipState
        {
            D3D11_SUBRESOURCE_TILING tiling{};
            TileAllocation allocation{};
            bool mapped = false;
        };

        struct InitialMipUpload
        {
            std::uint32_t mipIndex = 0;
            std::uint32_t rowPitch = 0;
            std::uint32_t slicePitch = 0;
            std::vector<std::uint8_t> bytes;
        };

        struct PendingInit
        {
            std::uint64_t entryId = 0;
            Microsoft::WRL::ComPtr<ID3D11Texture2D> textureRef; // Strong ref keeps texture alive until GPU init finishes
            std::uint32_t initialTopMip = 0;
            std::uint32_t reservedTiles = 0;
            std::uint32_t retryCount = 0;
            std::vector<InitialMipUpload> mips;
        };

        struct ReadRequest
        {
            std::uint64_t entryId = 0;
            std::uint32_t pathGeneration = 0;
            std::string ddsPath;
            DDSHeaderInfo ddsHeader;
            std::uint32_t firstMip = 0;
            std::uint32_t lastMip = 0;
            float priority = 0.0f;
            bool verifyHeaderOnly = false;
            bool urgentPinned = false;
            std::uint32_t expectedWidth = 0;
            std::uint32_t expectedHeight = 0;
            std::uint32_t expectedMips = 0;
            DXGI_FORMAT expectedFormat = DXGI_FORMAT_UNKNOWN;
        };

        struct CompletedRead
        {
            std::uint64_t entryId = 0;
            std::uint32_t pathGeneration = 0;
            bool headerVerifyOnly = false;
            bool success = false;
            std::uint32_t firstMip = 0;
            std::uint32_t lastMip = 0;
            std::uint32_t requeueCount = 0;
            std::uint64_t payloadBytes = 0;
            DDSHeaderInfo verifiedHeader{};
            std::vector<ReadMipPayload> payloads;
            std::string error;
        };

        struct TiledTextureEntry
        {
            std::uint64_t id = 0;
            ID3D11Texture2D* texture = nullptr;                 // Raw key for m_ptrToId
            Microsoft::WRL::ComPtr<ID3D11Texture2D> textureRef; // Strong ref eliminates off-thread UAF; released on render thread when refcount drops to 1
            std::atomic<bool> destroyed{ false };
            bool releasedByOwner = false;
            bool initAbandoned = false;

            std::uint32_t width = 0;
            std::uint32_t height = 0;
            std::uint32_t mipLevels = 0;
            DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
            std::uint64_t fullChainBytes = 0;

            D3D11_PACKED_MIP_DESC packedMipDesc{};
            TileAllocation packedTailAllocation{};
            bool packedTailMapped = false;

            std::vector<MipState> standardMips; // Size == packedMipDesc.NumStandardMips
            std::vector<TileAllocation> quarantinedAllocations; // Backing tiles kept until confirmed unmap/destruction

            std::uint32_t alwaysResidentMip = 0; // Coarsest standard mip always kept mapped (or NumStandardMips for tail-only)
            std::uint32_t minAllowedMip = 0;     // Respects MaxResidentDimension if set
            std::uint32_t mappedTopMip = 0;      // Finest mip currently mapped & populated
            std::uint32_t targetMip = 0;         // Desired finest mip
            float currentMinLod = 0.0f;          // Current float MinLOD sent to D3D11
            std::uint32_t reservedTiles = 0;     // Tiles pre-reserved while waiting in pendingInitQueue
            bool initializedOnGpu = false;

            std::string ddsPath;
            std::uint32_t pathGeneration = 0;
            bool pathBoundByScene = false;
            bool excluded = false;
            bool ddsVerifyRequested = false;
            bool ddsVerified = false;
            bool ddsVerifyFailed = false;
            DDSHeaderInfo ddsHeader{};

            // Demand tracking (accumulated across a scene pass)
            float passMaxRequiredPx = 0.0f;
            float passMaxPriority = 0.0f;
            bool passPinnedFullRes = false;
            bool snapNextFade = false;
            bool inFadeList = false;
            std::uint64_t pinnedLiveFrame = 0;
            bool seenThisPass = false;
            double lastNeededHighTime = 0.0;
            bool readInFlight = false;
            std::uint32_t requestedTopMip = 0;
            std::uint8_t readFailureCount = 0;
            std::uint64_t nextRetryFrame = 0;
        };

        [[nodiscard]] bool IsCandidateDesc(const D3D11_TEXTURE2D_DESC& desc) const noexcept;
        [[nodiscard]] std::uint32_t ComputeAlwaysResidentMip(
            std::uint32_t width,
            std::uint32_t height,
            std::uint32_t numStandardMips,
            std::uint32_t numTilesForPackedMips) const noexcept;
        [[nodiscard]] std::uint32_t ComputeMinAllowedMip(
            std::uint32_t width,
            std::uint32_t height,
            std::uint32_t alwaysResidentMip) const noexcept;

        bool InitializeEntryOnGpu(TiledTextureEntry& entry, const PendingInit& init);
        bool MapStandardMip(
            TiledTextureEntry& entry,
            std::uint32_t mipIndex,
            TileAllocation& allocation,
            bool noOverwrite = false,
            bool* outAnySpanMapped = nullptr);
        bool MapPackedTail(
            TiledTextureEntry& entry,
            TileAllocation& allocation,
            bool noOverwrite = false,
            bool* outAnySpanMapped = nullptr);
        bool UnmapStandardMip(TiledTextureEntry& entry, std::uint32_t mipIndex);
        bool EvictEntryToMip(TiledTextureEntry& entry, std::uint32_t newTopMip, bool allowDuringLoading = false);
        bool EvictColdestForTiles(
            std::uint32_t neededTiles,
            std::uint64_t excludeEntryId,
            bool allowDuringLoading = false,
            float maxVictimPriority = -1.0f);
        bool EnsureCompactScratchBuffer(std::uint32_t neededTiles);
        bool RelocateStandardMip(TiledTextureEntry& entry, std::uint32_t mipIndex, std::uint32_t targetEndTile);
        bool RelocatePackedTail(TiledTextureEntry& entry, std::uint32_t targetEndTile);
        void CompactTilePool();

        struct GpuFrameFence
        {
            std::uint64_t frameIndex = 0;
            Microsoft::WRL::ComPtr<ID3D11Query> query;
        };

        void PollGpuFences();
        void IssueGpuFenceIfNeeded();
        [[nodiscard]] VramSnapshot QueryLiveVram() const;
        void UpdateVramReserveState(bool forceQuery = false);

        void BindTexturePathLocked(TiledTextureEntry& entry, std::string_view rawDdsPath);
        void RecordDemandLocked(
            TiledTextureEntry& entry,
            float requiredPixels,
            float priority,
            bool pinnedFullRes,
            bool streamingActive);
        void MarkEntryFadingLocked(TiledTextureEntry& entry);

        void ProcessDestroyedEntries(bool fullSweep = false);
        bool DrainPendingInits();
        void ApplyCompletedReads(bool pinnedLiveOnly = false);
        void AdvanceMinLodFades(double deltaSeconds);
        void EvaluateEvictions();
        void DispatchReadRequests(bool pinnedLiveOnly = false);

        void WorkerLoop();
        [[nodiscard]] bool AttachDestroySentinel(ID3D11Texture2D* tex, std::uint64_t entryId);

        Microsoft::WRL::ComPtr<ID3D11Device2> m_device2;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext2> m_context2;
        Microsoft::WRL::ComPtr<IDXGIAdapter3> m_dxgiAdapter3;
        LUID m_adapterLuid{};
        bool m_hasAdapterLuid = false;
        VramQueryCallback m_vramQueryOverride;
        VramSnapshot m_lastVramSnapshot{};
        double m_lastVramPollElapsed = -10.0;
        double m_lastReserveStateChangeElapsed = -60.0;
        std::atomic<bool> m_vramReserveEngaged{ true };
        std::atomic<std::uint32_t> m_lastPassPinnedCount{ 0 };
        Config m_config{};
        std::shared_ptr<IDDSFileReader> m_reader;
        TilePool m_tilePool;

        bool m_supported = false;
        std::atomic<bool> m_deviceRemoved{ false };
        D3D11_TILED_RESOURCES_TIER m_tiledTier = D3D11_TILED_RESOURCES_NOT_SUPPORTED;
        std::atomic<bool> m_streamingEnabled{ true };
        std::atomic<bool> m_deferAllGpuInits{ false };
        std::atomic<bool> m_ioPaused{ false };
        std::atomic<bool> m_allowExistingTextureOps{ true };
        std::atomic<bool> m_allowPinnedPromotionsOnly{ false };
        std::atomic<bool> m_loadBurstMode{ false };
        std::atomic<bool> m_snapFades{ false };
        std::atomic<std::uint32_t> m_renderThreadId{ 0 };
        std::atomic<bool> m_shutdown{ false };

        std::shared_ptr<LifetimeHub> m_lifetimeHub;

        // Lock hierarchy (strict): m_gpuMutex -> m_entriesMutex -> leaf queue mutexes.
        mutable std::mutex m_gpuMutex;
        mutable std::mutex m_entriesMutex;
        std::uint64_t m_nextEntryId = 1;
        std::uint32_t m_reservedInitTiles = 0;
        std::atomic<std::uint32_t> m_cachedPoolBudgetTiles{ 0 };
        std::atomic<std::uint32_t> m_cachedPoolUsedTiles{ 0 };
        std::unordered_map<std::uint64_t, std::unique_ptr<TiledTextureEntry>> m_entries;
        std::unordered_map<ID3D11Texture2D*, std::uint64_t> m_ptrToId;
        std::vector<std::uint64_t> m_fadingEntryIds;
        std::vector<std::uint64_t> m_destroyProbeIds;
        std::size_t m_destroyProbeCursor = 0;
        std::atomic<bool> m_readDispatchDirty{ true };
        std::uint64_t m_nextReadRetryFrame = UINT64_MAX;
        double m_lastEvictionEvalElapsed = -10.0;
        bool m_evictionBacklog = false;

        mutable std::mutex m_pendingInitMutex;
        std::deque<PendingInit> m_pendingInits;

        // Async worker pool
        std::mutex m_workerMutex;
        std::condition_variable m_workerCv;
        std::vector<ReadRequest> m_readQueue;
        std::vector<std::thread> m_workers;

        std::mutex m_completedMutex;
        std::deque<CompletedRead> m_completedReads;

        std::uint64_t m_frameIndex = 0;
        std::uint64_t m_gpuCompletedFrame = 0;
        std::uint64_t m_lastFencedFrame = 0;
        std::uint64_t m_lastTrimFrame = 0;
        std::uint64_t m_lastPromotionFrame = 0;
        std::deque<GpuFrameFence> m_gpuFences;
        std::vector<Microsoft::WRL::ComPtr<ID3D11Query>> m_freeGpuQueries;
        double m_elapsedSeconds = 0.0;
        std::atomic<double> m_elapsedSecondsAtomic{ 0.0 };
        double m_lastPassEndElapsed = 0.0;
        double m_lastPassDurationSec = 0.0;
        Microsoft::WRL::ComPtr<ID3D11Buffer> m_compactScratchBuffer;
        std::uint32_t m_compactScratchTiles = 0;
        std::uint64_t m_lastCompactionFrame = 0;
        std::atomic<std::uint64_t> m_totalPromotions{ 0 };
        std::atomic<std::uint64_t> m_totalEvictions{ 0 };
        std::atomic<std::uint64_t> m_totalCreatedTiled{ 0 };
        std::atomic<std::uint64_t> m_totalSkipped{ 0 };
        std::atomic<std::uint64_t> m_totalLoadCaptured{ 0 };
        std::atomic<std::uint64_t> m_totalCompactedTiles{ 0 };
        std::atomic<std::uint64_t> m_cancelledStaleReads{ 0 };
        std::atomic<std::uint64_t> m_completedReadBytes{ 0 };
        std::uint32_t m_readFailureLogCount = 0;
        std::uint32_t m_lateBoundLogCount = 0;
        std::uint32_t m_verifyFailureLogCount = 0;
        std::uint32_t m_pathMismatchLogCount = 0;
    };
}
