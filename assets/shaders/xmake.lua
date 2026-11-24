target("shaders")
    set_kind("phony")
    on_build(function (target)
        import("core.project.config")
        import("core.project.depend")
        import("lib.detect.find_program")

        local shader_dir = path.join(os.projectdir(), "assets", "shaders")
        local output_dir = path.join(target:targetdir(), "shaders")
        local vertex = {"VSMain", "vs_5_0"}
        local pixel = {"PSMain", "ps_5_0"}
        local programs = {
            {"bloom", {"BrightCS", "cs_5_0"}, {"BlurCS", "cs_5_0"},
                {"CompositeVS", "vs_5_0"}, {"CompositePS", "ps_5_0"}},
            {"deferred_lighting", vertex, pixel},
            {"depth_pass", vertex},
            {"depth_visualize", vertex, pixel},
            {"forward_pass", vertex, pixel},
            {"g_buffer", vertex, pixel},
            {"g_buffer_gpu", {"VSMain", "vs_6_6"}, {"PSMain", "ps_6_6"}, {"DepthVS", "vs_6_6"}},
            {"generate_mipmaps", {"main", "cs_5_0"}},
            {"gpu_driven", {"ResetCS", "cs_5_0"}, {"CullCS", "cs_5_0"}, {"CullHiZCS", "cs_5_0"}, vertex, pixel},
            {"hi_z", {"ReduceHiZCS", "cs_5_0"}},
            {"cluster_raster", {"ClearCS", "cs_6_6"}, {"ResetHardwareDrawCS", "cs_6_6"},
                {"ClassifyCS", "cs_6_6"}, {"BinSeedCS", "cs_6_6"}, {"UnpackDepthCS", "cs_6_6"},
                {"BinRemainingCS", "cs_6_6"}, {"RasterSoftwareCS", "cs_6_6"},
                {"HardwareRasterVS", "vs_6_6"}, {"HardwareRasterPS", "ps_6_6"}, {"ResolveVS", "vs_6_6"}, {"ResolvePS", "ps_6_6"},
                {"ClearSharedCS", "cs_6_6"}, {"UnpackSharedDepthCS", "cs_6_6"}, {"HardwareRasterSharedPS", "ps_6_6"},
                {"ResolveSharedPS", "ps_6_6"}, {"RasterSoftwareSeedDepthCS", "cs_6_6"},
                {"BinNativeSeedCS", "cs_6_6"}, {"BinNativeRemainingCS", "cs_6_6"}, {"CompactNativeHardwareCS", "cs_6_6"},
                {"HardwareRasterNativeVS", "vs_6_6"}, {"HardwareRasterNativePS", "ps_6_6"},
                {"UnpackNativeDepthCS", "cs_6_6"}, {"ResolveNativePS", "ps_6_6"},
                {"PackNativeHardwareCS", "cs_6_6"}, {"ClassifyTemporalCS", "cs_6_6"},
                {"BinSortedMainCS", "cs_6_6"}, {"BinSortedPostCS", "cs_6_6"},
                {"ResetSortedHardwareCS", "cs_6_6"}, {"PrefixSortedHardwareCS", "cs_6_6"},
                {"ScatterSortedHardwareCS", "cs_6_6"}, {"ResetSoftwareWorkCS", "cs_6_6"},
                {"CompactSoftwareWorkCS", "cs_6_6"}, {"BuildSoftwareDispatchCS", "cs_6_6"},
                {"RasterCompactSoftwareCS", "cs_6_6"}, {"RasterCompactSoftwareSeedDepthCS", "cs_6_6"}},
            {"cluster_raster_probe", {"RasterProbeCountCS", "cs_6_6"}, {"RasterProbeChecksumCS", "cs_6_6"},
                {"RasterProbeClearHistogramCS", "cs_6_6"}, {"RasterProbeClearVisibilityCS", "cs_6_6"}, {"RasterProbeAtomicCS", "cs_6_6"},
                {"RasterProbeSeedDepthCountCS", "cs_6_6"}},
            {"npr_forward", vertex, pixel},
            {"panorama_to_cubemap_cs", {"CSMain", "cs_5_0"}},
            {"skybox", vertex, pixel}
        }

        local msvc = target:toolchain("msvc")
        local vcvars = msvc and msvc:config("vcvars") or {}
        local sdk_bin = vcvars.WindowsSdkVerBinPath or os.getenv("WindowsSdkVerBinPath")
        local search_paths = sdk_bin and {path.join(sdk_bin, os.arch()), path.join(sdk_bin, "x86")} or {}
        local fxc = assert(find_program("fxc.exe", {paths = search_paths, check = function () return true end,
            cachekey = sdk_bin or "PATH", force = true}),
            "FXC was not found. Install the Windows SDK with the HLSL compiler or add fxc.exe to PATH.")
        local native_sdk_bin = sdk_bin and path.join(sdk_bin, config.arch())
        local native_dxc = native_sdk_bin and path.join(native_sdk_bin, "dxc.exe")
        local dxc = native_dxc and os.isfile(native_dxc) and native_dxc or
            assert(find_program("dxc.exe", {check = function () return true end}), "DXC was not found in the Windows SDK or PATH.")
        local dxcompiler = native_sdk_bin and path.join(native_sdk_bin, "dxcompiler.dll") or
            path.join(path.directory(dxc), "dxcompiler.dll")
        if not os.isfile(dxcompiler) then dxcompiler = path.join(path.directory(dxc), "dxcompiler.dll") end
        assert(os.isfile(dxcompiler), "The native DXC runtime dxcompiler.dll was not found.")
        os.mkdir(target:targetdir())
        local runtime = path.join(target:targetdir(), "dxcompiler.dll")
        depend.on_changed(function () os.cp(dxcompiler, runtime) end, {
            dependfile = target:dependfile(runtime), files = {dxcompiler}, changed = not os.isfile(runtime)})

        -- Track sources and their literal includes, including edits within a single timestamp tick.
        local fingerprints = {}
        local function track(file, files, signatures, visited)
            file = path.absolute(file)
            if visited[file] then return end
            visited[file] = true
            table.insert(files, file)
            fingerprints[file] = fingerprints[file] or hash.sha256(file)
            table.insert(signatures, fingerprints[file])
            for line in io.lines(file) do
                local include = line:match('^%s*#%s*include%s*"([^"]+)"') or
                    line:match("^%s*#%s*include%s*<([^>]+)>")
                if include then
                    local included_file = path.join(path.directory(file), include)
                    if not os.isfile(included_file) then included_file = path.join(shader_dir, include) end
                    if os.isfile(included_file) then track(included_file, files, signatures, visited) end
                end
            end
        end

        os.mkdir(output_dir)
        local flags = config.mode() == "debug" and {"/Ges", "/Zi", "/Od"} or {"/Ges", "/O1"}
        for _, program in ipairs(programs) do
            local name = program[1]
            local source = path.join(shader_dir, name .. ".hlsl")
            local files, signatures = {}, {}
            track(source, files, signatures, {})
            for index = 2, #program do
                local entry, profile = table.unpack(program[index])
                local use_dxc = profile:find("_6_", 1, true)
                local compiler = use_dxc and dxc or fxc
                local compiler_flags = use_dxc and (config.mode() == "debug" and {"/Ges", "/Zi", "/Od", "/Qembed_debug"}
                    or {"/Ges", "/O1"}) or flags
                local output = path.join(output_dir, name .. "." .. entry .. ".cso")
                local temporary = output .. ".tmp"
                depend.on_changed(function ()
                    cprint("${color.build.object}compiling.hlsl %s (%s)", name, entry)
                    os.vrunv(compiler, table.join({"/nologo", "/I", shader_dir, "/T", profile,
                        "/E", entry, "/Fo", temporary, source}, compiler_flags))
                    os.mv(temporary, output)
                end, {dependfile = target:dependfile(output), files = table.join(files, {compiler}),
                    values = {compiler, entry, profile, compiler_flags, signatures},
                    changed = not os.isfile(output) or os.filesize(output) == 0})
            end
        end
    end)
