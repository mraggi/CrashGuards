#include "pch.h"

#include "SkinPartsGuard.hpp"

#include <Windows.h>
#undef ERROR // wingdi.h defines ERROR to 0, which turns REX::ERROR(...) into REX::0(...)

#include <cstring>
#include <iterator>

namespace SkinPartsGuard
{
namespace
{
// What goes wrong in the game, and why this helps: docs/SkinPartsGuard.md
constexpr std::uint64_t kFunctionId = 2194385;

struct Expected
{
    std::size_t  offset;
    std::uint8_t length;
    std::uint8_t bytes[24];
};

// From the function's start. All of it must match, or nothing is patched: the entry
// (r13d = slot), both patched tests with where they lead, and both reads.
constexpr Expected kExpected[] = {
  {0x034, 3, {0x45, 0x8B, 0xE8}},                                                                         // mov r13d,r8d
  {0x1BC, 2, {0x74, 0x3B}},                                                                               // je 5a9, the same way out as B's
  {0x1BE, 14, {0x48, 0x6B, 0xCA, 0x58, 0x4A, 0x8B, 0x4C, 0x01, 0x30, 0x48, 0x85, 0xC9, 0x74, 0x2D}},      // site B
  {0x336, 9, {0x48, 0x85, 0xF6, 0x0F, 0x84, 0x05, 0x01, 0x00, 0x00}},                                     // site A
  {0x33F, 22, {0x44, 0x39, 0xAE, 0xB4, 0x01, 0x00, 0x00, 0x74, 0x0D, 0x44, 0x39, 0xAE, 0xB8, 0x01, 0x00, 0x00, 0x0F, 0x85, 0xEF, 0x00, 0x00, 0x00}},
  {0x369, 12, {0x49, 0x63, 0xC5, 0x48, 0x6B, 0xC8, 0x58, 0x48, 0x8B, 0x44, 0x39, 0x28}},                  // the read past A
};

// Each trampoline: code, then where to go on (0x40), the way out (0x48) and a count (0x50).
constexpr std::size_t kContinueOff = 0x40;
constexpr std::size_t kSkipOff     = 0x48;
constexpr std::size_t kCounterOff  = 0x50;
constexpr std::size_t kBlockSize   = 0x58;

// rcx, rax and the flags are free at both places: whatever comes next, on either
// way, sets them before reading them. Disassemble after any edit (README.md).
constexpr std::uint8_t kCodeA[] = {
  0x48, 0x85, 0xF6,                         // 00 test rsi,rsi
  0x74, 0x25,                               // 03 je   2A (no race: the original test)
  0x41, 0x83, 0xFD, 0xFF,                   // 05 cmp  r13d,-1
  0x74, 0x06,                               // 09 je   11
  0xFF, 0x25, 0x2F, 0x00, 0x00, 0x00,       // 0B jmp  [40] go on
  0x44, 0x39, 0xAE, 0xB4, 0x01, 0x00, 0x00, // 11 cmp  [rsi+1B4],r13d
  0x74, 0x09,                               // 18 je   23
  0x44, 0x39, 0xAE, 0xB8, 0x01, 0x00, 0x00, // 1A cmp  [rsi+1B8],r13d
  0x75, 0x07,                               // 21 jne  2A (it would not have matched: not counted)
  0xF0, 0xFF, 0x05, 0x26, 0x00, 0x00, 0x00, // 23 lock inc dword [50]
  0xFF, 0x25, 0x18, 0x00, 0x00, 0x00,       // 2A jmp  [48] the way out
};
static_assert(sizeof(kCodeA) == 0x30);

constexpr std::uint8_t kCodeB[] = {
  0x83, 0xFA, 0xFF,                         // 00 cmp  edx,-1
  0x74, 0x0F,                               // 03 je   14
  0x48, 0x6B, 0xCA, 0x58,                   // 05 imul rcx,rdx,58     (the original two)
  0x4A, 0x8B, 0x4C, 0x01, 0x30,             // 09 mov  rcx,[rcx+r8+30]
  0xFF, 0x25, 0x2C, 0x00, 0x00, 0x00,       // 0E jmp  [40] go on
  0xF0, 0xFF, 0x05, 0x35, 0x00, 0x00, 0x00, // 14 lock inc dword [50]
  0xFF, 0x25, 0x27, 0x00, 0x00, 0x00,       // 1B jmp  [48] the way out
};
static_assert(sizeof(kCodeB) == 0x21);

struct Site
{
    const char*         name;
    std::size_t         offset;
    std::size_t         goOn;
    std::size_t         skip;
    const std::uint8_t* code;
    std::size_t         codeSize;
};

constexpr Site kSites[] = {
  {"hair and beard", 0x336, 0x33F, 0x444, kCodeA, sizeof(kCodeA)},
  {"skin parts", 0x1BE, 0x1C7, 0x1F9, kCodeB, sizeof(kCodeB)},
};

bool          g_enabled {true};
bool          g_installed {false};
std::uint8_t* g_blocks[std::size(kSites)] {};

std::uint8_t* BuildBlock(const Site& a_site, std::uintptr_t a_base)
{
    auto* mem = static_cast<std::uint8_t*>(REL::GetTrampoline().allocate(kBlockSize));
    if (!mem) return nullptr;
    const std::uintptr_t goOn = a_base + a_site.goOn;
    const std::uintptr_t skip = a_base + a_site.skip;
    std::memset(mem, 0xCC, kContinueOff);
    std::memset(mem + kContinueOff, 0, kBlockSize - kContinueOff);
    std::memcpy(mem, a_site.code, a_site.codeSize);
    std::memcpy(mem + kContinueOff, &goOn, sizeof(goOn));
    std::memcpy(mem + kSkipOff, &skip, sizeof(skip));
    ::FlushInstructionCache(::GetCurrentProcess(), mem, kBlockSize);
    return mem;
}
} // namespace

void LoadConfig()
{
    char out[16] {};
    ::GetPrivateProfileStringA("SkinPartsGuard", "bEnabled", "true", out, sizeof(out), "Data\\F4SE\\Plugins\\CrashGuards.ini");
    g_enabled = out[0] == 't' || out[0] == 'T' || out[0] == '1' || out[0] == 'y' || out[0] == 'Y';
    REX::INFO("[SkinPartsGuard] config: bEnabled={}", g_enabled);
}

void Install()
{
    if (g_installed) return;
    if (!g_enabled)
    {
        REX::WARN("[SkinPartsGuard] bEnabled=false: not installed, the game is as it was.");
        return;
    }

    const REL::ID id {kFunctionId};
    const auto    base = id.address();
    for (const auto& want : kExpected)
    {
        const auto* got = reinterpret_cast<const std::uint8_t*>(base + want.offset);
        if (std::memcmp(got, want.bytes, want.length) != 0)
        {
            REX::ERROR("[SkinPartsGuard] the game's code at Fallout4.exe+{:X} is not what this was written for "
                       "(another version, or another plugin changed it). NOTHING was patched.",
                       id.offset() + want.offset);
            return;
        }
    }

    // Both blocks before either patch: one site guarded and the other not is no use.
    for (std::size_t i = 0; i < std::size(kSites); ++i)
    {
        g_blocks[i] = BuildBlock(kSites[i], base);
        if (!g_blocks[i])
        {
            REX::ERROR("[SkinPartsGuard] no room for the trampoline. NOTHING was patched.");
            return;
        }
    }
    for (std::size_t i = 0; i < std::size(kSites); ++i)
        REL::GetTrampoline().write_jmp<5>(base + kSites[i].offset, reinterpret_cast<std::uintptr_t>(g_blocks[i]));

    g_installed = true;
    REX::INFO("[SkinPartsGuard] installed at Fallout4.exe+{:X}: slot -1 no longer reads before the biped's table.", id.offset());
}

void LogSummary(const char* a_reason)
{
    if (!g_installed) return;
    std::uint32_t n[std::size(kSites)] {};
    for (std::size_t i = 0; i < std::size(kSites); ++i) std::memcpy(&n[i], g_blocks[i] + kCounterOff, sizeof(n[i]));
    REX::INFO("[SkinPartsGuard] [{}] bad reads avoided so far: {} ({}), {} ({}).", a_reason, n[0], kSites[0].name, n[1], kSites[1].name);
}
} // namespace SkinPartsGuard
