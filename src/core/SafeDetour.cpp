#include "core/SafeDetour.h"

#include <Windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <vector>

namespace stt
{
    namespace
    {
        struct RelayPage
        {
            std::uint8_t* base = nullptr;
            std::size_t size = 0;
            std::size_t used = 0;
        };

        std::mutex g_relayMutex;
        std::vector<RelayPage> g_relayPages;

        constexpr std::size_t kRelaySlotBytes = 16u;
        constexpr std::uintptr_t kMaxNearDelta = 0x60000000ull; // 1.5 GiB (safely inside +/- 2 GiB rel32)

        bool IsWithinRel32(std::uintptr_t fromNextRip, std::uintptr_t dest) noexcept
        {
            const std::int64_t delta = static_cast<std::int64_t>(dest) - static_cast<std::int64_t>(fromNextRip);
            return delta >= std::numeric_limits<std::int32_t>::min() &&
                   delta <= std::numeric_limits<std::int32_t>::max();
        }

        std::uintptr_t AlignUp(std::uintptr_t value, std::uintptr_t alignment) noexcept
        {
            if (alignment <= 1u) {
                return value;
            }
            return (value + (alignment - 1u)) & ~(alignment - 1u);
        }

        std::uintptr_t AlignDown(std::uintptr_t value, std::uintptr_t alignment) noexcept
        {
            if (alignment <= 1u) {
                return value;
            }
            return value & ~(alignment - 1u);
        }

        std::uint8_t* TryAllocNearRange(
            std::uintptr_t rangeStart,
            std::uintptr_t rangeEnd,
            std::size_t allocSize,
            std::uintptr_t granularity) noexcept
        {
            std::uintptr_t cur = AlignUp(rangeStart, granularity);
            while (cur < rangeEnd) {
                MEMORY_BASIC_INFORMATION mbi{};
                if (::VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0) {
                    break;
                }
                const auto regionBase = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
                const std::uintptr_t regionEnd = regionBase + mbi.RegionSize;
                if (mbi.State == MEM_FREE) {
                    const std::uintptr_t candidate = AlignUp(std::max(cur, regionBase), granularity);
                    if (candidate < regionEnd && (regionEnd - candidate) >= allocSize && candidate < rangeEnd) {
                        auto* mem = static_cast<std::uint8_t*>(::VirtualAlloc(
                            reinterpret_cast<void*>(candidate),
                            allocSize,
                            MEM_RESERVE | MEM_COMMIT,
                            PAGE_EXECUTE_READWRITE));
                        if (mem) {
                            return mem;
                        }
                    }
                }
                if (regionEnd <= cur) {
                    break;
                }
                cur = AlignUp(regionEnd, granularity);
            }
            return nullptr;
        }

        // Allocates a 14-byte absolute jump relay (FF 25 00 00 00 00 <detour>) within rel32 reach of nearAddr.
        std::uintptr_t AllocateNearRelay(std::uintptr_t nearAddr, std::uintptr_t detour) noexcept
        {
            std::scoped_lock lk(g_relayMutex);

            RelayPage* chosen = nullptr;
            for (auto& page : g_relayPages) {
                if (page.used + kRelaySlotBytes <= page.size) {
                    const auto slotAddr = reinterpret_cast<std::uintptr_t>(page.base + page.used);
                    if (IsWithinRel32(nearAddr + 5u, slotAddr)) {
                        chosen = &page;
                        break;
                    }
                }
            }

            if (!chosen) {
                SYSTEM_INFO si{};
                ::GetSystemInfo(&si);
                const std::size_t pageSize = std::max<std::size_t>(4096u, si.dwPageSize);
                const std::uintptr_t granularity = std::max<std::uintptr_t>(65536u, si.dwAllocationGranularity);
                const auto minApp = reinterpret_cast<std::uintptr_t>(si.lpMinimumApplicationAddress);
                const auto maxApp = reinterpret_cast<std::uintptr_t>(si.lpMaximumApplicationAddress);

                const std::uintptr_t hiStart = std::min(maxApp, nearAddr + granularity);
                const std::uintptr_t hiEnd = (nearAddr <= maxApp - kMaxNearDelta)
                    ? (nearAddr + kMaxNearDelta)
                    : maxApp;
                std::uint8_t* mem = (hiStart < hiEnd)
                    ? TryAllocNearRange(hiStart, hiEnd, pageSize, granularity)
                    : nullptr;

                if (!mem) {
                    const std::uintptr_t loStart = (nearAddr > minApp + kMaxNearDelta)
                        ? (nearAddr - kMaxNearDelta)
                        : minApp;
                    const std::uintptr_t loEnd = (nearAddr > granularity)
                        ? AlignDown(nearAddr - granularity, granularity)
                        : minApp;
                    if (loStart < loEnd) {
                        mem = TryAllocNearRange(loStart, loEnd, pageSize, granularity);
                    }
                }
                if (!mem) {
                    return 0;
                }
                g_relayPages.push_back(RelayPage{ mem, pageSize, 0u });
                chosen = &g_relayPages.back();
            }

            std::uint8_t* slot = chosen->base + chosen->used;
            DWORD oldProt = 0;
            if (!::VirtualProtect(chosen->base, chosen->size, PAGE_EXECUTE_READWRITE, &oldProt)) {
                return 0;
            }

            std::uint8_t stub[kRelaySlotBytes]{};
            stub[0] = 0xFF;
            stub[1] = 0x25;
            std::memset(&stub[2], 0, 4); // disp32 = 0 -> [rip+0]
            std::memcpy(&stub[6], &detour, sizeof(detour));
            stub[14] = 0xCC;
            stub[15] = 0xCC;
            std::memcpy(slot, stub, sizeof(stub));

            ::FlushInstructionCache(::GetCurrentProcess(), slot, sizeof(stub));
            DWORD dummyProt = 0;
            ::VirtualProtect(chosen->base, chosen->size, PAGE_EXECUTE_READ, &dummyProt);

            chosen->used += kRelaySlotBytes;
            return reinterpret_cast<std::uintptr_t>(slot);
        }

        // Atomically writes 1..8 bytes at addr using an 8-byte CAS so concurrent callers never observe torn bytes.
        bool WriteBytesAtomic8(std::uintptr_t addr, const std::uint8_t* bytes, std::size_t count) noexcept
        {
            if (!addr || !bytes || count == 0u || count > 8u) {
                return false;
            }
            DWORD oldProt = 0;
            if (!::VirtualProtect(reinterpret_cast<void*>(addr), 8u, PAGE_EXECUTE_READWRITE, &oldProt)) {
                return false;
            }
            auto* dst = reinterpret_cast<volatile LONG64*>(addr);
            for (int tries = 0; tries < 16; ++tries) {
                LONG64 curVal = 0;
                std::memcpy(&curVal, reinterpret_cast<const void*>(addr), sizeof(curVal));
                std::uint8_t nextBuf[8]{};
                std::memcpy(nextBuf, &curVal, sizeof(nextBuf));
                std::memcpy(nextBuf, bytes, count);
                LONG64 nextVal = 0;
                std::memcpy(&nextVal, nextBuf, sizeof(nextVal));
                if (::InterlockedCompareExchange64(dst, nextVal, curVal) == curVal) {
                    ::FlushInstructionCache(::GetCurrentProcess(), reinterpret_cast<const void*>(addr), count);
                    DWORD restoreDummy = 0;
                    ::VirtualProtect(reinterpret_cast<void*>(addr), 8u, oldProt, &restoreDummy);
                    return true;
                }
            }
            DWORD restoreDummy = 0;
            ::VirtualProtect(reinterpret_cast<void*>(addr), 8u, oldProt, &restoreDummy);
            return false;
        }

        bool IsReadableCode(std::uintptr_t addr, std::size_t len) noexcept
        {
            if (!addr) {
                return false;
            }
            MEMORY_BASIC_INFORMATION mbi{};
            if (::VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) == 0) {
                return false;
            }
            if (mbi.State != MEM_COMMIT) {
                return false;
            }
            const DWORD prot = mbi.Protect & 0xFFu;
            if (prot == PAGE_NOACCESS || (mbi.Protect & PAGE_GUARD) != 0u) {
                return false;
            }
            const auto regionEnd = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
            return addr + len <= regionEnd;
        }

        // Detects if existingDest already leads straight to `detour` (prevents self-recursion on duplicate hook).
        bool PointsToDetour(std::uintptr_t existingDest, std::uintptr_t detour) noexcept
        {
            if (existingDest == detour) {
                return true;
            }
            if (!IsReadableCode(existingDest, 14u)) {
                return false;
            }
            const auto* p = reinterpret_cast<const std::uint8_t*>(existingDest);
            if (p[0] == 0xFF && p[1] == 0x25) {
                std::int32_t disp32 = 0;
                std::memcpy(&disp32, p + 2, sizeof(disp32));
                const std::uintptr_t slot = existingDest + 6u + static_cast<std::int64_t>(disp32);
                if (IsReadableCode(slot, sizeof(std::uintptr_t))) {
                    std::uintptr_t targetAddr = 0;
                    std::memcpy(&targetAddr, reinterpret_cast<const void*>(slot), sizeof(targetAddr));
                    return targetAddr == detour;
                }
            }
            return false;
        }

        bool PatchRel32Jump(std::uintptr_t site, std::uintptr_t relay, bool padByte5Nop) noexcept
        {
            if (!IsWithinRel32(site + 5u, relay)) {
                return false;
            }
            const auto rel32 = static_cast<std::int32_t>(
                static_cast<std::int64_t>(relay) - static_cast<std::int64_t>(site + 5u));
            std::uint8_t patch[6]{};
            patch[0] = 0xE9;
            std::memcpy(&patch[1], &rel32, sizeof(rel32));
            patch[5] = 0x90;
            return WriteBytesAtomic8(site, patch, padByte5Nop ? 6u : 5u);
        }
    }

    const char* DetourKindName(DetourKind kind) noexcept
    {
        switch (kind) {
        case DetourKind::FallbackInline:        return "inline";
        case DetourKind::ChainedRel32Jmp:       return "chained-E9";
        case DetourKind::ChainedHotpatchRel32:  return "chained-hotpatch";
        case DetourKind::ChainedRipIndirectJmp: return "chained-FF25-rip";
        case DetourKind::ChainedAbsIndirectJmp: return "chained-FF25-abs64";
        case DetourKind::ChainedRaxJump:        return "chained-rax-jmp";
        case DetourKind::ChainedPushRet:        return "chained-push-ret";
        case DetourKind::Failed:
        default:                                return "failed";
        }
    }

    SafeDetourResult InstallSafeDetour(
        std::uintptr_t target,
        std::uintptr_t detour,
        FallbackDetourFn fallbackDetour)
    {
        SafeDetourResult res{};
        if (!target || !detour || target == detour || !IsReadableCode(target, 14u)) {
            return res;
        }

        // Follow Windows hotpatch short jumps (EB <rel8>, e.g. EB F9 -> target - 5) if they land on a jump stub.
        std::uintptr_t cur = target;
        bool followedHotpatch = false;
        for (int hop = 0; hop < 4; ++hop) {
            if (!IsReadableCode(cur, 2u)) {
                break;
            }
            const auto* p = reinterpret_cast<const std::uint8_t*>(cur);
            if (p[0] != 0xEB) {
                break;
            }
            const auto rel8 = static_cast<std::int8_t>(p[1]);
            const std::uintptr_t next = static_cast<std::uintptr_t>(
                static_cast<std::int64_t>(cur) + 2 + static_cast<std::int64_t>(rel8));
            if (!IsReadableCode(next, 6u)) {
                break;
            }
            const auto* np = reinterpret_cast<const std::uint8_t*>(next);
            const bool landsOnJump =
                (np[0] == 0xE9) ||
                (np[0] == 0xEB) ||
                (np[0] == 0xFF && np[1] == 0x25) ||
                (np[0] == 0x48 && np[1] == 0xB8) ||
                (np[0] == 0x68);
            if (!landsOnJump) {
                break;
            }
            cur = next;
            followedHotpatch = true;
        }

        if (!IsReadableCode(cur, 14u)) {
            return res;
        }
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(cur);

        // 1. E9 <rel32> (MinHook, Nukem9/Detours, SKSE trampoline, Steam/Discord/NVIDIA overlays)
        if (bytes[0] == 0xE9) {
            std::int32_t rel32 = 0;
            std::memcpy(&rel32, bytes + 1, sizeof(rel32));
            const auto existingDest = static_cast<std::uintptr_t>(
                static_cast<std::int64_t>(cur) + 5 + static_cast<std::int64_t>(rel32));
            if (!existingDest || existingDest == cur || PointsToDetour(existingDest, detour)) {
                return res;
            }
            const std::uintptr_t relay = AllocateNearRelay(cur, detour);
            if (!relay || !PatchRel32Jump(cur, relay, /*padByte5Nop=*/false)) {
                return res;
            }
            res.trampoline = existingDest;
            res.kind = followedHotpatch ? DetourKind::ChainedHotpatchRel32 : DetourKind::ChainedRel32Jmp;
            res.patchedAddress = cur;
            return res;
        }

        // 2. FF 25 <disp32> (Microsoft Detours, IAT thunks, ENB/proxy stubs, inline 14-byte abs64 jump)
        if (bytes[0] == 0xFF && bytes[1] == 0x25) {
            std::int32_t disp32 = 0;
            std::memcpy(&disp32, bytes + 2, sizeof(disp32));
            const auto slotAddr = static_cast<std::uintptr_t>(
                static_cast<std::int64_t>(cur) + 6 + static_cast<std::int64_t>(disp32));
            if (!IsReadableCode(slotAddr, sizeof(std::uintptr_t))) {
                return res;
            }
            std::uintptr_t existingDest = 0;
            std::memcpy(&existingDest, reinterpret_cast<const void*>(slotAddr), sizeof(existingDest));
            if (!existingDest || existingDest == cur || PointsToDetour(existingDest, detour)) {
                return res;
            }
            if (disp32 == 0) {
                // Inline 14-byte FF 25 00 00 00 00 <abs64>: swap the 8-byte destination pointer atomically.
                std::uint8_t newPtrBytes[8]{};
                std::memcpy(newPtrBytes, &detour, sizeof(detour));
                if (!WriteBytesAtomic8(cur + 6u, newPtrBytes, sizeof(newPtrBytes))) {
                    return res;
                }
                res.trampoline = existingDest;
                res.kind = followedHotpatch ? DetourKind::ChainedHotpatchRel32 : DetourKind::ChainedAbsIndirectJmp;
                res.patchedAddress = cur + 6u;
                return res;
            }
            // RIP-relative indirect thunk: patch cur with 5-byte E9 + NOP to near relay and chain to existingDest.
            const std::uintptr_t relay = AllocateNearRelay(cur, detour);
            if (!relay || !PatchRel32Jump(cur, relay, /*padByte5Nop=*/true)) {
                return res;
            }
            res.trampoline = existingDest;
            res.kind = followedHotpatch ? DetourKind::ChainedHotpatchRel32 : DetourKind::ChainedRipIndirectJmp;
            res.patchedAddress = cur;
            return res;
        }

        // 3. 48 B8 <imm64> FF E0 (mov rax, imm64; jmp rax)
        if (bytes[0] == 0x48 && bytes[1] == 0xB8 && bytes[10] == 0xFF && bytes[11] == 0xE0) {
            std::uintptr_t existingDest = 0;
            std::memcpy(&existingDest, bytes + 2, sizeof(existingDest));
            if (!existingDest || existingDest == cur || PointsToDetour(existingDest, detour)) {
                return res;
            }
            std::uint8_t newPtrBytes[8]{};
            std::memcpy(newPtrBytes, &detour, sizeof(detour));
            if (!WriteBytesAtomic8(cur + 2u, newPtrBytes, sizeof(newPtrBytes))) {
                return res;
            }
            res.trampoline = existingDest;
            res.kind = followedHotpatch ? DetourKind::ChainedHotpatchRel32 : DetourKind::ChainedRaxJump;
            res.patchedAddress = cur + 2u;
            return res;
        }

        // 4. 68 <lo32> C7 44 24 04 <hi32> C3 (push lo32; mov [rsp+4], hi32; ret)
        if (bytes[0] == 0x68 &&
            bytes[5] == 0xC7 && bytes[6] == 0x44 && bytes[7] == 0x24 && bytes[8] == 0x04 &&
            bytes[13] == 0xC3) {
            std::uint32_t lo32 = 0;
            std::uint32_t hi32 = 0;
            std::memcpy(&lo32, bytes + 1, sizeof(lo32));
            std::memcpy(&hi32, bytes + 9, sizeof(hi32));
            const std::uintptr_t existingDest =
                static_cast<std::uintptr_t>(lo32) | (static_cast<std::uintptr_t>(hi32) << 32u);
            if (!existingDest || existingDest == cur || PointsToDetour(existingDest, detour)) {
                return res;
            }
            const std::uintptr_t relay = AllocateNearRelay(cur, detour);
            if (!relay || !PatchRel32Jump(cur, relay, /*padByte5Nop=*/false)) {
                return res;
            }
            res.trampoline = existingDest;
            res.kind = followedHotpatch ? DetourKind::ChainedHotpatchRel32 : DetourKind::ChainedPushRet;
            res.patchedAddress = cur;
            return res;
        }

        // 5. Unhooked normal function prologue: delegate to fallback inline detour engine.
        if (fallbackDetour) {
            const std::uintptr_t tramp = fallbackDetour(target, detour);
            if (tramp) {
                res.trampoline = tramp;
                res.kind = DetourKind::FallbackInline;
                res.patchedAddress = target;
            }
        }
        return res;
    }
}
