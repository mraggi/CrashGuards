#include "pch.h"

#include "BufferGuard.hpp"

#include <Windows.h>
// wingdi.h defines ERROR as 0, which turns every REX::ERROR(...) into
// REX::0(...) -> C2589. CommonLibF4 does the same #undef wherever it has to
// include <Windows.h>; keep this immediately after the include.
#undef ERROR

#include <atomic>
#include <bit>
#include <cstring>
#include <filesystem>
#include <intrin.h>

namespace BufferGuard
{
namespace
{
// What goes wrong in the game, and why this helps: docs/BufferGuard.md

constexpr std::uint64_t kWaitBufferUntilReadyID = 2276804;

// The 5 bytes we replace with a jmp: `test rcx,rcx` + `je <epilogue>`.
// Verified against 1.11.221 (Fallout4.exe md5 28bbce1dfd3a7f018cd4b238bee3fbb3).
constexpr std::uint8_t kExpectedPrologue[5] = {0x48, 0x85, 0xC9, 0x74, 0x7B};
constexpr std::uint64_t kCleanupCommandBufferID = 2276988;
constexpr std::uint64_t kBatchSubmitFuncID = 2276979;
constexpr std::size_t   kBatchPatchOffset  = 0x824;
constexpr std::size_t   kBatchContOffset   = 0x829;
constexpr std::size_t   kBatchSkipOffset   = 0x85F;

// `mov rcx,[rdi]` + `je +0x36` -- exactly the 5 bytes write_jmp<5> replaces,
// and +0x829 is the next instruction boundary.
constexpr std::uint8_t kBatchPrologue[5] = {0x48, 0x8B, 0x0F, 0x74, 0x36};
constexpr std::size_t kBatch2PatchOffset    = 0x8A8;
constexpr std::size_t kBatch2HealthyOffset  = 0x8BD;
constexpr std::size_t kBatch2FallbackOffset = 0x8AD;
constexpr std::uint8_t kBatch2Prologue[5] = {0x48, 0x85, 0xD2, 0x75, 0x10};

// `mov [rsp+8], rbx` -- position-independent, so unlike the first hook this
// thunk CAN simply replay the stolen bytes.
constexpr std::uint8_t kCleanupPrologue[5] = {0x48, 0x89, 0x5C, 0x24, 0x08};

// Address space sanity bounds. Below 64 KiB is the permanently-unmapped null
// page; above the 47-bit user limit is non-canonical on x86-64.
constexpr std::uintptr_t kMinValidPtr = 0x10000;
constexpr std::uintptr_t kMaxValidPtr = 0x7FFFFFFFFFFFULL;

using WaitBuffer_t = void (*)(void*, void*);
using Cleanup_t    = void (*)(void*, void*);

WaitBuffer_t g_original = nullptr;
Cleanup_t    g_originalCleanup = nullptr;

Config           g_config {};
std::uintptr_t   g_gameBase = 0;
std::atomic_bool g_installed {false};
std::atomic_bool g_installedCleanup {false};
std::atomic<std::uint64_t> g_hits {0};
std::atomic<std::uint64_t> g_logged {0};
std::atomic<std::uint64_t> g_lastSummaryHits {0};
// Faults swallowed inside CleanupCommandBuffer. Counted separately from
// g_hits: those are pointers rejected before any dereference, these are
// genuine access violations caught after the fact, and conflating the two
// would make the log lie about which guard is doing the work.
std::atomic<std::uint64_t> g_cleanupHits {0};
std::atomic<std::uint64_t> g_cleanupLogged {0};
std::atomic_bool g_installedBatch {false};
// Incremented directly by the batch stub's machine code (`lock inc [rax]`),
// never from C++. Must therefore be a plain 64-bit integer with a stable
// address -- std::atomic<uint64_t> is layout-compatible here but taking the
// address of its storage from asm is cleaner expressed as a raw counter.
volatile std::uint64_t g_batchSkips = 0;
volatile std::uint64_t g_batch2Skips = 0;
std::atomic_bool g_installedBatch2 {false};

// Cheap, allocation-free, no syscalls -- this runs on every draw call.
// Deliberately conservative: it only rejects values that CANNOT be valid object
// pointers, so a false positive (and thus a wrongly skipped draw) is not
// possible short of the engine handing out misaligned objects.
inline bool IsImpossiblePointer(const void* a_ptr) noexcept
{
    const auto v = reinterpret_cast<std::uintptr_t>(a_ptr);
    if (v < kMinValidPtr || v > kMaxValidPtr) return true;
    return (v & (static_cast<std::uintptr_t>(g_config.requiredAlign) - 1)) != 0;
}

bool ShouldLog(std::uint64_t a_hitIndex) noexcept
{
    if (g_config.logEveryHit) return true;
    if (a_hitIndex <= g_config.logFirstN) return true;
    const auto nth = g_config.logEveryNth;
    return nth != 0 && (a_hitIndex % nth) == 0;
}

// Only called on the (rare) bad-pointer path, never on the fast path.
void ReportBadBuffer(const void* a_buffer, const void* a_context, const void* a_caller, std::uint64_t a_hitIndex)
{
    const auto raw = reinterpret_cast<std::uintptr_t>(a_buffer);

    // Split the value into its two 32-bit halves and show each as a float. The
    // whole reason to log this is to confirm (or refute) that the field holds
    // geometry/material data rather than a pointer.
    const auto lo = static_cast<std::uint32_t>(raw & 0xFFFFFFFFULL);
    const auto hi = static_cast<std::uint32_t>(raw >> 32);
    const float loF = std::bit_cast<float>(lo);
    const float hiF = std::bit_cast<float>(hi);

    // Caller offset inside Fallout4.exe: this is the single most useful field
    // in the log. It identifies the exact call site in BSBatchRenderer that
    // loaded the bad pointer, which is what pins down which structure field is
    // being misread.
    const auto callerRaw = reinterpret_cast<std::uintptr_t>(a_caller);
    const auto callerOff = (g_gameBase && callerRaw > g_gameBase) ? (callerRaw - g_gameBase) : 0;

    REX::WARN("[BufferGuard] bad Buffer* #{}: value=0x{:016X} (as floats: lo={}, hi={}), context=0x{:016X}, "
              "caller=Fallout4.exe+{:X}",
              a_hitIndex,
              raw,
              loF,
              hiF,
              reinterpret_cast<std::uintptr_t>(a_context),
              callerOff);

    if (!g_config.logPlayerPos) return;

    // Read-only peek at the player so the log says WHERE this happened. Guarded
    // at every step -- this runs on the render thread and must never be the
    // thing that takes the game down.
    if (auto* player = RE::PlayerCharacter::GetSingleton())
    {
        const auto pos = player->GetPosition();
        std::uint32_t cellID = 0;
        if (auto* cell = player->GetParentCell()) cellID = cell->GetFormID();
        REX::WARN("[BufferGuard]     player at ({:.1f}, {:.1f}, {:.1f}), cell 0x{:08X}", pos.x, pos.y, pos.z, cellID);
    }
}

void Hooked_WaitBufferUntilReady(void* a_buffer, void* a_context)
{
    // Replicates the function's own `test rcx,rcx / je <ret>`.
    if (!a_buffer) return;

    if (IsImpossiblePointer(a_buffer)) [[unlikely]]
    {
        const auto hit = g_hits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ShouldLog(hit))
        {
            g_logged.fetch_add(1, std::memory_order_relaxed);
            ReportBadBuffer(a_buffer, a_context, _ReturnAddress(), hit);
        }

        // Treat it exactly as the engine treats null: do nothing and return.
        // With bSkipBadBuffers=false we fall through and crash on purpose,
        // which is how you confirm a crash you are still seeing is this one.
        if (g_config.skipBadBuffers) return;
    }

    g_original(a_buffer, a_context);
}

// Everything the CleanupCommandBuffer fault handler needs to do lives here,
// out of line. MSVC rejects __try in any frame that requires object unwinding
// (C2712), and REX's formatting creates temporaries -- so the __except block
// below must call this rather than do the work inline.
void HandleCleanupFault() noexcept
{
    const auto hit = g_cleanupHits.fetch_add(1, std::memory_order_relaxed) + 1;

    bool shouldLog = g_config.logEveryHit || hit <= g_config.logFirstN;
    if (!shouldLog && g_config.logEveryNth != 0) shouldLog = (hit % g_config.logEveryNth) == 0;
    if (!shouldLog) return;

    g_cleanupLogged.fetch_add(1, std::memory_order_relaxed);

    REX::WARN("[BufferGuard] access violation #{} swallowed inside BSGraphics::Renderer::CleanupCommandBuffer "
              "(release chain hit a poisoned slot).",
              hit);

    if (!g_config.logPlayerPos) return;
    if (auto* player = RE::PlayerCharacter::GetSingleton())
    {
        const auto pos = player->GetPosition();
        std::uint32_t cellID = 0;
        if (auto* cell = player->GetParentCell()) cellID = cell->GetFormID();
        REX::WARN("[BufferGuard]     player at ({:.1f}, {:.1f}, {:.1f}), cell 0x{:08X}", pos.x, pos.y, pos.z, cellID);
    }
}

// Only ever swallow the two fault codes that mean "bad pointer". Anything else
// (illegal instruction, stack overflow, C++ exception, ...) must keep
// propagating -- silently eating those would hide real bugs.
int CleanupFaultFilter(unsigned int a_code) noexcept
{
    return (a_code == 0xC0000005u /* ACCESS_VIOLATION */ || a_code == 0xC0000006u /* IN_PAGE_ERROR */)
             ? EXCEPTION_EXECUTE_HANDLER
             : EXCEPTION_CONTINUE_SEARCH;
}

void Hooked_CleanupCommandBuffer(void* a_this, void* a_buffer)
{
    __try
    {
        g_originalCleanup(a_this, a_buffer);
    }
    __except (CleanupFaultFilter(GetExceptionCode()))
    {
        HandleCleanupFault();
    }
}

// Emits the batch-submit branch stub. Layout (offsets are computed, not
// hardcoded, so the rel32s cannot drift out of sync with the instructions):
//
//   mov  rcx,[rdi]                 ; replayed from the patched bytes
//   cmp  byte [r15+0x2a],0
//   je   plain_skip                ; the engine's original condition
//   mov  rax,[r14+0x8]             ; the field that holds the poison
//   test rax,rax        / je  poison_skip
//   test al,7           / jne poison_skip     ; misaligned -> not a pointer
//   cmp  rax,0x10000    / jb  poison_skip     ; null page  -> not a pointer
//   jmp  [rip+cont]                ; healthy: continue as normal
// poison_skip:
//   mov  rax,&g_batchSkips / lock inc [rax]   ; count it for the log
// plain_skip:
//   jmp  [rip+skip]                ; -> engine's "bind nulls" path
//
// rax is safe to clobber: both exits overwrite it before any read.
void* BuildBatchStub(std::uintptr_t a_cont, std::uintptr_t a_skip)
{
    constexpr std::size_t kSize = 96;

    auto* m = static_cast<std::uint8_t*>(REL::GetTrampoline().allocate(kSize));
    if (!m) return nullptr;

    std::size_t i = 0;
    const auto emit = [&](std::initializer_list<std::uint8_t> bytes) {
        for (auto b : bytes) m[i++] = b;
    };

    emit({0x48, 0x8B, 0x0F});                    // mov rcx,[rdi]
    emit({0x41, 0x80, 0x7F, 0x2A, 0x00});        // cmp byte [r15+0x2a],0
    const std::size_t j1 = i; emit({0x0F, 0x84, 0, 0, 0, 0});   // je  plain_skip
    emit({0x49, 0x8B, 0x46, 0x08});              // mov rax,[r14+0x8]
    emit({0x48, 0x85, 0xC0});                    // test rax,rax
    const std::size_t j2 = i; emit({0x0F, 0x84, 0, 0, 0, 0});   // je  poison_skip
    emit({0xA8, 0x07});                          // test al,7
    const std::size_t j3 = i; emit({0x0F, 0x85, 0, 0, 0, 0});   // jne poison_skip
    emit({0x48, 0x3D, 0x00, 0x00, 0x01, 0x00});  // cmp rax,0x10000
    const std::size_t j4 = i; emit({0x0F, 0x82, 0, 0, 0, 0});   // jb  poison_skip

    const std::size_t contJmp = i; emit({0xFF, 0x25, 0, 0, 0, 0});   // jmp [rip+d]

    const std::size_t poisonSkip = i;
    emit({0x48, 0xB8});                          // mov rax, imm64
    const auto counter = reinterpret_cast<std::uint64_t>(&g_batchSkips);
    std::memcpy(m + i, &counter, sizeof(counter));
    i += sizeof(counter);
    emit({0xF0, 0x48, 0xFF, 0x00});              // lock inc qword [rax]

    const std::size_t plainSkip = i;
    const std::size_t skipJmp = i; emit({0xFF, 0x25, 0, 0, 0, 0}); // jmp [rip+d]

    const std::size_t contSlot = i;
    std::memcpy(m + i, &a_cont, sizeof(a_cont));
    i += sizeof(a_cont);
    const std::size_t skipSlot = i;
    std::memcpy(m + i, &a_skip, sizeof(a_skip));
    i += sizeof(a_skip);

    // Patch the rel32 displacements now that every label position is known.
    const auto patchRel32 = [&](std::size_t a_at, std::size_t a_target) {
        const auto rel = static_cast<std::int32_t>(a_target - (a_at + 6));
        std::memcpy(m + a_at + 2, &rel, sizeof(rel));
    };
    patchRel32(j1, plainSkip);
    patchRel32(j2, poisonSkip);
    patchRel32(j3, poisonSkip);
    patchRel32(j4, poisonSkip);
    patchRel32(contJmp, contSlot);
    patchRel32(skipJmp, skipSlot);

    return m;
}

// Stub for the second poisoned field. Simpler than the first: the value under
// test is already in rdx, so nothing needs a scratch register except the
// counter bump on the fallback path (rax, which both exits overwrite before
// any read -- the fallback's first real act is a call, which clobbers it).
void* BuildBatch2Stub(std::uintptr_t a_healthy, std::uintptr_t a_fallback)
{
    constexpr std::size_t kSize = 80;

    auto* m = static_cast<std::uint8_t*>(REL::GetTrampoline().allocate(kSize));
    if (!m) return nullptr;

    std::size_t i = 0;
    const auto emit = [&](std::initializer_list<std::uint8_t> bytes) {
        for (auto b : bytes) m[i++] = b;
    };

    emit({0x48, 0x85, 0xD2});                                   // test rdx,rdx
    const std::size_t j1 = i; emit({0x0F, 0x84, 0, 0, 0, 0});    // je  fallback
    emit({0x48, 0x81, 0xFA, 0x00, 0x00, 0x01, 0x00});           // cmp rdx,0x10000
    const std::size_t j2 = i; emit({0x0F, 0x82, 0, 0, 0, 0});    // jb  fallback
    emit({0xF6, 0xC2, 0x07});                                   // test dl,7
    const std::size_t j3 = i; emit({0x0F, 0x85, 0, 0, 0, 0});    // jne fallback

    const std::size_t healthyJmp = i; emit({0xFF, 0x25, 0, 0, 0, 0});

    const std::size_t fallback = i;
    emit({0x48, 0xB8});
    const auto counter = reinterpret_cast<std::uint64_t>(&g_batch2Skips);
    std::memcpy(m + i, &counter, sizeof(counter));
    i += sizeof(counter);
    emit({0xF0, 0x48, 0xFF, 0x00});                             // lock inc [rax]
    // Null is the game's own normal way in here (its `test rdx,rdx / jne`), so it is not counted.
    const std::size_t fallbackJmp = i; emit({0xFF, 0x25, 0, 0, 0, 0});

    const std::size_t healthySlot = i;
    std::memcpy(m + i, &a_healthy, sizeof(a_healthy)); i += sizeof(a_healthy);
    const std::size_t fallbackSlot = i;
    std::memcpy(m + i, &a_fallback, sizeof(a_fallback)); i += sizeof(a_fallback);

    const auto patchRel32 = [&](std::size_t a_at, std::size_t a_target) {
        const auto rel = static_cast<std::int32_t>(a_target - (a_at + 6));
        std::memcpy(m + a_at + 2, &rel, sizeof(rel));
    };
    patchRel32(j1, fallbackJmp);
    patchRel32(j2, fallback);
    patchRel32(j3, fallback);
    patchRel32(healthyJmp, healthySlot);
    patchRel32(fallbackJmp, fallbackSlot);

    return m;
}

// Builds a "call the real function" thunk: optionally replay the stolen bytes,
// then an absolute jump back to target+5. Absolute (rather than a rel32 jmp)
// because the trampoline block and the game's .text are within 2 GB of each
// other but this DLL need not be.
//
// a_replay is null for WaitBufferUntilReady: its stolen bytes are
// `test rcx,rcx` plus a *relative* `je`, and a relative jump cannot be
// relocated into the trampoline without being rewritten. The C++ hook
// reproduces that null test directly instead, and the thunk jumps straight to
// target+5 -- which objdump confirms is an instruction boundary. For
// CleanupCommandBuffer the stolen bytes are a position-independent
// `mov [rsp+8], rbx`, so they are replayed normally.
void* BuildThunk(std::uintptr_t a_target, const std::uint8_t* a_replay, std::size_t a_replayLen)
{
    const std::size_t thunkSize = a_replayLen + 6 + 8;

    auto* mem = static_cast<std::uint8_t*>(REL::GetTrampoline().allocate(thunkSize));
    if (!mem) return nullptr;

    std::size_t at = 0;
    if (a_replay && a_replayLen)
    {
        std::memcpy(mem, a_replay, a_replayLen);
        at += a_replayLen;
    }

    mem[at++] = 0xFF; // jmp qword ptr [rip+0]
    mem[at++] = 0x25;
    mem[at++] = 0x00;
    mem[at++] = 0x00;
    mem[at++] = 0x00;
    mem[at++] = 0x00;

    // Always +5: five bytes are what write_jmp<5> overwrites at the target.
    const std::uint64_t resume = a_target + 5;
    std::memcpy(mem + at, &resume, sizeof(resume));

    return mem;
}
} // namespace

// ---------------------------------------------------------------------------

void LoadConfig()
{
    const std::filesystem::path ini {"Data\\F4SE\\Plugins\\CrashGuards.ini"};
    if (!std::filesystem::exists(ini))
    {
        REX::INFO("[BufferGuard] no BufferGuard.ini found -- using defaults (guard enabled).");
        return;
    }

    const auto path = ini.string();
    const auto readBool = [&](const char* key, bool fallback) {
        char out[64] {};
        ::GetPrivateProfileStringA("BufferGuard", key, fallback ? "true" : "false", out, sizeof(out), path.c_str());
        return out[0] == 't' || out[0] == 'T' || out[0] == '1';
    };
    const auto readU32 = [&](const char* key, std::uint32_t fallback) {
        return static_cast<std::uint32_t>(::GetPrivateProfileIntA("BufferGuard", key, static_cast<INT>(fallback), path.c_str()));
    };

    g_config.enabled = readBool("bEnabled", g_config.enabled);
    g_config.guardCleanup = readBool("bGuardCleanup", g_config.guardCleanup);
    g_config.guardBatch = readBool("bGuardBatchSubmit", g_config.guardBatch);
    g_config.skipBadBuffers = readBool("bSkipBadBuffers", g_config.skipBadBuffers);
    g_config.logEveryHit = readBool("bLogEveryHit", g_config.logEveryHit);
    g_config.logPlayerPos = readBool("bLogPlayerPos", g_config.logPlayerPos);
    g_config.logFirstN = readU32("uLogFirstN", g_config.logFirstN);
    g_config.logEveryNth = readU32("uLogEveryNth", g_config.logEveryNth);
    g_config.requiredAlign = readU32("uRequiredAlign", g_config.requiredAlign);

    // Alignment must be a power of two or the mask test is nonsense.
    const auto a = g_config.requiredAlign;
    if (a == 0 || (a & (a - 1)) != 0)
    {
        REX::WARN("[BufferGuard] uRequiredAlign={} is not a power of two -- falling back to 8.", a);
        g_config.requiredAlign = 8;
    }

    REX::INFO("[BufferGuard] config: bEnabled={}, bGuardCleanup={}, bSkipBadBuffers={}, bLogEveryHit={}, bLogPlayerPos={}, "
              "uLogFirstN={}, uLogEveryNth={}, uRequiredAlign={}",
              g_config.enabled,
              g_config.guardCleanup,
              g_config.skipBadBuffers,
              g_config.logEveryHit,
              g_config.logPlayerPos,
              g_config.logFirstN,
              g_config.logEveryNth,
              g_config.requiredAlign);
}

const Config& GetConfig() { return g_config; }

std::uint64_t InterceptCount() { return g_hits.load(std::memory_order_relaxed); }

bool InstallBatchGuard()
{
    if (g_installedBatch.load(std::memory_order_acquire)) return true;

    if (!g_config.guardBatch)
    {
        REX::INFO("[BufferGuard] bGuardBatchSubmit=false -- batch-submit call site left unguarded.");
        return false;
    }

    const REL::ID id {kBatchSubmitFuncID};
    const auto    base = id.address();
    const auto    target = base + kBatchPatchOffset;

    if (std::memcmp(reinterpret_cast<const void*>(target), kBatchPrologue, sizeof(kBatchPrologue)) != 0)
    {
        const auto* got = reinterpret_cast<const std::uint8_t*>(target);
        REX::ERROR("[BufferGuard] batch-submit site at Fallout4.exe+{:X} does not start with the expected bytes "
                   "48 8B 0F 74 36 (found {:02X} {:02X} {:02X} {:02X} {:02X}). NOT patching this one.",
                   id.offset() + kBatchPatchOffset,
                   got[0],
                   got[1],
                   got[2],
                   got[3],
                   got[4]);
        return false;
    }

    auto* stub = BuildBatchStub(base + kBatchContOffset, base + kBatchSkipOffset);
    if (!stub)
    {
        REX::ERROR("[BufferGuard] failed to allocate the batch-submit stub. That guard NOT installed.");
        return false;
    }

    REL::GetTrampoline().write_jmp<5>(target, reinterpret_cast<std::uintptr_t>(stub));

    g_installedBatch.store(true, std::memory_order_release);

    REX::INFO("[BufferGuard] guard installed on the batch-submit site (Address Library ID {}, Fallout4.exe+{:X}); "
              "poisoned buffers now take the engine's own bind-nulls path.",
              kBatchSubmitFuncID,
              id.offset() + kBatchPatchOffset);
    return true;
}

bool InstallBatch2Guard()
{
    if (g_installedBatch2.load(std::memory_order_acquire)) return true;
    if (!g_config.guardBatch) return false;

    const REL::ID id {kBatchSubmitFuncID};
    const auto    base = id.address();
    const auto    target = base + kBatch2PatchOffset;

    if (std::memcmp(reinterpret_cast<const void*>(target), kBatch2Prologue, sizeof(kBatch2Prologue)) != 0)
    {
        const auto* got = reinterpret_cast<const std::uint8_t*>(target);
        REX::ERROR("[BufferGuard] second batch site at Fallout4.exe+{:X} does not start with 48 85 D2 75 10 "
                   "(found {:02X} {:02X} {:02X} {:02X} {:02X}). NOT patching this one.",
                   id.offset() + kBatch2PatchOffset,
                   got[0], got[1], got[2], got[3], got[4]);
        return false;
    }

    auto* stub = BuildBatch2Stub(base + kBatch2HealthyOffset, base + kBatch2FallbackOffset);
    if (!stub)
    {
        REX::ERROR("[BufferGuard] failed to allocate the second batch stub. That guard NOT installed.");
        return false;
    }

    REL::GetTrampoline().write_jmp<5>(target, reinterpret_cast<std::uintptr_t>(stub));
    g_installedBatch2.store(true, std::memory_order_release);

    REX::INFO("[BufferGuard] guard installed on the second batch field (Fallout4.exe+{:X}); "
              "poisoned buffers now take the engine's [r14+0x10] fallback.",
              id.offset() + kBatch2PatchOffset);
    return true;
}

bool InstallCleanupGuard()
{
    if (g_installedCleanup.load(std::memory_order_acquire)) return true;

    if (!g_config.guardCleanup)
    {
        REX::INFO("[BufferGuard] bGuardCleanup=false -- CleanupCommandBuffer left unguarded.");
        return false;
    }

    const REL::ID id {kCleanupCommandBufferID};
    const auto    offset = id.offset();
    const auto    target = id.address();

    if (std::memcmp(reinterpret_cast<const void*>(target), kCleanupPrologue, sizeof(kCleanupPrologue)) != 0)
    {
        const auto* got = reinterpret_cast<const std::uint8_t*>(target);
        REX::ERROR("[BufferGuard] BSGraphics::Renderer::CleanupCommandBuffer at Fallout4.exe+{:X} does not start with the expected "
                   "bytes 48 89 5C 24 08 (found {:02X} {:02X} {:02X} {:02X} {:02X}). NOT patching this one.",
                   offset,
                   got[0],
                   got[1],
                   got[2],
                   got[3],
                   got[4]);
        return false;
    }

    g_originalCleanup =
      reinterpret_cast<Cleanup_t>(BuildThunk(target, kCleanupPrologue, sizeof(kCleanupPrologue)));
    if (!g_originalCleanup)
    {
        REX::ERROR("[BufferGuard] failed to allocate the CleanupCommandBuffer thunk. That guard NOT installed.");
        return false;
    }

    REL::GetTrampoline().write_jmp<5>(target, reinterpret_cast<std::uintptr_t>(Hooked_CleanupCommandBuffer));

    g_installedCleanup.store(true, std::memory_order_release);

    REX::INFO("[BufferGuard] guard installed on BSGraphics::Renderer::CleanupCommandBuffer "
              "(Address Library ID {}, Fallout4.exe+{:X}).",
              kCleanupCommandBufferID,
              offset);
    return true;
}

void LogSummary(const char* a_reason)
{
    const auto hits = g_hits.load(std::memory_order_relaxed);
    const auto cleanupHits = g_cleanupHits.load(std::memory_order_relaxed);
    // Copied out of the volatile counter: std::format cannot bind a
    // volatile-qualified argument (C2338).
    const std::uint64_t batchSkips = g_batchSkips;
    const std::uint64_t batch2Skips = g_batch2Skips;
    const auto since = hits - g_lastSummaryHits.exchange(hits, std::memory_order_relaxed);

    if (hits == 0 && cleanupHits == 0 && batchSkips == 0 && batch2Skips == 0)
    {
        REX::INFO("[BufferGuard] [{}] still zero faults seen on either guard (both active, nothing to catch).", a_reason);
        return;
    }

    REX::WARN("[BufferGuard] [{}] WaitBufferUntilReady: {} bad pointer(s) rejected (+{} since last report, {} logged). "
              "CleanupCommandBuffer: {} access violation(s) swallowed ({} logged). "
              "Batch-submit: {} routed to bind-nulls, {} routed to the [r14+0x10] fallback.",
              a_reason,
              hits,
              since,
              g_logged.load(std::memory_order_relaxed),
              cleanupHits,
              g_cleanupLogged.load(std::memory_order_relaxed),
              batchSkips,
              batch2Skips);
}

bool Install()
{
    if (g_installed.load(std::memory_order_acquire)) return true;

    if (!g_config.enabled)
    {
        REX::WARN("[BufferGuard] bEnabled=false in BufferGuard.ini -- guard NOT installed, bad buffers will crash as usual.");
        return false;
    }

    const REL::ID id {kWaitBufferUntilReadyID};
    const auto    offset = id.offset();
    const auto    target = id.address();

    g_gameBase = target - offset;

    // Refuse to patch anything that is not byte-for-byte the prologue analysed
    // above. A wrong 5-byte overwrite here would corrupt the renderer for the
    // whole session; declining to install merely leaves the user where they were.
    if (std::memcmp(reinterpret_cast<const void*>(target), kExpectedPrologue, sizeof(kExpectedPrologue)) != 0)
    {
        const auto* got = reinterpret_cast<const std::uint8_t*>(target);
        REX::ERROR("[BufferGuard] BSGraphics::WaitBufferUntilReady at Fallout4.exe+{:X} does not start with the expected bytes "
                   "48 85 C9 74 7B (found {:02X} {:02X} {:02X} {:02X} {:02X}). Either another plugin hooked it first, "
                   "or this runtime's layout differs from the one this guard was built against. NOT patching.",
                   offset,
                   got[0],
                   got[1],
                   got[2],
                   got[3],
                   got[4]);
        return false;
    }

    g_original = reinterpret_cast<WaitBuffer_t>(BuildThunk(target, nullptr, 0));
    if (!g_original)
    {
        REX::ERROR("[BufferGuard] failed to allocate the call-through thunk. Guard NOT installed.");
        return false;
    }

    REL::GetTrampoline().write_jmp<5>(target, reinterpret_cast<std::uintptr_t>(Hooked_WaitBufferUntilReady));

    g_installed.store(true, std::memory_order_release);

    REX::INFO("[BufferGuard] guard installed on BSGraphics::WaitBufferUntilReady (Address Library ID {}, Fallout4.exe+{:X}).",
              kWaitBufferUntilReadyID,
              offset);

    InstallCleanupGuard();
    InstallBatchGuard();
    InstallBatch2Guard();
    return true;
}
} // namespace BufferGuard
