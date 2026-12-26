#!/usr/bin/env python3
# writes the functions of d3d11_context_impl.cpp that choose where a copy goes, which only a Windows compiler takes
# whole, as they are into a header: `d3d11_parts.py <d3d11_context_impl.cpp> <header>`
import re
import sys

source, header = sys.argv[1:]
with open(source, encoding="utf-8") as f:
    context = f.read()


def one(name, pattern):
    found = re.findall(pattern, context, re.M | re.S)
    if len(found) != 1:
        sys.exit(f"{name}: {len(found)} in {source}, not one")
    return found[0]


def member(name):
    # its return type, down to the brace that closes it at a member's indentation
    return one(name, r"^  (?:static )?[\w:<>*& ,]+\n  " + name + r"\((?:(?!^  \}).)*?^  \}\n")


parts = [
    one("Prelude", r"^  using Prelude =.*?pass_prelude_;\n"),
    "  uint64_t pass_seq_ = 0;\n",
    *map(member, ("IsInPass", "RaiseToPass", "UsedInPass", "WrittenInPass", "HoistedUpdate", "HoistedCopy")),
    one("RenamedCopy", r"^  struct RenamedCopy \{.*?^  \};\n"),
    member("RenamesCopies"),
    member("RenamedCopyDestination"),
]
with open(header, "w", encoding="utf-8") as f:
    f.write("\n".join(parts))
