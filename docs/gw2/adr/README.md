# My decisions for gw2-on-mac

Each file records one decision of mine about this branch: what I decided, why, what follows from it and what I
rejected. Issue numbers are in `jdrly/gw2-on-mac` unless a line names another repository. A new decision takes the
next free number.

| ADR | Decided | Decision |
|---|---|---|
| [0001](0001-gw2-mullion-branch-and-ci.md) | 2026-12-24 | The branch starts at upstream's `main`, has one workflow of its own that builds on one Mac against Mach9's files, only when I start it, and keys the shader cache on the converter's codegen id. Pinned builds are never pruned, and fixes cross to my other branches by cherry-pick. Nothing goes upstream. |
| [0002](0002-no-gw2-switches.md) | 2026-12-24 | No `MULLION_*` switches beyond upstream's `f75e0684`, which CI enforces. A change replaces the old path inside Mullion's own classes, and the `DXMT_*` and `dxmt.conf` fallbacks are deleted. |
| [0003](0003-uniform-constant-rows.md) | 2027-01-02 | A constant row that a Direct3D 11 shader names is clamped to the bound rows, loaded, and replaced with 0 past them, so that Apple's compiler loads it once for a draw. At most 60 rows in one function, because more spill. Computed rows and Direct3D 12 keep the address of a row of zeros. |
| [0004](0004-constant-ring-and-argument-tables.md) | 2027-01-02 | On Direct3D 11's immediate context an update of a whole constant buffer goes to a ring of shared memory, and to the buffer's own memory only when something else needs it or the updates stop. An argument table is filled from a list of what its shader reads, and setting a slot records nothing. |
