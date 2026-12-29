# The SWTOR fork's switches and log lines

Every `MULLION_*` switch this fork adds or changes, and every log line it writes. A pull request that adds or changes
a switch or a log line updates this file in the same pull request. Upstream's own variables are in
[DEBUGGING.md](../DEBUGGING.md), [tracing.md](../tracing.md) and [`mullion.conf`](../../mullion.conf).

How a switch is declared: [ADR 0001](adr/0001-switches.md). The fork's other decisions, in [`adr/`](adr/):

- [ADR 0002](adr/0002-gpu-objects-live-until-the-gpu-is-done.md): a GPU object lives until the GPU is done with the
  work that uses it.
- [ADR 0003](adr/0003-shader-cache-keyed-on-codegen.md): the shader cache is keyed on a codegen id and the macOS
  build.
- [ADR 0004](adr/0004-the-drawable-is-taken-off-the-commit-path.md): a Direct3D 12 present takes its drawable off the
  queue's commit path, and why `MULLION_PRESENT_THREAD` is on by default.
- [ADR 0005](adr/0005-the-fork-fixes-upstreams-defects-itself.md): the fork fixes upstream's defects itself, and
  nothing goes upstream.
- [ADR 0006](adr/0006-a-validation-finding-needs-a-control.md): a report from Metal's validation is a defect only
  after its control.
- [ADR 0007](adr/0007-game-first.md) puts SWTOR first when choosing upstream changes. Game defaults live in a
  built-in profile so other programs keep the generic defaults.

## Switches

A fork switch is declared once, at namespace scope, in the file that reads it, through
[`src/util/util_switch.hpp`](../../src/util/util_switch.hpp):

```cpp
static sw::Switch<bool> kFoo{"MULLION_FOO", true, sw::notZero}; // kFoo() reads the environment at each call
```

The declaration gives the name, the default and the grammar (`sw::notZero` for `!= "0"`, `sw::exactlyOne` for
`== "1"`, or a parser of its own). Declaring it puts it on the session header's `switches` line with its value at
that moment; nothing else is edited. Upstream's variables aren't declared: the header's `env` line shows the ones that
are set.

| Variable | Default | What it does | Off restores |
|---|---|---|---|
| `MULLION_SWTOR_SCENE_SCALE` | `0` | For `swtor_RC2.exe` only, a decimal from `0.50` to `0.95` renders the 3D scene at that fraction of each dimension. MetalFX restores the swap chain resolution before UI draws or the final copy with UI hidden. | Native scene and UI, without scene textures or a scene scaler. |
| `MULLION_LAYER_WAIT` | `1` | `1`: a present that changes its layer (size, pixel format, scale, colour space) waits for the main thread to set the change, as upstream does. `0`: it goes on, the main thread sets the change later in the order asked (`src/winemetal/unix/layer.c`), and the present draws to the size of the drawable it got. Read once per swap chain. | `1` is upstream's behaviour |
| `MULLION_PRESENT_THREAD` | `1` | `1`: a Direct3D 12 present draws its frame into a texture of the presenter's own on the queue's command buffer, which commits without a drawable; once it completes, the presenter's thread takes the drawable, copies the frame into it and presents it ([§ The presenter's thread](#the-presenters-thread)). A `nextDrawable` that blocks then holds up no command buffer and no fence; frames the thread can't show in time are dropped, newest kept. `0`: the queue's commit thread takes the drawable and presents in the frame's own command buffer, as before. Read once per swap chain; Direct3D 11 isn't affected. Default on, unlike other behaviour changes: its off value is the defect, a ~1.2 s stall of every fence at each switch away from the window's Space, which SWTOR's DX12 client turns into a crash | The drawable on the commit thread, and the stall at a Space switch (an A/B, or a way out) |
| `MULLION_D3D12_DIRECT_PRESENT` | off (only `1` turns it on) | Let a Direct3D 12 queue draw straight into an available drawable when the mailbox is idle ([§ The presenter's thread](#the-presenters-thread)). Read once per swap chain. Requires `MULLION_PRESENT_THREAD=1` and a Metal layer. No effect on GDI or Direct3D 11 | Off keeps the mailbox copy and takes no drawable ahead of time |
| `MULLION_SYNC_INTERVAL` | unset | `0` to `4`: every Direct3D 12 `Present` and `Present1` of a swap chain is paced by that interval, whatever the game passes: shown for at least `interval / rate`, the rate `d3d12.preferredMaxFrameRate` when set and the display's refresh rate otherwise, as the game's interval is today ([§ Present pacing](#present-pacing)). The game's call is still checked with the interval and flags it passed, and returns what it did: a present with the tearing flag and a forced interval above 0 is paced by the forced interval. Unset or empty: the game's interval. Anything else is unset, with one `warn` line per process (`Mullion: MULLION_SYNC_INTERVAL is not 0 to 4; presents keep the game's interval`, without the value). The session header prints `unset` for those. Read once per swap chain. The layer's display sync stays off unless `MULLION_DISPLAY_SYNC=1`. With `MULLION_PACE=wait` the same time is waited for on the game's thread instead of handed to Metal. Direct3D 11 isn't affected. For SWTOR on Mac's Vsync setting on the DirectX 12 client | Unset: the game's interval, the duration `PresentFrame` computed at `8b3fb93` |
| `MULLION_PACE` | `duration` | Where a Direct3D 12 swap chain's pacing happens ([§ Present pacing](#present-pacing)). `duration`: Metal's minimum duration, `presentDrawableAfterMinimumDuration(interval / rate)`, as before. `wait`: before each present, after the presenter's thread's two-frame wait, the game's thread waits for the frame's deadline, the same time after the one before, and the frame goes to Metal with no minimum duration, a plain `presentDrawable`. That covers the game's interval, `MULLION_SYNC_INTERVAL` and `d3d12.preferredMaxFrameRate` alike. Anything else is `duration`, with one `warn` line per process (`Mullion: MULLION_PACE is not duration or wait; presents keep Metal's minimum duration`, without the value). Read once per swap chain. Direct3D 11 isn't affected. Default `duration` until the M5 Max check of private ticket 49 shows `wait` keeps the window on Metal's direct path; the flip is a follow-up | `duration`: the code at `1505f87` |
| `MULLION_FPS_CAP` | unset | `20` to `1000`: a frame-rate cap by timer, d9mt's `D9MT_FPS_CAP`. Before each Direct3D 12 present the game's thread waits for the frame's deadline, `1 / cap` after the one before; a frame that is late moves the deadline, and the frames after it don't catch up. On either `MULLION_PACE`. It takes over from `d3d12.preferredMaxFrameRate`, which then paces nothing, so on the `duration` path Metal's minimum duration comes from the interval alone. With `MULLION_PACE=wait` and an interval, the longer of the two waits. Unset, empty or `0`: none. Anything else is none, with one `warn` line per process (`Mullion: MULLION_FPS_CAP is not 0 or 20 to 1000; no cap`, without the value). Read once per swap chain. Direct3D 11 isn't affected. For SWTOR on Mac's Frame Rate Limit on the DirectX 12 client, which offers 40 and 45: rates a 60 Hz display's minimum duration can't give | Unset: no wait, the code at `1505f87` |
| `MULLION_DISPLAY_SYNC` | off (`1` turns it on) | The Direct3D 12 layer's `displaySyncEnabled` on, so Metal shows each present at a refresh of the display: no tearing, and a present that waits for the display. Only where the presenter's thread takes the drawables (`MULLION_PRESENT_THREAD=1` and a window with a layer), so the wait holds up no command buffer and no fence. Elsewhere it is ignored, with one `warn` line per process (`Mullion: MULLION_DISPLAY_SYNC=1 ignored: the present thread is off`). Where it applies, one `info` line per process, `Mullion: display sync=1`. Read once per swap chain. Direct3D 11 isn't affected. For the A/B of private ticket 49: whether `MULLION_PACE=wait` tears without it | Off: display sync off, as before |
| `MULLION_SESSION_HEADER` | off (`1` turns it on) | Writes the session header (below) at the first `D3D12CreateDevice` that reaches a Mullion adapter, a probe without `ppDevice` included, before the feature level is asked (upstream's `57acac4` asks it of a device not built yet), with one read-only bridge call for what the Windows side can't read. Off until the Mac run shows the header right on an M1 and an M5 Max; SWTOR on Mac's DX12 dev build turns it on | No header and no bridge call for it |
| `MULLION_STATS` | off (`1` turns it on) | Writes a `STATS` line (below) each second of presenting, and counts what it reports. Read once, when `d3d12core.dll` loads. SWTOR on Mac's DX12 dev build turns it on | No line, and nothing counted: each place that counts tests one flag (below). The bridge still keeps `mainWaitMaxMs`' longest wait, one compare-and-swap for each layer change the main thread applies, which nothing reads |
| `MULLION_HITCH_MS` | `50` | With `MULLION_STATS=1`, a frame (Present to Present) this many ms long or longer gets a `HITCH` line, and its `COMPILE` line is at `warn`. Whole ms, 1 to 60000; anything else is 50. Read once, at the first Present counted | Nothing to restore: it only moves a threshold, and `MULLION_STATS` off writes no `HITCH` |
| `MULLION_LATE_FENCE_MS` | `150` | On Metal 3 and 4, report a queue `Signal` that takes more than this many whole ms to complete. Set `1` to `60000` explicitly to also sample [pending signals](#pending-fence-signals) at that threshold. Unset or invalid keeps completion reporting alone at `150`. Read once when the first queue initializes | `0` disables both lines, the fence worker and tracking, including timestamp reads in `Signal` |
| `MULLION_D3D12_DISCARDS` | off (`1` turns it on) | Read once. A whole-texture discard can end an active render pass, skip its store (keeping an MSAA resolve) and skip the next load if nothing intervenes. Render-pass DISCARD and resolves that release their source require a full view and discard of every plane. | `DiscardResource` only counts hints with stats on. Render passes preserve discarded contents and resolved samples. |
| `MULLION_D3D12_SKIP_READ_BARRIERS` | off (`1` turns it on) | Read once at the first unbundled `ResourceBarrier`. Skip `OrderingPoint` only when every barrier transitions between nonzero read states. This includes read-only `BEGIN_ONLY` transitions. Writes, `COMMON`/`PRESENT`, `END_ONLY`, UAV and aliasing barriers still order the batch. Vertex waits, resource tracking and pass endings are unchanged. | One ordering point per call |
| `MULLION_D3D12_QUEUE_RESIDENCY` | On for `swtor_RC2.exe`, off otherwise (`1` enables, `0` disables) | Read once per Direct3D 12 device. A nonempty value wins (`1` enables, anything else disables), then `d3d12.queueResidency` (True or False) in `MULLION_CONFIG`, then in `mullion.conf`, then the built-in profile, then False. Resource creation queues retained allocations without waiting for a residency commit. Each queue adds pending allocations and commits the set before GPU use. Releasing a pending allocation cancels the addition. Both modes prepare the spare tile before the first mapping that needs it | Add allocations directly under the same lock as the commit |
| `MULLION_D3D12_ASYNC_ARCHIVE` | On for `swtor_RC2.exe`, off otherwise (`1` enables, `0` disables) | Read once per Direct3D 12 device. A nonempty value wins (`1` enables, anything else disables), then `d3d12.asyncArchive` (True or False) in `MULLION_CONFIG`, then in `mullion.conf`, then the built-in profile, then False. After device initialization a compile thread opens the shader store and pipeline shards. With `MULLION_D3D12_DEFER_PIPELINES=draw` there are no compile threads and the first use still opens them. The writer groups additions until 32 pipelines or an idle interval of at least 500 ms and as long as the previous write. During serialization, lookups can use every other shard | Open on demand and hold the lookup lock through each write, with the previous write time as the idle interval |
| `MULLION_D3D12_LIMIT_ALLOCATIONS` | off (`1` turns it on) | Before macOS 27, refuse committed buffers and textures, Metal heaps and GPU query buffers that would take Metal’s current allocation plus pending requests past 95% of its recommended working set. Read once at first use. See [Allocation limits](#allocation-limits) | Leave sizing and refusal to Metal and the host allocator |
| `MULLION_MEMSTATS` | `0` | A `DIAG MEM` line (below) at each sample of the bridge's memory sampler: `1` every 5 s, `N` from 2 to 3600 every `N` s; anything else is `0`. With it on, the game's `ID3D12Heap`s are counted as they are made and released. Read once, when `d3d12core.dll` loads. SWTOR on Mac's Debug Logging turns it on (private ticket 14) | No `DIAG MEM` line and no heap count. The sampler still runs, every 30 s, for `MULLION-MEMORY-PRESSURE` |
| `MULLION_GPU_ERROR_DETAIL` | off (`1` turns it on) | Every Metal 3 command buffer asks Metal for each encoder's status (`MTLCommandBufferErrorOptionEncoderExecutionStatus`), and every pass's encoder gets a label, so `MULLION-GPU-ERROR` lists the encoders that didn't complete by name (below). Costs a label string a pass and Metal's per-encoder status; off until its frame time is measured on an M5 Max. `MULLION_D3D12_GPU_ERRORS` and `MULLION_TRACE_GPU=heavy` imply it. The bridge reads it too, for the status | No status asked for and no labels but upstream's: `ClearPass`, `ResolvePass`, and the profile's and the heavy pass trace's |
| `MULLION_D3D12_GUARD_STATIC_RANGES` | off (`1` turns it on) | Shaders keep the bounds checks of buffer views reached through descriptor table ranges that root signature 1.1 calls static (no `DESCRIPTORS_VOLATILE`, no `..._KEEPING_BUFFER_BOUNDS_CHECKS`), which upstream dropped in `6e4b44d`: an index past the view reads 0 and a store or atomic there writes nothing, as through a volatile range, instead of reaching memory past the view. Constant buffers, SRVs and UAVs of such ranges; not root descriptors, which have no length to check against (private ticket 20). Read once per process, at the first device. A compile flag (`SM50_SHADER_FLAG_GUARD_STATIC_RANGES`), so the shader cache keys on it and a shader converted one way is never served to the other. A check it keeps that fails is counted on the GPU and read back at each `STATS` line ([§ Ranges](#ranges), private ticket 33). Off until the GPU gate has run `d3d12_bounds_guarded` and its frame time is measured on an M5 Max | Upstream's: without the flag the converter decides which ranges are checked as upstream does |
| `MULLION_METAL4_REUSE_PARTS` | off (`1` turns it on) | Metal 4 only. A command buffer whose GPU work is done, or that never reached the GPU, leaves its residency set (emptied and committed) and its argument tables (every slot its passes bound cleared, the visible function table's included) to the next command buffers of its queue, and a bind asks the buffer's set of kept objects only when the object isn't the last one seen at its place in a 64-entry table of addresses (upstream's `0fedd37`, which batch 3 left out; private ticket 54). Read as each Direct3D 12 queue makes its Metal 4 queue, and passed to the bridge with each command buffer, so a queue's buffers and its pool all have the one value. Writes `mullion: metal4 parts=reused` the first time. Off until it is measured in a SWTOR session on an M5 Max: Metal 4 doesn't start the game yet (lane M4) | The bridge as before `0fedd37`: each command buffer makes its own set and tables, nothing goes to a pool, and every bind asks the set of kept objects |
| `MULLION_D3D12_NATIVE_TESSELLATION` | off (`1` turns it on) | A Direct3D 12 tessellation pipeline whose stages qualify (a triangle or quad domain to triangles, no geometry shader, no conservative rasterization, no clip or cull distances, no UAVs in its vertex or hull shader, on Metal 3 integer or pow2 partitioning) draws its direct draws through Metal's tessellator on Metal 3, or through the compute tessellator on Metal 4, which runs before the pass and draws the triangles it made (upstream's `c951e38` and `0aa66a0`, batch 4, private ticket 58). Indirect draws, draws under a pipeline statistics query and draws the pass's arena has no room for keep the mesh pipeline, as upstream has it. A pipeline whose tessellator functions don't convert (its hull and domain functions, and on Metal 4 the pixel shader that takes SV_PrimitiveID from the patch) keeps the mesh pipeline too, where upstream failed `CreateGraphicsPipelineState`. The hull kernel, the patch pipeline and its variants end after the work in flight that may use them (ADR 0002). Read at each tessellation pipeline's creation. Writes `MULLION-NATIVE-TESSELLATION on` the first time. Off until the GPU gate has run the tessellation tests and their controls with it on: upstream turned it on with no way back, and the runner can't run it | Every tessellated draw through the mesh pipeline that emulates the tessellator, as before upstream batch 4 |
| `MULLION_TEX_NO_COMPRESSION` | off (`1` turns it on) | No texture Mullion makes has Metal's lossless compression (`allowGPUOptimizedContents` NO), Direct3D 11's and 12's and Mullion's own: the tester's switch for the M4's compression bugs ([gpu-families.md](gpu-families.md)), d9mt's `D9MT_TEX_PFV=1`. The bridge reads it once per process and applies it to every texture descriptor and every heap size it gives (`src/winemetal/unix/texture_compression.h`), all but the three it makes and releases at once to ask the GPU what it does (vertex values, sampler reduction, sparse residency), and says so on stderr; `d3d12.dll` declares it for the header and the `textures` line. Costs memory bandwidth on every GPU | Metal's default: every texture made as before |
| `MULLION_TEX_MSAA_COMPRESSION` | `auto` | `0`: Direct3D 12's multisampled textures and their resolve targets are made without lossless compression, on every GPU. `auto`: so on a GPU before Apple10 (the family the bridge answers as, so `MULLION_GPU_FAMILY=9` takes it on an M5), Metal's default on Apple10. `1`: Metal's default. d9mt's fix for the M4's flickering 4x MSAA lines (d9mt 3145b30). Direct3D 12 doesn't say which texture a resolve writes: a resolve target is a single-sampled 2D texture of the type group, width and height of a multisampled texture the device made before it (`src/mullion/mullion_compression.hpp`). With it on, `GetResourceAllocationInfo` gives a single-sampled 2D texture room for both descriptors, as a multisampled texture made before the texture is placed turns it into a resolve target. Read as each Direct3D 12 device is made. `auto` since the GPU gate (private ticket 15) ran `d3d12_texture_compression` on the rented M1 ([gate.md](gate.md)). Anything else is `auto` | `1`: Metal's default for every texture, and each texture's field 0, as before |
| `MULLION_SHADER_DUMP_PATH` | unset | Upstream's variable, with a limit now. A folder: every shader of a `MULLION-SHADER` failure (below; not `cache-blob`, not `draw-skipped`) is written there as `<sha1>.dxbc`, each once, at most 32 a process, after which the line says `dumped=limit`. Upstream wrote only the shaders of a failed parse, conversion or Metal pipeline, and without a limit. With `MULLION_TRACE_SHADER=heavy` and no folder, `shaders/` next to the trace log, as upstream. `MULLION_SHADER_DUMP_ALL=1` still writes every shader, without a limit. With a folder, each pipeline keeps a copy of its shaders' bytes, one copy of each shader for the process, so that a pipeline whose Metal compile fails on a compile thread or at draw time, when the game may have freed its bytecode, is dumped too. Off by default: the files are the game's own shaders. SWTOR on Mac sets it only when I ask a player for them, to a folder its Collect Logs doesn't read, so they never go into a log bundle | Unset writes nothing, as upstream. No value brings back unlimited dumps of failures; `MULLION_SHADER_DUMP_ALL=1` writes every shader |
| `MULLION_D3D12_CHECK_RANGES` | off (`1` turns it on) | Checks the offsets, sizes, boxes and footprints a call gives against the resource they point into, and drops the call when one runs past it, with a `MULLION-RANGE` line the first time each check fires and a count in the `RANGE` section ([§ Ranges](#ranges)). Today `CopyBufferRegion` and `CopyTextureRegion` (private ticket 20, part 1), the views of `IASetIndexBuffer` and `IASetVertexBuffers`, which it binds as no view instead (part 2), and `CreateConstantBufferView`, which makes a null view instead, and `WriteBufferImmediate` (part 3); `ExecuteIndirect` (part 4); root CBVs, SRVs and UAVs, which shaders check against what their buffers have (part 5), and dynamic descriptor indices, which shaders clamp below the descriptors their heap has from the table's start (part 6), two compile flags (`SM50_SHADER_FLAG_CHECK_ROOT_RANGES`, `SM50_SHADER_FLAG_CHECK_DESCRIPTOR_INDICES`), so the shader cache keys on them; a shader's check that fails is counted on the GPU and read back at each `STATS` line (private ticket 33). Read once, when `d3d12core.dll` loads. Off until the GPU gate has run `d3d12_copy_ranges`, `d3d12_view_ranges`, `d3d12_cbv_ranges`, `d3d12_root_view_ranges`, `d3d12_descriptor_index_ranges`, `d3d12_indirect_ranges` and their controls on the rented M1 (private ticket 15), and the root views' cost is measured on an M5 Max | Upstream's: each call goes to Metal as given, after the one test of a flag |
| `MULLION_D3D12_RAYTRACING` (upstream) | Off for `swtor_RC2.exe`, on otherwise | Read once at the first OPTIONS5 query. A nonempty value wins (`0` disables, anything else enables), then `d3d12.raytracing` (True or False) in `MULLION_CONFIG`, then in `mullion.conf`, then the built-in profile, then True. The profile matches only that complete filename, case-insensitively, alone or after `/` or `\`. | Off reports no ray tracing and caps the feature level at 12_1. Set `1` to restore tier 1.1 and allow 12_2 where supported. |
| `d3d12.reportEmulatedFeatures` (`mullion.conf` or `MULLION_CONFIG`, upstream's option) | `True` in the fork (upstream: `False`) | The device reports the tiers of what its shaders emulate: conservative rasterization, variable rate shading, sampler feedback, programmed sample positions. Upstream's `2660559` turned them off by default, so a title takes its paths without them; the fork keeps what a title saw before the batch until a SWTOR session shows what the emulation costs | `False`, upstream's: reported as not supported |
| `d3d12.immediateMarkers` (the same) | `False` for `swtor_RC2.exe`, `True` otherwise in the fork (upstream: `False`) | `WriteBufferImmediate`'s `MARKER_IN` and `MARKER_OUT` values are written, which say how far the GPU got to an application reading them after a device removal. Upstream's `2660559` left them out by default; the fork keeps them, except in SWTOR's profile: each group of waiting markers ends the open render pass for a blit encoder, and the game only reads them for its own report after a device removal. Read once per Direct3D 12 device. `MULLION_CONFIG="d3d12.immediateMarkers=True"` writes them for SWTOR again | `False`, upstream's: only `DEFAULT` values are written |
| `d3d12.reportUMA` (the same) | `False` for `swtor_RC2.exe`, `True` otherwise | What `D3D12_FEATURE_ARCHITECTURE` and `D3D12_FEATURE_ARCHITECTURE1` answer for `UMA`. `CacheCoherentUMA` is `FALSE` either way. Told that the memory is unified, SWTOR's client keeps setting residency priorities, which Mullion ignores. `QueryVideoMemoryInfo` and the adapter's `DedicatedVideoMemory` give the same local memory with either value. Heap properties and their validation stay a UMA adapter's, so a program that makes custom heaps in `D3D12_MEMORY_POOL_L1` because of the answer is refused them. Read once per Direct3D 12 device. `MULLION_CONFIG="d3d12.reportUMA=True"` restores the answer for SWTOR | `True`: unified, as before and as upstream |

A test hook, not a switch, and only in a build with the tests (`-Denable_tests=true`): `MULLION_TEST_GPU_ERROR=<code>`
makes the bridge read every command buffer that completes as failed with that code of `MTLCommandBufferErrorDomain`,
its encoders a completed one, a faulted one labelled `test` and an affected one. It drives `MULLION-GPU-ERROR`, its
limit and the device's removal without a GPU fault; `tests/d3d12/d3d12_gpu_error.cpp` checks that the device is then
removed with `DXGI_ERROR_DEVICE_HUNG`. A release build doesn't have it.

## Log lines

| Line | When | Where it lands | Who reads it |
|---|---|---|---|
| `Mullion: session <version> (jdrly/mullion swtor-on-mac) d3d12 fl= metal4= shaderMetal= airconv= codegen=` | With `MULLION_SESSION_HEADER=1`, once per process, at the first `D3D12CreateDevice` on a Mullion adapter, a probe included, before its feature level is checked | `d3d12.log` (Wine's output, `wine.log` in the app), at `info` | The app's session report; me, first in every log |
| `MetalFX: scene … to … scale=… Metal …` | Scene scaler setup or a new size, not a resize to the same one | `d3d12.log` at `info` | Confirms dimensions and backend |
| `MetalFX: scene upscale active … to …` | First upscale encoded per scene color target after pairing or resize | `d3d12.log` at `info` | Confirms the queue encoded an upscale |
| `MetalFX: invalid MULLION_SWTOR_SCENE_SCALE, expected 0.50 to 0.95` | Once for an invalid setting | `d3d12.log` at `warn` | Explains disabled scaling |
| `MetalFX: no scene scaler, rendering at native resolution` | Scaler creation failed | `d3d12.log` at `warn` | Explains fallback |
| `MetalFX: presenting directly at native resolution` | Whole-frame scaling would be redundant | `d3d12.log` at `info` | Confirms direct presentation |
| `Mullion: discards=1` | Once at the first `DiscardResource` or `BeginRenderPass` with `MULLION_D3D12_DISCARDS=1` | `d3d12.log` at `info` | Me, to confirm discard handling is enabled |
| `Mullion: skipReadBarriers=1` | Once at the first unbundled `ResourceBarrier` with `MULLION_D3D12_SKIP_READ_BARRIERS=1` | `d3d12.log` at `info` | Confirms the optimization is enabled |
| `Mullion: d3d12.raytracing=False` | Once when the profile or user configuration disables ray tracing. An explicit feature variable bypasses this line. The earlier `Found built-in config:` lists profile defaults before overrides. | `d3d12.log` at `info` | Me, to check which capability report the game got |
| `Mullion: d3d12.immediateMarkers=False` | Once per Direct3D 12 device when the profile or user configuration turns the markers off | `d3d12.log` at `info` | Me, to know the session wrote no markers |
| `Mullion: d3d12.reportUMA=False` | Once per Direct3D 12 device when the profile or user configuration reports memory that is not unified | `d3d12.log` at `info` | Me, to know which answer the game got |
| `Mullion: mac macOS= build= gpu="" family= masked= ram= workingSet= arch= supportsPlacementSparse=` | With the session line | The same | The same |
| `Mullion: switches <NAME=value …>` or `none` | With the session line | The same | The same |
| `Mullion: env <NAME=value …>` or `none` | With the session line | The same | The same |
| `Mullion: cache shaders= entries= sizeMiB=` | With the session line | The same | The same |
| `Mullion: cacheOpen shaders= codegen= build= entries= sizeMiB= droppedTables= droppedShards= droppedMiB=` | When a process opens a shader cache, once per Metal version and DLL: on a compile thread at device creation with `MULLION_D3D12_ASYNC_ARCHIVE=1`, at its first pipeline, or with `MULLION_SESSION_HEADER=1` just before the header, which opens it. `shaders` this identity's file (`shaders_<metal>.v<tag>.db`), `droppedTables` and `droppedMiB` the other identities' tables and files it removed with their archives. Whatever the switches | `d3d12.log` (`d3d11.log` for Direct3D 11), at `info` | Me: which cache, which codegen id, and what an update dropped ([caches.md](caches.md)) |
| `Mullion: queueResidency=1` | Once per Direct3D 12 device when queued residency is enabled (via `MULLION_D3D12_QUEUE_RESIDENCY=1`, configuration, or the `swtor_RC2.exe` profile), before its first residency commit | `d3d12.log`, at `info` | Me, to identify runs with queued additions |
| `Mullion: asyncArchive=1` | Once for each initialized Direct3D 12 device when async archive is enabled (via `MULLION_D3D12_ASYNC_ARCHIVE=1`, configuration, or the `swtor_RC2.exe` profile), the shader cache enabled and Metal capture disabled | `d3d12.log`, at `info` | Me, to identify runs with off-lock writes |
| `Mullion: guard staticRanges=1` | The first Direct3D 12 device made with `MULLION_D3D12_GUARD_STATIC_RANGES=1`, once per process | `d3d12.log` (Wine's output, `wine.log` in the app), at `info` | Me: the session's shaders check static ranges' buffers |
| `Mullion: textures compression= msaa= msaaSwitch= apple10=` | Always, as each Direct3D 12 device is made: `compression` `off` with `MULLION_TEX_NO_COMPRESSION=1`, else `metal`; `msaa` what multisampled textures and resolve targets get (`off` also under the first); `msaaSwitch` `MULLION_TEX_MSAA_COMPRESSION`'s value; `apple10` the bridge's answer for Apple10 | `d3d12.log` (Wine's output, `wine.log` in the app), at `info` | Me: whether the M4's compression fix was on |
| `Mullion: texture uncompressed rule= samples= size= format=` | The first texture each rule makes uncompressed on a device: `rule` `msaa` or `resolve`, `samples` the count Metal makes it with (4 for the paired 8x before Apple10), `size` width x height, `format` its `DXGI_FORMAT` number | The same | Me: an `msaa` line without a `resolve` line means the game's resolve target wasn't found (the rule's limits, [gpu-families.md](gpu-families.md)) |
| `mullion: metal4 parts=reused` | With `MULLION_METAL4_REUSE_PARTS=1`, once per process, the first time a Metal 4 command buffer takes the residency set and argument tables a done one of its queue left | The process's stderr (`wine.log` in the app): the bridge writes it, as its other `mullion:` lines | Me: the session's Metal 4 command buffers reused their parts |
| `MULLION-NATIVE-TESSELLATION on tessellator=<metal\|compute>` | With `MULLION_D3D12_NATIVE_TESSELLATION=1`, once per process, at the first tessellation pipeline that draws natively: `metal` Metal's tessellator (Metal 3), `compute` the compute tessellator (Metal 4) | `d3d12.log` (`wine.log`), at `info` | Me: the session tessellated natively, and how |
| `MULLION-NATIVE-TESSELLATION mesh pipeline=<sha1 …>` | With `MULLION_D3D12_NATIVE_TESSELLATION=1`, once per process, at the first tessellation pipeline whose tessellator functions (the hull and domain functions, or the Metal 4 patch pixel shader) didn't convert, which keeps the mesh pipeline; the pipeline's shaders by SHA-1. Each conversion that failed has its own `MULLION-SHADER step=convert` line, and counts in `MULLION-SHADER-TOTALS` although the pipeline was made | The same, at `warn` | Me: a shader the native path can't take |
| `mullion: textures compression=off` | With `MULLION_TEX_NO_COMPRESSION=1`, once per process, as the bridge loads: Direct3D 11's processes too | The process's stderr (`wine.log` in the app): the bridge writes it | Me: no texture of the session was compressed |
| `mullion: a row-major transform on a GPU without them (Apple9), not transposed` | Never, unless a caller hands the bridge an acceleration structure geometry with a row-major transform on a GPU before Apple9 (M1-M2), which Direct3D 12's builds don't: they build from column-major copies (`d3d12_command_list.cpp`). The bridge then ends the process, as Metal's validation would (private ticket 40) | The process's stderr (`wine.log` in the app): the bridge writes it | Me: a Mullion bug, a build path that skipped the transposition |
| `Mullion: layer wait=0` | The first swap chain made with `MULLION_LAYER_WAIT=0`, once per process | `d3d12.log` (Wine's output, `wine.log` in the app), at `info` | Me: the session's presents didn't wait for the main thread |
| `Mullion: present thread=0` | The first swap chain made with `MULLION_PRESENT_THREAD=0`, once per process | `d3d12.log` (Wine's output, `wine.log` in the app), at `info` | Me: the session's presents took their drawables on the commit thread |
| `Mullion: display sync=1` | The first swap chain whose layer `MULLION_DISPLAY_SYNC=1` turned display sync on, once per process | `d3d12.log` (`wine.log`), at `info` | Me: the session's presents waited for the display |
| `Mullion: directPresent=1` | Once per process at the first eligible swap chain with direct present enabled | `d3d12.log` at `info` | Me, to identify the enabled arm. A frame can still fall back to the mailbox |
| `Mullion: present thread=1` | The first Direct3D 12 present that takes its drawable on a presenter's thread, once per process | The same | Me: the session presented through the presenter's thread |
| `Mullion: present dropped=<n> since=<ms> drawableMs=<ms> at=<HH:MM:SS.mmm>` | With `MULLION_PRESENT_THREAD=1`, when frames were dropped: those the presenter's thread didn't show because a newer one completed first, or that had no drawable. At most once a second: the frames dropped since `since` ms before the line (from the start of the wait the first of them was lost in), and the longest wait for a drawable among them, in whole ms ([§ The presenter's thread](#the-presenters-thread)) | `d3d12.log` (`wine.log`), at `info` | Me: what a Space switch cost in frames |
| `Mullion: present pacing interval=<n> game=<n> forced=<n\|no> refreshHz=<x.x\|unknown> capFps=<n> afterMs=<x.x> timerFps=<n> pace=<duration\|wait> periodMs=<x.x> displaySync=<0\|1> at=<HH:MM:SS.mmm> [changes=<n>]` | Always, at a Direct3D 12 swap chain's first present and at a present whose fields differ from the one before, at most once a second per swap chain. `interval` the one in effect, `game` the one the game passed, `forced` `MULLION_SYNC_INTERVAL`'s, `refreshHz` the display's refresh rate as the swap chain read it (`unknown` when it wasn't read), which paces only without a cap, `capFps` `d3d12.preferredMaxFrameRate` (`0` for none), which paces in its place when set, `afterMs` the minimum duration handed to Metal (`0.0` with `pace=wait`), `timerFps` `MULLION_FPS_CAP` (`0` for none; while it is set, `capFps` paces nothing), `pace` `MULLION_PACE`, `periodMs` the least time the game's thread keeps between two presents' deadlines (`0.0` for no wait), `displaySync` whether the layer's display sync is on. A change within a second of the last line is held; the first present a second after that line writes it with `changes=`, the changes it stands for ([§ Present pacing](#present-pacing)) | `d3d12.log` (`wine.log`), at `info` | Me: which interval and pacing a session presented with |
| `mullion: layer mainThreadWaitMs=<N> applied=no` | A change to a layer has waited 1 s, 5 s and 30 s without the main thread applying one: once at each, with either value of `MULLION_LAYER_WAIT`. `<N>`: ms since the main thread last applied a change, or was sent one with none waiting | The process's stderr (`wine.log` in the app), not `MULLION_LOG_PATH`: the bridge's watch thread writes it | Me, on a freeze: the main thread stopped answering |
| `mullion: layer mainThreadWaitMs=<N> applied=yes` | The main thread applies a change after an `applied=no` line | The same, from the main thread | The same |
| `MtlPresenter: <HH:MM:SS.mmm> visibility 0x<before> -> 0x<now> visible= activeSpace= miniaturized= active= why= [[n earlier lines suppressed]]` | Always, each time the game window's visibility changes: hidden, shown, another Space, the Dock ([§ The window lines](#the-window-lines)). At most 30 lines in 10 s with the line below | The process's stderr (`wine.log` in the app): the bridge writes it from the main thread, as the change happens | The app's session report, which reads d9mt's line of that name for its hidden seconds and its `--mark`; me, on a freeze after Cmd-Tab or a Space switch |
| `mullion: window at= active= visibility=0x<now> why= [[n earlier lines suppressed]]` | Always, each time the app becomes active or stops being active while the window's visibility stays as it was | The same | Me: the last activation change before a freeze |
| `mullion: nextDrawable blocked <ms> ms got=<0\|1> visibility=0x<flags>\|unknown at=<HH:MM:SS.mmm> [[n earlier lines suppressed]]` | Always, each time the Mac's `-[CAMetalLayer nextDrawable]` takes 50 ms or more, Direct3D 11's and 12's presents alike ([§ The nextDrawable line](#the-nextdrawable-line)). At most 30 lines in 10 s, a limit of its own | The process's stderr (`wine.log` in the app): the bridge writes it from the thread that took the drawable, as the call returns | Me: a frame or a fence late because the Mac held the drawable, as at a switch to another Space |
| `STATS t= fps= ms=avg/p99/max slow33= slow50= \| cb= rp= cp= draws= \| sh= pso= wait=n/ms cache=hits/misses \| allocMiB= \| mainWaitMaxMs= \| at=` | With `MULLION_STATS=1`, at the Present that ends each second of presenting; none for a second without a Present | `d3d12.log` (`wine.log`), at `warn` | The app's session report, which reads d9mt's line of that name; me |
| `<NAME> k=v …` | Right after `STATS`, one line for each registered section that has something to say | The same | The tickets that register one |
| `TRANSFER presents= …` | After `STATS` with `MULLION_STATS=1` when the window has copies, discards, render pass endings or presenter activity ([fields below](#transfer)) | The same | Me, to weigh avoiding a copy or preserving less of a render target |
| `CACHE rejected=` | The `STATS` section of a window in which Metal refused stored shaders, each then deleted from the cache and converted again | The same | Me: a damaged cache, or one a macOS update made stale |
| `RESETINFLIGHT resets= lists=` | The `STATS` section of a window in which a command allocator was `Reset` with lists recorded from it still queued or on the GPU: those `Reset`s, and the lists they handed to the queues ([ADR 0002](adr/0002-gpu-objects-live-until-the-gpu-is-done.md)) | The same | Me: how often the game resets an allocator in flight |
| `ARCHIVEDRAW made= missed= ms=` | The `STATS` section of a window in which pipelines the program's pipeline archive was recorded to hold were made at their first draw, on the thread that records it (upstream's `055ab02`, batch 4): `made` those pipelines, `missed` those of them the archive didn't have after all (an unreadable shard, a pipeline Metal didn't add), which Metal then compiled there, `ms` the time the draws waited for them. Before `055ab02` they were compiled ahead on the compile threads (private ticket 58) | The same | Me: what making archived pipelines at their first draw costs a session |
| `HITCH frame= dtMs= inDriverMs= (pct%) \| <category>=n/ms … or none \| queue: gpuMs= encodeMs= drawableMs= behind= [unsettled=] [\| offPresent: <category>=n/ms …] \| at=` | With `MULLION_STATS=1`, at the Present that ends a frame of `MULLION_HITCH_MS` or longer, before that second's `STATS` line | `d3d12.log` (`wine.log`), at `warn` | The app's session report (its ticket 13 reads `inDriverMs` and `pipelineWait`); me, after a stutter |
| `COMPILE frame= dtMs= shaders=n/ms psos=n/ms renderWait=n/ms cache=hits/misses queued=` | With `MULLION_STATS=1`, at the Present that ends a frame in which a shader was converted, a Metal pipeline compiled or a draw waited, or that took 33.4 ms or more; right after its `HITCH` line | The same, at `warn` with a `HITCH` line, else `info` | The app's session report, which reads d9mt's line of that name |
| `MULLION-PIPELINE at= kind= ms= late= variant= name= [[n earlier lines suppressed]]` | Always, for each pipeline made that took 20 ms or more, or was made after the first Present, at most 30 lines in 10 s. Replaces `D3D12 pipeline made: <kind>; <name>; <ms> ms`, which only `MULLION_D3D12_GPU_ERRORS` wrote, and only for late pipelines | `d3d12.log` (`wine.log`), at `info` | Me, after a stutter: which pipeline, and which variant |
| `MULLION-PIPELINE-TOTALS late= ms= longestMs=` | With `MULLION_D3D12_GPU_ERRORS`, at each queue's release: the pipelines made after the first Present, their total and longest ms. Replaces `D3D12 pipeline totals: …` | The same | Me |
| `D3D12Texture: a new depth stencil texture could not be zeroed` | The GPU failed the clear that starts a new committed depth stencil texture as zeros. Creation goes on, and the texture's first contents are undefined. | `d3d12.log` (`wine.log`), at `warn` | Me: UI drawn outside its mask, or missing, in that session |
| `CreatePipelineState: conflicting depth-stencil subobject types` | A pipeline stream specifies more than one depth-stencil variant. Creation returns `E_INVALIDARG`. | `d3d12.log` at `err` | The caller diagnosing an invalid stream |
| `MULLION-SHADER at= step= stage= sha1= kind= dumped= \| <text> [[n earlier lines suppressed]]` | Always, for each shader or pipeline that fails, at the step it fails at (below), at most 30 lines in 10 s together with `draw-skipped`. Replaces `Failed to initialize shader <sha1>`, `Failed to compile <name>`, `Failed to load <name>`, `Failed to load library shader <name>`, `Failed to create [geometry \| mesh shader \| tessellation \| attachment \| compute] PSO of shader(s) <name>` and `pipeline <name>: the variant that emulates its samplers failed`, and says the refusals that only `FAIL(E_INVALIDARG)`'s warning said before | `d3d12.log` (`wine.log`), at `err`; `step=cache-blob` at `warn` | Me: which shader failed, where, and which file reproduces it |
| `MULLION-SHADER at= step=draw-skipped stage=- sha1= kind= skipped= [[n earlier lines suppressed]]` | Always, once per pipeline, at the first draw or dispatch dropped for want of a Metal pipeline: its compile failed on a compile thread after `CreatePipelineState` returned `S_OK`, a variant failed at draw time, or the draw's topology is one the pipeline can't draw | The same, at `warn` | Me: a missing object has a reason |
| `MULLION-SHADER-TOTALS failed= byStep= skippedDraws= dumped=` | Always, when a Direct3D 12 device is destroyed: the process's so far | The same, at `info` | Me, after a session: `failed=0 byStep=none skippedDraws=0` says every shader converted |
| `MULLION-GPU-ERROR at= queue= cmdbuf= frame= error=Name(code) [domain=] first= gpu= encoders= [#i state 'label' …] [+k more] \| <Metal's text> [[n earlier lines suppressed]]` | Always, for each command buffer the GPU failed, at most 30 lines in 10 s. Replaces Direct3D 12's `Device error: queue <pointer>, command buffer <n>: …` and its `fails too` lines in the trace log | `d3d12.log`, at `err`, whatever `MULLION_LOG_LEVEL` is short of `none`; the trace log too while one is open | The app's session report; me, after a GPU fault |
| `MULLION-DEVICE-REMOVED at= reason=Name(0x…) cause= frame= flight=` | Always, once per device, by the call that removes it, after the flight dump. Replaces `A 64-bit atomic gave up waiting for its lock; removing the device` | `d3d12.log`, at `err`, whatever `MULLION_LOG_LEVEL` is short of `none` | The app's session report; me, when the game quits with `DXGI_ERROR_DEVICE_*` |
| `MULLION-GPU-HUNG at= queue= cmdbuf= waitedMs= status=name(n) encoders=r/c/b present= flight=` | Always, once for a command buffer the queue has waited on for 10 s (2 s, or `MULLION_TRACE_GPU_HANG_MS`, with `MULLION_TRACE_GPU`), after the flight dump. Mullion goes on waiting and the device stays. Replaces `command buffer <n> of queue <pointer> has not completed for …` | `d3d12.log`, at `warn` | The same, on a freeze |
| `MULLION-LATE-FENCE-PENDING: at= wait=ms queue= metal= ordinal= signal= value= seq= phase= gate= submit= commit= dropped= [[n earlier lines suppressed]]` | Once at most per unresolved signal over an explicit positive threshold. Same rate limit as completions with an independent budget. See [pending signals](#pending-fence-signals) | `d3d12.log` (`wine.log`), at `warn` | Me: a fence that might never complete |
| `MULLION-LATE-FENCE: at= wait=ms queue= metal= seq= pending= compiling= [[n earlier lines suppressed]]` | When `MULLION_LATE_FENCE_MS` is non-zero (default `150`) and a Direct3D 12 queue `Signal` takes longer than that many whole ms to reach its fence value, on both Metal 3 and Metal 4 paths. `wait` elapsed wall time from `Signal` to completion in whole ms; `queue` queue kind (`direct`, `compute`, `copy`, `bundle`, `other`); `metal` `3` or `4`; `seq` command buffer sequence waited on; `pending` in-flight command buffers plus held queue work (larger of `Signal` registration and completion); `compiling` pipeline compiles active at `Signal` or started before completion. Rate-limited per process to 30 lines in 10 s, with notable waits (at least 2x the longest wait already logged in the current window) breaking through | `d3d12.log` (`wine.log`), at `warn` | Me: slow queue syncs well below `MULLION-GPU-HUNG`'s 10 s watch |
| `MULLION-FEATURE-LEVEL asked= reaches= tiledResourcesTier= macOS=` | Always, each time `D3D12CreateDevice` refuses the feature level asked for. Replaces `D3D12CreateDevice: feature level <n> is not supported` | `d3d12.log`, at `warn` | The same, when the game won't start |
| `MULLION-BUNDLE-DROPPED call=<name> frame=<presents>` | Once per process for each method Direct3D 12 forbids on a bundle. The call is dropped before recording or changing state. `call` names the method and `frame` counts Presents so far | `d3d12.log` (`wine.log`), at `warn` | Me, to identify invalid bundle calls |
| `MULLION-RESET-IN-FLIGHT at= type= lists= frame= allocator=` | Always, the first time each command allocator is `Reset` while lists recorded from it are still queued or on the GPU, which Direct3D forbids: `type` the allocator's list type (`direct`, `bundle`, `compute`, `copy`), `lists` its lists not completed, `frame` the process's Presents so far, `allocator` the allocators of the process reset in flight, this one included. The `Reset` hands the lists' recording to the queues, which keep it until their work has completed (upstream's, since batch 3). Replaces upstream's `CommandAllocator: Reset while N of its submitted lists have not completed`, written at `err` for every such `Reset` | `d3d12.log` (`wine.log`), at `warn` | Me: the game resets allocators in flight, and from which frame |
| `mullion: flight record of <reason> in <executable>.flight` | Each flight dump the process writes: its first 8, whatever their reason, and after them only the first of each reason it hasn't dumped yet (`src/winemetal/unix/flight_cap.h`, private ticket 55). A dump the file can't take (the folder can't be written) counts for nothing. Upstream's file took every dump, a few MB each: false `MULLION-GPU-HUNG` reports a few ms apart wrote 4.4 GB in a minute on the rented M1. So a removed device and the exit after a run of stuck command buffers are still dumped, and the file holds at most 8 dumps and one of each other reason, as many MB as that is. No switch: no value brings back unlimited dumps, as with `MULLION_SHADER_DUMP_PATH`'s 32. The file's name only: the folder is `MULLION_DIAG_PATH`, or `~/Library/Logs/Mullion` | The process's stderr (`wine.log`): the bridge writes it | Me: which dump to open |
| `mullion: flight record of <reason> not written: <executable>.flight has <n> dumps, and takes only a reason not dumped yet now` | Once a process, for the first dump the cap above leaves out. Later ones say nothing, and a `MULLION-GPU-HUNG` or `MULLION-DEVICE-REMOVED` line whose dump is left out says `flight=none` | The process's stderr (`wine.log`): the bridge writes it | Me: the file stopped taking dumps of that reason, and from when |
| `MULLION-ALLOCATION-REFUSED` | Once per process on the first refusal by `MULLION_D3D12_LIMIT_ALLOCATIONS`, including a size that cannot be represented or a timestamp vector over its cap | `d3d12.log` (`wine.log`), at `warn` | Me, checking why creation returned `E_OUTOFMEMORY` |
| `DIAG MEM frame= allocatedMiB= footprintMiB= footprintPeakMiB= budgetMiB= usageMiB= workingSetMiB= \| system: swapMiB= compressedMiB= freeMiB= pageouts= swapouts= \| heaps=n/MiB \| at=` | With `MULLION_MEMSTATS` on, at the first Present after each sample of the bridge's memory sampler; none while nothing presents | `d3d12.log` (`wine.log`), at `warn` | The app's session report, which reads d9mt's line of that name (`frame`, `allocatedMiB`); me, when a session degrades |
| `MULLION-MEMORY-PRESSURE at= swapMiB= footprintMiB= ramMiB=` | Always, once per process, at the first Present after the first sample in which the Mac swapped out while the process's footprint was over half its RAM, with that sample's numbers and time | The same, at `warn` | Me, on "it got slow after an hour" from an 8 or 16 GB Mac |
| `MULLION-RANGE call= what= given= limit= action=dropped` | With `MULLION_D3D12_CHECK_RANGES=1`, the first time each check drops a call or a view, or binds a root view as the null buffer, once per process ([§ Ranges](#ranges)) | `d3d12.log` (`wine.log`), at `warn` | Me: a call the game made with numbers past its resource |
| `MULLION-RANGE call=Shader what= given= action=checked` | With `MULLION_D3D12_GUARD_STATIC_RANGES=1` or `MULLION_D3D12_CHECK_RANGES=1`, the first time the device reads that shaders failed a check of a kind (`staticRange`, `rootView`, `descriptorIndex`): at a `STATS` line, or when the device ends. Once per kind per process ([§ Ranges](#ranges)) | `d3d12.log` (`wine.log`), at `warn` | Me: the game reached past a view where only the GPU could see it |
| `RANGE <Call>=n …` | With `MULLION_STATS=1` and `MULLION_D3D12_CHECK_RANGES=1` or `MULLION_D3D12_GUARD_STATIC_RANGES=1`, a section after `STATS` for a window in which a check dropped a call, or shaders counted a failed check (`Shader<Kind>`): how many, by call | `d3d12.log` (`wine.log`), at `warn` | Me: how often, which the `MULLION-RANGE` line doesn't say |

### MetalFX scene and swap chain scaling

Keep the game at native resolution. For example, `MULLION_SWTOR_SCENE_SCALE=0.75` at 3840 × 2160 gives
`MetalFX: scene 2880x1620 to 3840x2160 scale=0.75 Metal 4` at setup and each new size (Metal 3 with
`MULLION_D3D12_METAL4=0`). The device reads the setting once. An invalid value warns once with
`MetalFX: invalid MULLION_SWTOR_SCENE_SCALE, expected 0.50 to 0.95` and leaves scaling off. A scaler creation
failure reports `MetalFX: no scene scaler, rendering at native resolution`.

This experiment assumes a single swap chain of at least 1280 × 720, a matching committed single-sample RGBA8
color target and a D24S8 or D32FS8 depth target, each with one mip. Both can be typeless. MetalFX requires
RGBA8 UNORM input and output, so sRGB and other non-UNORM render views stay native, and once a swap chain is
registered only color render targets created at its current size receive `ShaderWrite` (recreate scene color
render targets after `ResizeBuffers` so they scale at the new resolution). The first encoded upscale
for each paired color target logs `MetalFX: scene upscale active 2880x1620 to 3840x2160` in the example above.
Scaled dimensions round to even pixels. A full color clear
or depth-enabled draw marks scene work. Stencil alone and partial color clears keep UI native. Offscreen passes keep the native depth
allocation, including when it is larger than the screen. Check maps, previews and Alt+Z after changing resolution.

The independent whole-frame option `MULLION_METALFX_SPATIAL_SWAPCHAIN=1` skips the output texture and scaler
when neither output dimension exceeds the back buffer's. It logs `MetalFX: presenting directly at native resolution`.
At lower game resolutions that option can still upscale the UI along with the scene.

### The session header

What a session ran with, in five lines written together, at `info`, with `MULLION_SESSION_HEADER=1`. Without it (the
default), or with `MULLION_LOG_LEVEL=warn` or above, nothing is written or read for them.
[`tests/swtor/fixtures/session.log`](../../tests/swtor/fixtures/session.log) is a sample;
`host_session` fails when the formatter stops writing it, and the app's session report tests copy it. The field names
and their order are the contract: a field is added at the end of its line, and a renamed or moved field changes the
fixture in the same pull request.

- `session`: `MULLION_VERSION` (`git describe` of the build); the API; `fl` the device's feature level; `metal4` `on`,
  `off` (`MULLION_D3D12_METAL4=0`) or `unsupported` (no Metal 4 family); `shaderMetal` the Metal version shaders are
  converted for (310, 320, 400); `airconv` `AIRCONV_VERSION`; `codegen` the first 12 hex digits of the converter's codegen
  id, which keys the shader cache ([caches.md](caches.md)).
- `mac`: `macOS` the version; `build` the macOS build (`kern.osversion`); `gpu` Metal's device name; `family` the
  GPU's own newest Apple family, past `MULLION_GPU_FAMILY`; `masked` the family the bridge answers as when
  `MULLION_GPU_FAMILY` is set, else `no`; `ram` and `workingSet` (the device's recommended maximum) in MiB; `arch` the
  DLL's architecture, `-rosetta` when the process is translated; `supportsPlacementSparse` 1 or 0, the bridge's
  answer (0 below macOS 26.4).
- `switches`: every switch declared in `d3d12.dll`, by name, with its value now: a bool as `on` or `off`, a number as
  its digits.
- `env`: every `MULLION_*`, `DXMT_*` and `MTL_*` variable set (names of letters, digits and `_`), by name.
- `cache`: the shader cache's file below the user's cache directory (`off` with `MULLION_SHADER_CACHE=0`); `entries`
  the rows of this codegen id's table, which the header gets by opening the cache as the first pipeline would: the
  bridge counts them as a writer, under the writers' lock, when the cache opens (`WMTCachePrepare`), so no other
  process writes during the count (`n/a` when it couldn't); and the file's size in MiB (0 without it), from a
  `stat`.

`build`, `family`, `masked`, `ram`, `arch`'s `-rosetta` and the cache's size come from the bridge
(`WMTGetSessionFacts`), which only reads: it keeps no state and makes no Metal object. A value it can't read is `n/a`.

### Pending fence signals

Each queue with fence logging enabled has a worker that writes the lines. Completion records keep the time the
signal finished. The worker drains up to 64 queued completions at teardown. If that buffer fills, the next accepted
completion includes the overflow in its suppression count.

With an explicit positive threshold the worker also checks signals that haven't returned from `Signaled`. A queue
tracks up to 64 at once, keeps older entries on overflow and counts missed registrations in `dropped` since queue
creation. Completion logging still covers those signals. The worker sleeps until a deadline or a notification.
A signal can finish before the worker samples it, or after sampling but before the line reaches the file.

- `at` is local time and `wait` runs from before the queue can hold the signal. `signal` identifies this call within
  the queue, even when fence values (`value`) repeat.
- `phase` follows the signal through `hold`, `commit-lock` (waiting for the lock), `gate` (Metal 4 after acquisition),
  `expect` (registering or waiting for retirement) and `signaling` (running the callback). After lock acquisition,
  `seq` gives the target, otherwise `-`. Compare `queue`, `metal`, `seq` and time with a later completion, or
  `ordinal` and `seq` with the device's queue number and command buffer in a GPU error or hang. Several signals can
  share a target.
- `gate=1` means the completion thread is waiting on a closed gate. `submit` samples the queue's current submission
  (`idle`, `slot`, `encode`, `commit`, `gate`, `settle` or `mapping`). `commit` samples the gate's work (`idle` or
  `metal`). Either can show `residency-lock` or `residency-dirty` during a residency update. These independent samples
  give context and can include later work.

### The GPU error line

One line for each command buffer the GPU failed, written by the queue that committed it before the device is
removed. [`tests/swtor/fixtures/session.log`](../../tests/swtor/fixtures/session.log) has a sample, which
`host_gpu_error` formats from fixed values; the field names and their order are the contract, as for the header.

- `at`: the local time, `HH:MM:SS.mmm`: the time of day of macOS's unified log, so the line can be matched with the
  `IOGPUMetalError` lines of the app's `gpu-errors.txt` and with Apple's `gpuEvent-*.ips` of that minute.
- `queue`: the queue's number among its device's, from 1, in the order they were made. `cmdbuf`: the queue's own number
  of the command buffer. `frame`: the process's Presents so far.
- `error`: the error's name and Metal's code. The names are the bridge's table of Metal's constants
  (`MTLCommandBufferError`: Internal, Timeout, PageFault, AccessRevoked, NotPermitted, OutOfMemory, InvalidResource,
  Memoryless, StackOverflow; `MTL4CommandQueueError`: Timeout, NotPermitted, OutOfMemory, DeviceRemoved, AccessRevoked,
  Internal); a code the table doesn't know is `Unknown(<code>)`. `domain` only for an error of neither domain.
- `first`: `yes` for the device's first. Metal fails the command buffers after a fault too (`no`): the first is the
  one to read, but one Metal calls an innocent victim of a GPU recovery leaves the one at fault to another command buffer.
- `gpu`: Metal's GPU start and end of the command buffer, in milliseconds of the Mac's uptime clock; `n/a` when Metal
  gave none.
- `encoders`: how many encoders Metal's error lists, then each that didn't complete (`affected`, `pending`,
  `faulted`), by its place from 0 and its label, at most 8, and `+k more`. `n/a` without
  `MULLION_GPU_ERROR_DETAIL=1`, which asks Metal for the list. Metal 4's command buffers have no such option, so on
  Metal 4 the list is whatever Metal's error has (not seen yet on a Mac).
- A label, with `MULLION_GPU_ERROR_DETAIL=1`, is the pass's kind (`render`, `clear`, `compute`, `blit`,
  `acceleration`, and the driver's own `indirect`, `indirect copy`, `upscale`, `timestamps`, `later`, `present copy`,
  `frame dump`, `ResolvePass`), its first pipeline by the first 8 hexadecimal digits of each of its shaders' SHA-1 (as
  `MULLION_SHADER_DUMP_PATH` names them), joined by `+`, and a render or clear pass's targets,
  ` rt0=1920x1080 RGBA8 "SceneColor" ds=1920x1080 D32F`, with the name the game gave the resource (`SetName`) when it
  gave one. The line cuts each label to 40 bytes, and a `'` in it prints as `"`. Metal's label keeps up to 120 bytes.
  The upscaler's and the presenter's own encoders, outside the queue, have no label.
- After ` | `: Metal's own text (`localizedDescription`), printable ASCII, at most 200 bytes, an address of 6
  hexadecimal digits or more as `0x?`.
- What comes from outside (Metal's text, a label, a domain) keeps the rules below: a word with `/` or `\` in it, or
  starting with `~`, prints as `(a path)` (a `file:` URL too), and a field that has the user's or the computer's name in
  it, by the session header's rule, as `(a name)`.
- `[<n> earlier lines suppressed]`: the limit, 30 lines in 10 s for the process, left out that many since the last line.

What it can't say: Metal's error has no faulting address, so the line names the pass and what the pass was built to
draw into, not the buffer a shader read out of bounds. Apple's `gpuEvent-*.ips` report names the fault's kind, and the
app's Collect Logs already picks those up.

Rules every fork log line keeps, this header first:

- `key=value` fields with a space before each key, and no line of 900 bytes or more, so Wine (1018 bytes) never splits
  one. A longer line goes on as `Mullion: <line>+ …` from the field that doesn't fit.
- No absolute host path, user name or home folder. A value from outside Mullion (a variable's, a switch's string)
  follows the app's rule for its own header: one with `/` or `\` prints as `(a path)`, the rest keeps only
  `A-Za-z0-9,.;:_+=-`, cut to 80 characters. The cache's directory prints relative to the user's cache directory,
  and as `(a path)` when `MULLION_SHADER_CACHE_PATH` makes it absolute.
- No user's or computer's name. A value with one in it, in any case, prints as `(a name)`, and a variable whose name
  has one isn't listed. The names are the environment's `USER`, `LOGNAME`, `USERNAME`, `COMPUTERNAME` and `HOSTNAME`
  and the last folder of `HOME` and `USERPROFILE`, their names in any case as Windows reads them; one of 2 or 3
  characters counts only as a whole word, as in the app's leak check. The Mac's full name and other names the app redacts aren't known here: the app's log bundle
  still redacts them.
- No field named `session`, `token`, `account`, `user`, `user_name` or `email`: the app's log bundle blanks such a
  value and drops a file that still names the user. The header's first word is `session` and a space, never
  `session=`.
- One write per line, and a header-only formatter with a host test whose control was seen failing.

### The STATS line

d9mt's `STATS` line in Mullion: one second of presenting, at `warn` so it shows at the app's normal level, from the
thread that presents. The app's session report reads it unchanged: frame rate, frame-time tail, slow frames, compiles,
compile waits, the memory peak, passes and draws. [`tests/swtor/fixtures/session.log`](../../tests/swtor/fixtures/session.log)
has sixty seconds of it; `host_stats` fails when the window stops writing them, and the app's report prints frame
rows from them.

| Field | What it is |
|---|---|
| `t` | Seconds since the first Present the line counts |
| `fps` | Presents of the window per second of it. A window ends at the first Present a second or more after it began, so a gap of 3 s is one window with its own `t` |
| `ms` | The window's Present-to-Present intervals: average, 99th percentile and longest, in ms. The 99th percentile is d9mt's: the interval at index `n × 0.99` of the window's sorted intervals, so at 100 frames a second or fewer it is the longest |
| `slow33`, `slow50` | The window's intervals longer than 33.4 ms and 50 ms (d9mt's thresholds) |
| `cb` | Per Present: command buffers the queues committed |
| `rp`, `cp` | Per Present: render passes (draw passes and clears) and compute passes in them, as the driver records them (Metal 4 may merge some) |
| `draws` | Per Present: `DrawInstanced` and `DrawIndexedInstanced` calls of the command lists executed, each time a list runs. `ExecuteIndirect` and mesh draws aren't counted |
| `sh` | Shaders of graphics and compute pipelines converted in the window (a shader cache miss, or the cache off). Ray tracing libraries aren't counted |
| `pso` | Metal pipelines compiled in the window: every one with the cache off, else the ones the program's pipeline archive didn't have |
| `wait` | Draws and dispatches that waited for their pipeline to be made, and the total ms they waited |
| `cache` | Shader cache lookups that found the shader / that didn't (and converted it). Shaders reused in the process aren't lookups |
| `allocMiB` | Metal's `currentAllocatedSize` at the line, in MiB |
| `mainWaitMaxMs` | The longest wait of a layer change for the main thread in the window, in whole ms, a change still waiting counted with its wait so far, as the `mainThreadWaitMs` lines count it: from the change's send, or from the main thread's last applied change when another was ahead of it. 0 when no change waited (a present changes its layer only when its size, format or colour space changes). The bridge keeps the maximum in `src/winemetal/unix/layer.c` and the line takes it once a second with the bridge's call 217 from 0 (`WMTMainThreadWaitMax`), which only reads it and starts it again from 0. `n/a` when the bridge didn't answer. With either value of `MULLION_LAYER_WAIT`; with `1` a present that waits doesn't write its line until the main thread answers (private ticket 26) |
| `at` | The local time of the line, `HH:MM:SS.mmm` |

The names up to `slow50`, and `sh`, `pso`, `wait` and `allocMiB`, are the report's and are never renamed. A new group
goes after a ` | `, before ` | at=`. A module's own numbers don't widen the line: it registers a section
(`stats::SectionRegistrar` in [`mullion_stats.hpp`](../../src/mullion/mullion_stats.hpp)), and each section with
something to say prints right after `STATS` as `<NAME> k=v …`, cut below 900 bytes. A section's name must not be one the
report reads for something else (`PACE`, `HITCH`, `COMPILE`, `RESTORE`, `XFER`, `THREADCPU`, `RAWMOUSE`, `STATECACHE`,
`DIAG`). The `STATS` line itself stays under 900 bytes for any numbers; `host_stats` tries the largest.

Hidden-window seconds aren't in it: the report leaves them out by d9mt's visibility line, which the bridge writes
([§ The window lines](#the-window-lines)). What it doesn't have yet: `PACE` and `SCREEN`.

Counting and cost. Counters any thread writes are relaxed atomics, read once a second; nothing takes a lock per frame.
Frame times measured with the line on describe a session with it on: compare like with like.

- Off (the default): each Present tests one flag (one load and one branch), as do each command buffer committed, each
  `ExecuteCommandLists`, each Metal pipeline made, each shader converted or found in the cache, and each draw or
  dispatch that has to wait for its pipeline. Each draw call adds one to its command list's count, with no atomic and
  no branch.
- On: each Present also reads the clock and stores its interval; each command buffer adds three relaxed atomics, each
  `ExecuteCommandLists` one, and each counted event above one or two. Once a second the line sorts the second's
  intervals once, reads Metal's allocated size with one bridge call and writes the lines with one log call.
- Only the first swap chain to present is counted, until it is released; then the next one to present takes over, and
  `t` goes on.

### TRANSFER

`TRANSFER presents=60 copies=60 native=60 bytes=497664000 backExact=60 barrier=120 draw=60 shown=59 drop=1`

Counts in the window, zero fields omitted. Divide by `presents` for rates per Present. As with `draws`, a list counts
each time it is submitted. The queue counts predicated copies when it knows the outcome. The presenter can finish
a frame in a later window. Counters are sampled independently, so related counts can straddle a window boundary.

- `copies` counts valid `CopyResource` calls that ran. `buf` counts buffer copies, `native` whole-texture blits and
  `texels` copies through `CopyTexels` or `CopyTextureRegion`, once per resource. `bytes` estimates source payload,
  including mips, slices, samples and planes, excluding padding. A texture plane beyond the allocation estimator's
  32-bit limit contributes zero. `backExact` counts swap chain destinations with matching DXGI format, dimensions,
  mip and sample counts, `backOther` the rest. `pred` counts predicated copies including `skip`, which contribute
  nothing to `copies` or `bytes`. `hoist` counts successful `PreCopy` hoists including region copies.
- `region` counts the `CopyBufferRegion` and `CopyTextureRegion` calls recorded, whose copies `copies` and `bytes`
  leave out. In a predication region it counts them whether they ran or not.
- `discard` counts `DiscardResource` hints. `full` means no region, or all subresources and either no rectangles or
  a rectangle covering the whole surface. The optimization ignores all rectangles, even those counted as `full`.
  `partial` counts the rest. `rt`, `ds` and `other` split them by resource flags.
- `barrier`, `rebind`, `clear`, `copy`, `marker`, `resolve`, `compute`, `query`, `close` and `misc` count what ended
  an open render encoder while recording, before Metal merges passes. Ordering points that leave it open count nothing.
  `rebind` includes clearing the bound state. `misc` includes pipeline changes, encoder capacity limits and passes
  ended by an enabled discard. `marker` is `WriteBufferImmediate`'s waiting markers being written, which
  `d3d12.immediateMarkers` turns off; its `DEFAULT` values count in `copy`.
- `presentCopy` counts previous-frame rectangles copied in Commit, once per rectangle across both eyes. `draw` counts
  presenter draws, including GDI. `shown` and `drop` count frames sent to a drawable or lost, excluding GDI. With the
  present thread on, mailbox release counts overwritten and superseded frames as drops and successful copies as
  shown. A direct frame counts once as shown when encoded. These counters do not distinguish direct hits.

Recording uses fixed counters on the allocator and closed list. Only the queue and presenter publish relaxed atomic
counts. Off, each counting site tests the flag. Ordinary draws do no extra work.

### The HITCH and COMPILE lines

d9mt's `HITCH` and `COMPILE` lines in Mullion, at the Present that ends a frame, from the thread that presents, with
`MULLION_STATS=1`. A long frame says where its time went: a compile, a wait inside the driver, the GPU, or the game.
Both come before the `STATS` line of their second, which is where the report looks for them.
[`tests/swtor/fixtures/session.log`](../../tests/swtor/fixtures/session.log) has three frames of them: a 120 ms frame
the presenting thread spent outside the driver (the game's), a 45 ms one, and a 70 ms one it spent 40 ms of in the
driver, waiting for a pipeline. `host_hitch` fails when the frames stop writing them. It also writes a frame behind a
present whose `nextDrawable` blocked 1149.3 ms of its 1199.8 ms `encodeMs`; `tests/breaks/host_hitch.2.patch` gives
`drawableMs` the encoding time instead, and it fails there.

`HITCH`:

| Field | What it is |
|---|---|
| `frame` | Presents of the counted swap chain, the one that ends the frame included |
| `dtMs` | The frame: Present to Present, in ms |
| `inDriverMs` (`pct%`) | The time the presenting thread spent in the driver's calls that can block, during the frame, and its share of `dtMs`. This driver's name for d9mt's `inD9mtMs` |
| categories | `name=n/ms`, in this order, each with the calls and their ms: `pipelineWait`, a draw or dispatch waiting for its Metal pipeline (compiled on a compile thread, or made now); `shaderConvert`, `CreateGraphicsPipelineState`, `CreateComputePipelineState` and `CreatePipelineState`, and a shader converted for a variant at draw time; `present`, the Present call up to the end of its frame; `fenceWait`, `SetEventOnCompletion` and `SetEventOnMultipleFenceCompletion` without an event; `create`, `CreateCommittedResource`, `CreatePlacedResource`, `CreateReservedResource`, `CreateHeap` and their numbered versions; `descriptors`, `CreateDescriptorHeap`; `residency`, waiting for the residency set and committing it, before a command buffer or a tile mapping. One with nothing in it is left out; `none` when all are. A call inside another counts in the outer one only, so the categories add up to `inDriverMs` |
| `gpuMs` | GPU time of the command buffers whose time Metal gave during the frame, each counted once. Metal can give it after the queue has seen the work done: such a buffer counts when a later one completes |
| `encodeMs` | Time the queues spent on command buffers ended during the frame, from taking a buffer's slot to committing it. A buffer encoded on the parallel encode threads counts from the slot on |
| `drawableMs` | Time spent in the Mac's `nextDrawable` during the frame, as the bridge timed the call ([§ The nextDrawable line](#the-nextdrawable-line)). With `MULLION_PRESENT_THREAD=1`, the presenter's threads' time, which no queue waits for, taken at the next present. With `0`, the queues' presents' time, part of `encodeMs`: a present takes its drawable while its command buffer is encoded, on the thread that commits it. `0.0` when no drawable was taken. The report doesn't split the `queue:` group into categories, so it reads the line as before |
| `behind` | Command buffers committed and not yet complete at the line, of all queues |
| `unsettled` | Command buffers complete at the line whose GPU time isn't in `gpuMs` yet, of all queues. Left out at 0 |
| `offPresent` | The same categories, summed over every other thread, for the calls that ended during the frame. This time overlaps the frame and other threads' time, and a thread may wait there with nothing else to do, so it isn't part of `inDriverMs` and can be longer than `dtMs`. Left out when there is none. It stands after `queue:`, where the app's report doesn't look for categories |
| `at` | The local time of the line, `HH:MM:SS.mmm` |

`COMPILE`, of all threads, not only the presenting one: `shaders` the shaders converted (or tried) and the ms of
converting each, making its Metal function and storing it in the cache; `psos` the Metal pipelines compiled and their
ms. Each is counted with its time in the frame it ends in, where `STATS`'s `sh` and `pso` count it as it begins.
`renderWait` the draws and dispatches that waited for their pipeline and their ms (as `STATS`'s `wait`); `cache` the
shader cache's hits and misses (as `STATS`'s); `queued` the Metal pipelines left to the compile threads or to their
first draw and not made yet.

`shaders`, `psos`, `renderWait`, `dtMs` and `inDriverMs` are the report's names and are never renamed. A ticket adds a
`HITCH` category with an entry in `hitch::Category` and its name
([`mullion_hitch.hpp`](../../src/mullion/mullion_hitch.hpp)), and a scope where the thread waits. Both lines stay
under 900 bytes for any numbers; `host_hitch` tries the largest.

Cost. Off: each scope tests one flag on entry and a null pointer on exit (one load, one compare and one branch, then
one test: llvm-mingw `-O2`, `cmpb $1, stats::on; je`); each shader converted, Metal pipeline compiled, command buffer
committed or completed, and deferred pipeline made tests one flag. On: a scope reads the clock twice when it is the
thread's outermost one and adds two atomics; each Present reads the thirty-three counters (relaxed loads; `STATS` read
its ten once a second before) and takes the presenting thread's frame; each shader converted and pipeline compiled
reads the clock twice and adds two atomics, each command buffer committed reads it twice and adds one; each command
buffer completed adds one atomic (three when its GPU time comes later), and once Metal says it completed, two bridge
calls for its GPU times (Metal 3) or one (the Metal 4 feedback). A frame with a line reads the local time and makes
one log call.

### The pipeline line

`MULLION-PIPELINE`, always on: a pipeline that took 20 ms or more to make, or was made after the first Present
(`late=yes`), which is a stutter the player sees. At most 30 lines in 10 s for the process (the limit
`MULLION-GPU-ERROR` has); the next line after says how many were left out.

| Field | What it is |
|---|---|
| `at` | The local time, `HH:MM:SS.mmm` |
| `kind` | `graphics`, `mesh` (a mesh shader pipeline), `compute` or `ray` |
| `ms` | From the start of its creation to the pipeline made: conversion, and Metal's compile when it isn't left to a compile thread |
| `late` | `yes` when it ended after the first Present any queue accepted, else `no` |
| `variant` | `base`, the pipeline the program created; `topology`, its variant for a topology with adjacency, made at the first draw of it; `targets`, its variant for the render targets, statistics or depth format a draw has; `sampler-emulation`, the variant a sampler that needs emulation brings at draw time; `geometry`, a geometry shader or stream output pipeline's variant for strips or for stream output's counting pass, made at the first draw that needs it (upstream's `9044e88`) |
| `name` | Its shaders' SHA-1s, joined with commas: what the trace log and dumped shaders call it. No path |

The trace log's `[shader] <kind> pipeline <name>: <ms> ms` line and the profile's `pipeline` span are as they were,
written now whether `MULLION_D3D12_GPU_ERRORS` is set or not (they need `MULLION_TRACE_SHADER` and the profile, as
before), and the first Present is always noted (one load a Present once it is). A mesh shader pipeline's kind there is
`mesh` now. Ray tracing pipelines are always named, which before only `MULLION_D3D12_GPU_ERRORS` did: one SHA-1 of each
library added.

### The shader failure lines

`MULLION-SHADER`, always on: a shader or a pipeline that failed, named by the SHA-1 of each of its shaders, at the step
it failed at. d9mt names every failing shader by its SHA-1 at each step in the same way, so one line finds the shader in
a dump folder. [`tests/swtor/fixtures/session.log`](../../tests/swtor/fixtures/session.log) has a sample of each kind,
which `host_shader_lines` formats from fixed values; the field names and their order are the contract, as for the
header. The formatter is [`mullion_shader_lines.hpp`](../../src/mullion/mullion_shader_lines.hpp).

| `step` | Where | Text after ` \| ` |
|---|---|---|
| `container` | Direct3D's checks before the converter reads it: the container's layout and hash, and that the shader is of the stage it is given for. A root signature taken from the shader checks its container too | `the container's layout or hash doesn't hold`, or `a <stage> shader given for the <stage> stage` |
| `features` | A feature the shader requires that the device doesn't have (its `SFI0` part) | `it needs a feature the device doesn't have` |
| `parse` | The converter reading it (`SM50Initialize`) | The converter's |
| `convert` | The converter making the Metal function for this pipeline (`SM50Compile` and the geometry and tessellation pipelines' own) | The converter's |
| `library` | Metal refusing the library the converter just made | Metal's, or `no function <name>` |
| `pipeline` | Metal refusing the pipeline: when it is created, or on a compile thread after `CreatePipelineState` returned `S_OK` | Metal's |
| `variant` | Metal refusing a variant made at draw time: a topology with adjacency, the targets a pass has, a geometry pipeline's strips or counting pass, or the variant that emulates samplers | Metal's, or `the variant that emulates its samplers failed` |
| `cache-blob` | Metal refusing a shader the shader cache stored, which is then deleted and converted again: once per stored shader, at `warn`. `STATS`' `CACHE rejected=` counts the same refusals | Metal's |
| `pipeline-library` | Metal refusing a shader an `ID3D12PipelineLibrary` stored | Metal's |

| Field | What it is |
|---|---|
| `at` | The local time, `HH:MM:SS.mmm` |
| `stage` | `vs`, `ps`, `gs`, `hs`, `ds`, `cs`, `ms` or `as` for one shader, from its container; `-` for several, or for a container without a program |
| `sha1` | The SHA-1 of each shader's bytes, joined with commas, as `MULLION-PIPELINE`'s `name`. A pipeline whose Metal compile failed on a compile thread or at draw time no longer has the game's bytecode: without a dump folder it is named by its pipeline's name, which is the same SHA-1s, and with one by the copies it kept |
| `kind` | `graphics`, `compute` or `mesh` |
| `dumped` | `yes` when each shader is in `MULLION_SHADER_DUMP_PATH`'s folder (written now or before), `limit` once the process wrote 32, `no` without a folder, for `cache-blob`, or when a file couldn't be written |
| text | The converter's or Metal's own, by the rules every fork line keeps: printable ASCII, a path as `(a path)`, the user's or the computer's name as `(a name)`; at most 300 bytes, and the line under 900 |

`draw-skipped`: the first draw (or dispatch) a pipeline drops for want of a Metal pipeline, once per pipeline;
`skipped` is the process's draws and dispatches dropped so far, this one included. Before, these draws were skipped
without a word. `MULLION-SHADER-TOTALS`, when a device is destroyed: `failed` the lines of every step but `cache-blob`
(its shader is converted again), `byStep` each step's lines, `cache-blob`'s included, `skippedDraws` the dropped draws
and dispatches, `dumped` the files written. The totals count what the 30-line limit leaves out.

`FAIL(E_INVALIDARG)`'s own warning (`InitializeShader: E_INVALIDARG (d3d12_pipeline_graphics.cpp:<line>)`) still
follows a `container`, `features` or `parse` line. What the functions return is as before.

Turning a dumped shader back into the failure, on a Mac with a native build (`build/src/airconv/darwin/airconv`):

    airconv -o /tmp/out.air <folder>/<sha1>.dxbc

A `parse` failure fails there again with the line's text (`host_shader_lines` does it on a garbled shader). A
`convert` failure may need the pipeline's arguments, which the dump doesn't hold (`-root-signature`, the stages
around it). A `container` failure doesn't reproduce: airconv doesn't check a container's hash, and converts one whose
hash doesn't hold. `library`, `pipeline` and `variant` are Metal's compile: they need the Mac, and Metal's own tools.

Not seen on a Mac yet: Metal's own refusals (`library`, `pipeline`, `variant`, `cache-blob`, `pipeline-library`),
the totals at a real session's end (whether SWTOR destroys its device as it quits), and the lines of Mullion's tests
that expect a pipeline to fail.

### The removed device, the hung command buffer and the refused feature level

Three lines, each with an answer the game's own message doesn't give.
[`tests/swtor/fixtures/session.log`](../../tests/swtor/fixtures/session.log) has a sample of each, which
`host_device_lines` formats from fixed values; the field names and their order are the contract, as for the header.
The formatter is [`mullion_device_lines.hpp`](../../src/mullion/mullion_device_lines.hpp).

`MULLION-DEVICE-REMOVED`: why the game's next call gets `DXGI_ERROR_DEVICE_REMOVED` or `…_HUNG`. Written once per
device, by the call that removes it; a later call on a removed device writes nothing.

- `at`: the local time, `HH:MM:SS.mmm`, as `MULLION-GPU-ERROR`'s.
- `reason`: what `GetDeviceRemovedReason` returns, by name and HRESULT: `DXGI_ERROR_DEVICE_HUNG`,
  `DXGI_ERROR_DEVICE_REMOVED` (the game's own `RemoveDevice`) or `DXGI_ERROR_INVALID_CALL`.
- `cause`, from the code that removes it:

  | `cause` | When |
  |---|---|
  | `gpu-error` | Metal failed a command buffer; the `MULLION-GPU-ERROR` line just before says how |
  | `atomic-lock` | A 64-bit atomic gave up waiting for its lock |
  | `app-RemoveDevice` | The game called `ID3D12Device5::RemoveDevice` |
  | `no-command-buffer` | Metal gave no command buffer: for a submission on a Metal 4 queue, or for a part of one on either |
  | `buffer-allocation` | Metal gave no buffer for what a submission needs: the sparse buffer table, or an indirect pass's omitted commands |
  | `open-list-executed` | The game executed a command list it hadn't closed |

- `frame`: the process's Presents so far, as `MULLION-GPU-ERROR`'s.
- `flight`: the flight file's name, `<executable>.flight`, without its folder; `none` when the dump wrote no file, or
  the flight dumps' cap left it out (§ Log lines).

`MULLION-GPU-HUNG`: a command buffer the queue has waited on for `waitedMs` without Metal completing it. d9mt ends the
process at this point (`D9MT-GPU-HUNG`, exit `0xD9D9`); Mullion doesn't. The queue goes on waiting and the device
isn't removed, so the game may still recover, freeze, or later get a `MULLION-GPU-ERROR` for the same command buffer.

- `queue`, `cmdbuf`: as `MULLION-GPU-ERROR`'s, so the two lines match.
- `status`: Metal's status of the command buffer, by name and number (`committed` 2, `scheduled` 3).
- `encoders`: its passes as the queue encoded them, render (draws and clears) / compute / blit. Resolves, the
  upscaler, acceleration structures and the driver's own small passes aren't counted.
- `present`: `yes` when the command buffer presents.
- `flight`: as above.

`MULLION-FEATURE-LEVEL`: `D3D12CreateDevice` refused the level the game asked for (`asked`), and the device reaches
`reaches`. Level 12_0 needs tiled resources tier 2 (`tiledResourcesTier`), which the device has where Metal has
placement sparse resources: macOS 26.4. On an older `macOS` this line is why the game won't start.

None of the three holds a pointer or a host path. The flight file's name keeps `MULLION-GPU-ERROR`'s text rules, cut to
40 bytes, a space as `_`.

### Allocation limits

On 8 GB Macs a large allocation can exhaust wired memory even with a small process footprint (#97).
The opt-in guard follows upstream’s pre-macOS 27 rule on every memory size. It reserves bytes per D3D12 device
until creation returns, including each texture plane while Metal makes it. A concurrent request can briefly count
an allocation in both Metal and the pending total. Placing a resource in a Metal heap costs no second reservation.
Format views are part of the original texture descriptor here. The guard refuses a plane when its payload or
the sum of its individually sized array slices exceeds the bridge’s 32-bit size field. CPU timestamp vectors
have a separate 256 MiB limit per heap and use no GPU reservation.
A refusal returns `E_OUTOFMEMORY`. DXGI’s reported budget stays the same.

### The memory lines

Memory in the main log, from the samples of the bridge's memory sampler, written at the first Present after each,
from the thread that presents. [`tests/swtor/fixtures/session.log`](../../tests/swtor/fixtures/session.log) has twelve
`DIAG MEM` lines, one each 5 s of its session; `host_memory` fails when the formatter stops writing them, and the app's
report takes the session's memory peak and its frame count from them when the log has no `STATS`.

| Field | What it is |
|---|---|
| `frame` | The process's Presents so far, as `MULLION-GPU-ERROR`'s `frame` |
| `allocatedMiB` | Metal's `currentAllocatedSize` at the line |
| `footprintMiB`, `footprintPeakMiB` | The process's memory footprint at the sample, and its peak (`task_info(TASK_VM_INFO)`: `phys_footprint`, `ledger_phys_footprint_peak`). The whole Wine process: the game, Wine and Mullion |
| `budgetMiB`, `usageMiB` | What `QueryVideoMemoryInfo` tells the game for local memory at the line: its budget (Metal's recommended working set, or less with `dxgi.maxDeviceMemory`) and usage (Metal's allocation) |
| `workingSetMiB` | Metal's `recommendedMaxWorkingSetSize` |
| `swapMiB` | The system's swap in use (`vm.swapusage`) |
| `compressedMiB`, `freeMiB` | The system's compressed and free memory (`host_statistics64`) |
| `pageouts`, `swapouts` | The system's pageouts and swapouts since the sample before; 0 at the first |
| `heaps` | The game's `ID3D12Heap`s alive at the line, and their MiB. Committed resources aren't in it |
| `at` | The local time of the line, `HH:MM:SS.mmm` |

`frame` and `allocatedMiB` are the report's names and are never renamed. Without per-category accounting (d9mt's
`texRT`, `vbibGpu`, ...): Mullion keeps none.

`MULLION-MEMORY-PRESSURE`: the first sample in which the system swapped out since the sample before while the
process's footprint was over half the Mac's RAM (`hw.memsize`). `at` is that sample's local time, `swapMiB` and
`footprintMiB` its numbers as above, `ramMiB` the RAM. Once a process, with `MULLION_MEMSTATS` on or off. The bridge
applies the rule ([`memory_pressure.h`](../../src/winemetal/memory_pressure.h)) to every sample and keeps the first that
meets it, so later samples written while nothing presents don't lose it.

The sampler is one thread for the process, `mullion-memory`, started at the first Present. It also writes the trace's
`[memory] sampler:` sentence every 5 s with `MULLION_TRACE_MEMORY`, as before, so two readers share one thread. Each wake
reads `task_info` once, `host_statistics64` once and `vm.swapusage` once, and writes the sample into a struct of
`d3d12core.dll`'s (`WMTMemorySampler`, the bridge's call 216 from 0), which that DLL never frees. With both switches
off it wakes every 30 s. Each Present pays a static's guard, two loads and a compare to find no new sample; one that
finds one reads it, makes one log call when it has a line, and with `MULLION_MEMSTATS` on asks Metal for its allocation
and working set and `QueryVideoMemoryInfo` for the budget. With it on, each `ID3D12Heap` made or released adds two
relaxed atomics.

Lines come at Presents: a process that stops presenting writes none until it presents again, and gets the pressure line
then.

### The window lines

When the game window is shown, hidden or moved to another Space, and when the app gains or loses activation (Cmd-Tab).
The app's session report leaves out the seconds around a change of visibility and takes its `--mark` from the last
return to the window, as it does on d9mt. The freezes after Cmd-Tab or a Space switch stop the main thread, so these
lines show the last change it saw. The formatter and the watch's steps are in
[`window_lines.h`](../../src/winemetal/unix/window_lines.h); `host_window_lines` tests them, and the
report's patterns, against [`tests/swtor/fixtures/session.log`](../../tests/swtor/fixtures/session.log), which has a
Cmd-Tab to an app on another Space and back between `STATS t=30` and `t=34`.

`MtlPresenter: 20:00:34.655 visibility 0x3 -> 0x1 visible=1 activeSpace=0 miniaturized=0 active=0 why=space`: d9mt's
line, from its prefix to the second value, so the report reads it unchanged (it looks for `MtlPresenter: <time>
visibility 0x<a> -> 0x<b>`). That part isn't `key=value`, for that reason; the fields after it are.

| Field | What it is |
|---|---|
| time | The local time, `HH:MM:SS.mmm` |
| `0x<before> -> 0x<now>` | d9mt's bits: `0x1` some of the window can be seen (`NSWindowOcclusionStateVisible`), `0x2` it is on the active Space, `0x4` it is in the Dock. Shown is `0x3`. A view not in a window yet counts as `0x3`, as in d9mt |
| `visible`, `activeSpace`, `miniaturized` | The three bits of `now`, 1 or 0 |
| `active` | 1 when the app is the active one (`NSApp.isActive`) |
| `why` | What AppKit said: `occlusion`, `miniaturize`, `deminiaturize`, `space`, `activate`, `resign`, or `view` for the first look at a swap chain's window |

`mullion: window at=20:00:34.412 active=0 visibility=0x3 why=resign`: the activation changed and the visibility didn't. A
line of its own, because the report counts every `MtlPresenter` line as a switch.

Where they come from. The bridge watches the window of the last Metal view a swap chain made (`CreateMetalViewFromHWND`,
and winemetal's own view on a Wine whose winemac.drv exports nothing) until that view is released. It observes AppKit's
notifications for occlusion, the Dock, the Space and activation without a queue, so the main thread writes the line as
the notification arrives, before going on. Each notification reads the window's state; a state that didn't change writes
nothing, and one that changed writes one line. Unlike d9mt, which writes its line at the next Present, these lines don't
wait for a frame: they land between the `STATS` lines of the second they happened in, which is where the report puts
them. The first look assumes `0x3` and active, as d9mt does, so a game that starts shown and active writes nothing.

At most 30 lines in 10 s for the two together (the limit `MULLION-GPU-ERROR` and d9mt have). A line after the limit
says how many lines were left out since the last visibility line. An activation line says so too, but leaves the count
to the next visibility line, the one the report reads. Its `before` is the window's real last state. The report leaves
out the seconds since its last visibility line when a line says lines were left out, or when its `before` differs from
that line's `now`.

Always on, with no switch: it changes no behaviour, and a session writes one to three lines for each Cmd-Tab, Space
switch or trip to the Dock. A session without Debug Logging needs them most: the freezes come without warning. Cost:
six observers on the main thread for the process. Each notification reads four properties of the window and the clock,
and writes one line with one `write` when something changed. Nothing on the presenting thread. The bridge keeps the
watched view retained until it is released, so a notification never reads a view that is gone.

Needs the Mac: AppKit's notifications can't run on GitHub's runner. That a Cmd-Tab and a Space switch each write their
lines, and in which order, has not been seen on a Mac yet.

### The nextDrawable line

`mullion: nextDrawable blocked 1149 ms got=1 visibility=0x1 at=20:00:34.700`: the Mac's `-[CAMetalLayer nextDrawable]`
took 50 ms or more (d9mt's threshold for its own line of this kind). At a switch away from the game window's Space,
macOS holds the layer's drawables for about 1.15 s (a native program, without Wine, on an M1 with macOS 27.0). A
present takes its drawable on the thread that encodes and commits the queue's command buffer, so every fence signalled
after that present comes as late. Before this line, the log showed it only as a `HITCH` whose `encodeMs` had no GPU
time in it.

| Field | What it is |
|---|---|
| ms | The call's time in whole ms, read around the call alone in the bridge (`CLOCK_UPTIME_RAW`), not around the Windows side's thunk |
| `got` | 1 when the call returned a drawable, 0 when it returned none (the layer's 1 s drawable timeout) |
| `visibility` | The watched view's last state in the window lines' bits ([§ The window lines](#the-window-lines)), as AppKit's last notification left it: `0x3` shown, without `0x1` none of the window can be seen, without `0x2` it is off the active Space, `0x4` in the Dock. At a switch away AppKit's occlusion notification comes first (`0x2`), then the Space's. `unknown` when the layer isn't the watched view's (a second swap chain's window, or one not watched yet) |
| `at` | The local time as the call returned, `HH:MM:SS.mmm` |

At most 30 lines in 10 s, a limit of its own; the first line after it ends with ` [<n> earlier lines suppressed]`.
The formatter and its limit are in [`window_lines.h`](../../src/winemetal/unix/window_lines.h); `host_window_lines`
tests them.

The watched view's layer and visibility are two atomics the main thread stores (the visibility at each look, the layer
when a view is watched or unwatched); the presenting thread only loads them, and never asks AppKit. The same call
gives Direct3D 12's `HITCH` its `drawableMs` ([§ The HITCH and COMPILE lines](#the-hitch-and-compile-lines)).
Direct3D 11 has no `HITCH` line, so it has only this one.

Always on, with no switch: it changes no behaviour ([ADR 0001](adr/0001-switches.md)). The bridge's call 67 now goes
through `window_next_drawable` in [`window.c`](../../src/winemetal/unix/window.c). Cost for a call under 50 ms: that
function call, two reads of the clock (`clock_gettime_nsec_np`, no lock) and a compare. A slow call loads the two
atomics, reads the local time, takes a mutex that only slow calls take, and writes one line with one `write`.

Needs the Mac: that the line comes once per switch away, with the window off the active Space, and none without a
switch, is a check on a Mac.

### The presenter's thread

`MULLION_PRESENT_THREAD=1` (the default) takes a Direct3D 12 present's drawable off the queue's commit thread. At a
switch away from the game window's Space, macOS holds the layer's drawables for about 1.2 s ([§ The nextDrawable
line](#the-nextdrawable-line)). A present that asks for one on the commit thread holds up every command buffer and
fence behind it, and SWTOR's DX12 client takes the late fence for a hung GPU. Nothing decided before the call avoids
it: under Wine the call that blocks starts 9–10 ms before AppKit says the window was hidden (M1, macOS 27.0, six
switches), which is why a visibility gate (private ticket 36) didn't help
([ADR 0004](adr/0004-the-drawable-is-taken-off-the-commit-path.md)).

What it does:

- The queue's command buffer for the `Present` draws the frame with the presenter's shader (scale, HDR, gamma) into a
  frame texture of the presenter's own, of the drawable's size and format, instead of the drawable, and commits as
  before. It asks Metal for no present. Every command buffer and `Signal` after it commits without waiting for a
  drawable.
- When that buffer completes, the queue's completion thread hands the frame to the presenter's thread
  (`mullion-present`, one per swap chain, started at its first present). The thread calls `nextDrawable` (where the
  block now lands), copies the frame texture into the drawable in a command buffer of its own Metal 3 queue, presents
  it, at once or after its minimum duration, and waits for that buffer before giving the texture back. Frame
  statistics count the present there.
- The game's `Present` waits on the game's own thread while two frames are drawn and neither shown nor dropped, for
  100 ms at most. The commit thread's `nextDrawable` paced a swap chain before (about 8 ms a frame at 120 Hz on the
  M1), and nothing else paces one without a frame-latency waitable object: without this wait the repro ran at ~4,800
  frames a second, nearly all dropped. At a Space switch the wait gives up after 100 ms each time, and the game goes
  on at about 10 frames a second until the drawable comes, its fences on time.
- Frames are shown in order. While the thread waits for a drawable, the queue goes on drawing into other frame
  textures, and only the newest completed frame waits for the thread; the ones before it are dropped, as is a frame
  still drawing once a later one completed (its buffer was cancelled). A texture the
  thread holds is never drawn into. A frame without a drawable (the 1 s timeout) is dropped too. The
  `Mullion: present dropped=` line counts them, at most once a second.
- The presenter and its thread share the frame textures' book, the layer (retained: the bridge releases a view's
  layer on the main thread as the swap chain goes) and the frame statistics. The thread is detached and keeps them
  until it ends. A presenter's release only asks it to stop, at its next frame, and never waits for it: that release
  can come on the queue's completion thread, ahead of the fences it retires, while the thread waits for a drawable.
- Frame textures are made as needed, at most 16 (`DXGI_MAX_SWAP_CHAIN_BUFFERS`); past that, a new frame overwrites the
  oldest one not shown yet. A texture is made again when the drawable's size or format changes; a command buffer
  still drawing into the old one keeps it until it completes (ADR 0002). Should the layer's size change between the
  frame and its drawable, the copy takes the part both have; another format, which a copy can't take, drops the
  frame.
- `Present` returns as before, and the frame-latency semaphore is released when the queue's buffer completes, as
  before: the drawable doesn't hold it.

The bookkeeping of the frame textures (which one a frame gets, which frame the thread takes, what is dropped) is in
[`mullion_present_frames.hpp`](../../src/mullion/mullion_present_frames.hpp), which `host_present_frames` tests.

Cost: one full-frame copy per present on the GPU, a command buffer of the presenter's own, and the handoff from the
queue's completion to the thread, which shows a frame that much later. Not measured beyond the frame rate of the
M1 run in its pull request. With `0`, none of it: the code at
`0b26fda`. Direct3D 11 presents as before, whatever the switch.

`MULLION_D3D12_DIRECT_PRESENT=1` lets the presenter thread ask for one more drawable after a successful copy or
a direct frame's GPU completion, only while idle. The queue tries the mailbox lock once. It uses that drawable
only for the same layer generation, size and pixel format, with no frame drawing, ready or held. Otherwise it
draws into a mailbox texture as usual. The same scale, colour and gamma pass then needs no extra copy on a hit.
The queue presents with the same minimum duration and keeps the drawable through GPU completion. That frame
counts toward the two-frame limit. Both paths advance one sequence so a late older frame is dropped.

The 32 ms lifetime starts before acquisition, so a slow call leaves no token. Resize, format, colour space and
display setting changes invalidate the generation. At Present (including tests), a hidden, minimized, occluded or
background window, or a monitor change, invalidates the previous window's token. Device loss and teardown disable
prefetch. The bridge does not expose AppKit's occlusion or active Space notifications to this code. A Space switch
invisible to Win32 can therefore leave a token usable until expiry.

Needs the Mac run before changing the default. Compare `0` and `1` on Metal 3 and 4 for image and colour parity,
pacing, `TRANSFER`, GPU time and power, p99 and 1% lows. Resize, change displays and switch Spaces in both directions.
Check for stale frames and delayed queue retirement, especially with display sync or a minimum duration. A Metal
capture should show direct frames without the presenter's copy.

Needs the Mac: that the fences stay on time at a Space switch, that frames come back after it, and what the handoff
costs, are checks on a Mac.

### Present pacing

A Direct3D 12 present is paced by a time: `interval / rate`, where the interval is the game's, or
`MULLION_SYNC_INTERVAL`'s when set, and the rate is `d3d12.preferredMaxFrameRate` when set (never less than one of
its frames), else the display's refresh rate. `MULLION_PACE` says who keeps that time:

- **`duration`** (the default): Metal. The layer's display sync is off, and each frame goes to the screen with
  `presentDrawableAfterMinimumDuration(interval / rate)`, through the presenter's thread or the queue's commit thread
  alike.
- **`wait`**: the game's thread. Before each present, after the presenter's thread's two-frame wait
  ([§ The presenter's thread](#the-presenters-thread)), `Present` waits for the frame's deadline. The deadline is that
  time after the one before. The frame then goes to Metal with no minimum duration, a plain `presentDrawable`. On
  SWTOR's DX12 client, an M5 Max on macOS 27.2.1 and a 60 Hz display, the minimum-duration present took a window that
  is otherwise on the direct path onto the composited one. Present Delay was 48.70 ms with `d3d12.preferredMaxFrameRate=60`,
  against 5.67 ms uncapped (Jan, 2026-11-19, the Metal HUD; private ticket 49). Whether `wait` keeps it direct
  is the M5 Max check below.

`MULLION_FPS_CAP=<20-1000>` is a deadline of its own, `1 / cap` after the one before, on either path, d9mt's
`D9MT_FPS_CAP`. It takes over from `d3d12.preferredMaxFrameRate`, which then paces nothing: on `duration`, Metal's
minimum duration comes from the interval alone. On `wait`, the game's thread waits for the longer of the two. The cap
isn't held to the display's rate: a cap of 40 on a 60 Hz display presents every 25 ms, and the display shows the
frames for one or two refreshes each.

The deadlines (`Cadence`): the first present waits for nothing. Each frame's deadline is its period after the time
the frame before it went on: that frame's deadline, or later when it came late or its wait woke late. A frame at or
past its deadline presents at once. So a late frame moves the deadlines and the frames after it don't catch up, and a
period that changes from frame to frame (a game alternating its intervals under a cap) still waits, counted from the
frame before. The wait
(`Sleeper`, d9mt's): the system's sleep (`NtDelayExecution`) in halves down to a last piece of at most 1 ms, then a
spin. The spin lasts as long as the last piece recently overslept, between 200 µs and 4 ms, because macOS coalesces
timers and Wine's sleep wakes late. The wait counts in the `HITCH` line's `present` time and in the profile's
`present` span.

`MULLION_DISPLAY_SYNC=1` turns the layer's display sync on, so Metal shows each present at a refresh: no tearing, at
the cost of a present that waits for the display. It applies only where the presenter's thread takes the drawables,
so the default mailbox path keeps that wait off the game queue. Direct present needs the retirement check above.
Elsewhere it is ignored, with a line.

What a frame can wait behind, read in the code at `1505f87`:

| Where | How deep | What it binds |
|---|---|---|
| The frame-latency semaphore | 1 at the swap chain's creation (`kSwapchainLatency`), up to 16 by `SetMaximumFrameLatency` | Released when the present's command buffer completes. It holds back only a game that waits on `GetFrameLatencyWaitableObject` |
| The presenter's thread (`MULLION_PRESENT_THREAD=1`) | 2 frames | The game's `Present` waits while two frames are drawn and neither shown nor dropped, 100 ms at most. "Shown" means copied into a drawable and handed to Metal, not on the screen |
| The layer's drawables | 3 (Mullion leaves `maximumDrawableCount` at its default) | One on screen and up to two waiting for it. The presenter's thread (or, with `0`, the commit thread) blocks in `nextDrawable` while none is free |

On `duration` with a game faster than its pace, the minimum duration keeps each drawable on screen for its time.
The two waiting drawables fill up and `nextDrawable` blocks the presenter's thread. The frames behind it reach the
throttle's two, and the game waits there. A frame then waits behind about two drawables and a frame, about three
refreshes from `Present` to the screen. The 48.70 ms above is 2.9 refreshes at 60 Hz, which fits that queue. So the
latency may be the queue more than compositing alone. That is a hypothesis: the throttle's 2 (with its 100 ms
timeout) and the pool's 3 are limits, not what Jan's run held, and nothing measured them apart.
Uncapped, no minimum duration holds a drawable on screen, though a frame can still wait for a free one. On `wait` the game presents at most once a period: while a
frame's GPU work and its copy take less than the period, no drawable waits and the throttle never binds. Its depth of
2 then adds nothing, unless `nextDrawable` itself blocks; the Present Delay of the M5 Max check says whether that
holds.

The arithmetic, the deadlines, the sleep and the pacing line's limit are in
[`mullion_present_pacing.hpp`](../../src/mullion/mullion_present_pacing.hpp), which `host_present_pacing` and
`host_present_wait` test. The M1 check of `MULLION_SYNC_INTERVAL` presented with
[`tests/swtor/present_pace.c`](../../tests/swtor/present_pace.c), a loop built and run by hand.

The refresh rate is the one read when the swap chain was made, so a window moved to a display with another rate keeps
the old pacing; fixing that is not this switch's change. Entering full screen with a display mode change sets it to
that mode's rate, and leaving such a full screen makes it `unknown`, after which, without a cap, no interval paces anything: the code
at `8b3fb93` does the same, and the line's `refreshHz=unknown` shows it. On `wait` an unknown rate waits for nothing too.

On `wait` the deadlines are a timer at that rate, with no phase against the display's refreshes: without display sync
a frame goes on when its deadline comes, mid-refresh or not. `wait` with `MULLION_DISPLAY_SYNC=1` is the pairing that
latches each frame to a refresh. Pacing from the display's own timing (`CADisplayLink`, or the drawables'
`presentedTime`) is a follow-up if the timer falls short on the M5 Max (the dispatcher's decision, 2026-11-20).

Needs the Mac: that a forced interval of 1 holds a real swap chain at the display's rate through the presenter's
thread is a check on a Mac. Whether `MULLION_PACE=wait` keeps the window on the direct path, at what Present Delay
and with or without tearing, is the M5 Max check of private ticket 49. Until it passes, `duration` stays the default.

### Ranges

With `MULLION_D3D12_CHECK_RANGES=1` a call whose numbers run past the resource they point into is dropped: Metal never
sees it. Direct3D calls such a call undefined and its debug layer rejects it; on Windows it can cost the game its
device, on a Mac an out-of-range GPU read or write can restart WindowServer and log the user out. The arithmetic is
[`mullion_ranges.hpp`](../../src/mullion/mullion_ranges.hpp); `host_ranges` tests it. A sum never wraps: an offset
and a size whose sum passes 2^64 run past, as they should.

| Call | Dropped when |
|---|---|
| `CopyBufferRegion` | Either resource isn't a buffer, or `SrcOffset` or `DstOffset` plus `NumBytes` runs past its buffer's width, as Direct3D gave it (`GetDesc().Width`; the Metal allocation may be longer) (`what=` `srcResource`, `srcOffset`, `srcSize` or their `dst` forms) |
| `CopyTextureRegion` | A placed footprint runs past its buffer's width (`srcFootprint`, `dstFootprint`): its offset, then every row of every slice at `RowPitch` but the last row, which needs only its texels, each of the larger size of the footprint's format and the texture's at the other end, which Metal moves (a depth-stencil texture's plane by what a copy of it moves, a stencil byte or a 4-byte depth texel: the format's size is both planes'). The source box runs past the source's level or footprint (`srcX`, `srcY`, `srcZ`). The region it writes from `DstX`, `DstY`, `DstZ` runs past the destination's (`dstX`, `dstY`, `dstZ`). A block-compressed level counts in whole 4-texel blocks, small mips too, and a copy between a compressed format and another carries one block into one texel or back. A copy the call drops anyway (no texture or buffer, an empty box, a format Metal lacks) isn't counted |
| `IASetIndexBuffer` | The view is bound as no view when its `BufferLocation` lies in no live buffer (`viewAddress`, `limit` 0) or its `SizeInBytes` runs past that buffer's end from there (`viewSize`). Draws then read zeros for its indices, as with no index buffer (D3D11.3 8.19.2). A view of no size, or at address 0, isn't checked |
| `IASetVertexBuffers` | The same for each view it sets: that slot is bound as no view, which the vertex fetch reads as zeros |
| `CreateConstantBufferView` | The same for the view's `BufferLocation` and `SizeInBytes`: the slot gets a null view, which shaders read as zeros, as for `BufferLocation` 0. Views are made on any thread, so each thread keeps four ranges of its own, as a command list does |
| `SetGraphicsRoot*View`, `SetComputeRoot*View` | Nothing is dropped. The root view is bound as given, and its shaders check every access against what the live buffer holding its address has from there, up to 4 GiB: a row or element past it reads 0, a store there writes nothing, as through a descriptor table's bounded view. One at an address no live buffer holds (`SetRootView`, `viewAddress`, `action=clamped`) is bound as the device's zero-filled null buffer with a length of 0. A load whose check fails reads its dropped value from the lock table of 64-bit atomics, which every root signature binds, not from the view's start as a heap view's does: a root view may have fewer bytes left than one load reads (up to 32) |
| `ExecuteIndirect` | Its `MaxCommandCount` commands run past the argument buffer's width from `ArgumentBufferOffset`: every command but the last takes the signature's `ByteStride`, the last only its arguments' bytes (`argsOffset`, `argsSize`, `given` the commands' bytes). Or its count's 4 bytes at `CountBufferOffset` run past the count buffer's width (`countOffset`, `countSize`). The whole call is dropped, the commands a count buffer would have cut too. A call of no commands isn't checked |
| `WriteBufferImmediate` | Each write whose 4 bytes at `Dest` lie in no live buffer, or run past its end (`destAddress`, `destSize`), is dropped, a marker's too; the call's other writes go on. Through the command list's ranges, as views are |

`MULLION-RANGE call=CopyBufferRegion what=srcSize given=4096 limit=256 action=dropped`: `call` the Direct3D call,
`what` the side (`src`, `dst`, `view`) and the number, `given` the value the game gave, `limit` the most the resource takes
there: the buffer's width for an offset, what it has past the offset for a size or a footprint, the level's or
footprint's extent for an edge, `1` (`D3D12_RESOURCE_DIMENSION_BUFFER`) where `given` is the dimension of a resource
that isn't a buffer. One line per check per process, for the first call it drops: `CopyBufferRegion` has two checks,
its source and its destination, `CopyTextureRegion` four, its two footprints, its box and its region, `ExecuteIndirect` two, its arguments and its
count, and every other call one. `action` is always `dropped`, for a view too: the view is dropped and nothing bound in its place. `AtomicCopyBufferUINT` and `AtomicCopyBufferUINT64` copy through `CopyBufferRegion` and are checked
and counted as it.

A view's buffer is the one whose address range holds `BufferLocation` in the device's address map, which is how the
index buffer was always found: its end is the Metal allocation's, which can be longer than the width Direct3D gave it
(at least 256 bytes; a write-watched or imported buffer is rounded up), as the address doesn't say which resource it
came from. The memory past the width is that buffer's own. Each command list keeps the address ranges of the last
four buffers its views were found in, as numbers, while no buffer is made or released in the process
(`ranges::buffer_generation`, one counter that never restarts, so a device made where another was never inherits its
ranges): a view inside one of them costs a few compares and one atomic load; another takes the device's
address lock once. A view is checked when it is set: a buffer released after that, with the view still bound,
isn't seen. The views an `ExecuteIndirect` command sets are the GPU's to write and aren't checked.

`RANGE CopyBufferRegion=3 CopyTextureRegion=1`: the calls dropped in the `STATS` window, each call with a count that
isn't 0; no section in a window without one.

Cost. Off: each checked call tests one flag. On: a buffer copy compares two ranges; a texture copy asks for the two
formats' descriptions and the subresources' extents, which the copy asks for again after it. A drop adds a relaxed
atomic and, the first time at its check, writes one line. No lock.

A root view's length is a qword of the root arguments after the lock table, one per root CBV, SRV or UAV parameter
in order (`RootLengthQwords`), which the converter declares in the same place under `SM50_SHADER_FLAG_CHECK_ROOT_RANGES`
and reads as the view's metadata, as a descriptor table's view carries its own. Setting a root view writes it, through
the command list's ranges; setting a root signature makes them 0. A root view an `ExecuteIndirect` command sets is the
GPU's to write, so the command signature's kernel writes its length as `0xffffffff`, upstream's no bound, and the
reset after the call clears it with the view. A local root signature (a shader record's arguments) has no lengths:
its root views go unchecked, as upstream's. The flag is a converter input, so every shader converts again once with
the switch on, and it gives a shader cache key of its own.

A descriptor index through a table, or a directly indexed heap, is clamped below a count the root arguments carry
after the root views' lengths: a qword for each descriptor table parameter in order (`TableCountQwords`), then one for
the resource heap and one for the sampler heap where the root signature indexes them directly, as the converter
declares them under `SM50_SHADER_FLAG_CHECK_DESCRIPTOR_INDICES`. A table's is the descriptors the bound heap holding
its base has from there (`ranges::DescriptorsLeft`), written when the table is set, when `SetDescriptorHeaps` binds
heaps and when a root signature is set; a heap's is its `NumDescriptors`. An index at or past the count reads the
last descriptor the heap has: another resource of the game's, never memory past the heap's buffer. A table whose base
lies in no heap the list has bound gets no clamp (`UINT32_MAX`), as upstream. A root signature of no parameters that
indexes the heaps directly gets its heaps' counts all the same. The clamp happens on the GPU, which says nothing back,
so what the list sees is what it says: `MULLION-RANGE call=SetRootDescriptorTable what=tableSize given=<n> limit=<n>
action=clamped` the first time a table is set whose ranges declare more descriptors than its heap has from its base
(`given` the ranges' reach, `ranges::TableSpan`; `limit` what the heap has), counted in `RANGE` as
`SetRootDescriptorTable`. A table of an unbounded range declares no end and writes no line. What the shaders' checks
do themselves is counted on the GPU (below). The root arguments may now hold twice as
many qwords as a root signature's cost, so the staging tables of each command list are `2 × 64 + 5` qwords, with the
switch on or off.

What shaders check themselves the CPU doesn't see: an access past a static range's view that
`MULLION_D3D12_GUARD_STATIC_RANGES=1` keeps checked, past a root view's buffer, and a descriptor index clamped. Where
one of these checks fails, the shader counts it in a word of the lock table of 64-bit atomics, one word per kind after
the flag of an atomic that gave up (`SM50_CHECK_KIND` in
[`airconv_public.h`](../../src/airconv/airconv_public.h)). A function gathers its checks as it goes, and before it
returns adds 1 to the word of each kind that failed: a count of the calls (a thread's run of the shader) in which a
check of the kind failed at least once, however often. A check of a volatile range, which Direct3D defines, isn't
counted. The device reads the words at each `STATS` line, in the `RANGE` section, and once more when it ends: what
each kind added is counted as `ShaderStaticRange`, `ShaderRootView` or `ShaderDescriptorIndex`, and the first time a
kind adds any in the process, `MULLION-RANGE call=Shader what=rootView given=3 action=checked` (`given` what it added
then). With `MULLION_STATS` off the line comes only at the device's end, which a game that doesn't release its device
never reaches. A word wraps at 2^32, which a read each second takes in its stride. A pixel shader's thread that
discards may drop its count, and a geometry shader's counting pass for stream output counts nothing (its writing pass
does).

Cost, reasoned from the converter's output, not measured. Off: shaders convert byte for byte as before (the native
`airconv` of this change and of its base, on Linux, wrote the same LLVM assembly for the 13 shader and root signature
pairs of `host_check_root_ranges` and `host_guard_static_ranges` and for 53 vertex, pixel and compute shaders of a
public sample set), the lock table is 12 bytes longer, and the `RANGE` section reads no device. On: a check that passes
adds one `select` or `or` of the function's gathered value, no branch, no memory access; each return adds one compare
and a branch that isn't taken when every check passed. The test's shader of five checks grows from 75 to 86 instructions
and from one conditional branch to two. A check that fails adds, at the return, one load of the table's mask and one
atomic add per kind that failed, per thread. That is the case to measure: a full-screen pass that fails in every pixel
at 2560×1600 adds 4.1 million atomic adds to one word per frame, which the GPU serializes. The CPU's reads are three
relaxed loads per device once a second, under one lock no frame takes. `MULLION_AIRCONV_SKIP=check-counts` leaves the
counting out, for the M5 Max session that measures it against the same session with the switches on.

Metal 4's draws and argument tables took a buffer's length from an offset as `length - offset`, which wraps to nearly
2^64 for an offset past the end (`winemetal_unix.c`, `metal4_remaining`): it is now 0 there, whatever the switch
([`buffer_range.h`](../../src/winemetal/unix/buffer_range.h), which `host_ranges` tests). A fix
of undefined behaviour without a switch ([ADR 0001](adr/0001-switches.md)).

A constant buffer's row past its view reads 0 (D3D11.3 7.5), and so does every row of a null view, which upstream
gives a size of 0: upstream (`adb8298`) points such a row at a 16-byte row of zeros in the shader's own constant
memory (`@mullion.zero_row`), with the switch and without it. #39 and #47 (private tickets 37 and 43) had moved that
row into the lock table's buffer, and #39 gave a null view 64 KiB with the switch, because Metal's validation
reported its loads as invalid on the rented M1. That report is validation's own (private ticket 44,
[gate.md](gate.md) § 2): shader validation calls every load of a pipeline's own program-scope constants invalid, and
zeroes it, when the pipeline supports indirect command buffers, as Mullion's Direct3D 12 compute and vertex and
fragment render pipelines do (mesh pipelines from Apple9), and Apple's own compiler's constant arrays get the same
report (upstream's [TESTING.md](../TESTING.md) § 6 says the same). The row always held its zeros, so both were
reverted (Jan, 2026-11-16): the converter is upstream's there again, and so are the codegen id's inputs it changed.

A command list keeps the buffer it last found an address in, for index buffers, `WriteBufferImmediate` and the
copies of acceleration structures' data, and `IASetIndexBuffer` skipped a view equal to the one bound last, keeping
its Metal buffer. A game may release a buffer while a list records, and its allocation ends at once when no queue has
work; another buffer may then be made at its address. Both kept the old one: the next lookup read the ended
allocation, and an address of the new buffer could find the old one's Metal buffer. The entry now holds only while
`ranges::buffer_generation` is the one it was found at, with the found buffer's addresses kept as numbers, so a
lookup reads nothing of a buffer the generation doesn't vouch for (private ticket 30, `FoundBuffer` in
[`mullion_ranges.hpp`](../../src/mullion/mullion_ranges.hpp), which `host_ranges` tests). `IASetIndexBuffer` looks
every view up through it, the one bound already too. Whatever the switch: a fix of undefined behaviour without one
([ADR 0001](adr/0001-switches.md)). Cost: a lookup the entry holds adds one atomic load, a plain load on x86_64;
after a buffer is made or released anywhere in the process, each list's next lookup takes the device's address lock
once, as a lookup always did before it was kept. A view bound again costs about a nanosecond more than the skip did,
two with the switch on (g++ -O2 on a Ryzen server, not a Mac).

`tests/d3d12/d3d12_view_ranges.cpp` draws through an index view past its buffer, one at a released buffer's address
and a vertex view past its buffer, between draws through views inside theirs; its control,
`tests/breaks/d3d12_view_ranges.patch`, binds them as given, up to 24 bytes past a buffer or at the released address.

`tests/d3d12/d3d12_cbv_ranges.cpp` reads a constant buffer view of 512 bytes over a 256-byte buffer and one inside it,
and writes immediates to a released buffer's address before one inside a buffer; its control,
`tests/breaks/d3d12_cbv_ranges.patch`, takes both as given.

`tests/d3d12/d3d12_root_view_ranges.cpp` reads a row of a root CBV, an element of a root SRV and of a root UAV past
their 256-byte buffers, and stores past the UAV's, reads a `uint4` element with 8 of its bytes left as 0, then reads a
root SRV 16 bytes before its buffer's end inside those bytes and past them; `d3d12_root_view_ranges_indirect` also
reads a root SRV that an `ExecuteIndirect` set and reset, as 0; its control, `tests/breaks/d3d12_root_view_ranges.patch`, converts
without the checks.

`tests/d3d12/d3d12_descriptor_index_ranges.cpp` reads a typed buffer array through an unbounded table at an index
inside a heap of four and past it, from the heap's start and from its third descriptor. It has no GPU control: without
the clamp its index past the heap reads a descriptor from past the heap's buffer, so `host_check_root_ranges`' controls
stand for it.

`tests/d3d12/d3d12_shader_check_counts.cpp`, with both switches on, has one thread read an element past a static
range's view, an element past a root SRV's buffer, and through an unbounded table an index past the heap, then
releases the device and reads its own log: one `MULLION-RANGE call=Shader` line per kind, each `given=1`. Its control,
`tests/breaks/d3d12_shader_check_counts.patch`, converts without the counting, which leaves no line.

`tests/d3d12/d3d12_indirect_ranges.cpp` dispatches through a signature of one `DISPATCH` argument and a stride of 16:
two commands whose second's arguments end at their buffer's width, and one from offset 4 that ends there, run; two
whose second runs past, one at the width and a count at its buffer's width are dropped. Its control,
`tests/breaks/d3d12_indirect_ranges.patch`, runs them as given, so the first command of the call whose second runs past
adds a group.

`tests/d3d12/d3d12_copy_ranges.cpp` runs every kind of drop above and one copy in range after each, and the planes of
two depth-stencil formats through footprints of exactly their bytes, which must not drop, with the switch on;
its control, `tests/breaks/d3d12_copy_ranges.patch`, turns the checks off, which hands Metal copies up to 272 bytes
past a buffer and 4 texels past a texture. Both run on the rented M1 under Metal's validation only (private ticket 15).

## CI

`.github/workflows/swtor.yml`, workflow `SWTOR`. It runs for a pull request into `swtor-on-mac` and for a push to
`swtor-on-mac`. On a push, a change to Markdown files or `docs/` alone starts no run (`paths-ignore`). On a pull
request, there is no `paths-ignore` filter so the required `Build x86_64` check still reports for branch protection;
instead, `Lint` checks the changed paths and skips the host tests, the macOS build and `Publish` when only Markdown
files or `docs/` changed.

A pull request runs the host tests, without the two slowest when its changes can't reach them, and the host breaks its
changes can reach. A push runs every host test and every host break before `Publish` uploads anything. My pull requests are tested as they were pushed, not merged
into `swtor-on-mac`, so two of them can each pass and still break each other. The push is the first run that sees both.

**Jobs.**

- **Lint** (`ubuntu-24.04`, pull requests only): actionlint on `swtor.yml`, with shellcheck on its scripts. It also
  fails on a line of `build-macos` that starts with `[[ ]]` or `(( ))` and doesn't go on with `||`: that job's
  `/bin/bash` is 3.2, whose `-e` doesn't stop the step when one of them is false, so each check there ends in
  `|| { echo ::error::…; exit 1; }`. Finally, it diffs the pull request against its merge-base with the base commit
  (`git diff --name-only -z --no-renames`) and sets `build=false` when every changed path matches `*.md` or `docs/*`
  (falling back to `build=true` if the diff cannot be computed). It also runs the break runner's tests,
  `.github/swtor/breaks_test.py` (below, the host breaks).
- **Host tests (Linux)** (`host-linux`, `ubuntu-24.04`, clang, on every run that builds): the 31 host tests that need
  neither macOS nor the converter's LLVM, `tools/verify.sh --tests portable`, which fails on a test it can't run
  instead of skipping it, and their breaks, four at a time. `ALL_CPP_TESTS` and `ALL_PY_TESTS` in `tools/verify.sh` are
  the list; a host test that isn't in it runs on macOS. It uses Python 3.14, as the macOS runner does: with the image's
  3.12, `tests/run.py` leaves its mark on the lock when a signal interrupts a `join()`, and `host_lock` fails.
- **Build x86_64 (macOS)** (`build-macos`, `macos-26`, on every push that isn't ignored and on a pull request once
  `Lint` succeeds with `build=true`). `.github/select-xcode.sh` selects the image's newest Xcode, requires macOS SDK
  26.4 or later and installs the Metal toolchain if missing. Pushes ran on `xcode-27` until two of them got no runner
  within 15 minutes (runs 51498208383 and 52496227401) and published nothing. An SDK before 27 compiles out the bridge's
  one macOS 27 call, `jitteredMotionVectorsEnabled`, which here only the option `metalfx.jitteredMotionVectors` (off)
  would ask for: NGX isn't built. Every run uses the same release
  settings, `meson setup --cross-file build-win64.txt -Denable_d3d12=true -Denable_nvapi=false -Denable_nvngx=false --buildtype release --strip`, with
  llvm-mingw for the DLLs, 3Shain's Wine `v8.16-3shain` for Wine's files and LLVM 15.0.7 built without assertions. It
  checks out the whole history, so `git describe` finds upstream's last `v` tag. Stage signs `winemetal.so` ad hoc and
  adds `VERSION`, `SOURCE` and the licences (§ Releases). `.github/swtor/check-build.py` then checks the staged files
  on every run, the push's included, since the push's build is the one that ships: exactly the archive's 18 files;
  `winemetal.so` without LLVM assertion text, built for macOS 15.0 (`minos`), with an ad hoc signature that `codesign`
  verifies; and the internal Metal library (below). The job then runs the host tests in `tests/host`
  (`meson test 'host_*'`; what it leaves out is below), breaks five checks on purpose and requires each to fail, runs
  the host breaks that need macOS and requires each to fail its test (below, the host breaks), and fails on a compiler
  warning that `.github/swtor/warnings-x86_64.txt` doesn't list. Last, it uploads `mullion-swtor-<commit>` (7 days).

  The third break guards the bridge's availability checks. The build targets macOS 15.0, so clang warns
  (`-Wunguarded-availability-new`) wherever `src/winemetal/unix/winemetal_unix.c` uses Metal API that a newer macOS
  introduced outside an `@available` check, and the baseline lists none of those warnings. The control lowers
  `sparseResidencyInTiles`' macOS 26.4 check to 26.0, adds a use of a macOS 26.0 type outside any check, recompiles
  that one file and requires the warnings check to name both.

  A push runs every host test here except `host_mutate`, the portable ones too, built with Apple's clang and libc++ as
  the bridge is. A pull request leaves out the portable ones, which `Host tests (Linux)` runs. It also leaves out
  `host_tessellator` and `host_texel_forms`, unless one of their breaks is selected (below): the runner is arm64 and
  runs the x86_64 host tests under Rosetta, where the two took 295 s and 159 s side by side in run 51491236959, and the
  others at most 16 s each. `host_dxbc_hash` skips itself
  there: it needs directories of real shaders (`MULLION_HASHED`). `host_mutate` never runs there: it tests upstream's mutation
  and test-runner tools, not the driver, and its `test_runner_schedule` needs two short processes to overlap under
  `tests/run.py`'s admission, which reads the machine's real memory pressure; on the runner they once ran one after the
  other.

  The internal Metal library, `src/mullion/mullion_command.metal`, is compiled with `-std=metal3.2
  --target=air64-apple-macos15.0`: macOS 15's language and the driver's oldest macOS. Metal 3.1, the converter's
  helper shaders' language, rejects the file's lambdas (run 43511706762). Without the flags Xcode 27.2 on the runner
  built the same Metal 3.2, AIR 2.7, macOS 15.0 (the artifact of run 43502937095), most likely from
  `MACOSX_DEPLOYMENT_TARGET` in the workflow; a build without that variable gets what its Xcode defaults to.
  Every DLL that links it carries it as a byte array, today `d3d11.dll` and `d3d12core.dll`. The check reads it
  there: header bytes 6 to 9, the container version, at most 2.8 (a container tagged 2.9 gave a black screen on every
  macOS 26 Mac in d9mt); bytes 12 to 15, the macOS version, 15.0; and each function's `VERS` tag, AIR 2.7 and Metal
  3.2. The library isn't in the shader cache, so the change reconverts nothing.

  The fourth break, for the build checks, is a copy of the staged files with a file the archive doesn't ship and
  without `SOURCE`, its `winemetal.so` unsigned, with an LLVM source path appended and `minos` 26.0, and
  `d3d12core.dll`'s internal library tagged 2.9 with its first function AIR 2.9. Each of the seven has to fail.

  The build checks also compute the converter's codegen id again from the checkout (`tools/codegen_id.py`,
  [caches.md](caches.md)) and require it in `d3d11.dll` and `d3d12core.dll`, which key the shader cache on it, and in
  `VERSION`. I include the Metal compiler version in the id, so an image with another Xcode can give the same sources
  another id, and players convert every shader again once. For example, `4e3ece09bd25`, which I published for `40d7060a`
  with Xcode 27.2 (run 51509063325), is `a7809ae99087` with Xcode 26.6 (run 52489915909). The fifth break is a
  converter change the build's id doesn't follow: the id of the checkout with one comment more in
  `src/airconv/dxbc_converter.cpp`, against this build. Both DLLs and `VERSION` have to fail.

  The host breaks. Every `tests/breaks/host_<test>[.<n>].patch` is a break of the host test `host_<test>`, upstream's
  and the fork's, and the converter's `tests/breaks/d3d12_bounds_guarded.patch` and `.2.patch` are breaks of
  `host_guard_static_ranges`. `.github/swtor/breaks.py` finds them by name, applies each, builds and runs only its test,
  takes the patch back, and requires the test to have failed. A break that doesn't apply, a test that doesn't build, a
  timeout, a skip and a patch named otherwise each fail the job. A new break needs no line anywhere: the file in
  `tests/breaks/` is enough, and a break its test doesn't notice fails the run. Most of the breaks below also have to
  fail at a line that `breaks.py` names (`LINES`). The runner sets `MULLION_FAIL_FAST=1`, which ends `host_tessellator`
  at its first failure; without it, as in the step that runs the host tests, that test checks every patch and counts
  what is wrong.

  - *Where they run.* The breaks of a portable test run on Linux, each in one of four copies of the checkout, and all
    others on macOS in the build's own checkout, through meson: 80 and 46 today. `breaks.py check` prints the count.
    Before either job runs a break, it requires every break file to belong to one of the two, so a patch for a test
    nobody knows fails both jobs. Each job then names the breaks that ran and failed their test, and `Publish`
    packs and uploads only if the two lists together hold every selected break. One test is left out by name: `host_metal4_parts` runs
    Metal 4 command buffers on the GPU, which the runners have none of, so its four breaks are run on the rented M1,
    with and without Metal's validation ([gate.md § 2b](gate.md#2b-what-validation-cant-see-an-argument-table-slot-nobody-bound)).
  - *Which ones.* A push runs all of them. A pull request runs those its changed files (`--no-renames`, since its
    merge-base) can reach: the patch itself, a file it patches, a file its test is built from or is given in
    `tests/host/meson.build`, or a header one of those includes. For a test that has the converter that is any file in
    `src/airconv` and `libs`, and the headers those include from elsewhere. Five more always run, so that I see the
    runner catch a break on both platforms every time: `host_ranges`, `host_cache_prepare`, `host_codegen_id`,
    `host_layer_apply.2` and `host_texture_compression`. All of them run when the changed files can't be told, and
    when one of them says how a break is built or run: `.github/` (except Markdown), `tools/verify.sh`, any
    `meson.build`, `meson.options`, `build-win64.txt` or a submodule.
  - *The runner's own controls.* `breaks_test.py` plants a patch for a test that doesn't exist, a misnamed one, a test
    gone from `tests/host/meson.build` and a break missing from both jobs' lists, and requires each to be refused. It
    plants a break that changes nothing, one that doesn't build, one that fails at another line and one that doesn't
    apply, and requires each to be reported. It also checks what planted changes select.

  `host_layer_apply` runs the bridge's layer setters (`src/winemetal/unix/layer.c`) on a `CAMetalLayer` without a
  device while the test's main thread is held for 2 s without its run loop. Its four breaks put `dispatch_sync` back
  on `MULLION_LAYER_WAIT=0`'s path, compare a change only with the layer, not with the change still on its way to the
  main thread, leave `STATS`' `mainWaitMaxMs` without its reset, and leave out of it a change still waiting.

  `MULLION_D3D12_GUARD_STATIC_RANGES` in the converter: `host_guard_static_ranges` builds a
  compute shader that reads a constant buffer by a dynamic index, loads from a structured SRV, and stores and adds to
  a structured UAV, all through one descriptor table, and has the build's native `airconv` write it as LLVM assembly
  for that table's ranges static and volatile, with and without `-guard-static-ranges`, all four with
  `MULLION_AIRCONV_SKIP=check-counts` (`host_check_root_ranges` holds the counting). Static with the flag has to be
  volatile's output byte for byte, static without it has to differ, and the flag must not change volatile's. Its
  breaks, `tests/breaks/d3d12_bounds_guarded.patch`, `.2.patch` and `host_guard_static_ranges.patch`, leave a static
  range's SRVs, UAVs and constant buffers unchecked under the flag.

  The shader cache's key against the same switch: `host_compile_key` compiles
  `CompileFunction`'s own loop over the compile arguments, which `tests/host/compile_key.py` copies out of
  `src/d3d12/d3d12_pipeline_graphics.cpp` at build time, and requires two argument chains that differ only in
  `SM50_SHADER_FLAG_GUARD_STATIC_RANGES` to give two keys, and prints both. Its break,
  `tests/breaks/host_compile_key.patch`, leaves the flags out of the key.

  Lossless texture compression: `host_texture_compression` builds the bridge's
  `texture_compression.h` natively, requires a descriptor whose `WMTTextureInfo.uncompressed` is 1, or any with
  `MULLION_TEX_NO_COMPRESSION=1`, to have `allowGPUOptimizedContents` NO and one with neither to keep Metal's YES, and,
  where the runner has a Metal device, has Metal make a 4x and a single-sampled target each way and requires the one
  asked for back without compression (it prints whether the device compresses the other). `host_compression` runs
  `MULLION_TEX_MSAA_COMPRESSION`'s rule and lines. Their breaks: `tests/breaks/host_texture_compression.patch` leaves
  the field out of the bridge, `host_compression.patch` lets `auto` ignore the family, `host_compression.2.patch`
  leaves a resolve target's type group out.

  `MULLION_D3D12_CHECK_RANGES`'s arithmetic: `host_ranges` builds
  [`mullion_ranges.hpp`](../../src/mullion/mullion_ranges.hpp) natively and checks ranges of bytes (a sum that wraps
  past 2^64 among them), views and the address ranges they keep, the buffer a command list last found an address in,
  boxes, block-compressed extents, footprints, the bridge's Metal 4 lengths, the `MULLION-RANGE` line and the `RANGE`
  section. Its breaks: `tests/breaks/host_ranges.patch` computes a range's end as `offset + size`, which wraps,
  `host_ranges.2.patch` counts one slice of a footprint whatever its depth, `host_ranges.3.patch` computes a view's
  end as `address + size`, `host_ranges.4.patch` gives the bridge's Metal 4 length from an offset as
  `length - offset`, which wraps past the end, `host_ranges.5.patch` keeps found address ranges after a buffer is made
  or released, `host_ranges.6.patch` binds a root view by its buffer's whole length, past the 32 bits a descriptor
  keeps, `host_ranges.7.patch` counts a table at its heap's end as in the heap, `host_ranges.8.patch` keeps a command
  list's found buffer after one is, `host_ranges.9.patch` cuts a table's span to its last range,
  `host_ranges.10.patch` counts an `ExecuteIndirect`'s last command as a whole stride, `host_ranges.11.patch` counts a
  shader check's word as its value at each read instead of what it added, and `host_ranges.12.patch` doesn't read a
  device's words a last time when it ends.

  The window lines: `host_window_lines` builds [`window_lines.h`](../../src/winemetal/unix/window_lines.h) natively
  and checks the two lines against the report's patterns, the limit, and the fixture's lines. Its breaks:
  `tests/breaks/host_window_lines.patch` writes an activation alone as d9mt's visibility line, which the report would
  count as a switch, `host_window_lines.2.patch` updates the watch's last state only for the lines it writes, so the
  line after the limit starts from the wrong state, and `host_window_lines.3.patch` lets an activation line clear the
  count of lines left out, so the visibility line after it doesn't carry it. It also checks the nextDrawable line: 49
  ms writes nothing, 50 ms writes it, its limit and its count of lines left out, and `unknown` for a layer that isn't
  the watched view's. `host_window_lines.4.patch` moves its threshold to 5000 ms.

  The presenter's thread: `host_present_frames` builds
  [`mullion_present_frames.hpp`](../../src/mullion/mullion_present_frames.hpp) natively and checks the frame
  textures' bookkeeping: frames in order, three textures while the thread waits for a drawable and 140 frames go by
  (139 dropped, the newest shown), the cap of 16 overwriting the oldest frame not shown and never a held texture, an
  overwritten frame's completion showing nothing, a frame without a drawable counted as dropped, a presenter's stop
  returning at once while its thread waits 500 ms for a drawable, a `Present` going on at once one frame ahead,
  waiting for the thread two frames ahead and giving up after 100 ms while the thread waits for a drawable, a frame
  whose buffer never completes dropped once a later one does, and the dropped line. Its breaks:
  `tests/breaks/host_present_frames.patch` lets the cap overwrite a texture the thread holds, and
  `host_present_frames.2.patch` makes the stop wait for the thread to give its frame back, as a join would, and
  `host_present_frames.3.patch` lets a `Present` go on whatever the thread has shown.

  The root views' checks in the converter: `host_check_root_ranges` has the native `airconv`
  convert `host_guard_static_ranges`' compute shader for root signatures that bind its constant buffer, its SRV or its
  UAV as a root descriptor and the others through a volatile table, and for one with the table alone, with and
  without `-check-root-ranges`. The table alone has to convert byte for byte the same; each root view has to gain
  bounds compares (`icmp ult`). A second shader loads two root SRVs by the three paths a load whose check can fail
  takes (a structured load at a constant offset, four words of one at an offset the shader computes, a raw load), and
  the test traces each load's address in the LLVM assembly, by name through `getelementptr`, casts and `select`, to the
  root arguments' fields: with the flag every load of a root SRV has to pass a `select` of the view and the lock table,
  and without it none does. For `-check-descriptor-indices` it converts the shader for root signatures that put one
  kind in a table and the others in root descriptors, and traces each load of a descriptor through the table: with the
  flag every one has an index that depends on the table's count, and without it none does; a third shader does the
  same for a texture, a UAV's counter and a sampler through two tables. A fourth shader takes each path a bounds check
  takes once (a constant buffer's row, a raw load, a structured load at a constant and at a computed offset, a store),
  converted with root views (`-check-root-ranges`), a table of static ranges (`-guard-static-ranges`), a volatile
  table (`-check-descriptor-indices`, and `-guard-static-ranges` for it to change nothing) and the static table with
  both. For each kind the test finds the atomic adds to the kind's word of the lock table and the nearest branch to
  each, and follows the branch's condition through the logic that gathers the checks to the bounds compares
  (`icmp ult` and the like): one atomic per kind, behind such a branch, guarded by every bounds compare against a root
  view's length, by as many for a static range, and by compares against the table's count for the clamps; without
  the flags, none (private ticket 33). It then evaluates each guard: with every check passing it has to branch away
  from the atomic, with any one failing alone, towards it. Its breaks, `tests/breaks/host_check_root_ranges{,.2,.3}.patch`, leave a root
  CBV, SRV or UAV unchecked under the flag, `.4` to `.7` take the fallback away from the view or from one load path
  each, `.8` clamps no index, `.9` to `.14` leave the constant buffer's, the SRV's, the UAV's, the texture's, the
  sampler's or the counter's out, `.15` to `.19` leave the constant buffer's row, the raw load, the load of several
  units, the load at a constant offset and the store uncounted, `.20` the clamps, `.21` the static range's checks,
  `.22` counts each check where it fails instead of once at the return, `.23` counts every check, failed or not, and
  `.24` counts a check where it passes.
  Each fails at that view, at the trace or at that kind. DXIL's paths (`dxil_converter.cpp`) have no break here: the
  test makes DXBC only.

  #7's two fixes in the converter: `host_converter_fixes` has the native `airconv` convert a pixel shader that
  declares `v1` as a system value the converter doesn't handle, once by `dcl_input_ps_siv` (a vertex id) and once by
  `dcl_input_ps_sgv` (an instance id), and copies it to its render target. The declaration is ignored, so each has to
  convert to a `shader_main` without arguments. The same shader with a front face, which the converter handles, has
  to convert to one argument, so the check can see one. A DXIL compute shader with one typed SRV, LLVM assembly in the
  test that the converter's own LLVM makes bitcode, has to convert with floats and be refused with doubles, with
  exactly `unsupported: a typed resource of doubles`. It, `host_guard_static_ranges` and `host_check_root_ranges` make
  their shaders with [`tests/host/airconv_host.hpp`](../../tests/host/airconv_host.hpp). Its breaks,
  `tests/breaks/host_converter_fixes{,.2}.patch`, put back the `dcl_input_ps_siv` and `dcl_input_ps_sgv` cases that
  copy `v1` from an argument never chosen, of a function that has none, and `.3` takes the refusal out, so the shader
  converts. Each fails at that shader.
  The waits of `mullion::condition_variable`, the Win32 one in `src/util/thread.hpp` that every queue and completion
  thread waits on: `host_condition_variable` copies the class out of `thread.hpp` at build time
  (`tests/host/condition_variable.py`, which fails the build when it doesn't find the class and its four waits once
  each) and runs it against a `SleepConditionVariableSRW` of the test's, which wakes with nothing notified, returns
  before the time asked for, or sleeps it, and records what it was asked for (private ticket 55). A wait with a
  predicate has to return false only once its time is up, after any number of such wakeups and early returns, and
  true as soon as the predicate is; a wait until a time has to ask for the time left, and one until a time past has
  to return at once. Its breaks: `tests/breaks/host_condition_variable.patch` gives `wait_for` with a predicate back
  its one wait, upstream's, which took any wakeup for a timeout and made the queue's watch report command buffers it
  had waited on for a few ms as `MULLION-GPU-HUNG waitedMs=10000`; `.2` gives `wait_until` back upstream's
  `now - time`, a negative time that Win32 reads as about 49 days; `.3` gives `wait_until` with a predicate one wait.

  The flight dumps' cap: `host_flight_cap` builds `src/winemetal/unix/flight_cap.h` natively and requires a run of
  stuck command buffers to be dumped 8 times, the 9th to write the line once, a removed device and the exit after them
  to be dumped, `tests/flight.py`'s `busy` (8 dumps and the exit) to keep all 9, and 100 reasons to write no more
  dumps than the 16 reasons the cap remembers, and 20 dumps the file couldn't take to leave the first 8 still to
  write. Its breaks: `tests/breaks/host_flight_cap.patch` writes every dump, `.2` leaves out a reason's first dump
  after the 8th, `.3` counts a dump before the file has taken it.
- **Publish** (`ubuntu-24.04`, after `Lint`, `Host tests (Linux)` and `Build x86_64 (macOS)` succeed; a push has no
  `Lint`): requires every selected host break to have run (above), packs the artifact into `mullion-swtor-<commit>.tar.xz` and
  checks that it unpacks to the same files, hash for hash. Only for a push to `swtor-on-mac` does it upload the archive
  (§ Releases). It is the only job with `contents: write`.
- **Build x86_64** (`build-gate`, `ubuntu-24.04`, pull requests only): the required status check gate for branch
  protection on `swtor-on-mac`. Runs with `always()` so a failed or cancelled upstream job reports failure rather than
  skipped; succeeds on a docs-only pull request when `Lint` passes and `Host tests (Linux)`, `Build x86_64 (macOS)` and
  `Publish` were skipped, and otherwise requires all four to succeed.

**Runner time.** One run at a time for each branch (`swtor-<ref>`): a new push to a pull request cancels that pull
request's older run, in progress or waiting. A push run of `swtor-on-mac` in progress is never cancelled; GitHub keeps
one more waiting, which only a later push to `swtor-on-mac` replaces. Another pull request's push never drops a run.
A push run takes as long as every test and every break, so when I merge three pull requests while one runs, only the
last one's commit is built and published after it. With three pull requests open that is up to four runs at once, with
one macOS job each. A push run's Publish waits in `swtor-publish`, one for the whole repository, so two uploads never overlap. No schedule, no manual trigger. Toolchain caches are saved only on a miss. On a miss LLVM takes about 25
minutes to build; push nothing else while that runs. GitHub lets a pull request's run read only its own caches and
`swtor-on-mac`'s, so after a toolchain change LLVM builds twice: once in that pull request, once in the first push to
`swtor-on-mac`. When `.github/swtor/toolchain.zsh` builds LLVM differently, raise `LLVM_BUILD` in the workflow so the
old cache isn't used.

**Compiler cache and shared host cache.** `build-macos` compiles through pinned `ccache` (`.github/swtor/ccache.zsh setup x86_64 build-win64.txt`):
I start each push to `swtor-on-mac` with an empty compiler cache and save it under the commit. On pull requests
I restore only a matching toolchain (`ccache-x86_64-<id>-`). The id includes the Xcode version and build and
Apple clang's version. If neither the pull request nor the base has a matching cache, I save one for later
runs of that pull request. Locally,
`.github/swtor/ccache.zsh local` shares `${MULLION_CACHE_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/mullion}/ccache` across
worktrees (`CCACHE_MAXSIZE=10G`, `CCACHE_BASEDIR=$PWD`, `CCACHE_NOHASHDIR=true`, `CCACHE_SLOPPINESS=time_macros`,
bypassed when `CCACHE_DISABLE` is set or `MULLION_NO_CCACHE=1`; `meson.build` defines no precompiled headers),
`.github/swtor/ccache.zsh stats` prints cache statistics, and `.github/swtor/toolchain.zsh` shares content-stamped
downloads (`downloads/<sha256>/`), unpacked/built toolchains (`deps/wine-*`, `deps/llvm-mingw-*`, `deps/llvm-*`), and
bare git mirrors (`mirrors/*.git`, preserving unchanged file mtimes on submodule re-apply via `git read-tree --reset -u`)
under atomic `mkdir` locks. For fast local verification, `tools/verify.sh --scope auto|docs|ci|airconv|d3d12|tests|full`
classifies the diff against `origin/swtor-on-mac` and runs only the touched checks and portable host tests via shared
`ccache`; `--tests <test>[,<test>...]` runs the named ones.

**Warnings.** The step prints every distinct warning of the build. When a change removes a warning or has to keep a new
one, copy that list into `.github/swtor/warnings-x86_64.txt` in the same pull request.

**What this fork doesn't build.** Upstream's `ci.yml` built eight variants. SWTOR's DirectX 12 client is a 64-bit
program in an x86_64 Wine under Rosetta, and the app installs only `x86_64-windows` and `x86_64-unix`, so the fork
leaves out:

- the 32-bit (`i386-windows`) build: SWTOR's DX12 client has no 32-bit part;
- ARM64EC/ARM64X and the native arm64 macOS build: the engine the app ships is x86_64;
- the gcc builds and the debugoptimized builds. Upstream's releases pack the gcc build, made with whatever Homebrew
  mingw-w64 the runner installs that day; the fork builds the DLLs once, in release, with llvm-mingw pinned by version
  and hash, as upstream's clang release job and host tests do;
- NVAPI and NGX (`nvapi64.dll`, `nvngx.dll`): Apple GPUs have neither;
- upstream's self-hosted GPU tests, which run on a rented Mac instead, and its packaging and release jobs.

**Upstream's workflows.** `ci.yml` (CI Build) and `game-reports.yml` (Game reports) are deleted on `swtor-on-mac`.
`ci.yml` had a cron every five days whose `keep-toolchains` job rebuilt the two macOS LLVMs (x86_64 and arm64) whenever
their cache had expired, and it builds every variant above; `game-reports.yml` writes upstream's wiki from its
discussions. Deleting them fails closed: a later upstream change to either file stops the merge with a modify/delete
conflict, where gating them with an `if:` would let a job upstream adds run here. An upstream merge must keep both
deleted and check that it brings no other file into `.github/workflows/`.

## Releases

Every push to `swtor-on-mac` whose run is green publishes its build as one asset of the pre-release `swtor-builds`:

    https://github.com/jdrly/mullion/releases/download/swtor-builds/mullion-swtor-<full sha>.tar.xz

- **The release.** One rolling pre-release, never marked latest. Its tag `swtor-builds` is lightweight, so
  `git describe` skips it, and it isn't a `v` tag, which belongs to upstream's numbering. The workflow creates it once,
  with the first upload, and then never moves it. An asset is never replaced; the 30 newest stay. After an upload the
  job downloads the asset by its URL, compares it with the SHA-256 and size GitHub reports, and fails if
  `releases/latest` is `swtor-builds`.
- **The archive.** `x86_64-windows/{d3d10core,d3d11,d3d12,d3d12core,dxgi,winemetal}.dll`, `x86_64-unix/winemetal.so`,
  `VERSION`, `SOURCE`, `LICENSE`, `licenses/` with llvm-mingw's MinGW-w64 runtime notices in `licenses/mingw-w64/`
  (the DLLs link that runtime statically), and `LICENSE-LLVM.txt` (LLVM 15.0.7's, copied from `.github/swtor/` and
  checked by hash: airconv links LLVM into `winemetal.so`; llvm-mingw's licence for the libc++ in the DLLs is the same
  file). Names sorted, owner 0, the commit's time on every file, one xz thread: the same files give the same archive.
  The DLLs are llvm-mingw's (clang), not the gcc build upstream's releases ship.
- **`VERSION`.** Line 1 is `git describe` (`v0.5-alpha.3-<n>-g<hash>`), then `commit:` (the full sha), `codegen:`
  (the first 12 hex digits of the codegen id that keys the shader cache, then `(airconv <AIRCONV_VERSION>)`), `toolchain:` (Xcode, macOS SDK, `metal --version`, LLVM,
  llvm-mingw and its clang) and `built:` (the run's URL).
- **`SOURCE`.** The repository and the commit the files are built from, as LGPL 2.1 asks.
- **How the app pins it.** The run's summary prints the pin in the form `src/som.sh` takes: `MULLION_URL`,
  `MULLION_API_URL` (the asset's API address), `MULLION_SIZE`, `MULLION_SHA256` and `MULLION_COMMIT`. The app checks
  size and hash on download; refusing an archive whose `VERSION` names another commit comes with its pin of the fork
  (private ticket 11).
- **Who gets it.** Not players, until the GPU gate has passed on that commit (private ticket 15). Until then a fork
  build reaches only development builds of the app. A pull request's run packs the archive but uploads nothing.
