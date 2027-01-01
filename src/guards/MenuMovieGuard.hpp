#pragma once

#include <cstdint>

namespace MenuMovieGuard
{
// Tunables, read once from Data/F4SE/Plugins/MenuMovieGuard.ini.
struct Config
{
    bool enabled {true}; // bEnabled -- install the guard at all
};

void          LoadConfig();
const Config& GetConfig();

// Patches the UI's per-menu movie call. Safe to call more than once (no-op after
// the first success). Returns false if nothing was installed -- in which case
// the game behaves exactly as it did before.
bool Install();

// How many times the guard has skipped a menu whose Scaleform movie could not
// have been a live object.
std::uint64_t InterceptCount();

// Writes the "N interceptions" summary -- plus the offending menu, movie and
// vtable pointers, which are the measurements this crash has never yielded.
void LogSummary(const char* a_reason);
}
