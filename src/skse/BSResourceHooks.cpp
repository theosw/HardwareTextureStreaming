#include "skse/BSResourceHooks.h"

#include "core/DDSParser.h"

#include <atomic>

namespace stt::skse
{
    namespace
    {
        thread_local bool t_inInternalDdsRead = false;
        LoadPathCache g_loadPathCache;
        bool g_hooksInstalled = false;
        std::atomic<std::uint32_t> g_loggedSamples{ 0 };

        using DoReadFn = RE::BSResource::ErrorCode (*)(
            const RE::BSResource::Stream*,
            void*,
            std::uint64_t,
            std::uint64_t&);

        DoReadFn g_origLooseDoRead = nullptr;
        DoReadFn g_origArchiveDoRead = nullptr;
        DoReadFn g_origCompressedArchiveDoRead = nullptr;

        void HandleObservedRead(
            const RE::BSResource::Stream* self,
            const char* sourceKind,
            void* buffer,
            std::uint64_t bytesRead)
        {
            if (t_inInternalDdsRead || !self || !buffer || bytesRead < 16u) {
                return;
            }
            g_loadPathCache.ObserveStreamRead(
                self,
                buffer,
                static_cast<std::size_t>(bytesRead),
                [self, sourceKind]() -> std::string {
                    RE::BSFixedString name;
                    if (!self->DoGetName(name) || name.empty()) {
                        return {};
                    }
                    std::string s(name.c_str(), name.size());
                    if (g_loggedSamples.load(std::memory_order_relaxed) < 8u) {
                        const auto idx = g_loggedSamples.fetch_add(1, std::memory_order_relaxed);
                        if (idx < 8u) {
                            logger::info("[BSResourceHooks] Captured {} DDS sample: '{}'", sourceKind, s);
                        }
                    }
                    return s;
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
                HandleObservedRead(self, "LooseFile", a_buffer, a_read);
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
                HandleObservedRead(self, "Archive", a_buffer, a_read);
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
                HandleObservedRead(self, "CompressedArchive", a_buffer, a_read);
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

        constexpr std::size_t kDoReadVFuncIndex = 0x06;

        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::BSResource::LooseFileStream::VTABLE[0] };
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

        g_hooksInstalled = true;
        logger::info("[BSResourceHooks] Hooked LooseFileStream/ArchiveStream/CompressedArchiveStream::DoRead for load-time DDS capture");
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
}
