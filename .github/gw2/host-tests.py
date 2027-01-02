#!/usr/bin/env python3
"""Builds and runs the host tests that need no Mac, on Linux with g++, Python 3.13 or later, and meson and ninja (host_mutate's):

  host-tests.py [--jobs <n>] [<test>...]

The tests, their sources and their flags are those of tests/host/meson.build, so a new one there runs here too. The
C++ tests build with ASan and UBSan, and those in THREADED once more with TSan. A compiler warning, a sanitizer's
report is a failure. The checkout needs the submodule include/native/directx.

Not run, each named in SKIPPED:
- what links LLVM and the converter (airconv_host_dep in meson.build), whose LLVM 15 only the Mac's build has:
  host_readerio_frame, host_ray_dispatchers, host_parse_shared, host_coherent_version, host_pixel_input_declarations,
  host_geometry_payload, host_geometry_packing, host_dxil_header, host_position_invariance, host_metallib_header,
  host_implicit_samplers, host_vertex_pulling, host_constant_rows, host_sign_guards, host_texel_forms, host_air_opt,
  host_programmable_offsets. The last three also call Apple's AIR verifier
- host_shader_store: the bridge's shader store is Objective-C and needs Foundation and Metal
- host_tessellator, host_tessellation_templates: every factor and partitioning, minutes even without a sanitizer
- host_metal_target: reads a built d3d11.dll
host_dxbc_hash is built, but skips itself unless MULLION_HASHED names directories of shader containers.
"""
import argparse
import os
import re
import shlex
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
HOST = os.path.join(ROOT, "tests/host")

SKIPPED = set("""
host_readerio_frame host_ray_dispatchers host_parse_shared host_coherent_version host_pixel_input_declarations
host_geometry_payload host_geometry_packing host_dxil_header host_position_invariance host_metallib_header
host_texel_forms host_air_opt host_programmable_offsets host_shader_store host_tessellator host_tessellation_templates
host_metal_target host_implicit_samplers host_vertex_pulling host_constant_rows host_sign_guards
""".split())
THREADED = set("""
host_residency host_buffer_pool host_texture_pool host_texture_snapshots host_resource_initializer host_metal4
host_tasks host_diag_background host_encoder_relation host_window_occlusion host_display_cache host_pipeline_replay
host_prewarm host_device_mutex host_d3d11_bindings
""".split())

# macOS's commands that tests/run.py asks for the machine: free memory, the pressure's level (1 is normal), names.
# footprint's answer names no process, so the tests running take no memory
MACOS = """#!/bin/sh
case "$*" in
*kern.memorystatus_level*) echo 100 0 8589934592 ;;
*kern.memorystatus_vm_pressure_level*) echo 1 ;;
*) echo none ;;
esac
"""

# meson.build's warning_level and native_compiler_args, without what only clang knows
WARNINGS = ["-Wall", "-Wextra", "-Werror", "-Wimplicit-fallthrough", "-Wno-unused-parameter",
            "-Wno-unused-const-variable", "-Wno-missing-braces"]
INCLUDES = {
    "mullion_include_path": ["include", "libs"],
    "mullion_native_include_path": ["include/native/windows", "include/native/directx"],
}
SANITIZERS = {"asan": "address,undefined", "tsan": "thread"}
ENVIRONMENT = dict(os.environ, UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1", TSAN_OPTIONS="halt_on_error=1",
                   PYTHONDONTWRITEBYTECODE="1")
# meson's exit status of a test that skips itself
SKIP = 77


def strings(text):
    return re.findall(r"'([^']*)'", text)


def arguments(text, known):
    """a call's arguments, from after its parenthesis: the positional ones, and the keyword ones by name"""
    positional, keywords, name, begin, depth = [], {}, None, 0, 0
    for token in re.finditer(r"'[^']*'|[(\[{]|[)\]}]|,|\b(\w+)\s*:", text):
        if token[0] in "([{":
            depth += 1
        elif depth and token[0] in ")]}":
            depth -= 1
        elif depth or token[0][0] == "'":
            continue
        elif token[1]:
            if name or token[1] not in known or token[1] in keywords:
                sys.exit(f"meson.build: can't read the keyword {token[1]} of {text[:60]!r}")
            name, begin = token[1], token.end()
        else:
            value = text[begin:token.start()].strip()
            if name:
                keywords[name] = value
            elif value:
                positional.append(value)
            name, begin = None, token.end()
            if token[0] == ")":
                return positional, keywords
    sys.exit(f"meson.build: no end of {text[:60]!r}")


def declared():
    """meson.build's tests by name: (sources, compiler flags, linker flags) or a Python test's command"""
    with open(os.path.join(HOST, "meson.build"), encoding="utf-8") as f:
        text = re.sub(r"^\s*#.*\n", "", f.read(), flags=re.M)
    tests = {}
    for block in re.split(r"^test\(", text, flags=re.M)[1:]:
        (title, program, *_), keywords = arguments(block, {"suite", "args", "timeout"})
        name = "".join(strings(title))
        if strings(keywords.get("suite", "")) != ["host"] or not name or name in tests:
            sys.exit(f"meson.build: can't read {title}")
        if name in SKIPPED:
            tests[name] = None
        elif program.startswith("find_program('python3'"):
            script, _, rest = keywords["args"].partition(")")
            tests[name] = [sys.executable, os.path.join(HOST, *strings(script)),
                           *(os.path.join(ROOT, *strings(a)) for a in re.findall(r"project_source_root\(\)[^\],]*", rest))]
        elif program.startswith("executable("):
            if "args" in keywords:
                sys.exit(f"meson.build: {name} takes arguments, which only a Python test is given")
            # known, and nothing to do for: every build here is native, C++20 and with threads
            (_, *sources), keywords = arguments(program.removeprefix("executable("), {
                "include_directories", "cpp_args", "link_args", "dependencies", "override_options", "native"})
            includes = keywords.get("include_directories", "")
            folders = [os.path.join(HOST, d) for d in strings(includes)]
            for variable, paths in INCLUDES.items():
                if variable in includes:
                    folders += [os.path.join(ROOT, p) for p in paths]
            tests[name] = ([os.path.join(HOST, s) for s in strings(" ".join(sources))],
                           strings(keywords.get("cpp_args", "")) + ["-I" + d for d in folders],
                           strings(keywords.get("link_args", "")))
        else:
            sys.exit(f"meson.build: can't read what {name} runs")
    if (count := len(re.findall(r"\btest\s*\(", text))) != len(tests):
        sys.exit(f"meson.build: {count} tests, of which {len(tests)} could be read")
    return tests


def run(name, commands):
    """runs one test's commands up to the first that fails, and prints their output in one piece"""
    start, output = time.monotonic(), ""
    for command in commands:
        try:
            done = subprocess.run(command, cwd=ROOT, env=ENVIRONMENT, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, text=True, errors="replace", timeout=300)
            status, printed = done.returncode, done.stdout
        except subprocess.TimeoutExpired as e:
            status, printed = "timeout", (e.stdout or b"").decode(errors="replace")
        output += printed
        if status:
            output += f"exit status {status}: {shlex.join(command)}\n"
            break
    result = {0: "ok", SKIP: "skipped"}.get(status, "FAILED")
    print(f"{result} {name} ({time.monotonic() - start:.1f} s)\n{output if status else ''}", end="", flush=True)
    return result


def compiled(test, sanitizer, build, name):
    sources, flags, link = test
    flags = ["-O1", "-g", "-fno-omit-frame-pointer", f"-fsanitize={SANITIZERS[sanitizer]}", *WARNINGS, *flags,
             "-I" + build]
    if "-Wl,-dead_strip" in link:
        flags += ["-ffunction-sections", "-fdata-sections"]
        link = ["-Wl,--gc-sections" if a == "-Wl,-dead_strip" else a for a in link]
    program = os.path.join(build, f"{name}-{sanitizer}")
    commands, objects = [], []
    for i, source in enumerate(sources):
        objects.append(f"{program}-{i}.o")
        compiler = ["gcc"] if source.endswith(".c") else ["g++", "-std=c++20"]
        commands.append([*compiler, *flags, "-c", source, "-o", objects[-1]])
    return [*commands, ["g++", *flags, *objects, *link, "-pthread", "-o", program], [program]]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--jobs", type=int, default=os.cpu_count())
    ap.add_argument("tests", nargs="*", metavar="test")
    a = ap.parse_args()
    tests = declared()
    unknown = (SKIPPED | THREADED | set(a.tests)) - set(tests)
    if unknown:
        sys.exit(f"not in tests/host/meson.build: {' '.join(sorted(unknown))}")
    chosen = {n: t for n, t in tests.items() if t and (not a.tests or n in a.tests)}
    if not chosen:
        sys.exit("no tests to run")
    print(f"not run: {' '.join(sorted(set(tests) - set(chosen)))}", flush=True)
    with tempfile.TemporaryDirectory(prefix="host-tests-") as build:
        d3d11 = os.path.join(ROOT, "src/d3d11")
        for script, source, header in [("d3d11_parts.py", d3d11, "d3d11_parts.hpp"),
                                       ("pass_bindings.py", os.path.join(d3d11, "d3d11_context_impl.cpp"), "pass_bindings.hpp")]:
            subprocess.run([sys.executable, "-I", os.path.join(HOST, script), source, os.path.join(build, header)], check=True)
        for command in "sysctl", "sw_vers", "footprint":
            with open(os.path.join(build, command), "w", encoding="utf-8", opener=lambda p, f: os.open(p, f, 0o755)) as f:
                f.write(MACOS)
        ENVIRONMENT["PATH"] = build + os.pathsep + ENVIRONMENT["PATH"]
        # the tests of the most sources first, which take the longest
        jobs = [(f"{n} {s}", compiled(t, s, build, n))
                for n, t in sorted(chosen.items(), key=lambda c: -len(c[1][0])) if isinstance(t, tuple)
                for s in SANITIZERS if s == "asan" or n in THREADED]
        jobs += [(n, [t]) for n, t in chosen.items() if isinstance(t, list)]
        with ThreadPoolExecutor(a.jobs) as pool:
            results = list(pool.map(lambda job: run(*job), jobs))
    print(", ".join(f"{results.count(r)} {r}" for r in ("ok", "skipped", "FAILED")))
    sys.exit("FAILED" in results)


if __name__ == "__main__":
    main()
