# GW2 gets its own Mullion branch, one workflow, and a shader cache keyed on the converter

Decided 2026-12-24. Status: accepted. Source: #573.

GW2 on Mac runs Direct3D 11 through my DXMT fork. To find out whether Mullion does better on the same engine, I need
Mullion builds that drop into Mach9 the way my DXMT builds do, and I need them without touching what SWTOR and New
World already ship from this repository.

## Decision

**The branch.** `gw2-on-mac` starts at upstream's `main`, `f75e0684`, not at `swtor-on-mac`. That branch carries
Direct3D 12 work GW2 has no use for. What GW2 needs from it is ported piece by piece.

**Nothing goes upstream.** No pull request, issue, comment or finding goes to `dttdrv/mullion` or `3Shain/dxmt`. AI
agents write this branch, and each commit says so.

**The upstream workflows are deleted here.** `ci.yml` runs on every pull request, on up to five Macs, and
`game-reports.yml` writes upstream's wiki. On this branch neither can ever start. The scripts they used stay, unused,
so a merge from upstream conflicts in two files and not in ten.

**One workflow, one Mac.** `gw2.yml` lints on Linux and then builds the ARM64X and the i386 tree one after the other
on one Mac. They ship as a pair, so one job builds, checks and stages them together. A change to
documents only stops after the lint. The skip is a condition on the job, not a path filter on the workflow, so a
required check still reports.

**Only a run I start by hand builds** (added 2026-12-26, #687). Until then every pull request and push paid for a Mac.
Now they get the lint and the host tests, on GitHub's free Linux runners, and the build waits for
`gh workflow run gw2.yml --repo jdrly/mullion --ref gw2-on-mac`. With `-f publish=true` the archive goes to `gw2-builds`. I start it for a
build I release or pin. Day to day I build on my M5 Max, and those builds are never published.

**A pinned build is never pruned** (added 2026-12-26, #687). `gw2-builds` keeps the 30 newest archives, and those of the
commits in `.github/gw2/protected-pins.txt` whatever their age, because the app downloads the commit its
`prebuilt.lock` names.

**Fixes cross between my branches by cherry-pick** (added 2026-12-26, #687). `gw2-on-mac`, `swtor-arm64` and `nw-on-mac`
each have one game's driver and aren't merged into each other. A pull request that touches the code they share records
in [`PORT-LEDGER.md`](../PORT-LEDGER.md) whether each sibling has the change, doesn't need it, or is owed it.

**The build runs on NoMac** (added 2026-12-25, #668, in place of #634). It runs on `nomac`, a clean Mac for each job,
with the pinned Xcode 27.2, because my fork's jobs waited too long for GitHub's `xcode-27` and `macos-26`. The build
runs none of the engine's macOS 27 binaries, so NoMac's macOS 26 is enough. Paths given to `actions/cache` are
relative to the checkout, since its key covers the path and the runner's own directories differ.

**The host tests run on Linux** (added 2026-12-25, #646). The Mac's job builds no tests, so a job on Linux builds and
runs the tests of `tests/host` that need no Mac, with g++, ASan, UBSan and TSan. If they fail, nothing is built. The
tests of the converter still run nowhere in CI, since they link its LLVM 15.

**The engine's own files.** Both trees link against Mach9 v0.8.1's `-dev` archive, at the URL and SHA-256 my DXMT
fork uses, with the same llvm-mingw. When the engine moves, both forks move their pins.

**A pull request's old run is cancelled, a run I start never.** Those don't share a concurrency group. GitHub keeps only
one waiting run per group and cancels it when the next arrives, even with `cancel-in-progress: false`, and a cancelled
run is a build I asked for and didn't get. So two runs can publish at the same time, and the upload step expects that.

**What is published compiles from nothing.** A run without `publish` reads the newest ccache of its own toolchain, and
saves one when there is none. A run with it reads none, because a hit doesn't prove the object is what a fresh compile
would make (`jdrly/dxmt`'s ADR 0016). LLVM is cached for both, under a key that names its version, target and build.

**The shader cache is keyed on the converter.** `AIRCONV_VERSION` is raised by hand, and a change that forgets it
serves stale shaders. I took `tools/codegen_id.py` from `swtor-on-mac`: the build hashes the converter's sources, LLVM's
version and the Metal compiler's, and the store's version holds that hash and the macOS version.
`AIRCONV_VERSION` sits above the hash, because the bridge deletes the stores of lower versions. With a bare
hash a raised `AIRCONV_VERSION` would leave the old store behind half the time. `swtor-on-mac` can use one because its
bridge deletes every other store.

## Consequences

- Any byte of the converter's inputs, a comment too, makes every player convert every shader once more. A cold cache
  is the price of never having a stale one.
- A store with the same `AIRCONV_VERSION` and a higher hash stays on disk, unread, until `AIRCONV_VERSION` rises.
  Removing it needs a bridge call like `swtor-on-mac`'s `WMTCachePrepare`.
- Two builds of one macOS version share a cache, since the bridge gives the version and not the build.
- The i386 tree needs `native_llvm_path`, although it links no LLVM.
- The first run on `gw2-on-mac` after a toolchain change builds LLVM again, because GitHub keeps other branches' caches
  from it.
- Two runs of the same sources have the same codegen id, since the same Xcode builds both.
- A pull request can merge without ever having compiled for macOS or Windows. The next build finds it, on my Mac or in
  the workflow. The switch check of ADR 0002 reads built files, so it too waits for that run, and review has to look
  for a new switch before.
- The runner has no game and no engine to run. CI says the files are whole and linked against the engine's, not that
  the game starts with them.

## Rejected

- **Branching from `swtor-on-mac`.** Its bridge and Direct3D 12 changes would come along, and every later comparison
  with DXMT would measure them too.
- **`swtor-on-mac`'s whole cache wiring.** Its cleanup and its `cacheOpen` log line need its bridge calls and its
  session header. Two other changes are editing the bridge right now (#574, #575).
- **A job per architecture.** It would take two Macs, two checkouts and a third job to put the pair together.
- **Path filters on the workflow.** A skipped workflow reports no check, and a pull request that requires one waits
  forever.
