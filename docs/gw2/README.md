# Mullion for GW2 on Mac

`gw2-on-mac` is the branch of my Mullion fork that carries my work for Guild Wars 2 on Apple Silicon
(`jdrly/gw2-on-mac`): Direct3D 11 for the arm64 engine, athei's Mach9. It started at upstream's `main`,
`f75e0684`. My other branches (`swtor-on-mac`, `nw-on-mac`) get nothing from it, and `main` mirrors upstream.
AI agents write the changes. Nothing from it goes to upstream Mullion or DXMT, in any form.

My decisions are in [`adr/`](adr/README.md).

## The build

`.github/workflows/gw2.yml` builds every pull request into `gw2-on-mac` and every push to it, unless the change
touches only `*.md` files and `docs/`. The unit tests in `tests/gw2/` run on Linux for every change, and a push
whose tests fail publishes nothing. A new `.cpp` file there is run without being listed anywhere. One Mac builds both trees of one commit against the Wine files of the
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
  (`MULLION_TRACE_<channel>`, `MULLION_ROUTER_<API>`) aren't in it.
- `engine:` the Mach9 version, its archive's SHA-256 and its Wine version.
- `AIRCONV_VERSION:` upstream's hand-raised number for the shader converter.
- `MULLION_CODEGEN_ID:` the converter's id, below.
- `toolchain:` and `built:` what built it, and the run.

## The switches

What I add to Direct3D 11 for GW2 sits behind environment variables, and all of it is off by default. `1` turns a
switch on and any other value leaves it off, except where the table says otherwise. I set them before the game starts:
a change while it runs does nothing for most of them.

| Switch | Values | What it does |
|---|---|---|
| `MULLION_REMOTE_LAYER` | `1` | Asks Mach9's `winemac.drv` for a layer when the window belongs to another process or sits inside another process's window, as Steam's web helper and CEF draw. Without Mach9's two calls for it, nothing changes. |
| `MULLION_PIN_MODULE` | `1` | Keeps `d3d11.dll` and the `dxgi.dll` it imports loaded until the process ends, so a `FreeLibrary` can't unload code a worker thread still runs. |
| `MULLION_RELEASE_POOL` | `1` | Gives the last release of a Metal object an autorelease pool of its own. Without one, what Apple's drivers autorelease there stays for as long as the thread lives. |
| `MULLION_LAYER_ALPHA` | `1` | Makes the window's layer transparent where the frame's alpha is, for overlays such as Blish HUD. |
| `MULLION_GETDATA_SKIP_FLUSH` | `1` | Answers a `D3D11_QUERY_TIMESTAMP_DISJOINT` at once, so it ends no render pass and splits no command buffer, whether the immediate context or a command list ended it. It works only with `d3d11.timestampQueries = False` in `mullion.conf`. |
| `MULLION_STATS` | `1` | Logs `STATS`, `ENCODE`, `PRESENT`, `GPU` and `COMPILE` lines every 2 seconds. `COMPILE` counts the encode thread's waits for graphics, geometry, tessellation and compute pipelines. It also turns on the two switches below, unless I set them otherwise. |
| `MULLION_HITCH_MS` | milliseconds, `0` for none | Logs a `HITCH` line for each frame that takes at least this long. Not set, it is `50` with `MULLION_STATS=1` and `0` without. |
| `MULLION_SESSION_HEADER` | `1`, `0` | Logs one `SESSION` line with the version and the settings at the first Present. `1` writes it without `MULLION_STATS`, `0` leaves it out with it. |
| `MULLION_MAP_FAST` | `1` | Updates a dynamic buffer through `UpdateSubresource` in one call on the immediate context, instead of through a map. |
| `MULLION_DEPTH_COMPRESS` | `1` | Makes depth targets without Metal's format view, which keeps their lossless compression. One with a stencil plane moves to a texture with the format view when something first reads its stencil. |
| `MULLION_ELIDE_UNUSED_DS` | `1` | Leaves the depth stencil target out of a render pass of the immediate context that has a color target and whose draws neither test nor write depth or stencil. The pass runs as before until its pipelines are compiled for that. It also stops storing planes such a pass doesn't use when the next command clears them. |
| `MULLION_ELIDE_UNUSED_STENCIL` | `1` | Does the same for the stencil plane alone, in passes that use the depth and not the stencil. |
| `MULLION_SKIP_REBIND` | `1` | Doesn't bind a pipeline again when the render pass has it bound already. |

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
tests/gw2/run-unit.sh
python3 -I tools/codegen_id.py --self-test
python3 -I .github/gw2/switches.py --self-test
actionlint
```
