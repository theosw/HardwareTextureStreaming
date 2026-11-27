#include "core/BsaIndex.h"
#include "core/LoadPathCache.h"

#include "core/DDSParser.h"

#include <catch2/catch_test_macros.hpp>

#include <cstring>
#include <filesystem>
#include <fstream>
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
}

TEST_CASE("LoadPathCache distinguishes flat-corner textures via full mip-0 sampling and rejects true collisions", "[loadpath]")
{
    stt::LoadPathCache cache(128);

    // Two 64x64 BC7 textures (mip0 = 4096 bytes) that share an IDENTICAL first 64 bytes (flat corner)
    // but differ in the middle of mip 0. Full-mip0 sampled hashing must keep them distinct!
    const auto hdr = stt::BuildDX10DDSHeader(64, 64, 7, DXGI_FORMAT_BC7_UNORM);
    const auto parsed = stt::ParseDDSHeader(hdr);
    REQUIRE(parsed.has_value());
    const std::size_t mip0Bytes = static_cast<std::size_t>(parsed->mips[0].byteSize);
    REQUIRE(mip0Bytes == 4096u);

    std::vector<std::uint8_t> texA(hdr.size() + mip0Bytes, 0x00);
    std::memcpy(texA.data(), hdr.data(), hdr.size());
    texA[hdr.size() + 2048] = 0xAA;

    std::vector<std::uint8_t> texB(hdr.size() + mip0Bytes, 0x00);
    std::memcpy(texB.data(), hdr.data(), hdr.size());
    texB[hdr.size() + 2048] = 0xBB;

    int streamA = 1, streamB = 2;
    cache.ObserveStreamRead(&streamA, texA.data(), texA.size(), [] { return std::string("textures\\armor\\recolor_a.dds"); });
    cache.ObserveStreamRead(&streamB, texB.data(), texB.size(), [] { return std::string("textures\\armor\\recolor_b.dds"); });

    const auto hitA = cache.Lookup(64, 64, 7, DXGI_FORMAT_BC7_UNORM, texA.data() + hdr.size(), mip0Bytes);
    const auto hitB = cache.Lookup(64, 64, 7, DXGI_FORMAT_BC7_UNORM, texB.data() + hdr.size(), mip0Bytes);
    REQUIRE(hitA.has_value());
    REQUIRE(hitB.has_value());
    REQUIRE(hitA->normalizedPath == "textures\\armor\\recolor_a.dds");
    REQUIRE(hitB->normalizedPath == "textures\\armor\\recolor_b.dds");

    // Two different paths with IDENTICAL full mip-0 payload must mark the fingerprint ambiguous -> Lookup returns nullopt!
    int streamC = 3, streamD = 4;
    std::vector<std::uint8_t> blackGlow(hdr.size() + mip0Bytes, 0x00);
    std::memcpy(blackGlow.data(), hdr.data(), hdr.size());
    cache.ObserveStreamRead(&streamC, blackGlow.data(), blackGlow.size(), [] { return std::string("textures\\glow\\black1.dds"); });
    cache.ObserveStreamRead(&streamD, blackGlow.data(), blackGlow.size(), [] { return std::string("textures\\glow\\black2.dds"); });

    REQUIRE(cache.AmbiguousCollisionCount() >= 1u);
    REQUIRE_FALSE(cache.Lookup(64, 64, 7, DXGI_FORMAT_BC7_UNORM, blackGlow.data() + hdr.size(), mip0Bytes).has_value());
}

namespace
{
    struct SyntheticBsaFile
    {
        std::string folder;
        std::string fileName;
        std::uint32_t offset = 0;
        std::uint32_t sizeField = 0; // bit 30 toggles default compression
    };

    std::vector<std::uint8_t> BuildSyntheticBsa(
        std::uint32_t version,
        std::uint32_t archiveFlags,
        const std::vector<SyntheticBsaFile>& files)
    {
        struct FolderGroup
        {
            std::string name;
            std::vector<const SyntheticBsaFile*> items;
        };
        std::vector<FolderGroup> folders;
        for (const auto& f : files) {
            auto it = std::find_if(folders.begin(), folders.end(), [&](const FolderGroup& g) {
                return g.name == f.folder;
            });
            if (it == folders.end()) {
                folders.push_back(FolderGroup{ f.folder, { &f } });
            } else {
                it->items.push_back(&f);
            }
        }

        std::uint32_t totalFolderNameLen = 0;
        for (const auto& g : folders) {
            totalFolderNameLen += static_cast<std::uint32_t>(g.name.size() + 1u);
        }

        std::string fileNamesBlob;
        for (const auto& g : folders) {
            for (const auto* f : g.items) {
                fileNamesBlob.append(f->fileName);
                fileNamesBlob.push_back('\0');
            }
        }

        std::vector<std::uint8_t> buf;
        auto pushU16 = [&](std::uint16_t v) {
            const auto pos = buf.size();
            buf.resize(pos + 2u);
            std::memcpy(buf.data() + pos, &v, 2u);
        };
        auto pushU32 = [&](std::uint32_t v) {
            const auto pos = buf.size();
            buf.resize(pos + 4u);
            std::memcpy(buf.data() + pos, &v, 4u);
        };
        auto pushU64 = [&](std::uint64_t v) {
            const auto pos = buf.size();
            buf.resize(pos + 8u);
            std::memcpy(buf.data() + pos, &v, 8u);
        };

        // 36-byte BSA header
        pushU32(0x00415342u); // "BSA\0"
        pushU32(version);
        pushU32(36u); // offset
        pushU32(archiveFlags);
        pushU32(static_cast<std::uint32_t>(folders.size()));
        pushU32(static_cast<std::uint32_t>(files.size()));
        pushU32(totalFolderNameLen);
        pushU32(static_cast<std::uint32_t>(fileNamesBlob.size()));
        pushU16(0x0002u); // textures flag
        pushU16(0u);

        // Folder records
        for (const auto& g : folders) {
            pushU64(0u); // hash
            pushU32(static_cast<std::uint32_t>(g.items.size()));
            if (version >= 105u) {
                pushU32(0u); // pad
                pushU64(0u); // offset
            } else {
                pushU32(0u); // offset
            }
        }

        // Folder blocks
        for (const auto& g : folders) {
            buf.push_back(static_cast<std::uint8_t>(g.name.size() + 1u));
            buf.insert(buf.end(), g.name.begin(), g.name.end());
            buf.push_back(0u);
            for (const auto* f : g.items) {
                pushU64(0u); // file hash
                pushU32(f->sizeField);
                pushU32(f->offset);
            }
        }

        // File names block
        buf.insert(buf.end(), fileNamesBlob.begin(), fileNamesBlob.end());
        return buf;
    }
}

TEST_CASE("BsaOffsetIndex parses v105/v104 BSAs and resolves uncompressed, compressed (+4), and embedNames offsets", "[bsa]")
{
    // v105 compressed embedNames=false BSA (like vanilla Skyrim - Textures*.bsa / Stalhrim Armors)
    const auto bsa105 = BuildSyntheticBsa(
        105u,
        0x00000007u, // dirNames | fileNames | defaultCompressed
        {
            { "textures\\dlc02\\armor\\stahlrimlight", "stahlrim_armor_light_male_boots.dds", 4785u, 138249u },
            { "textures\\actors\\character\\male", "malehead.dds", 200000u, 0x40000000u | 524288u }, // toggled -> uncompressed
            { "meshes\\clutter", "bucket.nif", 900000u, 4096u }, // non-DDS must be filtered out
        });

    stt::BsaOffsetIndex idx;
    REQUIRE(stt::BsaOffsetIndex::ParseFromHeaderBytes(bsa105, idx));
    REQUIRE(idx.Version() == 105u);
    REQUIRE_FALSE(idx.HasEmbedNames());
    REQUIRE(idx.EntryCount() == 2u);

    // Compressed entry matches both record.offset and record.offset + 4 (post uncompressedSize prefix)
    REQUIRE(idx.LookupByStartOffset(4785u) == "textures\\dlc02\\armor\\stahlrimlight\\stahlrim_armor_light_male_boots.dds");
    REQUIRE(idx.LookupByStartOffset(4789u) == "textures\\dlc02\\armor\\stahlrimlight\\stahlrim_armor_light_male_boots.dds");
    REQUIRE(idx.LookupByStartOffset(4790u).empty());

    // Uncompressed (toggled) entry matches exact offset only, not +4
    REQUIRE(idx.LookupByStartOffset(200000u) == "textures\\actors\\character\\male\\malehead.dds");
    REQUIRE(idx.LookupByStartOffset(200004u).empty());

    // Non-DDS entry is excluded
    REQUIRE(idx.LookupByStartOffset(900000u).empty());

    // v104 legacy BSA + ParseFromFile round-trip
    const auto bsa104 = BuildSyntheticBsa(
        104u,
        0x00000103u, // dirNames | fileNames | embedNames (uncompressed)
        {
            { "textures\\clutter\\common\\", "lampgeneric01.DDS", 10000u, 65536u },
        });

    const auto tmpPath = std::filesystem::temp_directory_path() / "stt_test_v104.bsa";
    {
        std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char*>(bsa104.data()), static_cast<std::streamsize>(bsa104.size()));
    }

    stt::BsaOffsetIndex fileIdx;
    REQUIRE(stt::BsaOffsetIndex::ParseFromFile(tmpPath.string(), fileIdx));
    std::error_code ec;
    std::filesystem::remove(tmpPath, ec);

    REQUIRE(fileIdx.Version() == 104u);
    REQUIRE(fileIdx.HasEmbedNames());
    REQUIRE(fileIdx.EntryCount() == 1u);
    // EmbedNames: record.offset + 1 + len("textures\clutter\common\lampgeneric01.DDS") = 10000 + 42
    REQUIRE(fileIdx.LookupByStartOffset(10042u) == "textures\\clutter\\common\\lampgeneric01.DDS");

    // Truncated/invalid header must fail cleanly without crashing
    stt::BsaOffsetIndex badIdx;
    std::vector<std::uint8_t> truncated(bsa105.begin(), bsa105.begin() + 40);
    REQUIRE_FALSE(stt::BsaOffsetIndex::ParseFromHeaderBytes(truncated, badIdx));
}
