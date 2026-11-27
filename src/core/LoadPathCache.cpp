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

        std::uint64_t Fnv1aUpdate(std::uint64_t h, const std::uint8_t* bytes, std::size_t len) noexcept
        {
            for (std::size_t i = 0; i < len; ++i) {
                h ^= static_cast<std::uint64_t>(bytes[i]);
                h *= 1099511628211ULL;
            }
            return h;
        }
    }

    std::uint64_t HashMip0Prefix(const void* data, std::size_t byteSize) noexcept
    {
        if (!data || byteSize == 0) {
            return 0;
        }
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        const std::size_t len = std::min<std::size_t>(byteSize, 64u);
        return Fnv1aUpdate(14695981039346656037ULL, bytes, len);
    }

    std::uint64_t HashMip0Sampled(const void* data, std::size_t byteSize) noexcept
    {
        if (!data || byteSize == 0) {
            return 0;
        }
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        if (byteSize <= 256u) {
            return Fnv1aUpdate(14695981039346656037ULL, bytes, byteSize);
        }

        // Sample four deterministic 64-byte windows across the full mip-0 buffer:
        // start (0%), quarter (25%), middle (50%), and tail (end - 64).
        constexpr std::size_t kWindow = 64u;
        const std::array<std::size_t, 4> offsets = {
            0u,
            byteSize / 4u,
            byteSize / 2u,
            byteSize - kWindow
        };
        std::uint64_t h = 14695981039346656037ULL;
        for (std::size_t off : offsets) {
            const std::size_t len = std::min<std::size_t>(kWindow, byteSize - off);
            h = Fnv1aUpdate(h, bytes + off, len);
        }
        return h;
    }

    LoadPathCache::LoadPathCache(std::size_t maxEntries)
        : m_maxEntries(std::max<std::size_t>(64u, maxEntries))
    {
    }

    void LoadPathCache::InsertIntoMap(
        MapType& map,
        std::deque<Fingerprint>& fifo,
        const DDSHeaderInfo& header,
        const std::string& normalizedPath,
        std::uint64_t mip0Hash)
    {
        if (mip0Hash == 0) {
            return;
        }
        Fingerprint fp{};
        fp.width = header.width;
        fp.height = header.height;
        fp.mipCount = header.mipCount;
        fp.canonicalFormat = CanonicalizeFormat(header.format);
        fp.mip0Hash = mip0Hash;

        const auto it = map.find(fp);
        if (it != map.end()) {
            if (it->second.dds.normalizedPath != normalizedPath) {
                if (!it->second.ambiguous) {
                    it->second.ambiguous = true;
                    m_ambiguousCollisions.fetch_add(1, std::memory_order_relaxed);
                }
            } else {
                it->second.dds.header = header;
            }
            return;
        }
        if (fifo.size() >= m_maxEntries) {
            map.erase(fifo.front());
            fifo.pop_front();
        }
        fifo.push_back(fp);
        map.emplace(fp, CacheValue{ CapturedDds{ normalizedPath, header }, false });
    }

    void LoadPathCache::InsertEntry(
        const DDSHeaderInfo& header,
        std::string normalizedPath,
        std::uint64_t fullSampledHash,
        std::uint64_t prefixHash)
    {
        if (normalizedPath.empty() || header.mips.empty()) {
            return;
        }
        std::scoped_lock lk(m_mutex);
        if (fullSampledHash != 0) {
            InsertIntoMap(m_fullMap, m_fullFifo, header, normalizedPath, fullSampledHash);
        }
        if (prefixHash != 0) {
            InsertIntoMap(m_prefixMap, m_prefixFifo, header, normalizedPath, prefixHash);
        }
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
        std::uint32_t magic = 0;
        std::memcpy(&magic, bytes, sizeof(magic));

        // 1. Continuation of a split DDS read on the same stream & thread (e.g., 4+124+20+mip0 or 128+20+mip0).
        // If a reused stream pointer begins a brand-new DDS header ('DDS ' + >= 128 bytes) while we were
        // waiting for mip 0 of a previous stream, drop the stale pending state and start fresh.
        if (t_pending.owner == this && t_pending.streamId == streamId) {
            if (t_pending.headerParsed && magic == kDdsMagic && bytesRead >= 128u) {
                t_pending = {};
            } else {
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
                    if (!hdr || hdr->isCubemap || hdr->isVolume || hdr->mipCount <= 1u || hdr->mips.empty()) {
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
                        const std::size_t mip0Size = static_cast<std::size_t>(t_pending.header.mips[0].byteSize);
                        const std::uint64_t fullH = (bytesRead >= mip0Size)
                            ? HashMip0Sampled(bytes, mip0Size)
                            : 0u;
                        const std::uint64_t prefH = HashMip0Prefix(bytes, bytesRead);
                        InsertEntry(t_pending.header, std::move(t_pending.normalizedPath), fullH, prefH);
                        t_pending = {};
                    }
                    return;
                }

                // Waiting for mip-0 bytes immediately after the header read.
                if (bytesRead >= 16u && !t_pending.header.mips.empty()) {
                    const std::size_t mip0Size = static_cast<std::size_t>(t_pending.header.mips[0].byteSize);
                    const std::uint64_t fullH = (bytesRead >= mip0Size)
                        ? HashMip0Sampled(bytes, mip0Size)
                        : 0u;
                    const std::uint64_t prefH = HashMip0Prefix(bytes, bytesRead);
                    InsertEntry(t_pending.header, std::move(t_pending.normalizedPath), fullH, prefH);
                }
                t_pending = {};
                return;
            }
        }

        // 2. Fast reject any non-DDS read (first 4 bytes != 'DDS ').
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
        if (!hdr || hdr->isCubemap || hdr->isVolume || hdr->mipCount <= 1u || hdr->mips.empty()) {
            if (!hdr) {
                m_parseFailures.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }

        m_observedDds.fetch_add(1, std::memory_order_relaxed);

        // Single-shot read containing both header and mip 0 (the common Skyrim BSTextureDB path).
        if (bytesRead >= hdrLen + 16u) {
            const std::size_t payloadBytes = bytesRead - hdrLen;
            const std::size_t mip0Size = static_cast<std::size_t>(hdr->mips[0].byteSize);
            const std::uint64_t fullH = (payloadBytes >= mip0Size)
                ? HashMip0Sampled(bytes + hdrLen, mip0Size)
                : 0u;
            const std::uint64_t prefH = HashMip0Prefix(bytes + hdrLen, payloadBytes);
            InsertEntry(*hdr, std::move(normPath), fullH, prefH);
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
        const DXGI_FORMAT canon = CanonicalizeFormat(format);

        Fingerprint fullFp{};
        fullFp.width = width;
        fullFp.height = height;
        fullFp.mipCount = mipCount;
        fullFp.canonicalFormat = canon;
        fullFp.mip0Hash = HashMip0Sampled(mip0Data, mip0ByteSize);

        Fingerprint prefFp = fullFp;
        prefFp.mip0Hash = HashMip0Prefix(mip0Data, mip0ByteSize);

        std::scoped_lock lk(m_mutex);

        // 1. Prefer the 4-window full mip-0 fingerprint (near-zero collision probability).
        if (const auto it = m_fullMap.find(fullFp); it != m_fullMap.end()) {
            if (it->second.ambiguous) {
                return std::nullopt;
            }
            m_lookupHits.fetch_add(1, std::memory_order_relaxed);
            return it->second.dds;
        }

        // 2. Fallback to prefix-only map for split/partial stream reads (still rejecting ambiguous keys).
        if (const auto it = m_prefixMap.find(prefFp); it != m_prefixMap.end()) {
            if (it->second.ambiguous) {
                return std::nullopt;
            }
            m_lookupHits.fetch_add(1, std::memory_order_relaxed);
            return it->second.dds;
        }

        return std::nullopt;
    }

    void LoadPathCache::Clear()
    {
        std::scoped_lock lk(m_mutex);
        m_fullMap.clear();
        m_fullFifo.clear();
        m_prefixMap.clear();
        m_prefixFifo.clear();
    }
}
