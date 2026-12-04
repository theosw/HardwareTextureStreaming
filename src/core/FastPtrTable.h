#pragma once

#include "core/TexelDensity.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace stt
{
    namespace detail
    {
        inline std::size_t HashPtr(const void* ptr) noexcept
        {
            std::uint64_t x = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(ptr)) >> 4u;
            x ^= x >> 30u;
            x *= 0xbf58476d1ce4e5b9ull;
            x ^= x >> 27u;
            x *= 0x94d049bb133111ebull;
            x ^= x >> 31u;
            return static_cast<std::size_t>(x);
        }
    }

    // Open-addressed pointer hash set with a generation counter so Clear() is O(1)
    // with zero heap allocations or frees between scene-scan passes.
    class FlatPtrSet
    {
    public:
        explicit FlatPtrSet(std::size_t initialCapacity = 4096u)
        {
            ReservePow2(initialCapacity);
        }

        // Inserts ptr; returns true if newly inserted in the current generation, false if already present or null.
        bool Insert(const void* ptr)
        {
            if (!ptr) {
                return false;
            }
            if ((m_size + 1u) * 10u >= m_slots.size() * 6u) {
                Grow();
            }
            const std::size_t mask = m_slots.size() - 1u;
            std::size_t idx = detail::HashPtr(ptr) & mask;
            while (true) {
                Slot& slot = m_slots[idx];
                if (slot.gen != m_gen) {
                    slot.key = ptr;
                    slot.gen = m_gen;
                    ++m_size;
                    return true;
                }
                if (slot.key == ptr) {
                    return false;
                }
                idx = (idx + 1u) & mask;
            }
        }

        [[nodiscard]] bool Contains(const void* ptr) const noexcept
        {
            if (!ptr || m_size == 0u || m_slots.empty()) {
                return false;
            }
            const std::size_t mask = m_slots.size() - 1u;
            std::size_t idx = detail::HashPtr(ptr) & mask;
            while (true) {
                const Slot& slot = m_slots[idx];
                if (slot.gen != m_gen) {
                    return false;
                }
                if (slot.key == ptr) {
                    return true;
                }
                idx = (idx + 1u) & mask;
            }
        }

        void Clear() noexcept
        {
            m_size = 0u;
            ++m_gen;
            if (m_gen == 0u) {
                m_gen = 1u;
                for (auto& slot : m_slots) {
                    slot.gen = 0u;
                }
            }
        }

        [[nodiscard]] std::size_t Size() const noexcept { return m_size; }
        [[nodiscard]] std::size_t Capacity() const noexcept { return m_slots.size(); }

    private:
        struct Slot
        {
            const void* key = nullptr;
            std::uint32_t gen = 0u;
        };

        void ReservePow2(std::size_t minCap)
        {
            std::size_t cap = 64u;
            while (cap < minCap) {
                cap <<= 1u;
            }
            m_slots.assign(cap, Slot{});
            m_size = 0u;
            m_gen = 1u;
        }

        void Grow()
        {
            const std::size_t newCap = std::max<std::size_t>(64u, m_slots.size() * 2u);
            std::vector<Slot> next(newCap);
            const std::size_t mask = newCap - 1u;
            for (const auto& old : m_slots) {
                if (old.gen != m_gen) {
                    continue;
                }
                std::size_t idx = detail::HashPtr(old.key) & mask;
                while (next[idx].gen == 1u) {
                    idx = (idx + 1u) & mask;
                }
                next[idx].key = old.key;
                next[idx].gen = 1u;
            }
            m_slots.swap(next);
            m_gen = 1u;
        }

        std::vector<Slot> m_slots;
        std::size_t m_size = 0u;
        std::uint32_t m_gen = 1u;
    };

    // Single deduplicated texture demand submission for batched handoff to TiledTextureManager.
    struct DemandBatchItem
    {
        void* texture = nullptr;
        std::string_view rawDdsPath{};
        float requiredPixels = 0.0f;
        float priority = 0.0f;
        bool pinnedFullRes = false;
    };

    // Reusable per-step deduplicating batch builder: collapses thousands of duplicate per-mesh
    // texture references into one contiguous span per Step() with zero per-frame allocations.
    class FlatDemandBatch
    {
    public:
        explicit FlatDemandBatch(std::size_t initialCapacity = 512u)
        {
            ReservePow2(initialCapacity);
            m_items.reserve(initialCapacity / 2u);
        }

        void Add(
            void* texture,
            std::string_view rawDdsPath,
            float requiredPixels,
            float priority,
            bool pinnedFullRes)
        {
            if (!texture) {
                return;
            }
            if ((m_items.size() + 1u) * 10u >= m_slots.size() * 6u) {
                Grow();
            }
            const std::size_t mask = m_slots.size() - 1u;
            std::size_t idx = detail::HashPtr(texture) & mask;
            while (true) {
                Slot& slot = m_slots[idx];
                if (slot.gen != m_gen) {
                    const auto itemIdx = static_cast<std::uint32_t>(m_items.size());
                    m_items.push_back(DemandBatchItem{
                        texture,
                        rawDdsPath,
                        requiredPixels,
                        priority,
                        pinnedFullRes });
                    slot.key = texture;
                    slot.itemIndex = itemIdx;
                    slot.gen = m_gen;
                    return;
                }
                if (slot.key == texture) {
                    auto& item = m_items[slot.itemIndex];
                    if (requiredPixels > item.requiredPixels) {
                        item.requiredPixels = requiredPixels;
                    }
                    if (priority > item.priority) {
                        item.priority = priority;
                    }
                    if (pinnedFullRes) {
                        item.pinnedFullRes = true;
                    }
                    if (item.rawDdsPath.empty() && !rawDdsPath.empty()) {
                        item.rawDdsPath = rawDdsPath;
                    }
                    return;
                }
                idx = (idx + 1u) & mask;
            }
        }

        void Clear() noexcept
        {
            m_items.clear();
            ++m_gen;
            if (m_gen == 0u) {
                m_gen = 1u;
                for (auto& slot : m_slots) {
                    slot.gen = 0u;
                }
            }
        }

        [[nodiscard]] bool Empty() const noexcept { return m_items.empty(); }
        [[nodiscard]] std::size_t Size() const noexcept { return m_items.size(); }
        [[nodiscard]] std::span<const DemandBatchItem> Items() const noexcept { return m_items; }

    private:
        struct Slot
        {
            void* key = nullptr;
            std::uint32_t itemIndex = 0u;
            std::uint32_t gen = 0u;
        };

        void ReservePow2(std::size_t minCap)
        {
            std::size_t cap = 64u;
            while (cap < minCap) {
                cap <<= 1u;
            }
            m_slots.assign(cap, Slot{});
            m_gen = 1u;
        }

        void Grow()
        {
            const std::size_t newCap = std::max<std::size_t>(64u, m_slots.size() * 2u);
            std::vector<Slot> next(newCap);
            const std::size_t mask = newCap - 1u;
            for (const auto& old : m_slots) {
                if (old.gen != m_gen) {
                    continue;
                }
                std::size_t idx = detail::HashPtr(old.key) & mask;
                while (next[idx].gen == 1u) {
                    idx = (idx + 1u) & mask;
                }
                next[idx].key = old.key;
                next[idx].itemIndex = old.itemIndex;
                next[idx].gen = 1u;
            }
            m_slots.swap(next);
            m_gen = 1u;
        }

        std::vector<Slot> m_slots;
        std::vector<DemandBatchItem> m_items;
        std::uint32_t m_gen = 1u;
    };

    // Camera-aware idle throttle between completed scene-scan passes:
    // pauses starting a new pass for up to idleRefreshSec when the camera is stationary,
    // while waking immediately on any movement or camera rotation.
    class ScanIdleThrottle
    {
    public:
        static constexpr float kMoveThresholdUnits = 24.0f;
        static constexpr float kLookDotThreshold = 0.9990f; // ~2.56 deg
        static constexpr double kIdleRefreshSec = 0.50;

        [[nodiscard]] bool ShouldStartPass(
            const CameraView& camera,
            double nowSec,
            bool forceImmediate) const noexcept
        {
            if (forceImmediate || !m_hasLastPose) {
                return true;
            }
            if ((nowSec - m_lastCompletedSec) >= kIdleRefreshSec) {
                return true;
            }
            const float dx = camera.position.x - m_lastPos.x;
            const float dy = camera.position.y - m_lastPos.y;
            const float dz = camera.position.z - m_lastPos.z;
            const float distSq = dx * dx + dy * dy + dz * dz;
            if (distSq >= (kMoveThresholdUnits * kMoveThresholdUnits)) {
                return true;
            }
            const float fwdDot =
                camera.forward.x * m_lastFwd.x +
                camera.forward.y * m_lastFwd.y +
                camera.forward.z * m_lastFwd.z;
            if (fwdDot < kLookDotThreshold) {
                return true;
            }
            return false;
        }

        void RecordPassCompleted(const CameraView& camera, double nowSec) noexcept
        {
            m_lastPos = camera.position;
            m_lastFwd = camera.forward;
            m_lastCompletedSec = nowSec;
            m_hasLastPose = true;
        }

        void Reset() noexcept
        {
            m_hasLastPose = false;
            m_lastCompletedSec = 0.0;
        }

    private:
        Vec3 m_lastPos{};
        Vec3 m_lastFwd{};
        double m_lastCompletedSec = 0.0;
        bool m_hasLastPose = false;
    };

    // Adaptive outside-lock yield controller for Skyrim's dedicated loading render thread.
    // While Renderer::End holds g_renderFrameMutex (required for NVIDIA nvwgf2umx driver
    // thread-safety and Tier-1 deferred-init invariants), framerate limiters such as
    // SSEDisplayTweaks (LoadingScreenFramerateLimit = 60, FramerateLimitMode = 0) or VSync
    // can sleep ~15 ms per 16.67 ms frame *inside* Renderer::End, starving background texture
    // loaders waiting on g_renderFrameMutex.
    // This controller shifts most of that idle pacing wait to *after* g_renderFrameMutex is
    // released, leaving a ~2.5 ms safety margin inside Renderer::End so frame pacing / vblank
    // is unaffected while loaders run freely for ~75-80% of wall time.
    class LoadingFrameYieldController
    {
    public:
        static constexpr double kTargetEndMs = 2.5;
        static constexpr double kHighThresholdMs = 3.2;
        static constexpr double kLowThresholdMs = 1.5;
        static constexpr double kSafetyMarginMs = 3.5;
        static constexpr double kMaxOutsideSleepMs = 24.0;
        static constexpr double kOutlierEndMs = 35.0;
        static constexpr double kOutlierFrameMs = 40.0;
        static constexpr double kUncappedFloorMs = 4.0;
        static constexpr double kUncappedNonSleepMs = 2.5;
        static constexpr double kUncappedMaxTotalFrameMs = 8.0;
        static constexpr double kRampGain = 0.75;

        [[nodiscard]] std::uint32_t OnLoadingFrameEnd(
            double endDurationMs,
            double totalFrameMs,
            bool loadersActive) noexcept
        {
            if (!loadersActive) {
                m_outsideSleepMs = 0.0;
                return 0u;
            }

            if (endDurationMs < 0.0) {
                endDurationMs = 0.0;
            }
            if (totalFrameMs < 0.0) {
                totalFrameMs = 0.0;
            }

            // Ignore outlier stall frames (e.g. shader compilation or missed vblank):
            // do not ramp sleep upward and do not add extra sleep right after a stall.
            if (endDurationMs > kOutlierEndMs || totalFrameMs > kOutlierFrameMs) {
                return 0u;
            }

            const double maxSafe = (totalFrameMs > 0.0)
                ? std::clamp(totalFrameMs - kSafetyMarginMs, 0.0, kMaxOutsideSleepMs)
                : kMaxOutsideSleepMs;

            if (endDurationMs > kHighThresholdMs) {
                const double next = m_outsideSleepMs + (endDurationMs - kTargetEndMs) * kRampGain;
                m_outsideSleepMs = std::clamp(next, 0.0, maxSafe);
            } else if (endDurationMs < kLowThresholdMs) {
                const double nonSleepMs = totalFrameMs - m_outsideSleepMs;
                const bool uncappedHighFps =
                    totalFrameMs > 0.0 &&
                    totalFrameMs < kUncappedMaxTotalFrameMs &&
                    nonSleepMs < kUncappedNonSleepMs;
                if (uncappedHighFps) {
                    m_outsideSleepMs = std::max(m_outsideSleepMs, kUncappedFloorMs);
                } else if (m_outsideSleepMs > 0.0) {
                    const double backoff = std::max(1.0, 2.0 - endDurationMs);
                    m_outsideSleepMs = std::max(0.0, m_outsideSleepMs - backoff);
                }
            } else if (m_outsideSleepMs > maxSafe) {
                m_outsideSleepMs = maxSafe;
            }

            return static_cast<std::uint32_t>(std::floor(m_outsideSleepMs));
        }

        void Reset() noexcept
        {
            m_outsideSleepMs = 0.0;
        }

        [[nodiscard]] double CurrentOutsideSleepMs() const noexcept
        {
            return m_outsideSleepMs;
        }

    private:
        double m_outsideSleepMs = 0.0;
    };
}
