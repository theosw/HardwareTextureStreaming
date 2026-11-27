#include "core/BsaIndex.h"

#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <cstring>

namespace stt
{
    namespace
    {
        constexpr std::uint32_t kBsaMagic = 0x00415342u; // "BSA\0"
        constexpr std::uint32_t kBsaHeaderSize = 36u;
        constexpr std::uint32_t kFlagIncludeDirNames = 0x00000001u;
        constexpr std::uint32_t kFlagIncludeFileNames = 0x00000002u;
        constexpr std::uint32_t kFlagDefaultCompressed = 0x00000004u;
        constexpr std::uint32_t kFlagEmbedNames = 0x00000100u;
        constexpr std::uint32_t kFileSizeCompressionToggleBit = 0x40000000u;
        constexpr std::uint64_t kMaxMetadataBytes = 64ull * 1024ull * 1024ull;

        struct BsaHeader
        {
            std::uint32_t magic = 0;
            std::uint32_t version = 0;
            std::uint32_t offset = 0;
            std::uint32_t archiveFlags = 0;
            std::uint32_t folderCount = 0;
            std::uint32_t fileCount = 0;
            std::uint32_t totalFolderNameLength = 0;
            std::uint32_t totalFileNameLength = 0;
            std::uint16_t fileFlags = 0;
            std::uint16_t padding = 0;
        };
        static_assert(sizeof(BsaHeader) == kBsaHeaderSize);

        bool ReadHeader(std::span<const std::uint8_t> bytes, BsaHeader& out) noexcept
        {
            if (bytes.size() < kBsaHeaderSize) {
                return false;
            }
            std::memcpy(&out, bytes.data(), sizeof(BsaHeader));
            if (out.magic != kBsaMagic) {
                return false;
            }
            if (out.version != 104u && out.version != 105u) {
                return false;
            }
            if (out.offset < kBsaHeaderSize) {
                return false;
            }
            if ((out.archiveFlags & (kFlagIncludeDirNames | kFlagIncludeFileNames)) !=
                (kFlagIncludeDirNames | kFlagIncludeFileNames)) {
                return false;
            }
            return true;
        }

        bool ComputeMetadataEndOffset(const BsaHeader& hdr, std::uint64_t& outEndOffset) noexcept
        {
            const std::uint64_t folderRecSize = (hdr.version >= 105u) ? 24ull : 16ull;
            const std::uint64_t folderRecBytes = static_cast<std::uint64_t>(hdr.folderCount) * folderRecSize;
            const std::uint64_t folderBlocksBytes =
                static_cast<std::uint64_t>(hdr.totalFolderNameLength) +
                static_cast<std::uint64_t>(hdr.folderCount) +
                static_cast<std::uint64_t>(hdr.fileCount) * 16ull;
            const std::uint64_t total =
                static_cast<std::uint64_t>(hdr.offset) +
                folderRecBytes +
                folderBlocksBytes +
                static_cast<std::uint64_t>(hdr.totalFileNameLength);
            if (total > kMaxMetadataBytes) {
                return false;
            }
            outEndOffset = total;
            return true;
        }

        bool EndsWithDdsIgnoreCase(std::string_view name) noexcept
        {
            if (name.size() < 4u) {
                return false;
            }
            const std::size_t n = name.size();
            return name[n - 4u] == '.' &&
                   std::tolower(static_cast<unsigned char>(name[n - 3u])) == 'd' &&
                   std::tolower(static_cast<unsigned char>(name[n - 2u])) == 'd' &&
                   std::tolower(static_cast<unsigned char>(name[n - 1u])) == 's';
        }

        HANDLE OpenBsaReadOnly(std::string_view path) noexcept
        {
            if (path.empty()) {
                return INVALID_HANDLE_VALUE;
            }
            std::string candidate(path);
            HANDLE h = ::CreateFileA(
                candidate.c_str(),
                GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                return h;
            }

            // If BSFile::fileName is relative without a "Data\" prefix (and not an absolute path),
            // retry under "Data\".
            const bool hasDrive = candidate.size() >= 2u && candidate[1] == ':';
            const bool isUnc = candidate.size() >= 2u && candidate[0] == '\\' && candidate[1] == '\\';
            const bool startsWithData =
                candidate.size() >= 5u &&
                std::tolower(static_cast<unsigned char>(candidate[0])) == 'd' &&
                std::tolower(static_cast<unsigned char>(candidate[1])) == 'a' &&
                std::tolower(static_cast<unsigned char>(candidate[2])) == 't' &&
                std::tolower(static_cast<unsigned char>(candidate[3])) == 'a' &&
                (candidate[4] == '\\' || candidate[4] == '/');

            if (!hasDrive && !isUnc && !startsWithData) {
                std::string dataPath = "Data\\" + candidate;
                h = ::CreateFileA(
                    dataPath.c_str(),
                    GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr,
                    OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                    nullptr);
            }
            return h;
        }

        bool ReadExact(HANDLE h, void* dst, std::size_t size) noexcept
        {
            auto* out = static_cast<std::uint8_t*>(dst);
            std::size_t remaining = size;
            while (remaining > 0u) {
                const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(remaining, 16u * 1024u * 1024u));
                DWORD got = 0;
                if (!::ReadFile(h, out, chunk, &got, nullptr) || got == 0u) {
                    return false;
                }
                out += got;
                remaining -= got;
            }
            return true;
        }
    }

    bool BsaOffsetIndex::ParseFromHeaderBytes(
        std::span<const std::uint8_t> bytes,
        BsaOffsetIndex& outIndex)
    {
        outIndex = {};

        BsaHeader hdr{};
        if (!ReadHeader(bytes, hdr)) {
            return false;
        }

        outIndex.m_version = hdr.version;
        outIndex.m_embedNames = (hdr.archiveFlags & kFlagEmbedNames) != 0u;

        if (hdr.folderCount == 0u || hdr.fileCount == 0u) {
            return true;
        }

        std::uint64_t requiredBytes = 0;
        if (!ComputeMetadataEndOffset(hdr, requiredBytes) || bytes.size() < requiredBytes) {
            return false;
        }

        const std::size_t folderRecSize = (hdr.version >= 105u) ? 24u : 16u;
        const std::size_t folderRecStart = static_cast<std::size_t>(hdr.offset);

        std::vector<std::uint32_t> folderFileCounts(hdr.folderCount);
        std::uint64_t sumFiles = 0;
        for (std::uint32_t i = 0; i < hdr.folderCount; ++i) {
            const std::size_t recPos = folderRecStart + static_cast<std::size_t>(i) * folderRecSize;
            std::uint32_t count = 0;
            std::memcpy(&count, bytes.data() + recPos + 8u, sizeof(count));
            folderFileCounts[i] = count;
            sumFiles += count;
        }
        if (sumFiles != hdr.fileCount) {
            return false;
        }

        std::size_t pos = folderRecStart + static_cast<std::size_t>(hdr.folderCount) * folderRecSize;
        const std::size_t fileNamesStart =
            pos +
            static_cast<std::size_t>(hdr.totalFolderNameLength) +
            static_cast<std::size_t>(hdr.folderCount) +
            static_cast<std::size_t>(hdr.fileCount) * 16u;

        if (fileNamesStart + hdr.totalFileNameLength > bytes.size()) {
            return false;
        }

        outIndex.m_fileNamesBlob.assign(
            reinterpret_cast<const char*>(bytes.data() + fileNamesStart),
            hdr.totalFileNameLength);
        outIndex.m_folders.reserve(hdr.folderCount);

        const bool defaultCompressed = (hdr.archiveFlags & kFlagDefaultCompressed) != 0u;

        // First pass: decode folder names and temporary file record metadata.
        struct RawFileRec
        {
            std::uint32_t folderIndex = 0;
            std::uint32_t size = 0;
            std::uint32_t offset = 0;
        };
        std::vector<RawFileRec> rawFiles;
        rawFiles.reserve(hdr.fileCount);

        for (std::uint32_t fi = 0; fi < hdr.folderCount; ++fi) {
            if (pos >= fileNamesStart) {
                return false;
            }
            const std::uint8_t nameLen = bytes[pos++];
            if (pos + nameLen > fileNamesStart) {
                return false;
            }
            std::string_view folderView(
                reinterpret_cast<const char*>(bytes.data() + pos),
                nameLen);
            pos += nameLen;
            while (!folderView.empty() &&
                   (folderView.back() == '\0' || folderView.back() == '\\' || folderView.back() == '/')) {
                folderView.remove_suffix(1u);
            }
            outIndex.m_folders.emplace_back(folderView);

            const std::uint32_t count = folderFileCounts[fi];
            if (pos + static_cast<std::size_t>(count) * 16u > fileNamesStart) {
                return false;
            }
            for (std::uint32_t j = 0; j < count; ++j) {
                std::uint32_t sz = 0;
                std::uint32_t off = 0;
                std::memcpy(&sz, bytes.data() + pos + 8u, sizeof(sz));
                std::memcpy(&off, bytes.data() + pos + 12u, sizeof(off));
                pos += 16u;
                rawFiles.push_back(RawFileRec{ fi, sz, off });
            }
        }

        // Second pass: walk the null-terminated file name block in exact record order,
        // retaining only `.dds` entries.
        outIndex.m_entries.reserve(std::min<std::size_t>(hdr.fileCount, 1024u));
        std::size_t nameCursor = 0;
        const std::size_t blobSize = outIndex.m_fileNamesBlob.size();
        const char* blobData = outIndex.m_fileNamesBlob.data();

        for (std::uint32_t i = 0; i < hdr.fileCount; ++i) {
            if (nameCursor >= blobSize) {
                break;
            }
            const void* nul = std::memchr(blobData + nameCursor, '\0', blobSize - nameCursor);
            const std::size_t nameEnd = nul
                ? static_cast<std::size_t>(static_cast<const char*>(nul) - blobData)
                : blobSize;
            const std::size_t nameLen = nameEnd - nameCursor;
            std::string_view fileName(blobData + nameCursor, nameLen);
            nameCursor = (nameEnd < blobSize) ? (nameEnd + 1u) : blobSize;

            if (!EndsWithDdsIgnoreCase(fileName) || nameLen > 0xFFFFu) {
                continue;
            }

            const auto& rf = rawFiles[i];
            const bool toggleCompressed = (rf.size & kFileSizeCompressionToggleBit) != 0u;
            const bool isCompressed = defaultCompressed ^ toggleCompressed;

            Entry e{};
            e.offset = rf.offset;
            e.folderIndex = rf.folderIndex;
            e.nameOffset = static_cast<std::uint32_t>(fileName.data() - blobData);
            e.nameLength = static_cast<std::uint16_t>(nameLen);
            e.isCompressed = isCompressed ? 1u : 0u;
            outIndex.m_entries.push_back(e);
        }

        if (outIndex.m_entries.empty()) {
            // Release folder/name memory immediately for non-texture BSAs.
            outIndex.m_folders.clear();
            outIndex.m_folders.shrink_to_fit();
            outIndex.m_fileNamesBlob.clear();
            outIndex.m_fileNamesBlob.shrink_to_fit();
            return true;
        }

        std::sort(
            outIndex.m_entries.begin(),
            outIndex.m_entries.end(),
            [](const Entry& a, const Entry& b) noexcept {
                return a.offset < b.offset;
            });

        return true;
    }

    bool BsaOffsetIndex::ParseFromFile(
        std::string_view bsaFilePath,
        BsaOffsetIndex& outIndex)
    {
        outIndex = {};

        HANDLE h = OpenBsaReadOnly(bsaFilePath);
        if (h == INVALID_HANDLE_VALUE) {
            return false;
        }

        struct HandleGuard
        {
            HANDLE handle = INVALID_HANDLE_VALUE;
            ~HandleGuard()
            {
                if (handle != INVALID_HANDLE_VALUE) {
                    ::CloseHandle(handle);
                }
            }
        } guard{ h };

        std::uint8_t hdrBytes[kBsaHeaderSize]{};
        if (!ReadExact(h, hdrBytes, kBsaHeaderSize)) {
            return false;
        }

        BsaHeader hdr{};
        if (!ReadHeader(std::span<const std::uint8_t>(hdrBytes, kBsaHeaderSize), hdr)) {
            return false;
        }

        std::uint64_t metadataBytes = 0;
        if (!ComputeMetadataEndOffset(hdr, metadataBytes)) {
            return false;
        }

        std::vector<std::uint8_t> buf(static_cast<std::size_t>(metadataBytes));
        std::memcpy(buf.data(), hdrBytes, kBsaHeaderSize);
        if (metadataBytes > kBsaHeaderSize) {
            if (!ReadExact(h, buf.data() + kBsaHeaderSize, static_cast<std::size_t>(metadataBytes - kBsaHeaderSize))) {
                return false;
            }
        }

        return ParseFromHeaderBytes(std::span<const std::uint8_t>(buf.data(), buf.size()), outIndex);
    }

    std::string BsaOffsetIndex::BuildPath(const Entry& e) const
    {
        if (e.folderIndex >= m_folders.size() ||
            static_cast<std::size_t>(e.nameOffset) + e.nameLength > m_fileNamesBlob.size()) {
            return {};
        }
        const std::string& folder = m_folders[e.folderIndex];
        std::string_view file(m_fileNamesBlob.data() + e.nameOffset, e.nameLength);
        while (!file.empty() && (file.front() == '\\' || file.front() == '/')) {
            file.remove_prefix(1u);
        }
        if (folder.empty()) {
            return std::string(file);
        }
        std::string full;
        full.reserve(folder.size() + 1u + file.size());
        full.append(folder);
        full.push_back('\\');
        full.append(file);
        return full;
    }

    std::string BsaOffsetIndex::LookupByStartOffset(std::uint32_t startOffset) const
    {
        if (m_entries.empty()) {
            return {};
        }

        // Find the first entry with offset > startOffset, then inspect the entry right before it.
        const auto it = std::upper_bound(
            m_entries.begin(),
            m_entries.end(),
            startOffset,
            [](std::uint32_t off, const Entry& e) noexcept {
                return off < e.offset;
            });

        if (it == m_entries.begin()) {
            return {};
        }

        const Entry& cand = *(it - 1);
        const std::uint32_t delta = startOffset - cand.offset;

        // Exact match (standard uncompressed or compressedArchiveStream pointing to record.offset).
        if (delta == 0u) {
            return BuildPath(cand);
        }

        // CompressedArchiveStream may advance startOffset past the 4-byte uncompressed size prefix.
        if (cand.isCompressed && delta == 4u) {
            return BuildPath(cand);
        }

        // EmbedNames BSAs prefix payload with [uint8_t len][name] (+ optional 4-byte uncompressed size).
        if (m_embedNames) {
            const std::uint32_t folderLen = (cand.folderIndex < m_folders.size())
                ? static_cast<std::uint32_t>(m_folders[cand.folderIndex].size())
                : 0u;
            const std::uint32_t maxEmbedSlack = 1u + folderLen + 1u + cand.nameLength + (cand.isCompressed ? 4u : 0u);
            if (delta <= maxEmbedSlack) {
                return BuildPath(cand);
            }
        }

        return {};
    }
}
