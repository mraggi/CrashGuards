#pragma once

#include <cstdint>

namespace BurrowSearchGuard
{
// Tunables, read once from Data/F4SE/Plugins/BurrowSearchGuard.ini.
struct Config
{
    bool          enabled {true};      // bEnabled     -- install the guard at all
    std::uint32_t maxTriangles {0xFFFF}; // uMaxTriangles -- counts above this are
                                         //                 unreachable by the engine's
                                         //                 16-bit loop counter
};

void          LoadConfig();
const Config& GetConfig();

// Patches the cover search's per-navmesh triangle-count test. Safe to call more
// than once (no-op after the first success). Returns false if nothing was
// installed -- in which case the game behaves exactly as it did before.
bool Install();

// How many times the guard has skipped a navmesh whose triangle count the engine
// could never have finished counting to.
std::uint64_t InterceptCount();

// Writes the "N interceptions" summary -- plus the offending navmesh pointer and
// triangle count, which is the measurement that confirms the diagnosis.
void LogSummary(const char* a_reason);
}
