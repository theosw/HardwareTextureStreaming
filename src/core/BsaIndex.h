#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace stt
{
    // Compact read-only index mapping BSA file data offsets -> asset paths for `.dds` entries.
    // Built lazily from a BSA's header/directory/filename tables (< 1 ms per archive) so
    // embedNames=false BSAs (vanilla Skyrim - Textures*.bsa and ~98% of mod BSAs) still
    // resolve to their exact asset path during BSResource::ArchiveStream::DoRead.
    class BsaOffsetIndex
    {
    public:
        struct Entry
        {
            std::uint32_t offset = 0;
            std::uint32_t folderIndex = 0;
            std::uint32_t nameOffset = 0;
            std::uint16_t nameLength = 0;
            std::uint8_t isCompressed = 0;
            std::uint8_t reserved = 0;
        };

        // Parses a BSA v104/v105 header + folder/file/name tables from an in-memory buffer
        // (starting at offset 0 of the BSA file). Used directly by unit tests and ParseFromFile.
        [[nodiscard]] static bool ParseFromHeaderBytes(
            std::span<const std::uint8_t> bytes,
            BsaOffsetIndex& outIndex);

        // Reads only the header + directory/file/name tables of a `.bsa` file on disk
        // (via FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE) and builds the index.
        [[nodiscard]] static bool ParseFromFile(
            std::string_view bsaFilePath,
            BsaOffsetIndex& outIndex);

        // Resolves an ArchiveStream::startOffset to its unnormalized BSA relative path
        // (e.g. "textures\\dlc02\\armor\\stahlrimlight\\stahlrim_armor_light_male_boots.dds").
        // Handles both uncompressed (startOffset == record.offset) and compressed
        // (startOffset == record.offset or record.offset + 4) streams, as well as embedNames BSAs.
        [[nodiscard]] std::string LookupByStartOffset(std::uint32_t startOffset) const;

        [[nodiscard]] std::size_t EntryCount() const noexcept { return m_entries.size(); }
        [[nodiscard]] bool HasEmbedNames() const noexcept { return m_embedNames; }
        [[nodiscard]] std::uint32_t Version() const noexcept { return m_version; }

    private:
        [[nodiscard]] std::string BuildPath(const Entry& e) const;

        std::uint32_t m_version = 0;
        bool m_embedNames = false;
        std::vector<std::string> m_folders;
        std::string m_fileNamesBlob;
        std::vector<Entry> m_entries; // sorted ascending by Entry::offset
    };
}
