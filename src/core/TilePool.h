#pragma once

#include <d3d11_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

namespace stt
{
    inline constexpr std::uint32_t kD3D11TileSizeBytes = 65536u; // 64 KiB standard D3D11 tile

    struct TileSpan
    {
        std::uint32_t chunkIndex = 0; // Always 0: there is exactly one D3D11 tile pool (see TilePool)
        std::uint32_t startTile = 0;  // Tile offset into that pool
        std::uint32_t tileCount = 0;
    };

    struct TileAllocation
    {
        std::vector<TileSpan> spans;
        std::uint32_t totalTiles = 0;

        [[nodiscard]] bool Empty() const noexcept { return totalTiles == 0; }
        [[nodiscard]] std::uint32_t MaxEndTile() const noexcept
        {
            std::uint32_t end = 0;
            for (const auto& s : spans) {
                const std::uint32_t e = s.startTile + s.tileCount;
                if (e > end) {
                    end = e;
                }
            }
            return end;
        }
    };

    struct TilePoolStats
    {
        std::uint32_t budgetTiles = 0;
        std::uint32_t allocatedPoolTiles = 0; // Current size of the D3D11 tile pool
        std::uint32_t liveTiles = 0;          // Actively mapped to textures
        std::uint32_t pendingFreeTiles = 0;   // Waiting behind GPU frame fence
        std::uint32_t peakLiveTiles = 0;
        std::uint32_t chunkCount = 0;         // Pool size in growth steps (chunks)

        [[nodiscard]] double BudgetMB() const noexcept { return (budgetTiles * 64.0) / 1024.0; }
        [[nodiscard]] double PoolMB() const noexcept { return (allocatedPoolTiles * 64.0) / 1024.0; }
        [[nodiscard]] double LiveMB() const noexcept { return (liveTiles * 64.0) / 1024.0; }
        [[nodiscard]] double PeakLiveMB() const noexcept { return (peakLiveTiles * 64.0) / 1024.0; }
    };

    // Fixed-budget D3D11.2 tile pool allocator.
    //
    // D3D11 allows a tiled resource to be mapped to only ONE tile pool at a time: an
    // UpdateTileMappings call naming a different pool (or none) clears every existing
    // mapping on that resource. So this owns a single pool buffer and grows/shrinks it
    // in chunk-sized steps with ID3D11DeviceContext2::ResizeTilePool, which preserves
    // existing mappings. Must be used from the thread that owns the immediate context.
    //
    // CPU-only mode (device == nullptr) is supported for pure unit tests.
    class TilePool
    {
    public:
        TilePool() = default;

        void Initialize(
            ID3D11Device* device,
            ID3D11DeviceContext2* context,
            std::uint32_t budgetMB,
            std::uint32_t chunkSizeMB);
        void Reset();

        [[nodiscard]] std::optional<TileAllocation> Allocate(std::uint32_t tileCount);
        // Allocates strictly within [0, maxEndTile) from existing free ranges without growing the pool.
        // Used by the tile pool compactor to relocate tail spans toward offset 0 before TrimIdleChunks.
        [[nodiscard]] std::optional<TileAllocation> AllocateBelow(std::uint32_t tileCount, std::uint32_t maxEndTile);
        void FreeImmediate(const TileAllocation& allocation);
        void ScheduleFree(TileAllocation allocation, std::uint64_t freeAfterFrame);
        // Advances the render-frame clock used for growth-cooldown expiration independently of
        // GPU fence reclamation (so a transient ResizeTilePool failure still recovers after 120
        // frames even when no deferred frees are pending).
        void AdvanceFrame(std::uint64_t renderFrame) noexcept;
        std::uint32_t Reclaim(std::uint64_t currentFrame);

        // Test hook for simulating ResizeTilePool OOM failure in CPU-only unit tests.
        void SetFailResizeForTest(bool fail) noexcept { m_failResizeForTest = fail; }

        // Returns true when pool size exceeds live usage + headroom by at least minSlackChunks,
        // and outputs the target watermark below which tail allocations should be relocated.
        [[nodiscard]] bool ShouldCompact(std::uint32_t& outTargetEndTile, std::uint32_t minSlackChunks = 2) const noexcept;

        // Shrinks the pool by whole trailing chunks that are completely free, keeping at least keepChunks.
        // When maxChunksToTrim > 0, caps the shrink per call so ResizeTilePool returns VRAM gradually without hitches.
        std::uint32_t TrimIdleChunks(std::uint32_t keepChunks = 1, std::uint32_t maxChunksToTrim = 0);

        [[nodiscard]] std::uint32_t ChunkTiles() const noexcept { return m_chunkTiles; }

        // The single pool buffer to pass to every UpdateTileMappings call (including NULL-range unmaps).
        [[nodiscard]] ID3D11Buffer* GetPoolBuffer() const noexcept { return m_buffer.Get(); }
        [[nodiscard]] ID3D11Buffer* GetChunkBuffer(std::uint32_t chunkIndex) const noexcept
        {
            return chunkIndex == 0 ? m_buffer.Get() : nullptr;
        }
        [[nodiscard]] TilePoolStats GetStats() const noexcept;
        [[nodiscard]] std::uint32_t AvailableTiles() const noexcept;
        [[nodiscard]] std::uint32_t CommittedFreeTiles() const noexcept;
        [[nodiscard]] std::uint32_t EffectiveBudgetTiles() const noexcept;

    private:
        struct FreeRange
        {
            std::uint32_t start = 0;
            std::uint32_t count = 0;
        };

        struct DeferredFree
        {
            TileAllocation allocation;
            std::uint64_t freeAfterFrame = 0;
        };

        bool Grow(std::uint32_t minExtraTiles);
        bool ResizeBuffer(std::uint32_t newTiles);
        void InsertAndCoalesce(std::uint32_t start, std::uint32_t count);
        void ReleaseSpans(const TileAllocation& allocation);

        ID3D11Device* m_device = nullptr;
        ID3D11DeviceContext2* m_context = nullptr;
        Microsoft::WRL::ComPtr<ID3D11Buffer> m_buffer;
        std::uint32_t m_budgetTiles = 0;
        std::uint32_t m_softCapTiles = 0; // Set to m_poolTiles after a ResizeTilePool failure until cooldown expires
        std::uint64_t m_currentRenderFrame = 0;
        std::uint64_t m_lastReclaimFrame = 0;
        std::uint64_t m_growCooldownUntilFrame = 0;
        bool m_failResizeForTest = false;
        std::uint32_t m_chunkTiles = 1024; // 64 MiB default
        std::uint32_t m_poolTiles = 0;
        std::uint32_t m_liveTiles = 0;
        std::uint32_t m_pendingFreeTiles = 0;
        std::uint32_t m_peakLiveTiles = 0;
        std::vector<FreeRange> m_freeRanges; // Sorted by start, coalesced
        std::deque<DeferredFree> m_deferredFrees;
    };
}
