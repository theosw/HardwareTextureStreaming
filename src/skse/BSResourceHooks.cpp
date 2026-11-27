#include "skse/BSResourceHooks.h"

#include "core/Config.h"
#include "core/DDSParser.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstring>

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
        std::atomic<std::uint32_t> g_loggedFallbackSamples{ 0 };
        std::atomic<std::uint32_t> g_loggedAsyncSamples{ 0 };
        std::atomic<std::uint64_t> g_unnamedDdsStreamCount{ 0 };
        std::atomic<std::uint64_t> g_asyncDdsCreateCount{ 0 };

        using DoReadFn = RE::BSResource::ErrorCode (*)(
            const RE::BSResource::Stream*,
            void*,
            std::uint64_t,
            std::uint64_t&);

        using DoCloneFn = void (*)(
            const RE::BSResource::Stream*,
            RE::BSTSmartPointer<RE::BSResource::Stream>&);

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

        DoReadFn g_origLooseDoRead = nullptr;
        DoReadFn g_origArchiveDoRead = nullptr;
        DoReadFn g_origCompressedArchiveDoRead = nullptr;
        DoCloneFn g_origArchiveDoClone = nullptr;
        DoCloneFn g_origCompressedArchiveDoClone = nullptr;
        DoCreateStreamFn g_origGlobalDoCreateStream = nullptr;
        DoCreateStreamFn g_origGlobalPathsDoCreateStream = nullptr;
        DoCreateStreamFn g_origLocationTreeDoCreateStream = nullptr;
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

        void HandleObservedRead(
            const RE::BSResource::Stream* self,
            const char* sourceKind,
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
                [self, sourceKind, &sampleCounter]() -> std::string {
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

                    // Fallback for embedNames=false BSAs (e.g. vanilla Skyrim - Textures*.bsa and most mod BSAs)
                    // where ArchiveStream::DoGetName returns empty even though DoCreateStream received a_path.
                    std::string mapped = g_loadPathCache.LookupStreamPath(self);
                    if (!mapped.empty()) {
                        if (g_loggedFallbackSamples.load(std::memory_order_relaxed) < 6u) {
                            const auto idx = g_loggedFallbackSamples.fetch_add(1, std::memory_order_relaxed);
                            if (idx < 6u) {
                                logger::info("[BSResourceHooks] Captured {} DDS (via DoCreateStream): '{}'", sourceKind, mapped);
                            }
                        }
                        return mapped;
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
                HandleObservedRead(self, "LooseFile", g_loggedLooseSamples, a_buffer, a_read);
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
                HandleObservedRead(self, "Archive", g_loggedArchiveSamples, a_buffer, a_read);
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
                HandleObservedRead(self, "CompressedArchive", g_loggedCompressedSamples, a_buffer, a_read);
            }
            return err;
        }

        void hk_ArchiveDoClone(
            const RE::BSResource::Stream* self,
            RE::BSTSmartPointer<RE::BSResource::Stream>& a_out)
        {
            g_origArchiveDoClone(self, a_out);
            if (!t_inInternalDdsRead && self && a_out) {
                if (const auto mapped = g_loadPathCache.LookupStreamPath(self); !mapped.empty()) {
                    g_loadPathCache.RegisterStreamPath(a_out.get(), mapped);
                }
            }
        }

        void hk_CompressedArchiveDoClone(
            const RE::BSResource::Stream* self,
            RE::BSTSmartPointer<RE::BSResource::Stream>& a_out)
        {
            g_origCompressedArchiveDoClone(self, a_out);
            if (!t_inInternalDdsRead && self && a_out) {
                if (const auto mapped = g_loadPathCache.LookupStreamPath(self); !mapped.empty()) {
                    g_loadPathCache.RegisterStreamPath(a_out.get(), mapped);
                }
            }
        }

        void RecordCreatedStream(const char* a_path, const RE::BSTSmartPointer<RE::BSResource::Stream>& a_stream)
        {
            if (!t_inInternalDdsRead && a_stream && EndsWithDdsIgnoreCase(a_path)) {
                g_loadPathCache.RegisterStreamPath(a_stream.get(), a_path);
            }
        }

        RE::BSResource::ErrorCode hk_GlobalDoCreateStream(
            RE::BSResource::Location* self,
            const char* a_path,
            RE::BSTSmartPointer<RE::BSResource::Stream>& a_stream,
            RE::BSResource::Location*& a_location,
            bool a_readOnly)
        {
            const auto err = g_origGlobalDoCreateStream(self, a_path, a_stream, a_location, a_readOnly);
            if (err == RE::BSResource::ErrorCode::kNone) {
                RecordCreatedStream(a_path, a_stream);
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
            const auto err = g_origGlobalPathsDoCreateStream(self, a_path, a_stream, a_location, a_readOnly);
            if (err == RE::BSResource::ErrorCode::kNone) {
                RecordCreatedStream(a_path, a_stream);
            }
            return err;
        }

        RE::BSResource::ErrorCode hk_LocationTreeDoCreateStream(
            RE::BSResource::Location* self,
            const char* a_path,
            RE::BSTSmartPointer<RE::BSResource::Stream>& a_stream,
            RE::BSResource::Location*& a_location,
            bool a_readOnly)
        {
            const auto err = g_origLocationTreeDoCreateStream(self, a_path, a_stream, a_location, a_readOnly);
            if (err == RE::BSResource::ErrorCode::kNone) {
                RecordCreatedStream(a_path, a_stream);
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

        constexpr std::size_t kDoCreateStreamVFuncIndex = 0x03;
        constexpr std::size_t kDoCreateAsyncStreamVFuncIndex = 0x04;
        constexpr std::size_t kDoCloneVFuncIndex = 0x05;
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
            g_origArchiveDoClone = reinterpret_cast<DoCloneFn>(
                vtbl.write_vfunc(kDoCloneVFuncIndex, &hk_ArchiveDoClone));
            g_origArchiveDoRead = reinterpret_cast<DoReadFn>(
                vtbl.write_vfunc(kDoReadVFuncIndex, &hk_ArchiveDoRead));
        }
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::BSResource::CompressedArchiveStream::VTABLE[0] };
            g_origCompressedArchiveDoClone = reinterpret_cast<DoCloneFn>(
                vtbl.write_vfunc(kDoCloneVFuncIndex, &hk_CompressedArchiveDoClone));
            g_origCompressedArchiveDoRead = reinterpret_cast<DoReadFn>(
                vtbl.write_vfunc(kDoReadVFuncIndex, &hk_CompressedArchiveDoRead));
        }
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::BSResource::GlobalLocations::VTABLE[0] };
            g_origGlobalDoCreateStream = reinterpret_cast<DoCreateStreamFn>(
                vtbl.write_vfunc(kDoCreateStreamVFuncIndex, &hk_GlobalDoCreateStream));
            g_origGlobalDoCreateAsyncStream = reinterpret_cast<DoCreateAsyncStreamFn>(
                vtbl.write_vfunc(kDoCreateAsyncStreamVFuncIndex, &hk_GlobalDoCreateAsyncStream));
        }
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::BSResource::GlobalPaths::VTABLE[0] };
            g_origGlobalPathsDoCreateStream = reinterpret_cast<DoCreateStreamFn>(
                vtbl.write_vfunc(kDoCreateStreamVFuncIndex, &hk_GlobalPathsDoCreateStream));
        }
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::BSResource::LocationTree::VTABLE[0] };
            g_origLocationTreeDoCreateStream = reinterpret_cast<DoCreateStreamFn>(
                vtbl.write_vfunc(kDoCreateStreamVFuncIndex, &hk_LocationTreeDoCreateStream));
        }
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::BSResource::LooseFileLocation::VTABLE[0] };
            g_origLooseLocDoCreateAsyncStream = reinterpret_cast<DoCreateAsyncStreamFn>(
                vtbl.write_vfunc(kDoCreateAsyncStreamVFuncIndex, &hk_LooseLocDoCreateAsyncStream));
        }

        g_hooksInstalled = true;
        logger::info(
            "[BSResourceHooks] Hooked LooseFileStream[{}]/ArchiveStream/CompressedArchiveStream (DoRead+DoClone) + GlobalLocations/GlobalPaths/LocationTree (DoCreateStream)",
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
