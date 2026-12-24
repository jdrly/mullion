# Mullion for GW2 on Mac

`gw2-on-mac` is the branch of my Mullion fork that carries my work for Guild Wars 2 on Apple Silicon
(`jdrly/gw2-on-mac`): Direct3D 11 for the arm64 engine, athei's Mach9. It started at upstream's `main`,
`f75e0684`. My other branches (`swtor-on-mac`, `nw-on-mac`) get nothing from it, and `main` mirrors upstream.
AI agents write the changes. Nothing from it goes to upstream Mullion or DXMT, in any form.

My decisions are in [`adr/`](adr/README.md).

## What differs from upstream

- The build and its workflow, and the shader cache's version, both below.
- A swap chain on another process's window, as Steam's web helper makes one, gets no Metal view and presents through
  GDI. `winemac.drv` returns no data for such a window, and upstream reads through that `NULL`.
- A Direct3D 11 timestamp query reads its command buffer's GPU time, below.
- A Direct3D 11 device keeps its memory resident in one `MTLResidencySet`, below.
- Only `MULLION_*` variables and `mullion.conf` configure it. Upstream also reads the `DXMT_*` names and `dxmt.conf`.

There are no switches of my own ([ADR 0002](adr/0002-no-gw2-switches.md)).

## Direct3D 11 timestamps

A game that times its frames ends many timestamp and disjoint queries in each. Upstream ends the open render pass for
every timestamp, makes the whole queue wait around it and samples a counter, and a disjoint query can lead to a commit
of its own. Here neither ends a pass, commits or adds a barrier:

- A timestamp query is a mark in the chunk being recorded. One that ends before the chunk's first encoder reads when
  the GPU started the chunk's command buffer, a later one when the GPU finished it. The values never go backwards,
  also from one command buffer to the next.
- A disjoint query is ready with the next event, at the latest the one that ends its chunk, so never after the
  timestamps before it.
- Queries in a command list do the same when the list is executed.
- A chunk with timestamps and no encoder gets one small blit, since Metal may give an empty command buffer no GPU time.

So two timestamps in one chunk measure the whole command buffer or read the same value. A game's own GPU timers
see whole command buffers, not single passes; `MULLION_DIAG=profile` still times every pass. I deleted upstream's
option `d3d11.timestampQueries`: with it off, a query that ended never became ready.

## Direct3D 11 residency

Upstream names every buffer and texture a pass reaches through an argument buffer with `useResource`, once per encoder.
Here a device has one `MTLResidencySet`, attached to its queue, and no encoder names anything. It is the class
Direct3D 12 uses too (`src/mullion/mullion_residency.hpp`).

- A buffer or texture is in the set from its creation until its last reference goes, which the last chunk using it
  holds until the GPU has completed it. The Metal object lives on until the set's commit that takes it out.
- Changes are committed right before a command buffer is, and only when there are any.
- Fences and barriers between passes are what they were. Residency never ordered anything.
- Without a residency set, creating the device fails, as it does in Direct3D 12. Every macOS this build runs on has
  them.

Everything a device has made counts as in use, not only what a frame touches, so a game that fills the Mac's memory
relies on macOS to page.

## The build

`.github/workflows/gw2.yml` builds every pull request into `gw2-on-mac` and every push to it, unless the change
touches only `*.md` files and `docs/`. One Mac builds both trees of one commit against the Wine files of the
engine's `-dev` archive (`MACH9_VERSION` and `MACH9_SHA256` in the workflow, the same pin as `jdrly/dxmt`'s
`gw2-on-mac`):

| In the archive | What it is |
|---|---|
| `aarch64-windows/` | `d3d11.dll`, `dxgi.dll`, `d3d10core.dll` and `winemetal.dll` as ARM64X, for arm64 processes and, through ARM64EC, the game's x64 ones |
| `i386-windows/` | the same four for 32-bit processes |
| `aarch64-unix/winemetal.so` | the Metal bridge for both, arm64, signed ad hoc |
| `VERSION` | see below |
| `LICENSE`, `NOTICES` | the LGPL 2.1, then where the source is and the notices of DXMT, DXVK, LLVM and mingw-w64 |

The files of one archive belong together: the bridge's calls are numbered, so a DLL works only with the
`winemetal.so` of its own build. Direct3D 12, NVAPI and NGX are off (`-Denable_d3d12=false`,
`-Denable_nvapi=false`, `-Denable_nvngx=false`).

A run keeps its build for 7 days as the artifact `mullion-gw2-<commit>`. A push also publishes
`mullion-gw2-<commit>.tar.xz` and its `.sha256` on the pre-release `gw2-builds`, which keeps the 30 newest and is
never marked latest. A published archive is never replaced.

### VERSION

The first line is `git describe`. The others start with their name:

- `commit:` the full SHA.
- `switches:` every `MULLION_*` variable the archive's files read, sorted. `.github/gw2/switches.py` takes the names
  from the sources and keeps those the built files hold, so nobody maintains a list. Names made at run time
  (`MULLION_TRACE_<channel>`, `MULLION_ROUTER_<API>`) aren't in it. A name that upstream's `f75e0684` doesn't have
  fails the build.
- `engine:` the Mach9 version, its archive's SHA-256 and its Wine version.
- `AIRCONV_VERSION:` upstream's hand-raised number for the shader converter.
- `MULLION_CODEGEN_ID:` the converter's id, below.
- `toolchain:` and `built:` what built it, and the run.

## The shader cache

Mullion keeps converted shaders in `<user cache>/mullion/<exe>/shaders_<metal>.v<version>.db`. Upstream's version is
`AIRCONV_VERSION`, which somebody has to remember to raise. Here it is `ShaderCacheVersion()`
(`src/mullion/mullion_shader_cache.cpp`): `AIRCONV_VERSION` in the top 16 bits, and below it 48 bits of SHA-1 over
`MULLION_CODEGEN_ID` and the macOS version. A cache made with another converter, LLVM, Metal compiler or macOS
version isn't found, and the shaders are converted again.

`tools/codegen_id.py` computes `MULLION_CODEGEN_ID` on every build and writes it into `mullion_codegen.h`. I ported
it from `swtor-on-mac`. It is SHA-256 over:

- every file under `src/airconv` and `libs/DXBCParser`, and every file of the tree they include, each as its path, its
  length and its bytes. `src/winemetal/winemetal.h` is one, so a new bridge call starts a cold cache too;
- LLVM's version, from the LLVM that `native_llvm_path` names;
- the first line of `xcrun -sdk macosx metal --version`;
- `AIRCONV_VERSION`.

The driver logs one line when it opens the cache, at the log level `info`:
`shader cache: codegen <first 12 digits>, macOS <version>, version <version>`.

What it doesn't do:

- **It doesn't always delete the old file.** The bridge removes the stores of lower versions, and the 48 bits are in
  no order. A store of a lower `AIRCONV_VERSION`, or of upstream's naming, always goes. Of two stores with the same
  `AIRCONV_VERSION`, the one with the higher hash stays until `AIRCONV_VERSION` rises, unread. `swtor-on-mac`
  removes every other store, with a bridge call this branch doesn't have.
- **It knows the macOS version, not its build.** Two betas of one version share a cache. `swtor-on-mac` reads the
  build, also with a bridge call of its own.
- **Direct3D 12's pipeline archives are still named by `AIRCONV_VERSION`.** My build has no Direct3D 12.

## Building it yourself

`README.md` has upstream's instructions. One thing differs: every tree needs `-Dnative_llvm_path`, the i386 one too.
It links no LLVM, but its codegen id has LLVM's version in it. The workflow's Build step has the two `meson setup`
lines I use.

Checks that need no Mac:

```
python3 -I tools/codegen_id.py --self-test
python3 -I .github/gw2/switches.py --self-test
actionlint
```
