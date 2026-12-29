# Objective-C messages as C++, for the scripts here that write parts of the bridge into a header: a message becomes
# Send(receiver, "selector", arguments...)
import re
import sys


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
        before = re.search(r"(\w+|\S)\s*$", out) if text[i] == "[" else None
        if text[i] == "[" and not (before and re.fullmatch(r"\w+|\]", before[1]) and before[1] != "return"):
            end = closing(text, i)
            out += message(text[i + 1:end])
            i = end + 1
        else:
            out += text[i]
            i += 1
    return out
