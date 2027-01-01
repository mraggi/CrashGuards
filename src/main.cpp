#define DLLEXPORT __declspec(dllexport)

#include "pch.h"

#include "guards/BufferGuard.hpp"
#include "guards/BurrowSearchGuard.hpp"
#include "guards/CellAttachGuard.hpp"
#include "guards/FaceLoadGuard.h"
#include "guards/MenuMovieGuard.hpp"
#include "guards/NavmeshGuard.hpp"
#include "guards/SUPArrayGuard.hpp"
#include "guards/SkinPartsGuard.hpp"
#include "guards/TranslationGuard.h"
#include "guards/UtilityShaderGuard.hpp"

#include <Windows.h>
#undef ERROR // wingdi.h: ERROR is 0, which would turn REX::ERROR(...) into REX::0(...)

// Ten fixes in one plugin, each on its own: its own switch, its own check of the game's code, its own lines in the log.
// Each fix has its own file in guards/.
namespace
{
constexpr auto INI = "Data\\F4SE\\Plugins\\CrashGuards.ini";

bool Setting(const char* a_section, const char* a_key, bool a_default)
{
    char out[16] {};
    ::GetPrivateProfileStringA(a_section, a_key, a_default ? "true" : "false", out, sizeof(out), INI);
    return out[0] == 't' || out[0] == 'T' || out[0] == '1' || out[0] == 'y' || out[0] == 'Y';
}

struct Fix
{
    const char* name;
    const char* separate; // the DLL of the same fix by itself
    bool        byDefault;
    void (*install)();
    void (*summary)(const char*);
    const char* oldName {nullptr}; // the separate DLL before it was renamed
    bool active {false};
};

template <void (*Load)(), auto Install>
void LoadAndInstall()
{
    Load();
    Install();
}

void Translate()
{
    TranslationGuard::verboseLog = Setting("TranslationGuard", "bVerboseLog", false);
    TranslationGuard::Run();
}

Fix g_fixes[] = {
  {"CellAttachGuard", "CellAttachGuard.dll", true, LoadAndInstall<CellAttachGuard::LoadConfig, CellAttachGuard::Install>, CellAttachGuard::LogSummary},
  {"BurrowSearchGuard", "BurrowSearchGuard.dll", true, LoadAndInstall<BurrowSearchGuard::LoadConfig, BurrowSearchGuard::Install>, BurrowSearchGuard::LogSummary, "CoverSearchGuard.dll"},
  {"NavmeshGuard", "NavmeshGuard.dll", true, LoadAndInstall<NavmeshGuard::LoadConfig, NavmeshGuard::Install>, NavmeshGuard::LogSummary},
  {"SkinPartsGuard", "SkinPartsGuard.dll", true, LoadAndInstall<SkinPartsGuard::LoadConfig, SkinPartsGuard::Install>, SkinPartsGuard::LogSummary},
  {"UtilityShaderGuard", "UtilityShaderGuard.dll", true, LoadAndInstall<UtilityShaderGuard::LoadConfig, UtilityShaderGuard::Install>, UtilityShaderGuard::LogSummary},
  {"SUPArrayGuard", "SUPArrayGuard.dll", true, LoadAndInstall<SUPArrayGuard::LoadConfig, SUPArrayGuard::Install>, SUPArrayGuard::LogSummary},
  {"TranslationGuard", "TranslationGuard.dll", true, Translate, nullptr},
  {"BufferGuard", "BufferGuard.dll", false, LoadAndInstall<BufferGuard::LoadConfig, BufferGuard::Install>, BufferGuard::LogSummary},
  {"MenuMovieGuard", "MenuMovieGuard.dll", false, LoadAndInstall<MenuMovieGuard::LoadConfig, MenuMovieGuard::Install>, MenuMovieGuard::LogSummary},
};

// The same fix by itself is also there: that one keeps the place. Two would each find the other's jump and refuse, so this only decides which, and says it.
bool Wanted(const char* a_name, const char* a_separate, bool a_default, const char* a_oldName = nullptr)
{
    if (!Setting(a_name, "bEnabled", a_default))
    {
        REX::INFO("[{}] off in CrashGuards.ini.", a_name);
        return false;
    }
    if (a_oldName && ::GetModuleHandleA(a_oldName)) a_separate = a_oldName;
    if (::GetModuleHandleA(a_separate))
    {
        REX::WARN("[{}] left to {}, which is loaded too. You need only one of them.", a_name, a_separate);
        return false;
    }
    return true;
}

void Summaries(const char* a_reason)
{
    for (const auto& fix : g_fixes)
        if (fix.active && fix.summary) fix.summary(a_reason);
}

void MessageCallback(F4SE::MessagingInterface::Message* a_msg)
{
    if (!a_msg) return;
    switch (a_msg->type)
    {
    // The main menu: every plugin is loaded, nobody has a body, no path is being looked for.
    case F4SE::MessagingInterface::kGameDataReady:
        for (auto& fix : g_fixes)
        {
            if (fix.active || !Wanted(fix.name, fix.separate, fix.byDefault, fix.oldName)) continue;
            fix.active = true;
            fix.install();
        }
        break;
    case F4SE::MessagingInterface::kPostLoadGame: Summaries("save loaded"); break;
    case F4SE::MessagingInterface::kNewGame: Summaries("new game"); break;
    case F4SE::MessagingInterface::kPostSaveGame: Summaries("game saved"); break;
    default: break;
    }
}
} // namespace

// Only the version all ten were checked on. On another, F4SE does not load it.
F4SE_PLUGIN_VERSION = []() noexcept {
    F4SE::PluginVersionData v {};
    v.PluginVersion({1, 0, 0, 0});
    v.PluginName("CrashGuards");
    v.AuthorName("mraggi");
    v.UsesAddressLibrary(true);
    v.UsesSigScanning(false);
    v.HasNoStructUse(true);
    v.IsLayoutDependent(false);
    v.CompatibleVersions({REL::Version {1, 11, 240, 0}});
    return v;
}();

extern "C" DLLEXPORT bool F4SEPlugin_Load(const F4SE::LoadInterface* a_f4se)
{
    // The guards' own budgets added up: 1024 + 256 + 1024 + 512 + 1536 + 512 + 256 + 256.
    F4SE::Init(a_f4se, {.log = true, .logName = "CrashGuards", .trampoline = true, .trampolineSize = 8192});
    REX::INFO("CrashGuards 1.0.0: ten fixes, each with its own switch in CrashGuards.ini.");

    auto* messaging = F4SE::GetMessagingInterface();
    if (!messaging || !messaging->RegisterListener(MessageCallback))
    {
        REX::ERROR("no messaging interface: nothing installed.");
        return false;
    }

    // This one now, as its own project does: no face can be loading yet.
    if (Wanted("FaceLoadGuard", "FaceLoadGuard.dll", true)) FaceLoadGuard::Install();
    return true;
}
