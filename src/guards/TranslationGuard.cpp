#include "TranslationGuard.h"


#include <algorithm>
#include <cctype>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

// What goes wrong in the game, and why this helps: docs/TranslationGuard.md
namespace TranslationGuard
{
bool verboseLog = false; // main.cpp sets it
// Relative to the game root. This is the loose half of the same virtual path
// BSResourceNiBinaryStream resolves as "Interface/Translations/...".
constexpr auto LOOSE_DIR = "Data/Interface/Translations";
constexpr auto DEFAULT_LANGUAGE = "en";

static std::string ToLower(std::string_view a_text)
{
    std::string out(a_text);
    std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

// AddTranslationsMod reads this exact setting to build its own path, so read it
// the same way rather than second-guessing the fallback.
static std::string CurrentLanguage()
{
    const auto* setting = RE::GetINISetting("sLanguage:General");
    return setting ? std::string(setting->GetString()) : std::string(DEFAULT_LANGUAGE);
}

static std::string RelativePath(std::string_view a_name, std::string_view a_language)
{
    return std::format("Interface\\Translations\\{}_{}.txt", a_name, a_language);
}

// The whole point of running late. This resolves through the game's resource
// system, so it finds BA2 content as well as loose files.
static bool Exists(const std::string& a_relativePath)
{
    RE::BSResourceNiBinaryStream stream(a_relativePath.c_str());
    return static_cast<bool>(stream);
}

// Every plugin the game actually loaded, under the same naming rule F4SE uses:
// the file's own basename minus its extension.
static void CollectPluginNames(std::vector<std::string>& a_out)
{
    const auto* handler = RE::TESDataHandler::GetSingleton();
    if (!handler)
    {
        REX::WARN("[TranslationGuard] no TESDataHandler -- plugin-derived names skipped");
        return;
    }

    const auto add = [&a_out](const RE::TESFile* a_file) {
        if (!a_file) { return; }
        std::string name(a_file->GetFilename());
        if (const auto dot = name.rfind('.'); dot != std::string::npos) { name.erase(dot); }
        if (!name.empty()) { a_out.push_back(std::move(name)); }
    };

    for (const auto* file : handler->compiledFileCollection.files) { add(file); }
    for (const auto* file : handler->compiledFileCollection.smallFiles) { add(file); }
}

// ...plus every loose file that is merely *named* like a translation, whether
// or not a plugin matches it. This is limit (2) above: the case F4SE cannot
// cover at all, and the reason this does not just re-call F4SE's own routine.
static void CollectLooseNames(std::string_view a_language, std::vector<std::string>& a_out)
{
    std::error_code ec;
    const std::filesystem::directory_iterator dir(LOOSE_DIR, ec);
    if (ec) { return; }  // no loose folder at all is perfectly normal

    const auto suffix = ToLower(std::format("_{}.txt", a_language));
    for (const auto& entry : dir)
    {
        if (!entry.is_regular_file(ec) || ec) { continue; }
        const auto file = entry.path().filename().string();
        const auto lowered = ToLower(file);
        if (!lowered.ends_with(suffix)) { continue; }
        a_out.push_back(file.substr(0, file.size() - suffix.size()));
    }
}

// Windows resolves these paths case-insensitively, so two spellings of one name
// would load the same file twice. Keep the first spelling seen.
static std::vector<std::string> Deduplicate(const std::vector<std::string>& a_names)
{
    std::vector<std::string> unique;
    std::set<std::string> seen;
    unique.reserve(a_names.size());
    for (const auto& name : a_names)
    {
        if (seen.insert(ToLower(name)).second) { unique.push_back(name); }
    }
    return unique;
}

void Run()
{
    auto* manager = RE::BSScaleformManager::GetSingleton();
    if (!manager)
    {
        REX::ERROR("[TranslationGuard] no BSScaleformManager -- nothing to load translations into");
        return;
    }

    auto* translator = manager->GetTranslator();
    if (!translator)
    {
        REX::ERROR("[TranslationGuard] no BSScaleformTranslator -- nothing to load translations into");
        return;
    }

    const auto language = CurrentLanguage();
    const bool needsEnglishFallback = ToLower(language) != DEFAULT_LANGUAGE;

    std::vector<std::string> names;
    CollectPluginNames(names);
    CollectLooseNames(language, names);
    if (needsEnglishFallback) { CollectLooseNames(DEFAULT_LANGUAGE, names); }
    const auto candidates = Deduplicate(names);

    auto& table = translator->translator.translationMap;
    const auto before = table.size();
    std::uint32_t filesLoaded = 0;

    const auto load = [&](const std::string& a_name, std::string_view a_language) {
        const auto path = RelativePath(a_name, a_language);
        if (!Exists(path))
        {
            if (verboseLog) { REX::INFO("[TranslationGuard]   miss   {}", path); }
            return;
        }

        const auto keysBefore = table.size();
        translator->AddTranslationsFile(path.c_str());
        ++filesLoaded;
        // "+0 new" means the table already had every key -- either F4SE got
        // there first (the file is loose) or this ran twice. Either is fine;
        // it is the difference between 0 and N that says what we fixed.
        REX::INFO("[TranslationGuard]   loaded {} (+{} new key(s))", path, table.size() - keysBefore);
    };

    for (const auto& name : candidates)
    {
        // English first, then the actual locale on top, so a partial
        // localisation still resolves every key. Same order MCM uses.
        if (needsEnglishFallback) { load(name, DEFAULT_LANGUAGE); }
        load(name, language);
    }

    const auto after = table.size();
    REX::INFO("[TranslationGuard] language '{}': {} candidate name(s), {} file(s) loaded, translation table {} -> {} (+{})",
              language,
              candidates.size(),
              filesLoaded,
              before,
              after,
              after - before);
}
} // namespace TranslationGuard
