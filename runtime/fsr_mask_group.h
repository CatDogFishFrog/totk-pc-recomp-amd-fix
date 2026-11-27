// Method 5 of the FSR mask sources: identification of draw groups and a controlled allowlist (fsr_mask_group.c).
//
// A group is every draw whose vertex and fragment shaders have given SPIR-V hashes. The hash is the one `TOTK_DUMP`
// prints in passes.txt (`vs <hash> fs <hash>`, FNV-1a 64 over the SPIR-V bytes), so a signature found in a dump goes
// into the allowlist as it is. There is one allowlist per mask (`TOTK_FSR_DRAW_ALLOW_R`, `TOTK_FSR_DRAW_ALLOW_TC`) and
// one source per mask (`TOTK_FSR_MASK_R_DRAW_GROUP`, `TOTK_FSR_MASK_TC_DRAW_GROUP`), so each can be switched alone.
// The draws of a group go through the alpha replay (vk_exec_draw.c alpha_draw) into the mask their list names; they
// still have to qualify there (an alpha blend kind, depth test, no feedback or storage), so the group adds to the mask
// beside the blanket alpha sources and does not widen what the replay can repeat.
//
// The journal (`TOTK_FSR_DRAW_LOG`) logs, for every distinct signature of the blended draws into the light target, the
// state of its first draw and the verdict of the replay, and every JOURNAL_PERIOD frames the counts that changed. It is
// how a signature is found and how the reason a draw was left out is read.
#pragma once
#include <stdint.h>

#include "fsr_mask.h"
#include "gfx.h"

#ifdef __cplusplus
extern "C" {
#endif

int fsrgroup_source_count(void);
const FsrMaskSource *fsrgroup_source(int i);
int fsrgroup_diag_count(void);
const FsrMaskDiag *fsrgroup_diag(int i);

// The SPIR-V hash of a shader as the dump writes it (0 for NULL). Any thread; computed once per shader.
uint64_t fsrgroup_shader_hash(const GfxShader *s);

// An allowlist of shader signatures, as the draw groups of this file and the semantic groups of fsr_mask_sem.c (method 8)
// keep them. An entry is `fs`, `vs:fs`, `*:fs` or `vs:*` (hex hashes, `0x` optional); `*:*` would take every draw and is
// refused.
#define FSRG_LIST_MAX 64
typedef struct { uint64_t vs, fs; int any_vs, any_fs; } FsrAllowEntry;
typedef struct { FsrAllowEntry e[FSRG_LIST_MAX]; int n; } FsrAllowList;
// Parses text (entries separated by commas, semicolons or blanks) into *l. An entry that is not a hash is logged, with who
// (the log prefix, e.g. "fsr group") and key (the setting that holds the list), and left out; entries past FSRG_LIST_MAX
// are ignored. Returns how many entries were kept (also l->n).
int fsrgroup_list_parse(FsrAllowList *l, const char *who, const char *key, const char *text);
// 1 when an entry of *l names a draw with these vertex and fragment shader hashes.
int fsrgroup_list_match(const FsrAllowList *l, uint64_t vs, uint64_t fs);

// The masks (FSRM_DEST_* bits) the allowlists send a draw with these shaders to; 0 for none, and always 0 with
// TOTK_FSR_ALPHA=0. Any thread.
unsigned fsrgroup_dests(const GfxShader *vs, const GfxShader *fs);
// The masks some group source feeds (an enabled switch and a non-empty list), for the frame's plan. Any thread.
unsigned fsrgroup_plan_dests(int take_reactive, int take_tc);

// What the replay decided for a draw (the causes of vk_exec_draw.c's counters).
typedef enum {
    FSRG_LISTED,        // recorded into at least one mask
    FSRG_NO_TEST,       // no depth test
    FSRG_WRITES_DEPTH,  // writes depth
    FSRG_FEEDBACK,      // reads an attachment of its pass
    FSRG_NO_FACTOR,     // a blend without an alpha factor
    FSRG_KIND_OFF,      // qualifies, but no enabled source takes its blend kind and type
    FSRG_STORAGE,       // storage resources
    FSRG_BUILDING,      // pipeline not built yet
    FSRG_OTHER,         // none of the above (no state, multisampled, no fragment stage, other depth format)
    FSRG_VERDICTS
} FsrGroupVerdict;

typedef struct {
    int blend_class;                 // FSRM_ALPHA_* or -1
    int src_rgb, dst_rgb, eq_rgb;    // NVN blend functions and equation of target 0
    int depth_test, depth_write;
    int color_fmt;                   // NVN format of target 0
    int draw_type;                   // FSRM_DRAW_*, FSRM_DRAW_ORDINARY for the rest
} FsrGroupDraw;

int fsrgroup_journal_on(void);
// One blended draw and its verdict; `dests` are the masks it was recorded into. frame: the present counter.
void fsrgroup_note(const GfxShader *vs, const GfxShader *fs, const FsrGroupDraw *d, FsrGroupVerdict v, unsigned dests,
                   uint64_t frame);

#ifdef __cplusplus
}
#endif
