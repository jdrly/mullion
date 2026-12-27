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

## The codegen id

`06a142e3` changes the converter's sources, and with them the `MULLION_CODEGEN_ID` that keys the shader cache. Both ids
are for LLVM 15.0.7 and Xcode 27.2's Metal compiler, "Apple metal version 32023.922 (metalfe-32023.922.4)", as
`tools/codegen_id.py` computes them:

| | `MULLION_CODEGEN_ID` |
|---|---|
| before, and in the `VERSION` of `21cb435e` | `6eaa238385ed1933f534a9909e8d734747558e341f83b896d76308574c296cff` |
| with `06a142e3` | `e1cea73d81e8397a7d0ca1b408bbf251e633f8b4c4631910c781100da5bbb172` |

The first start with the new id converts every shader again. The converter isn't meant to give other output:
`AIRCONV_VERSION` stays 153.

## cache.c

`b81b4202` brought the borrow fix here first, as `WMTCacheWrite` in `src/winemetal/unix/mullion_cache_write.h`, so that
`tests/host/cache_write.c` can test it on Linux. It binds, steps, resets and clears as `06ef151e` does in `cache.c`
itself. `gw2-on-mac` doesn't need the helper.

The Objective-C classes are `MullionCacheReader` and `MullionCacheWriter` here, and `CacheReader` and `CacheWriter` on
`gw2-on-mac`. A Direct3D 9 process here can load a second Metal bridge with classes of the old names, and Guild Wars 2
has no such bridge. The helper's call and these names are the only differences between the two branches' `cache.c`, and
`tests/host/shader_store.c`, which needs a Mac, is the same file on both.
