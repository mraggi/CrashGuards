#pragma once

#include <cstdint>

namespace NavmeshGuard
{
// Tunables, read once from Data/F4SE/Plugins/NavmeshGuard.ini.
struct Config
{
    bool          enabled {true};           // bEnabled            -- install anything at all
    bool          guardEdgeVertices {true}; // bGuardEdgeVertices  -- guard #1 (leaf accessor)
    bool          fixPathingLists {true};   // bFixPathingLists    -- the cause behind guard #2: a list that moves while it is read
    bool          guardPathingQuery {true}; // bGuardPathingQuery  -- guard #2 (navmesh radius query)
    bool          guardBuildThread {true};  // bGuardBuildThread   -- guard #3 (dynamic-navmesh build thread)
    bool          guardObstacleTree {true}; // bGuardObstacleTree  -- guard #4 (navmesh obstacle tree walk)
    bool          logEveryHit {false};      // bLogEveryHit        -- ignore the rate limit
    std::uint32_t logFirstN {25};           // uLogFirstN          -- always log this many
    std::uint32_t logEveryNth {250};        // uLogEveryNth        -- then one in every N
};

void LoadConfig();
const Config& GetConfig();

// Patches BSNavmesh::GetEdgeVertices, the three navmesh-radius-query
// instantiations, and the dynamic-navmesh build thread's entry walk. Safe to
// call more than once (no-op after the first success). Returns false only if
// nothing at all was installed.
bool Install();

// Faults intercepted so far this session, by guard and in total.
std::uint64_t EdgeVerticesInterceptCount();
std::uint64_t PathingQueryInterceptCount();
std::uint64_t BuildThreadInterceptCount();
std::uint64_t ObstacleTreeInterceptCount();
std::uint64_t InterceptCount();

// Writes the "N faults intercepted" summary to the log. Called on save/load and
// at shutdown so a session always ends with a verdict in the log.
void LogSummary(const char* a_reason);
}
