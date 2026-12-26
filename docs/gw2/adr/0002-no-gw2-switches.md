# No switches of my own, and no second path beside Mullion's

Decided 2026-12-24. Status: accepted. Source: #594.

My first work for GW2 on this branch put most changes behind a `MULLION_*` variable of their own: 32 by its last
build, beside upstream's. Each kept the old path alive next to the new one, and nobody can test the combinations. I
reset the branch to ADR 0001's state and start again under two rules.

## Decision

**No switches of my own.** The built files read no `MULLION_*` variable that upstream's `f75e0684` doesn't have.
`.github/gw2/switches.py` enforces it: it takes the allowed names from that commit's sources and fails the build on
any other. `Lint` runs the same check on every pull request, on the names in `src/`. There is no list
a change could add a name to.

**Out with the old, in with the new.** A change replaces the path it improves and deletes it. It is written in
Mullion's own classes, not as a wrapper from my DXMT fork and not as a second path beside the first. If a change isn't
good enough to be the only path, it doesn't go in.

**DXMT's names go first.** Mullion still read every variable under its old `DXMT_` name, and `dxmt.conf` when there
was no `mullion.conf`. All of these reads are deleted, with `DXMT_TEMP_O2`, which had no Mullion name. A prefix set up
for my DXMT fork can no longer change what Mullion does, and the launcher doesn't have to clear anything.

## Consequences

- To compare a change with what was there before, I run two builds. `gw2-builds` keeps the 30 newest and the ones I pin.
- To undo a change, I revert it.
- Upstream's switches stay, and I may use them to investigate.
- A merge from upstream that brings new switches fails `Lint` and the build until `UPSTREAM` in `switches.py`
  names the merged commit. Such a merge can also bring `DXMT_` reads back, and no check looks for them.
- The check reads whole names. It doesn't see a name put together at run time, as upstream does for
  `MULLION_TRACE_<channel>`. Review has to. `Lint` also covers what I don't build, such as Direct3D 12.

## Rejected

- **A list of allowed names in the repository.** The change that adds a switch would add its name too.
- **Switches for the time of testing.** That is how the 32 came about.
- **Clearing `DXMT_*` in the launcher.** It would work until something else starts the game.
