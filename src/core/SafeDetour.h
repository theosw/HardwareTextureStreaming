#pragma once

#include <cstdint>

namespace stt
{
    using FallbackDetourFn = std::uintptr_t (*)(std::uintptr_t target, std::uintptr_t detour);

    enum class DetourKind : std::uint8_t
    {
        Failed = 0,
        FallbackInline,
        ChainedRel32Jmp,       // Target started with E9 <rel32>
        ChainedHotpatchRel32,  // Target started with EB <rel8> -> jump
        ChainedRipIndirectJmp, // Target started with FF 25 <disp32> (disp32 != 0)
        ChainedAbsIndirectJmp, // Target started with FF 25 00 00 00 00 <abs64>
        ChainedRaxJump,        // Target started with 48 B8 <imm64> FF E0
        ChainedPushRet,        // Target started with 68 <lo32> C7 44 24 04 <hi32> C3
    };

    struct SafeDetourResult
    {
        std::uintptr_t trampoline = 0;
        DetourKind kind = DetourKind::Failed;
        std::uintptr_t patchedAddress = 0;
    };

    [[nodiscard]] const char* DetourKindName(DetourKind kind) noexcept;

    // Installs an x64 detour at `target` -> `detour` while safely chaining through pre-existing
    // entry jumps/thunks (E9 rel32, EB hotpatch, FF 25 indirect/inline abs64, mov rax/jmp rax,
    // push/ret) instead of blindly copying relative jumps into a broken trampoline.
    // Falls back to `fallbackDetour` for unhooked normal function prologues.
    [[nodiscard]] SafeDetourResult InstallSafeDetour(
        std::uintptr_t target,
        std::uintptr_t detour,
        FallbackDetourFn fallbackDetour = nullptr);
}
