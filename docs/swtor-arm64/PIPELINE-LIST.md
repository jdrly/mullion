# Pipeline lists

A pipeline that is first compiled when a program draws with it makes the frame late. A pipeline list names pipelines a
program will ask for, and Mullion makes them in the background as the program's first Direct3D 12 device starts. They go
to the pipeline archive, where the program's own pipelines are then found.

`d3d12.pipelineList` in `mullion.conf` or `MULLION_CONFIG` is the list's full path, as the program sees it. It is empty
by default. The list works for any program and has no shader in it: it names each by its SHA-1, and Mullion takes them
from files that lie beside the executable.

## What a launch does

A stamp in the shader cache says how far a list has come. It is kept for the list's SHA-256, the size and time of each
file its shaders are from, the GPU, the converter and every option that changes a pipeline. When one of those changes,
the list starts over.

| Stamp | What the launch does | Threads | After it |
|---|---|---|---|
| None | Makes every pipeline, and writes the archive | Half the CPUs, utility QoS | Built, once all are made and all are in the archive's files |
| Built | Looks every pipeline up in the archive's files, and compiles what isn't there | A quarter of the CPUs, background QoS | Verified, once none was missing |
| Verified | Leaves the list alone | None | Verified |

- A launch that ends early loses only what its last archive file would have had. The next one goes on from there.
- With fewer archive files than the stamp was written with, the list starts over. What is left in the archive is found
  there and not compiled again.
- The pipelines the program made in earlier launches (`MULLION_PIPELINE_REPLAY`) come first, on the same threads.
- A list that can't be used is left out with one warning, and so are pipelines whose shaders aren't found. The program
  goes on as it would without them.

## The file

Every number is little-endian. `u8` has one byte and `u32` four, and nothing is padded.

| Header | Size | |
|---|---|---|
| Magic | 8 | `D3D12PLS` |
| Format | `u32` | 1. A build reads its own format and no other |
| Digest | 32 | SHA-256 of all that follows the header |

The body is six tables in this order, each a `u32` count and then its entries. Nothing follows the last. A list is
read whole or not at all: an index outside its table, a value Direct3D doesn't have or a byte left over refuses it. It
has 16 MiB at most.

**1. Modules**, 16 at most: the files that have the shaders.

| Field | Type | |
|---|---|---|
| Length | `u8` | 1 to 128 |
| Name | bytes | A file name beside the executable: letters, digits, `.`, `_`, `-` and spaces, with no folder, no `.` or space at either end, and no device name such as `NUL`. The file has 1 GiB at most |

**2. Shaders**

| Field | Type | |
|---|---|---|
| Stage | `u8` | 0 vertex, 1 pixel |
| SHA-1 | 20 bytes | Of the whole DXBC container, header included |
| Size | `u32` | The container's, 32 at least |
| Module | `u32` | Index of the file that has it, uncompressed and in one piece, at any offset |

**3. Root signatures**

| Field | Type | |
|---|---|---|
| Length | `u32` | 64 KiB at most |
| Blob | bytes | As `CreateRootSignature` takes it |

**4. Input layouts**: a `u32` count, 32 at most, then as many of these. They are the fields of
`D3D12_INPUT_ELEMENT_DESC`.

| Field | Type | |
|---|---|---|
| Length | `u8` | 1 to 64 |
| Semantic name | bytes | Printable ASCII with no space |
| Semantic index, format, slot, offset, class, step rate | 6 `u32` | |

**5. States**

| Field | Type | |
|---|---|---|
| Blend | 10 `u8` | Blend enabled, logic operation enabled; source, destination and operation for color, then for alpha; logic operation; write mask. One for all render targets |
| Alpha to coverage | `u8` | 0 or 1 |
| Depth bounds test | `u8` | 0 or 1 |
| Topology type | `u8` | 1 point, 2 line, 3 triangle |
| Sample mask | `u32` | |
| Samples | `u32` | 1 to 32 |
| Depth format | `u32` | `DXGI_FORMAT`, 0 for no depth buffer |
| Render target count | `u32` | 8 at most |
| Render target formats | `u32` each | `DXGI_FORMAT` |

**6. Pipelines**, the likeliest first, since they are made in this order.

| Field | Type | |
|---|---|---|
| Vertex shader | `u32` | Index of a vertex shader |
| Pixel shader | `u32` | Index of a pixel shader, 0xffffffff for none |
| Root signature, input layout, state | 3 `u32` | An index each |

The depth bounds test is in a state because GPUs before Apple10 have none, and a pipeline that asks for it gets another
pixel shader there. Culling, depth bias and the depth and stencil tests aren't, because Metal has them in no pipeline.
Mullion compiles a few pipelines another way for them all the same: wireframe, multisampled lines, conservative
rasterization, a forced sample count, and a depth bias or a depth or stencil test without a depth format. Those may not
be found in the archive, and the program then compiles them as it would without a list.

Format 1 has no compute, geometry, hull or domain shaders, and no blending that differs between render targets.
