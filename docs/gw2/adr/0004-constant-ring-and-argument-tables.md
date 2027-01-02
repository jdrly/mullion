# Whole constant buffers go to a ring, and an argument table brings its own bindings

Decided 2027-01-02. Status: accepted. Source: #734.

An engine can update constant buffers whole thousands of times in a frame, and set every texture and sampler slot again
each time it changes a shader. Upstream passes each of these calls on to the encoding thread: a rename of the buffer, or
a binding for the thread's own arrays, with a reference taken and given back. Most of that is replaced by the next call
or belongs to a slot the shader never reads.

## Decision

**`UpdateSubresource` of a whole constant buffer writes to a ring.** On the immediate context the bytes go to the next
free place in a block of shared memory, and nothing is recorded. The context's draws and dispatches read them there
(`src/d3d11/d3d11_constant_ring.hpp`). A buffer over 64 KB, more than one slot shows a shader, is renamed by a command
as before.

**Whatever else needs the buffer gets its own memory first.** Before a map, a copy, an update of a part, or a command
list, the context writes the newest contents to the buffer's own memory and gives up its place in the ring. I call that
settling. It has no exception for contents that are about to be overwritten or a buffer the game has released, because a
recorded command list can still name that memory.

**Nothing is written over what the GPU may still read.** A block of 4 MB is used again only when it holds no buffer's
newest contents and the GPU has finished the last chunk that read it. Until then the ring takes another block, so it has
no size a frame could overflow. A block that isn't needed for 16 chunks is freed.

**A buffer keeps its place for four chunks.** One that no chunk updates for that long is settled, so that its block
comes free. So is one that only the ring still holds when the game flushes, because the game may expect it to be gone
then.

**Up to 1024 bytes, contents that are there already aren't written again.** The update compares them with the buffer's
place in the ring, if the same chunk wrote it. After a map, a copy or a commit there is none to compare with, so nobody
has to remember what was written.

**An argument table brings its own bindings.** When a draw or dispatch needs a table, the context lists what is bound to
the slots its shader reads, and the encoding thread fills the table from that list. Setting a constant buffer, a shader
resource or a sampler changes the context's state and records nothing. Only unordered access views are still bound on
the encoding thread. The list has plain pointers: the chunk, or the command list, holds the references to what they
name, and a chunk takes one of each resource.

## Consequences

- Code that reads or writes a constant buffer's own memory has to call `SettleConstants` first. A missing call means old
  contents, which `tests/host/d3d11_bindings.cpp` looks for: it runs the real contexts on a software Metal and compares
  what each draw reads with a model of the same calls.
- The encoding thread has no copy of the bindings that could differ from the context's, so nothing restores them after a
  command list or a swap of context states. Unordered access views, vertex buffers, the index buffer and stream output
  targets still have theirs.
- A resource says twice which render pass used it last, once for the immediate context and once for the deferred ones.
  So the immediate context, which has one thread at a time, needs no atomic exchange to write its own.
- Updates on a deferred context, and of a part of a buffer, take the same way as before.

## Rejected

- **A ring that starts empty with every chunk.** Contents outlive the chunk that wrote them, so each commit would have
  to settle every buffer with new ones, which is the work the ring takes away.
- **A ring of a fixed size.** What doesn't fit would have to take a second path, or wait for the GPU.
- **Write-combined memory.** The comparison reads the ring, and reading such memory is slow.
- **Marking the encoding thread's slots as stale and sending only those.** A change of shader makes nearly all of its
  slots stale, so the list would be about as long, with two references for each binding.
