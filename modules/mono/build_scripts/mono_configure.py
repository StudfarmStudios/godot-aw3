import glob
import os
import os.path
import shutil


def is_desktop(platform):
    return platform in ["windows", "macos", "linuxbsd"]


def is_unix_like(platform):
    return platform in ["macos", "linuxbsd", "android", "ios"]


def module_supports_tools_on(platform):
    return is_desktop(platform)


def configure(env, env_mono):
    if env.editor_build:
        if not module_supports_tools_on(env["platform"]):
            raise RuntimeError("This module does not currently support building for this platform for editor builds.")
        env_mono.Append(CPPDEFINES=["GD_MONO_HOT_RELOAD"])

    if env["platform"] == "web":
        rid = get_rid(env["platform"], env["arch"])

        this_script_dir = os.path.dirname(os.path.realpath(__file__))
        module_dir = os.path.abspath(os.path.join(this_script_dir, os.pardir))
        get_runtime_pack_project_path = os.path.join(module_dir, "runtime", "GetRuntimePack")

        mono_runtime_copy_path = os.path.join(get_runtime_pack_project_path, "bin", "mono_runtime")
        try:
            shutil.rmtree(mono_runtime_copy_path)
        except FileNotFoundError:
            # It's fine if this directory doesn't exist.
            pass

        # GetRuntimePack.csproj imports SdkPackageVersions.props (see Directory.Build.props).
        # build_assemblies.py writes that file too, but the web template can be built in a
        # tree where the editor's assemblies never were.
        from build_scripts.build_assemblies import generate_sdk_package_versions

        generate_sdk_package_versions()

        import subprocess

        # The runtime pack has to be built with the same wasm features as the
        # engine, or the two disagree about pthreads at link time. The game's
        # own publish must match as well (WasmEnableThreads in its .csproj).
        exit_code = subprocess.call([
            "dotnet",
            "publish",
            get_runtime_pack_project_path,
            "-r",
            "browser-wasm",
            "--self-contained",
            "-c",
            "Release",
            "-p:WasmEnableThreads=" + ("true" if env["threads"] else "false"),
        ])
        if exit_code != 0:
            raise RuntimeError("Couldn't retrieve Mono runtime pack for '" + rid + "'.")

        with open(os.path.join(get_runtime_pack_project_path, "bin", rid, "runtime-pack-dir.txt")) as f:
            mono_runtime_path = os.path.join(f.readline().strip(), "runtimes", rid, "native")
            shutil.copytree(mono_runtime_path, mono_runtime_copy_path)
            mono_runtime_path = mono_runtime_copy_path

        # The default Mono runtime uses WASM exceptions.
        env.Append(CCFLAGS=["-fwasm-exceptions"])
        env.Append(LINKFLAGS=["-fwasm-exceptions"])

        env_mono.Prepend(CPPPATH=os.path.join(mono_runtime_path, "include", "mono-2.0"))

        env_mono.Append(LIBPATH=[mono_runtime_path])

        # Mono libraries.
        add_mono_library(env, "libmonosgen-2.0.a", mono_runtime_path)
        add_mono_library(env, "libmono-wasm-eh-wasm.a", mono_runtime_path)
        add_mono_library(env, "libmono-ee-interp.a", mono_runtime_path)
        add_mono_library(env, "libSystem.Native.a", mono_runtime_path)
        add_mono_library(env, "libSystem.Globalization.Native.a", mono_runtime_path)
        add_mono_library(env, "libSystem.IO.Compression.Native.a", mono_runtime_path)
        add_mono_library(env, "wasm-bundled-timezones.a", mono_runtime_path)
        # SIMD must match WasmEnableSIMD in GetRuntimePack.csproj and the game
        # project, and AOT will not compile without it. An interpreter-only build
        # needs the opposite (it cannot expand PackedSimd intrinsics - the managed
        # fallbacks recurse until the stack blows), so the two cannot be served by
        # one configuration; this build targets AOT.
        add_mono_library(env, "libmono-wasm-simd.a", mono_runtime_path)
        add_mono_library(env, "libmono-icall-table.a", mono_runtime_path)
        add_mono_library(env, "libicuuc.a", mono_runtime_path)
        add_mono_library(env, "libicudata.a", mono_runtime_path)
        add_mono_library(env, "libicui18n.a", mono_runtime_path)
        add_mono_library(env, "libz.a", mono_runtime_path)

        # Mono components.
        add_mono_component(env, "debugger", mono_runtime_path)
        add_mono_component(env, "diagnostics_tracing", mono_runtime_path)
        add_mono_component(env, "hot_reload", mono_runtime_path)
        add_mono_component(env, "marshal-ilgen", mono_runtime_path)

        # WASM additional sources.
        env_thirdparty = env_mono.Clone()
        env_thirdparty.disable_warnings()
        env_thirdparty.Append(CPPDEFINES=["GEN_PINVOKE"])
        if env["dlink_enabled"]:
            env_thirdparty.Append(CPPDEFINES=["WASM_SUPPORTS_DLOPEN"])
        env_thirdparty.Prepend(CPPPATH=os.path.join(mono_runtime_path, "include", "wasm"))
        # The folder name is GetRuntimePack.csproj's TargetFramework. It has to be the framework
        # GodotSharp targets: the game's publish ships that version's class library, and it only
        # runs on the Mono runtime of the same version, which is the one linked in here.
        get_runtime_pack_project_includes = os.path.join(
            get_runtime_pack_project_path, "obj", "Release", "net10.0", rid, "wasm", "for-publish"
        )

        # mono_aot_dir is the name this option had before it was merged with mono_wasm_aot_dir.
        aot_dir = env.get("mono_wasm_aot_dir", "") or env.get("mono_aot_dir", "")
        if aot_dir:
            # Link a game's AOT-compiled assemblies into the template. The game's publish generated
            # the tables runtime.c and pinvoke.c include (driver-gen.c registers the AOT modules and
            # selects llvmonly+interpreter mode), so use its folder instead of GetRuntimePack's.
            aot_dir = os.path.abspath(os.path.expanduser(aot_dir))
            if not os.path.isfile(os.path.join(aot_dir, "driver-gen.c")):
                raise RuntimeError(
                    "mono_wasm_aot_dir '"
                    + aot_dir
                    + "' has no driver-gen.c. Publish the game with RunAOTCompilation=true first."
                )
            aot_objects = sorted(glob.glob(os.path.join(aot_dir, "*.dll.o")))
            if not aot_objects:
                raise RuntimeError("mono_wasm_aot_dir '" + aot_dir + "' has no AOT objects (*.dll.o).")
            # misc/web-export/wasm.sh and the games' release scripts check for this line.
            print(f"Mono: linking {len(aot_objects)} AOT-compiled assemblies from '{aot_dir}'.")
            get_runtime_pack_project_includes = aot_dir
            env_thirdparty.Append(CPPDEFINES=["ENABLE_AOT", "DRIVER_GEN"])
            env_mono.Append(CPPDEFINES=["GD_MONO_WASM_AOT"])
            env.Append(LINKFLAGS=aot_objects)
            # SCons doesn't treat files in LINKFLAGS as inputs; platform/web/SCsub makes the program
            # depend on these, so a new AOT compile relinks the template.
            env.Append(WEB_LINK_DEPENDS=aot_objects)

        env_thirdparty.Prepend(CPPPATH=os.path.join(get_runtime_pack_project_includes))
        wasm_sources = [
            os.path.join(mono_runtime_path, "src", "runtime.c"),
            os.path.join(mono_runtime_path, "src", "driver.c"),
            os.path.join(mono_runtime_path, "src", "corebindings.c"),
            os.path.join(mono_runtime_path, "src", "pinvoke.c"),
        ]

        # The .NET 10 packs give System.Threading.Lock the same owner ID on
        # every thread; this links a per-thread one (see the source file).
        if env["threads"]:
            wasm_sources.append(os.path.join(this_script_dir, "wasm_thread_id.c"))
            env.Append(LINKFLAGS=["-Wl,--wrap=SystemNative_TryGetUInt32OSThreadId"])

        env_thirdparty.add_source_files(env.modules_sources, wasm_sources)

        env.AddJSLibraries([os.path.join(mono_runtime_path, "src", "es6", "dotnet.es6.lib.js")])


"""
Get the .NET runtime identifier for the given Godot platform and architecture names.
"""


def get_rid(platform: str, arch: str):
    # Web runtime identifier is always browser-wasm.
    if platform == "web":
        return "browser-wasm"

    # Platform renames.
    if platform == "macos":
        platform = "osx"
    elif platform == "linuxbsd":
        platform = "linux"

    # Arch renames.
    if arch == "x86_32":
        arch = "x86"
    elif arch == "x86_64":
        arch = "x64"
    elif arch == "arm32":
        arch = "arm"

    return platform + "-" + arch


"""
Link mono components statically (use the stubs to load them dynamically at runtime).
See: https://github.com/dotnet/runtime/blob/main/docs/design/mono/components.md
"""


def add_mono_component(env, name: str, mono_runtime_path: str, is_stub: bool = False):
    stub_suffix = "-stub" if is_stub else ""
    component_filename = "libmono-component-" + name + stub_suffix + "-static.a"
    add_mono_library(env, component_filename, mono_runtime_path)


"""
Link mono library archive (.a) statically.
"""


def add_mono_library(env, filename: str, mono_runtime_path: str):
    assert filename.endswith(".a")
    env.Append(
        LINKFLAGS=[
            "-Wl,-whole-archive",
            os.path.join(mono_runtime_path, filename),
            "-Wl,-no-whole-archive",
        ]
    )
