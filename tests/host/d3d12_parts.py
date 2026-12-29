#!/usr/bin/env python3
# writes what Direct3D 12's queue does with work it never runs, how a pipeline's compile is queued, who makes and reads
# a texture's cast twin, and how a new depth texture gets its zeros, which only a Windows compiler takes whole, as they
# are into a header, in sections a test includes one at a time (#define PART_...):
# `d3d12_parts.py <d3d12_command_queue.cpp> <d3d12_device.hpp> <d3d12_device.cpp> <d3d12_pipeline_graphics.cpp>
# <d3d12_texture.cpp> <d3d12_command_list.cpp> <header>`
import re
import sys

*sources, header = sys.argv[1:]
texts = []
for source in sources:
    with open(source, encoding="utf-8") as f:
        texts.append(f.read())
queue, device_hpp, device, graphics, texture, command_list = texts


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
    # the pipeline archive: how a pipeline is looked up in it, its members, what ends it, and all from its files' names
    # to its thread
    "ARCHIVE_LOOKUP": [
        one(device_hpp, "Archived", r"^  template <typename Info, typename Make>\n  auto\n  Archived\(.*?^  \}\n"),
        one(device_hpp, "DiskLookup", r"^  struct DiskLookup \{.*?^  \};\n"),
    ],
    "ARCHIVE_MEMBERS": [
        one(device, "archive_opened_", r"^  std::once_flag archive_opened_;\n.*?^  mullion::thread archive_writer_;\n"),
        one(device_hpp, "archives_read_", r"^  size_t archives_read_ = 0;\n.*?^  bool archive_kept_ = false;\n"),
    ],
    "ARCHIVE_END": [one(device, "archive_writer_", r"^    if \(archive_opener_\)\n.*?^    if \(archive_writer_\..*?^    \}\n")],
    "ARCHIVE": [
        one(device, "ShardPath", r"^  std::string\n  ShardPath\(.*?(?=^  WMT::Reference<WMT::DepthStencilState>\n)")
        .replace(" override", ""),
    ],
    # a graphics pipeline's: what it keeps of a Metal pipeline, how it makes one, and Initialize's branch of a pipeline
    # of a vertex and a pixel shader, once their functions are there
    "DESCRIPTOR": [
        one(graphics, "PipelineDescriptor", r"^  struct PipelineDescriptor \{.*?^  \};\n[^\n]* pipeline_descriptors_;\n"),
    ],
    "CREATE_PIPELINE": [
        one(graphics, "CreatePipeline", r"^  template <typename Info>\n  [^\n]*\n  CreatePipeline\(.*?^  \}\n"),
    ],
    "PLAIN_PIPELINE": [
        one(graphics, "vertex_function", r"^      if \(!vs_func\)\n        return [^\n]*\n"
                                         r"(      info\.vertex_function = .*?)^    \} else \{\n"),
    ],
    # the zeros of a new committed depth or stencil texture
    "ZERO_DEPTH_STENCIL": [
        one(texture, "ZeroDepthStencil", r"^static bool\nZeroDepthStencil\(.*?^\}\n"),
    ],
    # a view's cast twin, and where a command list asks for it: as a render pass starts, and before and after a copy
    "RESOLVE_CAST_TWIN": [
        one(texture, "ResolveCastTwin", r"^  HRESULT\n  ResolveCastTwin\(.*?^  \}\n"),
    ],
    "PASS_CAST_TWINS": [
        one(command_list, "targets_", r"^      FoldClears\(render\);\n[^\n]*\n(      for .*?^      \}\n)"),
    ],
    "COPY_SYNC": [one(command_list, "CopySync", r"^  struct CopySync \{.*?^  \};\n")],
}
with open(header, "w", encoding="utf-8") as f:
    for name, parts in sections.items():
        f.write(f"#ifdef PART_{name}\n#undef PART_{name}\n" + "\n".join(parts) + "#endif\n")
