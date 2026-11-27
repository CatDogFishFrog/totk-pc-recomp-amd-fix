# DLAA and the FSR upscaler: how they are built here

A reference for anyone (human or agent) who works on the upscaler, so that nobody has to rediscover how it fits together.
It records what the code does and what has been established; where something is not established it says so. Settings are
in [settings.md](settings.md), the rest of the renderer in [architecture.md](architecture.md).

Terms (the FSR guide's): *render resolution* is the size of the image the upscaler reads; *presentation resolution* is
the size of the image it writes; *Mipmap bias* is the texture LOD bias that offsets the loss of texture detail at a lower
render resolution.

## Files

| File | Role |
| --- | --- |
| `runtime/vk_dlaa.c` | The DLAA/upscaling stage shared by DLSS and FSR: finds the scene's images, applies scene jitter, runs `evaluate`, and selects the Mipmap bias (`dlss_mode`). |
| `runtime/vk_ffx.c`, `vk_ffx.h` | The FSR backend (Windows only): loads the AMD DLLs, creates the context, dispatches. |
| `runtime/ffx_api_min.h` | Hand-copied descriptor layouts and constants of the FSR SDK 2.4.0 ffx-api (no SDK code is compiled in). |
| `runtime/fsr_mask_group.c`, `runtime/fsr_mask_resid.c`, `runtime/shaders/dlaa_resid.comp` | Mask sources of Methods 5 and 6 (draw groups, temporal residual); the table and the `PROVIDERS` array of `fsr_mask.c` join them to the menu. The allowlist parser of `fsr_mask_group.c` is shared with Method 8. |
| `runtime/fsr_mask_sem.c`, `runtime/shaders/dlaa_sem.comp` | Mask sources of Method 8 (the semantic replay of draws named by shader lists): the table of sources, the lists, the journal, the coverage images and the merge pass; the replay itself is `sem_draw` and `vk_semobj_execute` in `vk_exec_draw.c`. |
| `runtime/fsr_mask_flow.c` | Mask sources of Method 7 (draws that read the scene as drawn so far, by data flow): the image tracker, the classes, the journal; the replay itself is `flow_draw` in `vk_exec_draw.c`. |
| `runtime/resolution.c` | Output and nominal scene sizes (`res_sizes`), and the Mipmap bias formulas (`res_dlss_lod_bias`, `res_fsr_lod_bias`). |
| `runtime/vk_device.c` | Enables the device extensions and features FSR needs; logs them (`fsr_feature_log`). |
| `runtime/vk_texture.c` | Adds the Mipmap bias to the material samplers (`vk_sampler_dlss_bias`, `make_sampler`). |

## Selecting FSR

`dlaa = 1` turns the stage on. `dlaa_backend = fsr` selects the newest FSR 4 version offered for the GPU, falling back
to the DLL's default (FSR 3.1); `dlaa_backend = fsr3` selects the newest FSR 3 version offered. Both use `vk_ffx_wanted`;
FSR is available only on Windows. `vk_ffx_device_exts` adds available FSR extensions at device creation, and
`vk_ffx_init` runs once the device exists.

## The AMD DLLs and the version

`amd_fidelityfx_loader_vk.dll` exports the five ffx-api entry points (`ffxCreateContext`, `ffxDestroyContext`,
`ffxConfigure`, `ffxQuery`, `ffxDispatch`) and finds `amd_fidelityfx_upscaler_vk.dll` next to itself; both are loaded
from the executable's folder. The upscaler DLL lists several versions. `vk_ffx_init` pins the newest FSR 4 version for
`fsr`, or newest FSR 3 version for `fsr3`, when offered for the GPU; otherwise it leaves the DLL's default. Every context
is created with the selected version (`ffxOverrideVersion`). The DLL is signed and its source
is not in this project: what happens inside is known only from the SDK's public headers, shaders and guide.

## What FSR is given (`evaluate` in `vk_dlaa.c`)

- **Colour**: the R11G11B10F light target, linear HDR, with automatic exposure.
- **Depth**: the D32F scene depth. Inverted or infinite depth is stated at context creation.
- **Motion vectors**: at the render resolution, in render pixels, from this frame's position to last frame's, without the
  jitter (`motionVectorScale` 1).
- **Jitter**: the jitter applied to the scene and passed to FSR. Normally `vk_dlaa_viewport` shifts scene draw viewports;
  on game version 1.4.3, `dlaa_cam_jitter` can instead apply it in the camera block. `next_jitter(w, ow)` selects the
  phase from render and presentation widths. `fsr_jitter_sign = -1` flips the sign sent to FSR for testing.
- **Context flags**: `FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | AUTO_EXPOSURE | DYNAMIC_RESOLUTION`, plus `DEPTH_INVERTED` and
  `DEPTH_INFINITE` as the scene needs, and `DEBUG_CHECKING` with `fsr_debug = 1`. No debug visualization or non-linear
  colour flag is set yet.
- **Context lifetime**: created with the dynamic-resolution flag and a maximum render size; each dispatch states its own
  `renderSize`. It is reused while it fits and recreated when output size, depth convention, or context requirements
  change. Recreating it resets FSR history.
- Optional inputs are asked of the upscaler once per context (`vk_ffx_uses_reactive`, `vk_ffx_uses_transparency`). For
  FSR 3.1, `ffxConfigure` hands it the constants the `fsr_*` settings name.

## The inputs, one by one: used or not

Every input of the FSR dispatch is either supplied by this code or it is not. There is no third state: an input that has
no real source is left out and the log says so.

| Input | State | What it is |
| --- | --- | --- |
| Colour, depth, jitter, reset, render and presentation size, camera near/far/fov, frame time | used | As above. |
| Motion vectors | used | The camera's reprojection from depth (`dlaa_mv.comp`) with the per-object draws (`dlaa_objmv`, `vk_exec_draw.c`) written over it. |
| Sharpness | used | `fsr_sharpness`, passed as `sharpness`; DLSS/game `sharpness` is separate. |
| Reactive mask | used | An R8 image at scene resolution, `e->mask`. It is passed to FSR when the context accepts the resource and `mv_pass` wrote it from at least one source that is on. Contents are below. |
| Transparency and composition mask | used, if a source is on | An R8 image at scene resolution, `e->tc`, its own image. It is passed when the context accepts the resource and `mv_pass` wrote it from at least one source that is on; every source is off by default, so by default it is not supplied. Contents are below. |
| Exposure | not supplied | `AUTO_EXPOSURE` is set on the context. |

## What goes into each mask

Every way a pixel can enter a mask is a *source*: a row of the table in `runtime/fsr_mask.c`, with a setting of its own
(`fsr_mask_*`, the "FSR mask sources" rows of the Video tab, listed in [settings.md](settings.md)). The enabled sources of
a mask combine per pixel by the larger value. `fsrmask_plan` turns the settings into one frame's plan, `mv_pass` in
`vk_dlaa.c` hands the plan to `dlaa_mv.comp` as push constants (Method 8 has a merge pass of its own after it), and a mask nobody feeds is not written and not given to
FSR. DLSS keeps its one bias mask: the three character classes at the Character trails strength, no other source.

A new source is a table row and a catalog text (`UI_MENU_FSRM_*`); the menu builds its rows from the table. Methods in their own files (5 to 8) bring their rows and diagnostic switches through the `PROVIDERS` array of `fsr_mask.c`. Which pixels
a source marks is a hypothesis to check in the Debug view of the Video tab (the Reactive and T&C inputs views), not an
established property of the game's materials.

### Method 1: G-buffer class

Target 0 of the G-buffer carries an object class in green. Measured on single frames: Link 253/255, other characters and
creatures 125, held items 160, foliage 32, terrain 0. `dlaa_mv.comp` compares the value with each class's band
(`BANDS` in `fsr_mask.c`):

| Source (setting) | Mask | Band | Default |
| --- | --- | --- | --- |
| Link (`fsr_mask_r_link`) | Reactive | 207..255 | on |
| Characters and creatures (`fsr_mask_r_creatures`) | Reactive | 65..142 | on |
| Held items (`fsr_mask_r_held`) | Reactive | 143..206 | on |
| Foliage (`fsr_mask_r_foliage`, strength `fsr_mask_r_foliage_level`) | Reactive | 28..36 | off |
| Foliage (`fsr_mask_tc_foliage`, strength `fsr_mask_tc_foliage_level`) | T&C | 28..36 | off |

The three character bands are contiguous and together equal the single threshold (above 64/255) the characters' mask
had before, so with all three on nothing changed. Their value is the Character trails strength (`dlss_char_mask`, default
65%, at most 90% for FSR; 0 turns the three off). The pass also marks a 3x3 area around the pixel's previous-frame
position when that position belonged to an enabled character class: this covers the footprint of a character whose motion
vector is only the camera's. Foliage is a narrow comparison round its measured value, not a threshold, so it cannot grow
into the character bands; it has no footprint. Its strengths are percent, default 25, a starting value nobody measured.
Reactive and T&C foliage are separate sources on purpose: the first tests unstable reconstruction of moving leaves, the
second a colour that changes although the motion vector is right.
Not established: that the band values hold in every scene (they are single-frame measurements), that foliage moves with
the wind in the G-buffer class, and that either mask helps foliage at all.

### Method 2: alpha replay

`alpha_draw` and `vk_alphaobj_execute` replay qualifying draw calls with the game's shaders into an R8 target cleared to
1, depth-tested and with no depth writes. The value is `1 - retained_alpha`, capped at 0.9 for Reactive and 1.0 for T&C,
zero outside covered draw pixels and on the sky (scene depth at the far plane).

A draw qualifies only when it belongs to the armed light/depth targets, target 0 has blend enabled, and the RGB blend
uses either `ONE_MINUS_SRC_ALPHA` for destination alpha coverage or `SRC_ALPHA`/`ONE` for alpha-scaled ADD coverage.
It must also have a usable, non-multisample pipeline, enabled depth test, disabled depth writes, and no feedback or
storage resources. Plain additive blends (taken by Method 4 instead) and unbuilt pipelines are omitted, and so are indirect draws, draws with byte
indices and line loops unless a draw-type source takes them (Method 3). The log line `vk_exec: reactive mask draws`
reports omitted draws by cause.

The two blend kinds are separate sources, and each can feed Reactive, T&C or both:

| Blend kind | Reactive | T&C |
| --- | --- | --- |
| Alpha-blended (`ONE_MINUS_SRC_ALPHA`) | `fsr_mask_r_alpha_blend`, on | `fsr_mask_tc_alpha_blend`, off |
| Alpha-scaled additive (`SRC_ALPHA`, `ONE`) | `fsr_mask_r_alpha_add`, on | `fsr_mask_tc_alpha_add`, off |

A draw is recorded once and drawn into the image of each mask it feeds; a blend kind no enabled source takes is not
recorded at all, which saves the second pass. The replay does not know what a draw is: smoke, glass and water that pass
the criteria above are taken alike, and the replay can widen the coverage where the original draw relied on stencil. The
T&C alpha sources write the same coverage as the Reactive ones into the T&C image; they are experimental and off. The
old `fsr_alpha = 0` still turns every alpha source off, and with them the draw-type sources of Method 3, which only
widen the alpha sources.

No source for a mask means `e->mask` (or `e->tc`) is not written and FSR receives no resource for that input. The log line
`fsr: masks given` says, whenever it changes, which masks were given and which the context takes.

### Method 3: draw types of the replay

Three kinds of draw call were not repeated by the replay, because the host turns them into something else before Vulkan
sees them or reads their arguments from the GPU. Each is now a source of its own, for each mask, off by default, so that
every type can be tested alone:

| Draw type | Reactive | T&C | How the replay repeats it |
| --- | --- | --- | --- |
| Line loop | `fsr_mask_r_draw_line_loop` | `fsr_mask_tc_draw_line_loop` | `op_draw` draws it as a strip of `n + 1` indices with the first vertex again; the replay reuses those generated indices. |
| Byte indices | `fsr_mask_r_draw_byte_index` | `fsr_mask_tc_draw_byte_index` | `op_draw_idx` widens them to 16 bits in a scratch buffer; the replay binds that copy (index type 16 bit, as the original draw does). |
| Indirect (`DrawElementsIndirect`) | `fsr_mask_r_draw_indirect` | `fsr_mask_tc_draw_indirect` | The replay issues the same `vkCmdDrawIndexedIndirect` on the game's argument buffer, with the game's index buffer. |

A draw-type source adds no coverage of its own. The draw still has to qualify as in Method 2 (blend kind, depth test, no
feedback, no storage resources, a built pipeline), and it goes into the masks that both its blend kind and its type name:
a byte-index draw of an alpha-blended kind goes into the Reactive mask when `fsr_mask_r_alpha_blend` and
`fsr_mask_r_draw_byte_index` are on, and into the T&C mask when `fsr_mask_tc_alpha_blend` and `fsr_mask_tc_draw_byte_index`
are. With no alpha source feeding a mask its type sources do nothing. Cost: the draws of an enabled type are recorded
and drawn a second time, as in Method 2.

The log line `vk_exec: reactive mask draws` ends with the draws of each type seen and recorded, so a type that never
shows a recorded draw in a scene can be told apart from one whose draws do not qualify (the causes are in the same
line). The counts do not say what a draw is.

Not established: that any of the three types holds a category of effect (smoke, sparks, glass) in this game; the counts
and the Debug view of the Reactive and T&C inputs are how to find out, one type at a time. Limits: the argument buffer of
an indirect draw is read by the GPU at the replay, at the end of the scene; if the game rewrites it later in the same
frame, the replay draws with the later arguments. Pipelines with writable storage, images or texel buffers are still not
replayed (the shader would run again with its side effects), for every type. Byte indices in device-local memory are not
drawn by the host at all, so they are not replayed either. This is not a classification: a line loop or an indirect draw
that qualifies is taken whatever it draws.

### Method 4: additive light replay

The alpha replay does not take plain additive draws (source ONE, destination ONE): their shader alpha is no coverage. Method 4
takes them by what they add instead. The draws are recorded a second time, like Method 2 (`light_draw_`,
`vk_lightobj_execute` in `vk_exec_draw.c`; same shaders, descriptors, jittered viewport, depth test without depth writes,
no feedback or storage resources), but into an RGBA16F image `e->light` cleared to 0 and with the game's own additive
blend, so the image holds the light those draws add (for the alpha-scaled kind already multiplied by their alpha). The image
is made the first time a light source is on. `dlaa_mv.comp` takes its brightest channel `s`, tone-maps it (`t = s / (1 + s)`,
a white of 1 gives 0.5), stretches what lies above the threshold over 0..1 and multiplies by the strength; the sky takes
none. The result goes into the Reactive mask by the larger value, like every source. Which draws are recorded is decided
per source:

| Source (setting) | Takes | Default |
| --- | --- | --- |
| Plain additive draws (`fsr_mask_r_add_plain`) | every draw with source ONE over destination ONE | off |
| Alpha-scaled additive draws, light signal (`fsr_mask_r_add_alpha`) | every draw with SRC_ALPHA over ONE; signal is the light, not the alpha (the coverage source of Method 2 is separate) | off |
| Sparks and flames (`fsr_mask_r_add_sparks`) | a draw of either kind whose fragment shader hash is on `fsr_add_shaders_sparks` | off |
| Electricity (`fsr_mask_r_add_electric`) | the same, list `fsr_add_shaders_electric` | off |
| Magic effects (`fsr_mask_r_add_magic`) | the same, list `fsr_add_shaders_magic` | off |
| Other emitters (`fsr_mask_r_add_other`) | the same, list `fsr_add_shaders_other` | off |

The two parameters of the method, `fsr_add_level` (strength, default 60%, at most 90%) and `fsr_add_threshold` (default
10%), are one pair for all sources, because the light of every source goes into one image; they are `FsrMaskParam` rows
of `fsr_mask.c`, shown under the sources. A list is hex hashes of the fragment shader's SPIR-V (FNV-1a, the `fs` value of
`TOTK_DUMP_LOG`, `fsrmask_spirv_hash`), separated by commas or spaces, at most 64; an empty list takes no draw. The groups
(sparks, electricity, magic, other) are names for the lists, not something the game states: the hashes are put there by
whoever has found them. `fsr_add_log = 1` logs every 300 frames the hash, blend kind and draw count of the additive draws
(`fsr: additive draws ...`) to find them; `vk_exec: additive light mask draws` in the 600-frame summary counts recorded
and refused draws. The draw types of Method 3 apply: a line-loop, byte-index or indirect additive draw is recorded when
the Reactive source of its type is on. A draw both replays take is recorded twice, once for each image.

Not established: that any additive draw's light corresponds to a pixel where FSR's history is wrong, that the tone map,
threshold and strength defaults suit any effect (they are starting values nobody measured), and that a hash is stable
across translator versions (it is of the translated SPIR-V). Plain additive draws also include glows, flares and light
shafts, which the source cannot tell from sparks: the list sources exist so that one group is tested alone. Limits: only
Reactive is fed (no T&C source); a draw with depth writes, no depth test, feedback or storage resources is not replayed.

### Method 5: draw groups and an allowlist

A group is every draw whose vertex and fragment shaders have given SPIR-V hashes (FNV-1a 64 over the SPIR-V bytes). These
are the values `TOTK_DUMP` writes in `passes.txt` as `vs <hash> fs <hash>`, so a signature found in a dump goes into a
list as it is. The code is `runtime/fsr_mask_group.c`.

| Source (setting) | Mask | List | Default |
| --- | --- | --- | --- |
| `fsr_mask_r_draw_group` | Reactive | `fsr_draw_allow_r` | off |
| `fsr_mask_tc_draw_group` | T&C | `fsr_draw_allow_tc` | off |

A list entry is `fs`, `vs:fs`, `*:fs` or `vs:*` (hex, `0x` optional), separated by commas, semicolons or blanks. `*:*` is
rejected because it would take every draw; an entry that is not a hash is logged and ignored; an empty list does nothing.
The lists are `totk.ini` keys only; the menu has the two switches.

A draw of a group goes through the alpha replay (`alpha_draw` in `vk_exec_draw.c`) into the image of the mask whose list
names it. It must still qualify there: an alpha-blended or alpha-scaled additive blend, depth test without depth writes,
no feedback or storage resources, a built pipeline. So a group adds to a mask beside the blanket alpha sources and does not
widen what the replay can repeat; to leave only one confirmed group in the T&C mask, switch the `fsr_mask_tc_alpha_*`
sources off. A draw of a type taken on request (Method 3) is taken only when the type source of that mask is on.
`fsr_alpha = 0` turns the groups off too.

The journal (`fsr_draw_log`) logs `fsr group: new signature ...` the first time a signature is seen (blend kind, depth
state, target format, draw type and the replay's verdict), and every 600 frames a line per signature whose counts
changed. The verdict is the same cause the `vk_exec: reactive mask draws` counters give. It sees only blended draws into
the armed light target; opaque draws and plain additive blends are not in it.

To find a signature: dump a scene with and without the effect, narrow the candidates in `passes.txt`, check them against the
journal, put the hashes into the list of one source, look at the mask in the Debug view with no other source on, then
restart the game and repeat.

Not established: that a pair of hashes identifies a material. A hash can join different materials or split into many
variants. The allowlist uses shader hashes only; texture slots, uniform blocks and render targets are not part of a
signature.

### Method 6: temporal residual after reprojection

The pass `shaders/dlaa_resid.comp` (`runtime/fsr_mask_resid.c`) runs after the final motion vectors (camera plus object).
It compares the luminance of this frame's light target with last frame's, taken where the vector says the surface was
(with both frames' jitter), and writes how far this frame's value lies outside the range of last frame's 3x3 neighbourhood
there, relative to the brighter of the two. The range, not one sample, takes the jitter and the resampling out of the
result. The residual is then the value above the threshold `fsr_resid_threshold`, scaled to 0..1.

Disocclusion edges are left out in two ways: a pixel whose previous position is outside the picture, and a pixel whose motion
vector differs by more than `fsr_resid_edge` pixels from a neighbour two pixels away, get 0. The luminance history (R16F,
two images per render size) is chained only when this frame follows the previous one and FSR is not resetting its history.

| Source (setting) | Mask | Area | Strength (setting) | Default |
| --- | --- | --- | --- | --- |
| `fsr_mask_tc_resid_foliage` | T&C | the foliage class band (28..36, Method 1) | `fsr_mask_tc_resid_foliage_level` (25) | off |
| `fsr_mask_tc_resid_class` | T&C | the band `fsr_resid_class_lo`..`fsr_resid_class_hi` (0..0, terrain) | `fsr_mask_tc_resid_class_level` (25) | off |
| `fsr_mask_tc_resid_all` | T&C | the whole picture (risky) | `fsr_mask_tc_resid_all_level` (25) | off |
| `fsr_resid_view` (diagnostic) | none: nothing reaches FSR | the unrestricted map | | off |

The residual only adds to the T&C mask (the larger of the value the mask pass wrote and the residual times the level) and
only while the FSR context takes the T&C input; it never feeds the Reactive mask. `fsr_resid_view` draws the unrestricted map
in place of the T&C tile of the Debug view's inputs (Inputs mode, "T&C mask (input)" view). Suggested order: look at the
map in controlled series (still camera, moving camera, a scene without animated effects), then limit it to a class, and
only then turn a source on.

Limits: the residual also comes from lighting changes, noise, disocclusion, wrong vectors and jitter, so it is a locator of
instability and not a recogniser of materials. Without an area limit the T&C mask can come out almost full-screen.

Not done: limiting the residual to a confirmed draw group or to the area of one pass. That needs a third coverage image
beside the Reactive and T&C ones (the replay writes two now), and the T&C alpha image does not do, because it mixes a group
with the blanket sources. Draws without a blend are not in the Method 5 allowlist; Method 8 takes them (a separate replay with images of its own), but it does not limit the residual either.

The shader is new: `runtime/dlaa_resid_spv.h` is made by `python tools/build_shaders.py` (glslc and spirv-val needed), and
`tools/build_game.py` refuses to build until it exists.

### Method 7: data flow (reflections, refraction, composition)

`runtime/fsr_mask_flow.c` follows image identity through the frame and sorts each draw into the scene's light target (with
the scene depth) by what its fragment shader samples. Three sets are kept per frame: images that hold the scene's colour
(a texture copy or blit from the light target, and a colour target a draw filled while sampling such an image), images that
hold its depth (copies of the depth, likewise), and the colour targets other passes drew while the scene was open. The
copy hook is the end of `copy_t2t` (`vk_exec_xfer.c`), the draw hook `flow_draw` (`vk_exec_draw.c`), the scene's identity
comes from `vk_dlaa_flow_scene`.

| Class | A draw into the scene targets that samples | Meant to find |
| --- | --- | --- |
| Refraction (`FSRF_REFRACT`) | an image holding the scene colour, none holding its depth | refraction, heat haze, glass or water that bends the picture |
| Screen-space (`FSRF_SSR`) | an image holding the scene colour and one holding its depth | screen-space reflections |
| Other colour target (`FSRF_TARGET`) | a colour target another pass drew this frame that holds neither | planar reflections, probes, offscreen composites |

The classes do not overlap except that a draw can be Other-target as well. Each class is one source per mask:

| Source (setting) | Mask | Default |
| --- | --- | --- |
| `fsr_mask_r_flow_refract`, `fsr_mask_r_flow_ssr`, `fsr_mask_r_flow_target` | Reactive | off |
| `fsr_mask_tc_flow_refract`, `fsr_mask_tc_flow_ssr`, `fsr_mask_tc_flow_target` | T&C | off |

The mask is the geometry of the draw, not the pass: a taken draw is recorded a second time like the alpha replay's (the
game's shaders, descriptors, jittered viewport, depth test, no depth writes, no stencil) into the alpha replay's R8 image of
the mask, with the blend `ZERO`/`ZERO` that writes 0 wherever the draw covers a pixel; the images are cleared to 1 and
`dlaa_mv.comp` reads `1 - value`, so a covered pixel has full coverage, up to the mask's cap (0.9 Reactive, 1.0 T&C), and
combines with the other sources by the larger value. The sources have no strength setting. A draw that wrote depth is
replayed with the inclusive comparison (`LESS` becomes `LEQUAL`, `GREATER` becomes `GEQUAL`), because the replay runs
against the scene depth that holds the draw's own values. A draw is left out when it has no depth test (a full-screen
composite would mark the whole picture), when its pipeline is in the feedback layout (the alpha replay refuses those too,
so a draw that samples the light target itself is classified but not replayed), when it is a line loop, byte-index or
indirect draw, or when it has storage resources. `fsr_flow_only_r` and `fsr_flow_only_tc` restrict a mask's sources to
fragment shader hashes that were confirmed one by one; an empty list takes every draw of an enabled class.

The journal (`fsr_flow_log`) logs `fsr flow: new signature ...` the first time a (vertex shader, fragment shader, classes)
is seen, with the state of its first draw and the verdict, and every 600 frames the counts that changed; the 600-frame
summary line `vk_exec: data-flow mask draws` counts the classes and the causes. Suggested order: switch one source on with
every other source off, look at the mask in the Debug view's inputs, find the shader hashes in the journal, put the
confirmed ones in the list, and only then combine.

Not established: that any class holds a category of material in this game (reading the scene is not proof of a
reflection: the game's ordinary materials may read such targets too, and "Other colour target" is the broadest class); that
the game gets its refraction or reflection input by a texture copy or a draw into another target at all (a draw that
samples the light target in place is classified, not replayed); that the replay's coverage equals the visible area of the
draw (instancing, stencil and later overdraw can change it). Limits: the tracker follows copies and draws of this frame
only, so a texture that holds last frame's scene is not seen; a set holds an image until the frame ends even when the game
reuses it; at most 64 images per set. It works on the sequential replay only: with `replay_workers` above 0 the order of a
frame's ops across chunks is not known, the sources do nothing and the log says so once (`fsr flow: not supplied`). The
tracker's logic (the sets and the classes) has a test that needs no game: `tests/fsr_mask_flow_check.py`. The replay itself
has not been run against the game.

### Method 8: semantic replay of chosen draws

Methods 2 to 7 take draws by their blend state or by what they read. Method 8 takes the draws a player has *named*: five
groups, each with a list of shader hashes, and a draw whose vertex and fragment shaders a list names is repeated whether it
is opaque, alpha-tested or blended. The lists use the form of Method 5 (`fs`, `vs:fs`, `*:fs`, `vs:*`; hex, `0x` optional,
`*:*` refused; parser `fsrgroup_list_parse` in `fsr_mask_group.c`, shared with Method 5) and the hashes are those of
`TOTK_DUMP`'s `passes.txt`. The groups are names for the lists, not something the game states; the code is
`runtime/fsr_mask_sem.c`.

| Group | Meant for | List (`totk.ini`) | Reactive source | T&C source |
| --- | --- | --- | --- | --- |
| Water | water surfaces | `fsr_sem_water_shaders` | `fsr_mask_r_sem_water` | `fsr_mask_tc_sem_water` |
| Screens | animated screens and holograms | `fsr_sem_screen_shaders` | `fsr_mask_r_sem_screen` | `fsr_mask_tc_sem_screen` |
| Panels | magic panels, runes, animated panels | `fsr_sem_panel_shaders` | `fsr_mask_r_sem_panel` | `fsr_mask_tc_sem_panel` |
| Glass | glass, crystal, ice, shields, barriers | `fsr_sem_glass_shaders` | `fsr_mask_r_sem_glass` | `fsr_mask_tc_sem_glass` |
| Reflections | a shader found to draw reflections | `fsr_sem_reflect_shaders` | `fsr_mask_r_sem_reflect` | `fsr_mask_tc_sem_reflect` |

Every source is off by default, has its own switch and its own strength (`..._level`, percent: default 50 for Reactive, at
most 90; default 100 for T&C, which is the binary coverage), and combines with every other source of both masks by the larger
value. The Reactive and T&C sources of a group are separate on purpose, so that the two can be measured one at a time before
they are used together; the lists are one per group and serve both. An empty list takes nothing.

How it works. `sem_draw` (`vk_exec_draw.c`) looks at every draw into the armed scene targets while a source, the coverage view
or the journal is on. A draw named by a list is listed a second time with the game's shaders, descriptors, jittered viewport
and depth test, without depth writes and without stencil, into an R8 target with a blend that writes 0 where the draw covers a
pixel; the images are cleared to 1, so `1 - value` is binary coverage. A draw that wrote depth is replayed with the inclusive
comparison (`LESS` to `LEQUAL`, `GREATER` to `GEQUAL`), as in Method 7. The draw is recorded once and `vk_semobj_execute` draws
it into every image it goes into: per mask one image with a layer per group (a draw goes into the layer of each group that
lists it, for each mask whose source is on) and one image for the coverage view. `fsr_mask_sem.c` owns the images (one set per
render size) and clears them in `fsrsem_prepare`, called by `mv_pass` before the draws are executed. After the mask pass,
`fsrsem_run` (`dlaa_sem.comp`) merges coverage times strength into `e->mask` and `e->tc` by the larger value; it reads the
image's old value only when the mask pass wrote it this frame, and it runs before the residual pass, which merges into the T&C
image the same way. The merge pass keeps nothing between frames. The sky is not left out: a list names what the player asked
for.

A mask the sources wrote is supplied to FSR only in a frame in which a draw of a group that feeds it was recorded; a mask with
no recorded draw is not supplied that frame (the rule below). The log line `fsr semantic: pass state` says which masks were
written, and `fsr: masks given` still says what FSR got.

Taken: ordinary draws with a depth test and no feedback, a built pipeline and no storage resources. Not taken (counted by cause
in `vk_exec: semantic mask draws`, every 600 frames): draws without a depth test (a full-screen composite would mark the whole
picture), with feedback, line-loop, byte-index and indirect draws (Method 3's types are not extended to this replay), draws
with storage resources, draws whose pipeline is still building, multisampled draws. A chunked replay (`replay_workers` above 0)
records under the same lock as the alpha replay; unlike Method 7 the semantic replay needs no order of the frame's ops.

Debug and journal. `fsr_sem_view` records the draws of every group that has a list, whatever its sources are set to, into the
view image and draws their binary union in the T&C tile of the Debug view's inputs (pick the T&C mask view); nothing from it
reaches FSR. It is the draw-only view a list is checked with before a source is turned on. If `fsr_resid_view` is on too, that
tile shows the residual map and the log says so once. `fsr_sem_log` logs `fsr semantic: new signature ...` once for every
distinct (vertex shader, fragment shader) of the draws into the scene targets, blended or not (blend state, depth state, target
format, draw type, the groups that list it and the verdict), and every 600 frames a line per listed signature whose counts
changed. This is how a hash is found that the blended draw journal (`fsr_draw_log`) never sees: opaque and alpha-tested draws.
Suggested order: find candidates (`TOTK_DUMP`, `fsr_sem_log`), put them in one group's list, look at the coverage view, turn
on one T&C source at 100 % with every other source off, compare against no mask, and only then try the group in Reactive or
combine groups.

Not established: that a hash pair identifies a material (a hash can join different materials or split into many variants, and
it is of the translated SPIR-V); that a draw's coverage equals the visible area of its surface (instancing, stencil, later
overdraw); and that any strength is right for any group (the defaults are starting values nobody measured). Binary coverage
does not say how strong the mask should be. The shader is new: `runtime/dlaa_sem_spv.h` is made by `python tools/build_shaders.py`
(glslc and spirv-val needed), and `tools/build_game.py` refuses to build until it exists.

### Not implemented

No source recognises animated textures or reflections by name; Method 7 sorts draws by what they read, which is a hypothesis, not a recogniser, and Method 8 takes only what a player has named. Additive light
feeds only Reactive, not T&C. The residual can be limited by G-buffer class or left unrestricted, but not yet restricted
to a confirmed draw group or pass area. Of the draw types, only the three described in Method 3 are replayed (Methods 7 and 8 take ordinary draws only). Method 8 has no strength per pixel (its coverage is binary, times one strength per source), no source for the sky or for draws without a depth test, and nothing that finds hashes by itself.

## Rule: no stand-ins

If an input, a mask or a feature is not implemented, it is absent, and the log says so in plain words (`not supplied`,
`not implemented`, an error where it is one). Nothing is filled in with something that merely looks like it: a copy of
another mask, a constant, a guess from the picture. This documentation uses the same two words for every input: used, or
not. Work that is wanted but not done is listed as not done, with what it waits for.

## Render resolution

- `resolution.c` asks for a *nominal* scene size (`scene_for`, rounded to the nearest pixel: 1129x635 for Balanced at
  1920x1080). The patch (`site scene` in `recomp/patches-v143.txt`) passes it to the game's renderer as two floats.
- The size FSR actually gets is the width and height of the game's light target (`w`, `h` in `evaluate`). In the logs of FSR
  runs it is the nominal size rounded down to a multiple of 8 (1129x635 gives 1128x632, 960x540 gives 960x536; sizes that
  are already multiples of 8 do not change).
- That rounding is not in the host: `scene_for`, `nvn_api_obj.c` (the texture builder passes sizes through) and
  `vk_texture.c` do not align sizes. It happens in the game's own target setup, which this repository does not contain in
  readable form, so it is observed, not located.
- `evaluate` logs `dlaa: render resolution ...` whenever the sizes change, with the nominal scene and the Mipmap bias worked out
  from each. `vk_dlaa_viewport` logs the scene's viewport and scissor once per distinct combination (FSR only) and says
  whether both cover the whole target; the two had not been compared before that line existed.

## Mipmap bias

`dlss_mode` adds a bias to the material samplers (filtered, mipmapped, repeating ones; `vk_sampler_dlss_bias`). The sum
with the game's own bias is clamped to `maxSamplerLodBias` in `make_sampler`. FSR: `log2(k) - 1`; DLSS: `log2(k)`; k is
render width over presentation width from the nominal scene (`res_fsr_lod_bias`), not from the target actually drawn. The
log line `dlaa: mipmap bias ...` gives the value in use.

## Device requirements

`vk_ffx_device_exts` adds, where the device has them: `VK_KHR_cooperative_matrix`, `VK_EXT_shader_float8`, and
`VK_KHR_compute_shader_derivatives`, falling back to `VK_NV_compute_shader_derivatives` when the KHR one is missing
(either satisfies `SPV_KHR_compute_shader_derivatives`). The rest FSR uses is core Vulkan 1.3. `vk_device.c` chains the
feature structs and, for FSR runs, logs `vk: FSR device features: ...` (which derivatives extension, its two features,
`shaderStorageImageReadWithoutFormat`). A missing feature is only reported, never required. Which DLL version creates the
shader modules that declare the derivatives capability is not established.

## Constants checked against the SDK

`ffx_api_min.h` was compared with the headers of tag v2.4.0 (a program printing constants, `sizeof` and `offsetof`):
43 shared values are identical, `ffxDispatchDescUpscale` is 432 bytes with `flags` at offset 428. Values it does not have
yet: `FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE` 256 (1<<8), `FFX_UPSCALE_ENABLE_DEBUG_VISUALIZATION` 512 (1<<9),
`FFX_UPSCALE_FLAG_DRAW_DEBUG_VIEW` 1 (1<<0), `FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB` 2, `FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_PQ` 4.
