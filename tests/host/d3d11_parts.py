#!/usr/bin/env python3
# writes parts of Direct3D 11's sources, which only a Windows compiler takes whole, as they are into a header, each
# where its macro is defined: `d3d11_parts.py <src/d3d11> <header>`
import re
import sys

source, header = sys.argv[1:]


def read(name):
    with open(f"{source}/{name}", encoding="utf-8") as f:
        return f.read()


def one(name, pattern, text):
    found = re.findall(pattern, text, re.M | re.S)
    if len(found) != 1:
        sys.exit(f"{name}: {len(found)} of {pattern}, not one")
    return found[0]


def member(text, name):
    # its template and return type, down to the brace that closes it at a member's indentation
    start = r"^(?:  template <[^\n]*>\n)?  (?:static )?[\w:<>*& ,]+\n  " + name + r"\("
    return one(name, start + r"(?:(?!^  \}).)*?^  \}\n", text)


def region(text, first, last):
    return one(first, "^" + re.escape(first) + ".*?" + re.escape(last) + "\n", text)


context = read("d3d11_context_impl.cpp")
states = read("d3d11_state_object.cpp")
parts = {
    "PASS_ACCESS": [
        region(context, "  struct FragmentAccess {", "  static constexpr size_t kFragmentAccessLinear = 32;"),
        region(context, "  struct RecentFragmentAccess {", "fragment_recent_{};"),
        region(context, "  using Prelude =", "pass_prelude_;"),
        "  uint64_t pass_seq_ = 0;\n",
    ]
    + [
        member(context, name)
        for name in (
            "FindFragmentAccess", "ClearFragmentAccess", "PassesOf", "IsInPass", "RaiseToPass", "UsedInPass",
            "WrittenInPass", "HoistedUpdate", "HoistedCopy", "AddPrelude", "RecentSlot", "EachStageResource",
            "PreRasterAfterFragment", "RecordStageAccess",
        )
    ],
    "RENAMED_COPIES": [
        region(context, "  struct RenamedCopy {", "  };"),
        member(context, "RenamesCopies"),
        member(context, "RenamedCopyDestination"),
    ],
    "TEXTURE_UPLOADS": [
        region(context, "  enum class CommandBufferState {", "  };"),
        region(context, "  struct TextureUploads {", "snapshot_bytes_ = 0;"),
    ]
    + [
        member(context, name)
        for name in (
            "CopyRowsToTexture", "SnapshotUpdate", "DirtyBindingsOf", "InvalidateCurrentPass", "SwitchToBlitEncoder",
        )
    ],
    "CARRY_UPLOADS": [region(context, "    // only a draw directly after the boundary upload", "std::move(carry);")],
    "PRIVATE_SAMPLED": [region(read("d3d11_texture_device.cpp"), "    texture->private_sampled =", ";")],
    "SOURCE_RENDERED": [one("source_rendered", r"\.source_rendered = ([^\n]*),\n", context)],
    "ORDINARY_PIPELINE": [
        member(context, name)
        for name in ("UnneededSamplerEmulations", "BoundSamplerFacts", "FinalizeCurrentRenderPipeline")
    ],
    "BLEND_STATE": [member(states, "PipelineHash"), member(states, "PipelineEqual")],
    "BLEND_STATE_WORDS": [region(states, "    for (unsigned i = 0; i < 8; i++) {\n      auto &t = desc_",
                                 "!!desc_.AlphaToCoverageEnable) << 1;")],
    "BLEND_STATE_NORMALIZED": [region(states, "  D3D11_BLEND_DESC1 desc_normalized", "\n  }")],
    "SHADER": [region(read("d3d11_shader.cpp"), "Shader::Shader(ShaderReflection &&info)", "\n}")],
    "COMPUTE_PIPELINE": [
        one("compute", r"^class MTLCompiledComputePipelineImpl\n(?:(?!^\};).)*?(^  ThreadpoolWork \*RunThreadpoolWork"
            r"\(\) \{\n.*?^  \}\n)", read("d3d11_pipeline.cpp")),
    ],
}
with open(header, "w", encoding="utf-8") as f:
    for name, texts in parts.items():
        f.write(f"#ifdef PART_{name}\n" + "\n".join(texts).rstrip("\n") + "\n#endif\n")
