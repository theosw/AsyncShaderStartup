#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace asyncshader::detour
{
    inline constexpr std::size_t kTrampolineSlotBytes = 64;
    inline constexpr std::size_t kMaxPrologueBytes = 16;
    inline constexpr std::size_t kRelayOffset = 32;

    inline bool IsReadableMemory(const void* addr, std::size_t bytes) noexcept
    {
        if (!addr || bytes == 0) return false;
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(addr, &mbi, sizeof(mbi)) == 0) return false;
        if (mbi.State != MEM_COMMIT) return false;
        const DWORD prot = mbi.Protect & 0xFFu;
        const bool readable =
            prot == PAGE_READONLY || prot == PAGE_READWRITE ||
            prot == PAGE_WRITECOPY || prot == PAGE_EXECUTE_READ ||
            prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY;
        if (!readable || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
        const std::uintptr_t start = reinterpret_cast<std::uintptr_t>(addr);
        const std::uintptr_t regionEnd = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        return start <= regionEnd && bytes <= (regionEnd - start);
    }

    // Atomically replaces the first 8 bytes of dst using LOCK CMPXCHG8B/64 so concurrent threads
    // observe either the complete old instruction sequence or the complete new E9 rel32 jump.
    inline void AtomicWriteBytes8(std::uint8_t* dst, const std::uint8_t (&newBytes)[8]) noexcept
    {
        auto* dst64 = reinterpret_cast<volatile LONG64*>(dst);
        LONG64 expected = 0;
        LONG64 desired = 0;
        std::memcpy(&expected, dst, 8);
        std::memcpy(&desired, newBytes, 8);
        for (;;) {
            const LONG64 prev = InterlockedCompareExchange64(dst64, desired, expected);
            if (prev == expected) break;
            expected = prev;
        }
    }

    // Allocates an executable 4 KiB page within rel32 jump distance of targetAddr using VirtualQuery.
    inline std::uint8_t* AllocNearbyPage(std::uintptr_t targetAddr) noexcept
    {
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        const std::uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000u;
        const std::uintptr_t minAddr = reinterpret_cast<std::uintptr_t>(si.lpMinimumApplicationAddress);
        const std::uintptr_t maxAddr = reinterpret_cast<std::uintptr_t>(si.lpMaximumApplicationAddress);

        constexpr std::uintptr_t kMaxDist = 0x70000000ull;  // 1.75 GiB, well inside +/-2 GiB rel32
        const std::uintptr_t loBound = (targetAddr > kMaxDist) ? (targetAddr - kMaxDist) : minAddr;
        const std::uintptr_t hiBound = (maxAddr - targetAddr > kMaxDist) ? (targetAddr + kMaxDist) : maxAddr;

        auto tryRange = [&](std::uintptr_t start, std::uintptr_t end) -> std::uint8_t* {
            std::uintptr_t cur = (start + gran - 1) & ~(gran - 1);
            while (cur < end) {
                MEMORY_BASIC_INFORMATION mbi{};
                if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0) {
                    break;
                }
                const std::uintptr_t regionEnd =
                    reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
                if (mbi.State == MEM_FREE) {
                    const std::uintptr_t cand = (cur + gran - 1) & ~(gran - 1);
                    if (cand < regionEnd && cand < end) {
                        void* p = VirtualAlloc(
                            reinterpret_cast<void*>(cand), 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
                        if (p) {
                            const std::intptr_t delta =
                                reinterpret_cast<std::intptr_t>(p) - static_cast<std::intptr_t>(targetAddr);
                            if (delta > -0x78000000ll && delta < 0x78000000ll) {
                                return static_cast<std::uint8_t*>(p);
                            }
                            VirtualFree(p, 0, MEM_RELEASE);
                        }
                    }
                }
                if (regionEnd <= cur) break;
                cur = (regionEnd + gran - 1) & ~(gran - 1);
            }
            return nullptr;
        };

        if (auto* p = tryRange(targetAddr + gran, hiBound)) return p;
        return tryRange(loBound, targetAddr > gran ? targetAddr - gran : 0);
    }

    inline std::uint8_t* WriteAbsJump(std::uint8_t* slot, void* target) noexcept
    {
        // jmp qword ptr [rip + 0]; dq target  (14 bytes)
        slot[0] = 0xFF;
        slot[1] = 0x25;
        std::memset(slot + 2, 0, 4);
        const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(target);
        std::memcpy(slot + 6, &addr, 8);
        return slot;
    }

    // Decodes standard non-RIP-relative MSVC / Windows SDK x64 prologue instructions until >= 5 bytes.
    // Returns 0 if any instruction is unsupported or would exceed kMaxPrologueBytes (16 bytes).
    inline std::size_t ScanSafePrologueLen(const std::uint8_t* p, std::size_t maxAvail = 32) noexcept
    {
        if (!p || maxAvail < 5) return 0;
        std::size_t off = 0;
        while (off < 5 && off < kMaxPrologueBytes && off < maxAvail) {
            const std::uint8_t b0 = p[off];
            // 1-byte nop
            if (b0 == 0x90) {
                off += 1;
                continue;
            }
            // 2-byte nop (66 90)
            if (b0 == 0x66 && off + 1 < maxAvail && p[off + 1] == 0x90) {
                off += 2;
                continue;
            }
            // 1-byte push r64 (50..57)
            if (b0 >= 0x50 && b0 <= 0x57) {
                off += 1;
                continue;
            }
            // REX push r64: 40/41 50..57
            if ((b0 == 0x40 || b0 == 0x41) && off + 1 < maxAvail &&
                p[off + 1] >= 0x50 && p[off + 1] <= 0x57) {
                off += 2;
                continue;
            }
            // mov [rax+disp8], r64 (e.g. 48 89 58 10 after 48 8B C4 mov rax, rsp) (4 bytes)
            if ((b0 == 0x48 || b0 == 0x4C) && off + 3 < maxAvail &&
                (p[off + 1] == 0x89 || p[off + 1] == 0x8B) &&
                (p[off + 2] & 0xC7) == 0x40) {
                off += 4;
                continue;
            }
            // mov [rsp+disp8], r64 / mov r64, [rsp+disp8] / lea r64, [rsp+disp8] (5 bytes)
            if ((b0 == 0x48 || b0 == 0x4C) && off + 4 < maxAvail &&
                (p[off + 1] == 0x89 || p[off + 1] == 0x8B || p[off + 1] == 0x8D) &&
                (p[off + 2] & 0xC7) == 0x44 && p[off + 3] == 0x24) {
                off += 5;
                continue;
            }
            // mov [rsp+disp32], r64 / mov r64, [rsp+disp32] / lea r64, [rsp+disp32] (8 bytes)
            if ((b0 == 0x48 || b0 == 0x4C) && off + 7 < maxAvail &&
                (p[off + 1] == 0x89 || p[off + 1] == 0x8B || p[off + 1] == 0x8D) &&
                (p[off + 2] & 0xC7) == 0x84 && p[off + 3] == 0x24) {
                off += 8;
                continue;
            }
            // sub rsp, imm8: 48 83 EC imm8 (4 bytes)
            if (b0 == 0x48 && off + 3 < maxAvail && p[off + 1] == 0x83 && p[off + 2] == 0xEC) {
                off += 4;
                continue;
            }
            // sub rsp, imm32: 48 81 EC imm32 (7 bytes)
            if (b0 == 0x48 && off + 6 < maxAvail && p[off + 1] == 0x81 && p[off + 2] == 0xEC) {
                off += 7;
                continue;
            }
            // mov/xor r32, r32 (mod=11): 8B/89/33/31 modrm (2 bytes)
            if ((b0 == 0x8B || b0 == 0x89 || b0 == 0x33 || b0 == 0x31) &&
                off + 1 < maxAvail && (p[off + 1] & 0xC0) == 0xC0) {
                off += 2;
                continue;
            }
            // REX mov/xor r32, r32 (mod=11): 41/44/45 8B/89/33/31 modrm (3 bytes)
            if ((b0 == 0x41 || b0 == 0x44 || b0 == 0x45) && off + 2 < maxAvail &&
                (p[off + 1] == 0x8B || p[off + 1] == 0x89 || p[off + 1] == 0x33 || p[off + 1] == 0x31) &&
                (p[off + 2] & 0xC0) == 0xC0) {
                off += 3;
                continue;
            }
            // REX.W mov/xor r64, r64 (mod=11): 48/49/4C/4D 8B/89/33/31 modrm (3 bytes)
            if ((b0 == 0x48 || b0 == 0x49 || b0 == 0x4C || b0 == 0x4D) && off + 2 < maxAvail &&
                (p[off + 1] == 0x8B || p[off + 1] == 0x89 || p[off + 1] == 0x33 || p[off + 1] == 0x31) &&
                (p[off + 2] & 0xC0) == 0xC0) {
                off += 3;
                continue;
            }
            return 0;
        }
        return (off >= 5 && off <= kMaxPrologueBytes) ? off : 0;
    }

    struct DetourResult
    {
        bool ok = false;
        bool chainedExisting = false;
        std::uintptr_t chainedTarget = 0;
        std::size_t patchLen = 0;
        std::uint8_t savedBytes[kMaxPrologueBytes]{};
        std::string error;
    };

    // Installs a 5-byte E9 rel32 detour at fnPtr using a 64-byte trampoline slot in a nearby page.
    // Uses atomic 8-byte LOCK CMPXCHG for the E9 jump transition so concurrent callers never execute torn bytes.
    template <typename Fn>
    inline DetourResult InstallExportDetour(void* fnPtr, Fn hookFn, Fn& outOrig, std::uint8_t* trampSlot)
    {
        DetourResult res{};
        if (!fnPtr || !trampSlot) {
            res.error = "null target or trampoline";
            return res;
        }

        const auto addr = reinterpret_cast<std::uintptr_t>(fnPtr);
        auto* dst = reinterpret_cast<std::uint8_t*>(addr);
        if (!IsReadableMemory(dst, 16)) {
            res.error = "target address not readable";
            return res;
        }

        // Case 1: Chain cleanly onto an existing 5-byte E9 rel32 hook.
        if (dst[0] == 0xE9) {
            std::int32_t oldRel = 0;
            std::memcpy(&oldRel, dst + 1, 4);
            const std::uintptr_t oldTarget = addr + 5 + static_cast<std::intptr_t>(oldRel);
            outOrig = reinterpret_cast<Fn>(oldTarget);

            WriteAbsJump(trampSlot + kRelayOffset, reinterpret_cast<void*>(hookFn));
            FlushInstructionCache(GetCurrentProcess(), trampSlot, kTrampolineSlotBytes);

            const std::intptr_t newRel =
                reinterpret_cast<std::intptr_t>(trampSlot + kRelayOffset) - static_cast<std::intptr_t>(addr + 5);
            if (newRel < INT32_MIN || newRel > INT32_MAX) {
                res.error = "chained E9 relay out of rel32 range";
                return res;
            }
            std::memcpy(res.savedBytes, dst, 5);
            std::uint8_t patch8[8]{};
            std::memcpy(patch8, dst, 8);
            const std::int32_t r32 = static_cast<std::int32_t>(newRel);
            std::memcpy(patch8 + 1, &r32, 4);

            DWORD oldProt = 0;
            if (!VirtualProtect(dst, 8, PAGE_EXECUTE_READWRITE, &oldProt)) {
                res.error = "VirtualProtect failed on E9 target";
                return res;
            }
            AtomicWriteBytes8(dst, patch8);
            DWORD ignored = 0;
            VirtualProtect(dst, 8, oldProt, &ignored);
            FlushInstructionCache(GetCurrentProcess(), dst, 8);

            res.ok = true;
            res.chainedExisting = true;
            res.chainedTarget = oldTarget;
            res.patchLen = 5;
            return res;
        }

        // Case 2: Chain cleanly onto an existing 6-byte FF 25 [rip+disp32] indirect jump hook.
        if (dst[0] == 0xFF && dst[1] == 0x25) {
            std::int32_t disp = 0;
            std::memcpy(&disp, dst + 2, 4);
            const std::uintptr_t ptrAddr = addr + 6 + static_cast<std::intptr_t>(disp);
            if (!IsReadableMemory(reinterpret_cast<const void*>(ptrAddr), sizeof(void*))) {
                res.error = "FF 25 target pointer unreadable";
                return res;
            }
            void* oldTargetPtr = nullptr;
            std::memcpy(&oldTargetPtr, reinterpret_cast<const void*>(ptrAddr), sizeof(void*));
            if (!oldTargetPtr) {
                res.error = "FF 25 target pointer is null";
                return res;
            }
            outOrig = reinterpret_cast<Fn>(oldTargetPtr);

            WriteAbsJump(trampSlot + kRelayOffset, reinterpret_cast<void*>(hookFn));
            FlushInstructionCache(GetCurrentProcess(), trampSlot, kTrampolineSlotBytes);

            const std::intptr_t newRel =
                reinterpret_cast<std::intptr_t>(trampSlot + kRelayOffset) - static_cast<std::intptr_t>(addr + 5);
            if (newRel < INT32_MIN || newRel > INT32_MAX) {
                res.error = "chained FF 25 relay out of rel32 range";
                return res;
            }
            std::memcpy(res.savedBytes, dst, 6);
            std::uint8_t patch8[8]{};
            std::memcpy(patch8, dst, 8);
            patch8[0] = 0xE9;
            const std::int32_t r32 = static_cast<std::int32_t>(newRel);
            std::memcpy(patch8 + 1, &r32, 4);
            patch8[5] = 0x90;

            DWORD oldProt = 0;
            if (!VirtualProtect(dst, 8, PAGE_EXECUTE_READWRITE, &oldProt)) {
                res.error = "VirtualProtect failed on FF 25 target";
                return res;
            }
            AtomicWriteBytes8(dst, patch8);
            DWORD ignored = 0;
            VirtualProtect(dst, 8, oldProt, &ignored);
            FlushInstructionCache(GetCurrentProcess(), dst, 8);

            res.ok = true;
            res.chainedExisting = true;
            res.chainedTarget = reinterpret_cast<std::uintptr_t>(oldTargetPtr);
            res.patchLen = 6;
            return res;
        }

        // Case 3: Clean prologue detour.
        const std::size_t patchLen = ScanSafePrologueLen(dst);
        if (patchLen == 0) {
            char buf[96]{};
            std::snprintf(buf, sizeof(buf), "unsupported prologue (%02X %02X %02X %02X %02X %02X)",
                          dst[0], dst[1], dst[2], dst[3], dst[4], dst[5]);
            res.error = buf;
            return res;
        }

        std::memcpy(res.savedBytes, dst, patchLen);
        std::memcpy(trampSlot, dst, patchLen);
        WriteAbsJump(trampSlot + patchLen, reinterpret_cast<void*>(addr + patchLen));
        WriteAbsJump(trampSlot + kRelayOffset, reinterpret_cast<void*>(hookFn));
        FlushInstructionCache(GetCurrentProcess(), trampSlot, kTrampolineSlotBytes);

        const std::intptr_t rel =
            reinterpret_cast<std::intptr_t>(trampSlot + kRelayOffset) - static_cast<std::intptr_t>(addr + 5);
        if (rel < INT32_MIN || rel > INT32_MAX) {
            res.error = "relay out of rel32 range";
            return res;
        }

        outOrig = reinterpret_cast<Fn>(trampSlot);
        const std::size_t protLen = patchLen < 8 ? 8 : patchLen;
        std::uint8_t patch8[8]{};
        std::memcpy(patch8, dst, 8);
        patch8[0] = 0xE9;
        const std::int32_t r32 = static_cast<std::int32_t>(rel);
        std::memcpy(patch8 + 1, &r32, 4);
        for (std::size_t i = 5; i < patchLen && i < 8; ++i) patch8[i] = 0x90;

        DWORD oldProt = 0;
        if (!VirtualProtect(dst, protLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
            res.error = "VirtualProtect failed on prologue target";
            return res;
        }
        AtomicWriteBytes8(dst, patch8);
        for (std::size_t i = 8; i < patchLen; ++i) dst[i] = 0x90;
        DWORD ignored = 0;
        VirtualProtect(dst, protLen, oldProt, &ignored);
        FlushInstructionCache(GetCurrentProcess(), dst, protLen);

        res.ok = true;
        res.patchLen = patchLen;
        return res;
    }

    inline void SealTrampolinePage(std::uint8_t* page) noexcept
    {
        if (!page) return;
        DWORD oldProt = 0;
        VirtualProtect(page, 4096, PAGE_EXECUTE_READ, &oldProt);
    }
}  // namespace asyncshader::detour
