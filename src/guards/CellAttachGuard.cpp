#include "pch.h"

#include "CellAttachGuard.hpp"

#include <Windows.h>
// wingdi.h defines ERROR as 0, which turns every REX::ERROR(...) into
// REX::0(...) -> C2589. CommonLibF4 does the same #undef wherever it has to
// include <Windows.h>; keep this immediately after the include.
#undef ERROR

#include <atomic>
#include <cstring>
#include <filesystem>
#include <intrin.h>

namespace CellAttachGuard
{
namespace
{
// What goes wrong in the game, and why this helps: docs/CellAttachGuard.md

constexpr std::uint64_t kGetLocationID = 2200179;

// `push rbx` + `sub rsp,0x20` -- two whole, position-independent instructions,
// replayable in the call-through thunk. Verified against 1.11.221
// (Fallout4.exe md5 28bbce1dfd3a7f018cd4b238bee3fbb3).
constexpr std::uint8_t kExpectedPrologue[6] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20};

using GetLocation_t = void* (*)(void*);

GetLocation_t g_original = nullptr;

Config           g_config {};
std::uintptr_t   g_gameBase = 0;
std::atomic_bool g_installed {false};
std::atomic<std::uint64_t> g_hits {0};
std::atomic<std::uint64_t> g_logged {0};

bool ShouldLog(std::uint64_t a_hitIndex) noexcept
{
    if (g_config.logEveryHit) return true;
    if (a_hitIndex <= g_config.logFirstN) return true;
    const auto nth = g_config.logEveryNth;
    return nth != 0 && (a_hitIndex % nth) == 0;
}

// Only called on the (rare) null-this path, never on the fast path.
void ReportNullCell(const void* a_caller, std::uint64_t a_hitIndex)
{
    const auto callerRaw = reinterpret_cast<std::uintptr_t>(a_caller);
    const auto callerOff = (g_gameBase && callerRaw > g_gameBase) ? (callerRaw - g_gameBase) : 0;

    REX::WARN("[CellAttachGuard] null TESObjectCELL* reached GetLocation() #{}: caller=Fallout4.exe+{:X}",
              a_hitIndex,
              callerOff);

    if (auto* player = RE::PlayerCharacter::GetSingleton())
    {
        const auto pos = player->GetPosition();
        std::uint32_t cellID = 0;
        if (auto* cell = player->GetParentCell()) cellID = cell->GetFormID();
        REX::WARN("[CellAttachGuard]     player at ({:.1f}, {:.1f}, {:.1f}), cell 0x{:08X}", pos.x, pos.y, pos.z, cellID);
    }
}

void* Hooked_GetLocation(void* a_this)
{
    if (!a_this) [[unlikely]]
    {
        const auto hit = g_hits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ShouldLog(hit))
        {
            g_logged.fetch_add(1, std::memory_order_relaxed);
            ReportNullCell(_ReturnAddress(), hit);
        }
        // Matches the function's own "nothing to report" exit -- see the
        // analysis above.
        return nullptr;
    }

    return g_original(a_this);
}

// Call-through thunk: replay the stolen prologue, then an absolute jump to
// target+6. Same technique as BufferGuard::BuildThunk.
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

    // Always +6: six bytes are what write_jmp<6> overwrites at the target.
    const std::uint64_t resume = a_target + sizeof(kExpectedPrologue);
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
        REX::INFO("[CellAttachGuard] no CellAttachGuard.ini found -- using defaults (guard enabled).");
        return;
    }

    const auto path = ini.string();
    const auto readBool = [&](const char* key, bool fallback) {
        char out[64] {};
        ::GetPrivateProfileStringA("CellAttachGuard", key, fallback ? "true" : "false", out, sizeof(out), path.c_str());
        return out[0] == 't' || out[0] == 'T' || out[0] == '1';
    };
    const auto readU32 = [&](const char* key, std::uint32_t fallback) {
        return static_cast<std::uint32_t>(::GetPrivateProfileIntA("CellAttachGuard", key, static_cast<INT>(fallback), path.c_str()));
    };

    g_config.enabled = readBool("bEnabled", g_config.enabled);
    g_config.logEveryHit = readBool("bLogEveryHit", g_config.logEveryHit);
    g_config.logFirstN = readU32("uLogFirstN", g_config.logFirstN);
    g_config.logEveryNth = readU32("uLogEveryNth", g_config.logEveryNth);

    REX::INFO("[CellAttachGuard] config: bEnabled={}, bLogEveryHit={}, uLogFirstN={}, uLogEveryNth={}",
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
        REX::WARN("[CellAttachGuard] bEnabled=false in CellAttachGuard.ini -- guard NOT installed, this crash will happen as usual.");
        return false;
    }

    const REL::ID id {kGetLocationID};
    const auto    offset = id.offset();
    const auto    target = id.address();

    g_gameBase = target - offset;

    // Refuse to patch anything that is not byte-for-byte the prologue analysed
    // above. A wrong 6-byte overwrite here would corrupt cell-attach for the
    // whole session; declining to install merely leaves the user where they were.
    if (std::memcmp(reinterpret_cast<const void*>(target), kExpectedPrologue, sizeof(kExpectedPrologue)) != 0)
    {
        const auto* got = reinterpret_cast<const std::uint8_t*>(target);
        REX::ERROR("[CellAttachGuard] TESObjectCELL::GetLocation at Fallout4.exe+{:X} does not start with the expected bytes "
                   "40 53 48 83 EC 20 (found {:02X} {:02X} {:02X} {:02X} {:02X} {:02X}). Either another plugin "
                   "hooked it first, or this runtime's layout differs from the one this guard was built against. "
                   "NOT patching.",
                   offset,
                   got[0],
                   got[1],
                   got[2],
                   got[3],
                   got[4],
                   got[5]);
        return false;
    }

    g_original = reinterpret_cast<GetLocation_t>(BuildThunk(target));
    if (!g_original)
    {
        REX::ERROR("[CellAttachGuard] failed to allocate the call-through thunk. Guard NOT installed.");
        return false;
    }

    REL::GetTrampoline().write_jmp<6>(target, reinterpret_cast<std::uintptr_t>(Hooked_GetLocation));

    g_installed.store(true, std::memory_order_release);

    REX::INFO("[CellAttachGuard] guard installed on TESObjectCELL::GetLocation (Address Library ID {}, Fallout4.exe+{:X}).",
              kGetLocationID,
              offset);
    return true;
}

void LogSummary(const char* a_reason)
{
    const auto hits = g_hits.load(std::memory_order_relaxed);
    if (hits == 0)
    {
        REX::INFO("[CellAttachGuard] [{}] still zero null-cell hits (guard active, nothing to catch).", a_reason);
        return;
    }

    REX::WARN("[CellAttachGuard] [{}] GetLocation: {} null `this` call(s) intercepted ({} logged).",
              a_reason,
              hits,
              g_logged.load(std::memory_order_relaxed));
}
} // namespace CellAttachGuard
