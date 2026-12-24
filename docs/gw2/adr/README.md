# My decisions for gw2-on-mac

Each file records one decision of mine about this branch: what I decided, why, what follows from it and what I
rejected. Issue numbers are in `jdrly/gw2-on-mac` unless a line names another repository. A new decision takes the
next free number.

| ADR | Decided | Decision |
|---|---|---|
| [0001](0001-gw2-mullion-branch-and-ci.md) | 2026-12-24 | The branch starts at upstream's `main`, has one workflow of its own that builds on one Mac against Mach9's files, and keys the shader cache on the converter's codegen id. Nothing goes upstream. |
