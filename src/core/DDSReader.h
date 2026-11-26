#pragma once

#include "core/DDSParser.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace stt
{
    struct ReadMipPayload
    {
        std::uint32_t mipIndex = 0;
        std::uint32_t rowPitch = 0;
        std::uint32_t slicePitch = 0;
        std::vector<std::uint8_t> bytes;
    };

    // Abstract DDS reader: implemented by SkyrimDDSReader (RE::BSResourceNiBinaryStream)
    // for loose files + BSA archives, and DiskDDSReader for tests.
    class IDDSFileReader
    {
    public:
        virtual ~IDDSFileReader() = default;

        // Opens the DDS header and verifies format/dimensions without reading full pixel data.
        [[nodiscard]] virtual std::optional<DDSHeaderInfo> ReadHeader(
            std::string_view normalizedPath,
            std::string* errorOut = nullptr) = 0;

        // Reads contiguous mip range [firstMip .. lastMipInclusive] into memory.
        [[nodiscard]] virtual bool ReadMips(
            std::string_view normalizedPath,
            const DDSHeaderInfo& header,
            std::uint32_t firstMip,
            std::uint32_t lastMipInclusive,
            std::vector<ReadMipPayload>& outPayloads,
            std::string* errorOut = nullptr) = 0;
    };

    class DiskDDSFileReader final : public IDDSFileReader
    {
    public:
        explicit DiskDDSFileReader(std::filesystem::path rootDir);

        [[nodiscard]] std::optional<DDSHeaderInfo> ReadHeader(
            std::string_view normalizedPath,
            std::string* errorOut = nullptr) override;

        [[nodiscard]] bool ReadMips(
            std::string_view normalizedPath,
            const DDSHeaderInfo& header,
            std::uint32_t firstMip,
            std::uint32_t lastMipInclusive,
            std::vector<ReadMipPayload>& outPayloads,
            std::string* errorOut = nullptr) override;

    private:
        [[nodiscard]] std::filesystem::path ResolvePath(std::string_view normalizedPath) const;
        std::filesystem::path m_rootDir;
    };
}
