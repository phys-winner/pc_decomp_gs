# Native 2D pixel filters

`tools/gsr_filter_decode.py` decodes the JP executable's actual shader-model-2
instructions and PRES/FXLC constant preshaders, then compares their evaluation
with these formulas on 3,600 deterministic inputs. The source effect SHA-256 is
`6a84082c677abdb1e29b2316931b2a5a0d4425f7551205fe02e67048b533be0a`.

Let D be the effect's `colorDiffuse0` (default white), T the sampled RGBA texture,
V the interpolated vertex RGBA, and B the four-component pixel constant c0.
All products and blends below are componentwise. Let
L(X) = X.g * 0.5866109728813171 + X.r * 0.298911988735199 + X.b * 0.11447799950838089.
The Base0 monochrome preshader uses double literals 0.586611, 0.298912, 0.114478;
its outputs are converted to float shader constants. The GLES implementation
uses the float coefficients for every source; the rounding difference is below
one RGBA8 quantization step. The original `_pp` precision hints do not specify
bit-exact intermediate rounding.

| Source | Default ids | Monochro ids | Negative ids | X |
| --- | --- | --- | --- | --- |
| Base0 | 1 | 5 | 9 | D |
| Base1 | 2 | 6 | 10 | T |
| Color0 | 3 | 7 | 11 | V |
| Color1 | 4 | 8 | 12 | T * V |

Default: O = X.
PS_*Monochro: O.rgb = X.rgb + B.rgb * (L(X) - X.rgb); O.a = X.a.
PS_*Negative: O.rgb = X.rgb + B.rgb * (1 - 2 * X.rgb); O.a = X.a.
There is no blend saturation, alpha interpolation, or premultiplication in any
of the twelve shaders. Alpha testing uses O.a, before framebuffer blending.
The normalized render target clamps outputs on storage. B.a is unused.

TecDefault's six passes select ids 1,2,3,4,1,2.
TecMonochro's six passes select ids 5,6,7,8,5,6.
The Skin passes share the General pixel shaders. Named Negative parameters
are independent shader objects; they are absent from both techniques.
The previous GetPixelShader implementation accidentally mapped them to Default.

The old oracle stopped at END-looking DWORDs inside comments, truncating 13
blobs (including Base0 Default and Monochro). The oracle now walks instruction
and comment lengths. The data generator repairs old cached exports by locating
the exact bytecode in the supplied executable, and appends the four previously
omitted Negative shader blobs. Regeneration produces 87 blobs: 37 vertex and 50
pixel shaders. `fx_pixel_filter_modes` maps validated bytecode hashes to ids.

## State and draw coverage

- Mode and all B/D components are captured in each batch key; mode zero ignores
  unused constants when comparing keys. Changes can never recolor queued quads.
- Both merged/static-index quads and general indexed triangle/strip/fan/line
  draws use `make_room` / `capture_key` / `draw_batch`. Ring orphan, subdata,
  mapped rings and VOID_GSR_NO_BATCH share the shader and uniform binding.
- Uniforms are uploaded only when their values change or the GL state shadow
  is invalidated. Present, raw-GL overlays and blits invalidate that shadow.
  StretchRect remains a copy operation, unaffected by pixel shader selection.
- Effect Begin/BeginPass/Commit/End now execute native descriptor/state logic.
  Native effects lazily save only states touched by executed passes, without
  guest state-block calls or per-pass guest allocations. CommitChanges outside
  an active pass updates no device state. Reset clears PS/c0; external state
  blocks record changed fields without changing live state and restore only
  those fields. Vertex-only blocks leave PS alone; blocks never restore RT.
  Texture generations prevent restoration from binding a recycled texture id.
- Shader handles are interned pinned cells with finite semantic identity;
  device binding, GetPixelShader, QI, AddRef and Release use the cell hooks.
  The five-slot shader vtable also provides GetDevice/GetFunction; invalid IIDs,
  unwritable output pointers, and null/unreadable shader bytecode are rejected.
  Final state-block Release frees both host storage and the guest cell.
  Identical PS/c0 calls return before renderer locks; mode-zero key comparisons
  ignore filter constants.
- Both 0x469450 and its inlined 0x46C5B0 copy already call the gsr vcalls at
  0x4694E2 (reset/255), 0x4694F7 (bind) and 0x469532 (c0 upload). No lifter or
  script changes are needed. Widescreen geometry adjustment preserves state.

## Explicit coverage limit

The other four embedded Tec0 effects contain 38 additional pixel shaders for
3D lighting, shadows and postprocessing. They are retained as complete bytecode
and receive distinct stable cells (semantic id 32 + blob index), but their
math is not implemented by the transformed-FVF quad renderer. Binding one logs
once per semantic cell and draws unfiltered. They are not silently classified
as monochrome/negative. This patch does not implement a general D3D9 shader
translator or a 3D vertex pipeline. Full effect_data shader execution remains
an open requirement beyond the twelve 2D filters.

## Verification

`gsr_host_selftest.c` runs the real renderer and extended offscreen selftest in
a surfaceless Mesa GLES context, including 60 RGBA8 readbacks across all twelve
modes, componentwise/extrapolated blends, alpha, adjacent filtered/unfiltered
quads and state-shadow invalidation. It passes with orphan/sub/map rings, with
shadow caching disabled, and without batching. `gsr_glue_selftest.c` exercises
cell lifetime, direct shader creation, constant bounds, reset and state blocks.
`gsr_effect_selftest.c` covers all named parameters and all twelve pass entries.
`gsr_native_selftest.c` exercises actual indirect guest-memory shader method
calls, 2,000 allocation/flush-free native effect cycles, and recycled texture
ids against the production renderer, glue, and effect runtime together.
Existing graphics geometry and effect-state-block lifetime tests also pass on
the host. Actual Android rendering and full EGL context destruction/recreation
are unverified: no device was used.
