#!/usr/bin/env python3
"""Compile every exported C# AOT module with the engine's LLVM toolchain.

This consumes a completed release export, never a method-selection profile.
Keep the source export unchanged between baseline, training, and profile use.
The output directory is suitable for Godot's mono_aot_dir SCons option.
"""

import argparse
import concurrent.futures
import hashlib
import importlib.util
import json
import re
import shutil
import subprocess
import tempfile
from pathlib import Path


def digest(path):
    value = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(block)
    return value.hexdigest()


LAYOUT_REFUSAL = re.compile(r"error: backend data layout '[^']*' does not match expected target description '[^']*'")
# What a data layout component decides, and what a module that depends on it has in its IR.
LAYOUT_RULES = (
    (re.compile(r"i128:"), re.compile(r"\bi128\b")),
    (re.compile(r"f128:"), re.compile(r"\bfp128\b")),
    (re.compile(r"p[1-9][0-9]*:|ni:"), re.compile(r"\baddrspace\(")),
)


def data_layout(ir):
    match = re.search(r'^target datalayout = "([^"\n]*)"$', ir, re.MULTILINE)
    if not match:
        raise RuntimeError("no data layout in the compiler's IR")
    return match[1]


def compiler_data_layout(emcc, target_flags):
    with tempfile.TemporaryDirectory() as directory:
        probe = Path(directory) / "probe.c"
        probe.write_text("int probe;\n")
        return data_layout(
            subprocess.check_output([emcc, "-S", "-emit-llvm", *target_flags, str(probe), "-o", "-"], text=True)
        )


def adopt_data_layout(ir, target):
    # The AOT compiler writes the data layout of the LLVM it was built with. Clang
    # used to replace it with its own and now refuses a module that differs. The
    # replacement is made here, and only where it cannot change the module: every
    # component the two layouts disagree on must be about types the module lacks.
    current = data_layout(ir)
    if current == target:
        return ir, None
    absent = set()
    for component in sorted(set(current.split("-")) ^ set(target.split("-"))):
        uses = [use for kind, use in LAYOUT_RULES if kind.match(component)]
        if not uses:
            raise RuntimeError(f"Data layouts '{current}' and '{target}' disagree on '{component}'")
        if uses[0] not in absent:
            if uses[0].search(ir):
                raise RuntimeError(f"Data layouts disagree on '{component}', which the module depends on")
            absent.add(uses[0])
    prefix = 'target datalayout = "'
    return ir.replace(prefix + current + '"', prefix + target + '"', 1), {"from": current, "to": target}


def upgrade_intrinsics(ir):
    # The AOT LLVM of .NET 9 and 10 emits these retired Wasm-specific names. Newer LLVM
    # uses the target-independent saturating subtraction intrinsics instead.
    # Arguments/results are the same vectors; no function or method is removed.
    # The disassembler's input-path comment differs between output directories.
    ir = re.sub(r"^; ModuleID = .*\n", "", ir, count=1)
    upgrades = {}
    for signedness, prefix in (("signed", "s"), ("unsigned", "u")):
        for vector in ("v16i8", "v8i16"):
            old = f"@llvm.wasm.sub.sat.{signedness}.{vector}("
            new = f"@llvm.{prefix}sub.sat.{vector}("
            if old in ir:
                upgrades[old[1:-1]] = ir.count(old)
                ir = ir.replace(old, new)
    unknown = re.findall(r"; Unknown intrinsic\n(?:[^\n]*\n)*?declare[^\n]*?@(llvm\.[^(]+)", ir)
    remaining = [name for name in unknown if not name.startswith(("llvm.ssub.sat.", "llvm.usub.sat."))]
    if remaining:
        raise RuntimeError(f"Unsupported LLVM intrinsics: {', '.join(remaining)}")
    return ir, upgrades


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("baseline", "generate", "use"))
    parser.add_argument("--aot-dir", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--profile", type=Path)
    parser.add_argument("--emcc", default="emcc")
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument(
        "--cache-dir", type=Path, help="reuse hash-checked AOT modules in an optional bounded local cache"
    )
    args = parser.parse_args()
    source, output = args.aot_dir.resolve(), args.output.resolve()
    if source == output or source in output.parents or output in source.parents:
        parser.error("use a separate output directory outside the source export")
    if args.cache_dir:
        args.cache_dir = args.cache_dir.resolve()
        if any(
            args.cache_dir == path or path in args.cache_dir.parents or args.cache_dir in path.parents
            for path in (source, output)
        ):
            parser.error("keep the cache outside the input and output directories")
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    profile = args.profile.resolve() if args.profile else None
    if args.mode == "use" and (profile is None or not profile.is_file()):
        parser.error("use requires --profile pointing to merged LLVM .profdata")
    if args.mode != "use" and profile:
        parser.error("--profile is only valid in use mode")
    modules = sorted(source.glob("*.dll.bc"))
    if not modules or not (source / "driver-gen.c").is_file():
        parser.error("--aot-dir must contain a completed export's bitcode and driver-gen.c")
    objects = {p.name.removesuffix(".o") for p in source.glob("*.dll.o")}
    if {p.name.removesuffix(".bc") for p in modules} != objects:
        parser.error("bitcode and AOT object lists differ; refusing to omit an assembly")
    if output.exists() and any(output.iterdir()):
        parser.error("output must be empty; retain each run's inputs and build record")
    output.mkdir(parents=True, exist_ok=True)

    # Generated registration and interop tables must match these exact assemblies.
    for pattern in ("*.c", "*.h", "*.dll.bc"):
        for path in source.glob(pattern):
            shutil.copy2(path, output / path.name)
    target_flags = ["-fwasm-exceptions", "-pthread", "-msimd128"]
    flags = ["-O2", *target_flags]
    if args.mode == "generate":
        flags += ["-fprofile-generate", "-fprofile-update=atomic"]
    elif args.mode == "use":
        flags += [f"-fprofile-use={profile}", "-Werror=profile-instr-out-of-date"]

    profile_hash = digest(profile) if profile else None
    compiler = subprocess.check_output([args.emcc, "--version"], text=True).strip()
    layout = compiler_data_layout(args.emcc, target_flags)
    cache = None
    if args.cache_dir:
        cache_helper = Path(__file__).with_name("pgo-cache.py")
        spec = importlib.util.spec_from_file_location("pgo_cache", cache_helper)
        cache_module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cache_module)
        toolchain = cache_module.cache_toolchain(args.emcc)
        if toolchain:
            cache = cache_module.ModuleCache(
                args.cache_dir,
                {
                    "helperSha256": digest(__file__),
                    "cacheHelperSha256": digest(cache_helper),
                    "compiler": compiler,
                    "toolchain": toolchain,
                    "mode": args.mode,
                    "flags": [
                        "-fprofile-use=<profile>" if flag.startswith("-fprofile-use=") else flag for flag in flags
                    ],
                    "profileSha256": profile_hash,
                },
            )
        else:
            print("AOT cache bypassed: custom compiler setup has untracked dependencies", flush=True)

    def compile_module(path):
        bitcode_hash = digest(path)
        cached = cache.restore(path.name, bitcode_hash, output) if cache else None
        if cached:
            print(f"{args.mode}: {path.name} (cached)", flush=True)
            return cached
        target = output / path.name.replace(".bc", ".o")
        # Disassemble without optimization to check the older runtime's IR.
        # Most modules are compiled from the byte-identical original bitcode.
        # The IR goes to standard output: a compiler that refuses the module's data
        # layout says so after printing it, and would take an output file back.
        ir_path = output / (path.name + ".ll")
        with ir_path.open("w") as ir_file:
            disassemble = subprocess.run(
                [
                    args.emcc,
                    "-S",
                    "-emit-llvm",
                    "-O0",
                    "-Xclang",
                    "-disable-llvm-passes",
                    *target_flags,
                    str(output / path.name),
                    "-o",
                    "-",
                ],
                text=True,
                stdout=ir_file,
                stderr=subprocess.PIPE,
            )
        errors = [line for line in disassemble.stderr.splitlines() if "error:" in line]
        if disassemble.returncode and not (len(errors) == 1 and LAYOUT_REFUSAL.search(errors[0])):
            (output / (path.name + ".log")).write_text(disassemble.stderr)
            raise RuntimeError(f"{path.name} IR inspection failed; see {path.name}.log")
        try:
            normalized, upgrades = upgrade_intrinsics(ir_path.read_text())
            normalized, layout_change = adopt_data_layout(normalized, layout)
        except RuntimeError as error:
            raise RuntimeError(f"{path.name}: {error}") from error
        if upgrades or layout_change:
            ir_path.write_text(normalized)
            compile_input = ir_path
        else:
            ir_path.unlink()
            compile_input = output / path.name
        command = [args.emcc, *flags, "-c", str(compile_input), "-o", str(target)]
        result = subprocess.run(command, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (output / (path.name + ".log")).write_text(disassemble.stderr + result.stdout)
        if result.returncode:
            raise RuntimeError(f"{path.name} failed; see {path.name}.log")
        print(f"{args.mode}: {path.name}", flush=True)
        record = {
            "module": path.name,
            "bitcodeSha256": bitcode_hash,
            "compileInputSha256": digest(compile_input),
            "intrinsicUpgrades": upgrades,
            "dataLayout": layout_change,
            "objectSha256": digest(target),
        }
        if layout_change and not upgrades:
            # Several times the size of the bitcode, and one line away from what
            # the compiler prints for it. The record holds that line and the hash.
            ir_path.unlink()
        if cache:
            try:
                cache.store(record, output)
            except OSError as error:
                print(f"AOT cache write skipped for {path.name}: {error}", flush=True)
        return record

    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        # The game, generic instances, bindings and core library dominate work.
        # Start larger modules first, keeping the manifest order stable.
        records = sorted(
            pool.map(compile_module, sorted(modules, key=lambda p: p.stat().st_size, reverse=True)),
            key=lambda record: record["module"],
        )
    if cache:
        cache.prune()
    record = {
        "mode": args.mode,
        "source": str(source),
        "compiler": compiler,
        "flags": flags,
        "dataLayout": layout,
        "profileSha256": profile_hash,
        "modules": records,
    }
    (output / "pgo-build.json").write_text(json.dumps(record, indent=2) + "\n")
    print(f"Compiled all {len(records)} assemblies. mono_aot_dir={output}")


if __name__ == "__main__":
    main()
