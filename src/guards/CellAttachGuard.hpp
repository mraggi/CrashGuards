#pragma once

#include <cstdint>

namespace CellAttachGuard
{
// Tunables, read once from Data/F4SE/Plugins/CellAttachGuard.ini.
struct Config
{
    bool          enabled {true};      // bEnabled     -- install the guard at all
    bool          logEveryHit {false}; // bLogEveryHit -- ignore the rate limit
    std::uint32_t logFirstN {50};      // uLogFirstN   -- always log this many in full
    std::uint32_t logEveryNth {500};   // uLogEveryNth -- then one in every N
};

void LoadConfig();
const Config& GetConfig();

// Patches TESObjectCELL::GetLocation. Safe to call more than once (no-op
// after the first success). Returns false if the guard was not installed --
// either disabled in the INI, or the target did not match its expected
// opcodes.
bool Install();

// Number of null `this` calls intercepted so far this session.
std::uint64_t InterceptCount();

// Writes the "N null cells intercepted" summary to the log. Called on
// save/load so a session always ends with a verdict in the log.
void LogSummary(const char* a_reason);
} // namespace CellAttachGuard
