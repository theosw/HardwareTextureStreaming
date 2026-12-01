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
        std::atomic<std::uint32_t> g_loggedStreamOpenSamples{ 0 };
        std::atomic<std::uint64_t> g_unnamedDdsStreamCount{ 0 };
        std::atomic<std::uint64_t> g_asyncDdsCreateCount{ 0 };

        // Direct Stream* -> normalized DDS path table populated by GlobalLocations/GlobalPaths::DoCreateStream.
        // Captures exact filenames for loose files AND embedNames=false BSAs without disk BSA indexing.
        std::shared_mutex g_openedStreamMutex;
        std::unordered_map<const void*, std::string> g_openedStreamPaths;

        void RecordOpenedDdsStream(const RE::BSResource::Stream* stream, const char* rawPath, bool overwriteExisting)
        {
            if (!stream || !rawPath) {
                return;
            }
            std::string norm = NormalizeTexturePath(rawPath);
            if (norm.empty()) {
                return;
            }
            std::unique_lock lk(g_openedStreamMutex);
            if (!overwriteExisting && g_openedStreamPaths.find(stream) != g_openedStreamPaths.end()) {
                return;
            }
            if (g_openedStreamPaths.size() >= 4096u) {
                g_openedStreamPaths.clear();
            }
            g_openedStreamPaths[stream] = std::move(norm);
        }

        void EraseOpenedDdsStream(const RE::BSResource::Stream* stream)
        {
            if (!stream) {
                return;
            }
            std::unique_lock lk(g_openedStreamMutex);
            g_openedStreamPaths.erase(stream);
        }

        std::string TakeOpenedDdsStreamPath(const RE::BSResource::Stream* stream)
        {
            if (!stream) {
                return {};
            }
            std::unique_lock lk(g_openedStreamMutex);
            const auto it = g_openedStreamPaths.find(stream);
            if (it == g_openedStreamPaths.end()) {
                return {};
            }
            std::string path = std::move(it->second);
            g_openedStreamPaths.erase(it);
            return path;
        }

        template <typename FnT>
        bool PatchVTableSlotAtomic(std::uintptr_t vtableAddr, std::size_t index, FnT replacement, std::atomic<FnT>& outOriginal)
        {
            if (!vtableAddr) {
                return false;
            }
            auto** vtable = reinterpret_cast<void**>(vtableAddr);
            DWORD oldProtect = 0;
            if (!::VirtualProtect(&vtable[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect)) {
                return false;
            }
            // Publish the original pointer BEFORE swapping the slot so concurrent callers entering
            // the hook immediately after the swap always observe a valid original function pointer.
            outOriginal.store(reinterpret_cast<FnT>(vtable[index]), std::memory_order_release);
            ::InterlockedExchangePointer(&vtable[index], reinterpret_cast<void*>(replacement));
            ::VirtualProtect(&vtable[index], sizeof(void*), oldProtect, &oldProtect);
            return true;
        }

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

        using DoCreateStreamFn = RE::BSResource::ErrorCode (*)(
            RE::BSResource::Location*,
            const char*,
            RE::BSTSmartPointer<RE::BSResource::Stream>&,
            RE::BSResource::Location*&,
            bool);

        using DoCreateAsyncStreamFn = RE::BSResource::ErrorCode (*)(
            RE::BSResource::Location*,
            const char*,
            RE::BSTSmartPointer<RE::BSResource::AsyncStream>&,
            RE::BSResource::Location*&,
            bool);

        std::atomic<DoReadFn> g_origLooseDoRead{ nullptr };
        std::atomic<DoReadFn> g_origArchiveDoRead{ nullptr };
        std::atomic<DoReadFn> g_origCompressedArchiveDoRead{ nullptr };
        std::atomic<DoCreateStreamFn> g_origGlobalDoCreateStream{ nullptr };
        std::atomic<DoCreateStreamFn> g_origGlobalPathsDoCreateStream{ nullptr };
        std::atomic<DoCreateAsyncStreamFn> g_origGlobalDoCreateAsyncStream{ nullptr };
        std::atomic<DoCreateAsyncStreamFn> g_origLooseLocDoCreateAsyncStream{ nullptr };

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

        bool IsPlausibleUserAddr(std::uintptr_t addr) noexcept
        {
            return addr >= 0x0000000000010000ULL &&
                   addr <= 0x00007FFFFFFFFFFFULL;
        }

        bool IsPlausibleUserPtr(std::uintptr_t addr) noexcept
        {
            return IsPlausibleUserAddr(addr) && (addr & 0x7ULL) == 0ULL;
        }

        // M9: Verify memory is committed and readable (and NOT PAGE_GUARD / PAGE_NOACCESS)
        // via VirtualQuery before dereferencing speculative candidate pointers so we can never
        // consume another thread's stack guard page. Runs only once per unique archive (cached).
        bool IsReadableMemory(std::uintptr_t addr, std::size_t byteCount, bool require8ByteAlign = true) noexcept
        {
            const bool plausible = require8ByteAlign ? IsPlausibleUserPtr(addr) : IsPlausibleUserAddr(addr);
            if (!plausible || byteCount == 0u || addr > (UINTPTR_MAX - byteCount)) {
                return false;
            }
            MEMORY_BASIC_INFORMATION mbi{};
            if (::VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) != sizeof(mbi)) {
                return false;
            }
            if (mbi.State != MEM_COMMIT) {
                return false;
            }
            if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
                return false;
            }
            const DWORD baseProt = mbi.Protect & 0xFFu;
            const bool readable =
                baseProt == PAGE_READONLY ||
                baseProt == PAGE_READWRITE ||
                baseProt == PAGE_WRITECOPY ||
                baseProt == PAGE_EXECUTE_READ ||
                baseProt == PAGE_EXECUTE_READWRITE ||
                baseProt == PAGE_EXECUTE_WRITECOPY;
            if (!readable) {
                return false;
            }
            const auto regionStart = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
            const auto regionEnd = regionStart + mbi.RegionSize;
            return addr >= regionStart && (addr + byteCount) <= regionEnd;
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

        struct ArchiveVtableSet
        {
            std::uintptr_t archiveVtbl0 = 0;       // RE::Archive (BSFile base at +0x000)
            std::uintptr_t archiveVtbl1 = 0;       // RE::Archive (NiRefObject base at +0x180)
            std::uintptr_t looseStreamVtbl = 0;    // RE::BSResource::LooseFileStream (Stream vtable)
            std::uintptr_t looseBaseVtbl = 0;      // RE::BSResource::LooseFileStream (AE VTABLE[0])
        };

        bool CopyArchiveFileName(
            const std::uint8_t* archiveBase,
            char* outPath,
            std::size_t outPathCap) noexcept
        {
            static_assert(offsetof(RE::BSFile, fileName) == 0x64);
            const auto nameAddr = reinterpret_cast<std::uintptr_t>(archiveBase) + offsetof(RE::BSFile, fileName);
            if (!IsReadableMemory(nameAddr, 260u, /*require8ByteAlign=*/false)) {
                return false;
            }
            const char* rawName = reinterpret_cast<const char*>(nameAddr);
            std::size_t n = 0;
            const std::size_t maxCopy = std::min<std::size_t>(260u, outPathCap - 1u);
            while (n < maxCopy && rawName[n] != '\0') {
                outPath[n] = rawName[n];
                ++n;
            }
            outPath[n] = '\0';
            return n > 0u;
        }

        // Checks whether `ptr` itself points to a RE::Archive (at +0x000, +0x180 NiRefObject,
        // or +0x190 BSArchive) or a RE::BSResource::LooseFileStream (Stream or LooseFileStreamBase).
        int MatchSingleArchiveObject(
            std::uintptr_t addr,
            const ArchiveVtableSet& vtbls,
            char* outPath,
            std::size_t outPathCap,
            const RE::BSResource::Stream*& outLooseStream) noexcept
        {
            if (!IsReadableMemory(addr, 0x40u)) {
                return 0;
            }
            const auto* ptr = reinterpret_cast<const std::uint8_t*>(addr);
            std::uintptr_t firstQword = 0;
            std::memcpy(&firstQword, ptr, sizeof(firstQword));

            // Case 1: direct RE::Archive* (BSFile vtable at +0x000)
            if (vtbls.archiveVtbl0 != 0u && firstQword == vtbls.archiveVtbl0) {
                return CopyArchiveFileName(ptr, outPath, outPathCap) ? 1 : 0;
            }

            // Case 2: RE::Archive* interior NiRefObject base (VTABLE[1] at +0x180)
            if (vtbls.archiveVtbl1 != 0u && firstQword == vtbls.archiveVtbl1 && addr > 0x180u) {
                const auto baseAddr = addr - 0x180u;
                if (IsReadableMemory(baseAddr, sizeof(std::uintptr_t))) {
                    std::uintptr_t baseVtbl = 0;
                    std::memcpy(&baseVtbl, reinterpret_cast<const void*>(baseAddr), sizeof(baseVtbl));
                    if (baseVtbl == vtbls.archiveVtbl0) {
                        return CopyArchiveFileName(reinterpret_cast<const std::uint8_t*>(baseAddr), outPath, outPathCap) ? 2 : 0;
                    }
                }
            }

            // Case 3: RE::Archive* interior BSArchive base ("BSA\0" at +0x190)
            std::uint32_t magic = 0;
            std::memcpy(&magic, ptr, sizeof(magic));
            if (magic == 0x00415342u && vtbls.archiveVtbl0 != 0u && addr > 0x190u) {
                const auto baseAddr = addr - 0x190u;
                if (IsReadableMemory(baseAddr, sizeof(std::uintptr_t))) {
                    std::uintptr_t baseVtbl = 0;
                    std::memcpy(&baseVtbl, reinterpret_cast<const void*>(baseAddr), sizeof(baseVtbl));
                    if (baseVtbl == vtbls.archiveVtbl0) {
                        return CopyArchiveFileName(reinterpret_cast<const std::uint8_t*>(baseAddr), outPath, outPathCap) ? 3 : 0;
                    }
                }
            }

            // Case 4: RE::BSResource::LooseFileStream* (Stream subobject directly)
            if (vtbls.looseStreamVtbl != 0u && firstQword == vtbls.looseStreamVtbl) {
                outLooseStream = reinterpret_cast<const RE::BSResource::Stream*>(addr);
                return 4;
            }

            // Case 5: RE::BSResource::LooseFileStream* via AE LooseFileStreamBase (VTABLE[0]);
            // locate the Stream subobject vtable within +0x08..+0x38.
            if (vtbls.looseBaseVtbl != 0u && firstQword == vtbls.looseBaseVtbl && vtbls.looseStreamVtbl != 0u) {
                for (std::size_t off = 0x08u; off <= 0x38u; off += 0x08u) {
                    std::uintptr_t subVtbl = 0;
                    std::memcpy(&subVtbl, ptr + off, sizeof(subVtbl));
                    if (subVtbl == vtbls.looseStreamVtbl) {
                        outLooseStream = reinterpret_cast<const RE::BSResource::Stream*>(addr + off);
                        return 5;
                    }
                }
            }

            return 0;
        }

        // SEH-protected POD helper to resolve RE::Archive* or LooseFileStream* from ArchiveStream::source.
        // Live AE 1.6.1170 diagnostics showed ArchiveStream::source is a small struct where qword[1]
        // (+0x08) holds the underlying archive/stream pointer (whose low 32 bits form DoGetKey()'s high half).
        int TryExtractArchivePathFromSource(
            const void* source,
            const ArchiveVtableSet& vtbls,
            char* outPath,
            std::size_t outPathCap,
            const RE::BSResource::Stream*& outLooseStream) noexcept
        {
            outLooseStream = nullptr;
            if (!source || !outPath || outPathCap == 0u) {
                return 0;
            }
            outPath[0] = '\0';

            const auto sourceAddr = reinterpret_cast<std::uintptr_t>(source);
            if (!IsReadableMemory(sourceAddr, sizeof(std::uintptr_t) * 8u)) {
                return 0;
            }

            __try {
                // Direct check on source itself.
                if (const int c = MatchSingleArchiveObject(
                        sourceAddr, vtbls, outPath, outPathCap, outLooseStream);
                    c > 0) {
                    return c;
                }

                // Scan qwords[0..7] of source (prioritizing qword[1] where the live archive handle resides).
                const auto* qwords = static_cast<const std::uintptr_t*>(source);
                constexpr std::array<std::size_t, 8> kOrder{ 1u, 0u, 2u, 3u, 4u, 5u, 6u, 7u };
                for (const std::size_t idx : kOrder) {
                    const std::uintptr_t cand = qwords[idx];
                    if (!IsReadableMemory(cand, 0x40u)) {
                        continue;
                    }
                    if (const int c = MatchSingleArchiveObject(cand, vtbls, outPath, outPathCap, outLooseStream); c > 0) {
                        return 10 + c;
                    }
                }

                // One more level of indirection through source[1] (in case source[1] wraps Archive*/Stream*).
                const std::uintptr_t s1 = qwords[1];
                if (IsReadableMemory(s1, sizeof(std::uintptr_t) * 8u)) {
                    const auto* s1q = reinterpret_cast<const std::uintptr_t*>(s1);
                    for (std::size_t i = 0; i < 8u; ++i) {
                        const std::uintptr_t cand = s1q[i];
                        if (!IsReadableMemory(cand, 0x40u)) {
                            continue;
                        }
                        if (const int c = MatchSingleArchiveObject(cand, vtbls, outPath, outPathCap, outLooseStream); c > 0) {
                            return 20 + c;
                        }
                    }
                }
                return 0;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                outPath[0] = '\0';
                outLooseStream = nullptr;
                return 0;
            }
        }

        // SEH-protected diagnostic snapshot if source layout ever fails to match.
        void TryReadDiagQwords(const void* ptr, std::array<std::uint64_t, 8>& out) noexcept
        {
            out.fill(0u);
            if (!ptr || !IsReadableMemory(reinterpret_cast<std::uintptr_t>(ptr), sizeof(out))) {
                return;
            }
            __try {
                std::memcpy(out.data(), ptr, sizeof(out));
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                out.fill(0u);
            }
        }

        // Scans a small region for a printable ".bsa" substring for one-time layout diagnostics.
        void TryScanBsaAsciiHint(const void* ptr, char* outHint, std::size_t outCap) noexcept
        {
            if (!outHint || outCap == 0u) {
                return;
            }
            outHint[0] = '\0';
            if (!ptr || !IsReadableMemory(reinterpret_cast<std::uintptr_t>(ptr), 0x180u)) {
                return;
            }
            __try {
                const auto* bytes = static_cast<const char*>(ptr);
                for (std::size_t i = 0; i + 4u < 0x180u; ++i) {
                    if (bytes[i] == '.' &&
                        std::tolower(static_cast<unsigned char>(bytes[i + 1])) == 'b' &&
                        std::tolower(static_cast<unsigned char>(bytes[i + 2])) == 's' &&
                        std::tolower(static_cast<unsigned char>(bytes[i + 3])) == 'a') {
                        std::size_t start = i;
                        while (start > 0u && (i - start) < 120u &&
                               static_cast<unsigned char>(bytes[start - 1]) >= 0x20u &&
                               static_cast<unsigned char>(bytes[start - 1]) < 0x7Fu) {
                            --start;
                        }
                        const std::size_t len = std::min<std::size_t>((i + 4u) - start, outCap - 1u);
                        std::memcpy(outHint, bytes + start, len);
                        outHint[len] = '\0';
                        return;
                    }
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                outHint[0] = '\0';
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
                static const ArchiveVtableSet s_vtbls = []() {
                    ArchiveVtableSet v{};
                    v.archiveVtbl0 = RE::Archive::VTABLE[0].address();
                    v.archiveVtbl1 = RE::Archive::VTABLE[1].address();
                    v.looseStreamVtbl = REL::Module::IsAE()
                        ? RE::BSResource::LooseFileStream::VTABLE[1].address()
                        : RE::BSResource::LooseFileStream::VTABLE[0].address();
                    v.looseBaseVtbl = REL::Module::IsAE()
                        ? RE::BSResource::LooseFileStream::VTABLE[0].address()
                        : 0u;
                    return v;
                }();

                char pathBuf[261]{};
                const RE::BSResource::Stream* looseBsaStream = nullptr;
                const int matchCase = TryExtractArchivePathFromSource(
                    source, s_vtbls, pathBuf, sizeof(pathBuf), looseBsaStream);

                CachedBsaEntry entry{};
                if (matchCase > 0) {
                    if (looseBsaStream) {
                        RE::BSFixedString bsaName;
                        if (looseBsaStream->DoGetName(bsaName) && !bsaName.empty()) {
                            entry.bsaPath.assign(bsaName.c_str(), bsaName.size());
                        }
                    } else if (pathBuf[0] != '\0') {
                        entry.bsaPath = pathBuf;
                    }
                }

                if (!entry.bsaPath.empty()) {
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
                        std::array<std::uint64_t, 8> srcq{}, s1q{};
                        TryReadDiagQwords(source, srcq);
                        const void* s1Ptr = IsPlausibleUserPtr(srcq[1])
                            ? reinterpret_cast<const void*>(srcq[1])
                            : nullptr;
                        TryReadDiagQwords(s1Ptr, s1q);
                        char hint[160]{};
                        TryScanBsaAsciiHint(s1Ptr, hint, sizeof(hint));
                        logger::warn(
                            "[BSResourceHooks] Unrecognized {} source={:p} s1={:p} startOffset={} key={:#x} | vtbls(arch0={:#x},arch1={:#x},looseS={:#x},looseB={:#x}) | s1=[{:#x},{:#x},{:#x},{:#x},{:#x},{:#x},{:#x},{:#x}] hint='{}'",
                            sourceKind,
                            source,
                            s1Ptr,
                            startOffset,
                            self->DoGetKey(),
                            s_vtbls.archiveVtbl0,
                            s_vtbls.archiveVtbl1,
                            s_vtbls.looseStreamVtbl,
                            s_vtbls.looseBaseVtbl,
                            s1q[0], s1q[1], s1q[2], s1q[3], s1q[4], s1q[5], s1q[6], s1q[7],
                            hint);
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
                    // Prefer the stream's own authoritative name when available (and drain any cached open entry).
                    RE::BSFixedString name;
                    if (self->DoGetName(name) && !name.empty()) {
                        EraseOpenedDdsStream(self);
                        std::string s(name.c_str(), name.size());
                        if (sampleCounter.load(std::memory_order_relaxed) < 4u) {
                            const auto idx = sampleCounter.fetch_add(1, std::memory_order_relaxed);
                            if (idx < 4u) {
                                logger::info("[BSResourceHooks] Captured {} DDS sample: '{}'", sourceKind, s);
                            }
                        }
                        return s;
                    }

                    // Fast path for embedNames=false BSAs: exact asset path captured at DoCreateStream.
                    if (std::string opened = TakeOpenedDdsStreamPath(self); !opened.empty()) {
                        if (sampleCounter.load(std::memory_order_relaxed) < 4u) {
                            const auto idx = sampleCounter.fetch_add(1, std::memory_order_relaxed);
                            if (idx < 4u) {
                                logger::info("[BSResourceHooks] Captured {} DDS (via DoCreateStream): '{}'", sourceKind, opened);
                            }
                        }
                        return opened;
                    }

                    // Fallback for embedNames=false BSAs opened outside GlobalLocations/GlobalPaths.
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
            const auto orig = g_origLooseDoRead.load(std::memory_order_acquire);
            const auto err = orig(self, a_buffer, a_toRead, a_read);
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
            const auto orig = g_origArchiveDoRead.load(std::memory_order_acquire);
            const auto err = orig(self, a_buffer, a_toRead, a_read);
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
            const auto orig = g_origCompressedArchiveDoRead.load(std::memory_order_acquire);
            const auto err = orig(self, a_buffer, a_toRead, a_read);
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

        RE::BSResource::ErrorCode hk_GlobalDoCreateStream(
            RE::BSResource::Location* self,
            const char* a_path,
            RE::BSTSmartPointer<RE::BSResource::Stream>& a_stream,
            RE::BSResource::Location*& a_location,
            bool a_readOnly)
        {
            const auto orig = g_origGlobalDoCreateStream.load(std::memory_order_acquire);
            const auto err = orig(self, a_path, a_stream, a_location, a_readOnly);
            if (err == RE::BSResource::ErrorCode::kNone && a_stream) {
                if (!t_inInternalDdsRead && EndsWithDdsIgnoreCase(a_path)) {
                    RecordOpenedDdsStream(a_stream.get(), a_path, /*overwriteExisting=*/true);
                    if (g_loggedStreamOpenSamples.load(std::memory_order_relaxed) < 4u) {
                        const auto idx = g_loggedStreamOpenSamples.fetch_add(1, std::memory_order_relaxed);
                        if (idx < 4u) {
                            logger::info("[BSResourceHooks] Opened DDS stream (GlobalLocations): '{}'", a_path);
                        }
                    }
                } else {
                    // Evict any stale mapping if a recycled Stream* address opens a non-DDS or internal stream.
                    EraseOpenedDdsStream(a_stream.get());
                }
            }
            return err;
        }

        RE::BSResource::ErrorCode hk_GlobalPathsDoCreateStream(
            RE::BSResource::Location* self,
            const char* a_path,
            RE::BSTSmartPointer<RE::BSResource::Stream>& a_stream,
            RE::BSResource::Location*& a_location,
            bool a_readOnly)
        {
            const auto orig = g_origGlobalPathsDoCreateStream.load(std::memory_order_acquire);
            const auto err = orig(self, a_path, a_stream, a_location, a_readOnly);
            if (err == RE::BSResource::ErrorCode::kNone && a_stream) {
                if (!t_inInternalDdsRead && EndsWithDdsIgnoreCase(a_path)) {
                    // Preserve any more-specific inner path already recorded by GlobalLocations.
                    RecordOpenedDdsStream(a_stream.get(), a_path, /*overwriteExisting=*/false);
                } else {
                    EraseOpenedDdsStream(a_stream.get());
                }
            }
            return err;
        }

        RE::BSResource::ErrorCode hk_GlobalDoCreateAsyncStream(
            RE::BSResource::Location* self,
            const char* a_path,
            RE::BSTSmartPointer<RE::BSResource::AsyncStream>& a_out,
            RE::BSResource::Location*& a_location,
            bool a_readOnly)
        {
            const auto orig = g_origGlobalDoCreateAsyncStream.load(std::memory_order_acquire);
            const auto err = orig(self, a_path, a_out, a_location, a_readOnly);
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
            const auto orig = g_origLooseLocDoCreateAsyncStream.load(std::memory_order_acquire);
            const auto err = orig(self, a_path, a_out, a_location, a_readOnly);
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

        constexpr std::size_t kDoCreateStreamVFuncIndex = 0x03;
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
            PatchVTableSlotAtomic(vtbl.address(), kDoReadVFuncIndex, &hk_LooseDoRead, g_origLooseDoRead);
        }
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::BSResource::ArchiveStream::VTABLE[0] };
            PatchVTableSlotAtomic(vtbl.address(), kDoReadVFuncIndex, &hk_ArchiveDoRead, g_origArchiveDoRead);
        }
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::BSResource::CompressedArchiveStream::VTABLE[0] };
            PatchVTableSlotAtomic(vtbl.address(), kDoReadVFuncIndex, &hk_CompressedArchiveDoRead, g_origCompressedArchiveDoRead);
        }
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::BSResource::GlobalLocations::VTABLE[0] };
            PatchVTableSlotAtomic(vtbl.address(), kDoCreateStreamVFuncIndex, &hk_GlobalDoCreateStream, g_origGlobalDoCreateStream);
            PatchVTableSlotAtomic(vtbl.address(), kDoCreateAsyncStreamVFuncIndex, &hk_GlobalDoCreateAsyncStream, g_origGlobalDoCreateAsyncStream);
        }
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::BSResource::GlobalPaths::VTABLE[0] };
            PatchVTableSlotAtomic(vtbl.address(), kDoCreateStreamVFuncIndex, &hk_GlobalPathsDoCreateStream, g_origGlobalPathsDoCreateStream);
        }
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::BSResource::LooseFileLocation::VTABLE[0] };
            PatchVTableSlotAtomic(vtbl.address(), kDoCreateAsyncStreamVFuncIndex, &hk_LooseLocDoCreateAsyncStream, g_origLooseLocDoCreateAsyncStream);
        }

        g_hooksInstalled = true;
        logger::info(
            "[BSResourceHooks] Hooked GlobalLocations/GlobalPaths::DoCreateStream + DoRead[{}] (with BsaOffsetIndex fallback) + DoCreateAsyncStream",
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
