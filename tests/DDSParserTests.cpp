#include "core/DDSParser.h"
#include "core/DDSReader.h"

#include <catch2/catch_test_macros.hpp>

#include <cstring>
#include <filesystem>
#include <fstream>

TEST_CASE("ParseDDSHeader decodes DX10 BC7 mip chain accurately", "[dds]")
{
    const auto hdrBytes = stt::BuildDX10DDSHeader(4096, 4096, 13, DXGI_FORMAT_BC7_UNORM_SRGB);
    std::string err;
    const auto parsed = stt::ParseDDSHeader(hdrBytes, &err);
    REQUIRE(parsed.has_value());
    REQUIRE(err.empty());
    REQUIRE(parsed->width == 4096);
    REQUIRE(parsed->height == 4096);
    REQUIRE(parsed->mipCount == 13);
    REQUIRE(parsed->format == DXGI_FORMAT_BC7_UNORM_SRGB);
    REQUIRE(parsed->pixelDataOffset == 148);
    REQUIRE(parsed->mips.size() == 13);

    // Mip 0: 4096x4096 BC7 = 1024*1024 blocks * 16 bytes = 16 MiB
    REQUIRE(parsed->mips[0].byteOffset == 148);
    REQUIRE(parsed->mips[0].rowPitch == 16384);
    REQUIRE(parsed->mips[0].byteSize == 16ULL * 1024 * 1024);

    // Mip 1: 2048x2048 BC7 = 4 MiB immediately after Mip 0
    REQUIRE(parsed->mips[1].byteOffset == 148 + 16ULL * 1024 * 1024);
    REQUIRE(parsed->mips[1].byteSize == 4ULL * 1024 * 1024);

    // Smallest mips (2x2 and 1x1) occupy 1 BC7 block (16 bytes) each
    REQUIRE(parsed->mips[11].width == 2);
    REQUIRE(parsed->mips[11].byteSize == 16);
    REQUIRE(parsed->mips[12].width == 1);
    REQUIRE(parsed->mips[12].byteSize == 16);

    REQUIRE(stt::AreFormatsCompatible(DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_UNORM_SRGB));
    REQUIRE(stt::AreFormatsCompatible(DXGI_FORMAT_BC7_TYPELESS, DXGI_FORMAT_BC7_UNORM));
    REQUIRE_FALSE(stt::AreFormatsCompatible(DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC7_UNORM));
}

TEST_CASE("ParseDDSHeader decodes legacy DXT1 header", "[dds]")
{
    std::vector<std::uint8_t> buf(128, 0);
    std::memcpy(buf.data(), "DDS ", 4);
    const std::uint32_t hdrSize = 124;
    const std::uint32_t height = 1024;
    const std::uint32_t width = 1024;
    const std::uint32_t mips = 11;
    const std::uint32_t pfSize = 32;
    const std::uint32_t pfFlags = 0x4u; // DDPF_FOURCC
    std::memcpy(buf.data() + 4, &hdrSize, 4);
    std::memcpy(buf.data() + 12, &height, 4);
    std::memcpy(buf.data() + 16, &width, 4);
    std::memcpy(buf.data() + 28, &mips, 4);
    std::memcpy(buf.data() + 76, &pfSize, 4);
    std::memcpy(buf.data() + 80, &pfFlags, 4);
    std::memcpy(buf.data() + 84, "DXT1", 4);

    const auto parsed = stt::ParseDDSHeader(buf);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->format == DXGI_FORMAT_BC1_UNORM);
    REQUIRE(parsed->pixelDataOffset == 128);
    REQUIRE(parsed->mips[0].byteSize == 512ULL * 1024); // 1024x1024 BC1 = 0.5 MiB
}

TEST_CASE("ParseDDSHeader rejects corrupt buffers and absurd mipMapCount", "[dds]")
{
    std::vector<std::uint8_t> bad(64, 0);
    std::string err;
    REQUIRE_FALSE(stt::ParseDDSHeader(bad, &err).has_value());
    REQUIRE_FALSE(err.empty());

    // Corrupt mipMapCount (> 15) must fail cleanly instead of throwing bad_alloc on vector::reserve.
    auto hugeMips = stt::BuildDX10DDSHeader(1024, 1024, 11, DXGI_FORMAT_BC7_UNORM);
    const std::uint32_t absurdMipCount = 0x7FFFFFFFu;
    std::memcpy(hugeMips.data() + 28, &absurdMipCount, sizeof(absurdMipCount));
    err.clear();
    REQUIRE_FALSE(stt::ParseDDSHeader(hugeMips, &err).has_value());
    REQUIRE_FALSE(err.empty());
}

TEST_CASE("DiskDDSFileReader reads partial mip slices accurately", "[dds]")
{
    const auto tempDir = std::filesystem::temp_directory_path() / "stt_dds_reader_test";
    std::filesystem::create_directories(tempDir);
    const auto filePath = tempDir / "test_rgba.dds";

    const auto hdrBytes = stt::BuildDX10DDSHeader(64, 64, 7, DXGI_FORMAT_R8G8B8A8_UNORM);
    const auto parsed = stt::ParseDDSHeader(hdrBytes);
    REQUIRE(parsed.has_value());

    {
        std::ofstream out(filePath, std::ios::binary);
        out.write(reinterpret_cast<const char*>(hdrBytes.data()), static_cast<std::streamsize>(hdrBytes.size()));
        for (std::uint32_t m = 0; m < parsed->mipCount; ++m) {
            std::vector<std::uint8_t> mipData(static_cast<std::size_t>(parsed->mips[m].byteSize), static_cast<std::uint8_t>(0x10 + m));
            out.write(reinterpret_cast<const char*>(mipData.data()), static_cast<std::streamsize>(mipData.size()));
        }
    }

    stt::DiskDDSFileReader reader(tempDir);
    const auto readHdr = reader.ReadHeader("test_rgba.dds");
    REQUIRE(readHdr.has_value());
    REQUIRE(readHdr->width == 64);

    std::vector<stt::ReadMipPayload> payloads;
    REQUIRE(reader.ReadMips("test_rgba.dds", *readHdr, 1, 3, payloads));
    REQUIRE(payloads.size() == 3);
    REQUIRE(payloads[0].mipIndex == 1);
    REQUIRE(payloads[0].bytes.front() == 0x11);
    REQUIRE(payloads[1].mipIndex == 2);
    REQUIRE(payloads[1].bytes.front() == 0x12);
    REQUIRE(payloads[2].mipIndex == 3);
    REQUIRE(payloads[2].bytes.front() == 0x13);

    std::filesystem::remove_all(tempDir);
}

TEST_CASE("ParseDDSHeader and DiskDDSFileReader expand legacy 24-bit BGR DDS to 32-bit BGRX", "[dds]")
{
    // Matches Skyrim mod normal maps such as ElderWand_n.dds (pfFlags=0x40, bpp=24, R=0xFF0000, G=0xFF00, B=0xFF).
    std::vector<std::uint8_t> hdr(128, 0);
    std::memcpy(hdr.data(), "DDS ", 4);
    const std::uint32_t hdrSize = 124;
    const std::uint32_t dim = 8;
    const std::uint32_t mips = 4;
    const std::uint32_t pfSize = 32;
    const std::uint32_t pfFlags = 0x40u; // DDPF_RGB
    const std::uint32_t bpp = 24;
    const std::uint32_t rMask = 0x00FF0000u;
    const std::uint32_t gMask = 0x0000FF00u;
    const std::uint32_t bMask = 0x000000FFu;
    std::memcpy(hdr.data() + 4, &hdrSize, 4);
    std::memcpy(hdr.data() + 12, &dim, 4);
    std::memcpy(hdr.data() + 16, &dim, 4);
    std::memcpy(hdr.data() + 28, &mips, 4);
    std::memcpy(hdr.data() + 76, &pfSize, 4);
    std::memcpy(hdr.data() + 80, &pfFlags, 4);
    std::memcpy(hdr.data() + 88, &bpp, 4);
    std::memcpy(hdr.data() + 92, &rMask, 4);
    std::memcpy(hdr.data() + 96, &gMask, 4);
    std::memcpy(hdr.data() + 100, &bMask, 4);

    const auto parsed = stt::ParseDDSHeader(hdr);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->format == DXGI_FORMAT_B8G8R8X8_UNORM);
    REQUIRE(parsed->expand24To32);
    REQUIRE(parsed->mips.size() == 4);
    REQUIRE(parsed->mips[0].byteSize == 8 * 8 * 3);
    REQUIRE(parsed->mips[1].byteOffset == 128 + 8 * 8 * 3);
    REQUIRE(parsed->mips[1].byteSize == 4 * 4 * 3);

    const auto tempDir = std::filesystem::temp_directory_path() / "stt_dds_24bit_test";
    std::filesystem::create_directories(tempDir);
    const auto filePath = tempDir / "legacy_24bit_n.dds";
    {
        std::ofstream out(filePath, std::ios::binary);
        out.write(reinterpret_cast<const char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
        for (std::uint32_t m = 0; m < parsed->mipCount; ++m) {
            const auto& ml = parsed->mips[m];
            std::vector<std::uint8_t> raw(static_cast<std::size_t>(ml.byteSize));
            for (std::size_t p = 0; p + 2 < raw.size(); p += 3) {
                raw[p + 0] = static_cast<std::uint8_t>(0x10 + m); // B
                raw[p + 1] = static_cast<std::uint8_t>(0x40 + m); // G
                raw[p + 2] = static_cast<std::uint8_t>(0x80 + m); // R
            }
            out.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
        }
    }

    stt::DiskDDSFileReader reader(tempDir);
    std::vector<stt::ReadMipPayload> payloads;
    REQUIRE(reader.ReadMips("legacy_24bit_n.dds", *parsed, 0, 1, payloads));
    REQUIRE(payloads.size() == 2);
    REQUIRE(payloads[0].rowPitch == 8 * 4);
    REQUIRE(payloads[0].bytes.size() == 8 * 8 * 4);
    REQUIRE(payloads[0].bytes[0] == 0x10);
    REQUIRE(payloads[0].bytes[1] == 0x40);
    REQUIRE(payloads[0].bytes[2] == 0x80);
    REQUIRE(payloads[0].bytes[3] == 0xFF);
    REQUIRE(payloads[1].rowPitch == 4 * 4);
    REQUIRE(payloads[1].bytes.size() == 4 * 4 * 4);
    REQUIRE(payloads[1].bytes[0] == 0x11);
    REQUIRE(payloads[1].bytes[3] == 0xFF);

    std::filesystem::remove_all(tempDir);
}

TEST_CASE("DDSParser rejects oversized dimensions above D3D11 16384 limit", "[dds]")
{
    auto hdr = stt::BuildDX10DDSHeader(1024, 1024, 1, DXGI_FORMAT_BC7_UNORM);
    // Patch width & height to 65536 (would overflow 32-bit 24-bit slicePitch if accepted).
    const std::uint32_t huge = 65536u;
    std::memcpy(hdr.data() + 12, &huge, sizeof(huge)); // height
    std::memcpy(hdr.data() + 16, &huge, sizeof(huge)); // width

    std::string err;
    const auto parsed = stt::ParseDDSHeader(hdr, &err);
    REQUIRE_FALSE(parsed.has_value());
    REQUIRE_FALSE(err.empty());
}
