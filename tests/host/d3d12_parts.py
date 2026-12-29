#!/usr/bin/env python3
# writes what Direct3D 12's queue does with work it never runs, which only a Windows compiler takes whole, as it is into
# a header, in sections a test includes one at a time (#define PART_...):
# `d3d12_parts.py <d3d12_command_queue.cpp> <d3d12_device.hpp> <d3d12_device.cpp> <header>`
import re
import sys

*sources, header = sys.argv[1:]
texts = []
for source in sources:
    with open(source, encoding="utf-8") as f:
        texts.append(f.read())
queue, device_hpp, device = texts


def one(text, name, pattern):
    found = re.findall(pattern, text, re.M | re.S)
    if len(found) != 1:
        sys.exit(f"{name}: {len(found)} in {sources[texts.index(text)]}, not one")
    return found[0]


def member(name, returns="void"):
    # from its return type down to the brace that closes it at a member's indentation
    return one(queue, name, r"^  " + returns + r"\n  " + name + r"\((?:(?!^  \}).)*?^  \};?\n")


# the profile writes what the GPU did, and has no part in what is kept or given back
completes = re.sub(r"^      auto completed = [^\n]*\n|^      if \(profile_\) \{\n.*?^      \}\n", "",
                   member("CommandBufferWaitingThread"), flags=re.M | re.S)
sections = {
    "PENDING": [one(device_hpp, "PendingAllocator", r"^class PendingAllocator \{.*?^\};\n")],
    "QUEUE": [
        one(queue, "Gate", r"^  struct Gate \{.*?^  \};\n"),
        one(queue, "InflightCommandBuffer", r"^  struct InflightCommandBuffer \{.*?^  \};\n"),
        "  template <typename Work>\n" + member("Hold", "bool"),
        member("CommitHeld"),
        member("SettleFeedback"),
        completes,
        member("ExecuteCommandLists", "void STDMETHODCALLTYPE").replace("override", ""),
        one(queue, "~MTLD3D12CommandQueueImpl", r"^  ~MTLD3D12CommandQueueImpl\(\) \{.*?^  \}\n"),
    ],
    # in Commit
    "KEEPS": [one(queue, "Keeps", r"^    struct Keeps \{.*?^    \} keeps\{[^\n]*\n")],
    # the end of the device's Initialize
    "NULL_SCENE": [
        one(device, "null_scene_", r"^    RegisterResidency\(null_buffer_\);\n(.*?^    return S_OK;\n)  \};\n"),
    ],
}
with open(header, "w", encoding="utf-8") as f:
    for name, parts in sections.items():
        f.write(f"#ifdef PART_{name}\n#undef PART_{name}\n" + "\n".join(parts) + "#endif\n")
