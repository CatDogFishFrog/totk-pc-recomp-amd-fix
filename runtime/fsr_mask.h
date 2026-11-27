// The sources of FSR's two optional mask inputs, the Reactive mask and the Transparency and composition (T&C) mask
// (fsr_mask.c). Every way a pixel can get into one of the masks is a row of one table, switched by its own setting:
// the Video tab of the menu builds its rows from the table (ui/menu.cpp rows_fsr_masks), and vk_dlaa.c reads the
// frame's plan from it. A source is independent of the others: the enabled ones combine, per pixel by the larger
// value, into the mask of their target.
//
// Methods (what reads the picture to find the pixels):
//   G-buffer class: the green channel of the G-buffer's target 0 carries an object class (Link, creatures, held items,
//     foliage); dlaa_mv.comp compares it with the class's band. Reactive and T&C take it separately.
//   Alpha replay: the alpha-blended draws into the light target are recorded a second time into an R8 image that keeps
//     what stays see-through (vk_exec_draw.c alpha_draw); the shader turns it into coverage. The two blend kinds that
//     qualify are two sources, and each can feed Reactive, T&C or both.
//   Draw types of the replay: the replay by itself takes only the draws it can repeat exactly (indexed with 16 or 32 bit
//     indices, and without indices). Line loops, draws with byte indices and indirect draws are three more sources, one
//     per type and per mask, each switched on to test that one type. A type source adds no coverage of its own: it lets
//     the draws of its type that the blend kinds above qualify go into the mask it names (a draw goes into the masks
//     both its blend kind and its type name), so it does nothing while no alpha source feeds that mask.
//   Additive light replay (method 4): the draws that add light to the scene (plain additive, ONE over ONE, and the
//     alpha-scaled kind) are recorded into an RGBA16F image that keeps the light they add; the shader turns the brightest
//     channel into a Reactive value (tone-mapped, above a threshold, up to a strength). Which draws go in is a source
//     each: every draw of one of the two blend kinds, or only the draws whose fragment shader is on a list the player
//     keeps for one kind of emitter (sparks and flames, electricity, magic, other). The signal's strength and threshold
//     are parameters of the method (the FsrMaskParam rows under its sources), not of a source.
//   Draw groups (fsr_mask_group.c): the replay of the alpha-blended draws, restricted to draws whose shaders are on an
//     allowlist of shader hashes (one list per mask). Adds the group to the mask it names beside the blanket alpha sources.
//   Residual (fsr_mask_resid.c): the per-pixel difference between this frame's light target and the previous one moved
//     along the motion vectors; limited to a G-buffer class band (or, as an explicit experiment, the whole picture) it
//     feeds the T&C mask.
//   Data flow (fsr_mask_flow.c, method 7): the draws into the scene's light target whose fragment shader samples an image
//     that holds the scene as drawn so far (a copy of the light target or of the scene depth, or a colour target another
//     pass drew this frame) are recorded a second time as binary coverage into the alpha replay's images. Three kinds of
//     reader (refraction, screen-space reflection, other colour target) are three sources per mask.
//   Semantic replay (fsr_mask_sem.c, method 8): the draws of named groups (water, screens, magic panels, glass and
//     crystal, reflections), picked by shader hash lists the player keeps, whatever their blend state, are recorded a
//     second time into images of their own (one per mask and group) as binary coverage; the pass of that file merges the
//     coverage times each source's strength into the Reactive and T&C images. One source per group and mask.
// Which pixels a source marks is a hypothesis to test in the Debug view of the Video tab, not a known property of the
// game's materials: docs/dlaa.md, "What goes into each mask".
#pragma once
#include <stdint.h>
#include "ui_text.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { FSRM_REACTIVE, FSRM_TC, FSRM_TARGETS } FsrMaskTarget;
typedef enum {
    FSRM_GBUFFER_CLASS,
    FSRM_ALPHA_REPLAY,
    FSRM_DRAW_TYPE,
    FSRM_ADDITIVE_LIGHT,
    FSRM_DRAW_GROUP,   // fsr_mask_group.c: allowlisted draw groups, by shader hash
    FSRM_RESIDUAL,     // fsr_mask_resid.c: temporal residual after reprojection
    FSRM_DATA_FLOW,    // fsr_mask_flow.c: draws that read the scene as drawn so far (reflection, refraction, composition)
    FSRM_SEMANTIC,     // fsr_mask_sem.c: draws of a named group, by shader hash list, replayed into images of their own
} FsrMaskMethod;

// G-buffer classes. The first three are the characters (they share the Character trails strength and the previous-frame
// footprint, dlaa_mv.comp); the order is the shader's, which treats classes 0..2 as characters.
typedef enum { FSRM_CLASS_LINK, FSRM_CLASS_CREATURE, FSRM_CLASS_HELD, FSRM_CLASS_FOLIAGE, FSRM_CLASSES } FsrMaskClass;
#define FSRM_CHARACTER_CLASSES 3

// The blend kinds of the alpha replay (vk_exec_draw.c alpha_blend_class): destination factor ONE_MINUS_SRC_ALPHA (blend
// and premultiplied blend), and source factor SRC_ALPHA with destination ONE (additive scaled by alpha).
typedef enum { FSRM_ALPHA_BLEND, FSRM_ALPHA_ADD, FSRM_ALPHA_CLASSES } FsrMaskAlpha;

// The draw types the replay takes only on request (vk_exec_draw.c, the draw ops): a line loop (drawn as a strip with the
// first vertex repeated), a draw with byte indices (widened to 16 bits for Vulkan) and DrawElementsIndirect (the
// arguments are read by the GPU from the game's buffer, again at the replay). The other draws the replay takes need no
// source of this kind: FSRM_DRAW_ORDINARY, taken by their blend kind alone.
typedef enum { FSRM_DRAW_LINE_LOOP, FSRM_DRAW_BYTE_INDEX, FSRM_DRAW_INDIRECT, FSRM_DRAW_TYPES } FsrMaskDraw;
#define FSRM_DRAW_ORDINARY (-1)

// The blend kinds of the additive light replay (vk_exec_draw.c light_blend_class): plain additive (source factor ONE,
// destination ONE: the draw adds its colour as it is) and the alpha-scaled kind (SRC_ALPHA over ONE, which the alpha
// replay also knows as FSRM_ALPHA_ADD; here the replay keeps the light the draw adds, not its alpha).
typedef enum { FSRM_ADD_PLAIN, FSRM_ADD_ALPHA, FSRM_ADD_KINDS } FsrMaskAdditive;

// The sources of the additive light replay (the `what` of an FSRM_ADDITIVE_LIGHT row). The first two take every draw of
// a blend kind. The others take a draw of either kind only when its fragment shader's hash (fsrmask_spirv_hash, the
// `fs` value of TOTK_DUMP_LOG) is on the list the row's select_key names, so that one emitter kind can be tested alone.
typedef enum {
    FSRM_LIGHT_PLAIN, FSRM_LIGHT_ALPHA,
    FSRM_LIGHT_SPARKS, FSRM_LIGHT_ELECTRIC, FSRM_LIGHT_MAGIC, FSRM_LIGHT_OTHER,
    FSRM_LIGHT_SOURCES
} FsrMaskLight;
#define FSRM_LIGHT_LISTS (FSRM_LIGHT_SOURCES - FSRM_LIGHT_SPARKS)   // the sources that take a shader list

// Bits of a destination set (alpha replay: which mask images a draw is recorded into; plan: which masks are written).
#define FSRM_DEST_REACTIVE 1u
#define FSRM_DEST_TC 2u

typedef struct {
    const char *key;           // the on/off setting, with its TOTK_ prefix
    FsrMaskTarget target;
    FsrMaskMethod method;
    int what;                  // FsrMaskClass, FsrMaskAlpha or FsrMaskDraw, by method
    UiTextId label, desc;      // the menu row
    const char *level_key;     // the setting for the strength in percent (a second row under it), NULL: none
    UiTextId level_label, level_desc;
    const char *select_key;    // FSRM_ADDITIVE_LIGHT list sources: the setting that holds the fragment shader hashes
                               // (hex, separated by commas or spaces), NULL: the source takes draws by blend kind
} FsrMaskSource;

// A setting of a method as a whole, shown as a numeric row under the sources of that method and mask (a source's own
// strength is level_key). Not a source: it switches nothing on, it shapes what the method's sources write.
typedef struct {
    const char *key;           // percent setting, with its TOTK_ prefix
    FsrMaskTarget target;
    FsrMaskMethod method;
    UiTextId label, desc;
    int min, max, step;        // the menu slider
} FsrMaskParam;

int fsrmask_param_count(void);
const FsrMaskParam *fsrmask_param(int i);     // NULL past the last

// A diagnostic switch of the same menu section: not a source (it marks no pixels of a mask), a test aid of one method.
typedef struct {
    const char *key;           // the on/off setting, with its TOTK_ prefix
    UiTextId label, desc;
} FsrMaskDiag;

// The sources of all methods, each target's together (the table of fsr_mask.c first, then the tables of the methods that
// live in their own files, in the order of the providers there). NULL past the last.
int fsrmask_source_count(void);
const FsrMaskSource *fsrmask_source(int i);   // NULL past the last
int fsrmask_diag_count(void);
const FsrMaskDiag *fsrmask_diag(int i);   // NULL past the last

// The most a source may give a mask (0.9 for Reactive, 1 for T&C), for the methods that scale their own coverage.
float fsrmask_level_cap(FsrMaskTarget t);
// The band of the G-buffer's green channel (0..255, inclusive) a class has, for the methods that read the classes
// themselves (fsr_mask_resid.c). 0 for a class out of range.
int fsrmask_class_band(FsrMaskClass c, int *lo, int *hi);
// 1 when TOTK_FSR_ALPHA=0 turns every alpha replay source off (and so the draw groups, which are alpha replay too).
int fsrmask_alpha_off(void);

// What one frame's mask pass does. Filled by fsrmask_plan from the settings, for the upscaler in use and for the masks
// its context takes.
typedef struct {
    struct {
        int lo, hi;            // the class's band of the G-buffer's green channel, 0..255, inclusive
        float reactive, tc;    // the value a pixel of the class gives each mask; 0: the class feeds nothing
    } cls[FSRM_CLASSES];
    float footprint;           // the value the previous frame's character footprint gives the Reactive mask; 0: no footprint
    float alpha_cap[FSRM_TARGETS];   // the most the alpha replay puts into each mask
    unsigned alpha_dests;      // union of the destinations the alpha replay's blend kinds feed (FSRM_DEST_*)
    unsigned classes_dests;    // destinations some class feeds: with a class source on, the pass needs the G-buffer
    unsigned light_dests;      // destinations the additive light replay feeds (FSRM_DEST_REACTIVE only, for now)
    unsigned sem_dests;        // destinations the semantic replay (fsr_mask_sem.c) feeds; its pass runs after this one
    float light_level;         // the most the light replay puts into the Reactive mask
    float light_floor;         // the tone-mapped light (0..1) below which it gives nothing
} FsrMaskPlan;

// The plan. fsr 0: DLSS, whose one bias mask takes the characters at char_level (the three character classes, no
// footprint of their own setting) and nothing else; the sources and their settings are FSR's. char_level: the Character
// trails strength, 0..1 (vk_dlaa.c char_bias). take_reactive, take_tc: whether the FSR context takes that input
// (vk_ffx_uses_reactive, vk_ffx_uses_transparency); a mask it does not take gets no source. One thread only (the one
// that records the DLAA frame).
void fsrmask_plan(FsrMaskPlan *p, int fsr, float char_level, int take_reactive, int take_tc);

// The destinations an alpha replay draw of this blend kind is recorded into, from the settings (FSRM_DEST_* bits, 0:
// the draw is not recorded). Any thread: the replay asks this per blend draw, so it reads a cache that follows
// cfg_version. Does not know which masks the FSR context takes (vk_dlaa.c vk_dlaa_alpha_dests masks that).
unsigned fsrmask_alpha_dests(int blend_class);

// The destinations the type sources of one draw type (FsrMaskDraw) name, from the settings (FSRM_DEST_* bits). The replay
// intersects it with fsrmask_alpha_dests of the draw's blend kind: a draw of this type is recorded into the masks both
// name. Same cache and thread rules as fsrmask_alpha_dests; 0 for a type out of range.
unsigned fsrmask_draw_dests(int draw_type);

// The additive light replay's choice of draws. dests: the destinations (FSRM_DEST_* bits) of the light replay a draw goes
// into, from the settings: the sources that take every draw of its blend kind (kind, FsrMaskAdditive), and the list
// sources that hold fs_hash (the fragment shader's fsrmask_spirv_hash; 0: unknown, no list takes it). Any thread. It does
// not know which masks the FSR context takes (vk_dlaa.c vk_dlaa_light_dests masks that).
unsigned fsrmask_light_dests(int kind, uint64_t fs_hash);
// The destinations any light source is on for (the cheap gate before a draw's shader is hashed), same rules.
unsigned fsrmask_light_any(void);
// TOTK_FSR_ADD_LOG: 1 logs the fragment shaders of the additive draws the game makes, to find the ones to put on a list.
int fsrmask_light_log(void);
// FNV-1a over the SPIR-V bytes: the hash TOTK_DUMP_LOG prints as `fs` and the lists hold.
uint64_t fsrmask_spirv_hash(const uint32_t *words, uint64_t count);
// Hex hashes in a setting's text, separated by anything that is not a hex digit ("0x" prefixes allowed), at most max, a
// zero hash skipped; the lists of the additive light sources and of the data-flow filters are read with it. Returns how
// many were read.
int fsrmask_parse_hashes(const char *text, uint64_t *out, int max);

// For the menu's rows (implemented in vk_dlaa.c): 1 when an FSR context exists, and then whether it takes the Reactive and
// the T&C input. 0, outputs untouched, before the first context.
int vk_dlaa_fsr_inputs(int *reactive, int *tc);

#ifdef __cplusplus
}
#endif
