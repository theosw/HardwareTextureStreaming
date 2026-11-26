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
