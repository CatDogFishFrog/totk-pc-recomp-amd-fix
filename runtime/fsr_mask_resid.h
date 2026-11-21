// Method 6 of the FSR mask sources: temporal residual after reprojection (fsr_mask_resid.c, shaders/dlaa_resid.comp).
//
// A compute pass compares this frame's light target with the previous one moved along the final motion vectors and
// writes a per-pixel residual: colour that changed although the surface was followed. The map is first a diagnostic:
// with `TOTK_FSR_RESID_VIEW` on it replaces the T&C tile of the Debug view's inputs and nothing reaches FSR. Only the
// sources below feed the T&C mask, each limited to an area: a G-buffer class band, or, as an explicit and dangerous
// experiment, the whole picture. No source feeds the Reactive mask.
#pragma once
#include "fsr_mask.h"
#include "vk.h"

#ifdef __cplusplus
extern "C" {
#endif

int fsrresid_source_count(void);
const FsrMaskSource *fsrresid_source(int i);
int fsrresid_diag_count(void);
const FsrMaskDiag *fsrresid_diag(int i);

typedef struct {
    VkCommandBuffer cb;
    uint32_t w, h;            // render size
    uint64_t frame;           // one more every DLAA frame: the history only chains over consecutive frames
    VkImageView color;        // the light target (sampled)
    VkImageView mv;           // the final motion vectors, after the object pass
    VkImageView ids;          // the G-buffer's target 0 at w x h (class in green), NULL: none this frame
    VkImage tc;               // the T&C image
    VkImageView tc_view;
    unsigned masks_in;        // FSRM_DEST_* bits the mask pass wrote this frame (FSRM_DEST_TC: tc holds its values)
    int take_tc;              // the FSR context takes the T&C input
    float jx, jy;             // this frame's jitter, pixels
    int reset;                // FSR starts a new history: nothing to compare with
} FsrResidFrame;

// Runs the pass when a residual source (with the context taking T&C) or the map view is on. Returns FSRM_DEST_TC when it
// wrote the T&C image (merged with what the mask pass put there), else 0. *map gets the view of the residual map while
// the map view is on, else NULL.
unsigned fsrresid_run(const FsrResidFrame *f, VkImageView *map);

#ifdef __cplusplus
}
#endif
