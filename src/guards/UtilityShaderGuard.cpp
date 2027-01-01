#include "pch.h"

#include "UtilityShaderGuard.hpp"

#include <Windows.h>
// wingdi.h defines ERROR as 0, which turns every REX::ERROR(...) into
// REX::0(...) -> C2589. CommonLibF4 does the same #undef wherever it has to
// include <Windows.h>; keep this immediately after the include.
#undef ERROR

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <intrin.h>

namespace UtilityShaderGuard
{
namespace
{
// What goes wrong in the game, and why this helps: docs/UtilityShaderGuard.md

constexpr std::uint64_t kSetupGeometryID = 2319078;

// `mov [rsp+0x8], rbx` -- one whole, position-independent instruction, 5
// bytes, replayable in the call-through thunk. Verified against 1.11.221.
constexpr std::uint8_t kExpectedPrologue[5] = {0x48, 0x89, 0x5C, 0x24, 0x08};

// The seven unguarded-cache-miss dereference sites described above. Each
// offset is checked against its own expected bytes at install time (see
// ValidateSites): a site whose bytes don't match on some other runtime is
// simply left out of the watched set rather than aborting the whole guard --
// unlike the prologue, getting one of these wrong only means "one recovery
// path is unavailable", never a bad write, since nothing is ever patched at
// these addresses.
struct GuardSite
{
    std::uint64_t              offset; // from the function start
    std::array<std::uint8_t, 5> bytes;
    std::uint8_t                len;
    const char*                 label;
};

constexpr std::size_t kSiteCount = 7;
constexpr GuardSite   kSites[kSiteCount] = {
  {0x5DA, {0x0F, 0xB6, 0x58, 0x58, 0x00}, 4, "table2/rax +0x58 (the observed crash)"},
  {0x277, {0x41, 0x0F, 0xB6, 0x5D, 0x68}, 5, "table1/r13 +0x68"},
  {0x3BE, {0x41, 0x0F, 0xB6, 0x45, 0x6E}, 5, "table1/r13 +0x6e"},
  {0x3FC, {0x41, 0x0F, 0xB6, 0x45, 0x73}, 5, "table1/r13 +0x73"},
  {0x42D, {0x41, 0x0F, 0xB6, 0x5D, 0x74}, 5, "table1/r13 +0x74"},
  {0x4F5, {0x41, 0x0F, 0xB6, 0x45, 0x70}, 5, "table1/r13 +0x70"},
  {0x547, {0x41, 0x0F, 0xB6, 0x45, 0x71}, 5, "table1/r13 +0x71"},
};

using SetupGeometry_t = void* (*)(void*, void*);

SetupGeometry_t g_original = nullptr;

Config         g_config {};
std::uintptr_t g_gameBase = 0;

std::array<std::uintptr_t, kSiteCount> g_siteAddr {};
std::array<bool, kSiteCount>           g_siteActive {};

std::atomic_bool g_installed {false};
std::atomic<std::uint64_t> g_hits {0};
std::atomic<std::uint64_t> g_logged {0};

// Which site (index into kSites) the filter matched, handed from the SEH
// filter to the handler. Thread-local because shadow-map registration jobs
// run on several BSJobs worker threads at once.
thread_local std::size_t t_matchedSite = kSiteCount;

bool ShouldLog(std::uint64_t a_hitIndex) noexcept
{
    if (g_config.logEveryHit) return true;
    if (a_hitIndex <= g_config.logFirstN) return true;
    const auto nth = g_config.logEveryNth;
    return nth != 0 && (a_hitIndex % nth) == 0;
}

// Only swallow the exact faults this guard exists for: an access violation at
// one of the seven watched instructions. Anything else -- a different
// address in this function, a different exception entirely -- keeps
// propagating and still CTDs. See "exact addresses, not a range" above for
// why that precision matters here.
int Filter(std::uint32_t a_code, ::EXCEPTION_POINTERS* a_info) noexcept
{
    if (a_code != EXCEPTION_ACCESS_VIOLATION && a_code != EXCEPTION_IN_PAGE_ERROR) return EXCEPTION_CONTINUE_SEARCH;
    if (!a_info || !a_info->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;

    const auto rip = reinterpret_cast<std::uintptr_t>(a_info->ExceptionRecord->ExceptionAddress);
    for (std::size_t i = 0; i < kSiteCount; ++i)
    {
        if (g_siteActive[i] && rip == g_siteAddr[i])
        {
            t_matchedSite = i;
            return EXCEPTION_EXECUTE_HANDLER;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// Only called on the (rare-to-frequent, see the comment above) intercepted
// path, never on the fast path.
__declspec(noinline) void Report(std::uintptr_t a_caller, std::uint64_t a_hitIndex, std::size_t a_site)
{
    g_logged.fetch_add(1, std::memory_order_relaxed);

    const auto callerOff = (g_gameBase && a_caller > g_gameBase) ? (a_caller - g_gameBase) : 0;
    const auto* label = (a_site < kSiteCount) ? kSites[a_site].label : "?";

    REX::WARN("[UtilityShaderGuard] intercepted BSUtilityShader::SetupGeometry fault #{} at site '{}' (null cached material entry), "
              "returned null to caller Fallout4.exe+{:X} instead of crashing.",
              a_hitIndex,
              label,
              callerOff);
}

void* Hooked_SetupGeometry(void* a_this, void* a_pass) noexcept
{
    const auto caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
    __try
    {
        return g_original(a_this, a_pass);
    }
    __except (Filter(GetExceptionCode(), GetExceptionInformation()))
    {
        const auto hit = g_hits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ShouldLog(hit)) Report(caller, hit, t_matchedSite);

        // Matches the function's own "this flag combination doesn't apply"
        // exit (+0x223AED3, xor eax,eax) -- see the analysis above.
        return nullptr;
    }
}

// Call-through thunk: replay the stolen prologue, then an absolute jump back
// to target+5. Same technique as the sibling guards' BuildThunk.
void* BuildThunk(std::uintptr_t a_target)
{
    constexpr std::size_t thunkSize = sizeof(kExpectedPrologue) + 6 + 8;

    auto* mem = static_cast<std::uint8_t*>(REL::GetTrampoline().allocate(thunkSize));
    if (!mem) return nullptr;

    std::size_t at = 0;
    std::memcpy(mem, kExpectedPrologue, sizeof(kExpectedPrologue));
    at += sizeof(kExpectedPrologue);

    mem[at++] = 0xFF; // jmp qword ptr [rip+0]
    mem[at++] = 0x25;
    mem[at++] = 0x00;
    mem[at++] = 0x00;
    mem[at++] = 0x00;
    mem[at++] = 0x00;

    const std::uint64_t resume = a_target + sizeof(kExpectedPrologue);
    std::memcpy(mem + at, &resume, sizeof(resume));

    return mem;
}

// Checks each guard site's expected bytes against the live binary and
// activates only the ones that match. Never refuses the guard as a whole --
// unlike the prologue we overwrite, a mismatch here just means "don't watch
// this address", which is always safe.
void ValidateSites(std::uintptr_t a_target, std::uintptr_t a_offset)
{
    for (std::size_t i = 0; i < kSiteCount; ++i)
    {
        const auto& site = kSites[i];
        const auto  addr = a_target + site.offset;
        g_siteAddr[i] = addr;

        if (std::memcmp(reinterpret_cast<const void*>(addr), site.bytes.data(), site.len) == 0)
        {
            g_siteActive[i] = true;
        }
        else
        {
            g_siteActive[i] = false;
            REX::WARN("[UtilityShaderGuard] guard site '{}' at Fallout4.exe+{:X} does not match its expected bytes on this runtime -- "
                      "NOT watching it (the other sites are unaffected).",
                      site.label,
                      a_offset + site.offset);
        }
    }
}
} // namespace

// ---------------------------------------------------------------------------

void LoadConfig()
{
    const std::filesystem::path ini {"Data\\F4SE\\Plugins\\CrashGuards.ini"};
    if (!std::filesystem::exists(ini))
    {
        REX::INFO("[UtilityShaderGuard] no UtilityShaderGuard.ini found -- using defaults (guard enabled).");
        return;
    }

    const auto path = ini.string();
    const auto readBool = [&](const char* key, bool fallback) {
        char out[64] {};
        ::GetPrivateProfileStringA("UtilityShaderGuard", key, fallback ? "true" : "false", out, sizeof(out), path.c_str());
        return out[0] == 't' || out[0] == 'T' || out[0] == '1';
    };
    const auto readU32 = [&](const char* key, std::uint32_t fallback) {
        return static_cast<std::uint32_t>(::GetPrivateProfileIntA("UtilityShaderGuard", key, static_cast<INT>(fallback), path.c_str()));
    };

    g_config.enabled = readBool("bEnabled", g_config.enabled);
    g_config.logEveryHit = readBool("bLogEveryHit", g_config.logEveryHit);
    g_config.logFirstN = readU32("uLogFirstN", g_config.logFirstN);
    g_config.logEveryNth = readU32("uLogEveryNth", g_config.logEveryNth);

    REX::INFO("[UtilityShaderGuard] config: bEnabled={}, bLogEveryHit={}, uLogFirstN={}, uLogEveryNth={}",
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
        REX::WARN("[UtilityShaderGuard] bEnabled=false in UtilityShaderGuard.ini -- guard NOT installed, this crash will happen as usual.");
        return false;
    }

    const REL::ID id {kSetupGeometryID};
    const auto    offset = id.offset();
    const auto    target = id.address();

    g_gameBase = target - offset;

    // Refuse to patch anything that is not byte-for-byte the prologue analysed
    // above. A wrong 5-byte overwrite here would corrupt shadow-map rendering
    // for the whole session; declining to install merely leaves the user
    // where they were.
    if (std::memcmp(reinterpret_cast<const void*>(target), kExpectedPrologue, sizeof(kExpectedPrologue)) != 0)
    {
        const auto* got = reinterpret_cast<const std::uint8_t*>(target);
        REX::ERROR("[UtilityShaderGuard] BSUtilityShader::SetupGeometry at Fallout4.exe+{:X} does not start with the expected bytes "
                   "48 89 5C 24 08 (found {:02X} {:02X} {:02X} {:02X} {:02X}). Either another plugin hooked it "
                   "first, or this runtime's layout differs from the one this guard was built against. "
                   "NOT patching.",
                   offset,
                   got[0],
                   got[1],
                   got[2],
                   got[3],
                   got[4]);
        return false;
    }

    ValidateSites(target, offset);

    g_original = reinterpret_cast<SetupGeometry_t>(BuildThunk(target));
    if (!g_original)
    {
        REX::ERROR("[UtilityShaderGuard] failed to allocate the call-through thunk. Guard NOT installed.");
        return false;
    }

    REL::GetTrampoline().write_jmp<5>(target, reinterpret_cast<std::uintptr_t>(Hooked_SetupGeometry));

    g_installed.store(true, std::memory_order_release);

    const auto activeCount = static_cast<int>(std::count(g_siteActive.begin(), g_siteActive.end(), true));
    REX::INFO("[UtilityShaderGuard] guard installed on BSUtilityShader::SetupGeometry (Address Library ID {}, Fallout4.exe+{:X}), "
              "watching {} of {} known cache-miss sites.",
              kSetupGeometryID,
              offset,
              activeCount,
              kSiteCount);
    return true;
}

void LogSummary(const char* a_reason)
{
    const auto hits = g_hits.load(std::memory_order_relaxed);
    if (hits == 0)
    {
        REX::INFO("[UtilityShaderGuard] [{}] still zero faults intercepted (guard active, nothing to catch).", a_reason);
        return;
    }

    REX::WARN("[UtilityShaderGuard] [{}] SetupGeometry: {} fault(s) intercepted this session ({} logged in detail). Each would have "
              "been a hard CTD.",
              a_reason,
              hits,
              g_logged.load(std::memory_order_relaxed));
}
} // namespace UtilityShaderGuard
