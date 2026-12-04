#include "core/TilePool.h"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("TilePool allocates lazily, coalesces frees, and enforces hard budget", "[tilepool]")
{
    stt::TilePool pool;
    // CPU-only mode (device == nullptr): 128 MiB budget = 2048 tiles, 64 MiB chunks = 1024 tiles
    pool.Initialize(nullptr, nullptr, 128, 64);

    auto s0 = pool.GetStats();
    REQUIRE(s0.budgetTiles == 2048);
    REQUIRE(s0.allocatedPoolTiles == 0);
    REQUIRE(s0.liveTiles == 0);

    auto a1 = pool.Allocate(500);
    REQUIRE(a1.has_value());
    REQUIRE(a1->spans.size() == 1);
    REQUIRE(pool.GetStats().chunkCount == 1);
    REQUIRE(pool.GetStats().liveTiles == 500);

    auto a2 = pool.Allocate(524);
    REQUIRE(a2.has_value());
    REQUIRE(a2->spans.size() == 1);
    REQUIRE(pool.GetStats().chunkCount == 1);
    REQUIRE(pool.GetStats().liveTiles == 1024);

    // Next allocation lazily creates chunk 2
    auto a3 = pool.Allocate(800);
    REQUIRE(a3.has_value());
    REQUIRE(pool.GetStats().chunkCount == 2);
    REQUIRE(pool.GetStats().liveTiles == 1824);

    // Request exceeding remaining 224 tiles must fail cleanly
    REQUIRE_FALSE(pool.Allocate(300).has_value());

    // Free a1 and a2 via deferred frame fence
    pool.ScheduleFree(std::move(*a1), 10);
    pool.ScheduleFree(std::move(*a2), 10);
    REQUIRE(pool.GetStats().liveTiles == 800);
    REQUIRE(pool.GetStats().pendingFreeTiles == 1024);

    // Still fenced at frame 9
    REQUIRE(pool.Reclaim(9) == 0);
    REQUIRE_FALSE(pool.Allocate(500).has_value());

    // Reclaimed at frame 10 and coalesced back into a single 1024-tile contiguous range!
    REQUIRE(pool.Reclaim(10) == 1024);
    REQUIRE(pool.GetStats().pendingFreeTiles == 0);

    auto coalesced = pool.Allocate(1024);
    REQUIRE(coalesced.has_value());
    REQUIRE(coalesced->spans.size() == 1);

    // Free everything and verify TrimIdleChunks shrinks back to 1 chunk
    pool.FreeImmediate(*a3);
    pool.FreeImmediate(*coalesced);
    REQUIRE(pool.GetStats().liveTiles == 0);
    const auto trimmed = pool.TrimIdleChunks(1);
    REQUIRE(trimmed == 1024);
    REQUIRE(pool.GetStats().chunkCount == 1);
}

TEST_CASE("TilePool handles fragmented non-contiguous allocations seamlessly", "[tilepool]")
{
    stt::TilePool pool;
    pool.Initialize(nullptr, nullptr, 64, 64); // 1024 tiles total in 1 chunk

    auto b1 = pool.Allocate(256);
    auto b2 = pool.Allocate(256);
    auto b3 = pool.Allocate(256);
    auto b4 = pool.Allocate(256);
    REQUIRE((b1 && b2 && b3 && b4));

    // Punch two non-adjacent holes (b1 and b3 -> 512 free tiles in 2 spans)
    pool.FreeImmediate(*b1);
    pool.FreeImmediate(*b3);

    auto multi = pool.Allocate(512);
    REQUIRE(multi.has_value());
    REQUIRE(multi->totalTiles == 512);
    REQUIRE(multi->spans.size() == 2);
}

TEST_CASE("TilePool AllocateBelow and ShouldCompact enable tail eviction and shrinking", "[tilepool]")
{
    stt::TilePool pool;
    // 128 MiB budget = 2048 tiles, 16 MiB chunks = 256 tiles (8 chunks)
    pool.Initialize(nullptr, nullptr, 128, 16);

    // Fill 6 chunks (1536 tiles) with 6 allocations of 256 tiles each
    std::vector<stt::TileAllocation> allocs;
    for (int i = 0; i < 6; ++i) {
        auto a = pool.Allocate(256);
        REQUIRE(a.has_value());
        allocs.push_back(std::move(*a));
    }
    REQUIRE(pool.GetStats().chunkCount == 6);
    REQUIRE(pool.GetStats().allocatedPoolTiles == 1536);

    // Free the first 5 chunks, leaving ONLY allocs[5] pinned at the tail [1280..1536)
    for (int i = 0; i < 5; ++i) {
        pool.FreeImmediate(allocs[i]);
    }
    REQUIRE(pool.GetStats().liveTiles == 256);
    REQUIRE(pool.TrimIdleChunks(1) == 0); // Tail is pinned!

    std::uint32_t targetEnd = 0;
    REQUIRE(pool.ShouldCompact(targetEnd, 2));
    REQUIRE(targetEnd < 1280);
    REQUIRE(allocs[5].MaxEndTile() > targetEnd);

    // Relocate allocs[5] strictly below targetEnd
    auto relocated = pool.AllocateBelow(256, targetEnd);
    REQUIRE(relocated.has_value());
    REQUIRE(relocated->MaxEndTile() <= targetEnd);
    REQUIRE(relocated->spans.front().startTile == 0);

    pool.FreeImmediate(allocs[5]);
    // Gradual trim caps how many chunks ResizeTilePool drops per call.
    const auto trimmedStep = pool.TrimIdleChunks(1, 2);
    REQUIRE(trimmedStep == 512); // 2 chunks (128 MiB) reclaimed on first step
    REQUIRE(pool.GetStats().chunkCount == 4);
    REQUIRE(pool.GetStats().allocatedPoolTiles == 1024);

    // Remaining idle chunks trim cleanly on subsequent calls.
    const auto trimmedRest = pool.TrimIdleChunks(1);
    REQUIRE(trimmedRest == 768); // Remaining 3 chunks reclaimed!
    REQUIRE(pool.GetStats().chunkCount == 1);
    REQUIRE(pool.GetStats().allocatedPoolTiles == 256);
}

TEST_CASE("TilePool growth cooldown expires via AdvanceFrame even with zero pending frees", "[tilepool]")
{
    stt::TilePool pool;
    pool.Initialize(nullptr, nullptr, 64, 16); // 1024 budget tiles, 256 tiles per chunk
    REQUIRE(pool.EffectiveBudgetTiles() == 1024);

    // Commit chunk 0 (256 tiles).
    auto a0 = pool.Allocate(256);
    REQUIRE(a0.has_value());
    REQUIRE(pool.GetStats().allocatedPoolTiles == 256);

    // Simulate a transient ResizeTilePool OOM failure at render frame 10 with no pending frees.
    pool.AdvanceFrame(10);
    pool.SetFailResizeForTest(true);
    auto failed = pool.Allocate(256);
    REQUIRE_FALSE(failed.has_value());
    REQUIRE(pool.EffectiveBudgetTiles() == 256); // Soft-capped at committed size

    // Simulate GPU fence clock staying at 0 (because no frees are pending) while render frames advance.
    pool.SetFailResizeForTest(false);
    for (std::uint64_t f = 11; f < 130; ++f) {
        pool.AdvanceFrame(f);
        pool.Reclaim(0);
    }
    REQUIRE(pool.EffectiveBudgetTiles() == 256); // Still in 120-frame cooldown at frame 129

    // Frame 130 (10 + 120): cooldown expires and pool can grow again without needing any prior eviction.
    pool.AdvanceFrame(130);
    pool.Reclaim(0);
    REQUIRE(pool.EffectiveBudgetTiles() == 1024);
    auto a1 = pool.Allocate(256);
    REQUIRE(a1.has_value());
    REQUIRE(pool.GetStats().allocatedPoolTiles == 512);
}
