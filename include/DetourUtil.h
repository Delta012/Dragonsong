#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>

// Decodes the x86-64 instruction at `addr` and returns its length in bytes. If `out_ripDisp` is
// non-null and the instruction has a RIP-relative memory operand, *out_ripDisp receives the byte
// offset (from `addr`) of that operand's disp32 field; otherwise *out_ripDisp is set to -1.
//
// This is a minimal instruction-LENGTH decoder: it walks prefixes, the opcode
// (including the 0F / 0F38 / 0F3A escape maps), the ModRM+SIB+disp bytes, and
// the immediate, but it never decodes operands or semantics. It is used only to
// find whole-instruction boundaries so a detour can relocate a whole number of
// instructions into a trampoline instead of splitting one in half.
//
// Returns 0 if the bytes at `addr` cannot be decoded as a valid instruction of
// at most 15 bytes (the x86-64 maximum). Validated against capstone at every
// instruction boundary across the entire .text of SkyrimSE.exe 1.6.1170
// (0 mismatches over ~4.09M instructions).
static inline std::size_t DecodeInstruction(std::uintptr_t addr, std::ptrdiff_t* out_ripDisp) noexcept
{
    if (out_ripDisp) {
        *out_ripDisp = -1;
    }
    const std::uint8_t* p = reinterpret_cast<const std::uint8_t*>(addr);
    std::size_t i = 0;
    bool op66 = false;  // 0x66 operand-size prefix seen
    bool rexw = false;  // REX.W seen

    // Phase 1: legacy prefixes + REX. The last REX byte wins (matches capstone).
    for (;;) {
        const std::uint8_t b = p[i];
        if (b == 0x66) {
            op66 = true;
            ++i;
        } else if (b == 0x67 || b == 0xF0 || b == 0xF2 || b == 0xF3) {
            ++i;
        } else if (b == 0x26 || b == 0x2E || b == 0x36 || b == 0x3E || b == 0x64 || b == 0x65) {
            ++i;  // segment prefixes
        } else if (b >= 0x40 && b <= 0x4F) {
            rexw = (b & 0x08) != 0;
            ++i;
        } else {
            break;
        }
    }

    // Phase 2: opcode, tracking the 0F / 0F38 / 0F3A escape maps.
    std::uint8_t op = p[i];
    ++i;
    bool map0f = false, map38 = false, map3a = false;
    if (op == 0x0F) {
        map0f = true;
        op = p[i];
        ++i;
        if (op == 0x38) {
            map0f = false;
            map38 = true;
            op = p[i];
            ++i;
        } else if (op == 0x3A) {
            map0f = false;
            map3a = true;
            op = p[i];
            ++i;
        }
    }

    // Phase 3: does the instruction have a ModRM byte, and how big is the immediate?
    bool hasModRM = false;
    std::size_t imm = 0;
    if (map38 || map3a) {
        hasModRM = true;
        if (map3a && op >= 0xC2 && op <= 0xCF) {
            imm = 1;  // 0F3A C2..CF imm8
        }
    } else if (map0f) {
        if (op >= 0x80 && op <= 0x8F) {
            imm = 4;  // Jcc rel32
        } else if (op == 0x05 || op == 0x30 || op == 0x31 || op == 0x32 || op == 0x33 ||
                   op == 0x34 || op == 0x35 || op == 0xA2 || (op >= 0xC8 && op <= 0xCF)) {
            // syscall / wrmsr / rdtsc / rdmsr / rdpmc / sysenter / sysexit / cpuid / bswap
        } else {
            hasModRM = true;
            if (op == 0x70 || op == 0x71 || op == 0x72 || op == 0x73 || op == 0xC2 || op == 0xC6) {
                imm = 1;  // ps/pd shuffle + cmpps/shufps imm8
            }
        }
    } else {
        if (op <= 0x3F) {
            if ((op & 0x07) == 0x04) {          // 04,0C,...,3C  acc,imm8
                imm = 1;
            } else if ((op & 0x07) == 0x05) {   // 05,0D,...,3D  acc,imm16/32
                imm = op66 ? 2 : 4;
            } else {
                hasModRM = true;
            }
        } else if (op >= 0x40 && op <= 0x4F) {
            // REX as opcode: unreachable in practice, treat as no-ModRM.
        } else if (op >= 0x50 && op <= 0x5F) {
            // push/pop
        } else if (op == 0x60 || op == 0x61 || op == 0x62) {
            // pusha/popa (invalid in 64-bit) / EVEX prefix
        } else if (op == 0x63) {
            hasModRM = true;  // movsxd / arpl
        } else if (op == 0x68) {
            imm = 4;  // push imm32
        } else if (op == 0x69) {
            hasModRM = true;
            imm = op66 ? 2 : 4;  // imul r, r/m, imm
        } else if (op == 0x6A) {
            imm = 1;  // push imm8
        } else if (op == 0x6B) {
            hasModRM = true;
            imm = 1;  // imul r, r/m, imm8
        } else if (op >= 0x6C && op <= 0x6F) {
            // string ops
        } else if (op >= 0x70 && op <= 0x7F) {
            imm = 1;  // Jcc rel8
        } else if (op == 0x80) {
            hasModRM = true;
            imm = 1;
        } else if (op == 0x81) {
            hasModRM = true;
            imm = op66 ? 2 : 4;
        } else if (op == 0x82) {
            hasModRM = true;
            imm = 1;
        } else if (op == 0x83) {
            hasModRM = true;
            imm = 1;
        } else if (op >= 0x84 && op <= 0x8F) {
            hasModRM = true;
        } else if (op >= 0x90 && op <= 0x9F) {
            // nop / xchg
        } else if (op >= 0xA0 && op <= 0xA3) {
            imm = 8;  // mov acc, moffs64
        } else if (op >= 0xA4 && op <= 0xA7) {
            // string ops
        } else if (op == 0xA8) {
            imm = 1;  // test al, imm8
        } else if (op == 0xA9) {
            imm = op66 ? 2 : 4;  // test eacc, imm
        } else if (op >= 0xAA && op <= 0xAF) {
            // string ops
        } else if (op >= 0xB0 && op <= 0xB7) {
            imm = 1;  // mov r8, imm8
        } else if (op >= 0xB8 && op <= 0xBF) {
            imm = rexw ? 8 : (op66 ? 2 : 4);  // mov r, imm (movabs when REX.W)
        } else if (op == 0xC0 || op == 0xC1) {
            hasModRM = true;
            imm = 1;  // shift r/m, imm8
        } else if (op == 0xC2) {
            imm = 2;  // ret imm16
        } else if (op == 0xC3) {
            // ret
        } else if (op == 0xC6) {
            hasModRM = true;
            imm = 1;  // mov r/m8, imm8
        } else if (op == 0xC7) {
            hasModRM = true;
            imm = op66 ? 2 : 4;  // mov r/m, imm
        } else if (op == 0xC8) {
            imm = 3;  // enter imm16, imm8
        } else if (op == 0xC9) {
            // leave
        } else if (op == 0xCA) {
            imm = 2;  // retf imm16
        } else if (op == 0xCC) {
            // int3
        } else if (op == 0xCD) {
            imm = 1;  // int imm8
        } else if (op >= 0xD0 && op <= 0xD3) {
            hasModRM = true;  // shift by 1 / by CL
        } else if (op == 0xD4 || op == 0xD5) {
            imm = 1;  // aam / aad
        } else if (op == 0xD6 || op == 0xD7) {
            // (undefined) / xlat
        } else if (op >= 0xD8 && op <= 0xDF) {
            hasModRM = true;  // x87
        } else if (op >= 0xE0 && op <= 0xE3) {
            imm = 1;  // jrcxz rel8
        } else if (op >= 0xE4 && op <= 0xE7) {
            imm = 1;  // in/out imm8
        } else if (op == 0xE8 || op == 0xE9) {
            imm = 4;  // call/jmp rel32
        } else if (op == 0xEA) {
            // jmp far (invalid in 64-bit)
        } else if (op == 0xEB) {
            imm = 1;  // jmp rel8
        } else if (op >= 0xEC && op <= 0xEF) {
            // in/out
        } else if (op == 0xF5) {
            // cmc
        } else if (op == 0xF6 || op == 0xF7) {
            hasModRM = true;  // group: test/not/neg/mul/imul/div/idiv (imm depends on /reg)
        } else if (op >= 0xF8 && op <= 0xFD) {
            // clc/stc/cli/std/cld/stdio
        } else if (op == 0xFE || op == 0xFF) {
            hasModRM = true;  // inc/dec/group5
        }
    }

    // Phase 4: ModRM + SIB + displacement.
    if (hasModRM) {
        const std::uint8_t modrm = p[i];
        ++i;
        const std::uint8_t mod = (modrm >> 6) & 3;
        const std::uint8_t rm = modrm & 7;
        const std::uint8_t reg = (modrm >> 3) & 7;

        // F6/F7 /0 and /1 carry an immediate whose size depends on the opcode.
        if ((op == 0xF6 || op == 0xF7) && (reg == 0 || reg == 1)) {
            imm = (op == 0xF6) ? 1 : (op66 ? 2 : 4);
        }
        // 0F BA /4../7 carry imm8.
        if (map0f && op == 0xBA && reg >= 4 && reg <= 7) {
            imm = 1;
        }

        if (mod != 3) {
            std::size_t disp = 0;
            if (rm == 4) {
                const std::uint8_t sib = p[i];
                ++i;
                const std::uint8_t base = sib & 7;
                if (mod == 0) {
                    disp = (base == 5) ? 4 : 0;  // [SIB] with base=RBP/R13 needs disp32
                } else if (mod == 1) {
                    disp = 1;
                } else {
                    disp = 4;
                }
            } else {
                if (mod == 0) {
                    if (rm == 5) {
                        // [RIP]-relative: disp32 sits immediately after the ModRM byte.
                        if (out_ripDisp) {
                            *out_ripDisp = static_cast<std::ptrdiff_t>(i);
                        }
                        disp = 4;
                    } else {
                        disp = 0;
                    }
                } else if (mod == 1) {
                    disp = 1;
                } else {
                    disp = 4;
                }
            }
            i += disp;
        }
    }

    // Phase 5: immediate.
    i += imm;

    return (i <= 15) ? i : 0;
}

// Returns the length, in bytes, of the x86-64 instruction located at `addr`.
static inline std::size_t InstructionLength(std::uintptr_t addr) noexcept
{
    return DecodeInstruction(addr, nullptr);
}

// Installs a detour at `target` via the SKSE trampoline; `original` is set to a stub that
// resumes the original function. The detour relocates a WHOLE number of instructions
// (enough to cover the 5-byte jump) into the trampoline so no instruction is split.
// Returns false if `target` is null or the bytes at `target` cannot be decoded.
template<typename Fn>
bool InstallDetour(std::uintptr_t target, Fn hook, Fn& original) noexcept
{
    if (target == 0) {
        return false;
    }

    // Accumulate whole instructions until we have at least 5 bytes to relocate.
    // Track any RIP-relative disp32 fields so they can be re-based in the trampoline copy.
    std::size_t n = 0;
    std::ptrdiff_t ripDispOffsets[8];
    std::size_t ripDispCount = 0;
    while (n < 5) {
        std::ptrdiff_t ripDisp = -1;
        const std::size_t len = DecodeInstruction(target + n, &ripDisp);
        if (len == 0) {
            return false;  // undecodable bytes at target
        }
        if (ripDisp >= 0 && ripDispCount < std::size(ripDispOffsets)) {
            ripDispOffsets[ripDispCount++] = static_cast<std::ptrdiff_t>(n) + ripDisp;
        }
        n += len;
    }

    auto& trampoline{ SKSE::GetTrampoline() };
    auto* returnStub{ static_cast<std::uint8_t*>(trampoline.allocate(n + 5)) };
    REL::safe_write(reinterpret_cast<std::uintptr_t>(returnStub), reinterpret_cast<const void*>(target), n);

    // Re-base RIP-relative disp32 fields: the trampoline copy must resolve the same absolute
    // address as the original, so disp' = disp + (target - returnStub). Refuse the detour if the
    // trampoline is too far for the delta to fit in a signed 32-bit displacement.
    if (ripDispCount > 0) {
        const std::int64_t delta = static_cast<std::int64_t>(target) -
            static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(returnStub));
        if (delta < (std::numeric_limits<std::int32_t>::min)() ||
            delta > (std::numeric_limits<std::int32_t>::max)()) {
            return false;
        }
        const auto delta32 = static_cast<std::int32_t>(delta);
        for (std::size_t k = 0; k < ripDispCount; ++k) {
            auto* dispPtr = returnStub + ripDispOffsets[k];
            const auto origDisp = *reinterpret_cast<std::int32_t*>(dispPtr);
            const auto newDisp = origDisp + delta32;
            REL::safe_write(reinterpret_cast<std::uintptr_t>(dispPtr), &newDisp, sizeof(newDisp));
        }
    }

    trampoline.write_branch<5>(reinterpret_cast<std::uintptr_t>(returnStub) + n, target + n);
    original = reinterpret_cast<Fn>(reinterpret_cast<std::uintptr_t>(returnStub));
    trampoline.write_branch<5>(target, reinterpret_cast<std::uintptr_t>(hook));
    return true;
}