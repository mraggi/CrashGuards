#include "pch.h"

#include "SUPArrayGuard.hpp"

#include <Windows.h>
// wingdi.h defines ERROR as 0, which turns every REX::ERROR(...) into
// REX::0(...) -> C2589. CommonLibF4 does the same #undef wherever it has to
// include <Windows.h>; keep this immediately after the include.
#undef ERROR

#include <array>
#include <atomic>
#include <cstring>
#include <filesystem>

namespace SUPArrayGuard
{
namespace
{
// What goes wrong in the game, and why this helps: docs/SUPArrayGuard.md

constexpr const char* kModuleName = "SUP_F4SE.dll";

// Function entry RVA (SUP_F4SE.dll v0.8.0.0 / self-reported v0.7.8, the
// build this guard was written against).
constexpr std::uintptr_t kFuncRVA = 0x1F69F5;

// The two adjacent reads that misinterpret an inline LinkedRefChild as
// {array pointer, count}. Only the first (kSiteMovups) has actually been
// observed crashing (all three logs); the second is structurally
// identical -- same fake base, same out-of-bounds index, one dword further
// in -- and is watched for the same reason UtilityShaderGuard watches its
// six never-yet-crashed sibling sites: there is no reason it couldn't be
// the one to land on the unmapped page instead, some other session.
constexpr std::uintptr_t kSiteMovupsRVA = 0x1F6B42; // movups xmm1,[rcx+rax*8]
constexpr std::uintptr_t kSiteMovEaxRVA = 0x1F6B46; // mov eax,[rcx+rax*8+8]

// 15 whole, position-independent instructions from the function's entry --
// shadow-space arg homing plus the first four `push`es. None of them are
// RIP-relative and nothing branches into the middle of this span (a
// function prologue is only ever entered at its start), so replaying them
// verbatim in the call-through thunk is safe. Verified against the DLL
// shipped in "SUP F4SE AE" 0.8.0
// (md5 b061646b211e637bff640868b01c8cba).
constexpr std::size_t              kStolenLen = 15;
constexpr std::array<std::uint8_t, kStolenLen> kExpectedPrologue = {
  0x4C, 0x89, 0x4C, 0x24, 0x20, // mov [rsp+0x20], r9
  0x48, 0x89, 0x4C, 0x24, 0x08, // mov [rsp+0x8], rcx
  0x55,                         // push rbp
  0x56,                         // push rsi
  0x57,                         // push rdi
  0x41, 0x54,                   // push r12
};

using Func_t = void* (*)(void*, void*, void*, std::uint64_t);

Func_t g_original = nullptr;

Config           g_config {};
std::uintptr_t   g_moduleBase = 0;
std::uintptr_t   g_siteMovups = 0;
std::uintptr_t   g_siteMovEax = 0;

std::atomic_bool g_installed {false};
std::atomic<std::uint64_t> g_hits {0};
std::atomic<std::uint64_t> g_logged {0};

// Which site the filter matched, handed from the SEH filter to the handler.
// Thread-local because this runs from whatever job/VM thread dispatches the
// animation-graph event, and several can be in flight at once.
thread_local const char* t_matchedSite = nullptr;

bool ShouldLog(std::uint64_t a_hitIndex) noexcept
{
    if (g_config.logEveryHit) return true;
    if (a_hitIndex <= g_config.logFirstN) return true;
    const auto nth = g_config.logEveryNth;
    return nth != 0 && (a_hitIndex % nth) == 0;
}

// Only swallow the exact faults this guard exists for: an access violation
// at one of the two watched instructions in SUP_F4SE.dll. Anything else --
// a different address, a different exception entirely -- keeps propagating
// and still CTDs.
int Filter(std::uint32_t a_code, ::EXCEPTION_POINTERS* a_info) noexcept
{
    if (a_code != EXCEPTION_ACCESS_VIOLATION && a_code != EXCEPTION_IN_PAGE_ERROR) return EXCEPTION_CONTINUE_SEARCH;
    if (!a_info || !a_info->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;

    const auto rip = reinterpret_cast<std::uintptr_t>(a_info->ExceptionRecord->ExceptionAddress);
    if (rip == g_siteMovups)
    {
        t_matchedSite = "movups xmm1,[rcx+rax*8] (the observed crash)";
        return EXCEPTION_EXECUTE_HANDLER;
    }
    if (rip == g_siteMovEax)
    {
        t_matchedSite = "mov eax,[rcx+rax*8+8] (sibling read, not yet observed crashing)";
        return EXCEPTION_EXECUTE_HANDLER;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

__declspec(noinline) void Report(std::uintptr_t a_caller, std::uint64_t a_hitIndex, const char* a_site, void* a_refr, void* a_arg3, std::uint64_t a_index)
{
    g_logged.fetch_add(1, std::memory_order_relaxed);

    const auto callerOff = (g_moduleBase && a_caller > g_moduleBase) ? (a_caller - g_moduleBase) : 0;

    REX::WARN("[SUPArrayGuard] intercepted SUP_F4SE.dll ExtraLinkedRefChildren fault #{} at site '{}', "
              "SUP_F4SE.dll+{:X}: refr={:X} arg3={:X} index={} -- returned \"not found\" instead of crashing.",
              a_hitIndex,
              a_site,
              callerOff,
              reinterpret_cast<std::uintptr_t>(a_refr),
              reinterpret_cast<std::uintptr_t>(a_arg3),
              a_index);
}

void* Hooked(void* a_out, void* a_refr, void* a_arg3, std::uint64_t a_index) noexcept
{
    const auto caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
    __try
    {
        return g_original(a_out, a_refr, a_arg3, a_index);
    }
    __except (Filter(GetExceptionCode(), GetExceptionInformation()))
    {
        const auto hit = g_hits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ShouldLog(hit)) Report(caller, hit, t_matchedSite ? t_matchedSite : "?", a_refr, a_arg3, a_index);

        // Matches the function's own "nothing found" exit -- see the analysis
        // above: a_out is already fully initialised to that state by the time
        // either watched instruction could run.
        return a_out;
    }
}

// Call-through thunk: replay the stolen prologue, then an absolute
// (distance-independent) jump back to target+kStolenLen. Same shape as the
// sibling guards' BuildThunk, except the jump-back is also absolute -- a
// rel32 jmp could not be assumed to reach from wherever CommonLibF4's
// Fallout4.exe-proximate trampoline pool happens to land relative to a
// third-party DLL loaded far away in the address space.
void* BuildThunk(std::uintptr_t a_target)
{
    constexpr std::size_t thunkSize = kStolenLen + 14;

    auto* mem = static_cast<std::uint8_t*>(REL::GetTrampoline().allocate(thunkSize));
    if (!mem) return nullptr;

    std::size_t at = 0;
    std::memcpy(mem, kExpectedPrologue.data(), kStolenLen);
    at += kStolenLen;

    mem[at++] = 0xFF; // jmp qword ptr [rip+0]
    mem[at++] = 0x25;
    mem[at++] = 0x00;
    mem[at++] = 0x00;
    mem[at++] = 0x00;
    mem[at++] = 0x00;

    const std::uint64_t resume = a_target + kStolenLen;
    std::memcpy(mem + at, &resume, sizeof(resume));

    return mem;
}

// Overwrites a_target with a 14-byte absolute `jmp [rip+0]` to a_hook,
// padding the remaining stolen bytes with NOP. Distance-independent: unlike
// CommonLibF4's write_jmp<N> (a 5-byte rel32, built for hooking
// Fallout4.exe from its own nearby trampoline pool), this works no matter
// how far apart SUP_F4SE.dll and this guard's own DLL happen to load.
bool WriteAbsoluteJmp(std::uintptr_t a_target, std::uintptr_t a_hook)
{
    std::uint8_t patch[kStolenLen];
    std::size_t  at = 0;
    patch[at++] = 0xFF;
    patch[at++] = 0x25;
    patch[at++] = 0x00;
    patch[at++] = 0x00;
    patch[at++] = 0x00;
    patch[at++] = 0x00;
    std::memcpy(patch + at, &a_hook, sizeof(a_hook));
    at += sizeof(a_hook);
    while (at < kStolenLen) patch[at++] = 0x90; // NOP filler, unreachable after the jmp

    auto* addr = reinterpret_cast<void*>(a_target);
    DWORD oldProtect = 0;
    if (!::VirtualProtect(addr, kStolenLen, PAGE_EXECUTE_READWRITE, &oldProtect)) return false;
    std::memcpy(addr, patch, kStolenLen);
    DWORD ignored = 0;
    ::VirtualProtect(addr, kStolenLen, oldProtect, &ignored);
    ::FlushInstructionCache(::GetCurrentProcess(), addr, kStolenLen);
    return true;
}
} // namespace

// ---------------------------------------------------------------------------

void LoadConfig()
{
    const std::filesystem::path ini {"Data\\F4SE\\Plugins\\CrashGuards.ini"};
    if (!std::filesystem::exists(ini))
    {
        REX::INFO("[SUPArrayGuard] no SUPArrayGuard.ini found -- using defaults (guard enabled).");
        return;
    }

    const auto path = ini.string();
    const auto readBool = [&](const char* key, bool fallback) {
        char out[64] {};
        ::GetPrivateProfileStringA("SUPArrayGuard", key, fallback ? "true" : "false", out, sizeof(out), path.c_str());
        return out[0] == 't' || out[0] == 'T' || out[0] == '1';
    };
    const auto readU32 = [&](const char* key, std::uint32_t fallback) {
        return static_cast<std::uint32_t>(::GetPrivateProfileIntA("SUPArrayGuard", key, static_cast<INT>(fallback), path.c_str()));
    };

    g_config.enabled = readBool("bEnabled", g_config.enabled);
    g_config.logEveryHit = readBool("bLogEveryHit", g_config.logEveryHit);
    g_config.logFirstN = readU32("uLogFirstN", g_config.logFirstN);
    g_config.logEveryNth = readU32("uLogEveryNth", g_config.logEveryNth);

    REX::INFO("[SUPArrayGuard] config: bEnabled={}, bLogEveryHit={}, uLogFirstN={}, uLogEveryNth={}",
              g_config.enabled,
              g_config.logEveryHit,
              g_config.logFirstN,
              g_config.logEveryNth);
}

const Config& GetConfig() { return g_config; }

std::uint64_t InterceptCount() { return g_hits.load(std::memory_order_relaxed); }

bool Install()
{
    if (g_installed.load(std::memory_order_acquire)) return true;

    if (!g_config.enabled)
    {
        REX::WARN("[SUPArrayGuard] bEnabled=false in SUPArrayGuard.ini -- guard NOT installed, this crash will happen as usual.");
        return false;
    }

    const auto module = ::GetModuleHandleA(kModuleName);
    if (!module)
    {
        REX::INFO("[SUPArrayGuard] {} is not loaded -- nothing to guard this session.", kModuleName);
        return false;
    }

    g_moduleBase = reinterpret_cast<std::uintptr_t>(module);
    const auto target = g_moduleBase + kFuncRVA;

    // Refuse to patch anything that is not byte-for-byte the prologue
    // analysed above. A wrong overwrite here would corrupt whatever
    // SUP_F4SE feature this function serves for the whole session;
    // declining to install merely leaves the user where they were (this
    // exact crash, unguarded).
    if (std::memcmp(reinterpret_cast<const void*>(target), kExpectedPrologue.data(), kStolenLen) != 0)
    {
        const auto* got = reinterpret_cast<const std::uint8_t*>(target);
        REX::ERROR("[SUPArrayGuard] {}+{:X} does not start with the expected prologue bytes -- either this is a different "
                   "SUP_F4SE.dll build than the one this guard was written against (v0.8.0.0 / self-reported "
                   "v0.7.8), or another plugin hooked it first. NOT patching. First bytes "
                   "found: {:02X} {:02X} {:02X} {:02X} {:02X} {:02X}",
                   kModuleName,
                   kFuncRVA,
                   got[0],
                   got[1],
                   got[2],
                   got[3],
                   got[4],
                   got[5]);
        return false;
    }

    g_siteMovups = g_moduleBase + kSiteMovupsRVA;
    g_siteMovEax = g_moduleBase + kSiteMovEaxRVA;

    g_original = reinterpret_cast<Func_t>(BuildThunk(target));
    if (!g_original)
    {
        REX::ERROR("[SUPArrayGuard] failed to allocate the call-through thunk. Guard NOT installed.");
        return false;
    }

    if (!WriteAbsoluteJmp(target, reinterpret_cast<std::uintptr_t>(&Hooked)))
    {
        REX::ERROR("[SUPArrayGuard] VirtualProtect failed on {}+{:X}. Guard NOT installed.", kModuleName, kFuncRVA);
        g_original = nullptr;
        return false;
    }

    g_installed.store(true, std::memory_order_release);

    REX::INFO("[SUPArrayGuard] guard installed on {}+{:X} (module base {:X}), watching {}+{:X} and {}+{:X}.",
              kModuleName,
              kFuncRVA,
              g_moduleBase,
              kModuleName,
              kSiteMovupsRVA,
              kModuleName,
              kSiteMovEaxRVA);
    return true;
}

void LogSummary(const char* a_reason)
{
    const auto hits = g_hits.load(std::memory_order_relaxed);
    if (hits == 0)
    {
        REX::INFO("[SUPArrayGuard] [{}] still zero faults intercepted (guard active, nothing to catch).", a_reason);
        return;
    }

    REX::WARN("[SUPArrayGuard] [{}] SUP_F4SE ExtraLinkedRefChildren reader: {} fault(s) intercepted this session ({} logged in "
              "detail). Each would have been a hard CTD.",
              a_reason,
              hits,
              g_logged.load(std::memory_order_relaxed));
}
} // namespace SUPArrayGuard
