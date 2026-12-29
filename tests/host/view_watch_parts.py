#!/usr/bin/env python3
# writes what watches a view winemac.drv made, which only Apple's Objective-C compiler takes, as C++ into a header:
# `view_watch_parts.py <winemetal_unix.c> <header>`. the text stays the bridge's (objc_parts.py). a block is a lambda,
# and a pointer to an object a Strong one, which the lambda retains as a block does; __unsafe_unretained leaves it bare.
# the branches for a host of the bridge's own are left out
import re
import sys
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from objc_parts import convert

source, header = sys.argv[1:]
with open(source, encoding="utf-8") as f:
    bridge = f.read()


def one(name, pattern, text=bridge):
    found = re.findall(pattern, text, re.M | re.S)
    if len(found) != 1:
        sys.exit(f"{name}: {len(found)} in {source}, not one")
    return found[0]


fields = one("MullionViewWatch", r"^@interface MullionViewWatch : NSObject \{\n@public\n(.*?)^\}\n@end\n")
methods = one("its methods", r"^@implementation MullionViewWatch\n(.*?)^@end\n")
release = one("_ReleaseMetalView", r"^static NTSTATUS\n_ReleaseMetalView\([^)]*\) \{\n.*?^\}\n")
host = one("the host's branch", r"^  if \(\[\(id\)params->handle isKindOfClass:.*?^  \} else (?=if \()", release)
owner = one("MullionOcclusionOwner", r"^static id\nMullionOcclusionOwner\([^{}]*\) \{\n.*?^\}\n")
owned = one("the host's branch", r"^  if \(\[view isKindOfClass:.*?^  \}\n", owner)

methods = re.sub(r"^- \(instancetype\)init \{\n.*?^  return self;\n\}\n",
                 lambda m: "MullionViewWatch() {\n" + one("init", r"^  if \(\(self = \[super init\]\)\)\n(.*?;\n)", m[0]) +
                 "}\n", methods, flags=re.M | re.S)
methods = re.sub(r"^- \(void\)(\w+) \{", r"void \1() {", methods, flags=re.M)
methods = methods.replace("  [super dealloc];\n", "").replace("[self stop]", "stop()")

text = "\n".join([
    "struct MullionViewWatch : Object {\n" + fields + methods + "};\n",
    one("MullionWatchView", r"^static void\nMullionWatchView\(NSView \*view\) \{\n.*?^\}\n"),
    owner.replace(owned, ""),
    *(one(name, rf"^static NTSTATUS\n{name}\([^)]*\) \{{\n.*?^\}}\n")
      for name in ("_MetalView_isOccluded", "_MetalView_waitUntilVisible")),
    release.replace(host, "  "),
])
# comments first: an apostrophe or a bracket in one is no code
text = re.sub(r"[ \t]*//[^\n]*", "", text)
text = re.sub(r"\b__unsafe_unretained (\w+) \*", r"\1 *_Nonnull ", text)
text = re.sub(r"\b(NSView|NSWindow|MullionViewWatch) \*(?!_Nonnull)", r"Strong<\1> ", text)
text = text.replace("*_Nonnull ", "*")
text = re.sub(r"@synchronized\(((?:\(id\))?[\w>-]+)\) \{", r"if (Synchronized lock(\1); true) {", text)
text = re.sub(r"\b(\w*view)\.window\b", r"WindowOf(\1)", text)
text = text.replace("window.occlusionState", "OcclusionStateOf(window)")
text = re.sub(r"(struct \w+ \*)(\w+) = obj;", r"\1\2 = (\1)obj;", text)
text = re.sub(r"\bdlsym\(", "Dlsym(", text)
text = re.sub(r"\^(?=\{)", "[=]() ", convert(text))
with open(header, "w", encoding="utf-8") as f:
    f.write(text.replace("^(", "[=]("))
