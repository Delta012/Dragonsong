-- set minimum xmake version
set_xmakever("2.8.2")

-- includes
includes("lib/commonlibsse-ng")

-- set project
set_project("Dragonsong")
set_version("0.0.1")
set_license("GPL-3.0-or-later")

-- MO2 mod folder this plugin deploys to. The built DLL is copied to
-- <MOD_FOLDER>\SKSE\Plugins\Dragonsong.dll after each build.
-- (The template's env-var copy ties the folder name to the target name, which
-- cannot produce the "Dragonsong - DLL" folder, so we deploy explicitly.)
local MOD_FOLDER = "E:\\Mod Organizer 2 - Dragonsong\\mods\\Dragonsong - DLL"

-- set defaults
set_languages("c++23")
set_warnings("allextra")

-- set policies
set_policy("package.requires_lock", true)

-- add rules
add_rules("mode.debug", "mode.release", "mode.releasedbg")
add_rules("plugin.vsxmake.autoupdate")

-- targets
target("Dragonsong")
    -- add dependencies to target
    add_deps("commonlibsse-ng")

    -- add commonlibsse-ng plugin
    add_rules("commonlibsse-ng.plugin", {
        name = "Dragonsong",
        author = "Ruggiero",
        description = "Replaces the actor movement type while dual casting (Dragonsong).",
    })

    -- add src files
    add_files("src/**.cpp")
    add_headerfiles("include/**.h")
    add_includedirs("include")
    set_pcxxheader("include/pch.h")

    -- Emit a .pdb (debug symbols) so a crash can be traced to function names instead of
    -- raw addresses. Release optimizations are unchanged; this only adds symbol info.
    set_symbols("debug")

    -- Deploy the built DLL into the MO2 mod folder (see MOD_FOLDER path above).
    after_build(function (target)
        local dest = path.join(MOD_FOLDER, "SKSE", "Plugins")
        local skseDir = path.join(MOD_FOLDER, "SKSE")
        if not os.isdir(skseDir) then os.mkdir(skseDir) end
        if not os.isdir(dest) then os.mkdir(dest) end
        os.trycp(target:targetfile(), path.join(dest, target:name() .. ".dll"))
        cprint("${cyan}Deployed:${reset} %s", path.join(dest, target:name() .. ".dll"))
        -- Copy the .pdb next to the DLL so a debugger resolves function names automatically.
        local pdb = path.join(path.directory(target:targetfile()), target:name() .. ".pdb")
        if os.isfile(pdb) then
            os.trycp(pdb, path.join(dest, target:name() .. ".pdb"))
            cprint("${cyan}Deployed:${reset} %s", path.join(dest, target:name() .. ".pdb"))
        end
    end)
