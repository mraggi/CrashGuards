#pragma once

namespace SkinPartsGuard
{
void LoadConfig();

// Patches both reads. Does nothing, and says so in the log, unless every byte of
// the function that matters is what was analysed. Safe to call again.
void Install();

// How many bad reads were avoided, per site.
void LogSummary(const char* a_reason);
}
