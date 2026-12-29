#!/usr/bin/env python3
# writes the functions of winemetal_unix.c that keep a Metal 4 command buffer's state, and Metal 3's decoder of draws,
# which only Apple's Objective-C compiler takes, as C++ into a header: `metal4_parts.py <winemetal_unix.c> <header>`.
# their text stays the bridge's: a message becomes Send(receiver, "selector", arguments...), a class a struct and a
# method its member function. what is left of the decoders' switches is the cases in KEPT, and a render pass goes
# without its descriptor's attachments
import re
import sys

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
    before = r"^static [^;{}()]*\n(?:API_AVAILABLE\(macos\(26\.0\)\) |CREATES\()?"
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


def closing(text, at):
    depth = 0
    for i in range(at, len(text)):
        depth += (text[i] in "([{") - (text[i] in ")]}")
        if not depth:
            return i
    sys.exit(f"no end of {text[at:at + 60]!r}")


def message(text):
    """what is inside a message's brackets, as a call"""
    # the receiver goes up to the first space outside of brackets; each label is a word with a colon right after it
    end = depth = 0
    for end, c in enumerate(text):
        depth += (c in "([{") - (c in ")]}")
        if c.isspace() and not depth:
            break
    receiver, rest = text[:end], text[end:]
    labels, depth = [], 0
    for i, c in enumerate(rest):
        depth += (c in "([{") - (c in ")]}")
        if c.isspace() and not depth and (label := re.match(r"\s(\w+:)", rest[i:])):
            labels.append((i, label[1], i + label.end()))
    selector = "".join(label for _, label, _ in labels) or rest.strip()
    arguments = [rest[start:(labels[n + 1][0] if n + 1 < len(labels) else len(rest))].strip()
                 for n, (_, _, start) in enumerate(labels)]
    # a class's own message: only alloc needs no object to answer it
    if re.fullmatch(r"(NS|MTL|Mullion)\w+", receiver):
        receiver = f"New<{receiver}>()"
        if selector == "alloc":
            return receiver
    return f"Send({', '.join([convert(receiver), chr(34) + selector + chr(34), *map(convert, arguments)])})"


def convert(text):
    out, i = "", 0
    while i < len(text):
        # a bracket after a name or another bracket is an index; after a cast or `return` it begins a message
        before = re.search(r"(\w+|\S)\s*$", out)
        if text[i] == "[" and not (before and re.fullmatch(r"\w+|\]", before[1]) and before[1] != "return"):
            end = closing(text, i)
            out += message(text[i + 1:end])
            i = end + 1
        else:
            out += text[i]
            i += 1
    return out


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
    *map(interface, ("MullionMetal4Buffer", "MullionMetal4Encoder", "MullionMetal4Parts")),
    function("metal4_clear_tables"),
    *(method("MullionMetal4Buffer", name) for name in ("fail", "closeCompute", "dealloc")),
    method("MullionMetal4Encoder", "dealloc"),
    method("MullionMetal4Parts", "dealloc"),
    *map(function, ("metal4_table", "metal4_buffer", "metal4_offset", "metal4_texture")),
    function("_MTL4CommandBuffer_new"),
    without_attachments(function("_MTL4CommandBuffer_encoder")),
    function("_MTL4CommandEncoder_endEncoding"),
    function("_MTL4CommandBuffer_commit"),
    one("kMetal4ErrorCheckMS", r"^enum \{ kMetal4ErrorCheckMS = [^\n]*\n"),
    function("_MTL4CommandBuffer_waitUntilCompleted"),
    function("_MTL4CommandBuffer_waitForGPU"),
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
text = re.sub(r"@synchronized\((\w+)\) \{", r"if (Synchronized lock(\1); true) {", text)
text = re.sub(r"if \(@available\(macOS 26\.0, \*\)\) \{", "if (true) {", text)
text = re.sub(r"(struct \w+ \*)(\w+) = obj;", r"\1\2 = (\1)obj;", text)
text = re.sub(r"(struct \w+ \*)(\w+) = (\w+->\w+\.ptr)", r"\1\2 = (\1)\3", text)
text = text.replace("calloc(", "(MTLGPUAddress *)calloc(").replace("@YES", "id(uint64_t(1))")
text = re.sub(r"\bdesc\.", "desc->", text)
text = re.sub(r"enum (\w+) type = next->type;", r"\1 type = \1(next->type);", text)
text = text.replace("next = next->next.ptr;", "next = (const struct wmtcmd_base *)next->next.ptr;")
text = text.replace("= {0};", "= {};")
text = re.sub(r"\bdispatch_(\w+)", r"Dispatch_\1", text)
with open(header, "w", encoding="utf-8") as f:
    # a block
    f.write(convert(text).replace("^(", "[=]("))
