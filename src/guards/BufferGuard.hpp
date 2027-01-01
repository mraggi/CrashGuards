#pragma once

#include <cstdint>

namespace BufferGuard
{
// Tunables, read once from Data/F4SE/Plugins/BufferGuard.ini.
struct Config
{
    bool          enabled {true};      // bEnabled          -- install the guard at all
    bool          guardCleanup {true};  // bGuardCleanup    -- also SEH-guard CleanupCommandBuffer
    bool          guardBatch {true};   // bGuardBatchSubmit -- reroute poisoned buffers at the call site
    bool          skipBadBuffers {true};  // bSkipBadBuffers -- false = log then crash anyway
    bool          logEveryHit {false}; // bLogEveryHit      -- ignore the rate limit
    bool          logPlayerPos {true}; // bLogPlayerPos     -- include world position in detail logs
    std::uint32_t logFirstN {50};      // uLogFirstN        -- always log this many in full
    std::uint32_t logEveryNth {500};   // uLogEveryNth      -- then one in every N
    std::uint32_t requiredAlign {8};   // uRequiredAlign    -- reject pointers not aligned to this
};

void LoadConfig();
const Config& GetConfig();

// Patches BSGraphics::WaitBufferUntilReady. Safe to call more than once (no-op
// after the first success). Returns false if the guard was not installed --
// either disabled in the INI, or the target did not match its expected opcodes.
bool Install();

// Number of bad buffer pointers seen so far this session.
std::uint64_t InterceptCount();

// Writes the "N bad buffers intercepted" summary to the log. Called on
// save/load so a session always ends with a verdict in the log.
void LogSummary(const char* a_reason);
}
