#include "skse/BSResourceHooks.h"

#include "core/BsaIndex.h"
#include "core/Config.h"
#include "core/DDSParser.h"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <memory>
#include <shared_mutex>
#include <string>
#include <unordered_map>

namespace stt::skse
{
    namespace
    {
        thread_local bool t_inInternalDdsRead = false;
        LoadPathCache g_loadPathCache;
        bool g_hooksInstalled = false;

        std::atomic<std::uint32_t> g_loggedLooseSamples{ 0 };
        std::atomic<std::uint32_t> g_loggedArchiveSamples{ 0 };
        std::atomic<std::uint32_t> g_loggedCompressedSamples{ 0 };
        std::atomic<std::uint32_t> g_loggedBsaIndexSamples{ 0 };
        std::atomic<std::uint32_t> g_loggedBsaIndexedArchives{ 0 };
        std::atomic<std::uint32_t> g_loggedBsaMissSamples{ 0 };
        std::atomic<std::uint32_t> g_loggedBsaLayoutDiag{ 0 };
        std::atomic<std::uint32_t> g_loggedAsyncSamples{ 0 };
        std::atomic<std::uint64_t> g_unnamedDdsStreamCount{ 0 };
        std::atomic<std::uint64_t> g_asyncDdsCreateCount{ 0 };

        struct CachedBsaEntry
        {
            std::string bsaPath;
            std::shared_ptr<const BsaOffsetIndex> index; // null if extraction/parse failed
        };

        std::shared_mutex g_bsaCacheMutex;
        std::unordered_map<const void*, CachedBsaEntry> g_bsaIndexCache;

        using DoReadFn = RE::BSResource::ErrorCode (*)(
            const RE::BSResource::Stream*,
            void*,
            std::uint64_t,
            std::uint64_t&);

        using DoCreateAsyncStreamFn = RE::BSResource::ErrorCode (*)(
            RE::BSResource::Location*,
            const char*,
            RE::BSTSmartPointer<RE::BSResource::AsyncStream>&,
            RE::BSResource::Location*&,
            bool);

        DoReadFn g_origLooseDoRead = nullptr;
        DoReadFn g_origArchiveDoRead = nullptr;
        DoReadFn g_origCompressedArchiveDoRead = nullptr;
        DoCreateAsyncStreamFn g_origGlobalDoCreateAsyncStream = nullptr;
        DoCreateAsyncStreamFn g_origLooseLocDoCreateAsyncStream = nullptr;

        bool EndsWithDdsIgnoreCase(const char* path) noexcept
        {
            if (!path) {
                return false;
            }
            const std::size_t len = std::strlen(path);
            if (len < 4u) {
                return false;
            }
            return path[len - 4] == '.' &&
                   std::tolower(static_cast<unsigned char>(path[len - 3])) == 'd' &&
                   std::tolower(static_cast<unsigned char>(path[len - 2])) == 'd' &&
                   std::tolower(static_cast<unsigned char>(path[len - 1])) == 's';
        }

        bool IsPlausibleUserPtr(std::uintptr_t addr) noexcept
        {
            return addr >= 0x0000000000010000ULL &&
                   addr <= 0x00007FFFFFFFFFFFULL &&
                   (addr & 0x7ULL) == 0ULL;
        }

        // SEH-protected POD helper (no C++ unwinding objects) to safely read ArchiveStream::source
        // and ArchiveStream::startOffset across AE (sizeof(Stream)==0x18) and SE (0x10).
        bool TryReadArchiveStreamFields(
            const void* streamPtr,
            bool isAE,
            const void*& outSource,
            std::uint32_t& outStartOffset) noexcept
        {
            outSource = nullptr;
            outStartOffset = 0u;
            if (!streamPtr) {
                return false;
            }
            const std::size_t sourceOff = isAE ? 0x18u : 0x10u;
            const std::size_t startOff = isAE ? 0x20u : 0x18u;
            __try {
                const auto* base = static_cast<const std::uint8_t*>(streamPtr);
                std::uintptr_t srcAddr = 0;
                std::memcpy(&srcAddr, base + sourceOff, sizeof(srcAddr));
                std::memcpy(&outStartOffset, base + startOff, sizeof(outStartOffset));
                if (!IsPlausibleUserPtr(srcAddr)) {
                    return false;
                }
                outSource = reinterpret_cast<const void*>(srcAddr);
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                outSource = nullptr;
                outStartOffset = 0u;
                return false;
            }
        }

        // SEH-protected POD helper to resolve RE::Archive* from ArchiveStream::source and
        // copy RE::BSFile::fileName (offset 0x64, max 260 bytes).
        // Returns matchCase: 1 = direct RE::Archive*, 2 = interior RE::BSArchive* (-0x190),
        // 3 = wrapper struct containing RE::Archive* in qwords[0..7], 0 = not found.
        int TryExtractArchivePathFromSource(
            const void* source,
            std::uintptr_t archiveVtbl0,
            char* outPath,
            std::size_t outPathCap) noexcept
        {
            if (!source || !outPath || outPathCap == 0u) {
                return 0;
            }
            outPath[0] = '\0';

            __try {
                const std::uint8_t* archiveBase = nullptr;
                int matchCase = 0;

                std::uintptr_t firstQword = 0;
                std::memcpy(&firstQword, source, sizeof(firstQword));

                if (archiveVtbl0 != 0u && firstQword == archiveVtbl0) {
                    archiveBase = static_cast<const std::uint8_t*>(source);
                    matchCase = 1;
                } else {
                    std::uint32_t magic = 0;
                    std::memcpy(&magic, source, sizeof(magic));
                    if (magic == 0x00415342u && archiveVtbl0 != 0u) { // "BSA\0" -> interior BSArchive* at +0x190
                        const auto candAddr = reinterpret_cast<std::uintptr_t>(source) - 0x190u;
                        if (IsPlausibleUserPtr(candAddr)) {
                            std::uintptr_t candVtbl = 0;
                            std::memcpy(&candVtbl, reinterpret_cast<const void*>(candAddr), sizeof(candVtbl));
                            if (candVtbl == archiveVtbl0) {
                                archiveBase = reinterpret_cast<const std::uint8_t*>(candAddr);
                                matchCase = 2;
                            }
                        }
                    }

                    if (!archiveBase && archiveVtbl0 != 0u) {
                        const auto* qwords = static_cast<const std::uintptr_t*>(source);
                        for (std::size_t i = 0; i < 8u; ++i) {
                            const std::uintptr_t cand = qwords[i];
                            if (!IsPlausibleUserPtr(cand)) {
                                continue;
                            }
                            std::uintptr_t candVtbl = 0;
                            std::memcpy(&candVtbl, reinterpret_cast<const void*>(cand), sizeof(candVtbl));
                            if (candVtbl == archiveVtbl0) {
                                archiveBase = reinterpret_cast<const std::uint8_t*>(cand);
                                matchCase = 3;
                                break;
                            }
                        }
                    }
                }

                if (!archiveBase) {
                    return 0;
                }

                // RE::Archive inherits RE::BSFile at offset 0x000; BSFile::fileName is at offset 0x64 (260 bytes).
                static_assert(offsetof(RE::BSFile, fileName) == 0x64);
                const char* rawName = reinterpret_cast<const char*>(archiveBase + offsetof(RE::BSFile, fileName));
                std::size_t n = 0;
                const std::size_t maxCopy = std::min<std::size_t>(260u, outPathCap - 1u);
                while (n < maxCopy && rawName[n] != '\0') {
                    outPath[n] = rawName[n];
                    ++n;
                }
                outPath[n] = '\0';
                return (n > 0u) ? matchCase : 0;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                outPath[0] = '\0';
                return 0;
            }
        }

        // SEH-protected diagnostic snapshot if source layout ever fails to match.
        void TryReadDiagQwords(const void* ptr, std::array<std::uint64_t, 8>& out) noexcept
        {
            out.fill(0u);
            if (!ptr) {
                return;
            }
            __try {
                std::memcpy(out.data(), ptr, sizeof(out));
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                out.fill(0u);
            }
        }

        std::string ResolvePathFromArchiveStream(
            const RE::BSResource::Stream* self,
            const char* sourceKind)
        {
            const void* source = nullptr;
            std::uint32_t startOffset = 0u;
            if (!TryReadArchiveStreamFields(self, REL::Module::IsAE(), source, startOffset) || !source) {
                return {};
            }

            std::shared_ptr<const BsaOffsetIndex> index;
            std::string bsaPath;
            bool cacheHit = false;
            {
                std::shared_lock lk(g_bsaCacheMutex);
                if (const auto it = g_bsaIndexCache.find(source); it != g_bsaIndexCache.end()) {
                    index = it->second.index;
                    bsaPath = it->second.bsaPath;
                    cacheHit = true;
                }
            }

            if (!cacheHit) {
                static const std::uintptr_t s_archiveVtbl0 = RE::Archive::VTABLE[0].address();
                char pathBuf[261]{};
                const int matchCase = TryExtractArchivePathFromSource(source, s_archiveVtbl0, pathBuf, sizeof(pathBuf));

                CachedBsaEntry entry{};
                if (matchCase > 0 && pathBuf[0] != '\0') {
                    entry.bsaPath = pathBuf;
                    const auto t0 = std::chrono::steady_clock::now();
                    auto parsed = std::make_shared<BsaOffsetIndex>();
                    if (BsaOffsetIndex::ParseFromFile(entry.bsaPath, *parsed)) {
                        const double ms = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - t0).count();
                        entry.index = parsed;
                        if (g_loggedBsaIndexedArchives.load(std::memory_order_relaxed) < 8u) {
                            const auto idx = g_loggedBsaIndexedArchives.fetch_add(1, std::memory_order_relaxed);
                            if (idx < 8u) {
                                logger::info(
                                    "[BSResourceHooks] Indexed BSA '{}' ({} DDS entries, case={}, {:.2f} ms)",
                                    entry.bsaPath,
                                    parsed->EntryCount(),
                                    matchCase,
                                    ms);
                            }
                        }
                    } else if (g_loggedBsaLayoutDiag.load(std::memory_order_relaxed) < 4u) {
                        const auto idx = g_loggedBsaLayoutDiag.fetch_add(1, std::memory_order_relaxed);
                        if (idx < 4u) {
                            logger::warn(
                                "[BSResourceHooks] Failed to parse BSA header for '{}' (case={})",
                                entry.bsaPath,
                                matchCase);
                        }
                    }
                } else if (g_loggedBsaLayoutDiag.load(std::memory_order_relaxed) < 2u) {
                    const auto idx = g_loggedBsaLayoutDiag.fetch_add(1, std::memory_order_relaxed);
                    if (idx < 2u) {
                        std::array<std::uint64_t, 8> sq{}, srcq{};
                        TryReadDiagQwords(self, sq);
                        TryReadDiagQwords(source, srcq);
                        logger::warn(
                            "[BSResourceHooks] Unrecognized {} source={:p} startOffset={} key={:#x} archiveVtbl0={:#x} | stream=[{:#x},{:#x},{:#x},{:#x},{:#x},{:#x}] source=[{:#x},{:#x},{:#x},{:#x}]",
                            sourceKind,
                            source,
                            startOffset,
                            self->DoGetKey(),
                            s_archiveVtbl0,
                            sq[0], sq[1], sq[2], sq[3], sq[4], sq[5],
                            srcq[0], srcq[1], srcq[2], srcq[3]);
                    }
                }

                index = entry.index;
                bsaPath = entry.bsaPath;
                std::unique_lock lk(g_bsaCacheMutex);
                g_bsaIndexCache.try_emplace(source, std::move(entry));
            }

            if (!index) {
                return {};
            }

            std::string resolved = index->LookupByStartOffset(startOffset);
            if (!resolved.empty()) {
                if (g_loggedBsaIndexSamples.load(std::memory_order_relaxed) < 6u) {
                    const auto idx = g_loggedBsaIndexSamples.fetch_add(1, std::memory_order_relaxed);
                    if (idx < 6u) {
                        logger::info(
                            "[BSResourceHooks] Captured {} DDS (via BsaIndex '{}'): '{}'",
                            sourceKind,
                            bsaPath,
                            resolved);
                    }
                }
                return resolved;
            }

            if (g_loggedBsaMissSamples.load(std::memory_order_relaxed) < 4u) {
                const auto idx = g_loggedBsaMissSamples.fetch_add(1, std::memory_order_relaxed);
                if (idx < 4u) {
                    logger::warn(
                        "[BSResourceHooks] BsaIndex offset miss in '{}' ({}): startOffset={} key={:#x} entries={}",
                        bsaPath,
                        sourceKind,
                        startOffset,
                        self->DoGetKey(),
                        index->EntryCount());
                }
            }
            return {};
        }

        void HandleObservedRead(
            const RE::BSResource::Stream* self,
            const char* sourceKind,
            bool isArchiveStream,
            std::atomic<std::uint32_t>& sampleCounter,
            void* buffer,
            std::uint64_t bytesRead)
        {
            if (t_inInternalDdsRead || !self || !buffer || bytesRead < 4u) {
                return;
            }
            g_loadPathCache.ObserveStreamRead(
                self,
                buffer,
                static_cast<std::size_t>(bytesRead),
                [self, sourceKind, isArchiveStream, &sampleCounter]() -> std::string {
                    RE::BSFixedString name;
                    if (self->DoGetName(name) && !name.empty()) {
                        std::string s(name.c_str(), name.size());
                        if (sampleCounter.load(std::memory_order_relaxed) < 4u) {
                            const auto idx = sampleCounter.fetch_add(1, std::memory_order_relaxed);
                            if (idx < 4u) {
                                logger::info("[BSResourceHooks] Captured {} DDS sample: '{}'", sourceKind, s);
                            }
                        }
                        return s;
                    }

                    // Fallback for embedNames=false BSAs (vanilla Skyrim - Textures*.bsa and ~98% of mod BSAs)
                    // where ArchiveStream::DoGetName returns empty.
                    if (isArchiveStream) {
                        std::string resolved = ResolvePathFromArchiveStream(self, sourceKind);
                        if (!resolved.empty()) {
                            return resolved;
                        }
                    }

                    g_unnamedDdsStreamCount.fetch_add(1, std::memory_order_relaxed);
                    return {};
                });
        }

        RE::BSResource::ErrorCode hk_LooseDoRead(
            const RE::BSResource::Stream* self,
            void* a_buffer,
            std::uint64_t a_toRead,
            std::uint64_t& a_read)
        {
            const auto err = g_origLooseDoRead(self, a_buffer, a_toRead, a_read);
            if (err == RE::BSResource::ErrorCode::kNone) {
                HandleObservedRead(self, "LooseFile", false, g_loggedLooseSamples, a_buffer, a_read);
            }
            return err;
        }

        RE::BSResource::ErrorCode hk_ArchiveDoRead(
            const RE::BSResource::Stream* self,
            void* a_buffer,
            std::uint64_t a_toRead,
            std::uint64_t& a_read)
        {
            const auto err = g_origArchiveDoRead(self, a_buffer, a_toRead, a_read);
            if (err == RE::BSResource::ErrorCode::kNone) {
                HandleObservedRead(self, "Archive", true, g_loggedArchiveSamples, a_buffer, a_read);
            }
            return err;
        }

        RE::BSResource::ErrorCode hk_CompressedArchiveDoRead(
            const RE::BSResource::Stream* self,
            void* a_buffer,
            std::uint64_t a_toRead,
            std::uint64_t& a_read)
        {
            const auto err = g_origCompressedArchiveDoRead(self, a_buffer, a_toRead, a_read);
            if (err == RE::BSResource::ErrorCode::kNone) {
                HandleObservedRead(self, "CompressedArchive", true, g_loggedCompressedSamples, a_buffer, a_read);
            }
            return err;
        }

        void PeekAsyncDdsForCache(const char* rawPath)
        {
            const std::string normPath = NormalizeTexturePath(rawPath);
            if (normPath.empty()) {
                return;
            }

            ScopedInternalDdsRead suppressCapture;
            RE::BSResourceNiBinaryStream stream(normPath);
            if (!stream.good()) {
                return;
            }

            std::array<std::uint8_t, kDDSHeaderMaxBytes + 64u> buf{};
            if (!stream.read(buf.data(), 128u)) {
                return;
            }

            std::uint32_t magic = 0;
            std::memcpy(&magic, buf.data(), sizeof(magic));
            if (magic != 0x20534444u) { // 'DDS '
                return;
            }

            std::uint32_t fourCC = 0;
            std::memcpy(&fourCC, buf.data() + 84, sizeof(fourCC));
            constexpr std::uint32_t kDx10 =
                static_cast<std::uint32_t>('D') |
                (static_cast<std::uint32_t>('X') << 8) |
                (static_cast<std::uint32_t>('1') << 16) |
                (static_cast<std::uint32_t>('0') << 24);

            std::size_t hdrLen = 128u;
            if (fourCC == kDx10) {
                if (!stream.read(buf.data() + 128u, 20u)) {
                    return;
                }
                hdrLen = 148u;
            }

            auto hdr = ParseDDSHeader(std::span<const std::uint8_t>(buf.data(), hdrLen));
            if (!hdr || hdr->isCubemap || hdr->isVolume || hdr->mipCount <= 1u || hdr->mips.empty()) {
                return;
            }

            const auto mip0Peek = static_cast<std::uint32_t>(std::min<std::uint64_t>(64u, hdr->mips[0].byteSize));
            if (mip0Peek < 16u || !stream.read(buf.data() + hdrLen, mip0Peek)) {
                return;
            }

            g_loadPathCache.ObserveStreamRead(
                &stream,
                buf.data(),
                hdrLen + mip0Peek,
                [&normPath]() { return normPath; });
        }

        RE::BSResource::ErrorCode hk_GlobalDoCreateAsyncStream(
            RE::BSResource::Location* self,
            const char* a_path,
            RE::BSTSmartPointer<RE::BSResource::AsyncStream>& a_out,
            RE::BSResource::Location*& a_location,
            bool a_readOnly)
        {
            const auto err = g_origGlobalDoCreateAsyncStream(self, a_path, a_out, a_location, a_readOnly);
            if (err == RE::BSResource::ErrorCode::kNone && !t_inInternalDdsRead && EndsWithDdsIgnoreCase(a_path)) {
                g_asyncDdsCreateCount.fetch_add(1, std::memory_order_relaxed);
                if (g_loggedAsyncSamples.load(std::memory_order_relaxed) < 5u) {
                    const auto idx = g_loggedAsyncSamples.fetch_add(1, std::memory_order_relaxed);
                    if (idx < 5u) {
                        logger::info("[BSResourceHooks] Captured GlobalLocations::DoCreateAsyncStream DDS: '{}'", a_path);
                    }
                }
                PeekAsyncDdsForCache(a_path);
            }
            return err;
        }

        RE::BSResource::ErrorCode hk_LooseLocDoCreateAsyncStream(
            RE::BSResource::Location* self,
            const char* a_path,
            RE::BSTSmartPointer<RE::BSResource::AsyncStream>& a_out,
            RE::BSResource::Location*& a_location,
            bool a_readOnly)
        {
            const auto err = g_origLooseLocDoCreateAsyncStream(self, a_path, a_out, a_location, a_readOnly);
            if (err == RE::BSResource::ErrorCode::kNone && !t_inInternalDdsRead && EndsWithDdsIgnoreCase(a_path)) {
                g_asyncDdsCreateCount.fetch_add(1, std::memory_order_relaxed);
                if (g_loggedAsyncSamples.load(std::memory_order_relaxed) < 5u) {
                    const auto idx = g_loggedAsyncSamples.fetch_add(1, std::memory_order_relaxed);
                    if (idx < 5u) {
                        logger::info("[BSResourceHooks] Captured LooseFileLocation::DoCreateAsyncStream DDS: '{}'", a_path);
                    }
                }
                PeekAsyncDdsForCache(a_path);
            }
            return err;
        }
    }

    ScopedInternalDdsRead::ScopedInternalDdsRead() noexcept
        : m_prev(t_inInternalDdsRead)
    {
        t_inInternalDdsRead = true;
    }

    ScopedInternalDdsRead::~ScopedInternalDdsRead() noexcept
    {
        t_inInternalDdsRead = m_prev;
    }

    void InstallBSResourceReadHooks()
    {
        if (g_hooksInstalled) {
            return;
        }

        constexpr std::size_t kDoCreateAsyncStreamVFuncIndex = 0x04;
        constexpr std::size_t kDoReadVFuncIndex = 0x06;

        // On AE 1.6.x, LooseFileStream inherits a virtual LooseFileStreamBase at VTABLE[0],
        // so the BSResource::Stream vtable (with DoRead at 0x06 and DoGetName at 0x0A) is VTABLE[1].
        // On SE 1.5.97, LooseFileStreamBase has no vtable, so BSResource::Stream is VTABLE[0].
        {
            const auto looseStreamVtblId = REL::Module::IsAE()
                ? RE::BSResource::LooseFileStream::VTABLE[1]
                : RE::BSResource::LooseFileStream::VTABLE[0];
            REL::Relocation<std::uintptr_t> vtbl{ looseStreamVtblId };
            g_origLooseDoRead = reinterpret_cast<DoReadFn>(
                vtbl.write_vfunc(kDoReadVFuncIndex, &hk_LooseDoRead));
        }
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::BSResource::ArchiveStream::VTABLE[0] };
            g_origArchiveDoRead = reinterpret_cast<DoReadFn>(
                vtbl.write_vfunc(kDoReadVFuncIndex, &hk_ArchiveDoRead));
        }
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::BSResource::CompressedArchiveStream::VTABLE[0] };
            g_origCompressedArchiveDoRead = reinterpret_cast<DoReadFn>(
                vtbl.write_vfunc(kDoReadVFuncIndex, &hk_CompressedArchiveDoRead));
        }
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::BSResource::GlobalLocations::VTABLE[0] };
            g_origGlobalDoCreateAsyncStream = reinterpret_cast<DoCreateAsyncStreamFn>(
                vtbl.write_vfunc(kDoCreateAsyncStreamVFuncIndex, &hk_GlobalDoCreateAsyncStream));
        }
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::BSResource::LooseFileLocation::VTABLE[0] };
            g_origLooseLocDoCreateAsyncStream = reinterpret_cast<DoCreateAsyncStreamFn>(
                vtbl.write_vfunc(kDoCreateAsyncStreamVFuncIndex, &hk_LooseLocDoCreateAsyncStream));
        }

        g_hooksInstalled = true;
        logger::info(
            "[BSResourceHooks] Hooked LooseFileStream[{}]/ArchiveStream/CompressedArchiveStream::DoRead (with lazy BsaOffsetIndex) + DoCreateAsyncStream",
            REL::Module::IsAE() ? 1 : 0);
    }

    std::optional<CapturedDds> LookupCapturedDds(
        const D3D11_TEXTURE2D_DESC* desc,
        const D3D11_SUBRESOURCE_DATA* initialData)
    {
        if (!desc || !initialData || !initialData[0].pSysMem) {
            return std::nullopt;
        }
        const auto ml = ComputeMipLayout(desc->Format, desc->Width, desc->Height, 0, 0);
        if (ml.byteSize < 16u) {
            return std::nullopt;
        }
        return g_loadPathCache.Lookup(
            desc->Width,
            desc->Height,
            desc->MipLevels,
            desc->Format,
            initialData[0].pSysMem,
            static_cast<std::size_t>(ml.byteSize));
    }

    void ClearLoadPathCache()
    {
        g_loadPathCache.Clear();
    }

    std::uint64_t GetLoadPathObservedCount() noexcept
    {
        return g_loadPathCache.ObservedCount();
    }

    std::uint64_t GetLoadPathHitCount() noexcept
    {
        return g_loadPathCache.HitCount();
    }

    std::uint64_t GetLoadPathParseFailCount() noexcept
    {
        return g_loadPathCache.ParseFailCount();
    }

    std::uint64_t GetUnnamedDdsStreamCount() noexcept
    {
        return g_unnamedDdsStreamCount.load(std::memory_order_relaxed);
    }

    std::uint64_t GetAsyncDdsCreateCount() noexcept
    {
        return g_asyncDdsCreateCount.load(std::memory_order_relaxed);
    }
}
