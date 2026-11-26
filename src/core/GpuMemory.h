#pragma once

#include <Windows.h>
#include <bcrypt.h>
#include <d3dkmthk.h>

#include <cstdint>
#include <optional>

namespace stt::gpu_memory
{
    struct Statistics
    {
        std::uint64_t adapterLimit = 0;     // Dedicated VRAM capacity (bytes)
        std::uint64_t adapterResident = 0;  // Dedicated VRAM resident across all processes
        std::uint64_t processCommitted = 0; // Dedicated VRAM committed by this process
        std::uint64_t processDemoted = 0;   // Bytes demoted out of local VRAM under pressure
        bool processKnown = false;

        [[nodiscard]] std::uint64_t AdapterFree() const noexcept
        {
            return adapterResident < adapterLimit ? (adapterLimit - adapterResident) : 0;
        }

        [[nodiscard]] double UtilizationRatio() const noexcept
        {
            return adapterLimit > 0
                ? static_cast<double>(adapterResident) / static_cast<double>(adapterLimit)
                : 0.0;
        }
    };

    inline std::optional<Statistics> QueryDedicatedVram(const LUID& adapterLuid)
    {
        using QueryStatisticsFn = NTSTATUS(APIENTRY*)(const D3DKMT_QUERYSTATISTICS*);
        static const QueryStatisticsFn queryFn = [] {
            const HMODULE gdi = ::LoadLibraryExW(L"gdi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            return gdi ? reinterpret_cast<QueryStatisticsFn>(::GetProcAddress(gdi, "D3DKMTQueryStatistics")) : nullptr;
        }();
        if (!queryFn) {
            return std::nullopt;
        }

        auto run = [&](D3DKMT_QUERYSTATISTICS_TYPE type, auto&& prepare) -> std::optional<D3DKMT_QUERYSTATISTICS> {
            D3DKMT_QUERYSTATISTICS req{};
            req.Type = type;
            req.AdapterLuid = adapterLuid;
            prepare(req);
            if (queryFn(&req) < 0) {
                return std::nullopt;
            }
            return req;
        };

        const auto adapterInfo = run(D3DKMT_QUERYSTATISTICS_ADAPTER, [](auto&) {});
        if (!adapterInfo) {
            return std::nullopt;
        }

        Statistics stats{};
        stats.processKnown = true;
        bool foundDedicated = false;
        const ULONG nbSegments = adapterInfo->QueryResult.AdapterInformation.NbSegments;
        for (ULONG seg = 0; seg < nbSegments; ++seg) {
            const auto segInfo = run(D3DKMT_QUERYSTATISTICS_SEGMENT, [&](auto& r) {
                r.QuerySegment.SegmentId = seg;
            });
            if (!segInfo) {
                return std::nullopt;
            }
            const auto& info = segInfo->QueryResult.SegmentInformation;
            if (info.Aperture) {
                continue;
            }
            foundDedicated = true;
            stats.adapterLimit += info.CommitLimit;
            stats.adapterResident += info.BytesResident;

            const auto procInfo = run(D3DKMT_QUERYSTATISTICS_PROCESS_SEGMENT, [&](auto& r) {
                r.hProcess = ::GetCurrentProcess();
                r.QueryProcessSegment.SegmentId = seg;
            });
            if (procInfo) {
                stats.processCommitted += procInfo->QueryResult.ProcessSegmentInformation.BytesCommitted;
            } else {
                stats.processKnown = false;
            }
        }

        if (!foundDedicated || stats.adapterLimit == 0) {
            return std::nullopt;
        }

        if (stats.processKnown) {
            if (const auto group = run(D3DKMT_QUERYSTATISTICS_PROCESS_SEGMENT_GROUP, [](auto& r) {
                    r.hProcess = ::GetCurrentProcess();
                    r.QueryProcessSegmentGroup = D3DKMT_MEMORY_SEGMENT_GROUP_LOCAL;
                })) {
                for (const auto bytes : group->QueryResult.ProcessSegmentGroupInformation.Demoted) {
                    stats.processDemoted += bytes;
                }
            }
        } else {
            stats.processCommitted = 0;
            stats.processDemoted = 0;
        }

        return stats;
    }
}
