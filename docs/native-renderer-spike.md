# Native renderer feasibility spike (2026-12-07)

Goal: decide whether to render NHL 3 on 3 with our own D3D12 renderer instead of
the SDK's Xenos emulation, to get ultrawide, resolution scaling and VR back on
the 0.14 SDK. References: NativeXRenderer (ElGuslml, Vulkan/Diligent) and
pgr4-native (safzanpirani, D3D12). Both hook the game's XDK D3D calls, call the
original first, then draw on the host GPU.

## Findings

- The XDK D3D library is `0x822C0000-0x822F0000`: 802 recompiled functions,
  165 entry points called from game code.
- The D3D device object is a guest struct at `0x40008B80` (r3 of every entry).
- `sub_822D5328` is `Swap` (calls `VdSwap`): one call per frame.
- PM4 draw packets (DRAW_INDX / DRAW_INDX_2) are built in `sub_822C5230`,
  `sub_822C6300`, `sub_822C87C8`, `sub_822C8C70`, `sub_822C9060` (public) and
  helpers `C5608 C7DD8 C7F30 C94B0 C97A0 D3768 D4250 DB010 DB168 DBA18`.
  On the menu, `6300` runs 10x and `87C8` 3-8x per frame; `5230`, `8C70` and
  `9060` have not fired yet (gameplay needed).
- Resolve/event candidates: `4008` (1/frame), `3E98` (8/frame), `D0E10` (4/frame),
  `DDE80` (2/frame), `4C10`, `D95F8` (not seen yet).
- Hooks that call the original first work (`src/nhl3on3_d3d_spike.cpp`, enabled
  with `draw_trace`), and the SDK's Xenos path keeps running.
- **No SDK patch is needed for sync-only mode:** `gpu.driver = "null"` runs the
  game's PM4 on the null command processor (fences, interrupts, vblank) with
  nothing drawn, and the game keeps running with identical per-frame calls.
- The SDK source (`C:\dev\rexglue-sdk-0.14.0`, commit 1067d550) holds the full
  D3D12 Xenos driver (`src/gpu/xenos/d3d12`, 15.7k lines), the shader translator
  and `IGraphicsSystem::ReportFrame`, which a program that presents with its own
  renderer calls once per present.

## Entry-point map from a driven session (menus -> rendered scene, 6000 frames)

Driven with a UDP pad script (`remote_pad_port`), Start/A alternating.

| Function | Per frame | Args seen (r3 = device) | Reading |
|---|---|---|---|
| `sub_822D5328` | 1 | dev, 83207F30 | Swap |
| `sub_822C9060` | 0-663 | dev, 4, 0, 0 | main draw (type 4 = triangle list) |
| `sub_822C8C70` | 0-42 | dev, 4, 0, 3 | draw variant (indexed or user-pointer) |
| `sub_822C5230` | 0-12 | - | draw variant |
| `sub_822C87C8` | 1-80 | dev, D, 4, 10 | rect-list quads (2D UI, post effects) |
| `sub_822C6300` | 10-18 | dev, 0, 7035F970, 83207F30 | frame flush / present helper (also builds draw packets) |
| `sub_822C4C10` | 0-12 | surface/texture ptrs | resource binding (render target/texture) |
| `sub_822C4008` | 1 | dev, 0, 3 | end-of-frame resolve/copy |
| `sub_822C3E98` | 8 | dev, 0, FFFFFFFF | state/fence |
| `sub_822D0E10` | 2-10 | dev, BC4xxxxx, 3, B | event write (fence/query) |
| `sub_822DDE80` | 2 | dev, 0/1 | event/cache flush |

Busiest frames: ~600-700 `sub_822C9060` draws, 12 `5230`, 39-42 `8C70`, up to 80
`87C8`. `sub_822C4C10` and `sub_822D95F8` were not confirmed as resolves.

## Design note

The null command processor and the SDK's D3D12 driver already decode every one
of these draws from PM4 into the Xenos register file, and the SDK ships that
driver's source (15.7k lines) plus the shader translator. A D3D-call-level
renderer (as in the reference projects) is faster but means re-implementing
register shadowing, EDRAM resolves, texture untiling and shader state from our
device struct. Forking the SDK's D3D12 Xenos driver into our own module gives
the same control over viewport, projection, UI and resolution with far less new
code. Decide between the two before step 3.

## Device register shadow (confirmed from a captured frame, option B)

The device (guest `0x40008B80`) keeps a **big-endian Xenos register file** in
shadow blocks. Before each draw, `sub_822C9060` flushes dirty blocks (dirty
bitmasks at device `+0/8/16/24/32`, one bit per register group) through these
helpers. Register numbers are Xenos register indices (r5); the shadow address
(r6) is inside the device.

| Flush helper | Register block | Shadow at device offset | Contents |
|---|---|---|---|
| `sub_822DE988` | `0x2000` | `+10368` | RB_SURFACE_INFO / COLOR_INFO / DEPTH_INFO ... (render targets) |
| `sub_822DE988` | `0x2100` | `+10444` | PA_CL / viewport (`0x210F-0x2114` = x/y/z scale and offset, at `+10504..+10524`) |
| `sub_822DE988` | `0x2180` | `+10528` | PA_SC / scissor, window offset |
| `sub_822DE988` | `0x2200` | `+10548` | RB_DEPTHCONTROL, blend control, mode control |
| `sub_822DE988` | `0x2280` | `+10596` | PA_SU / rasterizer |
| `sub_822DE988` | `0x2300` | `+10680` | (VGT / misc, to decode) |
| `sub_822DE988` / `DEA48` | `0x2380` / `0x2388` | `+10832` | (to decode) |
| `sub_822DE988` | `0x4900` | `+10112` | (to decode) |
| `sub_822DED20` | `0x4000` | `+1920` | vertex shader float constants |
| `sub_822DED20` | `0x4400` | `+6016` | pixel shader float constants |
| `sub_822DFB40` | `0x4010-0x4660` ... | `+9300 / A300` ptrs | shader microcode binding (IM_LOAD), to decode |
| `sub_822DEBC8` | mixed | per register | single-register write path |

Check: the dump at frame 2700 decodes to a 256x256 viewport (x/y scale 128 /
-128, offset 128 / 128, z 1.0 / 0.0), matching a shadow-map pass.

So a native renderer can read the register file straight from guest memory at
each draw hook and does not need to parse PM4. What it still has to rebuild is
what sits between the register file and the host GPU: shader translation,
fetch-constant (texture/vertex) decoding, EDRAM render targets and resolves.

## Still unknown

- Which entry points are draws vs state setters vs resolves in gameplay (needs
  a match to run; the menu only exercises a few).
- Device/object layouts (register shadow, constants, fetch constants, shader
  and surface pointers) in this XDK build.
- How to present: our own D3D12 swapchain/window vs. the SDK's presenter, and how
  the SDK's UI/overlay and input expect the window.
- Shader translation: the SDK's Xenos shader translator is internal; reuse needs
  the SDK built from source (`REXSDK_DIR`).

## Plan

1. Run a match with `draw_trace` and finish the entry-point map (draws, clears,
   resolves, state setters).
2. Read the device struct to find register shadow, constants and bound
   shaders/textures (compare against the PM4 the null processor receives).
3. Build the renderer as a module: capture draws on the game thread, render
   on a render thread, present through our own swapchain.
4. Keep `gpu.driver = d3d12` selectable as the fallback.

## Step 3 finding: the translator is not a standalone piece (2026-12-08)

The SDK source builds here (`C:\dev
exglue-sdk-0.14.0`, preset `win-amd64`,
`rexgpu-xenos-d3d12` target, RelWithDebInfo; outputs in `out\win-amd64\RelWithDebInfo`,
static libs `rexgpu-xenos-base`, `rexxenos`). The DXBC translator
(`src/gpu/xenos/pipeline/shader/dxbc_translator*.cpp`) translates Xenos ucode,
but its output assumes the D3D12 driver's binding model: a shared-memory buffer
that mirrors guest physical memory (vertex fetch reads from it), texture SRV
tables and samplers from its texture cache, system constants, and its EDRAM /
render-target cache (ROV or host render targets). So "translate the shaders
and draw" means adopting those pieces (shared_memory, texture_cache,
pipeline_cache, render_target_cache, command_processor::IssueDraw).

Options from here:
1. Drive the SDK's D3D12 backend with our own front end: fill its register file
   from the device shadow at each draw and call its draw path, instead of
   parsing PM4. Fast to a picture and keeps decoding/EDRAM correct, but is then
   an owned fork of the SDK's driver (what "Option A" was), not a from-scratch
   renderer. Gains are control (viewport/projection/UI/res scale/VR), not speed.
2. A from-scratch backend: own translator (or reuse the DXBC one with our own
   root signature), own texture cache and untiling, own render targets that skip
   EDRAM emulation. This is where the performance in the reference projects
   comes from, and it is weeks of work per feature (textures, shaders,
   render targets, resolves, memexport).

## Route 2 chosen: from-scratch backend (2026-12-08)

Enabling piece done: the SDK's internal Xenos parser and shader analysis
(`rexgpu-xenos-base`, static) link into our project when
`-DNHL3ON3_SDK_SOURCE=C:/dev/rexglue-sdk-0.14.0` is passed to CMake (same SDK
commit, built with `--target rexgpu-xenos-d3d12`). `src/nhl3on3_xenos_hlsl.cpp`
analyses microcode through `rex::gpu::Shader`; the self test
(`NHL3_XENOS_SELFTEST=<SDK shader dump dir>`) analyses all 93 shaders captured
from a driven session (46 pixel, 47 vertex) with zero failures.
`rex::gpu::ShaderTranslator` is the extension point: derive from it and
implement `ProcessAluInstruction`, `ProcessVertexFetchInstruction`,
`ProcessTextureFetchInstruction`, exec/loop/call hooks, to emit HLSL.

Milestones (each ends in something visible):
1. **HlslTranslator**: ucode -> HLSL text (our own binding model: float/bool/
   loop constant buffers, fetch constants, per-slot textures and vertex
   buffers), compiled with D3DCompile. Gate: all 93 dumped shaders compile.
2. **Draw capture + pipeline**: at each draw hook read the register shadow
   (blocks mapped above), build PSO/root signature from the registers, upload
   constants. Gate: the 2D quads of `sub_822C87C8` (UI, post effects) draw.
3. **Textures**: decode fetch constants (device +1152), untile/convert guest
   textures (public `texture.h` layout helpers) with a cache keyed on physical
   address and write-watch invalidation. Gate: UI atlases show.
4. **Vertex/index data**: vertex fetch buffers from guest memory (endian swap),
   index buffers, primitive types (rect lists, quads, triangle fans).
5. **Render targets without EDRAM emulation**: map `RB_COLOR_INFO` /
   `RB_DEPTH_INFO` / surface pitch to host textures, resolves (`RB_COPY_*`,
   `sub_822C4008`) as texture copies, MSAA, depth formats. Gate: a match.
6. **Features the port lost**: viewport/projection for ultrawide and portrait
   (we own the viewport and camera constants now), resolution scaling, UI at 16:9,
   VR per-eye rendering.
Fallback throughout: `legacy_renderer = true` (formerly `native_renderer = false`) leaves the SDK renderer in charge.

## Milestone 1 done: shader translator (2026-12-08)

`TranslateShader` in `src/nhl3on3_xenos_hlsl.cpp` turns Xenos microcode into
HLSL (derives from the SDK's `ShaderTranslator`). Gate met: all 93 dumped shaders
translate and compile with `D3DCompile` (vs_5_1/ps_5_1), 0 failures.
Covered: all vector and scalar ALU ops, predication, exec/cond-exec, forward
jumps (as `if` blocks), counted loops, vertex fetch (8_8_8_8, 16_16 [float],
32 [float], 2_10_10_10), texture fetch (1D/2D/3D/cube, LOD set), kill, exports.
Not yet: calls/returns, backward jumps, memexport, texture query fetches
(getBCF, getWeights...), gradients, fetch offsets, vertex formats 10_11_11 /
11_11_10, stride taken from the fetch constant, cube face orientation (unchecked).
Compiling proves the text is valid, not that it computes the right values:
correctness is checked once draws run (milestone 2).

## Milestone 2: quad-list draws (2026-12-08)

`sub_822C87C8` is `(device, primitive, vertex_count, stride, data_pointer)`;
primitive 0xD is a quad list (4 vertices per quad), the vertex data is read
straight from the guest pointer. The hook runs the original, then
`native::OnUserDraw` draws on the guest thread (no render thread yet):
translate and compile both shaders (cached by microcode address and hash),
copy VS/PS float constants (device +1920 / +6016) and bool/loop constants
(+10112) into per-frame upload memory, bind the vertex data as a raw SRV,
build a PSO from RB_BLENDCONTROL0 and RB_COLOR_MASK, map the guest viewport
(regs 0x210F-0x2112) onto the window, and draw two triangles per quad from a
static index buffer. Root signature: b0 VS constants, b1 PS constants, a
32-slot texture table (white placeholder) with 16 static linear/wrap samplers,
4 vertex-buffer SRVs in space1.
Only draws with a viewport at least 1200 px wide are drawn (the main
1280x720 pass); offscreen passes wait for render targets (milestone 5).
Result, driven session 40-70 s: ~15,600 quad draws over 3,600 frames, 6
shaders translated, compiled and built into PSOs with no failures, and zero
messages from the D3D12 debug layer (`NHL3_D3D_DEBUG=1`).
Not verified: the picture itself (no screen capture was taken). Known gaps:
textures (white), depth, culling, scissor, viewport size assumed 1280x720,
bool/loop constants shared between VS and PS, rect-list and triangle draws.

## Milestone 3: textures (2026-12-08)

Fetch constants (device +1152, 6 BE dwords each) are decoded with the SDK's
`TextureInfo::FromFetchConstant`; textures are untiled/byte-swapped with its
`Untile`/`CopySwapBlock` (static `rexxenos` library, now linked), uploaded as
D3D12 textures (R8, R8G8, RGBA8, 565/1555/4444, 2_10_10_10, BC1-3, BC5,
float16/32) and cached by fetch-constant dwords 0-3, re-uploaded when a sampled
hash of the guest memory changes (checked once per texture per frame).
Physical addresses map to `base + 0x100000000 + (addr & 0x1FFFFFFF)`.
Swizzle comes from the fetch constant (SRV component mapping). Samplers are a
per-draw table built from the clamp modes and min/mag filters, shared per frame.
Base mip only for now; 3D, cube, stacked, 1D and the other formats fall back to
the white placeholder (a warning names the format once).

Two things found while getting pixels on screen:
- **`sub_822C87C8` only reserves vertex memory and returns the pointer in r3**;
  the caller fills it after the call. Draws are therefore queued with a 13 KB
  copy of the device and run at the next draw call or Swap
  (`native::FlushDraws`).
- **Vertex microcode address:** the field at object +0x20 is the code address,
  except for objects whose first 48 bytes are zero, where the code is at +0x40.

Verification, driven session: the 1280x720 tiled DXT1 title artwork and the
8-bit font atlas decode correctly (PNG dumps, `NHL3_TEX_DUMP=<dir>`), and our
own back buffer (`NHL3_FRAME_DUMP=<frames>`, same directory) shows the ESRB
notice and the menu text in the right place and colour, no D3D12 debug-layer
messages (`NHL3_D3D_DEBUG=1`).
Still missing from the picture: everything drawn by other draw calls (title and
menu backgrounds, 3D scene: `6300`, `9060`, `8C70`, `5230`), and the 16:9 image
is stretched across the window (ultrawide handling is milestone 6).

## Milestone 4: triangle lists, indices, depth (2026-12-08)

Hooks for `sub_822C8C70` (auto-indexed: device, prim, start vertex, count) and
`sub_822C9060` (indexed: device, prim, base vertex, start index, count; the
index buffer object is at device +12436, with the address at object +24 and
bit 31 of its first word selecting 32-bit indices) feed the same `Draw` as the
quad lists. Primitive types are expanded to triangle lists on the CPU (triangle
list/strip/fan, quad list); lines, points and rect lists are logged once and
skipped. Vertex streams are bound from the vertex fetch constants (device
+1152) and copied raw from guest memory once per frame per address and size.
Depth (D32_FLOAT, cleared per frame) and cull state come from RB_DEPTHCONTROL
(device +10548) and PA_SU_SC_MODE_CNTL (+10568); the register offsets and the
face winding are inferred from the block layout, not yet checked.

Translator additions: mini fetches (they reuse the fetch constant and address
of the last full fetch), full fetches with stride 0 (address = buffer start),
address-only fetches (undefined format), 10_11_11 and 11_11_10 formats. The
per-frame descriptor budget went from 8192 to 262144 (36 per draw).

Result: 8C70/9060 draws are translated and issued without D3D12 debug layer
messages. The 3D scene still does not appear: the game renders it into a
640x360 offscreen target (viewport scale 320,-180, offset 320,180) and
composites it later, and offscreen draws are skipped until render targets and
resolves exist (milestone 5). In-game frame dumps show only the main-pass
parts (clock, a small object near the bottom). The menu backgrounds were not
found in the 87C8/6300 draws either; 6300 (one call per menu frame, not
translated) is the next suspect.

## Milestone 5: render targets and resolves (2026-12-08, in progress)

`sub_822C6300` is `D3DDevice_Resolve` (args: device, flags, source rect, dest
texture, ...). After it returns, the `RB_COPY_*` shadow registers (device
+10776 control, +10780 dest base, +10784 dest pitch/height) describe the copy.
Render target registers: `RB_COLOR_INFO` +10372 (EDRAM base in bits 0-11),
`RB_DEPTH_CLEAR` +10392, `RB_COLOR_CLEAR` +10396, `PA_CL_VTE_CNTL` +10572.

Implemented: offscreen colour+depth textures keyed by EDRAM base and viewport
extent (the 3D scene is a 640x360 target at base 0, plus 256x256 targets at base
784), switched per draw with barriers; a resolve copies the target into a
texture registered under its destination address, and `GetTexture` returns it
for fetch constants pointing there; clears after resolves; rect lists (prim 8,
3 corners via `87C8`) expanded to a quad with the fourth corner v1+v2-v0, with
pixel positions converted to NDC in the VS epilogue (`vp[]` in the constants).

Result so far, from frame dumps: the pause/stats menus and HUD draw, the
resolves are found (`resolve:` log lines, targets "found"), and with rect lists
enabled the 3D geometry shows up but is garbled and a fullscreen white pass
washes out the frame. Rect lists are therefore off unless
`NHL3_NATIVE_RECTS=1`. Open: whether the resolved image is right (needs a
readback dump of render targets), MSAA/size mismatch (640x360 target resolved
to 1280x720 destinations), the composite/post pass shader inputs, and the
correct handling of `PA_CL_VTE_CNTL` (0x400 for UI and rects, 0x43F for 3D).

### Milestone 5 debugging notes (2026-12-08)

Tools added: `NHL3_TEX_DUMP=<dir>` with `NHL3_FRAME_DUMP=<frames>` now also writes
every offscreen target at each resolve of those frames as
`rt_<frame>_<n>_<dest>_<w>x<h>.png` (readback before the resolve's clears);
`NHL3_RT_BISECT=<frame>` limits the draws into the 640x360 scene target to
`frame - <frame>` per frame (use with the dumps to find the draw that ruins a
target); HLSL dumps are named `shader_<vs|ps>_<n>_<object>.hlsl`; the log lists
the first 40 scene draws (`scene draw`), each resolve (`resolve:`) and shaders
that translate to nothing.

Found and fixed: shader buffers sometimes start with 0x40 bytes of literal
constants before the code (pixel as well as vertex shaders); the code offset is
now chosen per address and content by checking that the shader at the address
writes a colour / position, else trying +0x40.

Findings:
- The 256x256 target (EDRAM base 784, a sky gradient) renders correctly, so
  targets, draws, depth and readback work.
- The 640x360 scene target is solid white after every resolve, even when only
  its first draw is issued (`NHL3_RT_BISECT`): that draw is one of three
  3-index passes (VS `40045C00`, PS `40045010`) whose PS outputs `fc[255].xyz`
  (a constant clear colour) and whose VS positions come from a matrix times a
  vertex fetched with stride 0 and format 0 (my translator makes that fetch
  `(0,0,0,0)`). So the game's clear of the scene target probably writes white
  (or my fetch is wrong and it covers the screen with something else), and
  nothing later shows over it: later draws may fail depth or the same clear is
  repeated. Next: check `RB_COLOR_CLEAR`/`RB_DEPTH_CLEAR` locations (probably
  0x231D-0x231F, device +10796 and up, not +10392/+10396 as read now: the
  logged clear values are always 0), the depth value that clear writes, and
  whether the fetch with format 0 should come from the fetch constant instead.
- The resolve control reads 0 every time and its clear bits never fire; clears
  are done by draws (and rect lists, which are off by default, `NHL3_NATIVE_RECTS=1`).

### Clear registers and scene target (2026-12-08)

- RB_DEPTH_CLEAR is at device +10796 (reads `FFFFFF00` = depth 1.0) and RB_COLOR_CLEAR at +10800 (0). The old offsets (+10392/+10396) were wrong.
- RB_COPY_CONTROL (+10776) always reads 0 after the resolve, so the clear flags are unknown. Every resolve is now followed by a color+depth clear of the resolved target.
- With the clear fixed the 640x360 scene target is no longer white: it contains 3D geometry (see `rt_*_640x360.png`), but the geometry/texturing is garbled (large shards, streaked rink textures). Index buffers (16-bit, sane values), vertex data (float positions, endian mode 2) and textures (decoded correctly) look right; cause not yet found. Next: check VS constants/matrices for these draws and the half-float UV/vertex decode.
- The final back-buffer frame still shows only the UI clock: the composite pass does not display the scene target yet.
- Debug logs added: `regs` after each resolve, per-draw fetch constants, scene draw VS constants and viewport, indexed-draw index buffer info, ucode words appended to dumped HLSL.

### Full-size passes and the present blit (2026-12-08)

- The "main pass" shortcut is gone. The guest renders its 1280x720 scene and composite passes into EDRAM like everything else, so every draw now goes to a host offscreen target (keyed by EDRAM base + extent). `Present` draws the last full-size resolve destination (`front_`) to the back buffer, letterboxed to 16:9 (`BlitFront`, own tiny VS/PS on the shared root signature).
- Bug fixed: the vertex-shader "does this code offset produce a position" test matched the `float4 o_pos = 0;` declaration, so shaders whose buffers start with 0x40 bytes of literals were translated from the literal area (empty body). It now looks for `o_pos.x =` / `o_pos.w =` assignments.
- Open: the scene's skinned/instanced vertex shaders (e.g. VS 401A7A90, 40176850, 40197620, 401887B0) start with six full vfetches whose data format field is 0 (`05F8x000 00000688 00000000`, stride 0, const 95) and then use the results as indices for vertex-texture fetches (`t16.SampleLevel`). The translator turns the format-0 fetches into zeros, so these draws collapse to one point and the 1280x720 scene target is almost empty. Need to learn what a format-0 full fetch means on Xenos (suspect: data comes from the fetch constant/instance data, or the format is implied) before the 3D scene appears. The 640x360 targets' garbling (VS 40126E70, real formats) is a separate, still-open problem.

## Why the scene and menus were black (2026-12-09)

- **Silent skips.** `Draw` returned without a log for any shader using a non-2D texture. Every skinned/instanced scene
  VS reads a 1D vertex texture in slot 16 (420x1 `k_32_32_32_32_FLOAT`, bone/instance data), and most lit pixel shaders
  read a cube texture (slots 3/4/6). Both are now handled: 1D textures are 2D textures one texel high (vertex shaders
  `Load` by texel, no sampler), cube slots bind a gray placeholder cube (real cube decode is still to do). The skip is
  logged once per shader/slot/dimension as "draw skipped".
- **Format-0 vertex fetches are patch placeholders.** The game copies the shader and patches each vfetch with the vertex
  declaration (format, stride, offset; dword0 also changes) at draw time. The SDK translator also yields zeros for the
  originals. `GetProgram` now looks for such a patched copy (same first 4 words, 52+ of the first 64 words equal) in guest
  memory and retranslates it. This is a heuristic: it takes the first copy it finds, so a shader used with several
  declarations may get the wrong one. The proper fix is to locate the per-draw patched copy (it is not referenced from the
  device shadow; copies sit in the shader pool and the command ring).
- **SDK disassembler throws** on vertex formats it has no name for when data that is not code is analyzed; `TranslateShader`
  now catches it (this was an intermittent crash at the first scene draw).
- Scene targets now show geometry (ice, boards, small player/puck blobs) but it is mis-positioned/mis-scaled; the 640x360
  pass still shows shards for VS 40126E70 (data and matrices look sane for the first draws; later draws in the same VS
  have vertices that look misaligned, e.g. (0,0,993.88)).
- Menus: only fonts show. Rect lists (NHL3_NATIVE_RECTS=1) did not change that; backgrounds are likely among the draws
  that were skipped above or need other primitive types. Re-check after the cube/vertex-texture work.
- Debug aids added: NHL3_VTX_DEBUG=1 (vertex/constant sanity for VS 40126E70), NHL3_FETCH_SCAN is gone.

## Command ring: patched shaders and constants (2026-12-12)

- Draw hooks (9060, 8C70) read the guest command-ring write pointer (device +48) before and after the call and pass the
  range to `OnRingDelta`. The ring is per command buffer (three pointer families seen, F82C.., F7FC.., F7DC..), so state
  is tracked per `begin >> 22`.
- **Patched vertex shaders**: the first draw of a skinned shader writes its patched microcode inline into the ring
  (about 0x800 bytes). `FindPatchedUcode` now scans only that range (CF header equal, 56..79 of 80 words equal) and takes
  the first 192 words from the copy (the rest of the window is unrelated ring data). Later draws with the same VS do not
  re-emit it, so the result is cached per program key (`patched_ucode_`).
- **Constants**: the scene shaders use float constants (c4-c7, c255, ...) the game writes straight into the ring
  (SET_CONSTANT 0x2D, SET_CONSTANT2 0x55, SET_SHADER_CONSTANTS 0x56, LOAD_ALU_CONSTANT 0x2F from GPU-owned memory), not
  into the device shadow. `ParseRing` parses the ring from the previous draw's end (same family) and keeps a persistent
  ALU constant file; a constant the shadow leaves all-zero is taken from it. (Letting the ring override the shadow made
  every UI draw disappear, so the shadow wins.)
- Result: the 1280x720 scene target now holds the rink (mostly ice) with one object, and the 640x360 target shows ice
  texture detail instead of shards. The final frame is still black: the composite (rect-list) passes that follow draw
  black, and a bright scene target does not reach the presented texture. Next: check the composite pass constants
  (they may also live only in the ring and differ from the shadow in a way the zero test misses), the camera, and
  fetch constants (also written by SET_CONSTANT type 1 / LOAD_ALU_CONSTANT type 1).
- Bone textures: 420x1 `k_32_32_32_32_FLOAT`, 4 texels per bone; the fetch data is valid in gameplay frames.
- Debug: NHL3_RING_DEBUG=1 logs ring pointers per skinned draw.

### Shadow vs ring constants (2026-12-12)
- `NHL3_CONST_DIFF=1` logs, once per VS, the constants where the ring file differs from the shadow; `NHL3_RING_WINS=1`
  makes the ring override the shadow for c0-c10.
- Scene VSs (40043B40, 40044BA0, 40045C00 ...) have c0-c3 (view-projection) in both, with some sign flips between them
  (e.g. c1 `-0.036 6.139 -2.600 -2.028` shadow vs `0.036 6.139 2.600 2.055` ring), and c4-c7 / c88+ only in the ring
  (skinned VS 401A7A90, shadow zero). The ring file is persistent across draws, so it may hold values from another
  pass; draws come from deferred command buffers whose replay order is unknown.
- With the ring winning, the 1280x720 target still shows huge, stretched polygons (camera effectively inside the
  geometry), so the camera constants are not the (only) cause. Left off by default.

### Projection and fetch-constant checks (2026-12-12)
- Translator: the VS `dp4` against c0-c3 is a consistent swizzle on both operands; nothing wrong in the translation.
- CPU re-projection of real VS 40126E70 vertex data (`NHL3_VTX_DEBUG=1`, shadow constants, c4-c7 world then c0-c3
  view-projection) gives sane clip coordinates (w 48-61, NDC within about +-1 for the rink geometry), so the camera
  matrices and the 24-byte stride are fine for that VS. Some vertices (0,0,993.88) / (0,0,1) in the large buffers are
  probably non-position data (different mesh kind in the same VS), not a decode error.
- Fetch constants: the ring parser now also tracks fetch constants (SET_CONSTANT type 1, regs 0x4800+, LOAD_ALU_CONSTANT
  type 1). In a full gameplay run only ONE fetch-constant write was seen in the ring and no vertex fetch differed from
  the shadow (`NHL3_RING_FETCH=1` would let the ring win). Vertex/texture fetch constants are therefore shadow-only.
- Replay order: the shadow is read at record time inside the hook, so it matches each draw regardless of when the
  deferred command buffer is replayed; only the persistent ring-constant file has the ordering problem.
- Open: the 1280x720 pass that looks like a normal/G-buffer target (purple tones, huge polygons) comes from other VSs;
  identify which one writes it and re-project its own vertex data the same way.

### Per-VS isolation of the full-size pass (2026-12-12)
- `NHL3_ONLY_VS="<hex> <hex> ..."` (frames >= 5000, full-size targets only) draws only the listed vertex shaders, so a
  dumped target shows what each family contributes.
- Skinned family (40176850 401884C0 401A7A90 401B6190 40197330): players appear with correct jersey colours, but every
  model is smeared toward one screen point. Bone indices are multiples of 3 (3 texel rows per bone, 140 bones = 420
  texels; c255 = (0.5,1.5,2.5,1)/420), weights are unorm16. Not yet explained; was seen before the restart fix below.
- Arena family (401BA600 40064B50 40102FA0 400D5A60): textured stands/ceiling visible but scrambled into shards.
- The large flat purple/dark-blue polygons that cover everything in the unfiltered pass come from some other VS (not
  yet identified; likely a normal/G-buffer or mask pass).
- Fixed: primitive restart. Strips/fans/lists contain 0xFFFF (16-bit) / 0xFFFFFFFF (32-bit) restart indices; they used
  to be treated as vertex 65535 (NaN positions). `BuildTriangles` now restarts on them.
- Fixed: SDK `AnalyzeUcode` access violation on a bad patched-ucode candidate; `TranslateShader` runs under an SEH
  guard and reports "analysis faulted" instead of crashing.
- Still open: the final present is black apart from the clock, so the composite does not pick up these targets.

### Vertex layout variants (2026-12-16) - root cause of the garbled geometry
- CPU re-projection of every VS 40126E70 draw in frame 5800 (`NHL3_CPU_WIRE=1`, `NHL3_WIRE_N=<n>` for one draw, one
  `wire stat` line per draw): draws whose buffer implies 24 bytes/vertex project to coherent meshes (draw 3 is a clean
  curved board strip); every draw that implies 36 bytes/vertex is shredded (e.g. 3589 of 3805 triangles with edges
  > 400 px). One VS object is used with several vertex declarations and the game binds a patched copy of the
  microcode per declaration (stride/offsets live in the fetch instructions), even when the unpatched fetches already
  have real formats. The old "needs a patch" test (placeholder `f_ = float4(0,0,0,0)`) missed those shaders.
- Now every vertex shader is a "family": the unpatched program plus one program per distinct patched copy found in the
  draw's ring delta (hash of the first 80 words; at most 24 variants). `Draw` picks the variant by fit: stride x
  (max index + 1) must not exceed the vertex fetch size, smallest slack wins (`StrideOf` reads `ix_ * N` from the
  HLSL). Seen strides: 12, 20, 24, 28, 32, 36, 40.
- Hash over 192 words was wrong (the tail past the shader is unrelated ring data and made ~2000 "variants").
- Other debug switches: `NHL3_ONLY_N=<n>` with `NHL3_ONLY_VS` (nth matching draw of frame 5800 only; the count is per
  full-size draw, not comparable with the wire numbering), `NHL3_CONST_DIFF`, `NHL3_RING_FETCH`, `NHL3_RING_WINS`.
- Status after the change (frame 5800): the 1280x720 pass is now mostly a washed-out yellow/white wash and the 640x360
  pass is black with one small green object; the presented frame is still black except for the clock. Not yet
  verified per VS again (rerun `NHL3_ONLY_VS` per family) and the composite remains unexplained.

### First real scene (2026-12-16)
- Variant selection only ran for programs flagged `needs_patch`, but `GetProgram` returns the current variant (flag not
  set on variants), so it skipped itself after the first patched copy appeared. It now keys on `family`. With that, VS
  40126E70 picks stride 24 or 36 per draw (log line "40126E70 draw: ...") and the 1280x720 scene target
  (`rt_5800_10_1B0E0000`) shows the real game: curved boards, goal, stands and six players with correct jerseys.
- Remaining visible defects in that target: overexposed/white ice, stretched board textures (streaks), some player
  parts missing (heads/hands only), lighting looks blown out. Frame 5800 in that run is the pause menu: menu text is
  drawn but the scene behind it is black, so the scene target is still not reaching the final composite.

### Composite: scene reaches the screen (2026-12-16)
- Cause of the black present: `Resolve` cleared the source target after every copy (the copy-control word is not in
  the shadow, so clear flags are unknown). The game resolves the full-size pass six times in a row (1B0E0000,
  1AD40000, ... alternating, no draws in between, same ring parameters), so only the first copy saw the scene and
  the rest, including the one presented, were black. The clear is now deferred (`pending_clear`, applied in
  `BindTarget` before the next draw into that target), so consecutive resolves all read the scene.
- `NHL3_TRACE_FRAME=<frame>` logs every draw (target size, vs/ps, textures with `(RT)`/`(WHITE)`, shadow vs ring color
  info) and every resolve (destination, ring regs) for that frame. Ring register writes are tracked in `gpu_reg_`
  (type 0 packets, SET_CONSTANT type 4, SET_CONSTANT2/SHADER_CONSTANTS); at the resolve hook the ring is parsed up to
  the previous draw, so the copy regs it shows are one resolve behind.
- Record order equals ring order here (draws are in one continuous ring region, resolves follow); the earlier worry
  about deferred command buffer replay order did not materialise for this frame.
- Result in `frame_5800.png`: rink, boards, goal, players, speaker prop and HUD clock are visible (letterboxed 16:9).
  Remaining: strong yellow tint / washed-out colours (PS constants or blend/colour-grade pass), stretched board
  textures, partly drawn players, glassy translucent polygons over the right side.

### Yellow tint investigation (2026-12-16)
- Skipping non-opaque draws (`NHL3_SKIP_BLEND`) leaves the ice white: the tint is not blending.
- Replacing slot 2 of PS 40127430 with white (`NHL3_WHITE_SLOT=2`) also whitens the ice, so the tint comes from the slot-2
  atlas (1024x1024 DXT5, identity swizzle, alpha ~0.13 used as a 7.5x brightness scale) as sampled by this shader.
- Net PS gain is ~7.8x (c255 = 7.5,1,8,60 from the ring; no shadow copy). Vertex colour is 0x44787878 (~0.47,0.47,0.27).
  Dividing every PS output by 8 (`NHL3_PS_SCALE=0.125`) darkens the whole frame and blackens players, so a global
  exposure/exp-bias is not the answer.
- The final composite pass (PS 40025780) is a plain copy; no tone map happens after the scene.
- RB_COPY_CONTROL/DEST_INFO are 0 in shadow and in the parsed ring (the ring pointer at the resolve hook sits before the
  last register values), so clear flags and exp bias are not recoverable that way yet.
- Open suspects: ring-only literal constants (c255) for PS 40127430, and the lightmap UV decode (half2 at @16, swizzled y,x).
- Tools: NHL3_TEX_ALPHA, NHL3_TEX_ADDR=<hex>, NHL3_WHITE_SLOT, NHL3_PS_SCALE, resolve ring-word trace.

### Root cause of the yellow tint and streaky boards: vertex component order (2026-12-16)
- Xenos vertex fetch fields are read from the endian-swapped dword **least-significant first**: for 8_8_8_8 x is the low byte,
  for 16_16 / 16_16_FLOAT x is the low half (2_10_10_10 was already low-first). The translator took the high part first.
- Effect: vertex colours came out reordered (0x44787878 read as 0.27 blue instead of an alpha of 0.27 with grey RGB), so
  everything lit by them went yellow, and half2 UVs were swapped, which stretched board textures into streaks.
- Fix in nhl3on3_xenos_hlsl.cpp (lanes8, lanes16, half16). `NHL3_LM_SWAP` (swap lightmap UV) was the experiment that exposed it.
- Result: rink, striped boards with stars, snow, goal net, pause menu all render with correct colours in frame_5800.png.
- Still wrong: players show only head/gloves/pants (skinned VS family, bone indices/weights were decoded with the old
  order too and need re-verifying), cube textures are placeholders.

### Small textures are re-checked per draw (2026-12-16)
- The texture cache short-circuited on `checked_serial == frame_serial_`, so a texture whose guest memory changes between
  draws in one frame was uploaded once per frame. The bone-matrix vertex texture (420x1) is rewritten per skinned model,
  so every model after the first used the wrong pose. Textures up to 4096 texels are now hashed on every use.
- Result: the goalie renders whole (head, torso, pads, gloves). Skaters still lack torsos and legs; next is to find which
  draws/variants for those body parts are dropped or mis-skinned.

### Skater torsos (2026-12-16)
- Draw drops in the traced frame are few (point 4 for VS 400AC120/400BA5C0 only), so the missing skater torsos/legs are not dropped draws.
- Flipping 16-bit lane order back (`NHL3_LANES16_HIGH=1`) brings back scattered jersey fragments, as before the order fix, so the
  low-first order stays; the goalie is whole with it.
- Open: skater body parts probably depend on per-draw constants/loops (fc[28+aL]) or bone-texture rows not yet handled.

### Skater bodies floating (2026-12-16, open)
- Bone matrices and bone-texture addressing check out (valid 3x4 transforms, per-skater buffers, c255 = (0.5,1.5,2.5,1)/420);
  a stale c255 = (0.5625,0,0,0) was seen on a few early draws (`NHL3_FIX_C255` overrides it) but fixing it did not restore bodies.
- Wide-bone-range draws (VS 401887B0/40197620, bone idx up to ~240) float; narrow ones (40176850, idx <= 33: head/gloves/pants) sit right.
- Some dumped variants of 401887B0 contain unrelated ops after the first blocks (sin/cube/r[47]): the head-only splice from the
  ring copy can pair a different shader's head with this body. Requiring the tail (words 80..) to match rejected the true patches
  too (geometry became garbage), so that filter was reverted. Next: identify fetch-instruction words explicitly when splicing.

### Exact fetch splice (2026-12-16)
(Superseded, see "Bound shaders and guest devices" below: the skinned shaders are exactly 192 words; the "402-word"
program and its fetches at 303/306/399 were command packets after the end of the shader.)
- `SpliceFetches` walks the base program's control flow (exec clauses, sequence bits) to find the vertex fetch instructions and
  copies only those from the ring copy; every other word of the first 192 (the game copies no more) must match, otherwise
  the copy is another shader with a similar head and is rejected. All logged rejections were genuine mismatches.
- World geometry, goal, goalie, sticks, skater heads and pants render; skater torsos/legs are still missing.
- The 402-word body VS has vertex fetches at dwords 21-36 (patched head) and 303, 306, 399 (beyond the copied 192 words,
  placeholder formats; probably on paths that are not executed for these declarations).
- Some accepted variants of 401A7A90 / 40188980 have stride 0 (no usable full vertex fetch); they are the prime suspects for the
  missing bodies. The captured frame 5800 in the last run was a goal-replay overlay (red glass with moire), not normal play.

### Bone texture change detection (2026-12-16)
- `SampleHash` looked at ~4096 words spread over the guest range; a 420x1 tiled bone texture occupies ~64K words of padded tile
  memory, so about 15 of 16 words were never compared and most bone-matrix updates were missed (stale poses: torsos and legs
  drifting away from heads, and "floating off" when the game is paused). Small textures (<= 4096 texels) are now untiled first
  and hashed over their decoded texels.
- Not yet confirmed visually: the captured frame 5800 in the verification runs was a goal-replay overlay each time.

## Black screen check (menus / loading)

- Rect lists (full-screen composite) are now on by default (`NHL3_NO_RECTS=1` disables them); before, a build without `NHL3_NATIVE_RECTS` stayed black.
- Texture change detection hashes everything up to 8 MB (sparse sampling missed whole-image replacements).
- Resolved targets whose guest memory was changed by the CPU after the resolve are sampled from guest memory instead (`guest_sig`).
- Frame 1500 (Starting Lineups) issues only 11 draws: the composite rect plus UI text. No background draw is ever submitted, and the composite samples 1AD40000, which is all zero in guest memory and was never resolved. (Wrong conclusion, corrected below: the backdrop is made of triangle-list draws the renderer discarded; it is not a movie.) Gameplay (frame 3000) renders.

## Bound shaders and guest devices (2026-12-26): floating bodies fixed

- **Four guest D3D devices.** The main one and three workers, used by game threads to record command buffers while the main
  device draws. Each has its own ring, registers, constants and bound shader, so the renderer keeps one `RingState` per device.
  Viewport and render target of a worker are only defaults: its draws inherit the main device's. Mixing these up drew bodies
  with another camera or into the wrong target. That was the floating-body bug.
- The ring pointer at device +48 is the **last dword written**: a call's packets are `begin + 4 .. end + 4`.
- A header of 0 is one dword of padding (as in the SDK's command processor), not a type 0 packet.
- The ring moves to a new block in two functions, `sub_822D1288` and `sub_822D06D0`; both are hooked.
- The exact vertex shader, with the vertex declaration patched in, is what the last IM_LOAD / IM_LOAD_IMMEDIATE packet bound
  (`GetBoundVs`). Every word outside the vertex fetches must equal the device's shader. The old stride guess is only a fallback:
  0 or 1 use in runs of 80,000 to 180,000 lookups.
- `sub_822C87C8` draws must have their packets parsed when the call returns: they load the shaders' literal constants. Parsed
  later, each draw used the previous shader's literals (the scoreboard sampled the wrong texture).

## Shadows, clears, stencil (2026-12-26)

- A 256x256 shadow map holds two lights: depth and depth squared in RG and in BA. Outside the map the receiver relies on the
  **white border colour** (fetch dword 5, bits 0-1); the default black border shadowed the whole rectangle.
- `sub_822D3A58` is the core of D3DDevice_Clear: device, x1, y1, x2, y2, colour pointer, z in f1, surface info in r10; stack +84
  colour info, +92 depth control, +108 RB_MODECONTROL (4 colour and depth, 5 depth only). Between the two lights it clears depth.
  Clears of a tiled pass come with one tile's viewport (1280x256) and are applied to the full-height target.
  The stencil clear value is assumed to be 0; it is not among the arguments.
- The resolve's real RB_COPY_CONTROL is in its packet (`copy_control`): source 4 is a depth resolve (nothing sampled it in
  the traced frames), bits 8 and 9 are the colour and depth clears. The old "always clear after a resolve" is only a fallback.
- Alpha test (RB_COLORCONTROL +10556, RB_ALPHA_REF +10500) is done at the end of the pixel shader. Stencil state comes from
  RB_DEPTHCONTROL and RB_STENCILREFMASK (+10496); the menus use it for masks.

## Menus (2026-12-26)

- The panels and backdrops are triangle lists through `sub_822C87C8`, which only accepted quads and rects.
- Resolves before the frame's first draw were ignored, so the composite showed stale memory; `Resolve` now opens the frame.
- Texture uploads of 1 MB and more get their own buffer: loading screens overflowed the 32 MB per-frame one.
- `frame_*.png` has the window's size (1440x2560 here) with the 16:9 picture in the middle; it is not squashed.

## Cube maps (2026-12-26)

- `GetCube`: six faces +X -X +Y -Y +Z -Z per level, each 4 KB aligned; levels of 16 texels or less share one 32x32 tile. All
  levels are uploaded, because helmets ask for blurry ones (LOD up to 5). Check: a face's mean brightness is equal on every level.
- The fetch coordinates are already divided: s and t in 1..2, face in z (`xcubedir`).

## Tools and open points (2026-12-26)

- `NHL3_AUTO_FRAME=<n>`: trace and dump the frame n frames after the first worker draw. `NHL3_FRAME_DUMP` frames before that are
  traced too. New trace lines: `PACKET` (every draw packet in the ring, hooked or not), `CLEAR`, `UICONST`, `slot`.
- To compare: `NHL3_NO_MIPS=1`, `NHL3_NO_MSAA=1`; `NHL3_CHECK_READY=1` translates again every shader that was made ahead.
- Not seen in a match, so untested: the depth of field effects, which read the depth copy (1B0E0000).
- Texture sign modes 1 and 2 and the exponent adjustment of a fetch constant are not applied; the log warns if one turns up.

## Match speed (2026-12-26)

RelWithDebInfo, RTX 3080, about 640 draws a frame, played by a script. With the default cap a match holds 16.67 ms.
Uncapped (`fps_cap = "unlocked"`, `log_fps = true`, no profiler): direct renderer 82.5 fps (12.1 ms), ReXGlue 69.7 fps (14.3 ms).
Before this work the direct renderer took 113 ms (with the profiler on).

- `NHL3_PERF=1` logs where a frame's time goes every 120 frames (`[perf] match` lines have more than 100 draws a frame). Stages
  nest; `lock` adds up all waiting threads; the timers themselves cost up to about 1 ms. `NHL3_NO_VSYNC=1` presents without vsync.
- **`std::getenv` in the draw path was most of the frame** (74 of 113 ms in the constants loop alone). `Env("NAME")` reads a
  variable once per call site; never call `getenv` in per-draw code. `Tracing()` compares with the cached `trace_frame_`.
- Constants are assembled in normal memory and then copied: upload memory is write-combined, so reading it back is very slow.
- `FastHash` covers every byte. Textures of 256 KB and more are hashed on four threads (about 30 MB a frame in a match).
- Shaders, textures and pipelines are found by number, not by formatted strings; shader code is still hashed at every draw.
- Texture views are created once (`BindView`) and copied; each draw starts from a prepared table of empty slots. Heaps, root
  signature, topology, pipeline and samplers are only set when they change (`list_ready_`, cleared by the blit and a list reset).
- A resolved texture's guest memory signature is checked once a frame, and again after a new resolve.
- Compiled shaders are cached in `native_shader_cache/` beside the executable, named by a hash of the HLSL; deleting it is safe.
  The first match without it stalls for about ten seconds.
- One-off notes that began at frame 5000 slowed every draw from then on; they now need `NHL3_LATE_CHECKS=1`.
- Pipelines are not cached on disk: the start of a match still has a frame of about 100 ms.

### Second round: less work under the lock (2026-12-26)

- The frame waits for the main thread (`[perf] threads`): it makes about 480 of 640 draws and also waited 3.3 ms a frame for the
  lock, which the three workers held for only about 2.2 ms. The game's own code takes about 3 ms.
- Ring parsing, index conversion and float constants use one guest device's data and run before the lock (`PrepareIndexed`,
  `Prepared` per thread). `rs_` is thread-local: a guest device belongs to one thread at a time.
- `RenderLock` spins before it sleeps and lets the presenting thread go first.
- 16-bit lists and strips go to D3D12 as they are (`NativeIndices`; strips use the 0xFFFF cut value, and `base_vertex` is added
  because SV_VertexID leaves it out). Fans, quads, 32-bit indices and lists with resets are still expanded to triangle lists.
  `NHL3_VERIFY=1` compares both forms (180,000 draws equal, none differ); `NHL3_EXPAND_INDICES=1` always expands.
- Tried and dropped: letting the hash helpers spin between textures. It gained 0.2 ms for three busy cores.
- Left on the main thread: about 5 ms, of which textures 2.5 ms (hashing 1.6 ms, about 30 MB a frame).

## Vulkan and Linux (2026-12-26)

The renderer no longer talks to Direct3D itself. `src/nhl3on3_gpu.h` is the graphics interface it
draws through, with two backends: `nhl3on3_gpu_d3d12.cpp` and `nhl3on3_gpu_vulkan.cpp`. Everything
about the game (hooks, ring, textures, shader translation to HLSL) is shared.

- Setting `native_renderer_api`: `auto` (Direct3D 12 on Windows, Vulkan elsewhere), `d3d12`,
  `vulkan`. `NHL3_GPU_API` overrides it. If the chosen API does not start, the other is tried.
- `NHL3_GPU_DEBUG=1`: the validation layer of either API, messages in the log.
- Vulkan 1.3 is needed (dynamic rendering, synchronization2). The library is loaded at run time.
  X11, Wayland and Win32 windows. No X11 or Wayland headers are needed to build.
- HLSL becomes SPIR-V through the SDK's glslang (2020), for SPIR-V 1.3: later versions no longer
  allow the way it declares buffers. Compiled shaders are cached as `.spv` beside the `.bin` files.
- One descriptor set per draw. Texture uploads go to a command buffer that runs before the frame's
  draws, unless the frame already used that texture (bone matrices), which must stay in order.
- Clip space: a negative viewport height gives Direct3D's y direction and keeps the winding.

Building: the few SDK sources the renderer needs (microcode, texture layout) are now compiled into
the game, so the SDK tree need not be built. A `rexglue-sdk-0.14.0` folder beside the project, with
submodules, is found by itself; otherwise pass `-DNHL3ON3_SDK_SOURCE=<folder>`. A build folder
configured before this keeps its old empty value: pass the option once.

Checked: RTX 3080 on Windows, a match with core and synchronization validation: no messages.
Uncapped 8.5 ms a match frame on Vulkan, 8.9 ms on Direct3D 12; both 16.67 ms with vsync. Resize,
minimize and quit on both. Linux (WSL): X11 and Wayland with Mesa's software driver, Release and
RelWithDebInfo. Not checked: Linux on a real GPU (AMD, Intel, NVIDIA) and the Steam Deck.

## Shaders compiled ahead of time, and Shadergen (2026-12-26)

On the first launch background threads compile the game's shaders (`Precompile` in the renderer,
`nhl3on3_shader_library.cpp`): the 324 in `boot.big`'s effect files and the 102 in the executable.
They come from the player's own files, so nothing of the game is shipped, and go to the same disk
cache as before. Direct3D 12 takes about 19 s, Vulkan about 1 s; later launches 0.1 s.

First launch, worst frame of the first match on an RTX 3080: 3547 ms before; now 142-160 ms on
Direct3D 12 and 75-84 ms on Vulkan. What is left is not shader compilation.

- A pixel shader is built for each set of interpolators its effect file's vertex shaders write.
- A vertex shader has no vertex format until the game binds one, and some have up to four. The known
  ones are in `src/nhl3on3_vertex_layouts.inc`. To add more, play with
  `NHL3_RECORD_LAYOUTS=<file>`, then put the sorted, distinct lines of both files in the .inc.
- A shader that was missed is compiled when drawn; the log says `compiled while drawing`.
- `NHL3_NO_PRECOMPILE=1` turns this off.

ReXGlue 0.16's Shadergen was tried on the same files (its tool runs without moving the project to
0.16). It finds the same 426 shaders. With its reference layout it builds 201 of the 227 distinct
ones in the effect files. Its output is not used, because:

- it fixes one vertex layout per shader, and 7 of the 26 vertex shaders matched in a match use several;
- it expects bindless heaps and shader model 6 on Direct3D 12 and buffer addresses on Vulkan, so both
  backends would need another binding model;
- it skips the executable's 64 memory export shaders.

`rexglue shadergen info` and `disasm` are useful to look at a shader by effect file, with the names
of its constants and samplers. Effect files must be unpacked first (`tools/ea_big.py --extract`).

## Team colours: copies the CPU reads (2026-12-26)

Helmets and gloves were black. At the start of a match the game paints them with its `recolor_*` shaders, copies the picture to
memory, compresses it to DXT1 **on the CPU** and draws with the result. The copies only existed as host textures, so the game
compressed zeros. (ReXGlue's renderer needs `readback_resolve = "full"` for the same reason.)

- `WriteToGuest` writes such a copy to guest memory, tiled, before the call returns; `Device::ReadNow` submits and waits in the
  middle of a frame. About 22 copies while a match loads, 1024x1024 or 512x512; the slowest loading frame takes about 40 ms.
- `WantedByCpu` decides: colour, at least 512x512, below 1200 wide, never sampled by a draw, and not made more than 8 frames in a
  row. A CPU-read copy that is smaller than that would still be missed.

## Mipmaps, MSAA, copies (2026-12-26)

- All levels of 2D and cube textures are uploaded (`DescribeTexture` uses the SDK's layout); the small ones share one tile.
- Targets have the game's own sample count (RB_SURFACE_INFO, +10368): 4x for the scene, 2x for 640x360. Alpha to mask is alpha to
  coverage. A copy takes one sample, averages two or four, or takes the depth; the exponent bias is applied (always 0 so far).
- Match start: textures come from 64 MB heaps, shaders and pipelines stay ready in memory. `nhl3on3_pipelines.inc` lists the known
  pipelines; new ones go to `pipelines.txt` in the cache folder and are made at the next launch. To extend the list, add the lines
  of that file (sorted, each once).

## Differences from Shadergen's shaders (2026-12-26)

Its HLSL was compared with ours for what the game's shaders use. Fixed:

- **Gamma textures**: the players' colour textures have sign mode 3 for red, green and blue. They were used as they are, so jerseys
  were pale. `xgamma` applies the console's curve after filtering; `gm` holds four bits for each texture. Jersey colours are now
  within about 5 of 255 of ReXGlue's picture.
- The level of a fetch is the sum of the computed one, the register and the bias; the computed one was dropped for reflections.
  Fetches without a computed level use level 0 plus those two.
- Texel offsets (8 fetches), level queries (names and numbers on jerseys) and gradient queries (ice) returned nothing or were ignored.

Left as they are: `precise` maths, the reduced precision of square roots, and centroid sampling of vertex colours.

## Resolution, shape, frame rate (2026-12-26)

**Internal resolution** (`render_quality`): the game keeps thinking in 1280x720. `HostSize` gives the size a target is really drawn at
(1, 2 or 3 times); viewports, clears and copies are converted when they are used. Square targets of 512 and more stay as they are,
because the CPU reads them back. When there is no memory for a large target the game's own size is used. Vertex shaders move
everything half a pixel (Direct3D 9 pixel centres); without it the last column and row stayed dark.

**Shape** (`aspect_ratio`, any W:H from 1:4 to 4:1, `auto` = the display's):

- Targets grow along the longer side (21:9 is 1680x720, 9:16 is 1280x2276), so the picture is as sharp as in 16:9.
- The camera, culling and marker hooks in `nhl3on3_display.cpp` widen the 3D view; they were there already and are on again.
- 2D draws keep their shape (`ultrawide_ui_16x9`): the ones with a pixel shader in `ultrawide_ui_shaders` get a narrower or flatter
  viewport. Two exceptions fill the picture: the copy of the finished scene, and a single quad without a detailed texture that
  covers the whole frame while there is a scene (vignette, fades). Menus without a scene have black sides.
- Portrait (the top-down cameras, `portrait_ui_position`) means taller than wide. 16:10 and 4:3 keep the game's camera, show more
  above and below, and have the 2D in the middle.
- The top-down camera cuts the roof off with a clip distance (`cp`) in every vertex shader. Zeros keep everything.
- With the SDK's own renderer another shape is still not possible: a warning is logged and the output stays 16:9.

**Frame rate** (`fps_cap`): the SDK's vblank thread sets the pace. `CurrentPresentMode` decides how frames are shown: waiting for the
display; not waiting when the cap is above the display's rate, since waiting would hold it down; tearing allowed when VSync is off.
VSync off (`gpu.vsync = false`) also stops the SDK from pacing the vblank, so `HoldFrameRate` keeps the cap at the swap call.
The match clock runs equally fast at 30, 60 and 120 (about 6.4 game seconds a second).

On Linux the display's size and rate come from SDL. The SDK names that library after the build type (`libSDL3rd.so.0`), so the old
lookup of `libSDL3.so.0` found nothing and the renderer assumed a 1280x720 window.

## Third round: the Steam Deck (2026-12-28)

The Deck gave about 65 fps. Measured on a stand-in: a Ryzen 3700X (Zen 2, as in the Deck) held to 4 cores / 8 threads, Vulkan,
Release, uncapped, with the profiler. A match frame of about 600 draws went from 10.7 ms to 7.3 ms. Not measured on a Deck.

- **Textures** were hashed in full in every frame (28 MB). Now `Unchanged` probes a word per kilobyte, and hashes in full every 8th
  frame, once a texture was the same 8 times. One that ever changed after its upload (glyph caches, movies) is always hashed.
  Its layout and decoded fetch constant are kept with it (`Describe`).
- **Vertices** that stay the same go to memory that lasts (`PlaceVertices`, `Device::Keep`, 48 MB); the rest is copied in every frame
  as before. When that memory is full it is given back as a whole and filled again.
- `OverwriteProbe` checks a copy's destination more coarsely than before, but its start more closely.
- `NHL3_VERIFY=1` hashes everything all the same and counts the changes a probe missed: none of 120,000 texture and 60,000 vertex
  probes. `NHL3_FULL_HASH=1` and `NHL3_NO_KEEP=1` turn the two off, to compare.
- **Vulkan: alpha test** is a specialization constant. Every pixel shader could discard, which keeps a GPU from settling depth early;
  draws that do not test alpha now have a pipeline without it (bit 7 of a pipeline's mode). Compiled shaders are `.2.spv` files; the
  old `.spv` ones are no longer read and can be deleted. No gain could be seen on the RTX 3080; AMD is where it should matter.
- Vulkan sets viewport, scissor, stencil reference and index buffer only when they change.
- `[perf]` lines show the GPU's time on Vulkan, the render passes, and texture copies that had to interrupt one (none so far). If `gpu`
  is near the frame time the GPU is the limit, otherwise the main thread is.
- Left on the main thread: about 5 ms, of which small textures (bone matrices) and lookups 1.3, descriptors 0.7. The next step would
  be recording Vulkan commands on a thread of their own.
