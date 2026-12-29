#!/usr/bin/env python3
# writes each statement that logs a path, which only Apple's or a Windows compiler takes in its place, as a function
# into a header: `log_paths_parts.py <cache.c> <winemetal_unix.c> <mullion_capture.cpp> <mullion_diag.hpp>
# <d3d12_pipeline_graphics.cpp> <d3d12_command_queue.cpp> <header>`. their text stays the source's, but for the
# Objective-C that C++ doesn't know
import re
import sys

*sources, header = sys.argv[1:]
texts = []
for source in sources:
    with open(source, encoding="utf-8") as f:
        texts.append(f.read())
cache, bridge, capture, diag, graphics, queue = texts

# the function's name, its source, what its statement begins with and what it names
STATEMENTS = [
    ("LockFile", cache, 'NSLog(@"[CacheWriter] Failed to open file for locking', "Text lockPath"),
    ("EmptiedCache", cache, 'NSLog(@"[mullion] the Metal caches past', "Text folder, uint64_t limit, uint64_t bytes"),
    ("MetalCache", cache, 'NSLog(@"[mullion] Metal keeps its pipeline cache in', "Text metal_cache"),
    ("CaptureError", bridge, 'fprintf(stderr, "mullion: %s', "Text why"),
    ("TraceLog", bridge, "fprintf(stderr, \"mullion: trace log in", "Text directory"),
    ("FlightRecord", bridge, 'fprintf(stderr, "mullion: flight record of', "Text path, const Flight *params"),
    ("CaptureTrigger", capture, 'WARN("Mullion capture: a capture starts when', "std::string trigger_path"),
    ("CaptureFile", capture, 'WARN("A new capture of', "std::string fileUrl, Capture capture"),
    ("DiagRecord", diag, 'ERR("Mullion profile: a record could not be written', "std::string directory"),
    ("DumpedShader", graphics, 'DEBUG("Dumped shader', "std::string path"),
    ("Frame", queue, r'(?:ERR|Logger::info)\((?:str::format\()?"D3D12 frame (?:failed|written): ', "std::string path"),
]

with open(header, "w", encoding="utf-8") as f:
    for name, text, begins, names in STATEMENTS:
        pattern = begins if name == "Frame" else re.escape(begins)
        found = re.findall(r"^ *(" + pattern + r".*?\);)$", text, re.M | re.S)
        if len(found) != (4 if name == "Frame" else 1):
            sys.exit(f"{name}: {len(found)} in {sources[texts.index(text)]}")
        body = "\n  ".join(found)
        body = re.sub(r'(?<!%)@"', '"', body).replace("@(", "Text(").replace("MTLGetShaderCachePath()", "metal_cache")
        body = body.replace("[entry[2] unsignedLongLongValue]", "bytes")
        body = body.replace(".stringByDeletingLastPathComponent", ".stringByDeletingLastPathComponent()")
        f.write(f"static void\n{name}({names}) {{\n  {body}\n}}\n")
