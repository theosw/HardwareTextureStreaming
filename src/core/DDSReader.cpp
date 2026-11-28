#include "core/DDSReader.h"

#include <array>
#include <fstream>

namespace stt
{
    DiskDDSFileReader::DiskDDSFileReader(std::filesystem::path rootDir)
        : m_rootDir(std::move(rootDir))
    {
    }

    std::filesystem::path DiskDDSFileReader::ResolvePath(std::string_view normalizedPath) const
    {
        std::filesystem::path rel(normalizedPath);
        if (rel.is_absolute()) {
            return rel;
        }
        return m_rootDir / rel;
    }

    std::optional<DDSHeaderInfo> DiskDDSFileReader::ReadHeader(
        std::string_view normalizedPath,
        std::string* errorOut)
    {
        const auto fullPath = ResolvePath(normalizedPath);
        std::ifstream file(fullPath, std::ios::binary);
        if (!file) {
            if (errorOut) *errorOut = "Could not open DDS file: " + fullPath.string();
            return std::nullopt;
        }

        std::array<std::uint8_t, kDDSHeaderMaxBytes> buf{};
        file.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        const auto bytesRead = static_cast<std::size_t>(file.gcount());
        return ParseDDSHeader(std::span<const std::uint8_t>(buf.data(), bytesRead), errorOut);
    }

    bool DiskDDSFileReader::ReadMips(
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

        const auto fullPath = ResolvePath(normalizedPath);
        std::ifstream file(fullPath, std::ios::binary);
        if (!file) {
            if (errorOut) *errorOut = "Could not open DDS file: " + fullPath.string();
            return false;
        }

        const std::uint64_t startOffset = header.mips[firstMip].byteOffset;
        file.seekg(static_cast<std::streamoff>(startOffset), std::ios::beg);
        if (!file) {
            if (errorOut) *errorOut = "Seek failed on DDS file";
            return false;
        }

        outPayloads.reserve(lastMipInclusive - firstMip + 1);
        std::vector<std::uint8_t> raw24;
        for (std::uint32_t mip = firstMip; mip <= lastMipInclusive; ++mip) {
            const auto& ml = header.mips[mip];
            ReadMipPayload payload{};
            payload.mipIndex = mip;
            if (header.expand24To32) {
                raw24.resize(static_cast<std::size_t>(ml.byteSize));
                if (!file.read(reinterpret_cast<char*>(raw24.data()), static_cast<std::streamsize>(ml.byteSize))) {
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
                if (!file.read(reinterpret_cast<char*>(payload.bytes.data()), static_cast<std::streamsize>(ml.byteSize))) {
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
