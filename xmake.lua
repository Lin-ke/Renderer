add_rules("mode.debug", "mode.release")
add_rules("plugin.compile_commands.autoupdate", {outputdir = ".vscode"})


add_requires("glog", {configs = {gflags = false}})
add_requires("stb", "assimp", "cereal", "stduuid", "catch2", "zlib", "directxtex", "zstd")
add_requires("imgui", {configs = {win32 = true, dx12 = true}})
add_requires("imguizmo", {configs = {cxflags = "-DIMGUI_DEFINE_MATH_OPERATORS"}})

set_encodings("utf-8")
add_defines("UNICODE", "_UNICODE")
-- clangd目前不支持cpp23：(看.clangd可以调整)
if is_mode("debug") then
    add_defines("_DEBUG_")
end
if is_mode("release") then
    set_options("optimize", "O3")
end



includes("assets/shaders/xmake.lua")

target("engine")
    add_deps("shaders")
    set_kind("static")
    set_languages("c++20")
    add_defines("IMGUI_DEFINE_MATH_OPERATORS", {public = true})
    -- Assimp links a separate copy of RapidJSON. Keep cereal's symbols distinct.
    add_defines("CEREAL_RAPIDJSON_NAMESPACE=renderer_cereal_json", {public = true})
    add_includedirs(".", {public = true})
    add_files("engine/**.cpp")
    remove_files("RD/**.cpp")

    add_packages("imgui", "imguizmo", "stb", "assimp", "cereal", "glog", "stduuid", {public = true} )
    add_packages("directxtex", "zstd")
    add_syslinks("d3d12", "dxgi", "dxguid", "D3DCompiler", "d2d1", "dwrite", "winmm", "user32", "gdi32", "ole32", "psapi")

target("game")
    set_kind("binary")
    set_languages("c++20")
    set_rundir("$(projectdir)")
    add_files("game/**.cpp")
    add_deps("engine")

target("utest")
    set_kind("binary")
    set_languages("c++20")
    add_files("test/**.cpp")
    add_deps("engine")
    add_packages("catch2", "stb")

target("sun_temple")
    set_kind("binary")
    set_languages("c++20")
    set_rundir("$(projectdir)")
    add_files("samples/sun_temple/main.cpp")
    add_deps("engine")

-- xmake require --info gflags
-- xmake project -k vsxmake -m "debug,release"
