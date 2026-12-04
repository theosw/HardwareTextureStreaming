#include "core/DDSParser.h"

#include <algorithm>
#include <cstring>

namespace stt
{
    namespace
    {
        constexpr std::uint32_t MakeFourCC(char a, char b, char c, char d) noexcept
        {
            return static_cast<std::uint32_t>(static_cast<std::uint8_t>(a)) |
                   (static_cast<std::uint32_t>(static_cast<std::uint8_t>(b)) << 8) |
                   (static_cast<std::uint32_t>(static_cast<std::uint8_t>(c)) << 16) |
                   (static_cast<std::uint32_t>(static_cast<std::uint8_t>(d)) << 24);
        }

        constexpr std::uint32_t kDDSMagic = MakeFourCC('D', 'D', 'S', ' ');
        constexpr std::uint32_t kFourCC_DXT1 = MakeFourCC('D', 'X', 'T', '1');
        constexpr std::uint32_t kFourCC_DXT2 = MakeFourCC('D', 'X', 'T', '2');
        constexpr std::uint32_t kFourCC_DXT3 = MakeFourCC('D', 'X', 'T', '3');
        constexpr std::uint32_t kFourCC_DXT4 = MakeFourCC('D', 'X', 'T', '4');
        constexpr std::uint32_t kFourCC_DXT5 = MakeFourCC('D', 'X', 'T', '5');
        constexpr std::uint32_t kFourCC_ATI1 = MakeFourCC('A', 'T', 'I', '1');
        constexpr std::uint32_t kFourCC_BC4U = MakeFourCC('B', 'C', '4', 'U');
        constexpr std::uint32_t kFourCC_BC4S = MakeFourCC('B', 'C', '4', 'S');
        constexpr std::uint32_t kFourCC_ATI2 = MakeFourCC('A', 'T', 'I', '2');
        constexpr std::uint32_t kFourCC_BC5U = MakeFourCC('B', 'C', '5', 'U');
        constexpr std::uint32_t kFourCC_BC5S = MakeFourCC('B', 'C', '5', 'S');
        constexpr std::uint32_t kFourCC_DX10 = MakeFourCC('D', 'X', '1', '0');

        constexpr std::uint32_t kDDPF_ALPHAPIXELS = 0x00000001u;
        constexpr std::uint32_t kDDPF_ALPHA = 0x00000002u;
        constexpr std::uint32_t kDDPF_FOURCC = 0x00000004u;
        constexpr std::uint32_t kDDPF_RGB = 0x00000040u;
        constexpr std::uint32_t kDDPF_LUMINANCE = 0x00020000u;

        constexpr std::uint32_t kDDSCAPS2_CUBEMAP = 0x00000200u;
        constexpr std::uint32_t kDDSCAPS2_VOLUME = 0x00200000u;
        constexpr std::uint32_t kDDSD_CAPS = 0x00000001u;
        constexpr std::uint32_t kDDSD_HEIGHT = 0x00000002u;
        constexpr std::uint32_t kDDSD_WIDTH = 0x00000004u;
        constexpr std::uint32_t kDDSD_PIXELFORMAT = 0x00001000u;
        constexpr std::uint32_t kDDSD_MIPMAPCOUNT = 0x00020000u;
        constexpr std::uint32_t kDDSD_LINEARSIZE = 0x00080000u;
        constexpr std::uint32_t kDDSCAPS_TEXTURE = 0x00001000u;
        constexpr std::uint32_t kDDSCAPS_COMPLEX = 0x00000008u;
        constexpr std::uint32_t kDDSCAPS_MIPMAP = 0x00400000u;

        struct RawDDSPixelFormat
        {
            std::uint32_t size;
            std::uint32_t flags;
            std::uint32_t fourCC;
            std::uint32_t rgbBitCount;
            std::uint32_t rBitMask;
            std::uint32_t gBitMask;
            std::uint32_t bBitMask;
            std::uint32_t aBitMask;
        };
        static_assert(sizeof(RawDDSPixelFormat) == 32);

        struct RawDDSHeader
        {
            std::uint32_t size;
            std::uint32_t flags;
            std::uint32_t height;
            std::uint32_t width;
            std::uint32_t pitchOrLinearSize;
            std::uint32_t depth;
            std::uint32_t mipMapCount;
            std::uint32_t reserved1[11];
            RawDDSPixelFormat ddspf;
            std::uint32_t caps;
            std::uint32_t caps2;
            std::uint32_t caps3;
            std::uint32_t caps4;
            std::uint32_t reserved2;
        };
        static_assert(sizeof(RawDDSHeader) == 124);

        struct RawDDSHeaderDX10
        {
            std::uint32_t dxgiFormat;
            std::uint32_t resourceDimension;
            std::uint32_t miscFlag;
            std::uint32_t arraySize;
            std::uint32_t miscFlags2;
        };
        static_assert(sizeof(RawDDSHeaderDX10) == 20);

        DXGI_FORMAT LegacyPixelFormatToDXGI(const RawDDSPixelFormat& pf, bool& outExpand24To32) noexcept
        {
            outExpand24To32 = false;
            if (pf.flags & kDDPF_FOURCC) {
                switch (pf.fourCC) {
                case kFourCC_DXT1: return DXGI_FORMAT_BC1_UNORM;
                case kFourCC_DXT2:
                case kFourCC_DXT3: return DXGI_FORMAT_BC2_UNORM;
                case kFourCC_DXT4:
                case kFourCC_DXT5: return DXGI_FORMAT_BC3_UNORM;
                case kFourCC_ATI1:
                case kFourCC_BC4U: return DXGI_FORMAT_BC4_UNORM;
                case kFourCC_BC4S: return DXGI_FORMAT_BC4_SNORM;
                case kFourCC_ATI2:
                case kFourCC_BC5U: return DXGI_FORMAT_BC5_UNORM;
                case kFourCC_BC5S: return DXGI_FORMAT_BC5_SNORM;
                case 21: return DXGI_FORMAT_B8G8R8A8_UNORM; // D3DFMT_A8R8G8B8
                case 22: return DXGI_FORMAT_B8G8R8X8_UNORM; // D3DFMT_X8R8G8B8
                case 36: return DXGI_FORMAT_R16G16B16A16_UNORM;
                case 110: return DXGI_FORMAT_R16G16B16A16_SNORM;
                case 111: return DXGI_FORMAT_R16_FLOAT;
                case 112: return DXGI_FORMAT_R16G16_FLOAT;
                case 113: return DXGI_FORMAT_R16G16B16A16_FLOAT;
                case 114: return DXGI_FORMAT_R32_FLOAT;
                case 115: return DXGI_FORMAT_R32G32_FLOAT;
                case 116: return DXGI_FORMAT_R32G32B32A32_FLOAT;
                default: return DXGI_FORMAT_UNKNOWN;
                }
            }

            if (pf.flags & kDDPF_RGB) {
                if (pf.rgbBitCount == 32) {
                    if (pf.rBitMask == 0x000000FFu && pf.gBitMask == 0x0000FF00u &&
                        pf.bBitMask == 0x00FF0000u &&
                        (pf.aBitMask == 0xFF000000u || pf.aBitMask == 0x00000000u)) {
                        return DXGI_FORMAT_R8G8B8A8_UNORM;
                    }
                    if (pf.rBitMask == 0x00FF0000u && pf.gBitMask == 0x0000FF00u &&
                        pf.bBitMask == 0x000000FFu && pf.aBitMask == 0xFF000000u) {
                        return DXGI_FORMAT_B8G8R8A8_UNORM;
                    }
                    if (pf.rBitMask == 0x00FF0000u && pf.gBitMask == 0x0000FF00u &&
                        pf.bBitMask == 0x000000FFu && pf.aBitMask == 0x00000000u) {
                        return DXGI_FORMAT_B8G8R8X8_UNORM;
                    }
                    if (pf.rBitMask == 0x0000FFFFu && pf.gBitMask == 0xFFFF0000u) {
                        return DXGI_FORMAT_R16G16_UNORM;
                    }
                } else if (pf.rgbBitCount == 24) {
                    // Legacy 24-bit BGR (D3DFMT_R8G8B8) -> Skyrim uploads as 32-bit DXGI_FORMAT_B8G8R8X8_UNORM.
                    if (pf.rBitMask == 0x00FF0000u && pf.gBitMask == 0x0000FF00u && pf.bBitMask == 0x000000FFu) {
                        outExpand24To32 = true;
                        return DXGI_FORMAT_B8G8R8X8_UNORM;
                    }
                    if (pf.rBitMask == 0x000000FFu && pf.gBitMask == 0x0000FF00u && pf.bBitMask == 0x00FF0000u) {
                        outExpand24To32 = true;
                        return DXGI_FORMAT_R8G8B8A8_UNORM;
                    }
                } else if (pf.rgbBitCount == 16) {
                    if (pf.rBitMask == 0x7C00u && pf.gBitMask == 0x03E0u &&
                        pf.bBitMask == 0x001Fu && pf.aBitMask == 0x8000u) {
                        return DXGI_FORMAT_B5G5R5A1_UNORM;
                    }
                    if (pf.rBitMask == 0xF800u && pf.gBitMask == 0x07E0u && pf.bBitMask == 0x001Fu) {
                        return DXGI_FORMAT_B5G6R5_UNORM;
                    }
                }
            } else if (pf.flags & kDDPF_LUMINANCE) {
                if (pf.rgbBitCount == 8 && pf.rBitMask == 0xFFu) {
                    return DXGI_FORMAT_R8_UNORM;
                }
                if (pf.rgbBitCount == 16 && pf.rBitMask == 0xFFFFu && pf.aBitMask == 0u) {
                    return DXGI_FORMAT_R16_UNORM;
                }
                if (pf.rgbBitCount == 16 && pf.rBitMask == 0x00FFu && pf.aBitMask == 0xFF00u) {
                    return DXGI_FORMAT_R8G8_UNORM;
                }
            } else if ((pf.flags & kDDPF_ALPHA) && pf.rgbBitCount == 8) {
                return DXGI_FORMAT_A8_UNORM;
            }

            return DXGI_FORMAT_UNKNOWN;
        }
    }

    void Expand24BitMipTo32Bit(
        const std::uint8_t* src24,
        std::uint32_t width,
        std::uint32_t height,
        std::vector<std::uint8_t>& out32)
    {
        const std::size_t pixelCount = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
        out32.resize(pixelCount * 4u);
        std::uint8_t* dst = out32.data();
        for (std::size_t i = 0; i < pixelCount; ++i) {
            dst[i * 4u + 0u] = src24[i * 3u + 0u];
            dst[i * 4u + 1u] = src24[i * 3u + 1u];
            dst[i * 4u + 2u] = src24[i * 3u + 2u];
            dst[i * 4u + 3u] = 0xFFu;
        }
    }

    FormatLayout GetFormatLayout(DXGI_FORMAT format) noexcept
    {
        switch (format) {
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC4_TYPELESS:
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC4_SNORM:
            return { true, 8 };

        case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC5_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:
        case DXGI_FORMAT_BC6H_TYPELESS:
        case DXGI_FORMAT_BC6H_UF16:
        case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_BC7_TYPELESS:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            return { true, 16 };

        case DXGI_FORMAT_R8_TYPELESS:
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_R8_UINT:
        case DXGI_FORMAT_R8_SNORM:
        case DXGI_FORMAT_R8_SINT:
        case DXGI_FORMAT_A8_UNORM:
            return { false, 1 };

        case DXGI_FORMAT_R8G8_TYPELESS:
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8G8_UINT:
        case DXGI_FORMAT_R8G8_SNORM:
        case DXGI_FORMAT_R8G8_SINT:
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R16_SNORM:
        case DXGI_FORMAT_R16_SINT:
        case DXGI_FORMAT_B5G6R5_UNORM:
        case DXGI_FORMAT_B5G5R5A1_UNORM:
            return { false, 2 };

        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SINT:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UINT:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM:
        case DXGI_FORMAT_R16G16_SNORM:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT:
            return { false, 4 };

        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R32G32_TYPELESS:
        case DXGI_FORMAT_R32G32_FLOAT:
            return { false, 8 };

        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
            return { false, 16 };

        default:
            return {};
        }
    }

    DXGI_FORMAT CanonicalizeFormat(DXGI_FORMAT format) noexcept
    {
        switch (format) {
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM_SRGB: return DXGI_FORMAT_BC1_UNORM;
        case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC2_UNORM_SRGB: return DXGI_FORMAT_BC2_UNORM;
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM_SRGB: return DXGI_FORMAT_BC3_UNORM;
        case DXGI_FORMAT_BC4_TYPELESS: return DXGI_FORMAT_BC4_UNORM;
        case DXGI_FORMAT_BC5_TYPELESS: return DXGI_FORMAT_BC5_UNORM;
        case DXGI_FORMAT_BC6H_TYPELESS: return DXGI_FORMAT_BC6H_UF16;
        case DXGI_FORMAT_BC7_TYPELESS:
        case DXGI_FORMAT_BC7_UNORM_SRGB: return DXGI_FORMAT_BC7_UNORM;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
        default: return format;
        }
    }

    bool IsTiledStreamingFormat(DXGI_FORMAT format) noexcept
    {
        // D3D11.2 Tiled Resources support all standard BC formats and power-of-two bpp uncompressed formats.
        // Formats with 24/96 bpp or non-standard subsampled layouts are excluded.
        switch (CanonicalizeFormat(format)) {
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC4_SNORM:
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:
        case DXGI_FORMAT_BC6H_UF16:
        case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
            return true;
        default:
            return false;
        }
    }

    bool AreFormatsCompatible(DXGI_FORMAT a, DXGI_FORMAT b) noexcept
    {
        if (a == b) {
            return true;
        }
        return CanonicalizeFormat(a) == CanonicalizeFormat(b);
    }

    MipLayout ComputeMipLayout(
        DXGI_FORMAT format,
        std::uint32_t baseWidth,
        std::uint32_t baseHeight,
        std::uint32_t mipIndex,
        std::uint64_t byteOffset) noexcept
    {
        MipLayout out{};
        const auto layout = GetFormatLayout(format);
        if (!layout.Valid()) {
            return out;
        }
        out.width = std::max<std::uint32_t>(1u, baseWidth >> mipIndex);
        out.height = std::max<std::uint32_t>(1u, baseHeight >> mipIndex);
        out.byteOffset = byteOffset;
        if (layout.blockCompressed) {
            const std::uint32_t blocksW = std::max<std::uint32_t>(1u, (out.width + 3u) / 4u);
            const std::uint32_t blocksH = std::max<std::uint32_t>(1u, (out.height + 3u) / 4u);
            out.rowPitch = blocksW * layout.bytesPerUnit;
            out.slicePitch = out.rowPitch * blocksH;
        } else {
            out.rowPitch = out.width * layout.bytesPerUnit;
            out.slicePitch = out.rowPitch * out.height;
        }
        out.byteSize = out.slicePitch;
        return out;
    }

    std::uint64_t ComputeMipChainBytes(
        DXGI_FORMAT format,
        std::uint32_t width,
        std::uint32_t height,
        std::uint32_t mipCount) noexcept
    {
        std::uint64_t total = 0;
        for (std::uint32_t mip = 0; mip < mipCount; ++mip) {
            total += ComputeMipLayout(format, width, height, mip, total).byteSize;
        }
        return total;
    }

    std::optional<DDSHeaderInfo> ParseDDSHeader(
        std::span<const std::uint8_t> headerBytes,
        std::string* errorOut)
    {
        if (headerBytes.size() < 4 + sizeof(RawDDSHeader)) {
            if (errorOut) *errorOut = "Buffer smaller than 128-byte DDS header";
            return std::nullopt;
        }

        std::uint32_t magic = 0;
        std::memcpy(&magic, headerBytes.data(), sizeof(magic));
        if (magic != kDDSMagic) {
            if (errorOut) *errorOut = "Invalid DDS magic";
            return std::nullopt;
        }

        RawDDSHeader hdr{};
        std::memcpy(&hdr, headerBytes.data() + 4, sizeof(hdr));
        if (hdr.size != sizeof(RawDDSHeader) || hdr.ddspf.size != sizeof(RawDDSPixelFormat)) {
            if (errorOut) *errorOut = "Unexpected DDS header or pixel-format struct size";
            return std::nullopt;
        }
        // D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION is 16384; reject zero or oversized dimensions early
        // so corrupt headers cannot overflow row/slice byte calculations.
        if (hdr.width == 0u || hdr.height == 0u || hdr.width > 16384u || hdr.height > 16384u) {
            if (errorOut) *errorOut = "Invalid DDS dimensions (must be 1..16384)";
            return std::nullopt;
        }

        DDSHeaderInfo info{};
        info.width = hdr.width;
        info.height = hdr.height;
        // Clamp mipCount to D3D11's max (15 mips covers up to 16384x16384) so corrupt DDS headers
        // cannot trigger huge vector::reserve allocations inside BSResource::Stream::DoRead.
        if (hdr.mipMapCount > 15u) {
            if (errorOut) *errorOut = "Invalid DDS mipMapCount (> 15)";
            return std::nullopt;
        }
        info.mipCount = std::max<std::uint32_t>(1u, hdr.mipMapCount);
        info.isCubemap = (hdr.caps2 & kDDSCAPS2_CUBEMAP) != 0;
        info.isVolume = (hdr.caps2 & kDDSCAPS2_VOLUME) != 0;
        info.pixelDataOffset = 4u + sizeof(RawDDSHeader);

        const bool hasDX10 = ((hdr.ddspf.flags & kDDPF_FOURCC) != 0) && (hdr.ddspf.fourCC == kFourCC_DX10);
        if (hasDX10) {
            if (headerBytes.size() < 4 + sizeof(RawDDSHeader) + sizeof(RawDDSHeaderDX10)) {
                if (errorOut) *errorOut = "Truncated DX10 DDS header";
                return std::nullopt;
            }
            RawDDSHeaderDX10 dx10{};
            std::memcpy(&dx10, headerBytes.data() + 4 + sizeof(RawDDSHeader), sizeof(dx10));
            info.format = static_cast<DXGI_FORMAT>(dx10.dxgiFormat);
            info.arraySize = std::max<std::uint32_t>(1u, dx10.arraySize);
            if ((dx10.miscFlag & 0x4u) != 0) { // D3D11_RESOURCE_MISC_TEXTURECUBE
                info.isCubemap = true;
            }
            if (dx10.resourceDimension == 4u) { // D3D11_RESOURCE_DIMENSION_TEXTURE3D
                info.isVolume = true;
            }
            info.pixelDataOffset += sizeof(RawDDSHeaderDX10);
        } else {
            info.format = LegacyPixelFormatToDXGI(hdr.ddspf, info.expand24To32);
        }

        info.layout = GetFormatLayout(info.format);
        if (!info.layout.Valid()) {
            if (errorOut) *errorOut = "Unsupported or unknown DXGI format in DDS";
            return std::nullopt;
        }

        info.mips.reserve(info.mipCount);
        std::uint64_t offset = info.pixelDataOffset;
        for (std::uint32_t mip = 0; mip < info.mipCount; ++mip) {
            MipLayout ml{};
            if (info.expand24To32) {
                ml.width = std::max<std::uint32_t>(1u, info.width >> mip);
                ml.height = std::max<std::uint32_t>(1u, info.height >> mip);
                ml.rowPitch = ml.width * 3u;
                const std::uint64_t sliceBytes = static_cast<std::uint64_t>(ml.rowPitch) * ml.height;
                ml.slicePitch = static_cast<std::uint32_t>(sliceBytes);
                ml.byteOffset = offset;
                ml.byteSize = sliceBytes;
            } else {
                ml = ComputeMipLayout(info.format, info.width, info.height, mip, offset);
            }
            info.mips.push_back(ml);
            offset += ml.byteSize;
        }

        return info;
    }

    std::vector<std::uint8_t> BuildDX10DDSHeader(
        std::uint32_t width,
        std::uint32_t height,
        std::uint32_t mipCount,
        DXGI_FORMAT format)
    {
        std::vector<std::uint8_t> out(4 + sizeof(RawDDSHeader) + sizeof(RawDDSHeaderDX10), 0);
        std::memcpy(out.data(), &kDDSMagic, sizeof(kDDSMagic));

        RawDDSHeader hdr{};
        hdr.size = sizeof(RawDDSHeader);
        hdr.flags = kDDSD_CAPS | kDDSD_HEIGHT | kDDSD_WIDTH | kDDSD_PIXELFORMAT | kDDSD_LINEARSIZE |
                    (mipCount > 1 ? kDDSD_MIPMAPCOUNT : 0u);
        hdr.height = height;
        hdr.width = width;
        hdr.mipMapCount = mipCount;
        hdr.pitchOrLinearSize = ComputeMipLayout(format, width, height, 0, 0).slicePitch;
        hdr.ddspf.size = sizeof(RawDDSPixelFormat);
        hdr.ddspf.flags = kDDPF_FOURCC;
        hdr.ddspf.fourCC = kFourCC_DX10;
        hdr.caps = kDDSCAPS_TEXTURE | (mipCount > 1 ? (kDDSCAPS_COMPLEX | kDDSCAPS_MIPMAP) : 0u);

        RawDDSHeaderDX10 dx10{};
        dx10.dxgiFormat = static_cast<std::uint32_t>(format);
        dx10.resourceDimension = 3u; // D3D11_RESOURCE_DIMENSION_TEXTURE2D
        dx10.arraySize = 1u;

        std::memcpy(out.data() + 4, &hdr, sizeof(hdr));
        std::memcpy(out.data() + 4 + sizeof(hdr), &dx10, sizeof(dx10));
        return out;
    }
}
