// DLAA (vk_dlaa.c): NVIDIA DLSS at the scene's own size, behind TOTK_DLAA (totk.ini dlaa = 1).
#pragma once
#include "vk.h"
#include "fsr_mask_sem.h"

// The narrowest scene the DLSS pass and the motion passes recognise by its D32F depth: Ultra Performance at a 1080p
// output renders 640 wide, smaller windows less.
#define DLAA_SCENE_MIN_W 320u

int vk_dlaa_wanted(void);   // the setting is on (the device may still lack DLSS)
// vk_device.c: NGX's instance and device extensions join the lists (room for max names); vk_dlaa_init after the
// device exists brings NGX up and checks that DLSS is available.
void vk_dlaa_instance_exts(const char **ext, uint32_t *n, uint32_t max);
void vk_dlaa_device_exts(const VkExtensionProperties *have, uint32_t nhave, const char **ext, uint32_t *n, uint32_t max);
void vk_dlaa_init(void);
// 1 when dlaa is on and NGX came up with DLSS (after vk_dlaa_init): a DLSS mode's smaller scene is scaled up by DLSS.
int vk_dlaa_available(void);
const char *vk_dlaa_name(void);   // "FSR 4.1.2" or "DLSS" once DLAA ran, NULL otherwise (the performance overlay)
// 1 while AMD FSR is the upscaler at work: dlaa is on, dlaa_backend = fsr or fsr3 and FSR came up (after vk_dlaa_init).
// The game's dynamic resolution (resolution.c res_dynres_live) and its FXAA (vk_dlaa_skip_draw) are off then.
int vk_dlaa_fsr_on(void);
// vk_exec.c vk_exec_pass_begin, once the pass's targets are resolved and before its barrier: arms the frame on the
// scene's light target or, at the first quarter-width pass after it, runs DLAA on that target. Each present ends the
// frame (vk_dlaa_frame).
typedef struct VkExec VkExec;
typedef struct VkExecJob VkExecJob;
void vk_dlaa_pass(VkExec *ex);
// The same decision for a chunked replay's scan, in replay order: 1 with the record due before this pass (j), which
// vk_dlaa_exec makes on the chunk that holds the op (vk_exec.c run_job).
int vk_dlaa_plan(const VkExec *ex, VkExecJob *j);
void vk_dlaa_exec(VkExec *ex, const VkExecJob *j);
void vk_dlaa_frame(void);
// vk_exec_draw.c, each draw before its fixed state is recorded: notes the scene camera block (vk_dlaa_draw), and moves
// the viewport of the scene's draws by the frame's jitter (vk_dlaa_viewport, when the viewport is recorded).
void vk_dlaa_draw(VkExec *ex);
void vk_dlaa_scan_draw(const VkExec *ex);   // a chunked replay's scan, at each draw: the camera note of vk_dlaa_draw
void vk_dlaa_viewport(VkExec *ex, VkViewport *v);
// vk_mvsurvey.c (TOTK_MV_SURVEY): notes the uniform blocks of each scene draw, beside vk_dlaa_draw; each present
// compares them with the previous frames' and logs a summary now and then.
void vk_mvsurvey_draw(VkExec *ex);
void vk_mvsurvey_frame(void);
void vk_mvprev_draw(VkExec *ex);   // vk_mvprev.c: notes the scene draw's object and bone blocks
// Per-object motion (vk_exec_draw.c): the moving scene draws are listed again during the replay with
// their vertex shader's last-frame variant; vk_dlaa.c mv_pass records them over the camera motion into ex->cb (and
// leaves every binding of the replay to be set again; draws whose camera block is not cam are left out).
// vk_dlaa_prev_camera: last frame's camera block and this frame's jitter, 0 when there is no history.
int vk_mvobj_execute(VkExec *ex, uint64_t cam, VkImageView mv, VkImageView depth, VkFormat depth_fmt, uint32_t w,
                     uint32_t h);
int vk_dlaa_prev_camera(VkDescriptorBufferInfo *out, float jitter[2]);
// Mask images from alpha (FSR, vk_exec_draw.c): the alpha-blended draws into the armed light target are listed again
// during the replay (vk_dlaa_reactive_alpha says whether any draw may be taken, vk_dlaa_alpha_dests which masks a draw of
// a blend kind (FSRM_ALPHA_*) goes into: FSRM_DEST_* bits, from the settings of fsr_mask.h) and mv_pass records them with
// vk_alphaobj_execute into R8 images cleared to 1, one per mask (target[FSRM_REACTIVE], target[FSRM_TC]; NULL: that mask
// takes none), which dlaa_mv.comp turns into mask values. Returns the FSRM_DEST_* bits of the images that got draws.
int vk_dlaa_reactive_alpha(const VkExec *ex);
unsigned vk_dlaa_alpha_dests(int blend_class);
// The masks the type sources of a draw type (FSRM_DRAW_*) name, for the masks the FSR context takes. A draw of that type
// goes into vk_dlaa_alpha_dests(its blend kind) & vk_dlaa_draw_dests(its type).
unsigned vk_dlaa_draw_dests(int draw_type);
// The masks the draw-group allowlists (fsr_mask_group.c) send a draw with these shaders to, for the masks the FSR context
// takes; added to vk_dlaa_alpha_dests of the draw's blend kind.
struct GfxShader;
unsigned vk_dlaa_group_dests(const struct GfxShader *vs, const struct GfxShader *fs);
// Data flow (method 7, fsr_mask_flow.h). vk_dlaa_flow_scene: 1 for a draw into the armed scene targets, 2 for a draw into
// another colour target of a scene format while the scene is open, 0 otherwise (always 0 with chunks on); *sc names the
// scene's light target and depth and the frame. vk_dlaa_flow_dests: the masks a draw of these classes goes into.
// vk_dlaa_flow_copy: vk_exec_xfer.c's texture copies tell the tracker which images now hold the scene.
struct FsrFlowScene;
int vk_dlaa_flow_scene(const VkExec *ex, struct FsrFlowScene *sc);
unsigned vk_dlaa_flow_dests(unsigned classes, uint64_t fs_hash);
void vk_dlaa_flow_copy(const VkExec *ex, VkImage src, VkImage dst);
// The semantic replay (method 8, fsr_mask_sem.h): vk_dlaa_sem_scene is 1 for a draw into the armed scene targets while some
// group's source, the coverage view or the journal is on (the cheap gate; *takes gets the masks the FSR context takes, FSRM_DEST_*
// bits); vk_dlaa_sem_dests says which coverage images (FSRSEM_BIT_*) a draw with these shaders is recorded into, *groups the
// groups whose lists name it. mv_pass records the draws with vk_semobj_execute into the images fsrsem_prepare cleared.
int vk_dlaa_sem_scene(const VkExec *ex, unsigned *takes);
unsigned vk_dlaa_sem_dests(const struct GfxShader *vs, const struct GfxShader *fs, unsigned *groups);
unsigned vk_semobj_execute(VkExec *ex, const FsrSemTargets *t, VkImageView depth, VkFormat depth_fmt, uint32_t w, uint32_t h);
unsigned vk_alphaobj_execute(VkExec *ex, const VkImageView target[2], VkImageView depth, VkFormat depth_fmt, uint32_t w,
                             uint32_t h);
// The additive light replay (method 4, fsr_mask.h FSRM_ADDITIVE_LIGHT): the additive draws are listed again during the
// replay like the alpha ones, vk_dlaa_light_dests says which masks a draw of a blend kind (FSRM_ADD_*) and fragment shader
// hash goes into (FSRM_DEST_* bits), and mv_pass records them with vk_lightobj_execute into one RGBA16F image cleared to
// 0, which dlaa_mv.comp turns into Reactive values. Returns FSRM_DEST_REACTIVE when the image got draws, else 0.
unsigned vk_dlaa_light_dests(int kind, uint64_t fs_hash);
unsigned vk_lightobj_execute(VkExec *ex, VkImageView target, VkImageView depth, VkFormat depth_fmt, uint32_t w, uint32_t h);
// nvn_api_core.c ov_memcpy, after a 64-byte copy on the game's thread: the camera jitter of 1.4.3 (vk_dlaa.c).
void vk_dlaa_camera_copied(uint64_t lr, uint64_t dst, uint64_t off);
void vk_dlaa_game_present(void);   // vk_backend.c, each of the game's presents, on its thread
// vk_mvcheck.c (TOTK_MV_CHECK, test): mv_pass hands it the motion image after the camera pass and, after the object
// pass, the motion image again and the scene light target it ran on; it measures how well the vectors fit the picture.
void vk_mvcheck_camera(VkCommandBuffer cb, VkImage mv, uint32_t w, uint32_t h, float jx, float jy);
void vk_mvcheck_final(VkCommandBuffer cb, uint64_t fence, VkImage mv, VkImage cimg, VkFormat cfmt, uint32_t level,
                      uint32_t layer, uint32_t w, uint32_t h, float jx, float jy);
const char *vk_mvobj_frame_masks(void);   // vk_exec_draw.c: the last motion list, per position and changed banks
void vk_mvcheck_output(VkCommandBuffer cb, VkImage out, uint32_t ow, uint32_t oh);   // after DLSS on a check frame
// vk_exec_draw.c, once a draw's fragment shader is known: 1 skips the draw (the game's FXAA while TOTK_FXAA is 0, its
// scaling draw when DLSS wrote the scaled picture).
int vk_dlaa_skip_draw(VkExec *ex, const GfxShader *fs);
