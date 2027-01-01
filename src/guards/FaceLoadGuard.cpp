#include "FaceLoadGuard.h"

#include <Windows.h>
#undef ERROR // wingdi.h: ERROR is 0, which would turn REX::ERROR(...) into REX::0(...)

#include <array>
#include <cstring>
#include <span>
#include <vector>

// The engine builds a runtime head's texture arrays and waits for each until
//     done(+0x54) + done(+0x58) + done(+0x5C) == requested(+0x50)
// When the count ends one over (16 of 15 was seen), "==" is never true again and the loading screen never ends.
// Every such test becomes "at least as many". Signed, because the engine also subtracts from +0x5C, and a sum that
// is negative for a moment must not count as finished. README.md has the evidence.
namespace FaceLoadGuard
{
namespace
{
struct Site
{
    const char*                   name;
    std::span<const std::uint8_t> pattern;
    std::size_t                   offset;  // of the byte to change, inside the pattern
    std::uint8_t                  to;
    std::size_t                   matches; // how many times the pattern must occur, no more and no fewer
};

// The test other code polls (1.11.240: +17F5EA0).      sete al -> setge al
constexpr std::uint8_t kPoll[] = {0x8B, 0x51, 0x54, 0x03, 0x51, 0x5C, 0x03, 0x51, 0x58, 0x3B, 0x51, 0x50, 0x0F, 0x94, 0xC0, 0xC3};
// The blocking wait's first test (+17F5EC0).           je -> jge
constexpr std::uint8_t kEnter[] = {0x03, 0x51, 0x58, 0x3B, 0x51, 0x50, 0x74, 0x2A, 0x0F, 0x1F, 0x00, 0x81, 0xFB, 0x10, 0x27, 0x00, 0x00};
// The same, inlined into its caller (+17F5ACB).        je -> jge
constexpr std::uint8_t kEnterInlined[] = {0x03, 0x57, 0x58, 0x3B, 0x57, 0x50, 0x74, 0x29, 0x81, 0xFB, 0x10, 0x27, 0x00, 0x00};
// The end of the loop in both copies.                  jne -> jl
constexpr std::uint8_t kLoop[] = {0x8B, 0x4F, 0x54, 0x03, 0x4F, 0x5C, 0x03, 0x4F, 0x58, 0x3B, 0x4F, 0x50, 0x75, 0xD9};

const std::array kSites {
  Site {"poll", kPoll, 13, 0x9D, 1},
  Site {"wait, first test", kEnter, 6, 0x7D, 1},
  Site {"wait, first test (inlined)", kEnterInlined, 6, 0x7D, 1},
  Site {"wait, loop", kLoop, 12, 0x7C, 2},
};

std::span<std::uint8_t> CodeSection()
{
    auto* const base = reinterpret_cast<std::uint8_t*>(::GetModuleHandleW(nullptr));
    const auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt   = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const auto* sec  = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i)
        if (std::memcmp(sec[i].Name, ".text\0\0", 8) == 0) return {base + sec[i].VirtualAddress, sec[i].Misc.VirtualSize};
    return {};
}

std::vector<std::uint8_t*> FindAll(std::span<std::uint8_t> a_code, std::span<const std::uint8_t> a_pattern)
{
    std::vector<std::uint8_t*> found;
    if (a_code.size() < a_pattern.size()) return found;
    auto*       at   = a_code.data();
    auto* const last = a_code.data() + (a_code.size() - a_pattern.size());
    while (at <= last)
    {
        at = static_cast<std::uint8_t*>(std::memchr(at, a_pattern[0], static_cast<std::size_t>(last - at) + 1));
        if (!at) break;
        if (std::memcmp(at, a_pattern.data(), a_pattern.size()) == 0) found.push_back(at);
        ++at;
    }
    return found;
}
} // namespace

bool Install()
{
    const auto code = CodeSection();
    const auto base = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));

    struct Edit
    {
        const Site*   site;
        std::uint8_t* at;
    };
    std::vector<Edit> edits;
    for (const auto& site : kSites)
    {
        const auto found = FindAll(code, site.pattern);
        if (found.size() != site.matches)
        {
            REX::ERROR("[FaceLoadGuard] {}: found {} time(s), expected {}. This game version is not the one this was made for, or another "
                       "plugin got there first. Nothing was changed.",
                       site.name, found.size(), site.matches);
            return false;
        }
        for (auto* const at : found) edits.push_back({&site, at + site.offset});
    }

    for (const auto& [site, at] : edits)
    {
        DWORD old {};
        if (!::VirtualProtect(at, 1, PAGE_EXECUTE_READWRITE, &old))
        {
            REX::ERROR("[FaceLoadGuard] {}: Fallout4.exe+{:X} could not be made writable (error {}); left as it was.",
                       site->name, reinterpret_cast<std::uintptr_t>(at) - base, ::GetLastError());
            return false;
        }
        const auto before = *at;
        *at = site->to;
        ::VirtualProtect(at, 1, old, &old);
        ::FlushInstructionCache(::GetCurrentProcess(), at, 1);
        REX::INFO("[FaceLoadGuard] {}: Fallout4.exe+{:X} {:02X} -> {:02X}", site->name, reinterpret_cast<std::uintptr_t>(at) - base, before, site->to);
    }
    REX::INFO("[FaceLoadGuard] guarded: all {} comparisons changed", edits.size());
    return true;
}
} // namespace FaceLoadGuard
