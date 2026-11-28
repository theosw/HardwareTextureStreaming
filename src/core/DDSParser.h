#pragma once

#include <dxgiformat.h>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace stt
{
    struct FormatLayout
    {
        bool blockCompressed = false;
        std::uint32_t bytesPerUnit = 0; // Bytes per 4x4 block (BC) or per pixel (uncompressed)

        [[nodiscard]] bool Valid() const noexcept { return bytesPerUnit > 0; }
    };

    struct MipLayout
    {
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t rowPitch = 0;
        std::uint32_t slicePitch = 0;
        std::uint64_t byteOffset = 0; // Absolute offset from start of DDS file
        std::uint64_t byteSize = 0;
    };

    struct DDSHeaderInfo
    {
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t mipCount = 0;
        std::uint32_t arraySize = 1;
        bool isCubemap = false;
        bool isVolume = false;
        bool expand24To32 = false; // Legacy 24-bit BGR/RGB DDS expanded to 32-bit BGRX/RGBA on upload
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        FormatLayout layout{};
        std::uint32_t pixelDataOffset = 0; // 128 for legacy DDS, 148 for DX10 DDS
        std::vector<MipLayout> mips;
    };

    // Expands packed 24-bit per-pixel mip data (3 bytes/pixel) into 32-bit (4 bytes/pixel, alpha=0xFF).
    void Expand24BitMipTo32Bit(
        const std::uint8_t* src24,
        std::uint32_t width,
        std::uint32_t height,
        std::vector<std::uint8_t>& out32);

    inline constexpr std::uint32_t kDDSHeaderMaxBytes = 148;

    [[nodiscard]] FormatLayout GetFormatLayout(DXGI_FORMAT format) noexcept;
    [[nodiscard]] DXGI_FORMAT CanonicalizeFormat(DXGI_FORMAT format) noexcept;
    [[nodiscard]] bool IsTiledStreamingFormat(DXGI_FORMAT format) noexcept;
    [[nodiscard]] bool AreFormatsCompatible(DXGI_FORMAT a, DXGI_FORMAT b) noexcept;

    [[nodiscard]] MipLayout ComputeMipLayout(
        DXGI_FORMAT format,
        std::uint32_t baseWidth,
        std::uint32_t baseHeight,
        std::uint32_t mipIndex,
        std::uint64_t byteOffset) noexcept;

    [[nodiscard]] std::uint64_t ComputeMipChainBytes(
        DXGI_FORMAT format,
        std::uint32_t width,
        std::uint32_t height,
        std::uint32_t mipCount) noexcept;

    [[nodiscard]] std::optional<DDSHeaderInfo> ParseDDSHeader(
        std::span<const std::uint8_t> headerBytes,
        std::string* errorOut = nullptr);

    // Helper for generating valid synthetic DX10 DDS buffers in tests and tools.
    [[nodiscard]] std::vector<std::uint8_t> BuildDX10DDSHeader(
        std::uint32_t width,
        std::uint32_t height,
        std::uint32_t mipCount,
        DXGI_FORMAT format);
}
