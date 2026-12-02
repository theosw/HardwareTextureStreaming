#include "core/SafeDetour.h"

#include <Windows.h>
#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstring>

namespace
{
    using CalcFn = int (*)(int);

    int BaseTargetFunc(int x)
    {
        return x + 1;
    }

    CalcFn g_origA = nullptr;
    int HookA(int x)
    {
        return g_origA(x) + 10;
    }

    CalcFn g_origB = nullptr;
    int HookB(int x)
    {
        return g_origB(x) + 100;
    }

    CalcFn g_origC = nullptr;
    int HookC(int x)
    {
        return g_origC(x) + 1000;
    }

    struct ScopedExecPage
    {
        std::uint8_t* mem = nullptr;
        std::size_t size = 4096;

        ScopedExecPage()
        {
            mem = static_cast<std::uint8_t*>(::VirtualAlloc(
                nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
        }
        ~ScopedExecPage()
        {
            if (mem) {
                ::VirtualFree(mem, 0, MEM_RELEASE);
            }
        }
    };

    void WriteAbsJump(std::uint8_t* dst, std::uintptr_t target)
    {
        dst[0] = 0xFF;
        dst[1] = 0x25;
        std::memset(dst + 2, 0, 4);
        std::memcpy(dst + 6, &target, sizeof(target));
    }

    void WriteRel32Jump(std::uint8_t* dst, std::uintptr_t target)
    {
        const auto rel = static_cast<std::int32_t>(
            static_cast<std::int64_t>(target) - static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(dst) + 5));
        dst[0] = 0xE9;
        std::memcpy(dst + 1, &rel, sizeof(rel));
    }
}

TEST_CASE("InstallSafeDetour chains multiple stacked E9 rel32 hooks and blocks self-reentrancy", "[detour]")
{
    ScopedExecPage page;
    REQUIRE(page.mem != nullptr);

    // Put a relay to BaseTargetFunc at offset 0x200 so offset 0x100 can reach it with E9 rel32.
    std::uint8_t* baseRelay = page.mem + 0x200;
    WriteAbsJump(baseRelay, reinterpret_cast<std::uintptr_t>(&BaseTargetFunc));

    std::uint8_t* entry = page.mem + 0x100;
    WriteRel32Jump(entry, reinterpret_cast<std::uintptr_t>(baseRelay));
    ::FlushInstructionCache(::GetCurrentProcess(), page.mem, page.size);

    auto fn = reinterpret_cast<CalcFn>(entry);
    REQUIRE(fn(5) == 6);

    // Chain HookA on top of pre-existing E9.
    const auto resA = stt::InstallSafeDetour(
        reinterpret_cast<std::uintptr_t>(entry),
        reinterpret_cast<std::uintptr_t>(&HookA));
    REQUIRE(resA.kind == stt::DetourKind::ChainedRel32Jmp);
    REQUIRE(resA.trampoline != 0);
    g_origA = reinterpret_cast<CalcFn>(resA.trampoline);
    REQUIRE(fn(5) == 16);

    // Installing the exact same HookA again must be rejected instead of infinite-looping.
    const auto dupA = stt::InstallSafeDetour(
        reinterpret_cast<std::uintptr_t>(entry),
        reinterpret_cast<std::uintptr_t>(&HookA));
    REQUIRE(dupA.kind == stt::DetourKind::Failed);
    REQUIRE(dupA.trampoline == 0);

    // Stack HookB and HookC on top -> HookC -> HookB -> HookA -> BaseTargetFunc.
    const auto resB = stt::InstallSafeDetour(
        reinterpret_cast<std::uintptr_t>(entry),
        reinterpret_cast<std::uintptr_t>(&HookB));
    REQUIRE(resB.kind == stt::DetourKind::ChainedRel32Jmp);
    g_origB = reinterpret_cast<CalcFn>(resB.trampoline);

    const auto resC = stt::InstallSafeDetour(
        reinterpret_cast<std::uintptr_t>(entry),
        reinterpret_cast<std::uintptr_t>(&HookC));
    REQUIRE(resC.kind == stt::DetourKind::ChainedRel32Jmp);
    g_origC = reinterpret_cast<CalcFn>(resC.trampoline);

    REQUIRE(fn(5) == 1116);
}

TEST_CASE("InstallSafeDetour chains through Windows hotpatch EB F9 -> E9 rel32", "[detour]")
{
    ScopedExecPage page;
    REQUIRE(page.mem != nullptr);

    std::uint8_t* baseRelay = page.mem + 0x200;
    WriteAbsJump(baseRelay, reinterpret_cast<std::uintptr_t>(&BaseTargetFunc));

    // Classic Windows DLL hotpatch: E9 at entry-5, EB F9 at entry.
    std::uint8_t* hotpatchSlot = page.mem + 0x100;
    std::uint8_t* entry = hotpatchSlot + 5;
    WriteRel32Jump(hotpatchSlot, reinterpret_cast<std::uintptr_t>(baseRelay));
    entry[0] = 0xEB;
    entry[1] = 0xF9; // -7 -> lands on entry + 2 - 7 = hotpatchSlot
    ::FlushInstructionCache(::GetCurrentProcess(), page.mem, page.size);

    auto fn = reinterpret_cast<CalcFn>(entry);
    REQUIRE(fn(7) == 8);

    const auto res = stt::InstallSafeDetour(
        reinterpret_cast<std::uintptr_t>(entry),
        reinterpret_cast<std::uintptr_t>(&HookA));
    REQUIRE(res.kind == stt::DetourKind::ChainedHotpatchRel32);
    REQUIRE(res.patchedAddress == reinterpret_cast<std::uintptr_t>(hotpatchSlot));
    g_origA = reinterpret_cast<CalcFn>(res.trampoline);
    REQUIRE(fn(7) == 18);
}

TEST_CASE("InstallSafeDetour chains through FF 25 inline abs64, FF 25 RIP-indirect IAT, mov-rax, and push-ret", "[detour]")
{
    ScopedExecPage page;
    REQUIRE(page.mem != nullptr);

    // 1. FF 25 00 00 00 00 <abs64>
    {
        std::uint8_t* stub = page.mem + 0x080;
        WriteAbsJump(stub, reinterpret_cast<std::uintptr_t>(&BaseTargetFunc));
        ::FlushInstructionCache(::GetCurrentProcess(), stub, 14);

        const auto res = stt::InstallSafeDetour(
            reinterpret_cast<std::uintptr_t>(stub),
            reinterpret_cast<std::uintptr_t>(&HookA));
        REQUIRE(res.kind == stt::DetourKind::ChainedAbsIndirectJmp);
        g_origA = reinterpret_cast<CalcFn>(res.trampoline);
        REQUIRE(reinterpret_cast<CalcFn>(stub)(3) == 14);
    }

    // 2. FF 25 <disp32 != 0> (RIP-relative IAT thunk)
    {
        std::uint8_t* stub = page.mem + 0x100;
        std::uint8_t* iatSlot = page.mem + 0x140;
        const auto baseAddr = reinterpret_cast<std::uintptr_t>(&BaseTargetFunc);
        std::memcpy(iatSlot, &baseAddr, sizeof(baseAddr));
        const auto disp32 = static_cast<std::int32_t>(
            reinterpret_cast<std::uintptr_t>(iatSlot) - (reinterpret_cast<std::uintptr_t>(stub) + 6));
        stub[0] = 0xFF;
        stub[1] = 0x25;
        std::memcpy(stub + 2, &disp32, sizeof(disp32));
        ::FlushInstructionCache(::GetCurrentProcess(), stub, 6);

        const auto res = stt::InstallSafeDetour(
            reinterpret_cast<std::uintptr_t>(stub),
            reinterpret_cast<std::uintptr_t>(&HookB));
        REQUIRE(res.kind == stt::DetourKind::ChainedRipIndirectJmp);
        g_origB = reinterpret_cast<CalcFn>(res.trampoline);
        REQUIRE(reinterpret_cast<CalcFn>(stub)(3) == 104);
    }

    // 3. 48 B8 <imm64> FF E0 (mov rax, imm64; jmp rax)
    {
        std::uint8_t* stub = page.mem + 0x180;
        const auto baseAddr = reinterpret_cast<std::uintptr_t>(&BaseTargetFunc);
        stub[0] = 0x48;
        stub[1] = 0xB8;
        std::memcpy(stub + 2, &baseAddr, sizeof(baseAddr));
        stub[10] = 0xFF;
        stub[11] = 0xE0;
        ::FlushInstructionCache(::GetCurrentProcess(), stub, 12);

        const auto res = stt::InstallSafeDetour(
            reinterpret_cast<std::uintptr_t>(stub),
            reinterpret_cast<std::uintptr_t>(&HookA));
        REQUIRE(res.kind == stt::DetourKind::ChainedRaxJump);
        g_origA = reinterpret_cast<CalcFn>(res.trampoline);
        REQUIRE(reinterpret_cast<CalcFn>(stub)(4) == 15);
    }

    // 4. 68 <lo32> C7 44 24 04 <hi32> C3 (push/ret)
    {
        std::uint8_t* stub = page.mem + 0x200;
        const auto baseAddr = reinterpret_cast<std::uintptr_t>(&BaseTargetFunc);
        const auto lo32 = static_cast<std::uint32_t>(baseAddr & 0xFFFFFFFFull);
        const auto hi32 = static_cast<std::uint32_t>(baseAddr >> 32u);
        stub[0] = 0x68;
        std::memcpy(stub + 1, &lo32, sizeof(lo32));
        stub[5] = 0xC7;
        stub[6] = 0x44;
        stub[7] = 0x24;
        stub[8] = 0x04;
        std::memcpy(stub + 9, &hi32, sizeof(hi32));
        stub[13] = 0xC3;
        ::FlushInstructionCache(::GetCurrentProcess(), stub, 14);

        const auto res = stt::InstallSafeDetour(
            reinterpret_cast<std::uintptr_t>(stub),
            reinterpret_cast<std::uintptr_t>(&HookC));
        REQUIRE(res.kind == stt::DetourKind::ChainedPushRet);
        g_origC = reinterpret_cast<CalcFn>(res.trampoline);
        REQUIRE(reinterpret_cast<CalcFn>(stub)(2) == 1003);
    }

    // 5. Normal unhooked prologue invokes fallback detour callback
    {
        std::uint8_t* normalPrologue = page.mem + 0x300;
        // mov [rsp+8], rbx; push rdi; sub rsp, 20h
        const std::uint8_t bytes[] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x90, 0x90, 0x90, 0x90 };
        std::memcpy(normalPrologue, bytes, sizeof(bytes));

        static bool fallbackCalled = false;
        fallbackCalled = false;
        auto fakeFallback = [](std::uintptr_t t, std::uintptr_t) -> std::uintptr_t {
            fallbackCalled = true;
            return t;
        };
        const auto res = stt::InstallSafeDetour(
            reinterpret_cast<std::uintptr_t>(normalPrologue),
            reinterpret_cast<std::uintptr_t>(&HookA),
            fakeFallback);
        REQUIRE(fallbackCalled);
        REQUIRE(res.kind == stt::DetourKind::FallbackInline);
        REQUIRE(res.trampoline == reinterpret_cast<std::uintptr_t>(normalPrologue));
    }
}
