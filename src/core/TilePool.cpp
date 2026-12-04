#include "core/TilePool.h"

#include <algorithm>

namespace stt
{
    void TilePool::Initialize(
        ID3D11Device* device,
        ID3D11DeviceContext2* context,
        std::uint32_t budgetMB,
        std::uint32_t chunkSizeMB)
    {
        Reset();
        m_device = device;
        m_context = context;
        // D3D11 caps a single tile pool buffer strictly below 4 GiB (4096 MiB = 0x100000000 fails ResizeTilePool).
        constexpr std::uint32_t kMaxSinglePoolMB = 3840u;
        const std::uint32_t clampedChunkMB = std::clamp<std::uint32_t>(chunkSizeMB, 16u, 512u);
        const std::uint32_t clampedBudgetMB = std::clamp<std::uint32_t>(budgetMB, clampedChunkMB, kMaxSinglePoolMB);
        m_chunkTiles = (clampedChunkMB * 1024u) / 64u;
        m_budgetTiles = (clampedBudgetMB * 1024u) / 64u;
    }

    void TilePool::Reset()
    {
        m_buffer.Reset();
        m_freeRanges.clear();
        m_deferredFrees.clear();
        m_softCapTiles = 0;
        m_currentRenderFrame = 0;
        m_lastReclaimFrame = 0;
        m_growCooldownUntilFrame = 0;
        m_failResizeForTest = false;
        m_poolTiles = 0;
        m_liveTiles = 0;
        m_pendingFreeTiles = 0;
        m_peakLiveTiles = 0;
    }

    bool TilePool::ResizeBuffer(std::uint32_t newTiles)
    {
        if (m_failResizeForTest) {
            return false;
        }
        if (!m_device) {
            return true; // CPU-only bookkeeping mode
        }
        const UINT64 newBytes = static_cast<UINT64>(newTiles) * kD3D11TileSizeBytes;
        if (!m_buffer) {
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = static_cast<UINT>(newBytes);
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.MiscFlags = D3D11_RESOURCE_MISC_TILE_POOL;
            return SUCCEEDED(m_device->CreateBuffer(&desc, nullptr, &m_buffer)) && m_buffer;
        }
        return m_context && SUCCEEDED(m_context->ResizeTilePool(m_buffer.Get(), newBytes));
    }

    bool TilePool::Grow(std::uint32_t minExtraTiles)
    {
        const std::uint32_t effBudget = EffectiveBudgetTiles();
        if (m_poolTiles >= effBudget) {
            return false;
        }
        // Grow in whole chunks so the pool size (and VRAM commitment) moves in predictable steps.
        const std::uint32_t chunksNeeded = (minExtraTiles + m_chunkTiles - 1u) / m_chunkTiles;
        const std::uint32_t newTiles = std::min(effBudget, m_poolTiles + std::max(1u, chunksNeeded) * m_chunkTiles);
        if (newTiles <= m_poolTiles || !ResizeBuffer(newTiles)) {
            // Apply a temporary soft cap at the committed pool size so AvailableTiles() and
            // eviction logic reflect real allocatable capacity instead of phantom uncommitted budget.
            // Cleared automatically after 120 frames so recovery can retry once VRAM pressure eases.
            if (m_poolTiles > 0) {
                m_softCapTiles = m_poolTiles;
                m_growCooldownUntilFrame = m_currentRenderFrame + 120ull;
            }
            return false;
        }
        m_softCapTiles = 0;
        InsertAndCoalesce(m_poolTiles, newTiles - m_poolTiles);
        m_poolTiles = newTiles;
        return true;
    }

    void TilePool::InsertAndCoalesce(std::uint32_t start, std::uint32_t count)
    {
        auto it = std::lower_bound(m_freeRanges.begin(), m_freeRanges.end(), start,
            [](const FreeRange& r, std::uint32_t s) { return r.start < s; });
        it = m_freeRanges.insert(it, FreeRange{ start, count });

        if (it + 1 != m_freeRanges.end() && it->start + it->count == (it + 1)->start) {
            it->count += (it + 1)->count;
            m_freeRanges.erase(it + 1);
        }
        if (it != m_freeRanges.begin()) {
            auto prev = it - 1;
            if (prev->start + prev->count == it->start) {
                prev->count += it->count;
                m_freeRanges.erase(it);
            }
        }
    }

    std::uint32_t TilePool::EffectiveBudgetTiles() const noexcept
    {
        return (m_softCapTiles > 0u && m_softCapTiles < m_budgetTiles) ? m_softCapTiles : m_budgetTiles;
    }

    std::uint32_t TilePool::AvailableTiles() const noexcept
    {
        const std::uint32_t used = m_liveTiles + m_pendingFreeTiles;
        const std::uint32_t effBudget = EffectiveBudgetTiles();
        return used < effBudget ? (effBudget - used) : 0;
    }

    std::uint32_t TilePool::CommittedFreeTiles() const noexcept
    {
        std::uint32_t total = 0;
        for (const auto& r : m_freeRanges) {
            total += r.count;
        }
        return total;
    }

    std::optional<TileAllocation> TilePool::Allocate(std::uint32_t tileCount)
    {
        if (tileCount == 0) {
            return TileAllocation{};
        }
        if (tileCount > AvailableTiles()) {
            return std::nullopt;
        }

        // Pass 1: lowest-offset first-fit contiguous span so allocations naturally pack toward offset 0
        // instead of pinning the tail of the pool. Pass 2: grow the pool and retry contiguous.
        const auto firstFit = [this, tileCount]() -> std::optional<std::size_t> {
            for (std::size_t ri = 0; ri < m_freeRanges.size(); ++ri) {
                if (m_freeRanges[ri].count >= tileCount) {
                    return ri;
                }
            }
            return std::nullopt;
        };

        auto ri = firstFit();
        if (!ri && Grow(tileCount)) {
            ri = firstFit();
        }

        TileAllocation alloc{};
        if (ri) {
            auto& range = m_freeRanges[*ri];
            alloc.spans.push_back(TileSpan{ 0u, range.start, tileCount });
            if (range.count == tileCount) {
                m_freeRanges.erase(m_freeRanges.begin() + static_cast<std::ptrdiff_t>(*ri));
            } else {
                range.start += tileCount;
                range.count -= tileCount;
            }
        } else {
            // Pass 3: gather fragmented spans (all within the same pool, so still a valid single-pool mapping).
            std::uint32_t freeTiles = 0;
            for (const auto& r : m_freeRanges) {
                freeTiles += r.count;
            }
            while (freeTiles < tileCount && Grow(tileCount - freeTiles)) {
                freeTiles = 0;
                for (const auto& r : m_freeRanges) {
                    freeTiles += r.count;
                }
            }
            if (freeTiles < tileCount) {
                return std::nullopt;
            }
            std::uint32_t remaining = tileCount;
            while (remaining > 0 && !m_freeRanges.empty()) {
                auto& r = m_freeRanges.front();
                const std::uint32_t take = std::min(remaining, r.count);
                alloc.spans.push_back(TileSpan{ 0u, r.start, take });
                if (take == r.count) {
                    m_freeRanges.erase(m_freeRanges.begin());
                } else {
                    r.start += take;
                    r.count -= take;
                }
                remaining -= take;
            }
        }

        alloc.totalTiles = tileCount;
        m_liveTiles += tileCount;
        m_peakLiveTiles = std::max(m_peakLiveTiles, m_liveTiles);
        return alloc;
    }

    std::optional<TileAllocation> TilePool::AllocateBelow(std::uint32_t tileCount, std::uint32_t maxEndTile)
    {
        if (tileCount == 0) {
            return TileAllocation{};
        }
        const std::uint32_t limit = std::min(maxEndTile, m_poolTiles);
        if (limit < tileCount) {
            return std::nullopt;
        }

        // Pass 1: lowest-offset contiguous span strictly within [0, limit).
        for (std::size_t ri = 0; ri < m_freeRanges.size(); ++ri) {
            auto& r = m_freeRanges[ri];
            if (r.start >= limit) {
                break;
            }
            const std::uint32_t usable = std::min(r.count, limit - r.start);
            if (usable >= tileCount) {
                TileAllocation alloc{};
                alloc.spans.push_back(TileSpan{ 0u, r.start, tileCount });
                if (r.count == tileCount) {
                    m_freeRanges.erase(m_freeRanges.begin() + static_cast<std::ptrdiff_t>(ri));
                } else {
                    r.start += tileCount;
                    r.count -= tileCount;
                }
                alloc.totalTiles = tileCount;
                m_liveTiles += tileCount;
                m_peakLiveTiles = std::max(m_peakLiveTiles, m_liveTiles);
                return alloc;
            }
        }

        // Pass 2: gather fragmented spans strictly within [0, limit).
        std::uint32_t availableBelow = 0;
        for (const auto& r : m_freeRanges) {
            if (r.start >= limit) {
                break;
            }
            availableBelow += std::min(r.count, limit - r.start);
            if (availableBelow >= tileCount) {
                break;
            }
        }
        if (availableBelow < tileCount) {
            return std::nullopt;
        }

        TileAllocation alloc{};
        std::uint32_t remaining = tileCount;
        std::size_t ri = 0;
        while (remaining > 0 && ri < m_freeRanges.size()) {
            auto& r = m_freeRanges[ri];
            if (r.start >= limit) {
                break;
            }
            const std::uint32_t usable = std::min(r.count, limit - r.start);
            const std::uint32_t take = std::min(remaining, usable);
            alloc.spans.push_back(TileSpan{ 0u, r.start, take });
            if (take == r.count) {
                m_freeRanges.erase(m_freeRanges.begin() + static_cast<std::ptrdiff_t>(ri));
            } else {
                r.start += take;
                r.count -= take;
                ++ri;
            }
            remaining -= take;
        }

        alloc.totalTiles = tileCount;
        m_liveTiles += tileCount;
        m_peakLiveTiles = std::max(m_peakLiveTiles, m_liveTiles);
        return alloc;
    }

    bool TilePool::ShouldCompact(std::uint32_t& outTargetEndTile, std::uint32_t minSlackChunks) const noexcept
    {
        if (m_chunkTiles == 0 || m_poolTiles <= m_chunkTiles) {
            return false;
        }
        const std::uint32_t usedTiles = m_liveTiles + m_pendingFreeTiles;
        const std::uint32_t headroom = std::max(m_chunkTiles, usedTiles / 4u);
        const std::uint32_t rawDesired = usedTiles + headroom;
        const std::uint32_t desired = std::max(
            m_chunkTiles,
            ((rawDesired + m_chunkTiles - 1u) / m_chunkTiles) * m_chunkTiles);

        const std::uint32_t slackThreshold = std::max(1u, minSlackChunks) * m_chunkTiles;
        if (m_poolTiles >= desired + slackThreshold) {
            outTargetEndTile = desired;
            return true;
        }
        return false;
    }

    void TilePool::ReleaseSpans(const TileAllocation& allocation)
    {
        for (const auto& span : allocation.spans) {
            if (span.startTile + span.tileCount <= m_poolTiles) {
                InsertAndCoalesce(span.startTile, span.tileCount);
            }
        }
    }

    void TilePool::FreeImmediate(const TileAllocation& allocation)
    {
        if (allocation.Empty()) {
            return;
        }
        ReleaseSpans(allocation);
        m_liveTiles = (m_liveTiles >= allocation.totalTiles) ? (m_liveTiles - allocation.totalTiles) : 0;
    }

    void TilePool::ScheduleFree(TileAllocation allocation, std::uint64_t freeAfterFrame)
    {
        if (allocation.Empty()) {
            return;
        }
        const std::uint32_t tiles = allocation.totalTiles;
        m_liveTiles = (m_liveTiles >= tiles) ? (m_liveTiles - tiles) : 0;
        m_pendingFreeTiles += tiles;
        m_deferredFrees.push_back(DeferredFree{ std::move(allocation), freeAfterFrame });
    }

    void TilePool::AdvanceFrame(std::uint64_t renderFrame) noexcept
    {
        if (renderFrame > m_currentRenderFrame) {
            m_currentRenderFrame = renderFrame;
        }
        if (m_softCapTiles > 0u && m_currentRenderFrame >= m_growCooldownUntilFrame) {
            m_softCapTiles = 0;
        }
    }

    std::uint32_t TilePool::Reclaim(std::uint64_t currentFrame)
    {
        m_lastReclaimFrame = currentFrame;
        if (currentFrame > m_currentRenderFrame) {
            m_currentRenderFrame = currentFrame;
        }
        if (m_softCapTiles > 0u && m_currentRenderFrame >= m_growCooldownUntilFrame) {
            m_softCapTiles = 0;
        }
        std::uint32_t reclaimed = 0;
        while (!m_deferredFrees.empty() && m_deferredFrees.front().freeAfterFrame <= currentFrame) {
            auto item = std::move(m_deferredFrees.front());
            m_deferredFrees.pop_front();
            ReleaseSpans(item.allocation);
            m_pendingFreeTiles = (m_pendingFreeTiles >= item.allocation.totalTiles)
                ? (m_pendingFreeTiles - item.allocation.totalTiles)
                : 0;
            reclaimed += item.allocation.totalTiles;
        }
        return reclaimed;
    }

    std::uint32_t TilePool::TrimIdleChunks(std::uint32_t keepChunks, std::uint32_t maxChunksToTrim)
    {
        if (m_freeRanges.empty()) {
            return 0;
        }
        const auto& tail = m_freeRanges.back();
        if (tail.start + tail.count != m_poolTiles) {
            return 0; // The end of the pool is in use
        }
        const std::uint32_t keepTiles = std::max(1u, keepChunks) * m_chunkTiles;
        // Shrink to a whole-chunk boundary at or above the start of the free tail.
        std::uint32_t newTiles = ((tail.start + m_chunkTiles - 1u) / m_chunkTiles) * m_chunkTiles;
        newTiles = std::max(newTiles, std::min(keepTiles, m_poolTiles));
        if (maxChunksToTrim > 0) {
            const std::uint32_t maxTrimTiles = maxChunksToTrim * m_chunkTiles;
            if (m_poolTiles > maxTrimTiles) {
                newTiles = std::max(newTiles, m_poolTiles - maxTrimTiles);
            }
        }
        if (newTiles >= m_poolTiles) {
            return 0;
        }
        if (!ResizeBuffer(newTiles)) {
            return 0;
        }
        const std::uint32_t trimmed = m_poolTiles - newTiles;
        auto& last = m_freeRanges.back();
        last.count -= trimmed;
        if (last.count == 0) {
            m_freeRanges.pop_back();
        }
        m_poolTiles = newTiles;
        return trimmed;
    }

    TilePoolStats TilePool::GetStats() const noexcept
    {
        TilePoolStats s{};
        s.budgetTiles = EffectiveBudgetTiles();
        s.allocatedPoolTiles = m_poolTiles;
        s.liveTiles = m_liveTiles;
        s.pendingFreeTiles = m_pendingFreeTiles;
        s.peakLiveTiles = m_peakLiveTiles;
        s.chunkCount = (m_poolTiles + m_chunkTiles - 1u) / m_chunkTiles;
        return s;
    }
}
