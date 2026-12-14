#pragma once

#include <cstdint>
#include <cstring>

// Installs a detour at `target` via the SKSE trampoline; `original` is set to a stub that
// resumes the original function. Returns false if `target` is null.
template<typename Fn>
bool InstallDetour(std::uintptr_t target, Fn hook, Fn& original) noexcept
{
    if (target == 0) {
        return false;
    }
    std::uint8_t relocated[5];
    std::memcpy(relocated, reinterpret_cast<void*>(target), sizeof(relocated));
    auto& trampoline{ SKSE::GetTrampoline() };
    auto* returnStub{ static_cast<std::uint8_t*>(trampoline.allocate(5 + 5)) };
    REL::safe_write(reinterpret_cast<std::uintptr_t>(returnStub), relocated, sizeof(relocated));
    trampoline.write_branch<5>(reinterpret_cast<std::uintptr_t>(returnStub) + 5, target + 5);
    original = reinterpret_cast<Fn>(reinterpret_cast<std::uintptr_t>(returnStub));
    trampoline.write_branch<5>(target, reinterpret_cast<std::uintptr_t>(hook));
    return true;
}