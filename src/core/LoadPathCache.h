#pragma once

#include "core/DDSParser.h"

#include <dxgiformat.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace stt
{
    struct CapturedDds
    {
        std::string normalizedPath;
        DDSHeaderInfo header{};
    };

    // Fast 64-bit FNV-1a hash of up to the first 64 bytes of a DDS mip-0 payload.
    [[nodiscard]] std::uint64_t HashMip0Prefix(const void* data, std::size_t byteSize) noexcept;

    // Thread-safe bounded cache correlating DDS files read through BSResource streams
    // with subsequent ID3D11Device::CreateTexture2D calls (even across threads).
    class LoadPathCache
    {
    public:
        static constexpr std::size_t kDefaultMaxEntries = 16384;

        explicit LoadPathCache(std::size_t maxEntries = kDefaultMaxEntries);

        // Associates an open BSResource::Stream pointer with its asset path captured at
        // DoCreateStream time (needed for embedNames=false BSAs where Stream::DoGetName is empty).
        void RegisterStreamPath(const void* streamId, std::string_view rawPath);
        [[nodiscard]] std::string LookupStreamPath(const void* streamId) const;

        // Observes a stream read buffer. Only parses headers and invokes resolvePath when
        // the buffer starts with the 'DDS ' magic (or continues a split header/mip-0 read
        // on the same stream on the same thread).
        void ObserveStreamRead(
            const void* streamId,
            const void* buffer,
            std::size_t bytesRead,
            const std::function<std::string()>& resolvePath);

        // Looks up a captured DDS path & parsed header matching CreateTexture2D's descriptor
        // and mip-0 payload prefix hash. Pure in-memory lookup (zero disk I/O).
        [[nodiscard]] std::optional<CapturedDds> Lookup(
            std::uint32_t width,
            std::uint32_t height,
            std::uint32_t mipCount,
            DXGI_FORMAT format,
            const void* mip0Data,
            std::size_t mip0ByteSize) const;

        void Clear();

        [[nodiscard]] std::uint64_t ObservedCount() const noexcept
        {
            return m_observedDds.load(std::memory_order_relaxed);
        }
        [[nodiscard]] std::uint64_t HitCount() const noexcept
        {
            return m_lookupHits.load(std::memory_order_relaxed);
        }
        [[nodiscard]] std::uint64_t ParseFailCount() const noexcept
        {
            return m_parseFailures.load(std::memory_order_relaxed);
        }

    private:
        struct Fingerprint
        {
            std::uint32_t width = 0;
            std::uint32_t height = 0;
            std::uint32_t mipCount = 0;
            DXGI_FORMAT canonicalFormat = DXGI_FORMAT_UNKNOWN;
            std::uint64_t mip0Hash = 0;

            bool operator==(const Fingerprint&) const noexcept = default;
        };

        struct FingerprintHash
        {
            std::size_t operator()(const Fingerprint& fp) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(fp.mip0Hash);
                h ^= (static_cast<std::size_t>(fp.width) * 0x9e3779b97f4a7c15ULL) + (h << 6) + (h >> 2);
                h ^= (static_cast<std::size_t>(fp.height) * 0xbf58476d1ce4e5b9ULL) + (h << 6) + (h >> 2);
                h ^= (static_cast<std::size_t>(fp.mipCount) << 16) ^ static_cast<std::size_t>(fp.canonicalFormat);
                return h;
            }
        };

        void InsertEntry(const DDSHeaderInfo& header, std::string normalizedPath, std::uint64_t mip0Hash);

        std::size_t m_maxEntries = kDefaultMaxEntries;
        mutable std::mutex m_mutex;
        std::unordered_map<Fingerprint, CapturedDds, FingerprintHash> m_map;
        std::deque<Fingerprint> m_fifo;
        mutable std::mutex m_streamMutex;
        std::unordered_map<const void*, std::string> m_streamPaths;
        std::deque<const void*> m_streamFifo;
        std::atomic<std::uint64_t> m_observedDds{ 0 };
        std::atomic<std::uint64_t> m_parseFailures{ 0 };
        mutable std::atomic<std::uint64_t> m_lookupHits{ 0 };
    };
}
