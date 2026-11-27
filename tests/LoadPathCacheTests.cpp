#include "core/LoadPathCache.h"

#include "core/DDSParser.h"

#include <catch2/catch_test_macros.hpp>

#include <cstring>
#include <vector>

TEST_CASE("LoadPathCache captures single-shot DDS reads and matches sRGB/canonical formats", "[loadpath]")
{
    stt::LoadPathCache cache(128);

    const auto hdr = stt::BuildDX10DDSHeader(1024, 1024, 11, DXGI_FORMAT_BC7_UNORM);
    std::vector<std::uint8_t> fullRead(hdr.size() + 256, 0xAB);
    std::memcpy(fullRead.data(), hdr.data(), hdr.size());
    fullRead[hdr.size() + 0] = 0x12;
    fullRead[hdr.size() + 7] = 0x34;

    int dummyStream = 0;
    cache.ObserveStreamRead(&dummyStream, fullRead.data(), fullRead.size(), [] {
        return std::string("D:\\Games\\Lorerim\\Data\\Textures\\Architecture\\Whiterun\\WRStone01.DDS");
    });

    REQUIRE(cache.ObservedCount() == 1);

    // Lookup with sRGB D3D11 format must match UNORM DDS header!
    const auto hit = cache.Lookup(
        1024, 1024, 11, DXGI_FORMAT_BC7_UNORM_SRGB,
        fullRead.data() + hdr.size(), 256);
    REQUIRE(hit.has_value());
    REQUIRE(hit->normalizedPath == "textures\\architecture\\whiterun\\wrstone01.dds");
    REQUIRE(hit->header.width == 1024);
    REQUIRE(hit->header.height == 1024);
    REQUIRE(hit->header.mipCount == 11);
    REQUIRE(cache.HitCount() == 1);

    // Mismatched mip-0 payload must NOT collide.
    std::vector<std::uint8_t> differentMip0(256, 0xCC);
    REQUIRE_FALSE(cache.Lookup(1024, 1024, 11, DXGI_FORMAT_BC7_UNORM_SRGB, differentMip0.data(), 256).has_value());
}

TEST_CASE("LoadPathCache captures split DX10 header + mip0 reads and ignores non-DDS streams", "[loadpath]")
{
    stt::LoadPathCache cache(64);

    // Non-DDS stream must never invoke resolvePath.
    bool resolveCalled = false;
    std::vector<std::uint8_t> nifBytes(256, 0x4E);
    int nifStream = 0;
    cache.ObserveStreamRead(&nifStream, nifBytes.data(), nifBytes.size(), [&] {
        resolveCalled = true;
        return std::string("meshes\\clutter\\bucket.nif");
    });
    REQUIRE_FALSE(resolveCalled);
    REQUIRE(cache.ObservedCount() == 0);

    // Split 3-chunk DX10 read: 128-byte legacy header, 20-byte DX10 extension, then mip 0.
    const auto hdr = stt::BuildDX10DDSHeader(2048, 2048, 12, DXGI_FORMAT_BC1_UNORM);
    REQUIRE(hdr.size() == 148);
    std::vector<std::uint8_t> mip0(128, 0x5A);
    mip0[3] = 0xEF;

    int ddsStream = 0;
    cache.ObserveStreamRead(&ddsStream, hdr.data(), 128, [] {
        return std::string("Data/Textures/Landscape/Dirt02.dds");
    });
    cache.ObserveStreamRead(&ddsStream, hdr.data() + 128, 20, [] {
        return std::string("should_not_be_called");
    });
    cache.ObserveStreamRead(&ddsStream, mip0.data(), mip0.size(), [] {
        return std::string("should_not_be_called");
    });

    REQUIRE(cache.ObservedCount() == 1);
    const auto hit = cache.Lookup(2048, 2048, 12, DXGI_FORMAT_BC1_UNORM, mip0.data(), mip0.size());
    REQUIRE(hit.has_value());
    REQUIRE(hit->normalizedPath == "textures\\landscape\\dirt02.dds");

    // 4-byte magic read followed by 124-byte header + 20-byte DX10 + mip0 in separate chunks.
    const auto hdr4 = stt::BuildDX10DDSHeader(1024, 1024, 11, DXGI_FORMAT_BC3_UNORM);
    std::vector<std::uint8_t> mip0b(64, 0x99);
    mip0b[11] = 0x42;
    int split4Stream = 0;
    cache.ObserveStreamRead(&split4Stream, hdr4.data(), 4, [] {
        return std::string("data\\textures\\clutter\\barrel01.dds");
    });
    cache.ObserveStreamRead(&split4Stream, hdr4.data() + 4, 124, [] { return std::string{}; });
    cache.ObserveStreamRead(&split4Stream, hdr4.data() + 128, 20, [] { return std::string{}; });
    cache.ObserveStreamRead(&split4Stream, mip0b.data(), mip0b.size(), [] { return std::string{}; });

    const auto hit4 = cache.Lookup(1024, 1024, 11, DXGI_FORMAT_BC3_UNORM_SRGB, mip0b.data(), mip0b.size());
    REQUIRE(hit4.has_value());
    REQUIRE(hit4->normalizedPath == "textures\\clutter\\barrel01.dds");

    // Stream path registration fallback (for embedNames=false BSAs where Stream::DoGetName returns empty).
    int bsaStream = 0;
    cache.RegisterStreamPath(&bsaStream, "Data\\Textures\\DLC02\\Armor\\StahlrimLight\\Stahlrim_Armor_Light_Male_Boots.dds");
    REQUIRE(cache.LookupStreamPath(&bsaStream) == "textures\\dlc02\\armor\\stahlrimlight\\stahlrim_armor_light_male_boots.dds");
    REQUIRE(cache.LookupStreamPath(&split4Stream).empty());
}
