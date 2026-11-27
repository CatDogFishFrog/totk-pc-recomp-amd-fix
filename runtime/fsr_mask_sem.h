// Method 8 of the FSR mask sources: a semantic mask from a separate replay of chosen draws (fsr_mask_sem.c,
// shaders/dlaa_sem.comp, the replay itself is `sem_draw` in vk_exec_draw.c).
//
// The game's own draws are repeated with their shaders, descriptors, jittered viewport and the scene's depth test, without
// depth writes, into images that belong to this method alone: binary coverage of what the draw covers. Which draws are
// repeated is not decided by what they read or how they blend (that is methods 2 to 7) but by a list of shader hashes the
// player keeps for each named group, so a draw is taken whether it is opaque, alpha-tested or blended. The hashes are the
// ones `TOTK_DUMP` writes in passes.txt (`vs <hash> fs <hash>`); the groups are names for the lists, not something the
// game states.
//
//   Group            Meant for                                     List setting
//   FSRS_WATER       water surfaces (river, lake, sea)             TOTK_FSR_SEM_WATER_SHADERS
//   FSRS_SCREEN      animated screens and holograms                TOTK_FSR_SEM_SCREEN_SHADERS
//   FSRS_PANEL       magic panels, runes, animated panels          TOTK_FSR_SEM_PANEL_SHADERS
//   FSRS_GLASS       glass, crystal, ice, shields, barriers        TOTK_FSR_SEM_GLASS_SHADERS
//   FSRS_REFLECT     a shader found to draw reflections            TOTK_FSR_SEM_REFLECT_SHADERS
//
// Each group has two sources, one per mask (Reactive, T&C), each with a switch and a strength of its own, so every group
// can be tested alone and for each mask separately; the enabled ones combine with the sources of every other method by
// the larger value. A group's draws are recorded once and drawn into the image of each mask whose source is on. The
// images are R8, cleared to 1 once a frame, with a blend that writes 0 where a draw covers a pixel (the alpha replay's
// convention, vk_exec_draw.c); there is one image per mask with a layer for each group, and a third image for the
// diagnostic view. After the mask pass (vk_dlaa.c mv_pass) `fsrsem_run` merges 1 - coverage times the strength into the
// mask images by the larger value. The sky is not left out: the draws a list names are what the player asked for.
//
// The diagnostic view (`TOTK_FSR_SEM_VIEW`) records the draws of every group that has a list, whatever its sources are
// set to, into the third image and draws their binary union in the T&C tile of the Debug view's inputs; nothing from it
// reaches FSR. It is the draw-only view that a list is checked with before a source is turned on. The journal
// (`TOTK_FSR_SEM_LOG`) logs the signature of every ordinary draw into the scene's targets once, with the state of its
// first draw, the groups that list it and the verdict of the replay: the way to find a hash that is not in the blended
// draw journals (opaque and alpha-tested draws are not in them).
//
// Not established: that a hash pair identifies a material (a hash can join different materials or split into variants),
// that a draw's coverage equals the visible area of its surface (instancing, stencil, later overdraw), and what strength
// is right for any group: the defaults are starting values nobody measured.
#pragma once
#include <stdint.h>

#include "fsr_mask.h"
#include "gfx.h"
#include "vk.h"

#ifdef __cplusplus
extern "C" {
#endif

int fsrsem_source_count(void);
const FsrMaskSource *fsrsem_source(int i);
int fsrsem_diag_count(void);
const FsrMaskDiag *fsrsem_diag(int i);

typedef enum { FSRS_WATER, FSRS_SCREEN, FSRS_PANEL, FSRS_GLASS, FSRS_REFLECT, FSRS_GROUPS } FsrSemGroup;

// The images a draw can be recorded into, as a bit set (the `sem` field of a listed draw in vk_exec_draw.c): the Reactive
// image's layer of a group, the T&C image's layer of a group, and the diagnostic view image.
#define FSRSEM_BIT_R(g) (1u << (g))
#define FSRSEM_BIT_TC(g) (1u << (FSRS_GROUPS + (g)))
#define FSRSEM_BIT_VIEW (1u << (2 * FSRS_GROUPS))
#define FSRSEM_BITS_ALL ((1u << (2 * FSRS_GROUPS + 1)) - 1)

// The masks (FSRM_DEST_* bits) some source feeds, for the masks the FSR context takes: the frame's plan. Any thread.
unsigned fsrsem_plan_dests(int take_reactive, int take_tc);
// The cheap gate before anything of a draw is looked at: 1 when some group has a list and a source (for a mask in takes,
// FSRM_DEST_* bits), the diagnostic view or the journal is on. Any thread.
int fsrsem_active(unsigned takes);
// The images (FSRSEM_BIT_* bits) a draw with these shaders is recorded into: for each group whose list names the draw, the
// layer of every mask whose source is on (and in takes) and, with the view on, the view image. 0: not taken. *groups (may
// be NULL) gets the bit set (1 << group) of the lists that name the draw, also when no source takes it. Any thread.
unsigned fsrsem_dests(const GfxShader *vs, const GfxShader *fs, unsigned takes, unsigned *groups);

// What the replay decided for a draw into the scene's targets (the journal's causes, the counters of vk_exec_draw.c).
typedef enum {
    FSRS_V_RECORDED,    // recorded into at least one image
    FSRS_V_UNLISTED,    // no group's list names it
    FSRS_V_NO_SOURCE,   // a list names it, but no source is on for a mask the context takes, and the view is off
    FSRS_V_NO_TEST,     // no depth test (a full-screen composite would mark the whole picture)
    FSRS_V_FEEDBACK,    // reads an attachment of its own pass in the feedback layout
    FSRS_V_TYPE,        // a line loop, byte-index or indirect draw: this replay takes ordinary draws only
    FSRS_V_STORAGE,     // storage resources
    FSRS_V_BUILDING,    // pipeline not built yet
    FSRS_V_OTHER,       // none of the above (no state, multisampled, no fragment stage, other depth format)
    FSRS_V_VERDICTS
} FsrSemVerdict;

typedef struct {
    int blend;                        // target 0 has blending on
    int src_rgb, dst_rgb, eq_rgb;     // NVN blend functions and equation of target 0
    int depth_test, depth_write;
    int color_fmt;                    // NVN format of target 0
    int draw_type;                    // FSRM_DRAW_*, FSRM_DRAW_ORDINARY for the rest
} FsrSemDraw;

int fsrsem_journal_on(void);
// One draw into the scene's targets and its verdict. groups: the lists that name it (fsrsem_dests); bits: the images it
// was recorded into. vs_hash, fs_hash: the shaders' hashes as the dump prints them. frame: the present counter.
void fsrsem_note(uint64_t vs_hash, uint64_t fs_hash, unsigned groups, const FsrSemDraw *d, FsrSemVerdict v, unsigned bits,
                 uint64_t frame);

// ---- the frame (the thread that records the DLAA frame)
// The 2D views of the image layers the replay draws into; NULL where this frame has no use for that image.
typedef struct {
    VkImageView layer[FSRM_TARGETS][FSRS_GROUPS];   // [FSRM_REACTIVE or FSRM_TC][group]
    VkImageView view;                               // the diagnostic view image
} FsrSemTargets;

// Before the frame's draws are executed (vk_dlaa.c mv_pass): reads the settings, takes the images of the render size,
// clears those some source or the view uses to 1 and fills *t. take_reactive, take_tc: the FSR context takes that input.
// Returns 0 when there is nothing to execute (*t is empty), else 1.
int fsrsem_prepare(VkCommandBuffer cb, uint32_t w, uint32_t h, int take_reactive, int take_tc, FsrSemTargets *t);
// After vk_semobj_execute: the FSRSEM_BIT_* bits of the images that got draws.
void fsrsem_executed(unsigned used);

typedef struct {
    VkCommandBuffer cb;
    uint32_t w, h;
    VkImageView mask_view, tc_view;   // the Reactive and T&C images (R8, storage)
    unsigned masks_in;                // FSRM_DEST_* bits the mask pass wrote this frame: those images hold its values
} FsrSemFrame;

// After the mask pass and before the residual pass (fsr_mask_resid.c): merges the coverage the replay recorded, times the
// strength of each source, into the mask images by the larger value, and draws the diagnostic map. Returns the FSRM_DEST_*
// bits of the mask images it wrote (those it wrote are supplied to FSR even where no other source wrote them), 0 when
// nothing was recorded this frame. *map gets the view of the binary union of the listed groups while the diagnostic view
// is on, else NULL.
unsigned fsrsem_run(const FsrSemFrame *f, VkImageView *map);

#ifdef __cplusplus
}
#endif
