#pragma once

#include "core/DDSReader.h"

namespace stt::skse
{
    // Reads DDS headers and individual mip slices through Skyrim's virtual filesystem
    // (RE::BSResourceNiBinaryStream), transparently supporting both loose files and BSA archives.
    class SkyrimDDSFileReader final : public IDDSFileReader
    {
    public:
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
    };
}
