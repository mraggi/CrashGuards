#include "pch.h"

#include "BurrowSearchGuard.hpp"

#include <Windows.h>
#undef ERROR // wingdi.h defines ERROR to 0, which turns REX::ERROR(...) into REX::0(...)

#include <cstring>

namespace BurrowSearchGuard
{
namespace
{
// What goes wrong in the game, and why this helps: docs/BurrowSearchGuard.md

// The cover gather is one routine inlined at FIVE call sites, all byte-identical
// in shape (same `movzx ebx,r14w`, same 1/3 centroid constant at 0x142460418,
// same 16-bit counter). Guarding only one of them is whack-a-mole: v0.1.1 patched
// site 3 and the game then hung in site 5 on leaving the area instead.
//
// Each site is named by the Address Library ID of its *enclosing function* plus
// the offset of the triangle-count test inside it, so the Address Library
// relocates every patch per runtime.
struct Site
{
    std::uint64_t id;    // Address Library ID of the enclosing function
    std::size_t   delta; // offset of the `cmp DWORD PTR [r10+0x38],0x0`
};

constexpr Site kSites[] = {
  {2215745, 0x177}, // Fallout4.exe+0x85C810
  {2215746, 0x177}, // Fallout4.exe+0x85CBE0
  {2216757, 0x187}, // Fallout4.exe+0x8911E0 -- the first one found, via hang_probe
  {2242782, 0x177}, // Fallout4.exe+0xF59980
  {2242783, 0x177}, // Fallout4.exe+0xF59D50 -- the "hang on leaving the area" one
};
constexpr std::size_t kSiteCount = sizeof(kSites) / sizeof(kSites[0]);

// cmp DWORD PTR [r10+0x38],0x0  /  jbe rel32
// Only the 7-byte opcode prefix is fixed; the rel32 differs per site (0x1C5 at
// site 3, 0x1C8 at the rest), so the skip target is read from the instruction
// itself rather than hardcoded. That is both shorter and harder to get wrong.
constexpr std::uint8_t kExpected[] = {0x41, 0x83, 0x7A, 0x38, 0x00, 0x0F, 0x86};
constexpr std::size_t  kPrefixLen  = sizeof(kExpected); // 7
constexpr std::size_t  kPatchLen   = 11;                // cmp(5) + jbe rel32(6)

Config        g_config {};
bool          g_installed {false};
std::size_t   g_installedSites {0};
std::uint8_t* g_trampolines[kSiteCount] {};

// Offsets into the trampoline block, where the guard keeps its own state. Read
// back by LogSummary -- this is how the triangle count that no debugger session
// managed to capture finally gets reported.
constexpr std::size_t kContinuePtrOff = 0x40;
constexpr std::size_t kCounterOff     = 0x50;
constexpr std::size_t kLastCountOff   = 0x58;
constexpr std::size_t kLastNavmeshOff = 0x60;
constexpr std::size_t kTrampolineSize = 0x68;

// ---------------------------------------------------------------------------
// Build the trampoline
// ---------------------------------------------------------------------------
// Hand-assembled because it must jump back to two *different* addresses inside
// the hooked function, which a C++ hook cannot express. EAX is free here: the
// original code overwrites it two instructions later at +0x1A4 (`movzx eax,bx`),
// so clobbering it is safe on every path. Flags are likewise dead -- we replace
// both the producer (cmp) and the only consumer (jbe), and neither +0x192 nor
// +0x357 reads flags before setting them.
//
//   0x00  41 8B 42 38           mov  eax,[r10+0x38]      ; triangle count
//   0x04  85 C0                 test eax,eax
//   0x06  74 1A                 je   0x22                ; count == 0 -> skip (original)
//   0x08  3D FF FF 00 00        cmp  eax,uMaxTriangles
//   0x0D  76 19                 jbe  0x28                ; in range -> continue
//   0x0F  FF 05 3B 00 00 00     inc  DWORD [rip+0x3B]    ; -> counter
//   0x15  89 05 3D 00 00 00     mov  [rip+0x3D],eax      ; -> lastCount
//   0x1B  4C 89 15 3E 00 00 00  mov  [rip+0x3E],r10      ; -> lastNavmesh
//   0x22  FF 25 20 00 00 00     jmp  [rip+0x20]          ; -> skipPtr
//   0x28  FF 25 12 00 00 00     jmp  [rip+0x12]          ; -> continuePtr
//   0x40  continuePtr (8)   0x48 skipPtr (8)
//   0x50  counter (8)       0x58 lastCount (4)   0x60 lastNavmesh (8)
std::uint8_t* BuildTrampoline(std::uintptr_t a_continue, std::uintptr_t a_skip, std::uint32_t a_max)
{
    auto* mem = static_cast<std::uint8_t*>(REL::GetTrampoline().allocate(kTrampolineSize));
    if (!mem) return nullptr;

    // Zero the whole block FIRST: the tail of it is not code but the guard's own
    // state (counter, lastCount, lastNavmesh), and filling those with 0xCC as
    // padding made v0.1.1 report "3435973836 hang(s) prevented" (0xCCCCCCCC) on a
    // session where it had in fact never fired. Only the dead space between the
    // code and the data slots is padded with int3.
    const std::uint8_t code[] = {
      0x41, 0x8B, 0x42, 0x38,                         // mov eax,[r10+0x38]
      0x85, 0xC0,                                     // test eax,eax
      0x74, 0x1A,                                     // je  +0x1A  -> 0x22 (skip)
      0x3D, 0x00, 0x00, 0x00, 0x00,                   // cmp eax,imm32  (patched below)
      0x76, 0x19,                                     // jbe +0x19  -> 0x28 (continue)
      0xFF, 0x05, 0x3B, 0x00, 0x00, 0x00,             // inc dword [rip+0x3B] -> counter
      0x89, 0x05, 0x3D, 0x00, 0x00, 0x00,             // mov [rip+0x3D],eax   -> lastCount
      0x4C, 0x89, 0x15, 0x3E, 0x00, 0x00, 0x00,       // mov [rip+0x3E],r10   -> lastNavmesh
      0xFF, 0x25, 0x20, 0x00, 0x00, 0x00,             // jmp [rip+0x20]       -> skipPtr
      0xFF, 0x25, 0x12, 0x00, 0x00, 0x00,             // jmp [rip+0x12]       -> continuePtr
    };
    static_assert(sizeof(code) == 0x2E, "trampoline code block changed size");
    static_assert(sizeof(code) <= kContinuePtrOff, "code block overruns the data slots");

    // Zero the whole block FIRST: its tail is not code but the guard's own state
    // (counter, lastCount, lastNavmesh). Padding those with 0xCC is what made
    // v0.1.1 report "3435973836 hang(s) prevented" (= 0xCCCCCCCC) for a session
    // in which it had never actually fired. Only the dead space between the code
    // and the data slots gets int3 padding.
    std::memset(mem, 0, kTrampolineSize);
    std::memset(mem + sizeof(code), 0xCC, kContinuePtrOff - sizeof(code));

    std::memcpy(mem, code, sizeof(code));
    std::memcpy(mem + 0x09, &a_max, sizeof(a_max)); // the cmp's imm32
    std::memcpy(mem + kContinuePtrOff, &a_continue, sizeof(a_continue));
    std::memcpy(mem + 0x48, &a_skip, sizeof(a_skip));

    // The block came from the trampoline allocator, which hands out memory that
    // is already executable -- but it was just written to, so make the change
    // visible to the instruction fetcher before anything can jump into it.
    ::FlushInstructionCache(::GetCurrentProcess(), mem, kTrampolineSize);

    return mem;
}

std::uint32_t ReadU32(std::size_t a_site, std::size_t a_off)
{
    if (a_site >= kSiteCount || !g_trampolines[a_site]) return 0;
    std::uint32_t v {};
    std::memcpy(&v, g_trampolines[a_site] + a_off, sizeof(v));
    return v;
}

std::uint64_t ReadU64(std::size_t a_site, std::size_t a_off)
{
    if (a_site >= kSiteCount || !g_trampolines[a_site]) return 0;
    std::uint64_t v {};
    std::memcpy(&v, g_trampolines[a_site] + a_off, sizeof(v));
    return v;
}
} // namespace

void LoadConfig()
{
    const char* ini = "Data\\F4SE\\Plugins\\CrashGuards.ini";

    // Read booleans as STRINGS, not with GetPrivateProfileIntA. That function
    // parses the value as an integer and returns 0 -- not the default -- for a
    // non-numeric one, so `bEnabled = true` read back as *false* and v0.1.0
    // silently declined to install itself. Same idiom NavmeshGuard already uses.
    const auto readBool = [&](const char* key, bool fallback) {
        char out[64] {};
        ::GetPrivateProfileStringA("BurrowSearchGuard", key, fallback ? "true" : "false", out, sizeof(out), ini);
        return out[0] == 't' || out[0] == 'T' || out[0] == '1' || out[0] == 'y' || out[0] == 'Y';
    };

    g_config.enabled      = readBool("bEnabled", g_config.enabled);
    g_config.maxTriangles = static_cast<std::uint32_t>(
      ::GetPrivateProfileIntA("BurrowSearchGuard", "uMaxTriangles", static_cast<INT>(g_config.maxTriangles), ini));

    // A limit above 0xFFFF cannot help: the engine's counter is 16-bit, so any
    // count it could not reach is exactly a count above 0xFFFF. Clamp rather
    // than honour a value that would silently reintroduce the hang.
    if (g_config.maxTriangles > 0xFFFF)
    {
        REX::WARN("[BurrowSearchGuard] uMaxTriangles={} is above 0xFFFF, which the engine's 16-bit loop counter "
                  "can never reach. Clamping to 0xFFFF.",
                  g_config.maxTriangles);
        g_config.maxTriangles = 0xFFFF;
    }

    REX::INFO("[BurrowSearchGuard] config: bEnabled={}, uMaxTriangles={}", g_config.enabled, g_config.maxTriangles);
}

const Config& GetConfig() { return g_config; }

std::uint64_t InterceptCount()
{
    std::uint64_t total = 0;
    for (std::size_t i = 0; i < kSiteCount; ++i) total += ReadU32(i, kCounterOff);
    return total;
}

namespace
{
// Patch one call site. Returns true if this site is now guarded.
bool InstallSite(std::size_t a_index)
{
    const auto& site   = kSites[a_index];
    const REL::ID id {site.id};
    const auto    base   = id.address();
    const auto    offset = id.offset();
    const auto    target = base + site.delta;

    const auto* got = reinterpret_cast<const std::uint8_t*>(target);

    // Refuse to patch anything that is not what was analysed. A wrong 5-byte
    // overwrite would corrupt combat AI for the whole session; declining leaves
    // the user exactly where they already were.
    if (std::memcmp(got, kExpected, kPrefixLen) != 0)
    {
        REX::ERROR("[BurrowSearchGuard] site {} (ID {}, Fallout4.exe+{:X}) does not start with the expected "
                   "{:02X} {:02X} {:02X} {:02X} {:02X} {:02X} {:02X} (found {:02X} {:02X} {:02X} {:02X} {:02X} {:02X} {:02X}). "
                   "Either another plugin patched it first, or this runtime's layout differs. NOT patching this site.",
                   a_index, site.id, offset + site.delta,
                   kExpected[0], kExpected[1], kExpected[2], kExpected[3], kExpected[4], kExpected[5], kExpected[6],
                   got[0], got[1], got[2], got[3], got[4], got[5], got[6]);
        return false;
    }

    // The skip target comes from the instruction's own rel32, not a hardcoded
    // delta -- it differs between sites (0x1C5 vs 0x1C8) and this cannot drift.
    std::int32_t rel32 {};
    std::memcpy(&rel32, got + kPrefixLen, sizeof(rel32));

    const std::uintptr_t continueAddr = target + kPatchLen;
    const std::uintptr_t skipAddr     = continueAddr + static_cast<std::intptr_t>(rel32);

    auto* tramp = BuildTrampoline(continueAddr, skipAddr, g_config.maxTriangles);
    if (!tramp)
    {
        REX::ERROR("[BurrowSearchGuard] failed to allocate a trampoline for site {}. NOT patching it.", a_index);
        return false;
    }
    g_trampolines[a_index] = tramp;

    // write_jmp<5> lays down a 5-byte rel32 jmp pointing at a trampoline-resident
    // absolute-jump stub, so the distance to our block is a non-issue. The other
    // 6 bytes of the original test are deliberately left alone: after this write
    // nothing can reach them, and not writing bytes we do not have to write is
    // the smaller risk.
    REL::GetTrampoline().write_jmp<5>(target, reinterpret_cast<std::uintptr_t>(tramp));

    REX::INFO("[BurrowSearchGuard] site {} guarded: ID {}, Fallout4.exe+{:X} (skip path +{:X}).",
              a_index, site.id, offset + site.delta, offset + site.delta + kPatchLen + rel32);
    return true;
}
} // namespace

bool Install()
{
    if (g_installed) return true;

    if (!g_config.enabled)
    {
        REX::WARN("[BurrowSearchGuard] bEnabled=false -- the burrow-search guard was NOT installed.");
        return false;
    }

    for (std::size_t i = 0; i < kSiteCount; ++i)
        if (InstallSite(i)) ++g_installedSites;

    g_installed = g_installedSites > 0;

    if (g_installedSites == kSiteCount)
    {
        REX::INFO("[BurrowSearchGuard] all {} burrow-search call sites guarded; navmeshes reporting more than {} "
                  "triangles will be skipped instead of looping forever.",
                  kSiteCount, g_config.maxTriangles);
    }
    else if (g_installedSites > 0)
    {
        REX::WARN("[BurrowSearchGuard] only {} of {} burrow-search call sites could be guarded -- the game can still "
                  "hang in the {} unguarded one(s).",
                  g_installedSites, kSiteCount, kSiteCount - g_installedSites);
    }
    else
    {
        REX::ERROR("[BurrowSearchGuard] no burrow-search call site could be guarded. The hang is NOT fixed.");
    }
    return g_installed;
}

void LogSummary(const char* a_reason)
{
    if (!g_installed) return;

    const auto total = InterceptCount();
    if (total == 0)
    {
        REX::INFO("[BurrowSearchGuard] [{}] no oversized navmesh seen yet ({} of {} sites guarded, nothing to catch).",
                  a_reason, g_installedSites, kSiteCount);
        return;
    }

    REX::WARN("[BurrowSearchGuard] [{}] {} hang(s) prevented across {} of {} guarded sites.",
              a_reason, total, g_installedSites, kSiteCount);

    // Per-site detail, including the triangle count -- the measurement that
    // confirms (or refutes) the whole diagnosis.
    for (std::size_t i = 0; i < kSiteCount; ++i)
    {
        const auto n = ReadU32(i, kCounterOff);
        if (n == 0) continue;
        REX::WARN("[BurrowSearchGuard]     site {} (ID {}): {} time(s). Last BSNavmesh* = {:#x} reporting {} triangles.",
                  i, kSites[i].id, n, ReadU64(i, kLastNavmeshOff), ReadU32(i, kLastCountOff));
    }
}
} // namespace BurrowSearchGuard
