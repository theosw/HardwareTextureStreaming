#include "skse/SkyrimDDSReader.h"

#include "skse/BSResourceHooks.h"

#include <array>
#include <limits>

namespace stt::skse
{
    namespace
    {
        bool ReadExact(RE::BSResourceNiBinaryStream& stream, std::uint8_t* dst, std::size_t count)
        {
            std::size_t remaining = count;
            std::uint8_t* cursor = dst;
            while (remaining > 0) {
                const auto chunk = static_cast<std::uint32_t>(std::min<std::size_t>(remaining, 16u * 1024u * 1024u));
                if (!stream.read(cursor, chunk)) {
                    return false;
                }
                cursor += chunk;
                remaining -= chunk;
            }
            return true;
        }
    }

    std::optional<DDSHeaderInfo> SkyrimDDSFileReader::ReadHeader(
        std::string_view normalizedPath,
        std::string* errorOut)
    {
        if (normalizedPath.empty()) {
            if (errorOut) *errorOut = "Empty DDS path";
            return std::nullopt;
        }

        ScopedInternalDdsRead suppressCapture;
        const std::string pathStr(normalizedPath);
        RE::BSResourceNiBinaryStream stream(pathStr);
        if (!stream.good()) {
            if (errorOut) *errorOut = "BSResource stream failed to open: " + pathStr;
            return std::nullopt;
        }

        std::array<std::uint8_t, kDDSHeaderMaxBytes> buf{};
        // Read legacy 128-byte header first; only read the 20-byte DX10 extension if FourCC == 'DX10'.
        if (!ReadExact(stream, buf.data(), 128)) {
            if (errorOut) *errorOut = "Short read on 128-byte DDS header: " + pathStr;
            return std::nullopt;
        }

        std::uint32_t fourCC = 0;
        std::memcpy(&fourCC, buf.data() + 84, sizeof(fourCC));
        constexpr std::uint32_t kDX10 =
            static_cast<std::uint32_t>('D') |
            (static_cast<std::uint32_t>('X') << 8) |
            (static_cast<std::uint32_t>('1') << 16) |
            (static_cast<std::uint32_t>('0') << 24);

        std::size_t headerLen = 128;
        if (fourCC == kDX10) {
            if (!ReadExact(stream, buf.data() + 128, 20)) {
                if (errorOut) *errorOut = "Short read on DX10 header: " + pathStr;
                return std::nullopt;
            }
            headerLen = 148;
        }

        return ParseDDSHeader(std::span<const std::uint8_t>(buf.data(), headerLen), errorOut);
    }

    bool SkyrimDDSFileReader::ReadMips(
        std::string_view normalizedPath,
        const DDSHeaderInfo& header,
        std::uint32_t firstMip,
        std::uint32_t lastMipInclusive,
        std::vector<ReadMipPayload>& outPayloads,
        std::string* errorOut)
    {
        outPayloads.clear();
        if (firstMip > lastMipInclusive || lastMipInclusive >= header.mips.size()) {
            if (errorOut) *errorOut = "Requested mip range out of bounds";
            return false;
        }

        ScopedInternalDdsRead suppressCapture;
        const std::string pathStr(normalizedPath);
        RE::BSResourceNiBinaryStream stream(pathStr);
        if (!stream.good()) {
            if (errorOut) *errorOut = "BSResource stream failed to open: " + pathStr;
            return false;
        }

        // Re-verify the 128/148-byte DDS header right at offset 0 before reading mip bytes so
        // a misbound path or archive collision can never upload mismatched pixels into a live texture.
        std::array<std::uint8_t, kDDSHeaderMaxBytes> hdrBuf{};
        if (!ReadExact(stream, hdrBuf.data(), 128)) {
            if (errorOut) *errorOut = "Short read on DDS header during ReadMips: " + pathStr;
            return false;
        }
        std::uint32_t fourCC = 0;
        std::memcpy(&fourCC, hdrBuf.data() + 84, sizeof(fourCC));
        constexpr std::uint32_t kDX10 =
            static_cast<std::uint32_t>('D') |
            (static_cast<std::uint32_t>('X') << 8) |
            (static_cast<std::uint32_t>('1') << 16) |
            (static_cast<std::uint32_t>('0') << 24);
        std::size_t hdrLen = 128;
        if (fourCC == kDX10) {
            if (!ReadExact(stream, hdrBuf.data() + 128, 20)) {
                if (errorOut) *errorOut = "Short read on DX10 header during ReadMips: " + pathStr;
                return false;
            }
            hdrLen = 148;
        }
        std::string hdrErr;
        const auto liveHdr = ParseDDSHeader(std::span<const std::uint8_t>(hdrBuf.data(), hdrLen), &hdrErr);
        bool hdrMatch =
            liveHdr &&
            liveHdr->width == header.width &&
            liveHdr->height == header.height &&
            liveHdr->mipCount == header.mipCount &&
            liveHdr->format == header.format &&
            liveHdr->expand24To32 == header.expand24To32 &&
            liveHdr->isCubemap == header.isCubemap &&
            liveHdr->isVolume == header.isVolume &&
            liveHdr->mips.size() == header.mips.size();
        if (hdrMatch) {
            for (std::uint32_t m = firstMip; m <= lastMipInclusive; ++m) {
                const auto& a = liveHdr->mips[m];
                const auto& b = header.mips[m];
                if (a.byteOffset != b.byteOffset || a.byteSize != b.byteSize ||
                    a.rowPitch != b.rowPitch || a.slicePitch != b.slicePitch) {
                    hdrMatch = false;
                    break;
                }
            }
        }
        if (!hdrMatch) {
            if (errorOut) {
                *errorOut = "DDS header mismatch during ReadMips for " + pathStr +
                    (hdrErr.empty() ? "" : (": " + hdrErr));
            }
            return false;
        }

        const std::uint64_t targetOffset = header.mips[firstMip].byteOffset;
        if (targetOffset < hdrLen ||
            targetOffset > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
            if (errorOut) *errorOut = "DDS mip offset out of BSResource seek range";
            return false;
        }
        // BSResourceNiBinaryStream::seek is RELATIVE (kCur) on both SE 1.5.97 and AE 1.6.x!
        // We already consumed hdrLen bytes reading the header above, so seek by (targetOffset - hdrLen).
        const std::uint64_t delta = targetOffset - hdrLen;
        if (delta > 0) {
            stream.seek(static_cast<std::int32_t>(delta));
            if (stream.tell() != static_cast<std::uint32_t>(targetOffset)) {
                if (errorOut) *errorOut = "BSResource relative seek did not reach expected mip offset";
                return false;
            }
        }

        outPayloads.reserve(lastMipInclusive - firstMip + 1);
        std::vector<std::uint8_t> raw24;
        for (std::uint32_t mip = firstMip; mip <= lastMipInclusive; ++mip) {
            const auto& ml = header.mips[mip];
            ReadMipPayload payload{};
            payload.mipIndex = mip;
            if (header.expand24To32) {
                raw24.resize(static_cast<std::size_t>(ml.byteSize));
                if (!ReadExact(stream, raw24.data(), raw24.size())) {
                    if (errorOut) *errorOut = "Short read on 24-bit DDS mip " + std::to_string(mip);
                    outPayloads.clear();
                    return false;
                }
                Expand24BitMipTo32Bit(raw24.data(), ml.width, ml.height, payload.bytes);
                payload.rowPitch = ml.width * 4u;
                payload.slicePitch = payload.rowPitch * ml.height;
            } else {
                payload.rowPitch = ml.rowPitch;
                payload.slicePitch = ml.slicePitch;
                payload.bytes.resize(static_cast<std::size_t>(ml.byteSize));
                if (!ReadExact(stream, payload.bytes.data(), payload.bytes.size())) {
                    if (errorOut) *errorOut = "Short read on DDS mip " + std::to_string(mip);
                    outPayloads.clear();
                    return false;
                }
            }
            outPayloads.push_back(std::move(payload));
        }

        return true;
    }
}
