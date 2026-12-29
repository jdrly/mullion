# Mullion for SWTOR on the arm64 engine

`swtor-arm64` builds Mullion with Direct3D 12 for Star Wars: The Old Republic on athei's Mach9, the arm64 engine. It
started from `gw2-on-mac` at `08d5d969`, whose Direct3D 11 work it has, and not from `swtor-on-mac`, my x86_64 branch
with switches of its own. AI agents write the changes, and nothing from here goes to upstream Mullion or DXMT.

I never merge `gw2-on-mac` into this branch. A change of it that SWTOR needs comes here on its own, with
`git cherry-pick -x`, and [`PORT-LEDGER.md`](PORT-LEDGER.md) says for each of its commits to the shared code whether it
came, isn't needed or is still owed. [`docs/gw2/README.md`](../gw2/README.md) describes what both had at `08d5d969`, and
its decisions hold here too.

## What differs from gw2-on-mac

**Direct3D 12 is built**, for 64-bit processes. `src/meson.build` leaves it out of an x86 tree, since its descriptor
handles need 64 bits, so `i386-windows/` has only the Direct3D 10 and 11 files. `swtor_RC2.exe` is a 64-bit program.

**`swtor_RC2.exe` has a built-in profile** (`src/util/config/config.cpp`). No other program gets it, which
`tests/host/app_profiles.cpp` checks:

| Option | Value | Why |
|---|---|---|
| `d3d12.metal4` | `False` | Direct3D 12 stays on Metal 3 until testers on an M2 and M3 have run it on Metal 4 |
| `d3d12.raytracing` | `False` | The default I settled on in `swtor-on-mac`. The device then reports feature level 12_1 |
| `d3d12.reportUMA` | `False` | The default I settled on in `swtor-on-mac`. It also gives custom heaps the memory pool of a discrete GPU |
| `d3d12.fixedSamplers` | `True` | Pipelines emulate for a sampler only what one written so far needs, also where a root signature says samplers may change late. The GPU has less to do, and pipelines compile faster. `mullion.conf` says what it relies on |

A line in `mullion.conf` or `MULLION_CONFIG` wins over the profile, and upstream's variables `MULLION_D3D12_METAL4`,
`MULLION_D3D12_RAYTRACING` and `MULLION_D3D12_UMA` win over both. To try Metal 4: `MULLION_D3D12_METAL4=1`.

**What Direct3D 12 caches outlives a restart, and not the converter that made it.** Upstream's base named the GPU by an
ID macOS gives anew at every start, so each restart lost every converted shader. It is named by its model now, upstream's
`86f1be23`. Pipeline archives and libraries have `ShaderCacheVersion()` in place of `AIRCONV_VERSION`, so where
`docs/gw2/README.md` says the archives are still named by `AIRCONV_VERSION`, that is `gw2-on-mac`.

**The pipeline archive says only what is true of it.** A pipeline was noted as archived before Metal had taken it and
before its file was written, so one that failed was compiled again at every start and never kept. It is noted now once
both succeeded, and Metal's error is in the log. A file that can't be written is removed and its number used again,
since a launch reads the files up to the first number that is missing. Pipelines made with the depth bounds test
emulated are noted apart from those made without it.

**`d3d12.pipelineList` names a file of pipelines to make ahead of play**, empty by default.
[`PIPELINE-LIST.md`](PIPELINE-LIST.md) has its format and says when a launch does what.

**A path in the log has no folder.** The configuration file, option values, the pipeline list, the pipeline archive, the
log file, Metal's caches, and what captures, profiles and dumps write show as `<redacted>/<name>`, since a folder can
name the player who shares the log.

**A sample mask that covers every sample counts as none.** With one sample, 0xff kept each pixel shader from being the
one Metal compiles for no mask, and from testing depth early.

**The depth bounds test runs only for a range that can reject something.** GPUs before Apple10 have no such test, and
Mullion runs a kernel over the depth buffer in its place. For [0, 1], the range a list starts with, it doesn't any more.

**A new committed render target or depth buffer starts as zeros of its own.** It never takes the memory of a released one
unless it is made with `D3D12_HEAP_FLAG_CREATE_NOT_ZEROED`. Depth buffers are cleared on the GPU before the client gets
them. A color texture that Metal would compress stays in shared memory on every GPU before Apple10, where Metal's own
new private memory can show as magenta.

**A frame held behind a fence gives its latency count back** when it gets no command buffer, which can happen on
Metal 4 once the device is lost.

**A wait for a fence that goes on for 150 ms is logged while it does**, once for each stall: the value waited for, the
value the fence has, the time and the number of waits. The client ends itself after 300 ms, so a warning at the fence's
arrival would never be written. It covers `ID3D12Fence::SetEventOnCompletion`, with an event or without.

**A frame without a drawable is dropped, and never holds up a fence.** macOS can keep a drawable back for a second while
a window leaves the screen, and the client ends itself when a fence is 300 ms late. Each swap chain asks for its
drawables on a thread of its own: a present waits up to 100 ms for one, and up to 33 ms more while an older request is
still open. A drawable that comes late shows the next frame it fits. A dropped frame doesn't wait out its sync interval.
Direct3D 11 presents through the same code.

**An error shows at once, and work that never ran is forgotten.** A wait on Metal 4 looks for an error every 10 ms, where
one whose event never came was noticed up to a second late. A queue that is released waits for what Metal still has to
say of its work, so a late error still removes the device. A list that never ran, because its queue was released behind
a Wait or the device was removed, no longer counts as in flight on its allocator. A Metal 4 command buffer that is never
committed is ended before another takes its allocator, which Apple's debug layer crashed on.

**A Metal 4 encoder starts from nothing.** A compute encoder no longer reads a buffer, function table or texture an
earlier one left in a slot. Without a pipeline, because one couldn't be built, draws and dispatches are left out. They
crashed, or ran with the pipeline before.

**Without ray tracing, the device builds nothing for it.** The empty acceleration structure took a Metal 3 queue and a
wait for the GPU at every start. Only the shaders of a program that is offered ray tracing read it.

**A window nobody sees presents slower**: Present waits 33 ms for a covered window and 100 ms for a minimized one,
where it waited for one refresh. It goes on as soon as macOS shows the window again, which the bridge also watches for
`winemac.drv`'s own views. A window that is seen is never slowed, focused or not. Direct3D 11 has the same waits here.

**MetalFX upscaling pauses while there is nothing to upscale.** With `d3d12.metalSpatialUpscale` on, a window no larger
than its buffers has no scaler and no upscaled texture, and gets both again within 16 frames of growing.

**Wine's hitch profiler gets Direct3D 12's frames.** With `WINE_HEAT_PROF_HITCH` set, a variable of my Wine fork, the
bridge looks `heat_prof_frame` up in Wine's `ntdll.so` once and calls it at each Present. Without it there is no lookup,
no clock read, and one call into the bridge for the whole process.

## No switches of my own

[ADR 0002](../gw2/adr/0002-no-gw2-switches.md) holds: the built files read no `MULLION_*` variable that upstream's
`f75e0684` doesn't have, and `.github/gw2/switches.py` fails the build otherwise. With Direct3D 12 built, that covers
its variables too. The four options above are lines of the configuration, not variables.

## The build

`.github/workflows/swtor-arm64.yml` started as `gw2-on-mac`'s `gw2.yml` with Direct3D 12 on, and uses the scripts in
`.github/gw2/`. A pull request into `swtor-arm64` and a push to it run `Lint` and `Host tests`, both on Linux and free.
The Mac costs money, so I start the build by hand, once those two pass in the same run:

```
gh workflow run swtor-arm64.yml --repo jdrly/mullion --ref <branch>
gh workflow run swtor-arm64.yml --repo jdrly/mullion --ref swtor-arm64 -f publish=true
```

The build runs on `nomac`, a clean Mac of NoMac's for each job, with Xcode 27.2, because my fork's jobs waited too long
for GitHub's. The `toolchain:` line of `VERSION` names the Xcode that built it.

A build is kept for 7 days as the artifact `mullion-swtor-arm64-<commit>`. With `publish=true`, on `swtor-arm64` alone,
`mullion-swtor-arm64-<commit>.tar.xz` and its `.sha256` also go to the pre-release `swtor-arm64-builds`, which is never
marked latest. It keeps the 30 newest and every build named in `.github/swtor-arm64/protected-pins.txt`: a build goes in
that file before a release of mine uses it. The archive has the layout of `gw2-on-mac`'s, with `d3d12.dll` and
`d3d12core.dll` added to `aarch64-windows/`. `.github/swtor-arm64/check-build.py` has the exact list.

Its `Host tests` job runs the tests of `tests/host/` that need no Mac on Linux, under ASan and UBSan, and the threaded
ones once more under TSan. Nothing is published unless they pass. `python3 -I .github/gw2/host-tests.py` does the same
on any Linux with g++, meson, ninja, SQLite's header and the submodule `include/native/directx`.

Every Objective-C class of the bridge has a name that starts with `Mullion` or `WMT`: a process has one namespace for
them, and another Metal bridge can be loaded beside mine. `check-build.py` fails a `winemetal.so` with any other, and
`Lint` checks the sources with its `--classes`.

`Lint` also fails when a patch of `tests/breaks/` no longer applies, or changes anything outside `src/` and `libs/`
(`.github/swtor-arm64/check-breaks.py`). A change that moves the code under one updates that patch or deletes it.

No runner has the game or the engine: CI says the files are whole and linked against the engine's, not that the game
starts with them.
