# Mullion for GW2 on Mac

`gw2-on-mac` is the branch of my Mullion fork that carries my work for Guild Wars 2 on Apple Silicon
(`jdrly/gw2-on-mac`): Direct3D 11 for the arm64 engine, athei's Mach9. It started at upstream's `main`, `f75e0684`.
`swtor-arm64` and `nw-on-mac` carry the other games' drivers. Fixes cross between the three as cherry-picks, and
[`PORT-LEDGER.md`](PORT-LEDGER.md) records which. `main` mirrors upstream. AI agents write the changes. Nothing from
it goes to upstream Mullion or DXMT, in any form.

My decisions are in [`adr/`](adr/README.md).

## What differs from upstream

- The build and its workflow, and the shader cache's version, both below.
- A swap chain on another process's window, as Steam's web helper makes one, gets no Metal view and presents through
  GDI. `winemac.drv` returns no data for such a window, and upstream reads through that `NULL`.
- Direct3D 11 runs on a Metal 4 command queue and presents through a Metal 3 one, below. Upstream uses Metal 3 for
  both.
- A Direct3D 11 timestamp query reads its command buffers' GPU time, below.
- A Direct3D 11 device keeps its memory resident in one `MTLResidencySet`, below.
- A Direct3D 11 render pass attaches only the depth and stencil planes its draws use, below.
- An update of a whole constant buffer goes to a ring of shared memory on Direct3D 11's immediate context, below.
- A Direct3D 11 shader leaves out the emulations its bound samplers don't need, below.
- Direct3D 11 records what the pipelines a game draws with are made of, and a helper process can build them again before
  the game starts, below.
- `d3d11.metalSpatialUpscale` upscales the game's 3D scene and leaves its UI alone, below. Upstream's upscales the
  whole frame.
- A frame cap (`d3d11.preferredMaxFrameRate`) of 60 or more never gives less than 60 fps on a screen that can show 60.
  On a fixed 144 Hz screen a cap of 60 shows some frames for 2 refreshes and others for 3, 60 fps on average
  (`LimitRefreshes` in `src/mullion/mullion_pacing.hpp`). Upstream gives an even 48 there.
- `MULLION_DIAG=profile` also records what was going on in each presented interval over 33.3 ms, below.
- A swap chain's Metal layer keeps its own `opaque` value. Upstream makes every layer opaque.
- Only `MULLION_*` variables and `mullion.conf` configure it. Upstream also reads the `DXMT_*` names and `dxmt.conf`.

There are no switches of my own ([ADR 0002](adr/0002-no-gw2-switches.md)).

## Direct3D 11 on Metal 4

Every Direct3D 11 queue has an `MTL4CommandQueue` where macOS and the GPU have Metal 4 (macOS 26, Apple silicon).
Nothing turns it on or off. Without Metal 4, or if Metal makes no queue or event, the log has a warning and Direct3D 11
stays on Metal 3. Both record through the same code (`ArgumentEncodingContext::flushCommands`), and the bridge replays
the commands into Metal 4 encoders as it does for Direct3D 12.

- **Presents go through Metal 3.** macOS shows frames unevenly, and the pointer over them, when a Metal 4 command
  buffer presents them. So the present pass is in a Metal 3 command buffer that waits for the frame's Metal 4 work.
- **The next frame doesn't wait for the present.** The Metal 4 queue waits only before the first pass that writes a back
  buffer a present may still read, for up to 8 back buffers. A ninth takes the first one's place, and the queue then
  waits right after that present.
- **A present that fails can't block the queue.** Without a drawable its command buffer still signals. After a GPU
  error the thread that finishes chunks signals what is missing.
- **First contents of resources go to a Metal 4 queue of their own**, so the GPU writes them beside a frame and no
  upload waits for a present. The frame that uses them waits for the uploads' event. What an upload uses stays in the
  residency set until the GPU is done with it, and an upload that fails still gets its event signalled. Without Metal 4
  this queue is a Metal 3 one (`src/mullion/mullion_resource_initializer.hpp`).
- **MetalFX's spatial scaler is a Metal 4 one** and runs in the frame's own command buffer, between two passes that
  order it with a fence. Where MetalFX makes no Metal 4 one, a Metal 3 one runs in a Metal 3 command buffer and the
  queue waits for it. The temporal scaler (DLSS) is always run that way.
- **Render, clear and resolve passes update their fences after all stages, and up to Apple9 they wait before all of
  them.** With the fences of single stages, Metal 4 hung an M2 in my DXMT fork. Vertex work can overlap the previous
  pass less than on Metal 3. From Apple10 (M5) what only the fragment stage or the attachments need is waited for before
  the fragment stage alone, so vertex work overlaps again. My M5 Max gained nothing from narrower updates.
- A Metal 4 command buffer can't signal or wait for an event inside, so a chunk has one more command buffer for each.
  All of them are kept until the GPU is done with the chunk.

The classes are in `src/mullion/mullion_metal4.hpp`, and `tests/host/metal4.cpp` runs them against a faked Metal.

## Direct3D 11 timestamps

A game that times its frames ends many timestamp and disjoint queries in each. Upstream ends the open render pass for
every timestamp, makes the whole queue wait around it and samples a counter, and a disjoint query can lead to a commit
of its own. Here neither ends a pass, commits or adds a barrier:

- A timestamp query is a mark in the chunk being recorded. One that ends before the chunk's first encoder reads when
  the GPU started the chunk's command buffers, a later one when the GPU finished them. The values never go backwards,
  also from one chunk to the next. Command buffers with nothing to run have no GPU time and don't count. If a chunk
  fails or has no GPU time at all, its timestamps fail.
- A disjoint query is ready with the next event, at the latest the one that ends its chunk, so never after the
  timestamps before it.
- Queries in a command list do the same when the list is executed.
- A chunk with timestamps and no encoder gets one small blit, since Metal may give an empty command buffer no GPU time.

So two timestamps in one chunk measure the whole chunk or read the same value. A game's own GPU timers
see whole chunks, not single passes; `MULLION_DIAG=profile` still times every pass. I deleted upstream's
option `d3d11.timestampQueries`: with it off, a query that ended never became ready.

## Direct3D 11 residency

Upstream names every buffer and texture a pass reaches through an argument buffer with `useResource`, once per encoder.
Here a device has one `MTLResidencySet`, attached to its queues, and no encoder names anything. It is the class
Direct3D 12 uses too (`src/mullion/mullion_residency.hpp`).

- A buffer or texture is in the set from its creation until its last reference goes, which the last chunk using it
  holds until the GPU has completed it. The Metal object lives on until the set's commit that takes it out.
- A freed buffer of up to 4 MiB with memory of its own stays in the set and serves the next buffer of its options and
  size, rounded up to a power of two, so frames that make the same buffers again change nothing in the set. A device
  keeps up to 64 MiB of them, and past that the one kept longest leaves (`src/mullion/mullion_buffer_pool.hpp`).
- Changes are committed right before a command buffer is, and only when there are any.
- Residency never ordered anything: fences and barriers between passes still do.
- A Metal 4 command buffer has a small set of its own for what isn't in the device's: pipelines, visibility buffers,
  and the bytes passes set. Staging memory is in the device's, that of command lists too.
- Without a residency set, creating the device fails, as it does in Direct3D 12. Every macOS this build runs on has
  them.

Everything a device has made counts as in use, not only what a frame touches, so a game that fills the Mac's memory
relies on macOS to page.

## Direct3D 11 depth and stencil planes

An Apple GPU loads each attachment into its tiles when a pass starts and stores it when the pass ends, whether a draw
uses it or not. Upstream attaches both planes of whatever depth-stencil view is bound. Here a pass takes only
(`src/mullion/mullion_pass_planes.hpp`):

- the planes its first draw uses: depth that is tested or written, stencil that is enabled, and what the pixel shader
  needs one for;
- the planes of a clear no pass has taken yet, so the clear still folds into the pass;
- the planes of the pass before it if both have the same targets and no copy or dispatch is between them, so the two
  still merge.

Pipelines are made for the planes of the pass they draw in, so a state drawn with and without a plane has two. A draw
that needs a plane its pass left out ends that pass and starts another. That is one pass more than upstream has, and
only where a pass begins with draws that use less than later ones. In a command list, and after one ran, the first
pass of each depth-stencil view attaches all its planes: a clear it can't see may be waiting.

## Direct3D 11 constant buffers and bindings

Upstream records a command for the encoding thread for every `UpdateSubresource` of a whole buffer, and for every
texture and sampler that is set, each with a reference. Here

- an update of a whole constant buffer of up to 64 KB on the immediate context copies its bytes to a ring and records
  nothing. A draw reads them there. The buffer's own memory gets them when a map, a copy, an update of a part or a
  command list needs it, or once the game no longer updates the buffer (`src/d3d11/d3d11_constant_ring.hpp`);
- up to 1024 bytes that are there already, from the same chunk, aren't written again;
- setting a texture or a sampler only changes the context's state. When a draw or dispatch needs a new argument table,
  its command brings what is bound to the slots the shader reads.

[ADR 0004](adr/0004-constant-ring-and-argument-tables.md) has the reasons. `tests/host/d3d11_bindings.cpp` runs the real
device and contexts on a software Metal (`tests/host/software_metal`), and compares what each draw reads with a model of
the same calls.

## Direct3D 11 sampler emulation

Some samplers need more than Metal's own, so the converter adds a test and a second way to sample. Upstream's
Direct3D 12 leaves these emulations out while the device has no sampler that needs one. Its Direct3D 11 does that only
for the first of them, in pixel shaders. Here a shader of any stage leaves each of them out unless a sampler bound to it
needs it:

- **Minimum and maximum filters:** a sampler with one, in any slot the shader has.
- **Point comparisons for equality:** a comparison sampler with point filters and `EQUAL` or `NOT_EQUAL`, in any slot
  the shader has.
- **An LOD bias under anisotropic filtering**, which Metal applies differently than Direct3D. Only pixel shaders have
  it, for an anisotropic sampler with a bias of its own, `d3d11.samplerLodBias` included, in a slot the shader samples
  with `Sample` or `SampleCmp`, and for any anisotropic sampler in a slot it samples with `SampleBias`.

The converter reports the slots (`SamplerSlotMask`, `ImplicitSamplers` and `BiasedSamplers` in
`src/airconv/airconv_public.h`), and a stage keeps which of its slots have such a sampler
(`src/d3d11/d3d11_sampler_emulation.hpp`), so the answer takes a few bit operations when a sampler or the shader
changes. It is part of the pipeline's and the shader's key, so a shader is converted a second time only if a draw needs
the other variant. With tessellation, the vertex and the hull shader share an answer, and so do the domain and the
geometry shader, because each pair becomes one function.

Of the 703 pixel shaders in GW2's executable 688 need no LOD bias emulation with anisotropic samplers without a bias.
All 703 together convert to 42% fewer AIR instructions and 78% fewer conditional branches. I haven't measured GPU time
yet.

## Hitches in a profile

With `MULLION_DIAG=profile` and `MULLION_DIAG_PATH` set, a presented interval over 33.3 ms is a hitch, and the profile
records what may have caused it: the chunks and the waits that overlap it, and its calls that converted shaders, made
Metal libraries and pipelines, or used the shader cache, with their count and time. `tools/mullion-diag report
<directory>` lists the longest ones.

- A hitch keeps the 16 chunks and 8 waits that lasted longest, and says how many it left out.
- Events go through a buffer of 4096 to a thread of their own, which writes the hitches about once a second. When the
  buffer is full, events are dropped and counted.
- A hitch in about the last two seconds before the game exits isn't written.

## MetalFX for the 3D scene

With Render Sampling: Subsample, GW2 renders its 3D scene below the window's resolution, stretches it to full size with
one draw, and draws the UI over that. With `d3d11.metalSpatialUpscale = True` in `mullion.conf`, that draw samples
MetalFX's spatial upscale of the scene instead of the scene itself (`src/d3d11/d3d11_subsample.hpp`). The UI is drawn
after it at full resolution, so its text and icons stay sharp. The option is off by default, and at Render Sampling:
Native there is nothing for it to do.

- **What counts as the stretch:** a draw of one instance and up to 6 vertices or indices, without blending, over the
  whole of a target of the swap chain's size. Its pixel shader reads one texture, one the game renders to, which is
  smaller by the same factor on both axes, up to 4.
- **The draw stays the game's.** Only the texture it samples is another one, for that draw. Its geometry, scissor, write
  mask and depth state apply as before, and the state the game reads back doesn't change.
- **A scaler and its full-size output are kept** for each size and format of the scene, at most four, and go when the
  swap chain's size changes. At 3840x2160 an output takes about 33 MB with 8 bits per channel.
- **Without a scaler the game's own stretch stays.** The log says so once for each size and format. When it does
  upscale, it has the line `MetalFX: upscaling the 3D scene from <size> to <size>`.
- Only the immediate context looks for the draw, not command lists.

`MULLION_METALFX_SPATIAL_SWAPCHAIN=1`, upstream's variable, still upscales whole frames. With it set, the option does
nothing, so no frame is upscaled twice.

## Phase 1

All of it is Direct3D 11 work, and none of it has a switch:

| Step | What a frame no longer does |
|---|---|
| 1.1 | end passes, wait and commit for timestamp queries |
| 1.2 | take the general path for an `UpdateSubresource` of a whole buffer |
| 1.3 | name every resource of every pass with `useResource` |
| 1.4 | load and store depth and stencil planes no draw uses, or add staging memory to command buffers one by one |
| 1.5, 1.6 | look up more than a pass number to see what a pass used, or walk unchanged views and samplers |
| 1.7 | encode through Metal 3, except presents and MetalFX's temporal scaler |

## The build

`.github/workflows/gw2.yml` lints every pull request into `gw2-on-mac` and every push to it, and runs the host tests
unless the change touches only `*.md` files and `docs/`. Both jobs run on GitHub's free Linux runners. It builds only
when I start it by hand, for a build I release or pin:

```
gh workflow run gw2.yml --repo jdrly/mullion --ref gw2-on-mac -f publish=true
```

Then one Mac builds both trees of one commit, once the host tests have passed, against the Wine files of the engine's
`-dev` archive (`MACH9_VERSION` and `MACH9_SHA256` in the workflow, the same pin as `jdrly/dxmt`'s `gw2-on-mac`):

| In the archive | What it is |
|---|---|
| `aarch64-windows/` | `d3d11.dll`, `dxgi.dll`, `d3d10core.dll` and `winemetal.dll` as ARM64X, for arm64 processes and, through ARM64EC, the game's x64 ones, and `mullion-prewarm.exe`, below, built the same way |
| `i386-windows/` | the same four for 32-bit processes |
| `aarch64-unix/winemetal.so` | the Metal bridge for both, arm64, signed ad hoc |
| `VERSION` | see below |
| `LICENSE`, `NOTICES` | the LGPL 2.1, then where the source is and the notices of DXMT, DXVK, LLVM and mingw-w64 |

The files of one archive belong together: the bridge's calls are numbered, so a DLL works only with the
`winemetal.so` of its own build. Direct3D 12, NVAPI and NGX are off (`-Denable_d3d12=false`,
`-Denable_nvapi=false`, `-Denable_nvngx=false`).

The ARM64X files are compiled for the M1 (`-mcpu=apple-m1` in `build-arm64ec.txt`), which every Apple silicon Mac can
run, so an atomic operation is one instruction and no loop. llvm-mingw's own C++ runtime, which is linked in, is still
built for Armv8.0.

The build runs on `nomac`, a clean Mac of NoMac's for each job, with Xcode 27.2. I pay for it by the minute, so what I
try out in between I build on my own Mac, below. The `toolchain:` line of `VERSION` names the Xcode that built it.

A run keeps its build for 7 days as the artifact `mullion-gw2-<commit>`. With `publish=true` on `gw2-on-mac` it also
publishes `mullion-gw2-<commit>.tar.xz` and its `.sha256` on the pre-release `gw2-builds`, which is never marked latest.
Without it, or on another branch, nothing is published. A published archive is never replaced.

`gw2-builds` keeps the 30 newest archives, and those of the commits in `.github/gw2/protected-pins.txt` however old they
get. A commit that a `prebuilt.lock` or a build I could roll back to names goes into that file, by a pull request.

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

- **It doesn't always delete the old file.** A store of a lower `AIRCONV_VERSION`, or of upstream's naming, goes when
  the driver opens its own. One with the same `AIRCONV_VERSION` and another hash goes too, unless a process still has it
  open. One of a higher `AIRCONV_VERSION` stays, because a newer driver may share the folder.
- **It knows the macOS version, not its build.** Two betas of one version share a cache. `swtor-on-mac` reads the
  build, also with a bridge call of its own.
- **Direct3D 12's pipeline archives are still named by `AIRCONV_VERSION`.** My build has no Direct3D 12.

## Pipeline recipes

At a pipeline's first draw in a session, Direct3D 11 writes its recipe to `recipes_d3d11.db`, beside the shader cache
and off the drawing threads. A recipe has the shaders' digests, stages and lengths, the input layout, the blend state, the
targets' formats, the raster and sample state, and what decides its shaders' sampler emulations. It has no
shader bytecode and no names. It belongs to no converter or macOS version, so it outlives both: the build that replays
it works out the pipeline's variants anew. Only ordinary graphics pipelines and compute pipelines have one. Those with a
geometry, hull or domain shader or stream output are only counted. The file is made with the first recipe, so a process
that only reads them leaves none behind.

A helper process replays them through `IMullionPrewarm` (`src/d3d11/d3d11_prewarm.hpp`), which
`ID3D11Device::QueryInterface` gives:

1. `GetCacheInfo` names the folders and versions. What the helper builds helps the game only if both have the same Metal
   folder.
2. `LoadSeed` adds a `MULLD11S` seed (`src/d3d11/d3d11_pipeline_replay.hpp`), if there is one. It stays in memory, and a
   recipe of it is stored only once the game draws with it. A seed has to be of this build's recipe schema, which
   `GetCacheInfo` names and #734 raised to 2. `mullion-prewarm.exe` ends with status 1 at any other.
3. `ProvideShader` takes the bytecode. Only a shader that a recipe names, by SHA-1, SHA-256 and length, is kept.
4. `EnqueueReplay` queues every recipe whose shaders are there, through the same code a draw uses. The workers take
   them when nothing else is queued, and a draw that needs one of them moves it ahead.
5. `PollProgress`, `Cancel` and `Flush` say how far it is, stop it, and wait until what was converted is stored.

A recipe that doesn't say what a shader needs of a sampler is skipped, never guessed. One recorded before #734 doesn't
say it for point comparisons, or for a vertex or compute shader's samplers.

`mullion-prewarm.exe` (`tools/prewarm/mullion_prewarm.cpp`, whose header has its arguments, output and exit status) is
that process. It takes the shaders from `gw2-shader-extract`, the app's helper, on stdin. An arm64 process runs its ARM64
half and the DLLs' ARM64 halves, so FEX translates nothing. It fills the caches the game reads only when it starts with
the game's bundle, the game's `MULLION_SHADER_CACHE_PATH`, and `MULLION_USE_DEFAULT_METAL_CACHE=1` for both. Those are
upstream's variables. Without them each program has folders of its own, named after its exe.

## Building it yourself

`README.md` has upstream's instructions. One thing differs: every tree needs `-Dnative_llvm_path`, the i386 one too.
It links no LLVM, but its codegen id has LLVM's version in it. The workflow's Build step has the two `meson setup`
lines I use.

Day to day I build on my M5 Max, with the versions the workflow pins. `meson compile -C <build>` again compiles only
what changed. Such a build is unsigned and for trying out: it is never published, and no `prebuilt.lock` names it. An
agent builds or tests there only when I have said it may, and never while a game or Wine runs.

Checks that need no Mac:

```
python3 -I tools/codegen_id.py --self-test
python3 -I .github/gw2/switches.py --self-test
python3 -I .github/gw2/switches.py --source .
python3 -I .github/gw2/prune.py --self-test
actionlint
python3 -I .github/gw2/host-tests.py
```

The last one builds and runs the host tests, as the workflow's `Host tests` job does. It needs g++,
Python 3.13 or later, meson, ninja and the submodule `include/native/directx`. Its header lists the host tests that only
a Mac can run.
