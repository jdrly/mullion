# Caches

What the driver keeps between starts, what each one is keyed on, and what makes it start cold. The decision behind
the converted-shader cache's key: [ADR 0003](adr/0003-shader-cache-keyed-on-codegen.md).

| Cache | Where | Key | Starts cold when |
|---|---|---|---|
| Converted shaders | `<user cache>/mullion/<exe>/shaders_<metal>.v<tag in decimal>.db` (SQLite, WAL), table `cache_<tag>`: one file per identity since upstream batch 3 (upstream's `0643542`) | SHA-1 of the codegen id, the macOS build, the GPU's model name, the function name, the shaders' digests and every compile argument (`CompileFunction`, `src/d3d12/d3d12_pipeline_graphics.cpp`) | The codegen id changes, or the macOS build, or the GPU's model |
| Pipeline archives | `pipelines_<metal>_<tag>_<n>.metallib` beside it (`MTLBinaryArchive`, `src/d3d12/d3d12_device.cpp`) | Metal's own, by the function's content; the name keeps one identity's shards together | The codegen id changes, or the macOS build |
| A game's pipeline library | The game's file (`ID3D12PipelineLibrary`) | Its header's version is the tag's low 32 bits; its shaders are stored under the keys above | The same: another tag's library fails to load with `D3D12_ERROR_DRIVER_VERSION_MISMATCH`, another GPU model's with `D3D12_ERROR_ADAPTER_NOT_FOUND`, and the game builds a new one |

`<metal>` is the Metal version shaders are converted for (310, 320, 400). `<tag>` is 16 hex digits, the first 8
bytes of SHA-1 over the codegen id and the macOS build (`src/mullion/mullion_cache_identity.hpp`).

## The GPU's model

The keys and a pipeline library's header name the GPU by the first 8 bytes of SHA-1 over its name (`Apple M1`,
`cache::GPUModel` in `src/mullion/mullion_cache_identity.hpp`). They held its `registryID` before, which macOS gives
anew at every restart, so each restart of the Mac converted every shader again.

The first start of a build with this change converts the shaders once more, with the same codegen id: the rows under
the old keys stay in the file, unread, until the codegen id or the macOS build changes. The tag is the same, so the
pipeline archives stay. A game's pipeline library saved before the change is refused once, with
`D3D12_ERROR_ADAPTER_NOT_FOUND`.

## The codegen id

`tools/codegen_id.py`, which the build runs every time (`meson.build`), writes `MULLION_CODEGEN_ID` into
`mullion_codegen.h`, and the build's output prints it. It is SHA-256 over:

- every file under `src/airconv` and `libs/DXBCParser`, and every file of the tree that they include with quotes,
  found by name under `src`, `include` and `libs`, and what those include. Today that adds `include/adt.hpp`,
  `include/ftl.hpp`, `include/tl/generator.hpp`, the Direct3D headers of `include/native/directx` the converter reads,
  `src/mullion/mullion_command_constants.hpp` and `src/winemetal/winemetal.h`. Each file as its path, its length and
  its bytes, by path;
- LLVM's version (`LLVM_VERSION_STRING` of the LLVM the converter links);
- the first line of `xcrun -sdk macosx metal --version`, the compiler of the converter's `.metal` helpers;
- `AIRCONV_VERSION`.

It is a hash of the sources, not of the object code as in d9mt (ADR 0003): the runner and a Mac build one tree to
one id. The cost is that any byte of those files changes it, a comment too, and with it every player converts every
shader again once. `src/winemetal/winemetal.h` is the biggest such input: every new bridge call changes it.
`AIRCONV_VERSION` stays in the tree as upstream keeps it; raising it changes the id, and forgetting to raise it no
longer serves a stale shader.

The build checks itself: `.github/swtor/check-build.py` computes the id again from the checkout and requires it in
`d3d11.dll`, `d3d12core.dll` and `VERSION` (docs/swtor/README.md § CI).

Since upstream batch 3 the file also holds a shader's stored reflection (upstream's `91e65c8`), a DXIL library's list of
ray tracing shaders and a ray tracing shader's conversion (`72f0ca7`, `9139ade`). Their keys don't hash the codegen id
as a converted function's does: they are one identity's because the file and its table are.

## When the cache opens

Once per process, Metal version and DLL, at the first pipeline (or just before the session header, which opens it):

1. Under the writers' lock (`<file>-lock`), the bridge makes this tag's table in this identity's file, drops every
   other `cache_*` table there in one transaction (a file of one identity has none), and counts this table's rows
   (`WMTCachePrepare`, `src/winemetal/unix/cache_prepare.h`). Every writer takes that lock for each write, so nothing
   is written during the count.
2. It removes the archives of this Metal version whose names don't carry this tag, those of upstream's naming
   (`pipelines_<metal>_<n>.metallib`) included.
3. It removes the files of this Metal version's other identities, `shaders_<metal>.*` but this identity's, with their
   journals and locks, the single file of the fork's builds before upstream batch 3 (`shaders_<metal>.db`) among them,
   and counts their `cache_*` tables and their bytes. Upstream's writer would remove the same files when it opens, not
   counting them; it finds none left.
4. The driver writes one line: `Mullion: cacheOpen shaders= codegen= build= entries= sizeMiB= droppedTables=
   droppedShards= droppedMiB=` (docs/swtor/README.md § Log lines).

When a device opens the archive, after the cache has opened, upstream's `WMTRemoveOtherVersions` (`fc2f2df`, batch 4)
removes the files of this Metal version named `pipelines_<metal>_*` but not with this identity's prefix, uncounted:
upstream names the files by `AIRCONV_VERSION` (`pipelines_<metal>_v<version>_<n>.metallib`), the fork by its tag,
which holds it. After step 2 it finds only what step 2 leaves: files of other identities that don't end in `.metallib`
(a `.metallib.new` a write left), and shards another identity's process wrote since this one opened its cache.

Since upstream batch 4 (`055ab02`) the store also records which pipelines the archive holds, as rows of this identity's
table, written once a shard is written. A pipeline so recorded isn't compiled ahead on the compile threads: its first
draw makes it from the archive, on the thread that records the draw, and the `ARCHIVEDRAW` section after `STATS` counts
those (docs/swtor/README.md). A record the archive doesn't honour (an unreadable shard, a pipeline Metal didn't add)
makes that draw compile it there.

An old identity's file is removed whole, so the cache shrinks to the new identity's entries. A process that still has
the old file open (an older build running beside the new one) keeps it until it ends.

A stored shader Metal refuses is deleted and converted again, as before; the `STATS` line's `CACHE rejected=` section
counts them.

## Metal's own index

Metal keeps an index of its archives, `archiveUsage.db`, in the cache folder Mullion gives it. Its map holds at most
1 MB and Metal never trims it; once full, every write to it fails. When a process starts alone in that folder and
finds the index at 768 KB or more, it removes the index before Metal opens it, and Metal makes a new one
(`remove_archive_folders`, `src/winemetal/unix/cache.c`, upstream's `d5d6a34c`). The converted shaders and the
pipeline archives are other files and stay.

## What a release note says

A build whose `VERSION` codegen line differs from the build before:

> The first start after this update compiles shaders again, and takes longer. The starts after it don't.

A macOS update does the same without a new build. The `cacheOpen` line of that first start shows `entries=0`, the old
file's tables in `droppedTables` and its size in `droppedMiB`.
