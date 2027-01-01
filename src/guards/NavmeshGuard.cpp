#include "pch.h"

#include "NavmeshGuard.hpp"

#include <Windows.h>

// wingdi.h defines ERROR as 0, which turns every REX::ERROR(...) into
// REX::0(...) -> C2589. CommonLibF4 does the same #undef wherever it has to
// pull in the real Windows headers.
#undef ERROR

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <intrin.h>
#include <string>

namespace NavmeshGuard
{
namespace
{
// What goes wrong in the game, and why this helps: docs/NavmeshGuard.md

constexpr std::uint64_t kGetEdgeVerticesID = 2301004;

// The 5 bytes we replace with a jmp. Verified against 1.11.221
// (Fallout4.exe md5 28bbce1dfd3a7f018cd4b238bee3fbb3). If a future runtime
// reorders this prologue, the pattern stops matching and we refuse to patch
// rather than corrupt the function -- see Install().
constexpr std::uint8_t kExpectedPrologue[5] = {0x48, 0x89, 0x5C, 0x24, 0x08};

constexpr std::size_t   kQueryCount = 3;
constexpr std::uint64_t kQueryIDs[kQueryCount] = {2212644, 2212645, 2212646};

// End bounds come from the *next* Address Library ID rather than a hardcoded
// size. IDs are monotonic in address across this whole region (verified over a
// 96-ID window), each of these three is an exact function start, and each
// function is one contiguous block ending in a single `ret` plus int3 padding
// that runs up to the next ID. So nextID.address() is an exact, runtime-derived
// end -- and it stays correct on any runtime the library covers, which a
// baked-in 0x8D0 would not.
constexpr std::uint64_t kQueryEndIDs[kQueryCount] = {2212645, 2212646, 2212647};

// mov [rsp+0x18], r8 -- identical on all three, and 5 bytes exactly.
constexpr std::uint8_t kQueryPrologue[5] = {0x4C, 0x89, 0x44, 0x24, 0x18};

// write_jmp<5> needs exactly 5 stealable bytes, and PrologueMatches formats
// exactly 5 on mismatch. Both prologues happen to be one 5-byte instruction, so
// neither ever splits an instruction -- pin that rather than trust it.
static_assert(sizeof(kExpectedPrologue) == 5);
static_assert(sizeof(kQueryPrologue) == 5);

using PathingQuery_t = bool (*)(const void*, float, void*, bool);

struct QueryTarget
{
    PathingQuery_t original {nullptr};
    std::uintptr_t begin {0};  // function start (also where our jmp lives)
    std::uintptr_t end {0};    // one past the last byte, from the next AddrLib ID
    std::uintptr_t offset {0}; // begin - imageBase, for log lines
};

struct EdgePair
{
    RE::NiPoint3* a;
    RE::NiPoint3* b;
};
static_assert(sizeof(EdgePair) == 16);

using GetEdgeVertices_t = EdgePair* (*)(void*, EdgePair*, std::uint16_t, std::int32_t);

GetEdgeVertices_t g_original = nullptr;

// Two distinct, finite points parked far outside any real cell.
//
//  * distinct, so the callers' (b - a) normalisation never divides by zero --
//    no NaN or Inf leaks into the A* costs;
//  * far away, so any search node built from this edge carries an astronomically
//    large score and loses to every genuine candidate in the open list. The
//    search then either finds a real path or fails to find one, and "pathing
//    failed" is a case the engine already handles every frame (the actor simply
//    does not move that tick and the request is reissued);
//  * 1e9 specifically, because it is exactly representable in float and keeps
//    every squared distance (~1e18) comfortably inside float range, so no
//    intermediate overflows to Inf either. The +128 offset is exactly
//    representable at that magnitude too (ulp is 64), giving a clean 128-unit
//    edge rather than a degenerate one.
RE::NiPoint3 g_poison[2] = {
  {-1.0e9F, -1.0e9F, -1.0e9F},
  {-1.0e9F + 128.0F, -1.0e9F, -1.0e9F},
};

Config          g_config {};
std::uintptr_t  g_gameBase = 0;
std::atomic_bool g_installed {false};
std::atomic<std::uint64_t> g_hits {0};
std::atomic<std::uint64_t> g_logged {0};
std::atomic<std::uint64_t> g_lastSummaryHits {0};

QueryTarget                g_query[kQueryCount] {};
std::atomic<std::uint64_t> g_queryHits {0};
std::atomic<std::uint64_t> g_queryLogged {0};
std::atomic<std::uint64_t> g_queryLastSummaryHits {0};

// Per-fault detail handed from the SEH filter to the handler. Thread-local
// because pathing runs on several BSJobs worker threads at once.
struct FaultInfo
{
    std::uint32_t  code {0};
    std::uintptr_t address {0};
    std::uintptr_t rip {0};
};
thread_local FaultInfo t_fault {};

int FaultFilter(std::uint32_t a_code, ::EXCEPTION_POINTERS* a_info) noexcept
{
    // Only swallow the memory-access faults this guard exists for. A stack
    // overflow, a breakpoint, or a C++ exception passing through must keep
    // propagating -- silently eating those would turn a diagnosable failure
    // into an undiagnosable one.
    if (a_code != EXCEPTION_ACCESS_VIOLATION && a_code != EXCEPTION_IN_PAGE_ERROR) return EXCEPTION_CONTINUE_SEARCH;

    t_fault.code = a_code;
    t_fault.address = 0;
    if (a_info && a_info->ExceptionRecord && a_info->ExceptionRecord->NumberParameters >= 2)
        t_fault.address = static_cast<std::uintptr_t>(a_info->ExceptionRecord->ExceptionInformation[1]);

    return EXCEPTION_EXECUTE_HANDLER;
}

// A pointer that could plausibly be a live heap object. Cheap, and only ever
// consulted on the already-faulted path, so it does not need to be exact -- it
// exists to label the log line, not to decide anything.
const char* ClassifySelf(void* a_self) noexcept
{
    const auto v = reinterpret_cast<std::uintptr_t>(a_self);
    if (v == 0) return "null";
    if (v < 0x10000) return "null-page";
    if ((v >> 47) != 0 && (v >> 47) != 0x1FFFF) return "non-canonical";
    if ((v & 0x7) != 0) return "misaligned";
    // Garbage that decodes as a pair of ordinary-magnitude floats is the
    // signature of freed memory reused for vertex/position data.
    float lo {}, hi {};
    const auto u32lo = static_cast<std::uint32_t>(v & 0xFFFFFFFFU);
    const auto u32hi = static_cast<std::uint32_t>(v >> 32);
    std::memcpy(&lo, &u32lo, 4);
    std::memcpy(&hi, &u32hi, 4);
    const auto plausible = [](float f) { return std::fabs(f) > 1.0e-3F && std::fabs(f) < 1.0e7F; };
    if (plausible(lo) && plausible(hi)) return "stale (decodes as float pair -- freed & reused)";
    return "stale";
}

bool ShouldLog(std::uint64_t a_hit) noexcept
{
    if (g_config.logEveryHit) return true;
    if (a_hit <= g_config.logFirstN) return true;
    return g_config.logEveryNth != 0 && (a_hit % g_config.logEveryNth) == 0;
}

// Which settlement was this? Reads live engine state from a BSJobs worker
// thread, so it gets its own SEH net -- a diagnostic must never be able to crash
// the game it is diagnosing. Writes into a caller-supplied buffer rather than
// returning a std::string because MSVC rejects __try in any frame that requires
// object unwinding (C2712); every local here is trivially destructible.
__declspec(noinline) void DescribeLocationInto(char* a_buf, std::size_t a_len) noexcept
{
    __try
    {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player)
        {
            std::snprintf(a_buf, a_len, "player unavailable");
            return;
        }
        const auto pos = player->GetPosition();
        auto*      cell = player->GetParentCell();
        if (!cell)
        {
            std::snprintf(a_buf, a_len, "cell unavailable, player at (%.0f, %.0f, %.0f)", pos.x, pos.y, pos.z);
            return;
        }
        const char* edid = cell->GetFormEditorID();
        auto*       world = cell->IsInterior() ? nullptr : cell->worldSpace;
        const char* wedid = world ? world->GetFormEditorID() : nullptr;
        std::snprintf(a_buf,
                      a_len,
                      "cell %08X '%s' (%s%s%s), player at (%.0f, %.0f, %.0f)",
                      cell->GetFormID(),
                      (edid && *edid) ? edid : "?",
                      cell->IsInterior() ? "interior" : "exterior",
                      wedid ? " in " : "",
                      wedid ? wedid : "",
                      pos.x,
                      pos.y,
                      pos.z);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        std::snprintf(a_buf, a_len, "location lookup faulted");
    }
}

__declspec(noinline) void Report(void*          a_self,
                                 std::uint16_t  a_tri,
                                 std::int32_t   a_edge,
                                 std::uintptr_t a_caller,
                                 std::uint64_t  a_hit) noexcept
{
    g_logged.fetch_add(1, std::memory_order_relaxed);

    const auto callerOffset = (g_gameBase && a_caller > g_gameBase) ? (a_caller - g_gameBase) : 0;

    char where[256] = "?";
    DescribeLocationInto(where, sizeof(where));

    REX::WARN(
      "[NavmeshGuard] intercepted navmesh fault #{}: BSNavmesh 'this' = {:#018x} [{}], triangle {}, edge {} -- returned to caller "
      "Fallout4.exe+{:X} with a poison edge instead of crashing. Faulting address {:#018x}. {}",
      a_hit,
      reinterpret_cast<std::uintptr_t>(a_self),
      ClassifySelf(a_self),
      a_tri,
      a_edge,
      callerOffset,
      t_fault.address,
      where);
}

__declspec(noinline) EdgePair* Recover(void*          a_self,
                                       EdgePair*      a_out,
                                       std::uint16_t  a_tri,
                                       std::int32_t   a_edge,
                                       std::uintptr_t a_caller) noexcept
{
    // a_out always points into the caller's own stack frame, so writing it is
    // safe even though everything reachable from a_self was not.
    a_out->a = &g_poison[0];
    a_out->b = &g_poison[1];

    const auto hit = g_hits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (ShouldLog(hit)) Report(a_self, a_tri, a_edge, a_caller, hit);

    return a_out;
}

EdgePair* Hooked_GetEdgeVertices(void* a_self, EdgePair* a_out, std::uint16_t a_tri, std::int32_t a_edge) noexcept
{
    const auto caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
    __try
    {
        return g_original(a_self, a_out, a_tri, a_edge);
    }
    __except (FaultFilter(GetExceptionCode(), GetExceptionInformation()))
    {
        return Recover(a_self, a_out, a_tri, a_edge, caller);
    }
}

// ---------------------------------------------------------------------------
// Guard #2 -- the navmesh radius query
// ---------------------------------------------------------------------------

// Unlike guard #1's filter, this one additionally requires the fault to have
// happened in the guarded function's *own* body.
//
// That restriction is the whole safety argument. The no-lock / no-cleanup-funclet
// properties established above were verified for these 0x8D0 bytes and for
// nothing else. A fault deeper inside one of the many callees is a different
// animal: that callee may well hold a BSSpinLock, and swallowing it could strand
// the lock and hang the job system -- a far worse outcome than the crash. So a
// fault anywhere but here keeps propagating and still CTDs, exactly as today.
int QueryFilter(std::size_t a_idx, std::uint32_t a_code, ::EXCEPTION_POINTERS* a_info) noexcept
{
    if (a_code != EXCEPTION_ACCESS_VIOLATION && a_code != EXCEPTION_IN_PAGE_ERROR) return EXCEPTION_CONTINUE_SEARCH;
    if (!a_info || !a_info->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;

    const auto& target = g_query[a_idx];
    const auto  rip = reinterpret_cast<std::uintptr_t>(a_info->ExceptionRecord->ExceptionAddress);
    if (rip < target.begin || rip >= target.end) return EXCEPTION_CONTINUE_SEARCH;

    t_fault.code = a_code;
    t_fault.rip = rip;
    t_fault.address = 0;
    if (a_info->ExceptionRecord->NumberParameters >= 2)
        t_fault.address = static_cast<std::uintptr_t>(a_info->ExceptionRecord->ExceptionInformation[1]);

    return EXCEPTION_EXECUTE_HANDLER;
}

__declspec(noinline) void ReportQuery(std::size_t a_idx, std::uintptr_t a_caller, std::uint64_t a_hit) noexcept
{
    g_queryLogged.fetch_add(1, std::memory_order_relaxed);

    const auto& target = g_query[a_idx];
    const auto  callerOffset = (g_gameBase && a_caller > g_gameBase) ? (a_caller - g_gameBase) : 0;
    const auto  ripOffset = (g_gameBase && t_fault.rip > g_gameBase) ? (t_fault.rip - g_gameBase) : 0;

    char where[256] = "?";
    DescribeLocationInto(where, sizeof(where));

    REX::WARN("[NavmeshGuard] intercepted pathing-query fault #{}: faulted at Fallout4.exe+{:X} (AddrLib {}, +{:X} into the "
              "function) trying to touch {:#018x} [{}] -- returned 'no navmeshes found' to caller Fallout4.exe+{:X} "
              "instead of crashing. {}",
              a_hit,
              ripOffset,
              kQueryIDs[a_idx],
              t_fault.rip - target.begin,
              t_fault.address,
              ClassifySelf(reinterpret_cast<void*>(t_fault.address)),
              callerOffset,
              where);
}

__declspec(noinline) bool RecoverQuery(std::size_t a_idx, std::uintptr_t a_caller) noexcept
{
    const auto hit = g_queryHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (ShouldLog(hit)) ReportQuery(a_idx, a_caller, hit);

    // The out-array keeps whatever phase 1 managed to collect. That is a strictly
    // smaller candidate set, never a corrupt one -- the caller owns the array and
    // releases it normally.
    return false;
}

// Three explicit hooks rather than a template instantiated three times: each
// needs its own g_original, MSVC forbids __try in any frame requiring object
// unwinding, and this build cannot be compiled locally to check the codegen. Three
// copies of four lines is the cheaper risk.
bool Hooked_Query0(const void* a_center, float a_radius, void* a_out, bool a_flag) noexcept
{
    const auto caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
    __try
    {
        return g_query[0].original(a_center, a_radius, a_out, a_flag);
    }
    __except (QueryFilter(0, GetExceptionCode(), GetExceptionInformation()))
    {
        return RecoverQuery(0, caller);
    }
}

bool Hooked_Query1(const void* a_center, float a_radius, void* a_out, bool a_flag) noexcept
{
    const auto caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
    __try
    {
        return g_query[1].original(a_center, a_radius, a_out, a_flag);
    }
    __except (QueryFilter(1, GetExceptionCode(), GetExceptionInformation()))
    {
        return RecoverQuery(1, caller);
    }
}

bool Hooked_Query2(const void* a_center, float a_radius, void* a_out, bool a_flag) noexcept
{
    const auto caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
    __try
    {
        return g_query[2].original(a_center, a_radius, a_out, a_flag);
    }
    __except (QueryFilter(2, GetExceptionCode(), GetExceptionInformation()))
    {
        return RecoverQuery(2, caller);
    }
}

constexpr PathingQuery_t kQueryHooks[kQueryCount] = {&Hooked_Query0, &Hooked_Query1, &Hooked_Query2};

constexpr std::uint64_t kBuildThreadID = 2301447;   // Fallout4.exe+0x1E375A0, exact function start
constexpr std::size_t   kBuildPatchDelta = 0x5ED;   // the `test [rbx+0x10],0x820`
constexpr std::size_t   kBuildPatchLen = 9;         // test(7) + jne rel8(2)
constexpr std::size_t   kBuildLoopTailDelta = 0x682;// `inc edi` -- where a null entry belongs

// test dword ptr [rbx+0x10],0x820  /  jne rel8. Only the 8-byte prefix is fixed;
// the rel8 is read from the instruction itself so the "deleted navmesh" target
// cannot drift out of sync with the binary.
constexpr std::uint8_t kBuildExpected[] = {0xF7, 0x43, 0x10, 0x20, 0x08, 0x00, 0x00, 0x75};

// inc edi / add r14,0x8 -- the loop tail's own first two instructions. Checked
// before use: kBuildLoopTailDelta is the one address here that is a bare offset
// rather than something read out of the instruction stream, so it gets its own
// signature check instead of being trusted.
constexpr std::uint8_t kBuildLoopTail[] = {0xFF, 0xC7, 0x49, 0x83, 0xC6, 0x08};

// Trampoline layout. Emitted and verified by tools/gen_trampoline.py -- every
// displacement below is computed there and confirmed by disassembling the byte
// array, never typed by hand. Re-run it after any edit: a wrong displacement
// assembles fine, passes the static_assert below (which only checks size), and
// silently corrupts the pathfinder.
//
//   0x00  48 85 DB              test rbx,rbx
//   0x03  74 0F                 je   0x14              ; null -> loop tail
//   0x05  F7 43 10 20 08 00 00  test [rbx+0x10],0x820  ; the original test
//   0x0C  75 22                 jne  0x30              ; the original jne
//   0x0E  FF 25 2C 00 00 00     jmp  [rip+0x2C]        -> 0x40 continuePtr
//   0x14  48 FF 05 3D 00 00 00  inc  qword [rip+0x3D]  -> 0x58 counter
//   0x1B  89 3D 3F 00 00 00     mov  [rip+0x3F],edi    -> 0x60 lastIndex
//   0x21  8B 46 10              mov  eax,[rsi+0x10]    ; the entry count
//   0x24  89 05 3A 00 00 00     mov  [rip+0x3A],eax    -> 0x64 lastCount
//   0x2A  FF 25 20 00 00 00     jmp  [rip+0x20]        -> 0x50 nullPtr
//   0x30  FF 25 12 00 00 00     jmp  [rip+0x12]        -> 0x48 skipPtr
//
// Register safety, read off the binary rather than assumed:
//  * rax is dead at +0x5ED -- the continue path overwrites it at +0x5FD
//    (`xor eax,eax`), the skip path at +0x666 (`mov eax,-1`), and the loop tail
//    never reads it before the next iteration's call. So using it to stage the
//    count costs nothing.
//  * edi (index) and rsi (the array descriptor) are both live and unmodified
//    between the loop head at +0x5C0 and the patch site, which is what makes
//    them worth recording.
//  * Flags are clobbered by `test rbx,rbx` and by `inc qword [rip+...]`, and
//    none of the three destinations reads flags before writing them
//    (+0x5F6 `mov r10,[rbp+0xE0]`, +0x666 `mov eax,-1`, +0x682 `inc edi`).

constexpr std::size_t kBuildContinuePtrOff = 0x40;
constexpr std::size_t kBuildSkipPtrOff     = 0x48;
constexpr std::size_t kBuildNullPtrOff     = 0x50;
constexpr std::size_t kBuildCounterOff     = 0x58;
constexpr std::size_t kBuildLastIndexOff   = 0x60;
constexpr std::size_t kBuildLastCountOff   = 0x64;
constexpr std::size_t kBuildTrampolineSize = 0x68;

std::uint8_t*  g_buildTrampoline = nullptr;
std::uintptr_t g_buildSiteOffset = 0;
std::uint64_t  g_buildLastSummary = 0;

// The template lives at namespace scope on purpose. As a function-local array
// MSVC materialised it with immediate stores and NOT ONE COPY of the bytes
// survived anywhere in the DLL -- which made the one property that has to be
// checkable after a rebuild ("the trampoline is byte-for-byte what was
// analysed") unverifiable from outside. At namespace scope it stays a real
// .rdata blob that can be found in the DLL and disassembled.
alignas(16) constexpr std::uint8_t kBuildCode[] = {
  0x48, 0x85, 0xDB, 0x74, 0x0F, 0xF7, 0x43, 0x10,
  0x20, 0x08, 0x00, 0x00, 0x75, 0x22, 0xFF, 0x25,
  0x2C, 0x00, 0x00, 0x00, 0x48, 0xFF, 0x05, 0x3D,
  0x00, 0x00, 0x00, 0x89, 0x3D, 0x3F, 0x00, 0x00,
  0x00, 0x8B, 0x46, 0x10, 0x89, 0x05, 0x3A, 0x00,
  0x00, 0x00, 0xFF, 0x25, 0x20, 0x00, 0x00, 0x00,
  0xFF, 0x25, 0x12, 0x00, 0x00, 0x00,
};
static_assert(sizeof(kBuildCode) == 0x36, "guard #3 trampoline changed size -- re-run tools/gen_trampoline.py");
static_assert(sizeof(kBuildCode) <= kBuildContinuePtrOff, "code block overruns the data slots");

// Every rip-relative operand in the template, as (displacement field offset,
// next-instruction offset, the slot it must address). Straight off the layout
// comment above.
struct RipRef
{
    std::size_t dispAt;
    std::size_t nextInsn;
    std::size_t slot;
};
constexpr RipRef kBuildRipRefs[] = {
  {0x10, 0x14, kBuildContinuePtrOff},
  {0x17, 0x1B, kBuildCounterOff},
  {0x1D, 0x21, kBuildLastIndexOff},
  {0x26, 0x2A, kBuildLastCountOff},
  {0x2C, 0x30, kBuildNullPtrOff},
  {0x32, 0x36, kBuildSkipPtrOff},
};

// An in-block rel8 branch and where it must land.
struct BranchRef
{
    std::size_t at;   // offset of the opcode byte
    std::size_t dest; // offset it must reach
};

// A wrong displacement or rel8 assembles fine, satisfies the static_asserts
// above (they only check size), loads without complaint, and then jumps into the
// middle of the wrong basic block the first time the guard actually fires. So
// every template is re-derived here, at install time, on the machine that will
// run it. A few dozen comparisons, once, per guard.
bool TemplateSelfCheck(const char*          a_what,
                       const std::uint8_t*  a_code,
                       const RipRef*        a_refs,
                       std::size_t          a_refCount,
                       const BranchRef*     a_branches,
                       std::size_t          a_branchCount)
{
    for (std::size_t i = 0; i < a_refCount; ++i)
    {
        std::int32_t d {};
        std::memcpy(&d, a_code + a_refs[i].dispAt, sizeof(d));
        const auto got = static_cast<std::size_t>(static_cast<std::intptr_t>(a_refs[i].nextInsn) + d);
        if (got != a_refs[i].slot)
        {
            REX::ERROR("[NavmeshGuard] {} trampoline is malformed: the rip-relative operand whose displacement sits at +{:#x} "
                       "addresses +{:#x}, but the layout says +{:#x}. Re-run tools/gen_trampoline.py. NOT patching.",
                       a_what,
                       a_refs[i].dispAt,
                       got,
                       a_refs[i].slot);
            return false;
        }
    }

    for (std::size_t i = 0; i < a_branchCount; ++i)
    {
        const auto at = a_branches[i].at;
        const auto dest = static_cast<std::size_t>(static_cast<std::intptr_t>(at + 2)
                                                   + static_cast<std::int8_t>(a_code[at + 1]));
        if (dest != a_branches[i].dest)
        {
            REX::ERROR("[NavmeshGuard] {} trampoline is malformed: the in-block branch at +{:#x} lands at +{:#x}, expected +{:#x}. "
                       "Re-run tools/gen_trampoline.py. NOT patching.",
                       a_what,
                       at,
                       dest,
                       a_branches[i].dest);
            return false;
        }
    }
    return true;
}

// je at +0x03 must reach the null path at +0x14; jne at +0x0C must reach the
// deleted-navmesh jump at +0x30.
constexpr BranchRef kBuildBranches[] = {{0x03, 0x14}, {0x0C, 0x30}};

std::uint8_t* BuildBuildThreadTrampoline(std::uintptr_t a_continue, std::uintptr_t a_skip, std::uintptr_t a_null)
{
    if (!TemplateSelfCheck("guard #3",
                           kBuildCode,
                           kBuildRipRefs,
                           sizeof(kBuildRipRefs) / sizeof(kBuildRipRefs[0]),
                           kBuildBranches,
                           sizeof(kBuildBranches) / sizeof(kBuildBranches[0])))
        return nullptr;

    auto* mem = static_cast<std::uint8_t*>(REL::GetTrampoline().allocate(kBuildTrampolineSize));
    if (!mem) return nullptr;

    const auto& code = kBuildCode;

    // Zero the whole block FIRST. Its tail is the guard's own state, and
    // BurrowSearchGuard shipped a version that padded those with 0xCC and then
    // reported 3435973836 interceptions for a session in which it never fired.
    // Only the dead space between code and data gets int3.
    std::memset(mem, 0, kBuildTrampolineSize);
    std::memset(mem + sizeof(code), 0xCC, kBuildContinuePtrOff - sizeof(code));
    std::memcpy(mem, code, sizeof(code));

    std::memcpy(mem + kBuildContinuePtrOff, &a_continue, sizeof(a_continue));
    std::memcpy(mem + kBuildSkipPtrOff, &a_skip, sizeof(a_skip));
    std::memcpy(mem + kBuildNullPtrOff, &a_null, sizeof(a_null));

    // The trampoline allocator hands out memory that is already executable, but
    // it was just written to -- make that visible to the instruction fetcher
    // before anything can jump into it.
    ::FlushInstructionCache(::GetCurrentProcess(), mem, kBuildTrampolineSize);
    return mem;
}

std::uint32_t BuildReadU32(std::size_t a_off)
{
    if (!g_buildTrampoline) return 0;
    std::uint32_t v {};
    std::memcpy(&v, g_buildTrampoline + a_off, sizeof(v));
    return v;
}

std::uint64_t BuildReadU64(std::size_t a_off)
{
    if (!g_buildTrampoline) return 0;
    std::uint64_t v {};
    std::memcpy(&v, g_buildTrampoline + a_off, sizeof(v));
    return v;
}

constexpr std::uint64_t kObstacleTreeID = 2301110;  // Fallout4.exe+0x1E1CC30, exact function start
constexpr std::size_t   kObstaclePatchDelta = 0x24; // the `test rdi,rdi`
constexpr std::size_t   kObstaclePatchLen = 5;      // test(3) + je rel8(2)

// test rdi,rdi / je rel8. The rel8 is read from the instruction itself, so the
// "empty subtree" target cannot drift out of sync with the binary.
constexpr std::uint8_t kObstacleExpected[] = {0x48, 0x85, 0xFF, 0x74};

// Emitted and verified by tools/gen_trampoline.py.
//
//   0x00  48 85 FF              test rdi,rdi              ; the original test
//   0x03  74 33                 je   0x38                 ; the original je
//   0x05  48 8B C7              mov  rax,rdi
//   0x08  48 C1 E8 2F           shr  rax,47               ; user-space canonical?
//   0x0C  75 15                 jne  0x23  -> BAD
//   0x0E  40 F6 C7 07           test dil,7                ; 8-byte aligned?
//   0x12  75 0F                 jne  0x23  -> BAD
//   0x14  48 81 FF 00 00 01 00  cmp  rdi,0x10000
//   0x1B  72 06                 jb   0x23  -> BAD         ; null page / tiny
//   0x1D  FF 25 1D 00 00 00     jmp  [rip+0x1D]           -> 0x40 continuePtr
//   0x23  48 89 3D 2E 00 00 00  mov  [rip+0x2E],rdi       -> 0x58 lastNode
//   0x2A  48 89 15 2F 00 00 00  mov  [rip+0x2F],rdx       -> 0x60 lastSlot
//   0x31  48 FF 05 18 00 00 00  inc  qword [rip+0x18]     -> 0x50 counter
//   0x38  FF 25 0A 00 00 00     jmp  [rip+0x0A]           -> 0x48 skipPtr

constexpr std::size_t kObstacleContinuePtrOff = 0x40;
constexpr std::size_t kObstacleSkipPtrOff     = 0x48;
constexpr std::size_t kObstacleCounterOff     = 0x50;
constexpr std::size_t kObstacleLastNodeOff    = 0x58;
constexpr std::size_t kObstacleLastSlotOff    = 0x60;
constexpr std::size_t kObstacleTrampolineSize = 0x68;

alignas(16) constexpr std::uint8_t kObstacleCode[] = {
  0x48, 0x85, 0xFF, 0x74, 0x33, 0x48, 0x8B, 0xC7,
  0x48, 0xC1, 0xE8, 0x2F, 0x75, 0x15, 0x40, 0xF6,
  0xC7, 0x07, 0x75, 0x0F, 0x48, 0x81, 0xFF, 0x00,
  0x00, 0x01, 0x00, 0x72, 0x06, 0xFF, 0x25, 0x1D,
  0x00, 0x00, 0x00, 0x48, 0x89, 0x3D, 0x2E, 0x00,
  0x00, 0x00, 0x48, 0x89, 0x15, 0x2F, 0x00, 0x00,
  0x00, 0x48, 0xFF, 0x05, 0x18, 0x00, 0x00, 0x00,
  0xFF, 0x25, 0x0A, 0x00, 0x00, 0x00,
};
static_assert(sizeof(kObstacleCode) == 0x3E, "guard #4 trampoline changed size -- re-run tools/gen_trampoline.py");
static_assert(sizeof(kObstacleCode) <= kObstacleContinuePtrOff, "code block overruns the data slots");

constexpr RipRef kObstacleRipRefs[] = {
  {0x1F, 0x23, kObstacleContinuePtrOff},
  {0x26, 0x2A, kObstacleLastNodeOff},
  {0x2D, 0x31, kObstacleLastSlotOff},
  {0x34, 0x38, kObstacleCounterOff},
  {0x3A, 0x3E, kObstacleSkipPtrOff},
};

// je at +0x03 must reach the skip jump at +0x38; the three rejection branches
// (+0x0C, +0x12, +0x1B) must all reach BAD at +0x23.
constexpr BranchRef kObstacleBranches[] = {{0x03, 0x38}, {0x0C, 0x23}, {0x12, 0x23}, {0x1B, 0x23}};

std::uint8_t*  g_obstacleTrampoline = nullptr;
std::uintptr_t g_obstacleSiteOffset = 0;
std::uint64_t  g_obstacleLastSummary = 0;

std::uint8_t* BuildObstacleTrampoline(std::uintptr_t a_continue, std::uintptr_t a_skip)
{
    if (!TemplateSelfCheck("guard #4",
                           kObstacleCode,
                           kObstacleRipRefs,
                           sizeof(kObstacleRipRefs) / sizeof(kObstacleRipRefs[0]),
                           kObstacleBranches,
                           sizeof(kObstacleBranches) / sizeof(kObstacleBranches[0])))
        return nullptr;

    auto* mem = static_cast<std::uint8_t*>(REL::GetTrampoline().allocate(kObstacleTrampolineSize));
    if (!mem) return nullptr;

    std::memset(mem, 0, kObstacleTrampolineSize);
    std::memset(mem + sizeof(kObstacleCode), 0xCC, kObstacleContinuePtrOff - sizeof(kObstacleCode));
    std::memcpy(mem, kObstacleCode, sizeof(kObstacleCode));

    std::memcpy(mem + kObstacleContinuePtrOff, &a_continue, sizeof(a_continue));
    std::memcpy(mem + kObstacleSkipPtrOff, &a_skip, sizeof(a_skip));

    ::FlushInstructionCache(::GetCurrentProcess(), mem, kObstacleTrampolineSize);
    return mem;
}

std::uint64_t ObstacleReadU64(std::size_t a_off)
{
    if (!g_obstacleTrampoline) return 0;
    std::uint64_t v {};
    std::memcpy(&v, g_obstacleTrampoline + a_off, sizeof(v));
    return v;
}

// Builds the "call the real function" thunk: the stolen prologue bytes, then an
// absolute jump back to target+len. Absolute (rather than a rel32 jmp) because
// the trampoline block and the game's .text are within 2 GB of each other but
// this DLL need not be -- and an absolute jump is correct in every case.
void* BuildOriginalThunk(std::uintptr_t a_target, const std::uint8_t* a_prologue, std::size_t a_len)
{
    const std::size_t thunkSize = a_len + 6 + 8;

    auto* mem = static_cast<std::uint8_t*>(REL::GetTrampoline().allocate(thunkSize));
    if (!mem) return nullptr;

    std::size_t at = 0;
    std::memcpy(mem + at, a_prologue, a_len); // the stolen prologue
    at += a_len;

    mem[at++] = 0xFF; // jmp qword ptr [rip+0]
    mem[at++] = 0x25;
    mem[at++] = 0x00;
    mem[at++] = 0x00;
    mem[at++] = 0x00;
    mem[at++] = 0x00;

    const std::uint64_t resume = a_target + a_len;
    std::memcpy(mem + at, &resume, sizeof(resume));

    return mem;
}

// Shared prologue check: refuse to patch anything that is not byte-for-byte what
// we analysed. A wrong 5-byte overwrite would corrupt the pathfinder for the
// whole session; declining merely leaves the user where they already were.
//
// Both guards steal exactly 5 bytes (that is what write_jmp<5> needs), so the
// message formats exactly 5 -- asserted rather than assumed.
bool PrologueMatches(std::uintptr_t a_target, const std::uint8_t* a_expected, std::size_t a_len, const char* a_what, std::uintptr_t a_offset)
{
    if (std::memcmp(reinterpret_cast<const void*>(a_target), a_expected, a_len) == 0) return true;

    const auto* got = reinterpret_cast<const std::uint8_t*>(a_target);
    REX::ERROR("[NavmeshGuard] {} at Fallout4.exe+{:X} does not start with the expected bytes "
               "{:02X} {:02X} {:02X} {:02X} {:02X} (found {:02X} {:02X} {:02X} {:02X} {:02X}). Either another plugin "
               "hooked it first, or this runtime's layout differs from the one this guard was built against. "
               "NOT patching.",
               a_what,
               a_offset,
               a_expected[0],
               a_expected[1],
               a_expected[2],
               a_expected[3],
               a_expected[4],
               got[0],
               got[1],
               got[2],
               got[3],
               got[4]);
    return false;
}

bool InstallEdgeVerticesGuard()
{
    if (!g_config.guardEdgeVertices)
    {
        REX::WARN("[NavmeshGuard] bGuardEdgeVertices=false -- guard #1 NOT installed.");
        return false;
    }

    // Address Library is a hard dependency (declared via UsesAddressLibrary in
    // the plugin version data). If it is missing, REL::ID fails loudly inside
    // CommonLib rather than throwing, so there is nothing useful to catch here.
    const REL::ID id {kGetEdgeVerticesID};
    const auto    offset = id.offset();
    const auto    target = id.address();

    g_gameBase = target - offset;

    if (!PrologueMatches(target, kExpectedPrologue, sizeof(kExpectedPrologue), "BSNavmesh::GetEdgeVertices", offset))
        return false;

    g_original = reinterpret_cast<GetEdgeVertices_t>(BuildOriginalThunk(target, kExpectedPrologue, sizeof(kExpectedPrologue)));
    if (!g_original)
    {
        REX::ERROR("[NavmeshGuard] failed to allocate the call-through thunk for guard #1. NOT installed.");
        return false;
    }

    // write_jmp5 lays down a 5-byte rel32 jmp at `target` pointing at a
    // trampoline-resident 14-byte absolute-jump stub, so our handler being more
    // than 2 GB away from Fallout4.exe is a non-issue.
    REL::GetTrampoline().write_jmp<5>(target, reinterpret_cast<std::uintptr_t>(Hooked_GetEdgeVertices));

    REX::INFO("[NavmeshGuard] guard #1 installed on BSNavmesh::GetEdgeVertices (Address Library ID {}, Fallout4.exe+{:X}).",
              kGetEdgeVerticesID,
              offset);
    return true;
}

bool InstallPathingQueryGuard()
{
    if (!g_config.guardPathingQuery)
    {
        REX::WARN("[NavmeshGuard] bGuardPathingQuery=false -- guard #2 NOT installed.");
        return false;
    }

    std::size_t installed = 0;
    for (std::size_t i = 0; i < kQueryCount; ++i)
    {
        const REL::ID id {kQueryIDs[i]};
        const REL::ID endID {kQueryEndIDs[i]};

        const auto offset = id.offset();
        const auto target = id.address();
        const auto end = endID.address();

        if (g_gameBase == 0) g_gameBase = target - offset;

        // Sanity-check the derived bounds before trusting them to gate the SEH
        // filter. If the ID ordering assumption ever stops holding on some
        // runtime, an inverted or absurd range would silently make the filter
        // either useless or over-broad; refusing to install is the safe answer.
        if (end <= target || (end - target) > 0x4000)
        {
            REX::ERROR("[NavmeshGuard] pathing-query target {} (Fallout4.exe+{:X}): implausible function bounds from AddrLib "
                       "{}..{} (end {:#x}, start {:#x}). NOT patching this one.",
                       kQueryIDs[i],
                       offset,
                       kQueryIDs[i],
                       kQueryEndIDs[i],
                       end,
                       target);
            continue;
        }

        if (!PrologueMatches(target, kQueryPrologue, sizeof(kQueryPrologue), "pathing navmesh query", offset)) continue;

        auto* thunk = BuildOriginalThunk(target, kQueryPrologue, sizeof(kQueryPrologue));
        if (!thunk)
        {
            REX::ERROR("[NavmeshGuard] failed to allocate the call-through thunk for pathing-query target {}. NOT installed.", kQueryIDs[i]);
            continue;
        }

        g_query[i].original = reinterpret_cast<PathingQuery_t>(thunk);
        g_query[i].begin = target;
        g_query[i].end = end;
        g_query[i].offset = offset;

        REL::GetTrampoline().write_jmp<5>(target, reinterpret_cast<std::uintptr_t>(kQueryHooks[i]));

        REX::INFO("[NavmeshGuard] guard #2 installed on pathing navmesh query (Address Library ID {}, Fallout4.exe+{:X}..+{:X}, "
                  "{} bytes).",
                  kQueryIDs[i],
                  offset,
                  offset + (end - target),
                  end - target);
        ++installed;
    }

    if (installed == 0)
    {
        REX::ERROR("[NavmeshGuard] guard #2 installed on NONE of its {} targets -- the +799ACA/+799ADB crash is unguarded.", kQueryCount);
        return false;
    }
    if (installed < kQueryCount)
    {
        REX::WARN("[NavmeshGuard] guard #2 installed on only {} of {} targets -- the fault can still surface in the others.",
                  installed,
                  kQueryCount);
    }
    return true;
}

// ---------------------------------------------------------------------------
// The cause behind guard #2: the list moves while the loop reads it
// ---------------------------------------------------------------------------
//
// The query walks its list of navmeshes and adds the neighbours it finds to that same list, with the loop's place and end saved as addresses. In the first two copies the list is one
// block: when it is full, the add takes a larger block, copies, and frees the old one, and the loop goes on in the old one. Here the two saved addresses move by as much as the block did.
// Two jumps per copy, one before the add (remember the block in rdi, which the loop does not use again before it loads it anew) and one after it.
//
// The third copy keeps its list in pages of 32, which do not move, but it goes to the next page before it asks whether the list ended there. If the list ended with a full page and grew
// meanwhile, the loop misses its end and reads on past what was added. Here the end is asked first. Mod 113614, "NPC Pathfinding Crash Fix", repairs the same place: if it was there
// first, the bytes differ and this one stays out.
//
// The code blocks and their displacements come from tools/gen_trampoline.py.

constexpr std::size_t kListResume1PtrOff = 0x50;
constexpr std::size_t kListResume2PtrOff = 0x58;
constexpr std::size_t kListCounterOff    = 0x60;
constexpr std::size_t kListAfterEntry    = 0x11; // where the second jump enters the block
constexpr std::size_t kListDisp1At       = 0x0A; // the two places that hold where the list keeps its block: 8 in the first copy, 0 in the second
constexpr std::size_t kListDisp2At       = 0x14;
constexpr std::size_t kListBlockSize     = 0x68;

alignas(16) constexpr std::uint8_t kListCode[] = {
  0x48, 0x89, 0x5D, 0x08, 0x49, 0x8B, 0xCF, 0x48,
  0x8B, 0x7B, 0x08, 0xFF, 0x25, 0x3F, 0x00, 0x00,
  0x00, 0x48, 0x8B, 0x4B, 0x08, 0x48, 0x8B, 0xD1,
  0x48, 0x2B, 0xD7, 0x74, 0x14, 0x48, 0x01, 0x95,
  0xA0, 0x00, 0x00, 0x00, 0x48, 0x01, 0x54, 0x24,
  0x68, 0xF0, 0x48, 0xFF, 0x05, 0x2F, 0x00, 0x00,
  0x00, 0x8B, 0xD0, 0xFF, 0x25, 0x1F, 0x00, 0x00,
  0x00,
};
static_assert(sizeof(kListCode) == 0x39);
constexpr RipRef    kListRipRefs[]  = {{0x0D, 0x11, kListResume1PtrOff}, {0x2D, 0x31, kListCounterOff}, {0x35, 0x39, kListResume2PtrOff}};
constexpr BranchRef kListBranches[] = {{0x1B, 0x31}};

constexpr std::size_t kPageResumePtrOff = 0x40;
constexpr std::size_t kPageDonePtrOff   = 0x48;
constexpr std::size_t kPageCounterOff   = 0x50;
constexpr std::size_t kPageBlockSize    = 0x58;

alignas(16) constexpr std::uint8_t kPageCode[] = {
  0x49, 0x83, 0xC6, 0x08, 0x49, 0x8D, 0x8C, 0x24,
  0x00, 0x01, 0x00, 0x00, 0x4C, 0x3B, 0xF3, 0x75,
  0x19, 0x4C, 0x3B, 0xF1, 0x75, 0x0E, 0x48, 0x83,
  0x39, 0x00, 0x74, 0x08, 0xF0, 0x48, 0xFF, 0x05,
  0x2C, 0x00, 0x00, 0x00, 0xFF, 0x25, 0x1E, 0x00,
  0x00, 0x00, 0xFF, 0x25, 0x10, 0x00, 0x00, 0x00,
};
static_assert(sizeof(kPageCode) == 0x30);
constexpr RipRef    kPageRipRefs[]  = {{0x20, 0x24, kPageCounterOff}, {0x26, 0x2A, kPageDonePtrOff}, {0x2C, 0x30, kPageResumePtrOff}};
constexpr BranchRef kPageBranches[] = {{0x0F, 0x2A}, {0x14, 0x24}, {0x1A, 0x24}};

// What the function must look like at every place the fix relies on, as offsets from its start.
struct Expect
{
    std::size_t               at;
    std::size_t               len;
    const std::uint8_t*       bytes;
};
constexpr std::uint8_t kSavePlace[]  = {0x48, 0x89, 0x9D, 0xA0, 0x00, 0x00, 0x00, 0x48, 0x8D, 0x3C, 0xC3, 0x48, 0x89, 0x7C, 0x24, 0x68}; // mov [rbp+A0],rbx / lea rdi,[rbx+rax*8] / mov [rsp+68],rdi
constexpr std::uint8_t kLoadPlace[]  = {0x48, 0x8B, 0x9D, 0xA0, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x7C, 0x24, 0x68};                         // mov rbx,[rbp+A0] / mov rdi,[rsp+68]
constexpr std::uint8_t kBeforeAdd[]  = {0x48, 0x89, 0x5D, 0x08, 0x49, 0x8B, 0xCF, 0xE8};                                                 // mov [rbp+8],rbx / mov rcx,r15 / call
constexpr std::uint8_t kAfterAdd8[]  = {0x48, 0x8B, 0x4B, 0x08, 0x8B, 0xD0, 0x48, 0x8B, 0x44, 0x24, 0x30, 0x48, 0x89, 0x04, 0xD1};       // mov rcx,[rbx+8] / mov edx,eax / ... / mov [rcx+rdx*8],rax
constexpr std::uint8_t kAfterAdd0[]  = {0x48, 0x8B, 0x0B, 0x8B, 0xD0, 0x48, 0x8B, 0x44, 0x24, 0x30, 0x48, 0x89, 0x04, 0xD1};
constexpr std::uint8_t kPageStep[]   = {0x49, 0x83, 0xC6, 0x08, 0x49, 0x8D, 0x8C, 0x24, 0x00, 0x01, 0x00, 0x00, 0x4C, 0x89, 0xB5, 0x80, 0x00, 0x00, 0x00, 0x4C, 0x3B, 0xF1, 0x72, 0x16,
                                        0x4C, 0x8B, 0x21, 0x4D, 0x85, 0xE4};
constexpr std::uint8_t kPageLoopEnd[] = {0x4C, 0x3B, 0xF3}; // cmp r14,rbx
constexpr std::uint8_t kPageDone[]    = {0xB0, 0x01};       // mov al,1

constexpr Expect kList1[] = {{0x639, sizeof(kSavePlace), kSavePlace}, {0x7E6, sizeof(kBeforeAdd), kBeforeAdd}, {0x802, sizeof(kAfterAdd8), kAfterAdd8}, {0x84F, sizeof(kLoadPlace), kLoadPlace}};
constexpr Expect kList2[] = {{0x636, sizeof(kSavePlace), kSavePlace}, {0x7E5, sizeof(kBeforeAdd), kBeforeAdd}, {0x801, sizeof(kAfterAdd0), kAfterAdd0}, {0x84D, sizeof(kLoadPlace), kLoadPlace}};
constexpr Expect kPages[] = {{0x85C, sizeof(kPageStep), kPageStep}, {0x88A, sizeof(kPageLoopEnd), kPageLoopEnd}, {0x893, sizeof(kPageDone), kPageDone}};

std::uint8_t* g_listBlock[kQueryCount] {};

bool LooksAsExpected(std::uintptr_t a_base, std::uintptr_t a_offset, std::size_t a_copy, const Expect* a_expect, std::size_t a_count)
{
    for (std::size_t i = 0; i < a_count; ++i)
    {
        if (std::memcmp(reinterpret_cast<const void*>(a_base + a_expect[i].at), a_expect[i].bytes, a_expect[i].len) == 0) continue;
        REX::WARN("[NavmeshGuard] the list of pathing query {}: the code at Fallout4.exe+{:X} is not the game's own. Another plugin changed it{}. NOT patching; guard #2 still watches it.",
                  a_copy + 1, a_offset + a_expect[i].at, a_copy == 2 ? ", probably NPC Pathfinding Crash Fix (mod 113614), which repairs the same mistake" : " first");
        return false;
    }
    return true;
}

std::uint8_t* NewBlock(const std::uint8_t* a_code, std::size_t a_len, std::size_t a_data, std::size_t a_size)
{
    auto* mem = static_cast<std::uint8_t*>(REL::GetTrampoline().allocate(a_size));
    if (!mem)
    {
        REX::ERROR("[NavmeshGuard] no room for the code of the list fix. NOT installed.");
        return nullptr;
    }
    std::memset(mem, 0, a_size);
    std::memset(mem + a_len, 0xCC, a_data - a_len);
    std::memcpy(mem, a_code, a_len);
    return mem;
}

bool InstallMovedList(std::size_t a_copy)
{
    const REL::ID id {kQueryIDs[a_copy]};
    const auto    base = id.address();
    const auto    offset = id.offset();
    const auto*   expect = a_copy == 0 ? kList1 : kList2;
    if (!LooksAsExpected(base, offset, a_copy, expect, 4)) return false;
    if (!TemplateSelfCheck("the moved list", kListCode, kListRipRefs, 3, kListBranches, 1)) return false;

    auto* mem = NewBlock(kListCode, sizeof(kListCode), kListResume1PtrOff, kListBlockSize);
    if (!mem) return false;
    const std::uint8_t   disp    = a_copy == 0 ? 8 : 0;
    const auto           before  = base + expect[1].at;
    const auto           after   = base + expect[2].at;
    const std::uintptr_t resume1 = before + 7;                     // the call
    const std::uintptr_t resume2 = after + (a_copy == 0 ? 6 : 5);  // mov rax,[rsp+30]
    mem[kListDisp1At] = disp;
    mem[kListDisp2At] = disp;
    std::memcpy(mem + kListResume1PtrOff, &resume1, sizeof(resume1));
    std::memcpy(mem + kListResume2PtrOff, &resume2, sizeof(resume2));
    ::FlushInstructionCache(::GetCurrentProcess(), mem, kListBlockSize);
    g_listBlock[a_copy] = mem;

    // In this order: the second needs what the first remembers, the first alone does no harm.
    REL::GetTrampoline().write_jmp<5>(before, reinterpret_cast<std::uintptr_t>(mem));
    REL::GetTrampoline().write_jmp<5>(after, reinterpret_cast<std::uintptr_t>(mem + kListAfterEntry));
    REX::INFO("[NavmeshGuard] the list of pathing query {} may move while it is read: installed at Fallout4.exe+{:X} and +{:X}.", a_copy + 1, offset + expect[1].at, offset + expect[2].at);
    return true;
}

bool InstallPageEnd()
{
    const REL::ID id {kQueryIDs[2]};
    const auto    base = id.address();
    const auto    offset = id.offset();
    if (!LooksAsExpected(base, offset, 2, kPages, 3)) return false;
    if (!TemplateSelfCheck("the page's end", kPageCode, kPageRipRefs, 3, kPageBranches, 3)) return false;

    auto* mem = NewBlock(kPageCode, sizeof(kPageCode), kPageResumePtrOff, kPageBlockSize);
    if (!mem) return false;
    const auto           site   = base + kPages[0].at;
    const std::uintptr_t resume = site + 12; // mov [rbp+80],r14
    const std::uintptr_t done   = base + kPages[2].at;
    std::memcpy(mem + kPageResumePtrOff, &resume, sizeof(resume));
    std::memcpy(mem + kPageDonePtrOff, &done, sizeof(done));
    ::FlushInstructionCache(::GetCurrentProcess(), mem, kPageBlockSize);
    g_listBlock[2] = mem;

    REL::GetTrampoline().write_jmp<5>(site, reinterpret_cast<std::uintptr_t>(mem));
    REX::INFO("[NavmeshGuard] the list of pathing query 3 ends where it ends: installed at Fallout4.exe+{:X}.", offset + kPages[0].at);
    return true;
}

bool InstallListFixes()
{
    if (!g_config.fixPathingLists)
    {
        REX::WARN("[NavmeshGuard] bFixPathingLists=false -- the cause behind guard #2 is NOT repaired.");
        return false;
    }
    const bool one = InstallMovedList(0);
    const bool two = InstallMovedList(1);
    const bool three = InstallPageEnd();
    return one || two || three;
}

std::uint64_t ListCount(std::size_t a_copy)
{
    if (!g_listBlock[a_copy]) return 0;
    std::uint64_t v {};
    std::memcpy(&v, g_listBlock[a_copy] + (a_copy == 2 ? kPageCounterOff : kListCounterOff), sizeof(v));
    return v;
}

bool InstallBuildThreadGuard()
{
    if (!g_config.guardBuildThread)
    {
        REX::WARN("[NavmeshGuard] bGuardBuildThread=false -- guard #3 NOT installed.");
        return false;
    }

    const REL::ID id {kBuildThreadID};
    const auto    base = id.address();
    const auto    offset = id.offset();
    const auto    target = base + kBuildPatchDelta;

    if (g_gameBase == 0) g_gameBase = base - offset;
    g_buildSiteOffset = offset + kBuildPatchDelta;

    const auto* got = reinterpret_cast<const std::uint8_t*>(target);
    if (std::memcmp(got, kBuildExpected, sizeof(kBuildExpected)) != 0)
    {
        REX::ERROR("[NavmeshGuard] guard #3 site (ID {}, Fallout4.exe+{:X}) does not start with the expected "
                   "{:02X} {:02X} {:02X} {:02X} {:02X} {:02X} {:02X} {:02X} (found "
                   "{:02X} {:02X} {:02X} {:02X} {:02X} {:02X} {:02X} {:02X}). Either another plugin patched it "
                   "first, or this runtime's layout differs from the one this guard was built against. NOT patching.",
                   kBuildThreadID,
                   g_buildSiteOffset,
                   kBuildExpected[0], kBuildExpected[1], kBuildExpected[2], kBuildExpected[3],
                   kBuildExpected[4], kBuildExpected[5], kBuildExpected[6], kBuildExpected[7],
                   got[0], got[1], got[2], got[3], got[4], got[5], got[6], got[7]);
        return false;
    }

    // The loop tail is the one address here that is a bare offset rather than
    // something decoded out of the instruction stream, so it does not get to be
    // trusted: check that it really is `inc edi / add r14,0x8` before we agree to
    // jump there. Getting this wrong would not crash -- it would silently resume
    // execution in the middle of the wrong basic block.
    const auto* tail = reinterpret_cast<const std::uint8_t*>(base + kBuildLoopTailDelta);
    if (std::memcmp(tail, kBuildLoopTail, sizeof(kBuildLoopTail)) != 0)
    {
        REX::ERROR("[NavmeshGuard] guard #3: the loop tail at Fallout4.exe+{:X} is not the expected "
                   "{:02X} {:02X} {:02X} {:02X} {:02X} {:02X} (found {:02X} {:02X} {:02X} {:02X} {:02X} {:02X}). "
                   "Without a verified place to send a null entry there is nothing safe to do. NOT patching.",
                   offset + kBuildLoopTailDelta,
                   kBuildLoopTail[0], kBuildLoopTail[1], kBuildLoopTail[2],
                   kBuildLoopTail[3], kBuildLoopTail[4], kBuildLoopTail[5],
                   tail[0], tail[1], tail[2], tail[3], tail[4], tail[5]);
        return false;
    }

    // The "this navmesh is deleted/disabled" target comes from the jne's own
    // rel8, not from a second baked-in delta. One fewer thing that can drift.
    const auto  rel8 = static_cast<std::int8_t>(got[sizeof(kBuildExpected)]);
    const auto  continueAddr = target + kBuildPatchLen;
    const auto  skipAddr = static_cast<std::uintptr_t>(static_cast<std::intptr_t>(continueAddr) + rel8);
    const auto  nullAddr = base + kBuildLoopTailDelta;

    auto* tramp = BuildBuildThreadTrampoline(continueAddr, skipAddr, nullAddr);
    if (!tramp)
    {
        REX::ERROR("[NavmeshGuard] failed to allocate the trampoline for guard #3. NOT installed.");
        return false;
    }
    g_buildTrampoline = tramp;

    // write_jmp<5> takes 5 of the test's 7 bytes. The other 4 bytes of the
    // original test-and-branch are deliberately left alone: nothing can reach
    // them after this write (verified -- no branch anywhere in the function
    // targets +0x5ED..+0x5F6), and not writing bytes we do not have to write is
    // the smaller risk.
    REL::GetTrampoline().write_jmp<5>(target, reinterpret_cast<std::uintptr_t>(tramp));

    REX::INFO("[NavmeshGuard] guard #3 installed on the dynamic-navmesh build thread (Address Library ID {}, "
              "Fallout4.exe+{:X}; null entries now resume at +{:X} instead of dereferencing 0x10).",
              kBuildThreadID,
              g_buildSiteOffset,
              offset + kBuildLoopTailDelta);
    return true;
}

bool InstallObstacleTreeGuard()
{
    if (!g_config.guardObstacleTree)
    {
        REX::WARN("[NavmeshGuard] bGuardObstacleTree=false -- guard #4 NOT installed.");
        return false;
    }

    const REL::ID id {kObstacleTreeID};
    const auto    base = id.address();
    const auto    offset = id.offset();
    const auto    target = base + kObstaclePatchDelta;

    if (g_gameBase == 0) g_gameBase = base - offset;
    g_obstacleSiteOffset = offset + kObstaclePatchDelta;

    const auto* got = reinterpret_cast<const std::uint8_t*>(target);
    if (std::memcmp(got, kObstacleExpected, sizeof(kObstacleExpected)) != 0)
    {
        REX::ERROR("[NavmeshGuard] guard #4 site (ID {}, Fallout4.exe+{:X}) does not start with the expected "
                   "{:02X} {:02X} {:02X} {:02X} (found {:02X} {:02X} {:02X} {:02X}). Either another plugin patched "
                   "it first, or this runtime's layout differs from the one this guard was built against. "
                   "NOT patching.",
                   kObstacleTreeID,
                   g_obstacleSiteOffset,
                   kObstacleExpected[0], kObstacleExpected[1], kObstacleExpected[2], kObstacleExpected[3],
                   got[0], got[1], got[2], got[3]);
        return false;
    }

    const auto rel8 = static_cast<std::int8_t>(got[sizeof(kObstacleExpected)]);
    const auto continueAddr = target + kObstaclePatchLen;
    const auto skipAddr = static_cast<std::uintptr_t>(static_cast<std::intptr_t>(continueAddr) + rel8);

    // The skip target is the engine's own "empty subtree" epilogue. Confirm it
    // really is `xor eax,eax / mov [rdx],rax` before agreeing to send a corrupt
    // node there -- that store is what unlinks the bad node from the tree, and it
    // is the entire reason this recovery is self-healing rather than merely
    // survivable. A rel8 that decoded to somewhere else would still "work" right
    // up until it did not.
    static constexpr std::uint8_t kEmptySubtree[] = {0x33, 0xC0, 0x48, 0x89, 0x02};
    const auto* skipBytes = reinterpret_cast<const std::uint8_t*>(skipAddr);
    if (std::memcmp(skipBytes, kEmptySubtree, sizeof(kEmptySubtree)) != 0)
    {
        REX::ERROR("[NavmeshGuard] guard #4: the empty-subtree path at Fallout4.exe+{:X} is not the expected "
                   "33 C0 48 89 02 (found {:02X} {:02X} {:02X} {:02X} {:02X}). Without a verified place to send a "
                   "corrupt node there is nothing safe to do. NOT patching.",
                   offset + (skipAddr - base),
                   skipBytes[0], skipBytes[1], skipBytes[2], skipBytes[3], skipBytes[4]);
        return false;
    }

    auto* tramp = BuildObstacleTrampoline(continueAddr, skipAddr);
    if (!tramp)
    {
        REX::ERROR("[NavmeshGuard] failed to allocate the trampoline for guard #4. NOT installed.");
        return false;
    }
    g_obstacleTrampoline = tramp;

    // Exactly 5 bytes -- test rdi,rdi (3) + je rel8 (2) -- so write_jmp<5>
    // replaces the whole test-and-branch with nothing left over.
    REL::GetTrampoline().write_jmp<5>(target, reinterpret_cast<std::uintptr_t>(tramp));

    REX::INFO("[NavmeshGuard] guard #4 installed on the navmesh obstacle tree walk (Address Library ID {}, Fallout4.exe+{:X}; "
              "nodes that cannot be heap objects are now unlinked at +{:X} instead of being dereferenced).",
              kObstacleTreeID,
              g_obstacleSiteOffset,
              offset + (skipAddr - base));
    return true;
}
} // namespace

// ---------------------------------------------------------------------------

void LoadConfig()
{
    const std::filesystem::path ini {"Data\\F4SE\\Plugins\\CrashGuards.ini"};
    if (!std::filesystem::exists(ini))
    {
        REX::INFO("[NavmeshGuard] no NavmeshGuard.ini found -- using defaults (guard enabled).");
        return;
    }

    const auto path = ini.string();
    const auto readBool = [&](const char* key, bool fallback) {
        char out[64] {};
        ::GetPrivateProfileStringA("NavmeshGuard", key, fallback ? "true" : "false", out, sizeof(out), path.c_str());
        return out[0] == 't' || out[0] == 'T' || out[0] == '1';
    };
    const auto readU32 = [&](const char* key, std::uint32_t fallback) {
        return static_cast<std::uint32_t>(::GetPrivateProfileIntA("NavmeshGuard", key, static_cast<INT>(fallback), path.c_str()));
    };

    g_config.enabled = readBool("bEnabled", g_config.enabled);
    g_config.guardEdgeVertices = readBool("bGuardEdgeVertices", g_config.guardEdgeVertices);
    g_config.fixPathingLists = readBool("bFixPathingLists", g_config.fixPathingLists);
    g_config.guardPathingQuery = readBool("bGuardPathingQuery", g_config.guardPathingQuery);
    g_config.guardBuildThread = readBool("bGuardBuildThread", g_config.guardBuildThread);
    g_config.guardObstacleTree = readBool("bGuardObstacleTree", g_config.guardObstacleTree);
    g_config.logEveryHit = readBool("bLogEveryHit", g_config.logEveryHit);
    g_config.logFirstN = readU32("uLogFirstN", g_config.logFirstN);
    g_config.logEveryNth = readU32("uLogEveryNth", g_config.logEveryNth);

    REX::INFO("[NavmeshGuard] config: bEnabled={}, bGuardEdgeVertices={}, bGuardPathingQuery={}, bGuardBuildThread={}, "
              "bGuardObstacleTree={}, bLogEveryHit={}, uLogFirstN={}, uLogEveryNth={}",
              g_config.enabled,
              g_config.guardEdgeVertices,
              g_config.guardPathingQuery,
              g_config.guardBuildThread,
              g_config.guardObstacleTree,
              g_config.logEveryHit,
              g_config.logFirstN,
              g_config.logEveryNth);
}

const Config& GetConfig() { return g_config; }

std::uint64_t EdgeVerticesInterceptCount() { return g_hits.load(std::memory_order_relaxed); }
std::uint64_t PathingQueryInterceptCount() { return g_queryHits.load(std::memory_order_relaxed); }

// Guard #3 keeps its counter inside the trampoline block rather than in a C++
// atomic: no C++ runs in that hooked frame, the increment is a single
// `inc qword [rip+...]`, and reading it back here is the only access from this
// side. Unsynchronised across the build threads, so a simultaneous double-hit
// could in principle lose a count -- an approximate number is fine for a
// diagnostic, and paying for a `lock` on the hot path would not be.
std::uint64_t BuildThreadInterceptCount() { return BuildReadU64(kBuildCounterOff); }
std::uint64_t ObstacleTreeInterceptCount() { return ObstacleReadU64(kObstacleCounterOff); }

std::uint64_t InterceptCount()
{
    return EdgeVerticesInterceptCount() + PathingQueryInterceptCount() + BuildThreadInterceptCount()
         + ObstacleTreeInterceptCount();
}

void LogSummary(const char* a_reason)
{
    const auto hits = g_hits.load(std::memory_order_relaxed);
    const auto since = hits - g_lastSummaryHits.exchange(hits, std::memory_order_relaxed);
    const auto qhits = g_queryHits.load(std::memory_order_relaxed);
    const auto qsince = qhits - g_queryLastSummaryHits.exchange(qhits, std::memory_order_relaxed);
    const auto bhits = BuildThreadInterceptCount();
    const auto bsince = bhits - g_buildLastSummary;
    g_buildLastSummary = bhits;
    const auto ohits = ObstacleTreeInterceptCount();
    const auto osince = ohits - g_obstacleLastSummary;
    g_obstacleLastSummary = ohits;

    // How often the mistake behind guard #2 would have happened. Not each one would have crashed: the old memory often still holds the right values.
    if (g_listBlock[0] || g_listBlock[1] || g_listBlock[2])
        REX::INFO("[NavmeshGuard] [{}] pathing lists: {} + {} moved while they were read, {} ended with a full page and grew. Each went on in the right place.", a_reason, ListCount(0), ListCount(1), ListCount(2));

    // Called on every save as well as on load, so the log gets a heartbeat all
    // session long. Without one, a summary printed seconds after startup is the
    // last line in the file no matter how long you then play -- which cannot
    // distinguish "the guard sat there and nothing ever went wrong" from "the
    // guard stopped running". Those need to be tellable apart to test anything.
    if (hits == 0 && qhits == 0 && bhits == 0 && ohits == 0)
    {
        REX::INFO("[NavmeshGuard] [{}] still zero navmesh faults intercepted (guards active, nothing to catch).", a_reason);
        return;
    }

    // Deliberately reported per guard rather than as one total. They are two
    // different call sites of the same underlying use-after-free, and which one
    // is firing says which way the race is losing -- collapsing them into a
    // single number would throw that away.
    if (hits != 0)
    {
        REX::WARN("[NavmeshGuard] [{}] guard #1 (GetEdgeVertices): {} fault(s) this session (+{} since the last report, {} logged in "
                  "detail). Each would have been a hard CTD at Fallout4.exe+1E10CF5.",
                  a_reason,
                  hits,
                  since,
                  g_logged.load(std::memory_order_relaxed));
    }
    if (qhits != 0)
    {
        REX::WARN("[NavmeshGuard] [{}] guard #2 (pathing navmesh query): {} fault(s) this session (+{} since the last report, {} "
                  "logged in detail). Each would have been a hard CTD around Fallout4.exe+799ACA.",
                  a_reason,
                  qhits,
                  qsince,
                  g_queryLogged.load(std::memory_order_relaxed));
    }
    if (bhits != 0)
    {
        // The index/count pair is the diagnosis, not decoration: index < count
        // means the array really did hold a null pointer, index >= count means
        // the walk ran off the end of it. Both fault identically at +0x5ED
        // (rbx is 0 either way), and they are different bugs upstream.
        const auto idx = BuildReadU32(kBuildLastIndexOff);
        const auto cnt = BuildReadU32(kBuildLastCountOff);
        REX::WARN("[NavmeshGuard] [{}] guard #3 (dynamic-navmesh build thread): {} null entr{} skipped this session (+{} since the "
                  "last report). Last was index {} of {} -- {}. Each would have been a hard CTD at Fallout4.exe+{:X}.",
                  a_reason,
                  bhits,
                  bhits == 1 ? "y" : "ies",
                  bsince,
                  idx,
                  cnt,
                  idx < cnt ? "a null pointer in the array" : "an index past the end of the array",
                  g_buildSiteOffset);
    }
    if (ohits != 0)
    {
        REX::WARN("[NavmeshGuard] [{}] guard #4 (navmesh obstacle tree): {} corrupt node(s) unlinked this session (+{} since the "
                  "last report). Last was {:#018x} [{}] in slot {:#018x}. Each would have been a hard CTD at "
                  "Fallout4.exe+{:X}.",
                  a_reason,
                  ohits,
                  osince,
                  ObstacleReadU64(kObstacleLastNodeOff),
                  ClassifySelf(reinterpret_cast<void*>(ObstacleReadU64(kObstacleLastNodeOff))),
                  ObstacleReadU64(kObstacleLastSlotOff),
                  g_obstacleSiteOffset);
    }
}

bool Install()
{
    if (g_installed.load(std::memory_order_acquire)) return true;

    if (!g_config.enabled)
    {
        REX::WARN("[NavmeshGuard] bEnabled=false in NavmeshGuard.ini -- no guards installed, navmesh faults will crash as usual.");
        return false;
    }

    const bool one = InstallEdgeVerticesGuard();
    const bool lists = InstallListFixes();
    const bool two = InstallPathingQueryGuard();
    const bool three = InstallBuildThreadGuard();
    const bool four = InstallObstacleTreeGuard();

    g_installed.store(lists || one || two || three || four, std::memory_order_release);

    if (!lists && !one && !two && !three && !four)
    {
        REX::ERROR("[NavmeshGuard] no guard could be installed -- navmesh faults will crash as usual.");
        return false;
    }
    return true;
}
} // namespace NavmeshGuard
