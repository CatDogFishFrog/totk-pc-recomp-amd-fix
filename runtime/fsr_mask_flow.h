// Method 7 of the FSR mask sources: draws that read the scene as it has been drawn so far, found by data flow
// (fsr_mask_flow.c).
//
// A reflection, a refraction or a composite shader draws into the scene's light target using what is already in the
// scene: a copy of the light target, a copy of the scene depth, or a colour target another pass drew this frame. The
// tracker follows that identity of images through the frame, from where the scene is written to where a later draw
// samples it, and sorts each draw into the scene targets by what it reads:
//
//   FSRF_REFRACT  samples an image that holds the scene's colour (a copy or a blit of the light target, or a target a draw
//                 filled from one) and no image that holds its depth: refraction, heat haze, glass and water that bend
//                 the picture behind them.
//   FSRF_SSR      samples such a colour image and an image that holds the scene depth: a screen-space reflection (the ray
//                 march reads the depth, the hit reads the colour).
//   FSRF_TARGET   samples a colour target another pass drew this frame that holds neither of those: a planar reflection,
//                 a probe, any other composite of an offscreen picture.
//
// The three are separate sources of each mask (Reactive, T&C), each with a switch of its own. A source takes the
// geometry of its draws: the draw is recorded a second time with the game's shaders into the alpha replay's R8 image of
// the mask (vk_exec_draw.c flow_draw), with a blend that writes zero wherever the draw covers a pixel and the scene's
// depth test, so the mask holds the pixels the draw covers and not the whole pass. Reading the scene is not proof that a
// draw is a reflection: the classes are hypotheses to check with the journal (`TOTK_FSR_FLOW_LOG`) and the Debug view of
// the mask inputs, and an optional list of fragment shader hashes per mask (`TOTK_FSR_FLOW_ONLY_R`,
// `TOTK_FSR_FLOW_ONLY_TC`) restricts a source to draws that were confirmed one by one.
//
// The tracker works on the sequential replay only: a chunked replay (TOTK_REPLAY_WORKERS) records the ops of a frame
// on several threads in no fixed order, so the order a copy and the draw that samples it come in cannot be known there.
// With chunks on, the sources do nothing and the log says so.
#pragma once
#include <stdint.h>

#include "fsr_mask.h"

#ifdef __cplusplus
extern "C" {
#endif

int fsrflow_source_count(void);
const FsrMaskSource *fsrflow_source(int i);
int fsrflow_diag_count(void);
const FsrMaskDiag *fsrflow_diag(int i);

// What a draw into the scene targets reads (the `what` of an FSRM_DATA_FLOW row).
typedef enum { FSRF_REFRACT, FSRF_SSR, FSRF_TARGET, FSRF_CLASSES } FsrFlowClass;
#define FSRF_BIT(c) (1u << (c))

// An image by identity (the VkImage handle's bits): the tracker never touches the image.
typedef uint64_t FsrFlowImage;

// The scene of this frame: the armed light target and its depth (0: not armed yet), and the game's frame counter.
typedef struct FsrFlowScene {
    FsrFlowImage light, depth;
    uint64_t frame;
} FsrFlowScene;

// 1 when some data-flow source is on or the journal is, and TOTK_FSR_ALPHA is not 0 (the sources share the alpha replay);
// the cheap gate before anything of a draw is looked at. Any thread.
int fsrflow_active(void);
// The masks (FSRM_DEST_* bits) some source feeds, for the masks the FSR context takes: the frame's plan. Any thread.
unsigned fsrflow_plan_dests(int take_reactive, int take_tc);
// The masks a draw of these classes (FSRF_BIT bits) goes into: the sources on for its classes, each restricted by its
// mask's shader list when that is not empty (fs_hash: the fragment shader's hash as the dump prints it, 0 unknown, which
// no list takes). Any thread.
unsigned fsrflow_dests(unsigned classes, uint64_t fs_hash);

// ---- the tracker (the sequential replay's thread)
// The scene targets named by sc; a frame (sc->frame) or a light target or depth that differs from the last call's starts
// the sets of that frame again.
// A copy or a blit from src into dst: dst holds the scene's colour (depth) now when src does, and src is the light target
// (the scene depth) or holds it.
void fsrflow_note_copy(const FsrFlowScene *sc, FsrFlowImage src, FsrFlowImage dst);
// A draw into a colour target other than the scene's, while the scene is open: the target was drawn this frame, and when
// the draw samples an image that holds the scene's colour (depth) it holds it as well. n may be 0 (nothing to look at).
void fsrflow_note_draw(const FsrFlowScene *sc, FsrFlowImage target, const FsrFlowImage *sampled, int n);
// 1 when the frame has an image that holds the scene's colour or depth: the cheap test before the sampled images of a
// draw into another target are looked up for fsrflow_note_draw.
int fsrflow_has_images(const FsrFlowScene *sc);
// The classes (FSRF_BIT bits) of a draw into the scene targets that samples these images; 0 for none.
unsigned fsrflow_classify(const FsrFlowScene *sc, const FsrFlowImage *sampled, int n);

// ---- the journal (`TOTK_FSR_FLOW_LOG`)
typedef enum {
    FSRF_V_RECORDED,    // recorded into at least one mask
    FSRF_V_NO_SOURCE,   // a class that no enabled source takes, or a draw the mask's shader list leaves out
    FSRF_V_NO_TEST,     // no depth test (a full-screen composite: it would mark the whole picture)
    FSRF_V_FEEDBACK,    // reads an attachment of its own pass in the feedback layout
    FSRF_V_STORAGE,     // storage resources
    FSRF_V_BUILDING,    // pipeline not built yet
    FSRF_V_TYPE,        // a line loop, byte-index or indirect draw: the data-flow replay takes ordinary draws only
    FSRF_V_OTHER,       // none of the above (no state, multisampled, no fragment stage, other depth format)
    FSRF_V_VERDICTS
} FsrFlowVerdict;

typedef struct {
    int depth_test, depth_write;
    int color_fmt;      // NVN format of target 0
    int blend;          // target 0 has blending on
} FsrFlowDraw;

int fsrflow_journal_on(void);
// One classified draw (classes != 0) and its verdict; `dests` are the masks it was recorded into. vs_hash, fs_hash: the
// shaders' hashes as the dump prints them.
void fsrflow_note(uint64_t vs_hash, uint64_t fs_hash, unsigned classes, const FsrFlowDraw *d, FsrFlowVerdict v, unsigned dests,
                  uint64_t frame);

#ifdef __cplusplus
}
#endif
