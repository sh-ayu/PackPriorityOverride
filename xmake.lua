-- PackPriorityOverride (LeviLamina client native mod) + standalone core tests.
--
-- Build routes for the mod DLL:
--  A. Standard (preferred): levilamina xmake package (source build). Currently
--     FAILS with VS Build Tools 2026 headers (see README "known caveats"), so
--     the default route is B.
--  B. Fallback (default): headers from the LeviLamina source clone at
--     %TEMP%\ll-research\LeviLamina (v26.60.7) + import lib generated from the
--     shipped LeviLamina.dll (sdk/LeviLamina.lib) + bedrockdata/prelink from
--     levimc-repo via levibuildscript linkrule. Mirrors the approach of
--     https://github.com/amatouhake/Lamium (packages/levilamina-client-sdk.lua).
set_xmakever("3.0.0")
add_rules("mode.release", "mode.debug")

add_repositories("levimc-repo https://github.com/LiteLDev/xmake-repo.git")

add_requires("miniz")
add_requires("nlohmann_json v3.12.0")

option("with_mod")
    set_default(true)
    set_showmenu(true)
    set_description("Build the LeviLamina client mod DLL")
option_end()

option("ll_sdk")
    set_default("fallback")
    set_showmenu(true)
    set_values("fallback", "package")
    set_description("LL SDK route: fallback (local headers + DLL import lib) or package (levilamina xmake package)")
option_end()

option("ll_src")
    set_default("$(env TEMP)/ll-research/LeviLamina")
    set_showmenu(true)
    set_description("LeviLamina v26.60.7 source checkout used for headers (fallback route)")
option_end()

option("target_type")
    set_default("client")
    set_showmenu(true)
    set_values("server", "client")
option_end()

if has_config("with_mod") then
    if get_config("ll_sdk") == "package" then
        -- Route A (currently broken with new MSVC headers; kept for reference).
        add_requires("levilamina 26.60.7", {configs = {target_type = "client"}})
    else
        -- Route B: replicate levilamina 26.60.7 client dependency set so mod
        -- sources see the same headers the real package would provide.
        add_requires("entt v4.0.0")
        add_requires("expected-lite v0.8.0")
        add_requires("fmt 11.2.0")
        add_requires("gsl v4.2.0")
        add_requires("glm 1.0.1")
        add_requires("leveldb 1.23")
        add_requires("magic_enum v0.9.7")
        add_requires("rapidjson 2025.02.05")
        add_requires("type_safe v0.2.4")
        add_requires("pcg_cpp v1.0.0")
        add_requires("pfr 2.1.1")
        add_requires("symbolprovider v1.3.0")
        add_requires("parallel-hashmap v2.0.0")
        add_requires("concurrentqueue v1.0.4")
        add_requires("stb 2025.03.14")
        add_requires("ctre 3.8.1")
        add_requires("demangler v17.0.7")
        add_requires("bedrockdata v26.60.5-client.14")
        add_requires("prelink")
    end
    add_requires("levibuildscript")
end

-- Core: NO LeviLamina dependency (unit-testable standalone).
target("ppo_core")
    set_kind("static")
    set_languages("c++20")
    add_files("src/core/*.cpp")
    add_includedirs("src", {public = true})
    add_packages("miniz", "nlohmann_json", {public = true})
    if is_plat("windows") then
        set_runtimes("MD")
        add_defines("NOMINMAX", "UNICODE", "_HAS_CXX23=1")
        add_cxflags("/utf-8")
    end

-- Standalone unit tests (no LL).
target("ppo_tests")
    set_kind("binary")
    set_languages("c++20")
    set_default(true)
    add_files("tests/test_ppo.cpp")
    add_deps("ppo_core")
    if is_plat("windows") then
        set_runtimes("MD")
        add_defines("NOMINMAX", "UNICODE", "_HAS_CXX23=1")
        add_cxflags("/utf-8")
    end

-- Opt-in executor stress test (uses LL headers only, not the game).
-- Separate target so the standard core tests need no machine-local LL checkout.
-- Run explicitly: xmake build ppo_stress && xmake run ppo_stress
target("ppo_stress")
    set_kind("binary")
    set_languages("c++20")
    set_default(false)
    add_files("tests/test_executor_race.cpp", "tests/stress_main.cpp")
    -- Same ll_src resolution as the mod target (source checkout or package root).
    local ll_root = get_config("ll_src") or "$(env TEMP)/ll-research/LeviLamina"
    if os.isdir(path.join(ll_root, "include")) and not os.isdir(path.join(ll_root, "src")) then
        add_includedirs(path.join(ll_root, "include"))
    else
        add_includedirs(path.join(ll_root, "src"))
    end
    if is_plat("windows") then
        set_runtimes("MD")
        add_defines("NOMINMAX", "UNICODE", "_HAS_CXX23=1")
        add_cxflags("/utf-8")
    end

-- Client mod DLL.
if has_config("with_mod") then
target("PackPriorityOverride")
    set_kind("shared")
    set_languages("c++20")
    add_rules("@levibuildscript/linkrule")
    add_rules("@levibuildscript/modpacker", {
        modName = "PackPriorityOverride",
        modFile = "PackPriorityOverride.dll",
        modVersion = "0.3.0-beta.1",
        modPlatform = "client"
    })
    add_files("src/core/*.cpp", "src/mod/*.cpp")
    add_includedirs("src")
    if get_config("ll_sdk") == "package" then
        add_packages("levilamina", "miniz", "nlohmann_json")
    else
        local ll_root = get_config("ll_src")
        if os.isdir(path.join(ll_root, "src")) then
            add_includedirs(path.join(ll_root, "src"))
            add_includedirs(path.join(ll_root, "src-client"))
        elseif os.isdir(path.join(ll_root, "include")) then
            add_includedirs(path.join(ll_root, "include"))
        else
            add_includedirs(ll_root)
        end
        add_packages(
            "entt", "expected-lite", "fmt", "gsl", "glm", "leveldb",
            "magic_enum", "rapidjson", "type_safe", "pcg_cpp", "pfr",
            "symbolprovider", "parallel-hashmap", "concurrentqueue", "stb",
            "ctre", "demangler", "bedrockdata", "prelink", "miniz", "nlohmann_json"
        )
        add_linkdirs("sdk")
        add_links("LeviLamina")
        -- Same public defines the levilamina package advertises.
        add_defines("ENTT_PACKED_PAGE=128", "ENTT_SPARSE_PAGE=4096", "ENTT_NO_MIXIN")
        add_defines("FMT_USE_FULL_CACHE_DRAGONBOX=1")
    end
    set_symbols("debug")
    if is_plat("windows") then
        set_toolchains("clang-cl")
        add_shflags("/PDBALTPATH:PackPriorityOverride.pdb", {force = true, tools = "link"})
        set_policy("check.auto_ignore_flags", false)
        set_runtimes("MD")
        add_syslinks("user32")
        add_defines("NOMINMAX", "UNICODE", "_HAS_CXX23=1", "LL_PLAT_C")
        add_cxflags("/utf-8")
    end
end
