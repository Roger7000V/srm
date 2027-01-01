set_project("srm")
set_xmakever("2.8.7")
set_languages("c11")
set_defaultmode("release")
add_rules("mode.debug", "mode.release")
set_warnings("allextra", "error")

if not is_plat("windows") then
    add_cflags("-Wsign-conversion")
end

if is_mode("release") and not is_plat("windows") then
    option("__compiler")
        set_showmenu(false)
        -- Identify the compiler even when it runs under the generic name cc
        on_check(function (opt)
            import("core.tool.compiler")
            local cc = compiler.load("cc")
            local family = cc:name()
            if family == "cc" then
                local version = os.iorunv(cc:program(), {"--version"})
                family = version:find("clang") and "clang" or "gcc"
            elseif family == "zig_cc" then
                family = "clang"
            end
            opt:set_value(family)
        end)
    option_end()

    local family = get_config("__compiler")
    -- Let the compiler optimize across source files when linking the executable
    local lto = {gcc = "-flto=auto", clang = "-flto=full"}
    if lto[family] then
        add_cflags(lto[family], {force = true})
        add_ldflags("-O3", lto[family], {force = true})
        if family == "gcc" then
            add_ldflags("-fwhole-program")
            if is_plat("linux") then
                add_ldflags("-ffunction-sections", "-fdata-sections")
            end
        end
        if is_plat("linux") then
            add_ldflags("-Wl,--gc-sections")
        end
    end
end

if is_plat("windows", "mingw") then
    add_defines("WIN32_LEAN_AND_MEAN", "_WIN32_WINNT=0x0a00", "_CRT_SECURE_NO_WARNINGS")
    if is_plat("mingw") then
        -- Include the MinGW runtime so users do not need to install it separately
        add_ldflags("-static", {force = true})
    end
    if is_plat("windows") then
        set_runtimes("MT")
    elseif is_arch("arm64") then
        if is_mode("release") then
            -- Windows ARM64 GCC does not support -fvisibility=hidden
            set_symbols("none")
        end
        -- Start at wmain so Windows can pass filenames as wide characters
        on_config(function (target)
            local linker = target:tool("ld")
            if os.iorunv(linker, {"--version"}):find("clang") then
                target:add("ldflags", "-municode", {force = true})
            else
                -- ARM64 GCC needs the startup file selected explicitly
                local specs = path.join(target:autogendir(), "unicode.specs")
                io.writefile(specs, "*startfile:\ncrt2u.o%s crtbegin.o%s\n\n")
                target:add("ldflags", "-specs=" .. path.absolute(specs), {force = true})
            end
        end)
    else
        add_ldflags("-municode", {force = true})
    end
else
    add_defines("_FILE_OFFSET_BITS=64", "_POSIX_C_SOURCE=200809L")
    set_toolset("ld", get_config("cc") or "cc")
    add_defines(is_plat("linux") and "_GNU_SOURCE" or "_DARWIN_C_SOURCE")
end

target("srm")
    set_kind("binary")
    add_files("src/main.c", "src/wipe.c")
    if is_plat("windows", "mingw") then
        add_files("src/windows.c")
        add_syslinks("bcrypt", "rstrtmgr", "user32", "advapi32")
    else
        add_files("src/posix.c")
        add_syslinks("pthread")
    end

target("test")
    set_default(false)
    set_kind("binary")
    add_deps("srm")
    add_files("test/test.c")
    add_tests("cli", {run_timeout = 60000})
