add_rules("mode.debug", "mode.release")
add_rules("plugin.compile_commands.autoupdate", {outputdir = ".vscode"})

package("meshoptimizer")
    set_homepage("https://meshoptimizer.org/")
    set_description("Mesh geometry optimization library")
    set_license("MIT")
    add_urls("https://github.com/zeux/meshoptimizer/archive/refs/tags/v$(version).tar.gz")
    add_versions("1.0", "30d1c3651986b2074e847b17223a7269c9612ab7f148b944250f81214fed4993")
    on_install(function (package)
        io.writefile("xmake.lua", [[
            target("meshoptimizer")
                set_kind("static")
                set_languages("c++11")
                add_files("src/*.cpp")
                add_headerfiles("src/meshoptimizer.h")
        ]])
        import("package.tools.xmake").install(package)
    end)
package_end()

add_requires("glog", {configs = {gflags = false}})
add_requires("stb", "assimp", "cereal", "stduuid", "catch2", "zlib", "directxtex", "zstd")
add_requires("imgui", {configs = {win32 = true, dx12 = true}})
add_requires("imguizmo", {configs = {cxflags = "-DIMGUI_DEFINE_MATH_OPERATORS"}})
add_requires("meshoptimizer 1.0", {system = false})
add_requires("joltphysics v5.4.0", {system = false})
add_requires("winpixevent 2024.03.19", {system = false, configs = {shared = true}})

option("pix_tool")
    set_default("")
    set_showmenu(true)
    set_description("Path to a native pixtool.exe for Sun Temple profile reports")
option_end()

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

target("physics_backend")
    set_kind("static")
    set_languages("c++20")
    add_defines("CEREAL_RAPIDJSON_NAMESPACE=renderer_cereal_json", "IMGUI_DEFINE_MATH_OPERATORS")
    add_includedirs(".")
    add_files("engine/function/physics/*.cpp")
    add_packages("cereal", "glog", "stduuid", "imgui", "imguizmo", "joltphysics")

target("engine")
    add_deps("shaders", "physics_backend")
    set_kind("static")
    set_languages("c++20")
    add_defines("IMGUI_DEFINE_MATH_OPERATORS", {public = true})
    -- Assimp links a separate copy of RapidJSON. Keep cereal's symbols distinct.
    add_defines("CEREAL_RAPIDJSON_NAMESPACE=renderer_cereal_json", {public = true})
    add_includedirs(".", {public = true})
    add_files("engine/**.cpp")
    remove_files("RD/**.cpp")
    remove_files("engine/function/physics/*.cpp")

    add_packages("imgui", "imguizmo", "stb", "assimp", "cereal", "glog", "stduuid", {public = true} )
    add_packages("directxtex", "zstd", "meshoptimizer", "winpixevent")
    add_syslinks("d3d12", "dxgi", "dxguid", "D3DCompiler", "d2d1", "dwrite", "winmm", "user32", "gdi32", "ole32", "psapi")
    after_build(function (target)
        -- All renderer executables share this output directory, including launches outside xmake.
        local pix = target:pkg("winpixevent")
        local runtime = "WinPixEventRuntime.dll"
        local source = path.join(pix:installdir(), "bin", runtime)
        local destination = path.join(target:targetdir(), runtime)
        if not os.isfile(destination) or hash.sha256(source) ~= hash.sha256(destination) then
            os.cp(source, destination, {force = true})
        end
    end)

target("utest")
    set_kind("binary")
    set_languages("c++20")
    add_files("test/**.cpp")
    add_deps("engine")
    add_packages("catch2", "stb")

target("engine_cli")
    set_kind("binary")
    set_languages("c++20")
    set_rundir("$(projectdir)")
    add_includedirs(".")
    add_files("tools/engine_cli/*.cpp")
    add_packages("cereal", "stb")

target("sun_temple")
    set_kind("binary")
    set_languages("c++20")
    set_rundir("$(projectdir)")
    add_files("samples/sun_temple/*.cpp")
    add_packages("winpixevent")
    add_syslinks("shell32")
    if get_config("pix_tool") and get_config("pix_tool") ~= "" then
        add_runenvs("RENDERER_PIX_TOOL", get_config("pix_tool"))
    end
    add_deps("engine")

target("bistro")
    set_kind("binary")
    set_languages("c++20")
    set_rundir("$(projectdir)")
    add_files("samples/bistro/*.cpp")
    add_deps("engine")

target("physics_bucket")
    set_kind("binary")
    set_languages("c++20")
    set_rundir("$(projectdir)")
    add_files("samples/physics_bucket/*.cpp")
    add_deps("engine")
    add_packages("stb")

target("pvs_vulkan")
    set_default(false)
    set_kind("shared")
    set_languages("c++20")
    add_files("plugins/pvs/vulkan_baker.cpp")
    add_includedirs(".")
    add_links("vulkan-1")
    on_load(function (target)
        local sdk = os.getenv("VULKAN_SDK")
        if not sdk then return end
        local lib = target:arch() == "x64" and os.isdir(path.join(sdk, "Lib-x64")) and "Lib-x64" or "Lib"
        target:add("includedirs", path.join(sdk, "Include"))
        target:add("linkdirs", path.join(sdk, lib))
    end)
    before_build(function (target)
        import("core.project.depend")
        local sdk = assert(os.getenv("VULKAN_SDK"), "Set VULKAN_SDK to build the offline PVS Vulkan plugin.")
        local source = path.join(os.projectdir(), "plugins/pvs/conservative_raster.comp")
        local output = path.join(target:targetdir(), "pvs_conservative_raster.spv")
        local compiler = path.join(sdk, "Bin", "glslc.exe")
        depend.on_changed(function ()
            os.mkdir(target:targetdir())
            os.vrunv(compiler, {"--target-env=vulkan1.0", "-O", source, "-o", output})
        end, {dependfile = target:dependfile(output), files = {source, compiler}, changed = not os.isfile(output)})
    end)

target("pvs_bake")
    set_default(false)
    set_kind("binary")
    set_languages("c++20")
    set_rundir("$(projectdir)")
    add_files("tools/pvs_bake/*.cpp")
    add_deps("pvs_vulkan", {inherit = false})
    add_deps("engine")

-- xmake require --info gflags
-- xmake project -k vsxmake -m "debug,release"
