#pragma once

namespace TranslationGuard
{
// Re-runs F4SE's mod-translation import, late enough for it to work.
//
// Call once from kGameDataReady. Safe to call again: loading a file whose keys
// are already in the table just rewrites them with the same values.
void Run();
extern bool verboseLog;
} // namespace TranslationGuard
