#pragma once

#include <cstdint>

namespace SUPArrayGuard
{
// Tunables, read once from Data/F4SE/Plugins/SUPArrayGuard.ini.
struct Config
{
    bool          enabled {true};      // bEnabled     -- install the guard at all
    bool          logEveryHit {false}; // bLogEveryHit -- ignore the rate limit
    std::uint32_t logFirstN {50};      // uLogFirstN   -- always log this many in full
    std::uint32_t logEveryNth {500};   // uLogEveryNth -- then one in every N
};

void LoadConfig();
const Config& GetConfig();

// Patches SUP_F4SE.dll's ExtraLinkedRefChildren reader. Safe to call more than
// once (no-op after the first success). Returns false if the guard was not
// installed -- disabled in the INI, SUP_F4SE.dll is not loaded, or the target
// did not match its expected opcodes.
bool Install();

// Number of faults intercepted so far this session.
std::uint64_t InterceptCount();

// Writes the "N faults intercepted" summary to the log. Called on save/load
// so a session always ends with a verdict in the log.
void LogSummary(const char* a_reason);
} // namespace SUPArrayGuard
