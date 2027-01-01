#!/usr/bin/env python3
# writes the functions of winemetal_unix.c that keep a Metal 4 command buffer's state, and Metal 3's decoder of draws,
# which only Apple's Objective-C compiler takes, as C++ into a header: `metal4_parts.py <winemetal_unix.c> <header>`.
# their text stays the bridge's: a message becomes Send(receiver, "selector", arguments...), a class a struct and a
# method its member function. what is left of the decoders' switches is the cases in KEPT, and a render pass goes
# without its descriptor's attachments
import re
import sys
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from objc_parts import convert

source, header = sys.argv[1:]
with open(source, encoding="utf-8") as f:
    bridge = f.read()

KEPT = {
    "_MTLRenderCommandEncoder_encodeCommands": ["Nop", "SetPSO", "Draw"],
    "metal4_render": ["Nop", "SetPSO", "Draw"],
    "metal4_compute": ["SetPSO", "SetBuffer", "SetBufferOffset", "SetTexture", "SetVisibleFunctionTable", "Dispatch",
                       "DispatchThreads", "UpdateFence"],
}


def one(name, pattern):
    found = re.findall(pattern, bridge, re.M | re.S)
    if len(found) != 1:
        sys.exit(f"{name}: {len(found)} in {source}, not one")
    return found[0]


def function(name):
    before = r"^static (?:inline )?[^;{}()]*\n(?:API_AVAILABLE\(macos\(26\.0\)\) |CREATES\()?"
    return one(name, before + name + r"\)?\([^;{}]*\{\n.*?^\}\n")


def cut(name):
    text = function(name)
    prefix = "WMTComputeCommand" if name == "metal4_compute" else "WMTRenderCommand"
    labels = r"^    case (\w+):(?:\n    case \w+:)*(?: \{\n.*?^    \}\n|\n.*?^      break;\n)"
    cases = re.findall(labels, text, re.M | re.S)
    missing = {prefix + k for k in KEPT[name]} - set(cases)
    if missing:
        sys.exit(f"{name}: no case for {missing}")
    return re.sub(labels, lambda m: m[0] if m[1].removeprefix(prefix) in KEPT[name] else "", text, flags=re.M | re.S)


def without_attachments(text):
    text, passes = re.subn(r"^      const struct WMTRenderPassInfo \*info = [^\n]*\n"
                           r"(      MTL4RenderPassDescriptor \*[^\n]*\n).*?(?=^      state->encoder = )", r"\1",
                           text, flags=re.M | re.S)
    if passes != 1:
        sys.exit(f"{passes} render passes in {source}, not one")
    return text


def interface(name):
    text = one(name, r"^API_AVAILABLE\(macos\(26\.0\)\) (@interface " + name + r" : NSObject \{\n.*?^@end\n)")
    text = re.sub(r"^@interface (\w+) : NSObject \{\n@public\n", r"struct \1 : Object {\n", text)
    text = re.sub(r"^\}\n", "", text, count=1, flags=re.M)
    text = re.sub(r"^- \(void\)(\w+);", r"  void \1();", text, flags=re.M)
    text = re.sub(r"^- \(void\)(\w+):\(([^)]*)\)(\w+);", r"  void \1(\2\3);", text, flags=re.M)
    return text.replace("@end", "  void dealloc();\n};")


def method(owner, name):
    text = one(f"{owner} {name}", rf"^@implementation {owner}\n(?:(?!^@end).)*?(^- \(void\){name}\b.*?^\}}\n)")
    text = re.sub(r"^- \(void\)(\w+):\(([^)]*)\)(\w+) \{", rf"void\n{owner}::\1(\2\3) {{", text)
    text = re.sub(r"^- \(void\)(\w+) \{", rf"void\n{owner}::\1() {{", text)
    return re.sub(r"\bself\b", "this", text.replace("  [super dealloc];\n", ""))


parts = [
    one("Metal4VertexBinding", r"^enum \{\n  Metal4VertexBinding,.*?^\};\n"),
    function("metal4_ptr_set_clear_release"),
    function("metal4_ptr_set_destroy_release"),
    *map(interface, ("MullionMetal4Buffer", "MullionMetal4Encoder", "MullionMetal4Parts")),
    one("kMetal4PartsAdvanceCount", r"^enum \{ kMetal4PartsAdvanceCount = [^\n]*\n"),
    interface("MullionMetal4PartsPool"),
    function("metal4_release_parts"),
    method("MullionMetal4PartsPool", "dealloc"),
    function("metal4_parts_pool"),
    function("metal4_remove_allocations"),
    function("metal4_clear_tables"),
    *(method("MullionMetal4Buffer", name) for name in ("fail", "closeCompute", "dealloc")),
    method("MullionMetal4Encoder", "dealloc"),
    method("MullionMetal4Parts", "dealloc"),
    one("Metal4ResidentTexture", r"^enum \{\n  Metal4ResidentTexture = .*?^\};\n"),
    *map(function, ("metal4_resident_flags", "metal4_application_flags", "metal4_table", "metal4_buffer",
                    "metal4_offset", "metal4_texture", "metal4_hazard_emit", "metal4_hazard_flush")),
    function("_MTL4CommandBuffer_new"),
    without_attachments(function("_MTL4CommandBuffer_encoder")),
    function("_MTL4CommandEncoder_endEncoding"),
    function("_MTL4CommandBuffer_commit"),
    one("kMetal4ErrorCheckMS", r"^enum \{ kMetal4ErrorCheckMS = [^\n]*\n"),
    function("_MTL4CommandBuffer_waitUntilCompleted"),
    function("_MTL4CommandBuffer_waitForGPU"),
    function("_MTL4CommandBuffer_present"),
    cut("metal4_render"),
    cut("metal4_compute"),
    cut("_MTLRenderCommandEncoder_encodeCommands"),
]
text = "\n".join(parts)
# comments first: an apostrophe or a bracket in one is no code
text = re.sub(r"[ \t]*//[^\n]*", "", text)
text = text.replace("API_AVAILABLE(macos(26.0)) ", "")
text = re.sub(r"\bCREATES\((\w+)\)", r"\1", text)
text = re.sub(r"\^\(id<(\w+)> ", r"^(\1 ", text)
text = re.sub(r"\bid<\w+>", "id", text)
text = re.sub(r"@selector\((\w+)\)", r'"\1"', text)
text = re.sub(r"@synchronized\((\w+)\) \{", r"if (Synchronized lock(\1); true) {", text)
text = re.sub(r"if \(@available\(macOS 26\.0, \*\)\) \{", "if (true) {", text)
text = re.sub(r"(struct \w+ \*)(\w+) = obj;", r"\1\2 = (\1)obj;", text)
text = re.sub(r"(struct \w+ \*)(\w+) = (\w+->\w+\.ptr)", r"\1\2 = (\1)\3", text)
text = text.replace("calloc(", "(MTLGPUAddress *)calloc(").replace("realloc(", "(id *)realloc(")
text = text.replace("@YES", "id(uint64_t(1))")
text = re.sub(r"\bdesc\.", "desc->", text)
text = re.sub(r"enum (\w+) type = next->type;", r"\1 type = \1(next->type);", text)
text = text.replace("next = next->next.ptr;", "next = (const struct wmtcmd_base *)next->next.ptr;")
text = text.replace("= {0};", "= {};")
text = re.sub(r"\bdispatch_(\w+)", r"Dispatch_\1", text)
with open(header, "w", encoding="utf-8") as f:
    # a block
    f.write(convert(text).replace("^(", "[=]("))
