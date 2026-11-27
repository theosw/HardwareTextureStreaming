#pragma once

#include "core/LoadPathCache.h"

#include <d3d11.h>

#include <optional>

namespace stt::skse
{
    // RAII guard preventing our own SkyrimDDSFileReader worker reads from polluting LoadPathCache.
    struct ScopedInternalDdsRead
    {
        ScopedInternalDdsRead() noexcept;
        ~ScopedInternalDdsRead() noexcept;

        ScopedInternalDdsRead(const ScopedInternalDdsRead&) = delete;
        ScopedInternalDdsRead& operator=(const ScopedInternalDdsRead&) = delete;

    private:
        bool m_prev = false;
    };

    // Hooks BSResource::{LooseFileStream, ArchiveStream, CompressedArchiveStream}::DoRead
    // to capture DDS paths and headers at load time before ID3D11Device::CreateTexture2D runs.
    void InstallBSResourceReadHooks();

    // Fast in-memory lookup matching a CreateTexture2D call against recently read DDS files.
    [[nodiscard]] std::optional<CapturedDds> LookupCapturedDds(
        const D3D11_TEXTURE2D_DESC* desc,
        const D3D11_SUBRESOURCE_DATA* initialData);

    void ClearLoadPathCache();
    [[nodiscard]] std::uint64_t GetLoadPathObservedCount() noexcept;
    [[nodiscard]] std::uint64_t GetLoadPathHitCount() noexcept;
    [[nodiscard]] std::uint64_t GetLoadPathParseFailCount() noexcept;
    [[nodiscard]] std::uint64_t GetUnnamedDdsStreamCount() noexcept;
    [[nodiscard]] std::uint64_t GetAsyncDdsCreateCount() noexcept;
}
