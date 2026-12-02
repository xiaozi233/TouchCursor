add_rules("mode.debug", "mode.release")

add_repositories("local-repo local-repo")
add_repositories("levimc-repo https://github.com/LiteLDev/xmake-repo.git")

option("target_type")
    set_default("client")
    set_showmenu(true)
    set_values("server", "client")
option_end()

add_requires("levilamina 26.51.7", {configs = {target_type = get_config("target_type")}})
add_requires("nlohmann_json v3.12.0")
add_requires("levibuildscript")

if not has_config("vs_runtime") then
    set_runtimes("MD")
end

target("TouchCursor")
    set_version("0.1.0")
    add_rules("@levibuildscript/linkrule")
    add_rules("@levibuildscript/modpacker")
    if is_plat("windows") then
        add_defines("NOMINMAX", "UNICODE", "_HAS_CXX23=1")
        set_exceptions("none") -- To avoid conflicts with /EHa.
        add_cxflags("/EHa", "/utf-8", "/W4", "/w44265", "/w44289", "/w44296", "/w45263", "/w44738", "/w45204")
        add_cxflags(
            "/EHs",
            "-Werror=return-type",
            "-Werror=uninitialized",
            "-Wno-microsoft-cast",
            "-Wno-invalid-offsetof",
            "-Wno-c++2b-extensions",
            "-Wno-microsoft-include",
            "-Wno-overloaded-virtual",
            "-Wno-ignored-qualifiers",
            "-Wno-missing-field-initializers",
            "-Wno-potentially-evaluated-expression",
            "-Wno-pragma-system-header-outside-header",
            {tools = {"clang_cl"}}
        )
        set_toolchains("clang-cl")
        add_syslinks("user32")
    end
    add_packages("levilamina", "nlohmann_json")
    set_kind("shared")
    set_languages("c++20")
    set_symbols("debug")
    add_headerfiles("src/**.h")
    add_files("src/**.cpp")
    add_includedirs("src")
    -- Ship the resource pack (key-binding translations) next to the DLL.
    -- LeviLamina reads mods/<Mod>/resource_packs/<pack>/ as a resource pack.
    after_build(function (target)
        local root = os.projectdir()
        local packdir = path.join(root, "bin", target:name(), "resource_packs", "TouchCursorLang")
        if os.isfile(packdir) then
            os.rm(packdir)
        end
        os.mkdir(path.join(packdir, "texts"))
        os.cp(path.join(root, "resource_packs", "TouchCursorLang", "manifest.json"), packdir)
        os.cp(path.join(root, "resource_packs", "TouchCursorLang", "texts", "*.lang"), path.join(packdir, "texts"))
        os.cp(
            path.join(root, "resource_packs", "TouchCursorLang", "texts", "languages.json"),
            path.join(packdir, "texts")
        )
    end)
