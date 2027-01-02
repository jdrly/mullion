# A constant row that a shader names becomes a uniform, up to 60 of them

Decided 2027-01-02. Status: accepted. Source: #732.

In Direct3D 11 a constant buffer row past the bound ones reads as 0, and so does every row of a slot with nothing bound.
The converter checks each read for that. Until now it chose the address: the row in the buffer, or a row of zeros in the
shader's own constants. Apple's compiler loads a constant once for the whole draw and keeps it in a uniform register,
but not when the address can be in either of two kinds of memory. So every pixel loaded every constant again.

## Decision

**The address stays in one kind of memory, and the check moves to the value.** For a row the shader names, the
converter clamps the row's number to the bound rows, loads the row, and then takes the loaded value or 0.

**With nothing bound, the row comes from the slot's own entry in the constant buffer table.** That is the 16
bytes the shader has just read the buffer's address and size from, so they are always there. The buffer's address is
not enough: a range of `*SetConstantBuffers1` that starts past the buffer's end has the size 0 and an address in memory
that isn't the buffer's. Reading it could fault, even with the value thrown away.

**At most 60 rows in one Metal function.** An Apple10 GPU has 256 uniform registers, which hold 64 rows, and the
compiler needs some for other things. What doesn't fit is spilled, and every pixel reads it back. The rows after the
first 60 that the converter meets are read as before.

**Where two stages share a function, only one gets this.** A vertex and a hull shader become one Metal function, and so
do a domain and a geometry shader. Both would count rows for the same registers, so it is the hull or the domain
shader, whose constant buffer table is the function's first.

**Computed rows and Direct3D 12 stay as they were.** A row the shader computes can't be a uniform. Direct3D 12's
constants come through root signatures, which the converter reads in another way, and GW2 doesn't use them.

## Consequences

- Every shader converts and compiles once more, because `AIRCONV_VERSION` is raised.
- The converter needs no promise from the code that binds buffers. What it reads is there whatever is bound.
- In a shader with more than 60 rows, which ones become uniforms follows from the order of its instructions, not from
  how often each is read.
- Single pixels of a pixel shader can round differently, mostly by 1/255. Pixel shaders allow fast maths, and Apple's
  compiler groups the arithmetic in another way once the loads are gone. With fast maths off before and after, 163
  recorded pixel shaders drew the same pixels.
- I measured the limit on an M5 Max. Every GPU gets the same one.

## Rejected

- **A readable buffer behind every slot, kept by the runtime.** The clamp alone would then do, and on an M5 Max the
  shaders come out the same. But each path that binds a buffer would have to keep that promise, and the one that
  forgets it makes the GPU fault.
- **No limit.** A shader that reads 128 rows then spills 608 bytes for each pixel, and one with 256 rows 2,656. With
  the limit neither spills.
- **The same for computed rows.** Their loads stay in every pixel either way, and choosing the value made a
  shader with hundreds of rows take about 25 times the GPU time (`dttdrv/mullion#32`).
