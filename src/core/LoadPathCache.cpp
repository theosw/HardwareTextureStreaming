#include "core/LoadPathCache.h"

#include "core/Config.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace stt
{
    namespace
    {
        constexpr std::uint32_t kDdsMagic = 0x20534444u; // 'DDS '
        constexpr std::uint32_t kDx10FourCC =
            static_cast<std::uint32_t>('D') |
            (static_cast<std::uint32_t>('X') << 8) |
            (static_cast<std::uint32_t>('1') << 16) |
            (static_cast<std::uint32_t>('0') << 24);

        struct PendingStreamState
        {
            const LoadPathCache* owner = nullptr;
            const void* streamId = nullptr;
            std::uint32_t headerBytesFilled = 0; // 4 = got magic, 128 = waiting for DX10 ext, 148/128+parsed = waiting for mip 0
            bool headerParsed = false;
            std::array<std::uint8_t, kDDSHeaderMaxBytes> headerBuf{};
            std::string normalizedPath;
            DDSHeaderInfo header{};
        };

        thread_local PendingStreamState t_pending{};
    }

    std::uint64_t HashMip0Prefix(const void* data, std::size_t byteSize) noexcept
    {
        if (!data || byteSize == 0) {
            return 0;
        }
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        const std::size_t len = std::min<std::size_t>(byteSize, 64u);
        std::uint64_t h = 14695981039346656037ULL;
        for (std::size_t i = 0; i < len; ++i) {
            h ^= static_cast<std::uint64_t>(bytes[i]);
            h *= 1099511628211ULL;
        }
        return h;
    }

    LoadPathCache::LoadPathCache(std::size_t maxEntries)
        : m_maxEntries(std::max<std::size_t>(64u, maxEntries))
    {
    }

    void LoadPathCache::RegisterStreamPath(const void* streamId, std::string_view rawPath)
    {
        if (!streamId || rawPath.empty()) {
            return;
        }
        std::string norm = NormalizeTexturePath(rawPath);
        if (norm.empty()) {
            return;
        }
        constexpr std::size_t kMaxStreamEntries = 4096u;
        std::scoped_lock lk(m_streamMutex);
        const auto it = m_streamPaths.find(streamId);
        if (it != m_streamPaths.end()) {
            it->second = std::move(norm);
            return;
        }
        if (m_streamFifo.size() >= kMaxStreamEntries) {
            m_streamPaths.erase(m_streamFifo.front());
            m_streamFifo.pop_front();
        }
        m_streamFifo.push_back(streamId);
        m_streamPaths.emplace(streamId, std::move(norm));
    }

    std::string LoadPathCache::LookupStreamPath(const void* streamId) const
    {
        if (!streamId) {
            return {};
        }
        std::scoped_lock lk(m_streamMutex);
        const auto it = m_streamPaths.find(streamId);
        return (it != m_streamPaths.end()) ? it->second : std::string{};
    }

    void LoadPathCache::InsertEntry(
        const DDSHeaderInfo& header,
        std::string normalizedPath,
        std::uint64_t mip0Hash)
    {
        if (normalizedPath.empty() || mip0Hash == 0 || header.mips.empty()) {
            return;
        }
        Fingerprint fp{};
        fp.width = header.width;
        fp.height = header.height;
        fp.mipCount = header.mipCount;
        fp.canonicalFormat = CanonicalizeFormat(header.format);
        fp.mip0Hash = mip0Hash;

        std::scoped_lock lk(m_mutex);
        const auto it = m_map.find(fp);
        if (it != m_map.end()) {
            it->second.normalizedPath = std::move(normalizedPath);
            it->second.header = header;
            return;
        }
        if (m_fifo.size() >= m_maxEntries) {
            m_map.erase(m_fifo.front());
            m_fifo.pop_front();
        }
        m_fifo.push_back(fp);
        m_map.emplace(fp, CapturedDds{ std::move(normalizedPath), header });
    }

    void LoadPathCache::ObserveStreamRead(
        const void* streamId,
        const void* buffer,
        std::size_t bytesRead,
        const std::function<std::string()>& resolvePath)
    {
        if (!streamId || !buffer || bytesRead < 4u) {
            return;
        }

        const auto* bytes = static_cast<const std::uint8_t*>(buffer);

        // 1. Continuation of a split DDS read on the same stream & thread (e.g., 4+124+20+mip0 or 128+20+mip0).
        if (t_pending.owner == this && t_pending.streamId == streamId) {
            if (!t_pending.headerParsed) {
                if (t_pending.headerBytesFilled < 128u) {
                    const std::size_t need = 128u - t_pending.headerBytesFilled;
                    const std::size_t take = std::min(need, bytesRead);
                    std::memcpy(t_pending.headerBuf.data() + t_pending.headerBytesFilled, bytes, take);
                    t_pending.headerBytesFilled += static_cast<std::uint32_t>(take);
                    bytes += take;
                    bytesRead -= take;
                    if (t_pending.headerBytesFilled < 128u) {
                        return;
                    }
                }

                std::uint32_t fourCC = 0;
                std::memcpy(&fourCC, t_pending.headerBuf.data() + 84, sizeof(fourCC));
                const bool isDx10 = (fourCC == kDx10FourCC);
                const std::size_t targetHdrLen = isDx10 ? 148u : 128u;

                if (t_pending.headerBytesFilled < targetHdrLen) {
                    const std::size_t need = targetHdrLen - t_pending.headerBytesFilled;
                    const std::size_t take = std::min(need, bytesRead);
                    std::memcpy(t_pending.headerBuf.data() + t_pending.headerBytesFilled, bytes, take);
                    t_pending.headerBytesFilled += static_cast<std::uint32_t>(take);
                    bytes += take;
                    bytesRead -= take;
                    if (t_pending.headerBytesFilled < targetHdrLen) {
                        return;
                    }
                }

                auto hdr = ParseDDSHeader(std::span<const std::uint8_t>(t_pending.headerBuf.data(), targetHdrLen));
                if (!hdr || hdr->isCubemap || hdr->isVolume || hdr->mipCount <= 1u) {
                    if (!hdr) {
                        m_parseFailures.fetch_add(1, std::memory_order_relaxed);
                    }
                    t_pending = {};
                    return;
                }
                t_pending.header = std::move(*hdr);
                t_pending.headerParsed = true;
                m_observedDds.fetch_add(1, std::memory_order_relaxed);

                if (bytesRead >= 16u) {
                    const std::uint64_t h = HashMip0Prefix(bytes, bytesRead);
                    InsertEntry(t_pending.header, std::move(t_pending.normalizedPath), h);
                    t_pending = {};
                }
                return;
            }

            // Waiting for mip-0 bytes immediately after the header read.
            if (bytesRead >= 16u) {
                const std::uint64_t h = HashMip0Prefix(bytes, bytesRead);
                InsertEntry(t_pending.header, std::move(t_pending.normalizedPath), h);
            }
            t_pending = {};
            return;
        }

        // 2. Fast reject any non-DDS read (first 4 bytes != 'DDS ').
        std::uint32_t magic = 0;
        std::memcpy(&magic, bytes, sizeof(magic));
        if (magic != kDdsMagic) {
            return;
        }

        // Resolve and normalize stream name only once we've confirmed a 'DDS ' magic header.
        const std::string rawPath = resolvePath ? resolvePath() : std::string{};
        std::string normPath = NormalizeTexturePath(rawPath);
        if (normPath.empty()) {
            return;
        }

        // Split header read starting with < 128 bytes (e.g. 4-byte magic read first).
        if (bytesRead < 128u) {
            t_pending = {};
            t_pending.owner = this;
            t_pending.streamId = streamId;
            t_pending.headerBytesFilled = static_cast<std::uint32_t>(bytesRead);
            t_pending.headerParsed = false;
            std::memcpy(t_pending.headerBuf.data(), bytes, bytesRead);
            t_pending.normalizedPath = std::move(normPath);
            return;
        }

        std::uint32_t fourCC = 0;
        std::memcpy(&fourCC, bytes + 84, sizeof(fourCC));
        const bool isDx10 = (fourCC == kDx10FourCC);

        if (isDx10 && bytesRead < 148u) {
            t_pending = {};
            t_pending.owner = this;
            t_pending.streamId = streamId;
            t_pending.headerBytesFilled = static_cast<std::uint32_t>(bytesRead);
            t_pending.headerParsed = false;
            std::memcpy(t_pending.headerBuf.data(), bytes, bytesRead);
            t_pending.normalizedPath = std::move(normPath);
            return;
        }

        const std::size_t hdrLen = isDx10 ? 148u : 128u;
        auto hdr = ParseDDSHeader(std::span<const std::uint8_t>(bytes, hdrLen));
        if (!hdr || hdr->isCubemap || hdr->isVolume || hdr->mipCount <= 1u) {
            if (!hdr) {
                m_parseFailures.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }

        m_observedDds.fetch_add(1, std::memory_order_relaxed);

        // Single-shot read containing both header and mip 0 (the common Skyrim BSTextureDB path).
        if (bytesRead >= hdrLen + 16u) {
            const std::uint64_t h = HashMip0Prefix(bytes + hdrLen, bytesRead - hdrLen);
            InsertEntry(*hdr, std::move(normPath), h);
            return;
        }

        // Header-only read; expect mip 0 on the next DoRead for this stream.
        t_pending = {};
        t_pending.owner = this;
        t_pending.streamId = streamId;
        t_pending.headerBytesFilled = static_cast<std::uint32_t>(hdrLen);
        t_pending.headerParsed = true;
        t_pending.normalizedPath = std::move(normPath);
        t_pending.header = std::move(*hdr);
    }

    std::optional<CapturedDds> LoadPathCache::Lookup(
        std::uint32_t width,
        std::uint32_t height,
        std::uint32_t mipCount,
        DXGI_FORMAT format,
        const void* mip0Data,
        std::size_t mip0ByteSize) const
    {
        if (!mip0Data || mip0ByteSize < 16u) {
            return std::nullopt;
        }
        Fingerprint fp{};
        fp.width = width;
        fp.height = height;
        fp.mipCount = mipCount;
        fp.canonicalFormat = CanonicalizeFormat(format);
        fp.mip0Hash = HashMip0Prefix(mip0Data, mip0ByteSize);

        std::scoped_lock lk(m_mutex);
        const auto it = m_map.find(fp);
        if (it == m_map.end()) {
            return std::nullopt;
        }
        m_lookupHits.fetch_add(1, std::memory_order_relaxed);
        return it->second;
    }

    void LoadPathCache::Clear()
    {
        {
            std::scoped_lock lk(m_mutex);
            m_map.clear();
            m_fifo.clear();
        }
        {
            std::scoped_lock lk(m_streamMutex);
            m_streamPaths.clear();
            m_streamFifo.clear();
        }
    }
}
