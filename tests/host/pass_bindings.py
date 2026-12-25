#!/usr/bin/env python3
# writes the context's PassBindings (d3d11_context_impl.cpp, which only a Windows compiler takes whole) as a header for
# pass_bindings.cpp: `pass_bindings.py <d3d11_context_impl.cpp> <header>`
import re
import sys

source, header = sys.argv[1:]
with open(source, encoding="utf-8") as f:
    found = re.findall(r"^class PassBindings \{\n.*?^\};\n", f.read(), re.M | re.S)
if len(found) != 1:
    sys.exit(f"{source}: {len(found)} definitions of class PassBindings, not one")
with open(header, "w", encoding="utf-8") as f:
    f.write("#pragma once\n#include <cstdint>\n\nnamespace mullion {\n" + found[0] + "}\n")
