-- include subprojects
includes("lib/CommonLibF4")

-- set project constants
set_project("CrashGuards")
set_version("1.0.0")
set_license("GPL-3.0")
set_languages("c++23")
set_warnings("allextra")

add_rules("mode.debug", "mode.releasedbg", "mode.release")
add_rules("plugin.vsxmake.autoupdate")

-- 🔒 Static-link the MSVC runtime (/MT, /MTd), for the same reason
-- BaseNPCSwapper does: the DLL then carries no external CRT dependency, so a
-- broken/missing VC++ redistributable inside a Wine/Proton prefix cannot stop
-- F4SE from loading it ("couldn't load plugin 000000C1 / 193").
if is_mode("debug") then
	set_runtimes("MTd")
else
	set_runtimes("MT")
end

if is_mode("release") then
	set_optimize("aggressive")
	-- NOTE: deliberately NOT set_fpmodels("fast"): the guards' few floating-point tests want strict IEEE semantics.
	add_vectorexts("sse2", "avx2")
end

-- Project-local plugin rule. Same as commonlibf4.plugin except it does NOT
-- auto-generate a commonlibf4-plugin.cpp pinning the DLL to
-- F4SE::RUNTIME_LATEST -- we provide our own F4SEPlugin_Version in src/main.cpp
-- with an explicit CompatibleVersions list.
rule("crashguards.plugin", function()
	add_deps("commonlib.plugin")

	on_load(function(target)
		target:data_set("commonlib.plugin.config", target:extraconf("rules", "crashguards.plugin"))
		target:data_set("commonlib.plugin.package", { prefixdir = "Data" })
	end)

	on_config(function(target)
		target:add("deps", "commonlibf4")

		if os.getenv("XSE_FO4_MODS_PATH") then
			target:set("installdir", path.join(os.getenv("XSE_FO4_MODS_PATH"), target:name()))
		elseif os.getenv("XSE_FO4_GAME_PATH") then
			target:set("installdir", path.join(os.getenv("XSE_FO4_GAME_PATH"), "Data"))
		end

		target:add("installfiles", target:targetfile(), { prefixdir = "F4SE/Plugins" })
		target:add("installfiles", target:symbolfile(), { prefixdir = "F4SE/Plugins" })
	end)
end)

target("CrashGuards")
	add_rules("crashguards.plugin", {
		name = "CrashGuards",
		author = "mraggi",
		description = "F4SE plugin: ten independent fixes for crashes and hangs of Fallout 4"
	})

	add_defines("NOMINMAX")

	-- 🛡️ Forces MSVC to disable CETCOMPAT during the DLL linking phase.
	add_shflags("/CETCOMPAT:NO")
	add_ldflags("/CETCOMPAT:NO")

	-- NavmeshGuard, BufferGuard and UtilityShaderGuard catch access violations with __try/__except: the reasons are in their own xmake.lua.
	add_cxxflags("/EHa", { force = true })

	add_includedirs("src")
	add_files("src/**.cpp")
	add_headerfiles("src/**.h")
	add_headerfiles("src/**.hpp")
	set_pcxxheader("src/pch.h")
