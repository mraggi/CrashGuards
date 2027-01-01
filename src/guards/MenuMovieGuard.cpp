#include "pch.h"

#include "MenuMovieGuard.hpp"

#include <Windows.h>
#undef ERROR // wingdi.h defines ERROR to 0, which turns REX::ERROR(...) into REX::0(...)

#include <cstring>

namespace MenuMovieGuard
{
namespace
{
// What goes wrong in the game, and why this helps: docs/MenuMovieGuard.md

constexpr std::uint64_t kMenuMovieID = 2287378;   // Fallout4.exe+0x1B19880, exact function start
constexpr std::size_t   kPatchDelta = 0x11;       // the `test rdi,rdi`
constexpr std::size_t   kPatchLen = 5;            // test(3) + je rel8(2) -- exactly 5

// test rdi,rdi / je rel8. Only the 4-byte prefix is fixed; the rel8 is read from
// the instruction itself, so the "no movie" target cannot drift out of sync with
// the binary.
constexpr std::uint8_t kExpected[] = {0x48, 0x85, 0xFF, 0x74};

// The engine's own epilogue, checked before we agree to send anything there.
constexpr std::uint8_t kNoMovieEpilogue[] = {0x48, 0x8B, 0x74, 0x24, 0x38}; // mov rsi,[rsp+0x38]

// ---------------------------------------------------------------------------
// The trampoline
// ---------------------------------------------------------------------------
// Hand-assembled because it must return to two *different* addresses inside the
// hooked function, which a C++ hook cannot express. Emitted and verified by
// tools/gen_trampoline.py -- every displacement below is computed there and
// confirmed by disassembling the byte array. Re-run it after ANY edit: a wrong
// displacement assembles fine, satisfies the static_asserts (they only check
// size), loads without complaint, and then jumps into the middle of the wrong
// basic block.
//
//   0x00  48 85 FF              test rdi,rdi              ; the original test
//   0x03  74 57                 je   0x5C                 ; the original je
//   0x05  48 8B 07              mov  rax,[rdi]            ; vtable   (original does this)
//   0x08  48 85 C0              test rax,rax
//   0x0B  74 26                 je   0x33  -> BAD0
//   0x0D  48 8B 88 D8 00 00 00  mov  rcx,[rax+0xD8]       ; slot A   (original does this)
//   0x14  48 81 F9 00 00 01 00  cmp  rcx,0x10000
//   0x1B  72 19                 jb   0x36  -> BAD1
//   0x1D  48 8B 88 80 01 00 00  mov  rcx,[rax+0x180]      ; slot B   (original does this)
//   0x24  48 81 F9 00 00 01 00  cmp  rcx,0x10000
//   0x2B  72 09                 jb   0x36  -> BAD1
//   0x2D  FF 25 3D 00 00 00     jmp  [rip+0x3D]           -> 0x70 continuePtr
//   0x33  48 31 C9              xor  rcx,rcx              ; BAD0: vtable was null
//   0x36  48 89 0D 63 00 00 00  mov  [rip+0x63],rcx       -> 0xA0 lastSlot
//   0x3D  48 8B 07              mov  rax,[rdi]            ; reload (already proven loadable)
//   0x40  48 89 05 51 00 00 00  mov  [rip+0x51],rax       -> 0x98 lastVtable
//   0x47  48 89 3D 42 00 00 00  mov  [rip+0x42],rdi       -> 0x90 lastMovie
//   0x4E  48 89 35 33 00 00 00  mov  [rip+0x33],rsi       -> 0x88 lastMenu
//   0x55  48 FF 05 24 00 00 00  inc  qword [rip+0x24]     -> 0x80 counter
//   0x5C  FF 25 16 00 00 00     jmp  [rip+0x16]           -> 0x78 skipPtr

constexpr std::size_t kContinuePtrOff = 0x70;
constexpr std::size_t kSkipPtrOff     = 0x78;
constexpr std::size_t kCounterOff     = 0x80;
constexpr std::size_t kLastMenuOff    = 0x88;
constexpr std::size_t kLastMovieOff   = 0x90;
constexpr std::size_t kLastVtableOff  = 0x98;
constexpr std::size_t kLastSlotOff    = 0xA0;
constexpr std::size_t kTrampolineSize = 0xA8;

// At namespace scope on purpose. As a function-local array MSVC materialises it
// with immediate stores and not one copy of the bytes survives anywhere in the
// DLL -- which makes "the trampoline is byte-for-byte what was analysed"
// unverifiable from outside, and that is the one property that has to be
// checkable after a rebuild.
alignas(16) constexpr std::uint8_t kCode[] = {
  0x48, 0x85, 0xFF, 0x74, 0x57, 0x48, 0x8B, 0x07,
  0x48, 0x85, 0xC0, 0x74, 0x26, 0x48, 0x8B, 0x88,
  0xD8, 0x00, 0x00, 0x00, 0x48, 0x81, 0xF9, 0x00,
  0x00, 0x01, 0x00, 0x72, 0x19, 0x48, 0x8B, 0x88,
  0x80, 0x01, 0x00, 0x00, 0x48, 0x81, 0xF9, 0x00,
  0x00, 0x01, 0x00, 0x72, 0x09, 0xFF, 0x25, 0x3D,
  0x00, 0x00, 0x00, 0x48, 0x31, 0xC9, 0x48, 0x89,
  0x0D, 0x63, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x07,
  0x48, 0x89, 0x05, 0x51, 0x00, 0x00, 0x00, 0x48,
  0x89, 0x3D, 0x42, 0x00, 0x00, 0x00, 0x48, 0x89,
  0x35, 0x33, 0x00, 0x00, 0x00, 0x48, 0xFF, 0x05,
  0x24, 0x00, 0x00, 0x00, 0xFF, 0x25, 0x16, 0x00,
  0x00, 0x00,
};
static_assert(sizeof(kCode) == 0x62, "trampoline changed size -- re-run tools/gen_trampoline.py");
static_assert(sizeof(kCode) <= kContinuePtrOff, "code block overruns the data slots");

// Every rip-relative operand, as (displacement field offset, next-instruction
// offset, the slot it must address). Straight off the layout comment above.
struct RipRef
{
    std::size_t dispAt;
    std::size_t nextInsn;
    std::size_t slot;
};
constexpr RipRef kRipRefs[] = {
  {0x2F, 0x33, kContinuePtrOff},
  {0x39, 0x3D, kLastSlotOff},
  {0x43, 0x47, kLastVtableOff},
  {0x4A, 0x4E, kLastMovieOff},
  {0x51, 0x55, kLastMenuOff},
  {0x58, 0x5C, kCounterOff},
  {0x5E, 0x62, kSkipPtrOff},
};

// An in-block rel8 branch and where it must land.
struct BranchRef
{
    std::size_t at;
    std::size_t dest;
};
constexpr BranchRef kBranches[] = {{0x03, 0x5C}, {0x0B, 0x33}, {0x1B, 0x36}, {0x2B, 0x36}};

Config         g_config {};
bool           g_installed = false;
std::uint8_t*  g_trampoline = nullptr;
std::uintptr_t g_siteOffset = 0;
std::uint64_t  g_lastSummary = 0;

std::uint64_t ReadU64(std::size_t a_off)
{
    if (!g_trampoline) return 0;
    std::uint64_t v {};
    std::memcpy(&v, g_trampoline + a_off, sizeof(v));
    return v;
}

// A wrong displacement or rel8 assembles fine, satisfies both static_asserts
// above (they only check size), loads without complaint, and then jumps into the
// middle of the wrong basic block the first time the guard fires. So the
// template is re-derived here, at install time, on the machine that will run it.
bool TemplateSelfCheck()
{
    for (const auto& r : kRipRefs)
    {
        std::int32_t d {};
        std::memcpy(&d, kCode + r.dispAt, sizeof(d));
        const auto got = static_cast<std::size_t>(static_cast<std::intptr_t>(r.nextInsn) + d);
        if (got != r.slot)
        {
            REX::ERROR("[MenuMovieGuard] trampoline is malformed: the rip-relative operand whose displacement sits at +{:#x} "
                       "addresses +{:#x}, but the layout says +{:#x}. Re-run tools/gen_trampoline.py. NOT patching.",
                       r.dispAt,
                       got,
                       r.slot);
            return false;
        }
    }
    for (const auto& b : kBranches)
    {
        const auto dest = static_cast<std::size_t>(static_cast<std::intptr_t>(b.at + 2)
                                                   + static_cast<std::int8_t>(kCode[b.at + 1]));
        if (dest != b.dest)
        {
            REX::ERROR("[MenuMovieGuard] trampoline is malformed: the in-block branch at +{:#x} lands at +{:#x}, expected +{:#x}. "
                       "Re-run tools/gen_trampoline.py. NOT patching.",
                       b.at,
                       dest,
                       b.dest);
            return false;
        }
    }
    return true;
}

std::uint8_t* BuildTrampoline(std::uintptr_t a_continue, std::uintptr_t a_skip)
{
    if (!TemplateSelfCheck()) return nullptr;

    auto* mem = static_cast<std::uint8_t*>(REL::GetTrampoline().allocate(kTrampolineSize));
    if (!mem) return nullptr;

    // Zero the whole block FIRST: its tail is not code but the guard's own state.
    // BurrowSearchGuard shipped a version that padded those with 0xCC and then
    // reported 3435973836 interceptions for a session in which it never fired.
    // Only the dead space between the code and the data slots gets int3.
    std::memset(mem, 0, kTrampolineSize);
    std::memset(mem + sizeof(kCode), 0xCC, kContinuePtrOff - sizeof(kCode));
    std::memcpy(mem, kCode, sizeof(kCode));

    std::memcpy(mem + kContinuePtrOff, &a_continue, sizeof(a_continue));
    std::memcpy(mem + kSkipPtrOff, &a_skip, sizeof(a_skip));

    // The trampoline allocator hands out memory that is already executable, but
    // it was just written to -- make that visible to the instruction fetcher
    // before anything can jump into it.
    ::FlushInstructionCache(::GetCurrentProcess(), mem, kTrampolineSize);
    return mem;
}
} // namespace

void LoadConfig()
{
    const char* ini = "Data\\F4SE\\Plugins\\CrashGuards.ini";

    // Read booleans as STRINGS, not with GetPrivateProfileIntA. That function
    // parses the value as an integer and returns 0 -- not the default -- for a
    // non-numeric one, so `bEnabled = true` reads back as *false*. That silently
    // shipped once already in BurrowSearchGuard 0.1.0.
    const auto readBool = [&](const char* key, bool fallback) {
        char out[64] {};
        ::GetPrivateProfileStringA("MenuMovieGuard", key, fallback ? "true" : "false", out, sizeof(out), ini);
        return out[0] == 't' || out[0] == 'T' || out[0] == '1' || out[0] == 'y' || out[0] == 'Y';
    };

    g_config.enabled = readBool("bEnabled", g_config.enabled);
    REX::INFO("[MenuMovieGuard] config: bEnabled={}", g_config.enabled);
}

const Config& GetConfig() { return g_config; }

std::uint64_t InterceptCount() { return ReadU64(kCounterOff); }

bool Install()
{
    if (g_installed) return true;

    if (!g_config.enabled)
    {
        REX::WARN("[MenuMovieGuard] bEnabled=false -- the guard was NOT installed; a recycled menu movie will crash as usual.");
        return false;
    }

    const REL::ID id {kMenuMovieID};
    const auto    base = id.address();
    const auto    offset = id.offset();
    const auto    target = base + kPatchDelta;

    g_siteOffset = offset + kPatchDelta;

    const auto* got = reinterpret_cast<const std::uint8_t*>(target);
    if (std::memcmp(got, kExpected, sizeof(kExpected)) != 0)
    {
        REX::ERROR("[MenuMovieGuard] site (ID {}, Fallout4.exe+{:X}) does not start with the expected {:02X} {:02X} {:02X} {:02X} "
                   "(found {:02X} {:02X} {:02X} {:02X}). Either another plugin patched it first, or this runtime's "
                   "layout differs from the one this guard was built against. NOT patching.",
                   kMenuMovieID,
                   g_siteOffset,
                   kExpected[0], kExpected[1], kExpected[2], kExpected[3],
                   got[0], got[1], got[2], got[3]);
        return false;
    }

    // The skip target comes from the je's own rel8, not a second baked-in delta.
    const auto rel8 = static_cast<std::int8_t>(got[sizeof(kExpected)]);
    const auto continueAddr = target + kPatchLen;
    const auto skipAddr = static_cast<std::uintptr_t>(static_cast<std::intptr_t>(continueAddr) + rel8);

    // ...and it is checked before use. A rel8 that decoded to somewhere else
    // would still "work" right up until the first time the guard fired, at which
    // point it would resume in the middle of the wrong basic block.
    const auto* skipBytes = reinterpret_cast<const std::uint8_t*>(skipAddr);
    if (std::memcmp(skipBytes, kNoMovieEpilogue, sizeof(kNoMovieEpilogue)) != 0)
    {
        REX::ERROR("[MenuMovieGuard] the no-movie epilogue at Fallout4.exe+{:X} is not the expected 48 8B 74 24 38 "
                   "(found {:02X} {:02X} {:02X} {:02X} {:02X}). Without a verified place to send a menu whose movie "
                   "is dead there is nothing safe to do. NOT patching.",
                   offset + (skipAddr - base),
                   skipBytes[0], skipBytes[1], skipBytes[2], skipBytes[3], skipBytes[4]);
        return false;
    }

    auto* tramp = BuildTrampoline(continueAddr, skipAddr);
    if (!tramp)
    {
        REX::ERROR("[MenuMovieGuard] failed to allocate the trampoline. NOT installed.");
        return false;
    }
    g_trampoline = tramp;

    // Exactly 5 bytes -- test rdi,rdi (3) + je rel8 (2) -- so write_jmp<5>
    // replaces the whole test-and-branch with nothing left over. Nothing in the
    // function branches into those 5 bytes (verified against the binary), so the
    // trampoline is their only entry.
    REL::GetTrampoline().write_jmp<5>(target, reinterpret_cast<std::uintptr_t>(tramp));

    g_installed = true;
    REX::INFO("[MenuMovieGuard] guard installed on the UI's per-menu movie call (Address Library ID {}, Fallout4.exe+{:X}); a menu "
              "whose Scaleform movie has been recycled now takes the engine's own no-movie path at +{:X} instead of "
              "calling through it.",
              kMenuMovieID,
              g_siteOffset,
              offset + (skipAddr - base));
    return true;
}

void LogSummary(const char* a_reason)
{
    if (!g_installed) return;

    const auto hits = InterceptCount();
    const auto since = hits - g_lastSummary;
    g_lastSummary = hits;

    if (hits == 0)
    {
        REX::INFO("[MenuMovieGuard] [{}] still zero recycled menu movies seen (guard active, nothing to catch).", a_reason);
        return;
    }

    // The pointers are the point. This crash has been seen five times without
    // anyone being able to say which menu it was or what the movie's memory had
    // become -- a crash log gives you registers at the fault, which is one frame
    // too late and only on the run that died.
    REX::WARN("[MenuMovieGuard] [{}] {} recycled menu movie(s) skipped this session (+{} since the last report). Last: menu {:#018x}, "
              "movie {:#018x}, vtable {:#018x}, slot value {:#018x}. Each would have been a hard CTD at "
              "Fallout4.exe+{:X}. NOTE: this guard treats a symptom -- if it is firing, something is corrupting the "
              "Scaleform heap and that is still the actual bug.",
              a_reason,
              hits,
              since,
              ReadU64(kLastMenuOff),
              ReadU64(kLastMovieOff),
              ReadU64(kLastVtableOff),
              ReadU64(kLastSlotOff),
              g_siteOffset);
}
} // namespace MenuMovieGuard
