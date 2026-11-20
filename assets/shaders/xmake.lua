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
            {"generate_mipmaps", {"main", "cs_5_0"}},
            {"gpu_driven", {"ResetCS", "cs_5_0"}, {"CullCS", "cs_5_0"}, vertex, pixel},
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
            table.insert(files, fxc)
            for index = 2, #program do
                local entry, profile = table.unpack(program[index])
                local output = path.join(output_dir, name .. "." .. entry .. ".cso")
                local temporary = output .. ".tmp"
                depend.on_changed(function ()
                    cprint("${color.build.object}compiling.hlsl %s (%s)", name, entry)
                    os.vrunv(fxc, table.join({"/nologo", "/I", shader_dir, "/T", profile,
                        "/E", entry, "/Fo", temporary, source}, flags))
                    os.mv(temporary, output)
                end, {dependfile = target:dependfile(output), files = files,
                    values = {fxc, entry, profile, flags, signatures},
                    changed = not os.isfile(output) or os.filesize(output) == 0})
            end
        end
    end)
