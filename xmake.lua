local version = "0.2.28"

set_project("dynamips")
set_version(version)
set_languages("c23", "cxx23")
set_toolchains("clang")

add_rules("mode.debug", "mode.release")
if not has_config("system_packages") then
    add_rules("plugin.compile_commands.autoupdate", { outputdir = "." })
end

local default_jit_arch = is_arch("x86_64") and "amd64" or "nojit"

option("dynamips_arch")
    set_default(default_jit_arch)
    set_values("amd64", "x86", "ppc32", "nojit")
    set_showmenu(true)
    set_description("Select the JIT backend")
option_end()

option("enable_gen_eth")
    set_default(true)
    set_showmenu(true)
    set_description("Enable generic Ethernet through libpcap when available")
option_end()

option("enable_linux_eth")
    set_default(is_plat("linux"))
    set_showmenu(true)
    set_description("Enable Linux raw-socket Ethernet")
option_end()

option("system_packages")
    set_default(false)
    set_showmenu(true)
    set_description("Use system libelf and libpcap")
option_end()

if has_config("system_packages") then
    add_requires("libelf", { system = true })
else
    add_requires("libelf")
end
add_requires("asio 1.36.0", { system = false })
add_requires("cli11 2.7.2", { system = false, configs = { cmake = false } })
add_requires("asmjit 2024.05.21", { system = false })
add_requires("zlib 1.3.2", { system = false })
add_requires("minizip v1.3.2", { system = false })
if has_config("enable_gen_eth") then
    if has_config("system_packages") then
        add_requires("libpcap", { system = true })
    else
        add_requires("libpcap", { optional = true })
    end
end

local code = "stable"
local jit_arch = get_config("dynamips_arch") or default_jit_arch
local generated_dir = path.join(get_config("builddir") or "build", "generated", code)

rule("dynamips.microcode")
    before_buildcmd_file(function (target, batchcmds, sourcefile, opt)
        local outputfile = path.join(generated_dir, path.basename(sourcefile) .. "_dump.inc")
        local address = path.basename(sourcefile) == "mips64_microcode" and "0xbfc00000" or "0xfff00000"
        batchcmds:show_progress(opt.progress, "${color.build.object}generating %s", outputfile)
        batchcmds:mkdir(path.directory(outputfile))
        batchcmds:vrunv(target:dep("rom2c"):targetfile(), { sourcefile, outputfile, address })
        batchcmds:add_depfiles(sourcefile, target:dep("rom2c"):targetfile())
        batchcmds:set_depmtime(os.mtime(outputfile))
        batchcmds:set_depcache(target:dependfile(outputfile))
    end)
rule_end()

local function configure_dynamips_target()
    set_warnings("all")
    set_optimize("fastest")
    add_cflags("-fasm", "-fomit-frame-pointer", { force = true })
    add_includedirs("common", code, generated_dir)
    add_includedirs("include", { public = true })
    add_defines(
        'DYNAMIPS_VERSION="' .. version .. '"',
        'JIT_ARCH="' .. jit_arch .. '"',
        "JIT_CPU=CPU_" .. jit_arch,
        'MIPS64_ARCH_INC_FILE="mips64_' .. jit_arch .. '_trans.h"',
        'PPC32_ARCH_INC_FILE="ppc32_' .. jit_arch .. '_trans.h"',
        "HAS_POSIX_MEMALIGN=1",
        "HAS_RFC2553=1",
        "_FILE_OFFSET_BITS=64",
        "_LARGEFILE_SOURCE",
        "_LARGEFILE64_SOURCE",
        "_DEFAULT_SOURCE",
        "OSNAME=" .. (is_plat("macosx") and "Darwin" or is_plat("windows") and "Windows" or "Linux")
    )
    add_packages("libelf", { public = true })
    if is_plat("linux") then
        add_syslinks("dl", "rt", "nsl", "pthread", { public = true })
    else
        add_syslinks("pthread", { public = true })
    end
    if has_config("enable_linux_eth") and is_plat("linux") then
        add_defines("LINUX_ETH")
    end
    if has_config("enable_gen_eth") and has_package("libpcap") then
        add_defines("GEN_ETH")
        add_packages("libpcap", { public = true })
    end
    if jit_arch == "amd64" then
        add_cflags("-m64", { force = true })
        add_ldflags("-m64", { force = true })
    elseif jit_arch == "x86" or jit_arch == "ppc32" then
        add_cflags("-m32", { force = true })
        add_ldflags("-m32", { force = true })
    end
end

target("rom2c")
    set_default(false)
    set_kind("binary")
    set_plat(os.host())
    set_arch(os.arch())
    set_policy("build.fence", true)
    add_defines("_DEFAULT_SOURCE")
    add_includedirs("common", code)
    add_packages("libelf")
    add_files("common/rom2c.c")
target_end()

target("host-support")
    add_defines("_FILE_OFFSET_BITS=64", "_LARGEFILE_SOURCE", "_LARGEFILE64_SOURCE", "_DEFAULT_SOURCE")
    set_default(false)
    set_kind("object")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_files("src/host/native_fd.cppm", "src/host/host_memory.cppm", { public = true })
target_end()

target("dynamips-core")
    configure_dynamips_target()
    add_deps("host-support", { public = true })
    set_kind("static")
    add_packages("asio")
    add_packages("zlib", { public = true })
    add_files(
        "common/base64.cppm", "common/base64_compat.cpp",
        "common/crc.cpp", "common/hash.cpp", "common/mempool.cpp", "common/ptask.cpp",
        "common/rbtree.cpp", "common/timer.cpp", "common/rommon_var.cpp", "common/host_memory_compat.cpp", "common/net_packet.cppm", "common/net_io_udp.cppm", "common/vtty_io.cppm"
    )
    add_defines("DYNAMIPS_CPP_HOST_MEMORY", "DYNAMIPS_CPP_PACKET", "DYNAMIPS_ASIO_VTTY")
    add_files("common/registry.cppm", { public = true })
    add_deps("rom2c")
    add_rules("dynamips.microcode")
    add_files("common/*.c"
        .. "|dynamips_main.c|hv_*.c"
        .. "|ppc32_nojit_trans.c|ppc32_ppc32_trans.c|profiler.c|rom2c.c"
        .. "|base64.c|crc.c|hash.c|mempool.c|ptask.c|rbtree.c|timer.c|registry.c|rommon_var.c")
    after_install(function (target)
        for _, file in ipairs(target:pkg("zlib"):get("libfiles")) do
            os.cp(file, path.join(target:installdir(), "lib"))
        end
    end)
    if not (has_config("enable_linux_eth") and is_plat("linux")) then
        remove_files("common/linux_eth.c")
    end
    if not (has_config("enable_gen_eth") and has_package("libpcap")) then
        remove_files("common/gen_eth.c")
    end
    add_files(code .. "/*.c|hv_vm.c|hypervisor.c|mips_mts.c|mips64_*_trans.c|ppc32_*_trans.c")
    add_files(code .. "/mips64_microcode", code .. "/ppc32_microcode", { rule = "dynamips.microcode" })
    if jit_arch == "ppc32" then
        add_files(code .. "/mips64_ppc32_trans.c", "common/ppc32_ppc32_trans.c")
        add_cflags("-Wa,-mregnames", { force = true })
    else
        add_files(code .. "/mips64_" .. jit_arch .. "_trans.c")
        if jit_arch == "nojit" then
            add_files("common/ppc32_nojit_trans.c")
        else
            add_files(code .. "/ppc32_" .. jit_arch .. "_trans.c")
        end
    end
target_end()

target("dynamips-legacy-hypervisor")
    configure_dynamips_target()
    set_kind("static")
    set_default(false)
    add_deps("dynamips-core", { public = true })
    add_files("common/hv_*.c", "stable/hv_vm.c", "stable/hypervisor.c")
target_end()

target("host-transport")
    set_default(false)
    set_kind("object")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("host-support", { public = true })
    add_packages("asio", { public = true })
    add_files("src/host/console.cppm", "src/host/udp.cppm", { public = true })
target_end()

target("jit-core")
    add_deps("host-support", { public = true })
    set_default(false)
    set_kind("static")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_packages("asmjit", { public = true })
    add_files("modules/asmjit.cppm", "src/jit/ir.cppm", "src/jit/tlb.cppm", "src/jit/mips64.cppm", "src/jit/count_batch.cppm", "src/jit/amd64.cppm", "src/jit/memory.cppm", "src/jit/fifo.cppm", "src/jit/uart.cppm", "src/jit/example.cppm", "src/jit/dispatch.cppm", "src/jit/memory_dispatch.cppm", "src/jit/interpreter.cppm", "src/jit/mmu.cppm", "src/jit/physical.cppm", "src/jit/exceptions.cppm", "src/jit/devices.cppm", "src/jit/execution.cppm", { public = true })
target_end()

target("uart-console")
    set_default(false)
    set_kind("object")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("jit-core", "host-transport", { public = true })
    add_files("src/devices/console.cppm", { public = true })
target_end()

target("machine-core")
    set_default(false)
    set_kind("static")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("jit-core", "host-transport", { public = true })
    add_packages("libelf", "minizip", { public = true })
    add_files("src/machine/*.cppm", "src/devices/rom_services.cppm", "src/devices/byte_memory.cppm", "src/devices/c7200_midplane.cppm", "src/devices/c7200_iofpga.cppm", "src/devices/c7200_environment.cppm", "src/devices/serial_eeprom.cppm", "src/devices/ds1620.cppm", "src/devices/clpd6729.cppm", "src/devices/bootflash.cppm", "src/devices/gt64120.cppm", "src/devices/nvram_filesystem.cppm", "src/devices/ns16552.cppm", "src/devices/c3600_iofpga.cppm", "src/devices/dec21140.cppm", { public = true })
target_end()

target("boot-application")
    set_default(false)
    set_kind("static")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("machine-core", "host-transport", { public = true })
    add_files("src/boot/*.cppm", { public = true })
target_end()

target("native-runtime")
    set_default(false)
    set_kind("static")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("boot-application", { public = true })
    add_files("src/runtime/*.cppm", { public = true })
target_end()

-- The embedding library, described by pkgconfig/dynamips-native.pc. The
-- installed archive also contains the internal core archives and objects;
-- build.merge_archive is avoided because it drops them from other targets'
-- links.
target("dynamips-native")
    set_kind("static")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("native-runtime")
    add_files("bindings/*.cpp")
    add_headerfiles("include/dynamips/dynamips.h", { prefixdir = "dynamips" })
    add_installfiles("pkgconfig/dynamips-native.pc", { prefixdir = "lib/pkgconfig" })
    -- Static package archives ship beside the library; libelf stays a system
    -- dependency.
    after_install(function (target)
        local libdir = path.join(target:installdir(), "lib")
        local script = { "CREATE " .. path.join(libdir, path.filename(target:targetfile())) }
        for _, object in ipairs(target:objectfiles()) do
            table.insert(script, "ADDMOD " .. path.absolute(object))
        end
        for _, dep in ipairs(target:orderdeps()) do
            if dep:kind() == "static" then
                table.insert(script, "ADDLIB " .. path.absolute(dep:targetfile()))
            elseif dep:kind() == "object" then
                for _, object in ipairs(dep:objectfiles()) do
                    table.insert(script, "ADDMOD " .. path.absolute(object))
                end
            end
        end
        table.insert(script, "SAVE")
        table.insert(script, "END")
        local mri = os.tmpfile() .. ".mri"
        io.writefile(mri, table.concat(script, "\n") .. "\n")
        os.execv("ar", { "-M" }, { stdin = mri })
        os.rm(mri)
        local copied = {}
        local owners = table.join({ target }, target:orderdeps())
        for _, owner in ipairs(owners) do
            for _, pkg in ipairs(owner:orderpkgs()) do
                if pkg:name() ~= "libelf" then
                    for _, file in ipairs(pkg:get("libfiles") or {}) do
                        if file:endswith(".a") and not copied[file] then
                            copied[file] = true
                            os.cp(file, path.join(target:installdir(), "lib"))
                        end
                    end
                end
            end
        end
    end)
target_end()

target("embedding-test")
    set_default(false)
    set_kind("binary")
    set_languages("c11")
    set_warnings("all", "error")
    add_includedirs("include")
    add_deps("dynamips-native")
    add_files("tests/embedding.c")
    add_tests("c-api")
target_end()

target("runtime-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("native-runtime")
    add_files("tests/runtime.cpp")
    add_tests("lifecycle")
target_end()

target("terminal-console-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("host-transport")
    add_files("tests/terminal_console.cpp")
target_end()

target("c7200-boot")
    set_rundir("$(projectdir)")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("boot-application")
    add_files("src/boot_main.cpp")
target_end()

target("dynamips-downgrade")
    set_rundir("$(projectdir)")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("boot-application")
    add_packages("cli11")
    add_files("src/main.cpp", "src/cli/*.cppm")
target_end()

local boot_console_test = path.join(os.scriptdir(), "tests", "boot_console.py")
target("boot-console-test")
    set_default(false)
    set_kind("phony")
    add_deps("c7200-boot")
    on_run(function (target)
        os.execv("python3", {boot_console_test, path.absolute(target:dep("c7200-boot"):targetfile())})
    end)
target_end()

local terminal_console_check = path.join(os.scriptdir(), "tests", "terminal_console.py")
target("terminal-console-check")
    set_default(false)
    set_kind("phony")
    add_deps("terminal-console-test")
    on_run(function (target)
        os.execv("python3", {terminal_console_check, path.absolute(target:dep("terminal-console-test"):targetfile())})
    end)
target_end()

local cli_check = path.join(os.scriptdir(), "tests", "cli.py")
target("cli-check")
    set_default(false)
    set_kind("phony")
    add_deps("dynamips-downgrade")
    on_run(function (target)
        os.execv("python3", {cli_check, path.absolute(target:dep("dynamips-downgrade"):targetfile())})
    end)
target_end()

target("jit-playground")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("uart-console")
    add_files("src/jit_main.cpp")
target_end()


target("jit-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("jit-core")
    add_files("tests/jit.cpp")
    add_tests("lowering")
    add_tests("devices", {runargs = {"--devices"}})
target_end()

target("cpu-fault-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("jit-core")
    add_files("tests/cpu_faults.cpp")
    add_tests("semantics")
target_end()

target("mmu-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("jit-core")
    add_files("tests/mmu.cpp")
    add_tests("semantics")
target_end()

target("physical-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("jit-core")
    add_files("tests/physical.cpp")
    add_tests("semantics")
target_end()

target("exceptions-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("jit-core")
    add_files("tests/exceptions.cpp")
    add_tests("semantics")
target_end()

target("interpreter-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("jit-core")
    add_files("tests/interpreter.cpp")
    add_tests("semantics")
target_end()

target("count-batch-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("jit-core")
    add_files("tests/count_batch.cpp")
    add_tests("equivalence")
target_end()

target("count-dispatch-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("jit-core")
    add_files("tests/count_dispatch.cpp")
    add_tests("equivalence")
target_end()

target("ownership-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("jit-core")
    add_files("tests/memory_ownership.cpp")
    add_tests("ownership")
target_end()

target("memory-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("jit-core")
    add_files("tests/memory.cpp")
    add_tests("access")
target_end()

target("bounded-backend-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("jit-core")
    add_files("tests/region_backend.cpp")
    add_tests("semantics")
target_end()

target("bounded-dispatch-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("jit-core")
    add_files("tests/region_dispatch.cpp")
    add_tests("coherency")
target_end()

target("native-count-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("jit-core")
    add_files("tests/native_count.cpp")
    add_tests("contexts")
target_end()

target("device-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("jit-core")
    add_files("tests/devices.cpp")
    add_tests("bus-and-execution")
target_end()

target("console-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("uart-console")
    add_files("tests/console.cpp", "tests/console_guest.cpp")
    add_tests("unix-stream")
target_end()

target("rommon-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("machine-core")
    add_files("tests/rommon.cpp")
    add_tests("variables")
target_end()

target("bootflash-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("machine-core")
    add_files("tests/bootflash.cpp")
    add_tests("commands")
target_end()

target("interrupt-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("machine-core")
    add_files("tests/interrupts.cpp")
    add_tests("routing")
target_end()

target("pcmcia-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("machine-core")
    add_files("tests/pcmcia.cpp")
    add_tests("empty-sockets")
target_end()

target("temperature-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("machine-core")
    add_files("tests/temperature.cpp")
    add_tests("serial-protocol")
target_end()

target("machine-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("machine-core")
    add_files("tests/machine.cpp")
    add_tests("boot-contract", {runargs = {path.join(os.projectdir(), "stable", "mips64_microcode")}})
target_end()

target("ethernet-test")
    set_default(false)
    set_kind("binary")
    set_warnings("all", "error")
    add_cxxflags("-Wextra", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion")
    add_includedirs("include")
    add_deps("machine-core")
    add_files("tests/ethernet.cpp")
    add_tests("pci", { runargs = {"pci"} })
    add_tests("rings", { runargs = {"rings"} })
    add_tests("udp", { runargs = {"udp"} })
target_end()

target("host-test")
    configure_dynamips_target()
    set_default(false)
    set_kind("binary")
    add_deps("dynamips-core")
    add_files("tests/host.cpp", "tests/host_compat.c")
    add_tests("cpp-and-c")
target_end()

target("memory-bench")
    configure_dynamips_target()
    set_default(false)
    set_kind("binary")
    add_includedirs("include")
    add_defines("MEMORY_BENCH_RELEASE=" .. (is_mode("release") and "1" or "0"))
    add_deps("jit-core", "dynamips-core")
    add_files("benchmarks/memory.cpp", "benchmarks/memory_legacy.c")
target_end()

target("dynamips")
    configure_dynamips_target()
    set_kind("binary")
    add_deps("dynamips-core", "dynamips-legacy-hypervisor")
    add_files("common/dynamips_main.c")
    add_installfiles("LICENSE", "README.md", { prefixdir = "share/doc/dynamips" })
target_end()
