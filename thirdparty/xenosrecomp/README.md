# XenosRecomp translator

Source: https://github.com/hedge-dev/XenosRecomp at 990d03b28a27b50277ee5d8d942e1c5f873869d1 (MIT, see LICENSE.md).

Only the Xenos microcode -> HLSL translator is used (`shader_recompiler.*`, `shader*.h`, `constant_table.h`, `shader_common.h`). The tool's `main.cpp`, DXC wrapper and cache writer are not used. sst_rematch translates and compiles the game's shaders at build time (`tools/shader_bake`, embedded in the exe as a pack) and any others at runtime (src/gpu/native/shader_cache.cpp), with DXC loaded from `dxcompiler.dll` in both cases.

Local changes (built with 'SST_RECOMP'):

- `shader_recompiler.cpp`: extra interpolators NORMAL0, TANGENT0, BINORMAL0, POSITION1 that Sega Superstars Tennis passes between stages.
- `shader_recompiler.cpp`: relative constant addressing (`c[a0+n]`, `c[aL+n]`, e.g. skinning palettes) reads a raw view of the constant buffer (`SST_CONST_REL`, bound at b3 / b4 space4); the const slot of each operand follows Xenia's `src_const_is_addressed`. Upstream asserted on 83 of the game's shaders and mis-indexed in release builds.
- `shader_recompiler.cpp`: vertex-shader exports with no matching interpolator are written to a scratch variable instead of asserting.
- `shader_common.h`: `getTexture3DDimensions` / `getWeights3D` for 3D-texture fetches.
- `shader_recompiler.cpp` / `shader_common.h`: 3D fetches keep their texel offsets (`tfetch3D(..., float3 offset)`, `getWeights3D(..., float3 offset)`). Upstream only passed offsets for 2D fetches; the game's shadow lookups take four taps at ±0.5 texel on a stacked 3D shadow map (soft edges), which all landed on the same texel without them.
- `shader_recompiler.cpp` / `shader_common.h`: the pixel shader screen position (`vPos` parameter) is divided by the internal resolution scale (`g_InvRenderScale`, shared constants c17.z), so screen-space shaders see guest pixels at any resolution.
- `shader_recompiler.cpp`: shaders with backward or unconditional jumps (the `while (true)` form) use an if-chain (`if (pc <= N)`) instead of a `switch` with fall-through cases, and their alpha test runs once after the loop instead of at each exit inside it. Intel GPUs drew these shaders (mostly the character materials the game generates at runtime) wrong.
- `shader_recompiler.cpp`: in that `switch` form, a `case` label only where something jumps to (and 0); the instruction before a label hands over with `pc = N; continue;` instead of falling into it, and the 256-pass guard counts jumps back only. A label at every instruction, fallen into, made DXC copy all the code after each jump's case into that case - the game's light-loop pixel shaders came out at 80 KB of SPIR-V and 630-770 KB of Metal source (iOS: multi-second compiles, compiler crashes). Same control flow.
- `sst_prefix.h`: replaces upstream `pch.h` (standard library + fmt + `byteSwap` / `be<T>` only).

`shader_common.h` is also the HLSL prelude for every translated shader; CMake embeds it into the exe.
