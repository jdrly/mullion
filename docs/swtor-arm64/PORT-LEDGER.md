# What came from gw2-on-mac, and what didn't

`swtor-arm64` left `gw2-on-mac` at `08d5d969`. The two share `src/mullion`, `src/winemetal`, `src/airconv` and
`src/util`, and I never merge one into the other. This file has every commit of `gw2-on-mac` since then that touches
one of the four, up to `ab376dd6`, oldest first, with what I decided:

- `ported <sha>`: it is here. The SHA is `gw2-on-mac`'s, as `git cherry-pick -x` writes it.
- `not needed: <reason>`: it does nothing for this branch.
- `owed: <issue>`: it should come, and the issue tracks it. `not filed` is one without an issue yet.

A commit can need more than one. Direct3D 12 doesn't use `ArgumentEncodingContext`, the staging rings, the resource
initializer or the task scheduler: those serve Direct3D 11 alone.

| Commit | What it does | Disposition |
|---|---|---|
| `16332484` | Keeps freed buffers resident for reuse | not needed: leaves out the buffers Direct3D 12 registers itself, so only Direct3D 11 is faster |
| `2c56f2de` | Fixes a crash where a render pass takes only part of a depth-stencil clear | ported `2c56f2de` |
| `6dc77352` | One bridge call per Metal 4 encoder | not needed: Direct3D 11's encoders alone |
| `64ba7496` | Direct3D 11 writes its staging memory itself; the log names Metal's own cache folder | `cache.c` and its test: ported `64ba7496`. The rest, not needed: Direct3D 11's uploads alone |
| `90552c2f` | Reuses more Direct3D 11 textures; a texture's first contents aren't lost when the initializer is full | The pool, not needed: Direct3D 11 alone. The lost contents: ported `90552c2f` |
| `87ac7551` | A staging block in use isn't released as idle | not needed: Direct3D 11's rings alone, and only speed |
| `06a142e3` | Converts shaders faster | ported `06a142e3`. Direct3D 12 converts through the same code. It changes the codegen id, below, so every cache starts cold once |
| `e0667cdc` | Reads the GPU's statistics off the render thread and records hitches | The statistics: ported `e0667cdc`. Direct3D 12 read them on its queue's thread too, under `MULLION_DIAG=profile` alone. The hitch records, not needed: Direct3D 11's chunks |
| `d0d6cfa2` | Paces Direct3D 11 frames on the screen's exact refresh; sets the scaler's `hdr` | The pacing, not needed: made for Direct3D 11. Direct3D 12 calls `PaceToScreen` too, and I keep it as it is here. `hdr`: ported `d0d6cfa2`. Direct3D 11's upscaler left it unset |
| `084a2a61` | Encodes Direct3D 11 draws with less work | not needed: Direct3D 11's encoders alone |
| `06ef151e` | The shader store's writer ends its borrows with each write; fewer Direct3D 11 compile threads | `cache.c`: ported `06ef151e`, below. `mullion_tasks.hpp`, not needed: Direct3D 11's compile pool alone |
| `a5902ac9` | Keeps Direct3D 11 render passes open across uploads | not needed: Direct3D 11's passes alone |
| `ddbfa920` | Counter buffers are shared memory; `Allocation::decRef` acquires before it frees | `decRef`: ported `ddbfa920`. The rest, not needed: Direct3D 11's counters and code that isn't here |
| `0896abdf` | Host tests on Linux, and the casts g++ wants | ported `0896abdf`: `airconv_public.h` with the `Host tests` job, `mullion_context.cpp` with `2c56f2de`, whose test compiles it |
| `4bba23f7` | The last `decRef` acquires what the others released; Direct3D 11 copy and initializer order | ported `4bba23f7`, with a test of its own for the copies: the texture snapshots its test needs aren't here. Direct3D 12 counts its buffers, textures, samplers, fences and scalers with the same `decRef` |
| `c11b904c` | A ring block Metal refused has no room | The block: ported `c11b904c`. The changes to `host-tests.py`, not needed: this branch has its own, which reads every test here |
| `cac82c01` | A write to a buffer without memory is dropped | The bridge's half, which serves both, and the ring's: ported `cac82c01`. `StagingSlice`, not needed: `64ba7496`'s, which isn't here, so every write to staging memory goes through the bridge. `host-tests.py`, not needed: as for `c11b904c` |
| `ab376dd6` | Removes the check for click-through overlay windows | ported `ab376dd6` |

## Commits of upstream

I don't merge upstream here either. These commits of `dttdrv/mullion` I compared with `b52afe2b` one at a time, and took
only what was missing and stands on its own. Those of `src/d3d12` do nothing for `gw2-on-mac`, which doesn't build
Direct3D 12. For a change to the shared code the last column has its disposition there.

| Commit | What it does | Here | `gw2-on-mac` |
|---|---|---|---|
| `ce827422` | A clear that joins an earlier clear pass isn't lost to a discard before it | ported `ce827422`, with `6969d75c` | not needed: Direct3D 12 alone |
| `6969d75c` | Takes back the half of `ce827422` that folded clears into attachments that load nothing | ported `6969d75c` | not needed: Direct3D 12 alone |
| `6de0fbd7` | Binds a list's compute arguments again after a clear in its open pass; keeps the in-pass stencil clear to passes as large as the view | The bindings: ported `6de0fbd7`. The stencil clear, not needed: `f921dcaa` has the same check | not needed: Direct3D 12 alone |
| `148c7c30` | A clear or resolve that joins the pass before a barrier is ordered after it | ported `148c7c30` | not needed: Direct3D 12 alone |
| `567a8db6` | What a copy or dispatch writes after a discard, in the pass open at it, is loaded | ported `567a8db6`, without its lines for `4b457e19`, which isn't here | not needed: Direct3D 12 alone |
| `b5423448`, `1d589083` | GPU tests of the discards above | ported `b5423448`, `1d589083` | not needed: Direct3D 12 alone |
| `7b04df73` | A lookup finds a shader whose write to the store is still queued | ported `7b04df73`, below | owed: not filed |
| `6940ef6b` | Zeroes a reused render target before a clear of part of it | not needed: no such target takes a released one's memory here, below | not needed: Direct3D 12 alone |
| `9a0e1c80` | The first list to run zeroes a reused render target, not the first recorded | not needed: as for `6940ef6b` | not needed: Direct3D 12 alone |
| `65a69e92` | One Metal pipeline for each set of targets a Direct3D 12 pipeline writes | owed: not filed, below | not needed: Direct3D 12 alone |
| `31f1ba34`, `ad79c501` | Per-command-buffer Metal 4 residency uses open-addressed C pointer sets and batched adds (`#838`) | ported `31f1ba34` / `ad79c501`, with `metal4_ptr_set` in `mullion_metal4_state.h` | owed: not filed |
| `b4f891ca`, `1ae805f5`, `06940bcf` | Per-encoder Metal 4 blit and acceleration-structure hazard tracker (`#839`), preserving texture residency flags | ported `b4f891ca` / `1ae805f5` + `06940bcf`, with `metal4_hazard_tracker` in `mullion_metal4_state.h` | owed: not filed |

**`6940ef6b` and `9a0e1c80` repair something this branch no longer does.** A committed render target or depth buffer that
must start as zeros could take a released one's memory, and was zeroed while lists were recorded, in an order that need
not be the one they run in. `9a0e1c80` moves that to the queue. Here such a texture gets memory of its own instead, so
there is nothing to order. The price is a new allocation each time one is made again.

**`65a69e92` needs a pull request of its own, with a GPU run.** It makes the pipelines of mixed passes with Metal 4's
compiler while the queue is Metal 3's, which is what SWTOR runs on, and its limits come from measurements on an M5 Max.
It is a matter of speed, not of correctness. It also changes `winemetal.h`, which the converter includes, so the codegen
id would change and every shader convert again.

## My own changes to the shared code

What I changed here first, and what becomes of it on `gw2-on-mac`. Its bridge has the same Metal 4 code, which its
Direct3D 11 can run on.

| Change | Where | `gw2-on-mac` |
|---|---|---|
| A wait looks for an error every 10 ms, not every second | `winemetal_unix.c` | owed: not filed |
| A command buffer that is never committed is ended before another takes its allocator | `winemetal_unix.c` | owed: not filed |
| Draws and dispatches without a pipeline are left out, in whichever call they come | `winemetal_unix.c` | owed: not filed |
| A compute encoder leaves no slot of its argument table set, a function table's included | `winemetal_unix.c` | owed: not filed |
| A frame dropped for want of a drawable waits out no sync interval, and the drawable thread's closure keeps nothing | `mullion_presenter.cpp`, `.hpp` | owed: not filed, with `fbfdb033`, whose thread it is |
| A view winemac.drv gives again after its release is watched again, and a watch keeps no view alive | `winemetal_unix.c` | not needed: it has no `MullionViewWatch`, which came with `fbfdb033` |

`tests/host/metal4_buffers.cpp` and `metal4_parts.py` test the first four and go with them. None of these changes the
codegen id.

## The codegen id

`06a142e3` changes the converter's sources, and with them the `MULLION_CODEGEN_ID` that keys the shader cache. Both ids
are for LLVM 15.0.7 and Xcode 27.2's Metal compiler, "Apple metal version 32023.922 (metalfe-32023.922.4)", as
`tools/codegen_id.py` computes them:

| | `MULLION_CODEGEN_ID` |
|---|---|
| before, and in the `VERSION` of `21cb435e` | `6eaa238385ed1933f534a9909e8d734747558e341f83b896d76308574c296cff` |
| with `06a142e3` | `e1cea73d81e8397a7d0ca1b408bbf251e633f8b4c4631910c781100da5bbb172` |

The commits of upstream above don't change it.

The first start with the new id converts every shader again. The converter isn't meant to give other output:
`AIRCONV_VERSION` stays 153.

## cache.c

`b81b4202` brought the borrow fix here first, as `WMTCacheWrite` in `src/winemetal/unix/mullion_cache_write.h`, so that
`tests/host/cache_write.c` can test it on Linux. It binds, steps, resets and clears as `06ef151e` does in `cache.c`
itself. `gw2-on-mac` doesn't need the helper.

The Objective-C classes are `MullionCacheReader` and `MullionCacheWriter` here, and `CacheReader` and `CacheWriter` on
`gw2-on-mac`. A Direct3D 9 process here can load a second Metal bridge with classes of the old names, and Guild Wars 2
has no such bridge.

`7b04df73` added a third class here, `MullionQueuedWrites`: the writes that are still queued, which a lookup asks first.
`gw2-on-mac` is owed it. The helper's call, the names and this commit are the only differences between the two branches'
`cache.c`, and this commit's checks the only one between their `tests/host/shader_store.c`, which needs a Mac.
