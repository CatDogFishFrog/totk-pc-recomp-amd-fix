// DLAA: NVIDIA DLSS at the scene's own size (TOTK_DLAA, totk.ini dlaa). NGX is loaded at run time from the driver's
// NGX core: on Windows _nvngx.dll, found through HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore; on Linux
// libnvidia-ngx.so.1, which the NVIDIA driver installs on the library path. NGX loads the DLSS model from the folder of
// the executable: nvngx_dlss.dll on Windows, libnvidia-ngx-dlss.so.<version> on Linux. No NVIDIA SDK code or header is
// compiled in: the few NGX types used are declared here from the SDK's documented ABI, the way the Metroid Dread
// recomp's dlss.c reaches the core (read for behaviour only).
//
// The core's parameter object is a C++ class whose virtual functions are called through its vtable: the Set overloads
// in slots 0-7 and the Get overloads in 8-15. MSVC (the Windows core) lays out each group of overloads in reverse
// declaration order, the Itanium C++ ABI (the Linux core, built with GCC) in declaration order. vtable_ok checks the
// layout with a set-then-get round trip before anything relies on it.
//
// Where DLAA runs in the frame, the jitter and the motion vectors: see the sections below.
//
// dlaa_backend = fsr or fsr3 (TOTK_DLAA_BACKEND, read at start) hands the same frame to AMD's FSR instead (vk_ffx.c):
// the arming, the jitter, the motion vectors, the masks and the copy of the result below are shared, and only the call
// that upscales differs (evaluate). NGX is then never loaded.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "cfg.h"
#include "host.h"
#include "platform/platform.h"
#include "vk.h"
#include "vk_dlaa.h"
#include "vk_exec.h"
#include "vk_ffx.h"
#include "vk_rec.h"
#include "dlaa_debug.h"   // TODO(debug-view)
#include "fsr_mask.h"
#include "fsr_mask_flow.h"
#include "fsr_mask_group.h"
#include "fsr_mask_resid.h"
#include "fsr_mask_sem.h"
#include "dlaa_mv_spv.h"
#include "dlaa_view_spv.h"   // TODO(debug-view): made by tools/build_shaders.py from shaders/dlaa_view.comp

typedef int NgxResult;   // NVSDK_NGX_Result: 1 success, 0xBAD00000 | n failures
#define NGX_OK(r) (((unsigned)(r) & 0xFFF00000u) != 0xBAD00000u)
#define NGX_VERSION_API 0x15
#define NGX_FEATURE_SUPERSAMPLING 1
#define NGX_PERFQ_DLAA 5   // NVSDK_NGX_PerfQuality_Value: 0 performance, 1 balanced, 2 quality, 3 ultra performance
typedef struct NgxParam NgxParam;
typedef struct NgxHandle NgxHandle;
typedef struct { void *slot[17]; } NgxParamVtbl;
struct NgxParam { const NgxParamVtbl *vt; };
typedef struct {   // NVSDK_NGX_ImageViewInfo_VK
    VkImageView view;
    VkImage image;
    VkImageSubresourceRange range;
    VkFormat format;
    unsigned width, height;
} NgxImageView;
typedef struct {   // NVSDK_NGX_Resource_VK
    union { NgxImageView img; struct { VkBuffer buffer; unsigned bytes; } buf; } r;
    int type;      // 0 image view, 1 buffer
    _Bool rw;
} NgxResourceVK;

typedef NgxResult (*PFN_Init)(unsigned long long app, const wchar_t *path, VkInstance, VkPhysicalDevice, VkDevice,
                              PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, int version, const void *info);
typedef NgxResult (*PFN_ReqExt)(unsigned *ni, const char ***ie, unsigned *nd, const char ***de);
typedef NgxResult (*PFN_Params)(NgxParam **);
typedef NgxResult (*PFN_DestroyParams)(NgxParam *);
typedef NgxResult (*PFN_Create)(VkCommandBuffer, int feature, NgxParam *, NgxHandle **);
typedef NgxResult (*PFN_Evaluate)(VkCommandBuffer, const NgxHandle *, const NgxParam *, void *callback);
typedef NgxResult (*PFN_Release)(NgxHandle *);

static struct {
    void *core;   // the NGX core library (an HMODULE on Windows)
    PFN_Init init;
    PFN_ReqExt req_ext;
    PFN_Params caps, alloc_params;
    PFN_DestroyParams destroy_params;
    PFN_Create create;
    PFN_Evaluate evaluate;
    PFN_Release release;
    int tried, loaded, available;
    int wanted;   // -1 not read yet
} N = {.wanted = -1};

typedef void (*SetI)(NgxParam *, const char *, int);
typedef void (*SetU)(NgxParam *, const char *, unsigned);
typedef void (*SetF)(NgxParam *, const char *, float);
typedef void (*SetP)(NgxParam *, const char *, void *);
typedef NgxResult (*GetI)(const NgxParam *, const char *, int *);
typedef NgxResult (*GetU)(const NgxParam *, const char *, unsigned *);
typedef NgxResult (*GetF)(const NgxParam *, const char *, float *);
typedef NgxResult (*GetP)(const NgxParam *, const char *, void **);
// The SDK declares Set(u64), Set(float), Set(double), Set(u32), Set(int), Set(ID3D11Resource *), Set(ID3D12Resource *),
// Set(void *), then the Get overloads in the same order, then Reset.
#ifdef _WIN32
enum { S_P = 0, S_D12, S_D11, S_I, S_U32, S_D, S_F, S_U64, G_P, G_D12, G_D11, G_I, G_U32, G_D, G_F, G_U64 };
#else
enum { S_U64 = 0, S_F, S_D, S_U32, S_I, S_D11, S_D12, S_P, G_U64, G_F, G_D, G_U32, G_I, G_D11, G_D12, G_P };
#endif
static void p_seti(NgxParam *p, const char *n, int v) { ((SetI)p->vt->slot[S_I])(p, n, v); }
static void p_setu(NgxParam *p, const char *n, unsigned v) { ((SetU)p->vt->slot[S_U32])(p, n, v); }
static void p_setf(NgxParam *p, const char *n, float v) { ((SetF)p->vt->slot[S_F])(p, n, v); }
static void p_setp(NgxParam *p, const char *n, void *v) { ((SetP)p->vt->slot[S_P])(p, n, v); }
static int p_geti(const NgxParam *p, const char *n, int *v) { return NGX_OK(((GetI)p->vt->slot[G_I])(p, n, v)); }
static int p_getu(const NgxParam *p, const char *n, unsigned *v) { return NGX_OK(((GetU)p->vt->slot[G_U32])(p, n, v)); }
static int p_getf(const NgxParam *p, const char *n, float *v) { return NGX_OK(((GetF)p->vt->slot[G_F])(p, n, v)); }
static int p_getp(const NgxParam *p, const char *n, void **v) { return NGX_OK(((GetP)p->vt->slot[G_P])(p, n, v)); }

#ifdef _WIN32
#define DLSS_MODEL "nvngx_dlss.dll"
#else
#define DLSS_MODEL "libnvidia-ngx-dlss.so.<version>"
#endif

// NGX is brought up only when dlaa is on at start: its device extensions can only be asked for at device creation, and
// loading the driver's NGX core on every NVIDIA machine would cost start time and change the device with DLAA off. So
// dlaa applies after a restart; switched off, nothing else of DLAA runs.
int vk_dlaa_wanted(void) {
    static int wanted = -1;
    if (wanted < 0) wanted = cfg_bool("TOTK_DLAA");
    return wanted;
}

// FSR instead of DLSS (TOTK_DLAA_BACKEND=fsr, FSR 4, or fsr3, FSR 3.1: vk_ffx_init picks the version), fixed for the
// run like dlaa: the backend's extensions are chosen at device creation. AMD ships FSR's Vulkan libraries for Windows
// only, so on Linux the setting is ignored (the menu has no row for it) and DLAA stays with DLSS.
static int fsr_backend(void) {
    static int fsr = -1;
    if (fsr < 0) {
        fsr = !strncmp(cfg_value("TOTK_DLAA_BACKEND"), "fsr", 3);   // fsr or fsr3
#ifndef _WIN32
        if (fsr && vk_dlaa_wanted())
            rt_log("dlaa: dlaa_backend = fsr runs on Windows only (AMD's FSR SDK has no Linux libraries): using DLSS");
        fsr = 0;
#endif
    }
    return fsr;
}

static int ngx_wanted(void) { return vk_dlaa_wanted() && !fsr_backend(); }

static int core_load(void) {
    if (N.tried) return N.loaded;
    N.tried = 1;
    char path[PLAT_PATH_MAX];
    if (!plat_ngx_core_path(path, sizeof path)) {
        rt_log("dlaa: the driver has no NGX core (registry NGXCore missing): DLAA off");
        return 0;
    }
    N.core = plat_lib_open(path);
    if (!N.core) {
        char why[256];
        plat_lib_error(why, sizeof why);
        rt_log("dlaa: cannot load %s (%s; not an NVIDIA driver, or one without NGX): DLAA off", path, why);
        return 0;
    }
#define FN(f, name) N.f = plat_lib_sym(N.core, name)
    FN(init, "NVSDK_NGX_VULKAN_Init_Ext2");
    FN(req_ext, "NVSDK_NGX_VULKAN_RequiredExtensions");
    FN(caps, "NVSDK_NGX_VULKAN_GetCapabilityParameters");
    FN(alloc_params, "NVSDK_NGX_VULKAN_AllocateParameters");
    FN(destroy_params, "NVSDK_NGX_VULKAN_DestroyParameters");
    FN(create, "NVSDK_NGX_VULKAN_CreateFeature");
    FN(evaluate, "NVSDK_NGX_VULKAN_EvaluateFeature");
    FN(release, "NVSDK_NGX_VULKAN_ReleaseFeature");
#undef FN
    if (!N.init || !N.req_ext || !N.caps || !N.alloc_params || !N.create || !N.evaluate || !N.release) {
        rt_log("dlaa: the NGX core %s lacks Vulkan entry points: DLAA off", path);
        return 0;
    }
    N.loaded = 1;
    rt_log("dlaa: NGX core %s", path);
    return 1;
}

static int listed(const char *const *list, uint32_t n, const char *s) {
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(list[i], s)) return 1;
    return 0;
}

void vk_dlaa_instance_exts(const char **ext, uint32_t *n, uint32_t max) {
    unsigned ni = 0, nd = 0;
    const char **ie = NULL, **de = NULL;
    if (!ngx_wanted() || !core_load() || !NGX_OK(N.req_ext(&ni, &ie, &nd, &de))) return;
    for (unsigned i = 0; i < ni; i++)
        if (!listed(ext, *n, ie[i]) && *n < max) ext[(*n)++] = ie[i];
}

void vk_dlaa_device_exts(const VkExtensionProperties *have, uint32_t nhave, const char **ext, uint32_t *n,
                         uint32_t max) {
    unsigned ni = 0, nd = 0;
    const char **ie = NULL, **de = NULL;
    if (fsr_backend()) {
        vk_ffx_device_exts(have, nhave, ext, n, max);
        return;
    }
    if (!ngx_wanted() || !core_load() || !NGX_OK(N.req_ext(&ni, &ie, &nd, &de))) return;
    for (unsigned i = 0; i < nd; i++) {
        int ok = 0;
        for (uint32_t k = 0; k < nhave && !ok; k++) ok = !strcmp(have[k].extensionName, de[i]);
        if (!ok) rt_log("dlaa: the device lacks %s, which NGX asks for", de[i]);
        else if (!listed(ext, *n, de[i]) && *n < max) ext[(*n)++] = de[i];
    }
}

static int vtable_ok(void) {
    NgxParam *p = NULL;
    if (!NGX_OK(N.alloc_params(&p)) || !p) return 0;
    int i = 0;
    unsigned u = 0;
    float f = 0;
    void *v = NULL;
    p_seti(p, "TotK.Test.I", -12345);
    p_setu(p, "TotK.Test.U", 4000000000u);
    p_setf(p, "TotK.Test.F", 1.25f);
    p_setp(p, "TotK.Test.P", (void *)p);
    int ok = p_geti(p, "TotK.Test.I", &i) && i == -12345 && p_getu(p, "TotK.Test.U", &u) && u == 4000000000u &&
             p_getf(p, "TotK.Test.F", &f) && f == 1.25f && p_getp(p, "TotK.Test.P", &v) && v == (void *)p;
    if (N.destroy_params) N.destroy_params(p);
    if (!ok) rt_log("dlaa: NGX parameter layout check failed (i=%d u=%u f=%g p=%p): DLAA off", i, u, f, v);
    return ok;
}

void vk_dlaa_init(void) {
    if (vk_dlaa_wanted() && fsr_backend()) {
        vk_ffx_init();
        return;
    }
    if (!ngx_wanted() || !core_load()) return;
    // The executable's folder, where NGX looks for the DLSS model library and writes its logs.
    wchar_t wdir[PLAT_PATH_MAX];
    if (!plat_exe_dir_wide(wdir, PLAT_PATH_MAX)) {
        rt_log("dlaa: cannot name the executable's folder for NGX: DLAA off");
        return;
    }
    // 231313132: the application id NVIDIA's DLSS samples use for builds without an NVIDIA-issued id
    const VkCtx *c = vk_ctx();
    NgxResult r = N.init(231313132ull, wdir, c->instance, c->phys, c->device, vkGetInstanceProcAddr,
                         vkGetDeviceProcAddr, NGX_VERSION_API, NULL);
    if (!NGX_OK(r)) {
        rt_log("dlaa: NGX init failed (%08x): DLAA off", (unsigned)r);
        return;
    }
    if (!vtable_ok()) return;
    NgxParam *caps = NULL;
    int avail = 0, driver = 0;
    if (NGX_OK(N.caps(&caps)) && caps) {
        p_geti(caps, "SuperSampling.Available", &avail);
        p_geti(caps, "SuperSampling.NeedsUpdatedDriver", &driver);
    }
    N.available = avail != 0;
    rt_log("dlaa: NGX up; DLSS %s%s", avail ? "available" : "NOT available (is " DLSS_MODEL " next to the executable?)",
           driver ? "; the driver needs an update" : "");
}

// The backend of this run came up: DLSS through NGX, or FSR (vk_ffx.c).
static int be_available(void) { return fsr_backend() ? vk_ffx_available() : N.available; }

int vk_dlaa_available(void) { return vk_dlaa_wanted() && be_available(); }

int vk_dlaa_fsr_on(void) { return fsr_backend() && vk_ffx_available() && cfg_bool("TOTK_DLAA"); }

static int dl_active(void);
static uint64_t dl_evals(void);

// The temporal upscaler at work, for the performance overlay (ui/menu.cpp perf_picture): "FSR 4.1.2" or "DLSS" once
// it has run, NULL while DLAA is off, failed or has not run yet.
const char *vk_dlaa_name(void) {
    if (!dl_active() || !dl_evals()) return NULL;
    return fsr_backend() ? vk_ffx_version() : "DLSS";
}

// ---------------------------------------------------------------- where DLAA runs in TotK's frame
// Measured (TOTK_DUMP, frame 2100 at Lookout Landing, 2560x1440 scene): the G-buffer passes draw into five targets with
// the scene depth (d32f at the scene size), one of them the R11G11B10F light target; lighting and the transparents
// then draw into that light target alone, the last time with the scene depth attached; the first pass narrower than a
// quarter of the scene starts the bloom chain, which reads it. After the bloom come the tonemap and post passes, then
// the HUD is drawn into the same target and a last pass copies it to the 8-bit output.
// So: after the G-buffer, a pass at the scene size with exactly one colour target (R11G11B10F or RGBA16F) and the D32F
// depth arms the frame with that pair; the next pass at most a quarter as wide ends the scene (no jitter after it) and,
// when the scene is as wide as the output, runs DLAA on the armed target first. Bloom, tonemap, post and HUD then all
// work on the anti-aliased picture. With DLAA the scene ends before that, at the first pass into the light target after
// the lighting: the fog and the particles then go over DLAA's picture (effects_point).
// Upscaling (a scene smaller than the output: TOTK_DLSS quality/balanced/performance, or the game's own 5/6): measured
// at a 960x536 scene, 1920x1080 output, the bloom and its composite write back into the light target at the scene size,
// then one full-screen draw (the FXAA shader below, which also scales) reads it into an output-sized R11G11B10F target
// with no depth, and the HUD is drawn over that target at the output size. DLSS runs at the begin of that pass: it
// reads the light target and its result is blitted into the pass's target, whose scaling draw is then skipped. The
// HUD, drawn afterwards into the same target, is never jittered nor passed through DLSS.
// The scaling draw is not always that FXAA shader: at a 1280x720 scene and 1920x1080 output (1.4.3, dlss = quality)
// the game's tonemap (guest fs 7e114c4330dc212a) reads the light target and writes the output-sized target itself,
// over DLSS's picture, so the jittered scene reached the screen and the whole picture shook. So from DLSS's evaluation
// to the frame's end, draws in passes larger than the light target sample DLSS's output in its place
// (vk_dlaa_swap_img, applied by vk_exec_draw.c tex_info): whichever shader scales, it scales DLSS's picture.
static struct {
    VkExecTarget color, depth;   // the armed pair, valid in the frame it was armed
    int armed, done, gbuf;       // this frame: armed on the light target, DLAA ran, the G-buffer was drawn
    uint32_t gbuf_w;             // the widest G-buffer's width this frame
    VkImage nodepth;             // this frame: a G-buffer-size target drawn without depth while nothing was armed
    int ended, up;               // this frame: the scene is drawn (jitter over), DLSS wrote the scaled output
    uint64_t end_fence;          // a chunked replay: the submission and op the scan ended the scene at (ended_at)
    uint32_t end_pos;
    struct Size {                // a DLSS feature and the work images per scene size (dynamic resolution flips it)
        uint32_t w, h, ow, oh;   // render size, output size
        VkImage out, mv;
        VmaAllocation out_mem, mv_mem;
        VkImageView out_view, mv_view;
        VkImage mask, chars[2];  // the bias mask DLSS reads, the character class mask of this and last frame (R8)
        VmaAllocation mask_mem, chars_mem[2];
        VkImageView mask_view, chars_view[2];
        VkImage alpha;           // FSR: what is still see-through after the alpha-blended draws (R8, 1 = untouched), see mv_pass
        VmaAllocation alpha_mem;
        VkImageView alpha_view;
        VkImage tc, alpha_tc;    // FSR: the T&C mask (R8) and the alpha draws' image for it, like alpha, for the draws that feed T&C
        VmaAllocation tc_mem, alpha_tc_mem;
        VkImageView tc_view, alpha_tc_view;
        VkImage light;           // FSR, method 4: the light the additive draws add (RGBA16F, 0 = none), made when a light source is first on
        VmaAllocation light_mem;
        VkImageView light_view;
        int chars_cur, chars_ok; // chars[chars_cur] is written next; chars_ok: the other holds last frame's
        NgxHandle *feat;         // DLSS only: FSR's one context is D.fx, whatever the size
        uint64_t used;           // evals count when it last ran
    } sizes[5], *last;           // last: the one the previous DLAA frame ran with
    struct {                     // the FSR context (fsr_backend): one for every scene size, see fsr_context
        void *ctx;
        uint32_t ow, oh;         // the output size it was made for, and the largest scene it was made to take:
        uint32_t mw, mh;         // kept after it is released, as the next one for that output starts from them
        int diff;                // frames in a row the camera's depth convention differed from the context's
    } fx;
    VkImage last_color;          // the target DLAA ran on last frame: another one means a new history
    NgxParam *params;
    int failed, reset;
    uint64_t evals, frames_missed, fx_frames;   // fx_frames: DLAA ran before the effects (effects_point)
    VkImage glight;              // this frame: the light target among the G-buffer's targets (gbuf_light)
    VkExecTarget glight_z;       // that G-buffer's depth, the scene depth
    VkImage light_z;             // this frame: the D16 depth the lighting draws into the light target with
    int fx_on;                   // dlaa_effects_after, read at each present while DLSS runs
    int fx_seen, fx_open, fx_bad;   // this frame: the point found / the scene not ended since / drawn on after it
    uint32_t fx_steady;          // DLSS frames in a row with the point found and nothing of the scene after it
    // jitter (vk_dlaa_viewport)
    VkImage jdepth;              // the scene depth of the last frame DLAA ran on: passes drawing with it are jittered
    float jx, jy;                // the offset the next scene draws take, render pixels (window x right, y down)
    float ux, uy;                // the offset this frame's scene draws took (DLSS and the motion vectors get these)
    uint32_t jframe;
    int jit_ok, jit_used, hold;  // jitter allowed this frame / a draw used it / frames left without it
    uint64_t holds;
    // camera (vk_dlaa_draw) and motion vectors (mv_pass)
    uint64_t cam_addr;           // this frame's scene camera block (c4 of a scene draw's vertex stage), 0: none seen
    VkBuffer camb;               // two CAM_SLOT slots: this frame's block and last frame's
    VmaAllocation camb_mem;
    VkBuffer mvm;                // MVM_SLOTS pairs of blocks for dlaa_mv.comp: the identity and the reprojection (mv_pass)
    VmaAllocation mvm_mem;
    uint8_t *mvm_map;
    uint32_t mvm_slot;
    double cam_prev[16];         // last frame's view-projection (rows 3-6 of its block), for the reprojection
    int cam_slot, cam_prev_ok;   // the slot this frame writes / the other slot holds last frame's camera
    VkDescriptorSetLayout mv_dsl;
    VkPipelineLayout mv_layout;
    VkPipeline mv_pipe;
    VkSampler mv_samp;
    int mv_ok;                   // -1 not built, 0 failed, 1 ready
    uint64_t mv_frames, mv_none, masked;   // masked: frames with the characters' bias mask
    uint64_t why[3];             // history resets: scene size changed, no camera, scene target changed
    int on;                      // the dlaa setting, read at each present (the menu switches it live)
    int preset, preset_dirty;    // the DLSS model features are created with (preset_value); a change pending
    int fixed_exposure;          // dlss_fixed_exposure the features are created with (preset_check)
    VkExecTarget ids;            // this frame's G-buffer target 0 (object classes in green), valid with ids_ok
    int ids_ok;
    unsigned cfg_seen;           // cfg_version when preset was read
    uint64_t last_eval_ns;       // plat_now_ns of the previous evaluation (FrameTimeDeltaInMsec)
} D = {.mv_ok = -1, .cfg_seen = ~0u};
#define DLSS_SIZES (sizeof D.sizes / sizeof D.sizes[0])
// FSR fixes the depth convention (inverted, infinite far plane) when a context is created. The context is replaced once
// the camera has shown another convention for this many DLAA frames in a row: the title screen and the game differ
// and the change stays, while one odd frame must not cost a context (FSR 4 contexts are expensive to create).
#define FFX_DEPTH_SETTLE 3

const VkTexImage *vk_dlaa_swap_img;
VkImageView vk_dlaa_swap_view;

static int dl_active(void) { return be_available() && !D.failed && D.on; }
static uint64_t dl_evals(void) { return D.evals; }

// Whether the upscaler uses the reactive (bias) mask: always for DLSS; for FSR what the context's resource requirements
// say (vk_ffx_uses_reactive; 1 while there is no context yet, which the frame that makes it pays for once). Where it
// does not, the class mask of mv_pass, the reactive mask pass and its copy of the light target are not done.
static int reactive_wanted(void) { return !fsr_backend() || vk_ffx_uses_reactive(D.fx.ctx); }

// Whether the FSR context takes a T&C mask (vk_ffx_uses_transparency: 0 while there is no context yet, so the frame that
// makes one goes without; FSR 3.1 takes it, FSR 4 says for itself). Where it does not, no T&C source is worked out.
static int tc_wanted(void) { return fsr_backend() && vk_ffx_uses_transparency(D.fx.ctx); }

// The mask images the frame's masks can go into: what the context takes (FSRM_DEST_* bits).
static unsigned masks_wanted(void) {
    return (reactive_wanted() ? FSRM_DEST_REACTIVE : 0u) | (tc_wanted() ? FSRM_DEST_TC : 0u);
}

static void dl_fail(const char *what, NgxResult r) {
    rt_log("dlaa: %s failed (%08x): DLAA off for this run", what, (unsigned)r);
    D.failed = 1;
}

static int image2d(uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags usage, VkImage *img, VmaAllocation *mem,
                   VkImageView *view) {
    const VkCtx *c = vk_ctx();
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(c->vma, &ii, &ai, img, mem, NULL) != VK_SUCCESS) return 0;
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = *img,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = f,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    return vkCreateImageView(c->device, &vi, NULL, view) == VK_SUCCESS;
}

static void free_size(struct Size *e) {
    const VkCtx *c = vk_ctx();
    vkDeviceWaitIdle(c->device);   // a third scene size: the evicted images may still be in flight
    if (e->out_view) vkDestroyImageView(c->device, e->out_view, NULL);
    if (e->mv_view) vkDestroyImageView(c->device, e->mv_view, NULL);
    if (e->out) vmaDestroyImage(c->vma, e->out, e->out_mem);
    if (e->mv) vmaDestroyImage(c->vma, e->mv, e->mv_mem);
    if (e->mask_view) vkDestroyImageView(c->device, e->mask_view, NULL);
    if (e->mask) vmaDestroyImage(c->vma, e->mask, e->mask_mem);
    if (e->alpha_view) vkDestroyImageView(c->device, e->alpha_view, NULL);
    if (e->alpha) vmaDestroyImage(c->vma, e->alpha, e->alpha_mem);
    if (e->tc_view) vkDestroyImageView(c->device, e->tc_view, NULL);
    if (e->tc) vmaDestroyImage(c->vma, e->tc, e->tc_mem);
    if (e->alpha_tc_view) vkDestroyImageView(c->device, e->alpha_tc_view, NULL);
    if (e->alpha_tc) vmaDestroyImage(c->vma, e->alpha_tc, e->alpha_tc_mem);
    if (e->light_view) vkDestroyImageView(c->device, e->light_view, NULL);
    if (e->light) vmaDestroyImage(c->vma, e->light, e->light_mem);
    for (int i = 0; i < 2; i++) {
        if (e->chars_view[i]) vkDestroyImageView(c->device, e->chars_view[i], NULL);
        if (e->chars[i]) vmaDestroyImage(c->vma, e->chars[i], e->chars_mem[i]);
    }
    if (e->feat) N.release(e->feat);
    memset(e, 0, sizeof *e);
}

// The entry for a scene and output size: its output (RGBA16F at the output size, written by DLSS, then blitted into
// the target) and motion vectors (RG16F at the scene size, render pixels), both kept in GENERAL like every image of the
// back end. TotK's dynamic resolution switches between a few sizes; each keeps its images and DLSS feature, the least
// recently used goes for a new one. FSR's context is not part of an entry (fsr_context).
static struct Size *size_for(VkCommandBuffer cb, uint32_t w, uint32_t h, uint32_t ow, uint32_t oh) {
    struct Size *e = NULL, *lru = &D.sizes[0];
    for (int i = 0; i < 5; i++) {
        if (D.sizes[i].w == w && D.sizes[i].h == h && D.sizes[i].ow == ow && D.sizes[i].oh == oh) return &D.sizes[i];
        if (!D.sizes[i].out && !e) e = &D.sizes[i];
        if (D.sizes[i].used < lru->used) lru = &D.sizes[i];
    }
    if (!e) {
        if (D.last == lru) D.last = NULL;
        free_size(e = lru);
    }
    VkImageUsageFlags u = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                          VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImageUsageFlags u8 = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!image2d(ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, u, &e->out, &e->out_mem, &e->out_view) ||
        !image2d(w, h, VK_FORMAT_R16G16_SFLOAT, u | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, &e->mv, &e->mv_mem, &e->mv_view) ||
        !image2d(w, h, VK_FORMAT_R8_UNORM, u8, &e->mask, &e->mask_mem, &e->mask_view) ||
        !image2d(w, h, VK_FORMAT_R8_UNORM, u8, &e->chars[0], &e->chars_mem[0], &e->chars_view[0]) ||
        !image2d(w, h, VK_FORMAT_R8_UNORM, u8, &e->chars[1], &e->chars_mem[1], &e->chars_view[1]) ||
        !image2d(w, h, VK_FORMAT_R8_UNORM, u8 | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                 &e->alpha, &e->alpha_mem, &e->alpha_view) ||
        !image2d(w, h, VK_FORMAT_R8_UNORM, u8, &e->tc, &e->tc_mem, &e->tc_view) ||
        !image2d(w, h, VK_FORMAT_R8_UNORM, u8 | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                 &e->alpha_tc, &e->alpha_tc_mem, &e->alpha_tc_view))
        return NULL;
    VkImageMemoryBarrier2 ib[8];
    VkImage im[8] = {e->out, e->mv, e->mask, e->chars[0], e->chars[1], e->alpha, e->tc, e->alpha_tc};
    for (int i = 0; i < 8; i++)
        ib[i] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = im[i],
                                        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 8,
                           .pImageMemoryBarriers = ib};
    vkCmdPipelineBarrier2(cb, &di);
    e->w = w, e->h = h, e->ow = ow, e->oh = oh;
    return e;
}

// The light image of an entry (method 4), made the first time a light source is on: a full RGBA16F image costs memory
// that the other users of FSR need not pay. 1 when e->light exists (and is in GENERAL, like every image of the entry).
static int light_image(VkCommandBuffer cb, struct Size *e) {
    if (e->light) return 1;
    VkImageUsageFlags u = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!image2d(e->w, e->h, VK_FORMAT_R16G16B16A16_SFLOAT, u, &e->light, &e->light_mem, &e->light_view)) {
        rt_log("dlaa: the additive light image could not be made: the light sources of the FSR masks do nothing");
        if (e->light_view) vkDestroyImageView(vk_ctx()->device, e->light_view, NULL);
        if (e->light) vmaDestroyImage(vk_ctx()->vma, e->light, e->light_mem);
        e->light = VK_NULL_HANDLE, e->light_view = VK_NULL_HANDLE;
        return 0;
    }
    VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = e->light,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib};
    vkCmdPipelineBarrier2(cb, &di);
    return 1;
}

static void full_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}

static NgxResourceVK res_image(VkImageView v, VkImage img, VkFormat f, uint32_t w, uint32_t h, VkImageAspectFlags a,
                               int rw) {
    NgxResourceVK r;
    memset(&r, 0, sizeof r);
    r.r.img = (NgxImageView){v, img, {a, 0, 1, 0, 1}, f, w, h};
    r.type = 0;
    r.rw = rw;
    return r;
}

// ---------------------------------------------------------------- timing (TOTK_DLAA_TIMES=1)
// GPU timestamps around the camera motion dispatch, the per-object motion pass and DLSS's evaluation, and the CPU
// time of NGX's call and of draining the recorder before it, summed and logged every TIMES_SUMMARY frames:
//   dlaa times: gpu camera motion a ms, object motion b ms, DLSS c ms (frames timed); cpu: recorder drain d ms, NGX
//   evaluate e ms, motion pass recording f ms
// Each frame takes its own slot of TIMES_SLOTS; a slot's results are read when it comes round again (by then the GPU is
// long done with it; not ready: that frame is left out).
enum { T_MV0, T_MV1, T_OBJ, T_DL0, T_DL1, T_N };
#define TIMES_SLOTS 8u
#define TIMES_SUMMARY 600
static struct {
    int on;                      // -1 not read
    VkQueryPool pool;
    uint32_t slot;
    int used[TIMES_SLOTS];       // the slot holds a frame's timestamps (all T_N written)
    double gpu[3];               // ms summed: camera motion, object motion, DLSS
    uint64_t frames, cpu_drain, cpu_ngx, cpu_mv;   // ns summed
} T = {.on = -1};

static int times_on(void) {
    if (T.on < 0) {
        T.on = rt_knob("DLAA_TIMES", "0");
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                    .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = TIMES_SLOTS * T_N};
        if (T.on && vkCreateQueryPool(vk_ctx()->device, &qi, NULL, &T.pool) != VK_SUCCESS) T.on = 0;
    }
    return T.on;
}

static void times_mark(VkCommandBuffer cb, int which) {
    if (times_on()) vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, T.pool, T.slot * T_N + (uint32_t)which);
}

// At the start of a frame's timing (mv_pass): the slot's last results are read and it is reset.
static void times_begin(VkCommandBuffer cb) {
    if (!times_on()) return;
    T.slot = (T.slot + 1) % TIMES_SLOTS;
    if (T.used[T.slot]) {
        uint64_t q[T_N];
        if (vkGetQueryPoolResults(vk_ctx()->device, T.pool, T.slot * T_N, T_N, sizeof q, q, sizeof q[0],
                                  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            double ns = vk_ctx()->props.limits.timestampPeriod / 1e6;   // ticks to ms
            T.gpu[0] += (double)(q[T_MV1] - q[T_MV0]) * ns, T.gpu[1] += (double)(q[T_OBJ] - q[T_MV1]) * ns;
            T.gpu[2] += (double)(q[T_DL1] - q[T_DL0]) * ns;
            if (++T.frames % TIMES_SUMMARY == 0) {
                rt_log("dlaa times: gpu camera motion %.3f ms, object motion %.3f ms, DLSS %.3f ms (%llu frames timed); "
                       "cpu: recorder drain %.3f ms, NGX evaluate %.3f ms, motion pass recording %.3f ms",
                       T.gpu[0] / TIMES_SUMMARY, T.gpu[1] / TIMES_SUMMARY, T.gpu[2] / TIMES_SUMMARY,
                       (unsigned long long)T.frames, T.cpu_drain / 1e6 / TIMES_SUMMARY, T.cpu_ngx / 1e6 / TIMES_SUMMARY,
                       T.cpu_mv / 1e6 / TIMES_SUMMARY);
                T.gpu[0] = T.gpu[1] = T.gpu[2] = 0, T.cpu_drain = T.cpu_ngx = T.cpu_mv = 0;
            }
        }
    }
    T.used[T.slot] = 0;
    vkCmdResetQueryPool(cb, T.pool, T.slot * T_N, T_N);
}

// ---------------------------------------------------------------- motion vectors
static int cam_mode(void);   // the jitter in the game's camera (below, "jitter in the game's camera")
static int cam_offset(uint64_t blk, float *sx, float *sy);
static int unj_put(VkCommandBuffer cb, const float *blk, float sx, float sy, VkBuffer buf, VkDeviceSize off);
// The camera's motion first (runtime/shaders/dlaa_mv.comp): this frame's scene camera block is copied out of the
// replay's uniform snapshot (vk_usnap.c, as of the submit call) into one slot of camb, last frame's stays in the other,
// and the compute pass reprojects every pixel's depth through the two (inv4 and mv_pass below). Then the per-object
// pass (vk_exec_draw.c, vk_mvobj_execute) writes the motion of whatever moves on its own over it.
#define CAM_BYTES 256u   // vec4 rows 0-15: view, view-projection (3-6), projection, inverse view
#define CAM_BLOCK 0x940u   // the whole block, kept for the per-object motion pass's vertex shaders (vk_exec_draw.c)
#define CAM_SLOT 0xa00u    // camb slot stride
#define MVM_SLOTS 16u      // frames the GPU may still be reading the reprojection blocks of

// The most the alpha draws put into the reactive mask (FSR's own advice for a reactive value: not 1.0, which would take the
// history off entirely); the characters' mask has its own (char_bias).
// (fsr_mask.c fsrmask_plan fills the caps now; this is where the Reactive one comes from.)

// dlaa_mv.comp's push constants: 32 floats (size, jitter, mode, alpha, four class bands, outs, light), see mv_pass. 128
// bytes is the least every device takes.
#define DLAA_MV_PUSH_BYTES 128u

static int mv_init(void) {
    if (D.mv_ok >= 0) return D.mv_ok;
    D.mv_ok = 0;
    const VkCtx *c = vk_ctx();
    VkDescriptorSetLayoutBinding b[12] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {7, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {8, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {9, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {10, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {11, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 12, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, DLAA_MV_PUSH_BYTES};
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
                              .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof dlaa_mv_spv,
                                   .pCode = dlaa_mv_spv};
    VkShaderModule m = VK_NULL_HANDLE;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 2 * CAM_SLOT,
                             .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vkCreateDescriptorSetLayout(c->device, &dci, NULL, &D.mv_dsl) != VK_SUCCESS) goto fail;
    VkBufferCreateInfo mbi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = MVM_SLOTS * 2 * CAM_BYTES,
                              .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
    VmaAllocationCreateInfo mai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                   .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                            VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo minfo;
    if (vmaCreateBuffer(c->vma, &mbi, &mai, &D.mvm, &D.mvm_mem, &minfo) != VK_SUCCESS) goto fail;
    D.mvm_map = minfo.pMappedData;
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &D.mv_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vkCreatePipelineLayout(c->device, &li, NULL, &D.mv_layout) != VK_SUCCESS ||
        vkCreateSampler(c->device, &si, NULL, &D.mv_samp) != VK_SUCCESS ||
        vkCreateShaderModule(c->device, &mi, NULL, &m) != VK_SUCCESS ||
        vmaCreateBuffer(c->vma, &bi, &ai, &D.camb, &D.camb_mem, NULL) != VK_SUCCESS)
        goto fail;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = D.mv_layout};
    VkResult r = vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &ci, NULL, &D.mv_pipe);
    vkDestroyShaderModule(c->device, m, NULL);
    if (r != VK_SUCCESS) goto fail;
    return D.mv_ok = 1;
fail:
    rt_log("dlaa: the motion-vector pass could not be set up: DLAA runs with zero motion");
    return 0;
}

// The reprojection from this frame's clip space to last frame's, last * inverse(this), in double precision: the shader
// took each pixel back to world space through a float inverse of the view-projection, and with TotK's world
// coordinates in the thousands and its far plane the result was noise of a fraction of a pixel and more on distant
// surfaces, which DLSS followed into a shimmer like heat haze (roofs and trees, most of all in the upscaling modes).
// The shader is unchanged: its "this frame" block gets the identity and its "last frame" block this matrix, so it
// applies just the one matrix to each pixel. A still camera gives the identity, and zero motion exactly.
static int inv4(const double m[16], double o[16]) {
    double a[4][8];
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 8; k++) a[r][k] = k < 4 ? m[r * 4 + k] : (k - 4 == r);
    for (int col = 0; col < 4; col++) {
        int piv = col;
        for (int r = col + 1; r < 4; r++)
            if (fabs(a[r][col]) > fabs(a[piv][col])) piv = r;
        if (fabs(a[piv][col]) < 1e-300) return 0;
        for (int k = 0; k < 8; k++) { double t = a[col][k]; a[col][k] = a[piv][k]; a[piv][k] = t; }
        double d = a[col][col];
        for (int k = 0; k < 8; k++) a[col][k] /= d;
        for (int r = 0; r < 4; r++)
            if (r != col) {
                double f = a[r][col];
                for (int k = 0; k < 8; k++) a[r][k] -= f * a[col][k];
            }
    }
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++) o[r * 4 + k] = a[r][k + 4];
    return 1;
}

// The pass, recorded through the recorder like the replay's own commands. 0: no camera this frame (the vectors stay
// zero and DLSS starts a new history). The plan (fsr_mask.h) says which mask sources are on: with class sources and this
// frame's G-buffer classes (D.ids) the pass also writes e->mask (Reactive) and e->tc (T&C), and the alpha draws of the
// plan's blend kinds go into e->alpha / e->alpha_tc first, the additive draws of the light sources into e->light;
// *masks gets the FSRM_DEST_* bits of the masks it wrote.
static int mv_pass(VkExec *ex, struct Size *e, VkImageView zv, float jx, float jy, const FsrMaskPlan *mp,
                   unsigned *masks) {
    *masks = 0;
    VkCommandBuffer cb = ex->cb;
    uint32_t w = e->w, h = e->h;
    VkDescriptorBufferInfo cam;
    if (!mv_init() || !D.cam_addr || !vk_usnap_find(D.cam_addr, CAM_BLOCK, UINT32_MAX, 4, &cam)) {
        D.mv_none++;
        D.cam_prev_ok = 0;
        e->chars_ok = 0;
        return 0;
    }
    // this frame's view-projection as the snapshot holds it, for the reprojection; kept as last frame's for the next
    const float *cr = (const float *)vk_usnap_bytes(D.cam_addr + 48, 64);
    double cur_vp[16], m[16], ci[16];
    int have_m = 0;
    float osx = 0.0f, osy = 0.0f;
    if (cam_mode()) cam_offset(D.cam_addr, &osx, &osy);
    if (cr) {
        for (int i = 0; i < 16; i++) cur_vp[i] = cr[i];
        for (int k = 0; k < 4; k++) cur_vp[k] -= osx * cr[12 + k], cur_vp[4 + k] -= osy * cr[12 + k];
        if (D.cam_prev_ok && inv4(cur_vp, ci)) {
            for (int r = 0; r < 4; r++)
                for (int k = 0; k < 4; k++) {
                    double v = 0;
                    for (int j = 0; j < 4; j++) v += D.cam_prev[r * 4 + j] * ci[j * 4 + k];
                    m[r * 4 + k] = v;
                }
            have_m = 1;
        }
    }
    int s = D.cam_slot, had_prev = D.cam_prev_ok;
    VkBufferCopy bc = {cam.offset, (VkDeviceSize)s * CAM_SLOT, CAM_BLOCK};
    vkCmdCopyBuffer(cb, cam.buffer, D.camb, 1, &bc);
    full_barrier(cb);
    const float *cb_bytes = osx != 0.0f || osy != 0.0f ? (const float *)vk_usnap_bytes(D.cam_addr, 0xb0) : NULL;
    if (cb_bytes && unj_put(cb, cb_bytes, osx, osy, D.camb, (VkDeviceSize)s * CAM_SLOT)) full_barrier(cb);
    D.cam_slot ^= 1, D.cam_prev_ok = cr != NULL;
    if (cr) memcpy(D.cam_prev, cur_vp, sizeof cur_vp);
    if (!had_prev || !have_m) {   // nothing to reproject into: zero motion, new history
        e->chars_ok = 0;
        return 0;
    }
    VkDescriptorImageInfo zi = {D.mv_samp, zv, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo oi = {VK_NULL_HANDLE, e->mv_view, VK_IMAGE_LAYOUT_GENERAL};
    uint32_t ms = D.mvm_slot++ % MVM_SLOTS;
    float *blk = (float *)(D.mvm_map + (size_t)ms * 2 * CAM_BYTES);   // rows 3-6 of each block are read
    memset(blk, 0, 2 * CAM_BYTES);
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++)
            blk[12 + r * 4 + k] = r == k ? 1.0f : 0.0f, blk[64 + 12 + r * 4 + k] = (float)m[r * 4 + k];
    vmaFlushAllocation(vk_ctx()->vma, D.mvm_mem, (VkDeviceSize)ms * 2 * CAM_BYTES, 2 * CAM_BYTES);
    VkDescriptorBufferInfo cur = {D.mvm, (VkDeviceSize)ms * 2 * CAM_BYTES, CAM_BYTES};
    VkDescriptorBufferInfo prev = {D.mvm, (VkDeviceSize)ms * 2 * CAM_BYTES + CAM_BYTES, CAM_BYTES};
    // The class mask needs the G-buffer at the scene size; otherwise bindings 4-7 get the mask images as stand-ins
    // (the shader returns before reading them with bias 0).
    const VkExecTarget *ids = &D.ids;
    int use = mp->classes_dests && D.ids_ok && ids->image && ids->width == w && ids->height == h && !ids->is3d;
    VkImageView iv = use ? vk_exec_target_view(ids->img, ids->format, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT,
                                               ids->level, ids->base_layer, 1, 0)
                         : e->mask_view;
    int cur_c = e->chars_cur;
    VkDescriptorImageInfo ii = {D.mv_samp, iv, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo mki = {VK_NULL_HANDLE, e->mask_view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo cpi = {VK_NULL_HANDLE, e->chars_view[cur_c ^ 1], VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo coi = {VK_NULL_HANDLE, e->chars_view[cur_c], VK_IMAGE_LAYOUT_GENERAL};
    // The alpha draws (FSR, vk_exec_draw.c alpha_draw) for the masks the plan feeds from them: into e->alpha (Reactive) and
    // e->alpha_tc (T&C), each cleared to 1, over the scene depth. alpha_used: the images that got draws.
    unsigned alpha_used = 0;
    if (mp->alpha_dests) {
        VkClearColorValue one = {{1, 1, 1, 1}};
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView tg[FSRM_TARGETS] = {NULL, NULL};
        if (mp->alpha_dests & FSRM_DEST_REACTIVE) {
            vkCmdClearColorImage(cb, e->alpha, VK_IMAGE_LAYOUT_GENERAL, &one, 1, &all);
            tg[FSRM_REACTIVE] = e->alpha_view;
        }
        if (mp->alpha_dests & FSRM_DEST_TC) {
            vkCmdClearColorImage(cb, e->alpha_tc, VK_IMAGE_LAYOUT_GENERAL, &one, 1, &all);
            tg[FSRM_TC] = e->alpha_tc_view;
        }
        full_barrier(cb);
        alpha_used = vk_alphaobj_execute(ex, tg, zv, D.depth.format, w, h);
        full_barrier(cb);
    }
    // The additive draws of method 4 (vk_exec_draw.c light_draw_) into e->light, cleared to 0, over the scene depth: the
    // light they add, as the scene's own additive blend adds it. light_used: the image got draws.
    unsigned light_used = 0;
    if (mp->light_dests && light_image(cb, e)) {
        VkClearColorValue zero = {{0, 0, 0, 0}};
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, e->light, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
        full_barrier(cb);
        light_used = vk_lightobj_execute(ex, e->light_view, zv, D.depth.format, w, h);
        full_barrier(cb);
    }
    // The semantic draws of method 8 (vk_exec_draw.c sem_draw) into the images of fsr_mask_sem.c, cleared to 1, over the scene
    // depth; evaluate merges them into the mask images (fsrsem_run). The call is made whether or not an image was prepared:
    // it takes the semantic draws out of the list, which the motion pass below would otherwise draw as motion.
    FsrSemTargets semt;
    if (fsr_backend() && fsrsem_prepare(cb, w, h, reactive_wanted(), tc_wanted(), &semt)) full_barrier(cb);
    else memset(&semt, 0, sizeof semt);
    unsigned sem_used = vk_semobj_execute(ex, &semt, zv, D.depth.format, w, h);
    if (sem_used) full_barrier(cb);
    fsrsem_executed(sem_used);
    VkDescriptorImageInfo ali = {D.mv_samp, e->alpha_view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo tci = {VK_NULL_HANDLE, e->tc_view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo atci = {D.mv_samp, e->alpha_tc_view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo lgi = {D.mv_samp, light_used ? e->light_view : e->alpha_view, VK_IMAGE_LAYOUT_GENERAL};   // a stand-in the shader does not read
    VkWriteDescriptorSet wr[12] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &zi},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &oi},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 2, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &cur},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 3, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &prev},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 4, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 5, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &mki},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 6, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &cpi},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 7, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &coi},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 8, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ali},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 9, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &tci},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 10, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &atci},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 11, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &lgi}};
    times_begin(cb);
    times_mark(cb, T_MV0);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, D.mv_pipe);
    rec_push(vk_pipeline_push_fn(), cb, VK_PIPELINE_BIND_POINT_COMPUTE, D.mv_layout, 0, 12, wr);
    // The masks written: a class source needs this frame's classes (use), an alpha or a light source its draws
    // (alpha_used, light_used)
    unsigned outs = (use ? mp->classes_dests : 0u) | alpha_used | light_used;
    float pc[DLAA_MV_PUSH_BYTES / 4] = {(float)w, (float)h, jx, jy,
                                        use ? 1.0f : 0.0f, use && e->chars_ok ? 1.0f : 0.0f,
                                        use ? mp->footprint : 0.0f, 0.0f,
                                        alpha_used & FSRM_DEST_REACTIVE ? 1.0f : 0.0f,
                                        alpha_used & FSRM_DEST_TC ? 1.0f : 0.0f,
                                        mp->alpha_cap[FSRM_REACTIVE], mp->alpha_cap[FSRM_TC]};
    for (int i = 0; i < FSRM_CLASSES; i++) {
        pc[12 + 4 * i] = (float)mp->cls[i].lo, pc[13 + 4 * i] = (float)mp->cls[i].hi;
        pc[14 + 4 * i] = use ? mp->cls[i].reactive : 0.0f, pc[15 + 4 * i] = use ? mp->cls[i].tc : 0.0f;
    }
    pc[28] = outs & FSRM_DEST_REACTIVE ? 1.0f : 0.0f, pc[29] = outs & FSRM_DEST_TC ? 1.0f : 0.0f;
    pc[30] = light_used & FSRM_DEST_REACTIVE ? mp->light_level : 0.0f, pc[31] = mp->light_floor;
    vkCmdPushConstants(cb, D.mv_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    vkCmdDispatch(cb, (w + 7) / 8, (h + 7) / 8, 1);
    full_barrier(cb);
    times_mark(cb, T_MV1);
    vk_mvcheck_camera(cb, e->mv, w, h, jx, jy);   // TOTK_MV_CHECK (test)
    // the characters' own motion over the camera's (vk_exec_draw.c, per-object motion)
    uint64_t c0 = T.on > 0 ? kern_now_ns() : 0;
    if (vk_mvobj_execute(ex, D.cam_addr, e->mv_view, zv, D.depth.format, w, h)) full_barrier(cb);
    if (T.on > 0) T.cpu_mv += kern_now_ns() - c0;
    times_mark(cb, T_OBJ);
    if (T.on > 0) T.used[T.slot] = 1;   // the DLSS marks follow in evaluate
    vk_mvcheck_final(cb, ex->fence, e->mv, D.color.image, D.color.format, D.color.level, D.color.base_layer, w, h, jx, jy);
    D.mv_frames++;
    if (use) e->chars_cur ^= 1, e->chars_ok = 1, D.masked++;
    else e->chars_ok = 0;
    *masks = outs;
    return 1;
}

// Last frame's camera block for the per-object motion pass, recorded before this frame's mv_pass: that pass writes
// this frame's into slot cam_slot and leaves the other slot, last frame's, as it is. 0: none (no history).
int vk_dlaa_prev_camera(VkDescriptorBufferInfo *out, float jitter[2]) {
    if (!dl_active() || !D.cam_prev_ok || !D.camb) return 0;
    *out = (VkDescriptorBufferInfo){D.camb, (VkDeviceSize)(D.cam_slot ^ 1) * CAM_SLOT, CAM_BLOCK};
    if (cam_mode()) jitter[0] = D.jit_used ? D.ux : 0.0f, jitter[1] = D.jit_used ? D.uy : 0.0f;
    else jitter[0] = D.jit_ok ? D.jx : 0.0f, jitter[1] = D.jit_ok ? D.jy : 0.0f;
    return 1;
}

// ---------------------------------------------------------------- reactive mask
// Particles, smoke, sparks and other transparents have no motion vectors of their own: the motion image holds the
// surface's behind them, and DLSS carried their old colour along that surface (trails behind sparks, smoke smeared
// with the camera). DLSS takes a mask of where to trust this frame's colour over the history (NGX
// "DLSS.Input.Bias.Current.Color.Mask"). It is made from the picture itself, at no cost on the CPU: the light target is
// copied when the transparents start (the pass that arms DLAA, vk_dlaa_pass) and compared with what DLSS gets
// (runtime/dlaa_mask_spv.h, tools/make_dlaa_mask.py): the share of a pixel's colour that changed, from MASK_THR on,
// times MASK_GAIN. Off by default (TOTK_DLSS_REACTIVE=1 turns it on, TOTK_DLAA_MASKDEBUG=1 shows the mask instead of
// the picture): the pass that arms also draws the sky and blended fog layers over the solid scene, and the mask
// covered the sky, sunlit trees and roofs and a wide fog region besides the particles (seen with MASKDEBUG at 19:45 in
// the first save), where DLSS would give up its anti-aliasing. It needs the particle draws alone (drawn again into the
// mask, like the motion draws) before it can be on. In the upscaling modes the light target DLSS reads also holds the
// bloom by then; the copy would have to be compared at the end of the scene instead.
#include "dlaa_mask_spv.h"
#define MASK_THR 0.1f
#define MASK_GAIN 2.5f
#define SNAPS 3

static struct {
    struct Snap {                // per light target size and format: its copy at arming, and the mask
        uint32_t w, h;
        VkFormat f;
        VkImage before, mask;
        VmaAllocation before_mem, mask_mem;
        VkImageView before_view, mask_view;
        uint64_t used;
    } s[SNAPS];
    struct Snap *cur;            // this frame's copy, NULL: none
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipe;
    int ok, knob;                // ok: -1 not built, 0 failed, 1 ready; knob: -1 not read
    uint64_t made, missed;       // frames with a mask; frames DLSS ran without the copy
} R = {.ok = -1, .knob = -1};

static int mask_init(void) {
    if (R.knob < 0) R.knob = rt_knob("DLSS_REACTIVE", "0");
    if (!R.knob) return 0;
    if (R.ok >= 0) return R.ok;
    R.ok = 0;
    const VkCtx *c = vk_ctx();
    VkDescriptorSetLayoutBinding b[3] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 3, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof dlaa_mask_spv,
                                   .pCode = dlaa_mask_spv};
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateDescriptorSetLayout(c->device, &dci, NULL, &R.dsl) != VK_SUCCESS) goto fail;
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &R.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vkCreatePipelineLayout(c->device, &li, NULL, &R.layout) != VK_SUCCESS ||
        vkCreateShaderModule(c->device, &mi, NULL, &m) != VK_SUCCESS)
        goto fail;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = R.layout};
    VkResult r = vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &ci, NULL, &R.pipe);
    vkDestroyShaderModule(c->device, m, NULL);
    if (r != VK_SUCCESS) goto fail;
    return R.ok = 1;
fail:
    rt_log("dlaa: the reactive mask pass could not be set up: DLSS runs without it");
    return 0;
}

static void free_snap(struct Snap *s) {
    const VkCtx *c = vk_ctx();
    vkDeviceWaitIdle(c->device);   // a fourth size: the evicted images may still be in flight
    if (s->before_view) vkDestroyImageView(c->device, s->before_view, NULL);
    if (s->mask_view) vkDestroyImageView(c->device, s->mask_view, NULL);
    if (s->before) vmaDestroyImage(c->vma, s->before, s->before_mem);
    if (s->mask) vmaDestroyImage(c->vma, s->mask, s->mask_mem);
    memset(s, 0, sizeof *s);
}

static struct Snap *snap_for(VkCommandBuffer cb, uint32_t w, uint32_t h, VkFormat f) {
    static uint64_t tick;
    struct Snap *e = NULL, *lru = &R.s[0];
    for (int i = 0; i < SNAPS; i++) {
        if (R.s[i].w == w && R.s[i].h == h && R.s[i].f == f) return R.s[i].used = ++tick, &R.s[i];
        if (!R.s[i].before && !e) e = &R.s[i];
        if (R.s[i].used < lru->used) lru = &R.s[i];
    }
    if (!e) free_snap(e = lru);
    VkImageUsageFlags u = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!image2d(w, h, f, u, &e->before, &e->before_mem, &e->before_view) ||
        !image2d(w, h, VK_FORMAT_R8_UNORM, u | VK_IMAGE_USAGE_STORAGE_BIT, &e->mask, &e->mask_mem, &e->mask_view)) {
        free_snap(e);
        return NULL;
    }
    VkImageMemoryBarrier2 ib[2];
    VkImage im[2] = {e->before, e->mask};
    for (int i = 0; i < 2; i++)
        ib[i] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = im[i],
                                        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 2,
                           .pImageMemoryBarriers = ib};
    vkCmdPipelineBarrier2(cb, &di);
    e->w = w, e->h = h, e->f = f, e->used = ++tick;
    return e;
}

// At arming: the light target as it is before the transparents, outside any pass.
static void mask_snapshot(VkExec *ex, const VkExecTarget *t) {
    R.cur = NULL;
    if (!reactive_wanted() || mask_init() <= 0) return;
    struct Snap *s = snap_for(ex->cb, t->width, t->height, t->format);
    if (!s) return;
    vk_exec_barrier(ex);
    VkImageCopy c = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, t->level, t->base_layer, 1},
                     .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {t->width, t->height, 1}};
    vkCmdCopyImage(ex->cb, t->image, VK_IMAGE_LAYOUT_GENERAL, s->before, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    full_barrier(ex->cb);
    ex->recorded += 2;
    R.cur = s;
}

// Before DLSS: the mask from the copy and the light target (view cv). NULL: none this frame.
static struct Snap *mask_pass(VkCommandBuffer cb, VkImageView cv, uint32_t w, uint32_t h) {
    struct Snap *s = R.cur;
    R.cur = NULL;
    if (mask_init() <= 0) return NULL;
    if (!s || s->w != w || s->h != h || s->f != D.color.format) return R.missed++, NULL;
    VkDescriptorImageInfo bi = {D.mv_samp, s->before_view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ai = {D.mv_samp, cv, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo mi = {VK_NULL_HANDLE, s->mask_view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr[3] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &bi},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ai},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 2, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &mi}};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, R.pipe);
    rec_push(vk_pipeline_push_fn(), cb, VK_PIPELINE_BIND_POINT_COMPUTE, R.layout, 0, 3, wr);
    float pc[4] = {(float)w, (float)h, MASK_THR, MASK_GAIN};
    vkCmdPushConstants(cb, R.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    vkCmdDispatch(cb, (w + 7) / 8, (h + 7) / 8, 1);
    full_barrier(cb);
    R.made++;
    return s;
}

// ---------------------------------------------------------------- jitter
// On 1.4.3 the game's camera carries the jitter instead (below, "jitter in the game's camera"); on the other versions
// the scene's draws (every pass drawing with the scene depth, until the DLAA point) have their viewport moved by a
// sub-pixel Halton(2,3) offset, which shifts what they rasterise as a jittered projection would; full-screen passes
// that shade by window position are unaffected. Jitter only follows a frame DLSS ran on: a jittered frame that DLSS
// does not resolve shakes on screen, so a missed DLAA point stops the jitter for a second.
static float halton(uint32_t i, uint32_t b) {
    float f = 1, r = 0;
    for (; i; i /= b) f /= (float)b, r += f * (float)(i % b);
    return r;
}

// The scene is drawn at the op ex records. A chunked replay's scan ends it ahead of the chunks that still record the
// scene's draws, so a chunk compares its op with the scan's (the chunks after it are taken once the scan is past their
// ops); a later submission of the frame is past it.
static int ended_at(const VkExec *ex) {
    if (!__atomic_load_n(&D.ended, __ATOMIC_ACQUIRE)) return 0;
    return !ex->chunked || ex->fence != D.end_fence || ex->pos >= D.end_pos;
}

// vk_exec_draw.c, for each draw into a blend-enabled target 0: 1 when it is drawn into the armed scene targets and some
// alpha or light source is on (and the FSR context takes the mask it feeds), or the additive draws are being logged, so
// that the draw may go into a mask (alpha_draw lists the ones that qualify, by blend kind through vk_dlaa_alpha_dests,
// and by blend kind and fragment shader through vk_dlaa_light_dests).
int vk_dlaa_reactive_alpha(const VkExec *ex) {
    if (!fsr_backend() || !dl_active() || !D.armed || ended_at(ex)) return 0;
    if (!ex->color[0].image || ex->color[0].image != D.color.image || ex->depth.image != D.depth.image) return 0;
    if (fsrgroup_journal_on()) return 1;   // the draw journal looks at every blended draw
    unsigned groups = fsrgroup_plan_dests(reactive_wanted(), tc_wanted());
    return ((fsrmask_alpha_dests(FSRM_ALPHA_BLEND) | fsrmask_alpha_dests(FSRM_ALPHA_ADD) |
             fsrmask_light_any() | groups) & masks_wanted()) != 0 || fsrmask_light_log();
}

// The masks (FSRM_DEST_* bits) a draw of this blend kind goes into: the sources that are on, for the masks the context takes.
unsigned vk_dlaa_alpha_dests(int blend_class) { return fsrmask_alpha_dests(blend_class) & masks_wanted(); }

// The masks (FSRM_DEST_* bits) an additive draw goes into for the light replay: the sources that take its blend kind
// (FSRM_ADD_*) or list its fragment shader's hash, for the masks the context takes.
unsigned vk_dlaa_light_dests(int kind, uint64_t fs_hash) { return fsrmask_light_dests(kind, fs_hash) & masks_wanted(); }

// The masks the draw-group allowlists (fsr_mask_group.c) send a draw with these shaders to, for the masks the context takes.
unsigned vk_dlaa_group_dests(const struct GfxShader *vs, const struct GfxShader *fs) {
    return fsrgroup_dests(vs, fs) & masks_wanted();
}

// The semantic replay (method 8, fsr_mask_sem.c): 1 for a draw into the armed scene targets while it has work to do.
int vk_dlaa_sem_scene(const VkExec *ex, unsigned *takes) {
    *takes = masks_wanted();
    if (!fsr_backend() || !dl_active() || !D.armed || ended_at(ex) || !fsrsem_active(*takes)) return 0;
    return ex->color[0].image && ex->color[0].image == D.color.image && ex->depth.image == D.depth.image;
}

unsigned vk_dlaa_sem_dests(const struct GfxShader *vs, const struct GfxShader *fs, unsigned *groups) {
    return fsrsem_dests(vs, fs, masks_wanted(), groups);
}

// The masks the type sources of a draw type name (fsr_mask.h FSRM_DRAW_*), for the masks the context takes.
unsigned vk_dlaa_draw_dests(int draw_type) { return fsrmask_draw_dests(draw_type) & masks_wanted(); }

// ---- data flow (method 7, fsr_mask_flow.c)
// Where a draw or a copy stands in the scene, for the tracker: 1 a draw into the armed scene targets (the light target with
// the scene depth: *sc names them), 2 a draw into another colour target of a scene format while the scene is open, 0
// anything else, and always 0 with chunks on (the ops of a frame are not in order there) or with no mask the FSR context
// takes. sc->light is 0 until the frame is armed.
static int scene_color(VkFormat f);
static int flow_scene(const VkExec *ex, FsrFlowScene *sc) {
    if (ex->chunked || !fsr_backend() || !dl_active() || !D.gbuf || ended_at(ex) || !masks_wanted()) return 0;
    sc->light = D.armed ? (FsrFlowImage)(uintptr_t)D.color.image : 0;
    sc->depth = D.armed ? (FsrFlowImage)(uintptr_t)D.depth.image : 0;
    sc->frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    const VkExecTarget *c = &ex->color[0];
    if (!c->image) return 0;
    if (D.armed && c->image == D.color.image && ex->depth.image == D.depth.image) return 1;
    if (c->image == D.glight || (D.armed && c->image == D.color.image) || !scene_color(c->format)) return 0;
    return 2;
}

int vk_dlaa_flow_scene(const VkExec *ex, FsrFlowScene *sc) { return flow_scene(ex, sc); }

// The masks a draw of these classes (FSRF_BIT) and fragment shader hash goes into, for the masks the context takes.
unsigned vk_dlaa_flow_dests(unsigned classes, uint64_t fs_hash) { return fsrflow_dests(classes, fs_hash) & masks_wanted(); }

// vk_exec_xfer.c, after a texture copy or blit: a copy of the scene colour or depth is one more image that holds it.
void vk_dlaa_flow_copy(const VkExec *ex, VkImage src, VkImage dst) {
    if (ex->chunked || !fsrflow_active() || !fsr_backend() || !dl_active() || !D.gbuf || !D.armed || ended_at(ex)) return;
    FsrFlowScene sc = {.light = (FsrFlowImage)(uintptr_t)D.color.image, .depth = (FsrFlowImage)(uintptr_t)D.depth.image,
                       .frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED)};
    fsrflow_note_copy(&sc, (FsrFlowImage)(uintptr_t)src, (FsrFlowImage)(uintptr_t)dst);
}

// The viewport and scissor of the scene's draws against the render area and the depth target they draw into, logged once
// for each distinct combination (eight at most). The render resolution the upscaler gets is the size of the light target
// (evaluate), so a viewport or a scissor smaller than the target would leave edge pixels that it reads undrawn.
// v is the viewport as draw_viewport made it: y flipped (negative height), before the jitter is added.
static void note_scene_viewport(const VkExec *ex, const VkViewport *v) {
    static uint64_t seen[8];
    static unsigned nseen;
    const VkRect2D sc = vk_exec_scissor(ex);
    const float vw = v->width, vh = fabsf(v->height), vx = v->x, vy = v->y + v->height;
    const uint32_t f[] = {(uint32_t)(vw * 16.0f), (uint32_t)(vh * 16.0f), sc.extent.width, sc.extent.height,
                          (uint32_t)sc.offset.x, (uint32_t)sc.offset.y, ex->pass_w, ex->pass_h, ex->depth.width,
                          ex->depth.height};
    uint64_t key = 1469598103934665603ull;
    for (size_t i = 0; i < sizeof f / sizeof *f; i++) key = (key ^ f[i]) * 1099511628211ull;
    unsigned n = __atomic_load_n(&nseen, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < n && i < 8; i++)
        if (seen[i] == key) return;
    unsigned slot = __atomic_fetch_add(&nseen, 1, __ATOMIC_ACQ_REL);
    if (slot >= 8) return;
    seen[slot] = key;
    int whole = vw == (float)ex->depth.width && vh == (float)ex->depth.height && vx == 0.0f && vy == 0.0f &&
                sc.extent.width == ex->depth.width && sc.extent.height == ex->depth.height && !sc.offset.x && !sc.offset.y;
    rt_log("dlaa: scene viewport %gx%g at (%g, %g), scissor %ux%u at (%d, %d), render area %ux%u, depth target %ux%u: %s",
           (double)vw, (double)vh, (double)vx, (double)vy, sc.extent.width, sc.extent.height, sc.offset.x, sc.offset.y,
           ex->pass_w, ex->pass_h, ex->depth.width, ex->depth.height,
           whole ? "both cover the whole target" : "NOT the whole target");
}

void vk_dlaa_viewport(VkExec *ex, VkViewport *v) {
    if (cam_mode()) return;   // the camera carries the jitter
    if (!D.jit_ok || !ex->depth.image || ex->depth.image != D.jdepth || ended_at(ex)) return;
    if (fsr_backend()) note_scene_viewport(ex, v);
    v->x += D.jx, v->y += D.jy;
    D.ux = D.jx, D.uy = D.jy;
    __atomic_store_n(&D.jit_used, 1, __ATOMIC_RELAXED);
}

// The scene camera: c4 of the last scene draw before the scene ends. A chunked replay's scan notes it in replay order
// (vk_dlaa_scan_draw): chunks recording side by side would leave the block of whichever drew last.
static void note_camera(const VkExec *ex) {
    const p_bind_buf *b = &ex->ubo[0][1];   // constant bank c4: the replay keeps user banks from c3 on
    const VkExecTarget *z = &ex->depth;
    if (b->size == 0x940 && b->addr && z->image && z->width >= DLAA_SCENE_MIN_W && z->format == VK_FORMAT_D32_SFLOAT &&
        (!D.jdepth || z->image == D.jdepth)) {
        if (cam_mode() && b->addr != D.cam_addr) {
            float sx, sy;
            int j = cam_offset(b->addr, &sx, &sy);
            D.ux = sx * (float)z->width * 0.5f, D.uy = -sy * (float)z->height * 0.5f;
            __atomic_store_n(&D.jit_used, j, __ATOMIC_RELAXED);
        }
        D.cam_addr = b->addr;
    }
}

void vk_dlaa_draw(VkExec *ex) {
    if (!dl_active() || ended_at(ex)) return;
    static int survey = -1;   // TOTK_DLAA_SURVEY=1 (test): what is drawn into the armed light target
    if (survey < 0) survey = rt_knob("DLAA_SURVEY", "0");
    static uint64_t dfn[16];   // scene draws writing depth, by depth test (reversed depth: GREATER/GEQUAL)
    if (survey && ex->depth.image && ex->depth.image == D.jdepth && ex->pipe.ds.dt && ex->pipe.ds.dw)
        dfn[ex->pipe.ds.df & 15]++;
    if (survey && D.armed && ex->color[0].image == D.color.image) {
        static uint64_t n[2][2][2], arms, frames, last_frame;   // [blend][depth write][depth test]
        const VkPipeState *s = &ex->pipe;
        n[s->color.blend_en & 1][s->ds.dw][s->ds.dt]++;
        uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
        if (f != last_frame) last_frame = f, frames++;
        static uint64_t ps;
        if (ex->pass_serial != ps) ps = ex->pass_serial, arms++;
        if (frames % 300 == 0) {
            static uint64_t logged;
            if (logged != frames) {
                logged = frames;
                rt_log("dlaa survey: scene draws writing depth by depth test (NVN func 1-8: never less equal lequal "
                       "greater notequal gequal always): %llu %llu %llu %llu %llu %llu %llu %llu",
                       (unsigned long long)dfn[1], (unsigned long long)dfn[2], (unsigned long long)dfn[3],
                       (unsigned long long)dfn[4], (unsigned long long)dfn[5], (unsigned long long)dfn[6],
                       (unsigned long long)dfn[7], (unsigned long long)dfn[8]);
                rt_log("dlaa survey: %llu frames, %.1f passes a frame into the light target after arming; draws a frame "
                       "(blend/depth write/depth test): 000 %.1f 001 %.1f 010 %.1f 011 %.1f 100 %.1f 101 %.1f 110 %.1f 111 %.1f",
                       (unsigned long long)frames, (double)arms / frames, (double)n[0][0][0] / frames, (double)n[0][0][1] / frames,
                       (double)n[0][1][0] / frames, (double)n[0][1][1] / frames, (double)n[1][0][0] / frames,
                       (double)n[1][0][1] / frames, (double)n[1][1][0] / frames, (double)n[1][1][1] / frames);
            }
        }
    }
    if (!ex->chunked) note_camera(ex);
}

void vk_dlaa_scan_draw(const VkExec *ex) {
    if (dl_active() && !D.ended) note_camera(ex);
}

// The jitter moves on right after DLAA ran, not at the present: the replay can record the next frame's scene before
// the present of this one is handled, and a step taken there landed in the middle of a frame (worse after an off/on
// switch, which shifted that order). Jitter needs a frame DLSS ran on; a frame without the DLAA point stops it.
// The sequence is as long as NVIDIA's DLSS guide asks for the upscaling ratio, 8 x (output / scene)^2 phases (18 in
// Quality, 24 in Balanced, 32 in Performance, 72 in Ultra Performance), and 16 at least, the length DLAA has used from the start.
static void next_jitter(uint32_t w, uint32_t ow) {
    static int nj = -1;
    if (nj < 0) nj = !rt_knob("DLAA_JITTER", "1");   // TOTK_DLAA_JITTER=0: no jitter (test)
    double r = w ? (double)ow / w : 1.0;
    uint32_t phases = (uint32_t)ceil(8.0 * r * r - 1e-6);
    if (phases < 16) phases = 16;
    if (phases > 72) phases = 72;
    uint32_t i = D.jframe++ % phases + 1;
    D.jx = halton(i, 2) - 0.5f, D.jy = halton(i, 3) - 0.5f;
    D.jit_ok = !D.hold && !nj;
}

// ---------------------------------------------------------------- jitter in the game's camera (1.4.3)
// Moving the viewport jitters what the scene draws rasterise, but not the camera the game reconstructs positions with:
// its full-screen passes rebuild each pixel's view ray from the camera block (the half-size lighting's vertex shaders
// read the projection's centre terms, P[0][2] and P[1][2], with its tangents) and its depth, so with the depth half a
// pixel off they put a surface's points off the surface by half a pixel of its depth slope. On water seen at a low
// angle that decides whether a screen-space reflection ray hits or misses, and whole patches of a pond flipped between
// the trees' reflection and the sky's with the jitter's phase (a period of three frames), more than DLSS could resolve;
// measured without DLSS with the same jitter, the pond's brightness swung 2.3-3.0 levels with the viewport moved and
// 0.03-0.04 with the camera moved, the edges shimmering alike. So on 1.4.3 the jitter goes into the camera itself, where
// the game copies its matrices into each camera's uniform block (f_70000e31d4: the projection, rows 7-10, then the
// view-projection, rows 3-6, each a 64-byte memcpy, which ov_memcpy hands over): a perspective camera with the scene's
// aspect, the main one and its half-size copy among them, gets the offset in its projection's centre terms and the same
// in its view-projection, x_clip += sx w and y_clip += sy w. Its shadow cascades are orthographic and stay as they are.
// The offset moves on at the first projection copied after each of the game's presents (vk_dlaa_game_present): the game
// fills two sets of blocks in turn, one per frame, so a block written again is not a new frame.
// The replay reads the offset back from the snapshot of the scene camera's block (cam_offset, the snapshot is the block
// as of the submit) for DLSS, the motion vectors and the per-object pass, which reproject with the camera unjittered;
// after the DLSS point the snapshots of the jittered blocks are written back unjittered (cam_unjitter), so the effects
// drawn over DLSS's picture stay unjittered as before. A block's centre terms count as an offset only when they are one
// this code gave that block (CJ.given): the game has off-centre projections of its own, such as the inventory's camera,
// which draws Link right of the screen's centre with P[0][2] about -0.6, and read as a jitter that sent DLSS an offset
// of 1152 pixels, smearing the world behind the inventory into horizontal streaks. TOTK_DLAA_CAM_JITTER=0 (test) moves
// the viewport as on the other game versions.
#define CAMJ_P_LR 0x70000e3688ull    // the return address of the projection's copy (rows 7-10)
#define CAMJ_VP_LR 0x70000e36f4ull   // and of the view-projection's (rows 3-6)
#define CAMJ_BLOCKS 16
#define CAMJ_GIVEN 256               // offsets given lately, by block: about 40 frames' worth, the replay is a few behind
#define UNJ_SLOTS 4096u              // 64-byte patches in flight (cam_unjitter, mv_pass): about 60 frames' worth

static struct {
    PlatMutex lk;
    uint64_t presents, moved;        // the game's presents, and their count when the offset last moved on
    struct { uint64_t blk; float sx, sy; } cur[CAMJ_BLOCKS];   // this frame's blocks and the offset each projection took
    int ncur;
    struct { uint64_t blk; float sx, sy; } given[CAMJ_GIVEN];  // each offset given and its block, a ring
    uint32_t ngiven;
    uint32_t idx;                    // phases handed out
    float sx, sy;                    // this frame's offset, clip units (0: none)
    VkBuffer unj;                    // UNJ_SLOTS host-visible patches the replay copies from
    VmaAllocation unj_mem;
    uint8_t *unj_map;
    uint32_t unj_slot;
} CJ = {.lk = PLAT_MUTEX_INIT};

static int cam_mode(void) {
    static int on = -1;
    if (on < 0) on = rt_game_version == 143 && rt_knob("DLAA_CAM_JITTER", "1") && rt_knob("UBO_SNAPSHOT", "1");
    return on;
}

static int in_list(const uint64_t *l, int n, uint64_t a) {
    for (int i = 0; i < n; i++)
        if (l[i] == a) return 1;
    return 0;
}

void vk_dlaa_game_present(void) { __atomic_add_fetch(&CJ.presents, 1, __ATOMIC_RELEASE); }

// The game's thread, after a 64-byte memcpy: lr is the copy's return address into the game, dst where it copied to, off
// the member's offset in the block. f_70000e31d4 takes each offset from the shader's layout of the block (x8 at both
// copies, dst = the block's base + x8), so a block takes the offset only with its matrices where the rest of this
// code reads and writes them, the projection at 0x70 and the view-projection at 0x30, as in the scene camera's block.
void vk_dlaa_camera_copied(uint64_t lr, uint64_t dst, uint64_t off) {
    if ((lr != CAMJ_P_LR && lr != CAMJ_VP_LR) || !cam_mode() || !dl_active()) return;
    if (lr == CAMJ_P_LR && off != 0x70) return;
    float *m = (float *)(uintptr_t)dst;
    uint64_t blk = dst - off;
    plat_mutex_lock(&CJ.lk);
    if (lr == CAMJ_P_LR) {
        unsigned o[2], s[2];
        res_sizes(o, s);
        float asp = s[1] ? (float)s[0] / (float)s[1] : 0.0f;
        // perspective (w = -z), symmetric, with the scene's aspect
        if (m[14] != -1.0f || m[15] != 0.0f || m[2] != 0.0f || m[6] != 0.0f || !(m[0] > 0.0f) ||
            fabsf(m[5] / m[0] - asp) > 0.01f * asp) {
            plat_mutex_unlock(&CJ.lk);
            return;
        }
        uint64_t pf = __atomic_load_n(&CJ.presents, __ATOMIC_ACQUIRE);
        if (pf != CJ.moved) {   // the first projection of a new frame
            static int nj = -1;
            if (nj < 0) nj = !rt_knob("DLAA_JITTER", "1");
            CJ.moved = pf, CJ.ncur = 0, CJ.sx = CJ.sy = 0.0f;
            if (dl_active() && !__atomic_load_n(&D.hold, __ATOMIC_RELAXED) && !nj && s[0] && s[1]) {
                double r = (double)o[0] / s[0];
                uint32_t ph = (uint32_t)ceil(8.0 * r * r - 1e-6);
                ph = ph < 16 ? 16 : ph > 72 ? 72 : ph;
                uint32_t i = CJ.idx++ % ph + 1;
                CJ.sx = 2.0f * (halton(i, 2) - 0.5f) / (float)s[0];    // content right by the offset in pixels
                CJ.sy = -2.0f * (halton(i, 3) - 0.5f) / (float)s[1];   // and down: NDC +y is the top row
            }
        }
        int i = 0;
        while (i < CJ.ncur && CJ.cur[i].blk != blk) i++;
        if ((CJ.sx != 0.0f || CJ.sy != 0.0f) && i < CAMJ_BLOCKS) {   // no room: no offset, its view-projection takes none
            m[2] -= CJ.sx, m[6] -= CJ.sy;
            CJ.cur[i].blk = blk, CJ.cur[i].sx = CJ.sx, CJ.cur[i].sy = CJ.sy, CJ.ncur += i == CJ.ncur;
        }
    } else {   // the view-projection takes the offset its block's projection took this frame
        for (int i = 0; i < CJ.ncur; i++)
            if (CJ.cur[i].blk == blk) {
                if (off != 0x30) {   // elsewhere in this block: the projection goes back to its centre terms of 0
                    float *pm = (float *)(uintptr_t)(blk + 0x70);
                    pm[2] += CJ.cur[i].sx, pm[6] += CJ.cur[i].sy;
                    CJ.cur[i] = CJ.cur[--CJ.ncur];
                    break;
                }
                for (int k = 0; k < 4; k++) m[k] += CJ.cur[i].sx * m[12 + k], m[4 + k] += CJ.cur[i].sy * m[12 + k];
                // Given only now that both matrices carry it: a block whose view-projection did not take it is never
                // read back as jittered, nor written back by cam_unjitter.
                uint32_t g = CJ.ngiven++ % CAMJ_GIVEN;
                CJ.given[g].blk = blk, CJ.given[g].sx = CJ.cur[i].sx, CJ.given[g].sy = CJ.cur[i].sy;
                break;
            }
    }
    plat_mutex_unlock(&CJ.lk);
}

// The offset a camera block took (clip units), from its snapshot, else from guest memory: a chunked replay's scan can
// come before the snapshot, and the block holds this frame's bytes until the game's next frame. Centre terms this code
// did not give the block are the game's own and read as no offset.
static int cam_offset(uint64_t blk, float *sx, float *sy) {
    *sx = *sy = 0.0f;
    if (!blk) return 0;
    const float *p = (const float *)vk_usnap_bytes(blk + 0x70, 32);
    if (!p) p = (const float *)(uintptr_t)(blk + 0x70);
    float x = -p[2], y = -p[6];
    if (x == 0.0f && y == 0.0f) return 0;
    int ours = 0;
    plat_mutex_lock(&CJ.lk);
    for (uint32_t i = 0, n = CJ.ngiven < CAMJ_GIVEN ? CJ.ngiven : CAMJ_GIVEN; i < n && !ours; i++)
        ours = CJ.given[i].blk == blk && CJ.given[i].sx == x && CJ.given[i].sy == y;
    plat_mutex_unlock(&CJ.lk);
    if (ours) *sx = x, *sy = y;
    return ours;
}

// Records copies that write a block's view-projection rows 3-4 and projection rows 7-8 back without the offset (blk:
// the block's bytes as the snapshot holds them) into buf at off, the block's place there. 0: no room.
static int unj_put(VkCommandBuffer cb, const float *blk, float sx, float sy, VkBuffer buf, VkDeviceSize off) {
    if (!CJ.unj) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = UNJ_SLOTS * 64u,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                               VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo inf;
        if (vmaCreateBuffer(vk_ctx()->vma, &bi, &ai, &CJ.unj, &CJ.unj_mem, &inf) != VK_SUCCESS) return CJ.unj = 0, 0;
        CJ.unj_map = inf.pMappedData;
    }
    uint32_t sl = __atomic_fetch_add(&CJ.unj_slot, 1, __ATOMIC_RELAXED) % UNJ_SLOTS;
    float v[16];
    for (int k = 0; k < 4; k++) v[k] = blk[12 + k] - sx * blk[24 + k], v[4 + k] = blk[16 + k] - sy * blk[24 + k];
    memcpy(v + 8, blk + 28, 32);
    v[10] = 0.0f, v[14] = 0.0f;
    memcpy(CJ.unj_map + (size_t)sl * 64, v, sizeof v);
    vmaFlushAllocation(vk_ctx()->vma, CJ.unj_mem, (VkDeviceSize)sl * 64, 64);
    VkBufferCopy r[2] = {{(VkDeviceSize)sl * 64, off + 0x30, 32}, {(VkDeviceSize)sl * 64 + 32, off + 0x70, 32}};
    vkCmdCopyBuffer(cb, CJ.unj, buf, 2, r);
    return 1;
}

// After the DLSS point, once in each command buffer of the frame: the snapshots of the blocks that took an offset are
// written back without it, so the effects drawn over DLSS's picture use the camera unjittered, as before the move.
static void cam_unjitter(VkExec *ex) {
    if (!cam_mode() || !dl_active() || !ended_at(ex)) return;
    static PlatMutex lk = PLAT_MUTEX_INIT;
    static VkCommandBuffer done[32];
    static int nd;
    static uint64_t done_frame = UINT64_MAX;
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    plat_mutex_lock(&lk);
    if (f != done_frame) done_frame = f, nd = 0;
    int dup = 0;
    for (int i = 0; i < nd && !dup; i++) dup = done[i] == ex->cb;
    if (!dup && nd < 32) done[nd++] = ex->cb;
    plat_mutex_unlock(&lk);
    if (dup) return;
    uint64_t blocks[CAMJ_BLOCKS];   // the blocks given an offset lately, newest first
    int n = 0;
    plat_mutex_lock(&CJ.lk);
    for (uint32_t k = 0, m = CJ.ngiven < CAMJ_GIVEN ? CJ.ngiven : CAMJ_GIVEN; k < m && n < CAMJ_BLOCKS; k++) {
        uint64_t blk = CJ.given[(CJ.ngiven - 1 - k) % CAMJ_GIVEN].blk;
        if (!in_list(blocks, n, blk)) blocks[n++] = blk;
    }
    plat_mutex_unlock(&CJ.lk);
    int any = 0;
    for (int i = 0; i < n; i++) {
        VkDescriptorBufferInfo bi;
        float sx, sy;
        const float *b = (const float *)vk_usnap_bytes(blocks[i], 0xb0);
        if (!b || !cam_offset(blocks[i], &sx, &sy) || !vk_usnap_find(blocks[i], 0xb0, UINT32_MAX, 4, &bi)) continue;
        if (!any) full_barrier(ex->cb);   // the scene's draws read the jittered rows until here
        any |= unj_put(ex->cb, b, sx, sy, bi.buffer, bi.offset);
    }
    if (any) full_barrier(ex->cb), ex->recorded += 3;
}

// The DLSS model (TOTK_DLSS_PRESET, live): default takes NVIDIA's model per mode (evaluate: K for DLAA, Quality and
// Balanced, M for Performance, L for Ultra Performance), 0 here. A letter a..m takes that model in every mode: k pins
// K, j is the other transformer model, which NVIDIA describes as slightly less ghosting at the cost of extra flicker, e
// the older CNN model, cheaper on slower RTX cards. The value is an NVSDK_NGX_DLSS_Hint_Render_Preset (1 A ... 13 M),
// read when a feature is created; a change recreates the features (preset_check).
static int preset_value(void) {
    const char *v = cfg_get("TOTK_DLSS_PRESET");
    int c = v && v[0] && !v[1] ? v[0] | 0x20 : 0;
    return c >= 'a' && c <= 'm' ? c - 'a' + 1 : 0;
}

// How strongly DLSS favours the current frame on characters and where they just were (TOTK_DLSS_CHAR_MASK, percent,
// live; 0 off). Where a character's vectors are the camera's only (dlaa_objmv = 0, or a draw the per-object pass
// skips), one that moves on its own drags a faint copy of itself through DLSS's history; the bias mask makes DLSS take
// less of the history there, at the cost of some of its anti-aliasing on those pixels.
static float char_bias(void) {
    const char *v = cfg_get("TOTK_DLSS_CHAR_MASK");
    long n = v && *v ? strtol(v, NULL, 10) : 65;
    float top = fsr_backend() ? 0.9f : 1.0f;   // FSR: below 1, which would take its history off those pixels entirely
    return n <= 0 ? 0.0f : n >= 100 ? top : (float)n / 100.0f < top ? (float)n / 100.0f : top;
}

// The quality setting DLSS is created with, from the scene's share of the output width.
static int perf_quality(uint32_t w, uint32_t ow) {
    if (w >= ow) return NGX_PERFQ_DLAA;
    double k = (double)w / ow;
    return k >= 0.66 ? 2 : k >= 0.57 ? 1 : k >= 0.49 ? 0 : 3;
}

// A target of the scene's shape (resolution.c's scene size, within 5 %; the dynamic resolution tiers keep it). In the
// inventory the game renders the items' icons as the slots fill in, each through a G-buffer and a light target of its
// own with a D32F depth, square (432x432 or 426x426 at a 3840x2160 scene) and with no wider G-buffer before it in the
// frame; DLSS armed on that, scaled it to the output and wrote it over the menu, so a weapon filled the screen on the
// frames an icon was drawn.
static int scene_shaped(const VkExecTarget *c) {
    unsigned o[2], s[2];
    res_sizes(o, s);
    uint64_t a = (uint64_t)c->width * s[1], b = (uint64_t)c->height * s[0];
    return a * 20 >= b * 19 && b * 20 >= a * 19;
}

// The camera FSR asks for (its depth handling and its disocclusion use them; DLSS does not): the near and far distances,
// the vertical field of view, and whether depth 1 is near and the far plane infinite. From the projection in rows 7-10
// of this frame's scene camera block (CAM_BYTES), rows of a row-major 4x4 with OpenGL clip depth as dlaa_mv.comp reads
// the view-projection: clip z = A z + B, clip w = s z with s = +-1 (row 10 is (0, 0, s, 0)), so the depth range's ends
// (ndc z = -1 and +1, depth 0 and 1) sit at z = B / (s ndc - A), and the field of view comes from row 8's
// 1 / tan(fov / 2). A frame whose block does not have that shape (or has no camera block) reuses the last camera that
// did: FSR's contexts are created with the depth flags, and the first run (1.4.3 at the title screen, RX 9070 XT) read
// 0.1 m to 1001 m, 45 degrees, depth not inverted, while later contexts of the dynamic resolution's other sizes got the
// defaults and inverted, infinite depth. fsr_context therefore compares the flags with the context's
// (vk_ffx_depth_matches) every frame and replaces a context made for the other convention. Before any camera was
// read the defaults are 0.1 m to 1000 m, 50 degrees, depth not inverted. The first read and the first miss are logged, each once.
static void cam_params(float *cn, float *cf, float *fov, int *inv, int *inf) {
    static struct { int ok; float cn, cf, fov; int inv, inf; } last = {0, 0.1f, 1000.0f, 0.8727f, 0, 0};
    *cn = last.cn, *cf = last.cf, *fov = last.fov, *inv = last.inv, *inf = last.inf;
    static int logged_ok, logged_miss;
    const float *p = D.cam_addr ? (const float *)vk_usnap_bytes(D.cam_addr + 7 * 16, 64) : NULL;
    const char *why = "no camera block";
    if (p) {
        const float *r8 = p + 4, *r9 = p + 8, *r10 = p + 12;
        double s = r10[2], A = r9[2], B = r9[3], f = fabs((double)r8[1]);
        double z0 = 0, z1 = 0;
        why = "not a perspective projection";
        if (fabs(fabs(s) - 1.0) < 1e-3 && fabs(r10[0]) < 1e-4 && fabs(r10[1]) < 1e-4 && fabs(r10[3]) < 1e-4 &&
            f > 0.05 && f < 20.0 && fabs(B) > 1e-9) {
            double d0 = -s - A, d1 = s - A;   // denominators at depth 0 (ndc -1) and depth 1 (ndc +1)
            z0 = fabs(d0) > 1e-9 ? fabs(B / d0) : INFINITY;
            z1 = fabs(d1) > 1e-9 ? fabs(B / d1) : INFINITY;
            double nz = fmin(z0, z1), fz = fmax(z0, z1);
            if (nz > 1e-4 && nz < 100.0 && fz > nz) {
                *inv = z1 < z0;
                *inf = !isfinite(fz) || fz > 1e7;
                *cn = (float)nz, *cf = *inf ? 1e30f : (float)fz, *fov = (float)(2.0 * atan(1.0 / f));
                last.ok = 1, last.cn = *cn, last.cf = *cf, last.fov = *fov, last.inv = *inv, last.inf = *inf;
                why = NULL;
            } else {
                why = "depth range out of bounds";
            }
        }
    }
    if (!why && !logged_ok) {
        logged_ok = 1;
        char fartxt[32];   // not "far": windows.h defines that as a macro
        if (*inf) snprintf(fartxt, sizeof fartxt, "infinite");
        else snprintf(fartxt, sizeof fartxt, "%.0f m", *cf);
        rt_log("fsr: camera from c4: near %.3f m, far %s, vertical fov %.1f degrees, depth %s", *cn, fartxt,
               *fov * 57.29578, *inv ? "inverted" : "not inverted");
    } else if (why && !logged_miss) {
        logged_miss = 1;
        rt_log("fsr: camera block not read (%s): %s", why, last.ok ? "the last camera read is kept" : "defaults");
    }
}

// The FSR context for this frame's scene, NULL when one cannot be made. A single context serves every scene size of the
// run: it is created with the dynamic resolution flag and a largest render size, and every dispatch names the render
// size of its own images (vk_ffx_create), so the game's dynamic resolution, a DLSS mode change or any other new scene
// size neither costs a context (a FSR 4 context holds hundreds of MiB and takes a while to create) nor throws FSR's
// history away. The largest render size is the largest scene seen for this output: FSR sizes its internal render-size
// images by it, so a scene that stays at 50 % of the output does not pay for 100 %, and a larger one later costs one
// new context, after which the maximum holds. The context is replaced, with a new history, when
//  - the output size changed, or a scene larger than the maximum appeared (vk_ffx_fits); or
//  - the Debug view was switched on or off (TODO(debug-view): a creation flag of FSR 3.1's Debug view); or
//  - the camera's depth convention, a creation flag, has differed for FFX_DEPTH_SETTLE frames in a row: the title
//    screen and the game project depth differently (cam_params). The maximum stays.
static void *fsr_context(uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, int inv, int inf, int debug_view) {
    void *c = D.fx.ctx;
    const char *why = NULL;
    if (c && !vk_ffx_fits(c, w, h, ow, oh)) {
        why = "the scene or output size outgrew it";
    } else if (c && !vk_ffx_debug_matches(c, debug_view)) {   // TODO(debug-view): a creation flag of FSR 3.1's Debug view
        why = "the Debug view was switched";
    } else if (c && !vk_ffx_depth_matches(c, inv, inf)) {
        if (++D.fx.diff >= FFX_DEPTH_SETTLE) why = "the depth convention changed";
    } else {
        D.fx.diff = 0;
    }
    if (why) {
        rt_log("fsr: %s (scene %ux%u, output %ux%u, inverted %d, infinite %d): new context", why, w, h, ow, oh, inv, inf);
        vkDeviceWaitIdle(vk_ctx()->device);   // earlier frames still use the context
        vk_ffx_release(c);
        c = D.fx.ctx = NULL;
    }
    if (!c) {
        uint32_t mw = w, mh = h;   // for a new output, this scene; for the same one, no smaller than before
        if (D.fx.ow == ow && D.fx.oh == oh) mw = mw > D.fx.mw ? mw : D.fx.mw, mh = mh > D.fx.mh ? mh : D.fx.mh;
        c = D.fx.ctx = vk_ffx_create(mw, mh, ow, oh, inv, inf, debug_view);
        D.fx.diff = 0;
        if (c) D.fx.ow = ow, D.fx.oh = oh, D.fx.mw = mw, D.fx.mh = mh, D.reset = 1;
    }
    return c;
}


// ---------------------------------------------------------------- Debug view (TODO(debug-view): remove after the tests)
// Part A: FSR 3.1's own Debug view (FFX_UPSCALE_FLAG_DRAW_DEBUG_VIEW at the dispatch, and the context made with
// FFX_UPSCALE_ENABLE_DEBUG_VISUALIZATION): FSR draws its internal surfaces over the upscaled picture. Part B: the inputs
// this project hands to FSR, one tile each, drawn over the upscaled picture by dlaa_view.comp after FSR's dispatch.
// Nothing here makes a tile up: an input that was not supplied is black and its label says so, and a label is published
// only for a debug picture that was recorded. The state is set from the Video tab of the menu (dlaa_debug.h).
static struct {
    int mode, color, view;           // atomics: the menu thread writes, evaluate reads
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipe;
    int ok;                          // -1 not built, 0 failed, 1 ready
    int seq;                         // seqlock over labels and n: odd while evaluate writes
    DlaaDebugLabel labels[16];
    int n;
    uint64_t stamp_ns;               // plat_now_ns when they were published
    int logged_mode, logged_color, logged_view;   // the last state logged
} V = {.ok = -1, .logged_mode = -1, .logged_color = -1, .logged_view = -1};

int dlaa_debug_mode(void) { return __atomic_load_n(&V.mode, __ATOMIC_RELAXED); }
int dlaa_debug_color(void) { return __atomic_load_n(&V.color, __ATOMIC_RELAXED); }
int dlaa_debug_view(void) { return __atomic_load_n(&V.view, __ATOMIC_RELAXED); }
void dlaa_debug_set(int mode, int color, int view) {
    __atomic_store_n(&V.mode, mode < 0 || mode > DLAA_DEBUG_BOTH ? 0 : mode, __ATOMIC_RELAXED);
    __atomic_store_n(&V.color, color < 0 || color > DLAA_DEBUG_COLOR_BOTH ? 0 : color, __ATOMIC_RELAXED);
    __atomic_store_n(&V.view, view < 0 || view >= DLAA_DEBUG_VIEWS ? 0 : view, __ATOMIC_RELAXED);
}
int dlaa_debug_available(void) { return vk_dlaa_fsr_on(); }

// For the menu's mask rows: 1 when an FSR context exists, and then whether it takes the Reactive and the T&C input.
// 0 (outputs untouched) before the first context, when nothing is known.
int vk_dlaa_fsr_inputs(int *reactive, int *tc) {
    if (!D.fx.ctx) return 0;
    *reactive = vk_ffx_uses_reactive(D.fx.ctx), *tc = vk_ffx_uses_transparency(D.fx.ctx);
    return 1;
}

int dlaa_debug_labels(DlaaDebugLabel *out, int max) {
    for (int tries = 0; tries < 4; tries++) {
        int s0 = __atomic_load_n(&V.seq, __ATOMIC_ACQUIRE);
        if (s0 & 1) continue;
        int n = V.n < max ? V.n : max;
        uint64_t at = V.stamp_ns;
        for (int i = 0; i < n; i++) out[i] = V.labels[i];
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&V.seq, __ATOMIC_RELAXED) != s0) continue;
        return at && plat_now_ns() - at < 250000000ull ? n : 0;   // not drawn for a while: nothing to label
    }
    return 0;
}

static void debug_publish(const DlaaDebugLabel *l, int n) {
    __atomic_fetch_add(&V.seq, 1, __ATOMIC_ACQ_REL);
    for (int i = 0; i < n; i++) V.labels[i] = l[i];
    V.n = n, V.stamp_ns = plat_now_ns();
    __atomic_fetch_add(&V.seq, 1, __ATOMIC_RELEASE);
}

// FSR 3.1 has the Debug view; FSR 4 (a GPU that offers it) has no such thing.
static int debug_fsr_v3(void) { return !strncmp(vk_ffx_version(), "FSR 3.", 6); }

// The labels of FSR's Debug view, as the schema of the reference shows it: three tiles in the top row, three in the bottom
// row, the upscaled frame in the band between. The tile rectangles are fractions of the picture; the real ones are
// checked against the first screenshot (docs/fsr-debug-view.md of the plan).
// with_frame 0: the band between the rows is taken by the inputs (mode DLAA_DEBUG_BOTH).
static int debug_labels_a(DlaaDebugLabel *l, int with_frame) {
    static const struct { const char *name; float x, y; } t[] = {
        {"Dilated Motion Vectors", 0.0f / 3, 0.0f}, {"Protected Areas", 1.0f / 3, 0.0f},
        {"Dilated Depth", 2.0f / 3, 0.0f},          {"Disocclusion mask", 0.0f / 3, 2.0f / 3},
        {"Reactiveness", 1.0f / 3, 2.0f / 3},       {"Detail Protection Takedown", 2.0f / 3, 2.0f / 3}};
    int n = 0;
    for (int i = 0; i < 6; i++) l[n++] = (DlaaDebugLabel){t[i].name, t[i].x, t[i].y, 1.0f / 3, 1.0f / 3};
    if (with_frame) l[n++] = (DlaaDebugLabel){"Upscaled frame", 0.0f, 1.0f / 3, 1.0f, 1.0f / 3};
    return n;
}

enum { DV_REACTIVE, DV_TRANSP, DV_MV, DV_DEPTH, DV_COLOR };
static const char *const dv_names[] = {"Reactive mask (input)", "T&C mask (input)", "Motion vectors (input)",
                                       "Depth buffer (input)", "Color buffer (input)"};
static const char *const dv_names_none[] = {"Reactive mask (input): not supplied", "T&C mask (input): not supplied"};

struct DvTile {
    float x, y, w, h;   // fractions of the picture
    int kind, split;    // dlaa_view.comp
};

// The tiles of the inputs view (mode DLAA_DEBUG_INPUTS: the whole picture, 2 x 2; DLAA_DEBUG_BOTH: the band between
// FSR's rows, four in a row; a single view takes the whole area) and their labels (a tile cut in two has two). have[kind]: the input was supplied to FSR.
static int debug_layout_b(int mode, int color, int view, const int have[4], struct DvTile *tile, DlaaDebugLabel *l,
                          int *nl) {
    float ax = 0, ay = 0, aw = 1, ah = 1;
    int cols = 2, rows = 2;
    if (mode == DLAA_DEBUG_BOTH) ay = 1.0f / 3, ah = 1.0f / 3, cols = 4, rows = 1;
    int nt = 0;
    *nl = 0;
    if (color == DLAA_DEBUG_COLOR_ONLY) {
        tile[nt++] = (struct DvTile){ax, ay, aw, ah, DV_COLOR, 1};
        l[(*nl)++] = (DlaaDebugLabel){dv_names[DV_COLOR], ax, ay, aw, ah};
        return nt;
    }
    // view: one buffer over the whole area, or the grid of all four
    int first = view > 0 ? view - 1 : 0, last = view > 0 ? view - 1 : 3;
    if (view > 0) cols = rows = 1;
    for (int k = first; k <= last; k++) {
        int c = view > 0 ? 0 : k;
        float x = ax + aw * (c % cols) / cols, y = ay + ah * (c / cols) / rows, w = aw / cols, h = ah / rows;
        int split = color == DLAA_DEBUG_COLOR_BOTH ? 2 : 0;
        tile[nt++] = (struct DvTile){x, y, w, h, k, split};
        const char *name = have[k] ? dv_names[k] : dv_names_none[k];   // only the two masks can be missing
        if (split) {
            l[(*nl)++] = (DlaaDebugLabel){name, x, y, w / 2, h};
            l[(*nl)++] = (DlaaDebugLabel){dv_names[DV_COLOR], x + w / 2, y, w / 2, h};
        } else {
            l[(*nl)++] = (DlaaDebugLabel){name, x, y, w, h};
        }
    }
    return nt;
}

static int debug_view_init(void) {
    if (V.ok >= 0) return V.ok;
    V.ok = 0;
    const VkCtx *c = vk_ctx();
    VkDescriptorSetLayoutBinding b[6];
    for (uint32_t i = 0; i < 6; i++)
        b[i] = (VkDescriptorSetLayoutBinding){i, i < 5 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                              1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 6, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 48};
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof dlaa_view_spv,
                                   .pCode = dlaa_view_spv};
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateDescriptorSetLayout(c->device, &dci, NULL, &V.dsl) != VK_SUCCESS) goto fail;
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &V.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vkCreatePipelineLayout(c->device, &li, NULL, &V.layout) != VK_SUCCESS ||
        vkCreateShaderModule(c->device, &mi, NULL, &m) != VK_SUCCESS)
        goto fail;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = V.layout};
    VkResult r = vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &ci, NULL, &V.pipe);
    vkDestroyShaderModule(c->device, m, NULL);
    if (r != VK_SUCCESS) goto fail;
    return V.ok = 1;
fail:
    rt_log("dlaa: the Debug view's inputs pass could not be set up: no inputs view");
    return 0;
}

// Draws the inputs view into e->out (after FSR's dispatch, before the result is copied on) and publishes its labels,
// together with FSR's own (labels_a, n_a) where both parts are on. mask_view, tc_view: the Reactive and T&C masks handed to FSR (NULL: none).
static void debug_inputs(VkCommandBuffer cb, struct Size *e, VkImageView cv, VkImageView zv, VkImageView mask_view,
                         VkImageView tc_view, int mode, int color, int view, DlaaDebugLabel *labels_a, int n_a, float cn, float cf,
                         int inv, int inf) {
    if (!D.mv_samp || debug_view_init() <= 0) return;
    int have[4] = {mask_view != VK_NULL_HANDLE, tc_view != VK_NULL_HANDLE, 1, 1};
    struct DvTile tile[4];
    DlaaDebugLabel lab[16];
    int nl = 0, nt = debug_layout_b(mode, color, view, have, tile, lab, &nl);
    // the stand-in where an input was not supplied is never read (the shader draws black for present = 0)
    VkImageView rv = mask_view ? mask_view : e->mask_view;
    VkDescriptorImageInfo ri = {D.mv_samp, rv, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ti = {D.mv_samp, tc_view ? tc_view : rv, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo mi = {D.mv_samp, e->mv_view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo zi = {D.mv_samp, zv, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ci = {D.mv_samp, cv, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo oi = {VK_NULL_HANDLE, e->out_view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr[6];
    const VkDescriptorImageInfo *info[6] = {&ri, &ti, &mi, &zi, &ci, &oi};
    for (uint32_t i = 0; i < 6; i++)
        wr[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1,
                                       .descriptorType = i < 5 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                               : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                       .pImageInfo = info[i]};
    full_barrier(cb);   // FSR's output is complete, the inputs are as they were
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, V.pipe);
    rec_push(vk_pipeline_push_fn(), cb, VK_PIPELINE_BIND_POINT_COMPUTE, V.layout, 0, 6, wr);
    if (!(cn > 0)) cn = 0.1f;
    for (int i = 0; i < nt; i++) {
        int x0 = (int)(tile[i].x * e->ow + 0.5f), y0 = (int)(tile[i].y * e->oh + 0.5f);
        int x1 = (int)((tile[i].x + tile[i].w) * e->ow + 0.5f), y1 = (int)((tile[i].y + tile[i].h) * e->oh + 0.5f);
        int present = tile[i].kind < 2 ? have[tile[i].kind] : 1;
        int pc[12] = {x0, y0, x1 - x0, y1 - y0, tile[i].kind, tile[i].split, present, inv};
        memcpy(&pc[8], &cn, 4), memcpy(&pc[9], &cf, 4);
        pc[10] = inf, pc[11] = 0;
        vkCmdPushConstants(cb, V.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
        vkCmdDispatch(cb, (uint32_t)(x1 - x0 + 7) / 8, (uint32_t)(y1 - y0 + 7) / 8, 1);
    }
    full_barrier(cb);
    DlaaDebugLabel all[16];
    int n = 0;
    for (int i = 0; i < n_a && n < 16; i++) all[n++] = labels_a[i];
    for (int i = 0; i < nl && n < 16; i++) all[n++] = lab[i];
    debug_publish(all, n);
}

// dst: the target DLSS's picture goes to, NULL for the light target itself (DLAA in place).
static void evaluate(VkExec *ex, const VkExecTarget *dst) {
    const VkExecTarget *t = &D.color, *z = &D.depth;
    if (!dst) dst = t;
    uint32_t w = t->width, h = t->height, ow = dst->width, oh = dst->height;
    VkCommandBuffer cb = ex->cb;
    vk_exec_barrier(ex);   // what drew the scene is done (no pass is open here)
    if (D.preset_dirty) {   // another model: features are created with it, so every size gets a new one
        for (size_t i = 0; i < DLSS_SIZES; i++)
            if (D.sizes[i].out) free_size(&D.sizes[i]);
        D.last = NULL, D.preset_dirty = 0;
    }
    struct Size *e = size_for(cb, w, h, ow, oh);
    if (!e) return dl_fail("work image creation", 0);
    int fsr = fsr_backend();
    if (e != D.last) {
        e->chars_ok = 0;   // another size's character history is from another moment
        // A DLSS feature belongs to one scene size, so DLSS starts a new history here; FSR's one context takes the new
        // render size at its dispatch and keeps its history (a target the game made anew still resets it below).
        if (!fsr) D.reset = 1, D.why[0]++;
    }
    // FSR is handed whole images, not views: the light target and the depth must be their image's first level and layer
    if (fsr && (t->level || t->base_layer || z->level || z->base_layer))
        return dl_fail("FSR input (the scene targets are not level 0, layer 0 of their images)", 0);
    if (!fsr && !D.params && !NGX_OK(N.alloc_params(&D.params))) return dl_fail("parameter allocation", 0);
    NgxParam *p = D.params;
    VkImageView zv = vk_exec_target_view(z->img, z->format, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT, z->level,
                                         z->base_layer, 1, 0);
    float jx = D.jit_used ? D.ux : 0.0f, jy = D.jit_used ? D.uy : 0.0f;
    static int no_mv = -1;
    if (no_mv < 0) no_mv = !rt_knob("DLAA_MV", "1");   // TOTK_DLAA_MV=0: zero motion (test)
    int want_mask = reactive_wanted();
    unsigned masks = 0;   // the masks mv_pass wrote (FSRM_DEST_* bits)
    FsrMaskPlan plan;
    fsrmask_plan(&plan, fsr, char_bias(), want_mask, tc_wanted());
    int mv_good = !no_mv && mv_pass(ex, e, zv, jx, jy, &plan, &masks);   // the vectors the residual pass follows
    if (!mv_good) {
        VkClearColorValue zero = {{0, 0, 0, 0}};
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, e->mv, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
        full_barrier(cb);
        if (!no_mv) D.reset = 1, D.why[1]++;   // no camera: the history cannot be moved along
    }
    VkImageView cv = vk_exec_target_view(t->img, t->format, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, t->level,
                                         t->base_layer, 1, 0);
    struct Snap *mk = D.mv_samp && want_mask ? mask_pass(cb, cv, w, h) : NULL;
    // Method 6 (fsr_mask_resid.c): the temporal residual, after the final motion vectors; merged into the T&C image
    VkImageView resid_map = VK_NULL_HANDLE, sem_map = VK_NULL_HANDLE;
    if (fsr && mv_good) {   // Method 8 (fsr_mask_sem.c): the semantic coverage, merged into the mask images by the larger value
        FsrSemFrame sf = {.cb = cb, .w = w, .h = h, .mask_view = e->mask_view, .tc_view = e->tc_view, .masks_in = masks};
        masks |= fsrsem_run(&sf, &sem_map);
    }
    if (fsr && mv_good) {
        const VkExecTarget *gi = &D.ids;
        int gi_ok = D.ids_ok && gi->image && gi->width == w && gi->height == h && !gi->is3d;
        FsrResidFrame rf = {.cb = cb, .w = w, .h = h, .frame = D.evals + 1, .color = cv, .mv = e->mv_view,
                            .ids = gi_ok ? vk_exec_target_view(gi->img, gi->format, VK_IMAGE_VIEW_TYPE_2D,
                                                               VK_IMAGE_ASPECT_COLOR_BIT, gi->level, gi->base_layer, 1, 0)
                                         : VK_NULL_HANDLE,
                            .tc = e->tc, .tc_view = e->tc_view, .masks_in = masks, .take_tc = tc_wanted(),
                            .jx = jx, .jy = jy, .reset = D.reset};
        masks |= fsrresid_run(&rf, &resid_map);
    }
    int timed = T.on > 0 && T.used[T.slot];   // mv_pass began this frame's slot
    if (timed) times_mark(cb, T_DL0);
    uint64_t c0 = timed ? kern_now_ns() : 0;
    rec_drain();   // NGX and FSR record into the command buffer themselves: the recorder thread must have made every call so far
    if (timed) T.cpu_drain += kern_now_ns() - c0;
    // The time since the previous evaluation, which DLSS and FSR weigh their history by; 60 fps before the first and
    // after a gap (a pause, a load), where no history carries over anyway.
    uint64_t now = plat_now_ns();
    double dt = D.last_eval_ns ? (now - D.last_eval_ns) / 1e6 : 0;
    D.last_eval_ns = now;
    float dt_ms = dt > 0 && dt < 100 ? (float)dt : 16.67f;
    if (fsr) {
        float cn, cf, fov;
        int inv, inf;
        cam_params(&cn, &cf, &fov, &inv, &inf);
        // TODO(debug-view): the Debug view (part A needs FSR 3.1: FSR 4 has none) and the inputs view (part B)
        int dm = dlaa_debug_mode(), dc = dlaa_debug_color(), dv = dlaa_debug_view();
        int dbg_a = (dm == DLAA_DEBUG_FSR || dm == DLAA_DEBUG_BOTH) && debug_fsr_v3();
        int dbg_b = dm == DLAA_DEBUG_INPUTS || dm == DLAA_DEBUG_BOTH;
        if (dm != V.logged_mode || dc != V.logged_color || dv != V.logged_view) {
            V.logged_mode = dm, V.logged_color = dc, V.logged_view = dv;
            rt_log("dlaa: debug view mode %d, color %d, view %d (FSR Debug view %s, inputs view %s)", dm, dc, dv,
                   dbg_a ? "on" : (dm == DLAA_DEBUG_FSR || dm == DLAA_DEBUG_BOTH) ? "needs FSR 3.1: off" : "off",
                   dbg_b ? "on" : "off");
        }
        void *fx = fsr_context(w, h, ow, oh, inv, inf, dbg_a);   // a new one starts a new history (D.reset)
        if (!fx) return dl_fail("FSR context creation", 0);
        if (D.last_color != t->image) D.reset = 1, D.why[2]++, D.last_color = t->image;
        // FSR sharpens its own output (fsr_sharpness; the FSR 1 present pass has a sharpness of its own): the game's
        // sharpening is part of its FXAA pass, which FSR's frames go without (vk_dlaa_skip_draw).
        int sharp = cfg_int("TOTK_FSR_SHARPNESS");
        sharp = sharp < 0 ? 0 : sharp > 100 ? 100 : sharp;
        // The same bias mask DLSS would get, as FSR's reactive mask: how much to favour this frame's colour
        VkFfxDispatch fd = {.color = {t->image, t->format, w, h}, .depth = {z->image, z->format, w, h},
                            .mv = {e->mv, VK_FORMAT_R16G16_SFLOAT, w, h},
                            .out = {e->out, VK_FORMAT_R16G16B16A16_SFLOAT, ow, oh},
                            .jx = jx, .jy = jy, .dt_ms = dt_ms, .cam_near = cn, .cam_far = cf, .fov_y = fov,
                            .sharpness = dbg_a ? 0.0f : (float)sharp / 100.0f,   // the Debug view is read unsharpened
                            .reset = D.reset, .debug_view = dbg_a};
        // Reactive mask: e->mask, T&C mask: e->tc, each only where mv_pass wrote it from at least one source that is on
        // (fsr_mask.h). A mask with no source this frame is not supplied: fd stays empty there and vk_ffx_dispatch hands
        // FSR nothing (docs/dlaa.md, "Rule: no stand-ins"). The T&C image is its own, never a copy of the Reactive one.
        if (masks & FSRM_DEST_REACTIVE) fd.reactive = (VkFfxImage){e->mask, VK_FORMAT_R8_UNORM, w, h};
        if (masks & FSRM_DEST_TC) fd.transparency = (VkFfxImage){e->tc, VK_FORMAT_R8_UNORM, w, h};
        static unsigned logged_masks = ~0u;
        if (masks != logged_masks) {
            logged_masks = masks;
            rt_log("fsr: masks given: reactive %s, transparency and composition %s (sources on: reactive %s, T&C %s; the "
                   "context takes reactive %s, T&C %s)",
                   masks & FSRM_DEST_REACTIVE ? "yes" : "not supplied", masks & FSRM_DEST_TC ? "yes" : "not supplied",
                   plan.classes_dests & FSRM_DEST_REACTIVE || plan.alpha_dests & FSRM_DEST_REACTIVE ||
                           plan.light_dests & FSRM_DEST_REACTIVE || plan.sem_dests & FSRM_DEST_REACTIVE ? "yes" : "none",
                   plan.classes_dests & FSRM_DEST_TC || plan.alpha_dests & FSRM_DEST_TC || plan.sem_dests & FSRM_DEST_TC ? "yes" : "none",
                   vk_ffx_uses_reactive(fx) ? "yes" : "no", vk_ffx_uses_transparency(fx) ? "yes" : "no");
        }
        c0 = timed ? kern_now_ns() : 0;
        int ok = vk_ffx_dispatch(fx, cb, &fd);
        if (timed) T.cpu_ngx += kern_now_ns() - c0;
        if (!ok) return dl_fail("FSR dispatch", 0);
        if (dbg_a || dbg_b) {   // TODO(debug-view)
            DlaaDebugLabel la[8];
            int na = dbg_a ? debug_labels_a(la, dm != DLAA_DEBUG_BOTH) : 0;
            if (dbg_b) {
                VkImageView rv = masks & FSRM_DEST_REACTIVE ? e->mask_view : VK_NULL_HANDLE;
                if (!vk_ffx_uses_reactive(fx)) rv = VK_NULL_HANDLE;   // the context does not take it: not supplied
                VkImageView tv = masks & FSRM_DEST_TC && vk_ffx_uses_transparency(fx) ? e->tc_view : VK_NULL_HANDLE;
                if (sem_map) tv = sem_map;   // the coverage view of method 8 (TOTK_FSR_SEM_VIEW): shown in the T&C tile, not given to FSR
                if (resid_map) {             // the two map views share the T&C tile: the residual map wins, and the log says so
                    static int said;
                    if (sem_map && !said) said = 1, rt_log("fsr: the residual map and the semantic coverage map are both on: the T&C tile shows the residual map");
                    tv = resid_map;
                }   // the residual map view (TOTK_FSR_RESID_VIEW): shown in the T&C tile, not given to FSR
                debug_inputs(cb, e, cv, zv, rv, tv,
                             dbg_a ? dm : DLAA_DEBUG_INPUTS, dc, dv, la, na,
                             cn, cf, inv, inf);
            } else {
                debug_publish(la, na);   // FSR drew its Debug view on its own
            }
        }
        goto upscaled;   // the copy of the result and what follows are the same as DLSS's
    }
    if (!e->feat) {
        p_setu(p, "CreationNodeMask", 1);
        p_setu(p, "VisibilityNodeMask", 1);
        p_setu(p, "Width", w);
        p_setu(p, "Height", h);
        p_setu(p, "OutWidth", ow);
        p_setu(p, "OutHeight", oh);
        p_seti(p, "PerfQualityValue", perf_quality(w, ow));
        // IsHDR | MVLowRes: linear scene light, motion vectors at the render size, no exposure texture; AutoExposure
        // (1 << 6) unless dlss_fixed_exposure. With AutoExposure DLSS estimates the exposure from each frame itself, and
        // in the Depths, where the whole scene is dark, the estimate moved with the camera; distant blocks under uniform
        // fog came out up to 0.7 levels (of 255) darker or brighter for a frame, where the game's own picture held one
        // value (a 64x64 patch at 30.79 without DLAA read 30.09-30.79 frame to frame with AutoExposure and 30.4-30.7,
        // steady, without it). Without it DLSS takes the exposure as 1.
        p_seti(p, "DLSS.Feature.Create.Flags", (1 << 0) | (1 << 1) | (D.fixed_exposure ? 0 : 1 << 6));
        p_seti(p, "DLSS.Enable.Output.Subrects", 0);
        // The model per mode (NVSDK_NGX_DLSS_Hint_Render_Preset: 1 A ... 11 K, 12 L, 13 M), as NVIDIA recommends for
        // DLSS 4.5 (310.x): K (transformer) for DLAA, Quality and Balanced, M for Performance, L for Ultra Performance.
        // M and L cost more on cards without FP8 (RTX 20/30). dlss_preset (D.preset, preset_check) takes one model for
        // every mode instead.
        int pk = D.preset ? D.preset : 11, pm = D.preset ? D.preset : 13, pl = D.preset ? D.preset : 12;
        p_setu(p, "DLSS.Hint.Render.Preset.DLAA", (unsigned)pk);
        p_setu(p, "DLSS.Hint.Render.Preset.UltraQuality", (unsigned)pk);
        p_setu(p, "DLSS.Hint.Render.Preset.Quality", (unsigned)pk);
        p_setu(p, "DLSS.Hint.Render.Preset.Balanced", (unsigned)pk);
        p_setu(p, "DLSS.Hint.Render.Preset.Performance", (unsigned)pm);
        p_setu(p, "DLSS.Hint.Render.Preset.UltraPerformance", (unsigned)pl);
        NgxResult r = N.create(cb, NGX_FEATURE_SUPERSAMPLING, p, &e->feat);
        if (!NGX_OK(r) || !e->feat) return dl_fail("DLSS feature creation", r);
        D.reset = 1;
        int q = perf_quality(w, ow), pr = q == 0 ? pm : q == 3 ? pl : pk;
        rt_log("dlaa: DLSS feature created at %ux%u -> %ux%u, quality value %d, preset %c (scene format %d, depth format "
               "%d)", w, h, ow, oh, q, 'A' + pr - 1, (int)t->format, (int)z->format);
    }
    if (D.last_color != t->image) D.reset = 1, D.why[2]++, D.last_color = t->image;
    NgxResourceVK rc = res_image(cv, t->image, t->format, w, h, VK_IMAGE_ASPECT_COLOR_BIT, 0);
    NgxResourceVK ro = res_image(e->out_view, e->out, VK_FORMAT_R16G16B16A16_SFLOAT, ow, oh, VK_IMAGE_ASPECT_COLOR_BIT, 1);
    NgxResourceVK rz = res_image(zv, z->image, z->format, w, h, VK_IMAGE_ASPECT_DEPTH_BIT, 0);
    NgxResourceVK rm = res_image(e->mv_view, e->mv, VK_FORMAT_R16G16_SFLOAT, w, h, VK_IMAGE_ASPECT_COLOR_BIT, 0);
    p_setp(p, "Color", &rc);
    p_setp(p, "Output", &ro);
    p_setp(p, "Depth", &rz);
    p_setp(p, "MotionVectors", &rm);
    p_setf(p, "Jitter.Offset.X", jx);
    p_setf(p, "Jitter.Offset.Y", jy);
    p_setf(p, "Sharpness", 0.0f);
    p_seti(p, "Reset", D.reset);
    // One bias mask: the reactive one (TOTK_DLSS_REACTIVE, a test) where it ran, else the characters' (mv_pass), else
    // none. The parameter object is reused, so it is cleared explicitly.
    NgxResourceVK rk = mk ? res_image(mk->mask_view, mk->mask, VK_FORMAT_R8_UNORM, w, h, VK_IMAGE_ASPECT_COLOR_BIT, 0)
                          : res_image(e->mask_view, e->mask, VK_FORMAT_R8_UNORM, w, h, VK_IMAGE_ASPECT_COLOR_BIT, 0);
    p_setp(p, "DLSS.Input.Bias.Current.Color.Mask", mk || masks & FSRM_DEST_REACTIVE ? (void *)&rk : NULL);
    p_setu(p, "DLSS.Input.Bias.Current.Color.Subrect.Base.X", 0);
    p_setu(p, "DLSS.Input.Bias.Current.Color.Subrect.Base.Y", 0);
    p_setf(p, "MV.Scale.X", 1.0f);
    p_setf(p, "MV.Scale.Y", 1.0f);
    p_setu(p, "DLSS.Render.Subrect.Dimensions.Width", w);
    p_setu(p, "DLSS.Render.Subrect.Dimensions.Height", h);
    p_setf(p, "DLSS.Pre.Exposure", 1.0f);
    p_setf(p, "DLSS.Exposure.Scale", 1.0f);
    p_setf(p, "FrameTimeDeltaInMsec", dt_ms);
    c0 = timed ? kern_now_ns() : 0;
    NgxResult r = N.evaluate(cb, e->feat, p, NULL);
    if (timed) T.cpu_ngx += kern_now_ns() - c0;
    if (!NGX_OK(r)) return dl_fail("DLSS evaluation", r);
upscaled:
    if (timed) times_mark(cb, T_DL1);   // through the recorder, after NGX's or FSR's own commands
    D.reset = 0;
    D.last = e, e->used = D.evals + 1;
    full_barrier(cb);
    vk_mvcheck_output(cb, e->out, ow, oh);   // TOTK_MV_CHECK (test)
    // the result into the scene target (DLAA: the bloom, the post passes and the HUD read it and draw over it) or into
    // the scaling pass's target (the HUD draws over it)
    VkImageBlit b = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                     .srcOffsets = {{0, 0, 0}, {(int32_t)ow, (int32_t)oh, 1}},
                     .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, dst->level, dst->base_layer, 1},
                     .dstOffsets = {{0, 0, 0}, {(int32_t)ow, (int32_t)oh, 1}}};
    // TOTK_DLAA_MVDEBUG=1 (test): the motion vectors in place of the picture, x in red and y in green, render pixels
    // as scene light (the post passes still run over them)
    static int mvdebug = -1;
    if (mvdebug < 0) mvdebug = rt_knob("DLAA_MVDEBUG", "0");
    static int maskdebug = -1;
    if (maskdebug < 0) maskdebug = rt_knob("DLAA_MASKDEBUG", "0");
    if (mvdebug || (maskdebug && mk)) b.srcOffsets[1] = (VkOffset3D){(int32_t)w, (int32_t)h, 1};
    vkCmdBlitImage(cb, mvdebug ? e->mv : maskdebug && mk ? mk->mask : e->out, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &b,
                   VK_FILTER_NEAREST);
    full_barrier(cb);
    if (dst != t) vk_dlaa_swap_img = t->img, vk_dlaa_swap_view = e->out_view;   // the scaling draw reads DLSS's picture
    ex->recorded += 4;
    vk_exec_draw_new_cb(ex);   // NGX bound pipelines and descriptor sets of its own: the next draw binds everything again
    D.jdepth = z->image;
    next_jitter(w, ow);
    // The render resolution the upscaler gets is the size of the light target the game drew (w x h); resolution.c only asks
    // for a nominal scene size, and the game's own setup has made the targets smaller than it by up to 7 pixels a side
    // (docs/dlaa.md, "Render resolution"). Logged when either size changes, with the Mipmap bias worked out from each.
    static uint32_t seen_size[4];
    if (w != seen_size[0] || h != seen_size[1] || ow != seen_size[2] || oh != seen_size[3]) {
        seen_size[0] = w, seen_size[1] = h, seen_size[2] = ow, seen_size[3] = oh;
        unsigned no[2], ns[2];
        res_sizes(no, ns);
        double k = (double)w / ow;
        double from_render = log2(k > 1.0 ? 1.0 : k) - (fsr ? 1.0 : 0.0);
        rt_log("dlaa: render resolution %ux%u for presentation resolution %ux%u (ratio %.4f x %.4f); nominal scene %ux%u%s; "
               "mipmap bias %.3f from the nominal scene, %.3f from the render resolution",
               w, h, ow, oh, (double)ow / w, (double)oh / h, ns[0], ns[1],
               w == ns[0] && h == ns[1] ? " (the same)" : " (differs)",
               (double)(fsr ? res_fsr_lod_bias() : res_dlss_lod_bias()), from_render);
    }
    cam_unjitter(ex);
    if (++D.evals == 1 || D.evals == 300 || D.evals % 3600 == 0)   // 300: one early line with the frames counted
        rt_log("dlaa: %llu frames anti-aliased (scene %ux%u, output %ux%u; %llu before the effects, %llu frames without the "
               "DLAA point, %llu with camera motion, %llu with the characters' mask, %llu without a camera, %llu jitter "
               "holds; resets: %llu size, %llu camera, %llu target; reactive mask %llu, without its copy %llu)",
               (unsigned long long)D.evals, w, h, ow, oh, (unsigned long long)D.fx_frames, (unsigned long long)D.frames_missed,
               (unsigned long long)D.mv_frames, (unsigned long long)D.masked, (unsigned long long)D.mv_none,
               (unsigned long long)D.holds, (unsigned long long)D.why[0], (unsigned long long)D.why[1],
               (unsigned long long)D.why[2], (unsigned long long)R.made, (unsigned long long)R.missed);
}

// More than half the scene size resolution.c set, on each side (the dynamic resolution tiers go down to 80 %). Around
// the quick weapon menu the only G-buffer before the scene's end is at times the half-size one (1920x1080 at a
// 3840x2160 scene), and the half-size RGBA16F effects target with its D32F depth armed; DLSS scaled the effects to the
// output in place of the scene, which showed dark and blurred for that frame.
static int scene_large(const VkExecTarget *c) {
    unsigned o[2], s[2];
    res_sizes(o, s);
    return c->width * 2 > s[0] && c->height * 2 > s[1];
}

static int scene_color(VkFormat f) {
    return f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || f == VK_FORMAT_R16G16B16A16_SFLOAT;
}

// A scene DLAA may run on: DLAA_SCENE_MIN_W wide at least, and at least a quarter of the output's width, below which
// no mode scales (Ultra Performance renders a third, the game's dynamic resolution a little less). At a 3440x1440
// output a 387x288 G-buffer and light target (seen while loading, 1.4.3) armed the frame and FSR scaled it ninefold
// into the output.
static int scene_wide(uint32_t w) {
    unsigned o[2], s[2];
    res_sizes(o, s);
    return w >= DLAA_SCENE_MIN_W && (uint64_t)w * 4 >= o[0];
}

// The bloom chain's first pass: at most a quarter of the scene's width, into level 0 of a scene colour target. At some
// views (seen in the yard of Lookout Landing) the game draws a full-screen pass without depth into the light target,
// then a half-size scene colour target and its mips, and only then the light target with the scene depth. Level 1 of
// those mips is a quarter of the scene's width; taken for the bloom it ended the scene before anything was armed, DLSS
// skipped those frames, and the picture flickered between anti-aliased frames and plain ones as the view changed.
// The pass also has the scene's shape (resolution.c's scene size, within 5 %) and no depth. In rain by a waterfall the
// game drew two transparents into the light target with the scene depth before its sky lookups (25x25 and 256x256
// RGBA16F) and its quarter-size particles (960x540 RGBA16F with a depth of their own), which then ended the armed
// scene: DLSS ran before the mist and most transparents, which were drawn over its picture unprocessed, on runs of
// frames, and the mist in the distance darkened or brightened for a frame wherever a frame in between came out whole.
static int bloom_start(const VkExec *ex, uint32_t scene_w) {
    const VkExecTarget *c = &ex->color[0];
    if (!ex->pass_w || ex->pass_w * 4 > scene_w || !c->image || !scene_color(c->format) || c->level || ex->depth.image)
        return 0;
    unsigned o[2], s[2];
    res_sizes(o, s);
    uint64_t a = (uint64_t)ex->pass_w * s[1], b = (uint64_t)ex->pass_h * s[0];
    return a * 20 >= b * 19 && b * 20 >= a * 19;
}

// The light target is one of the G-buffer's targets (the emissive surfaces go into it there), the only one of a scene
// colour format and the depth's size. NULL when that is not so.
static void gbuf_light(const VkExec *ex) {
    const VkExecTarget *z = &ex->depth, *l = NULL;
    for (uint32_t i = 0; i < ex->pass_ncolor && i < 8; i++) {
        const VkExecTarget *t = &ex->color[i];
        if (!t->image || !scene_color(t->format) || t->width != z->width || t->height != z->height || t->level ||
            t->samples > 1 || t->is3d)
            continue;
        if (l) return (void)(D.glight = VK_NULL_HANDLE);
        l = t;
    }
    D.glight = l ? l->image : VK_NULL_HANDLE, D.glight_z = *z, D.light_z = VK_NULL_HANDLE;
}

// DLAA (the scene as wide as the output) runs on the solid scene alone, before the effects. Measured in a shrine and
// in the yard of Lookout Landing (3840x2160, frame dumps and a log of the passes into the light target): after the
// G-buffer the deferred lighting draws into the light target with a D16 depth of its own, and from there on every draw
// into the light target blends: in the shrine a fog layer with the scene depth, the volumetric fog drawn at half size
// and blended over the whole picture by a full-screen draw without depth (79 % of the pixels change), and the dust with
// the scene depth (dots of 1-3 pixels and soft discs); in the yard the field's effects composite without depth, then
// the particles with the scene depth; with an ability's targeting view open, the highlight of the objects it can take,
// with a D16 depth of its own, another one than the lighting's. Run at the bloom, DLSS took the dust and the fog in
// with the motion of the walls behind them and no jitter of their own, and wiped out the smallest motes. So the first
// pass into the light target after the lighting runs DLSS before it, and the effects are drawn over its picture without
// jitter, as the game draws them without DLSS. The lighting is the first pass into the light target with a D16 depth
// after the G-buffer, and its depth tells the lighting from the effects: the order of the effects changes from frame
// to frame (the yard's half-size effects pass is there in some frames only; the ability highlight comes before the
// fog layer in some frames and after it in others), and every rule that waited for one of them, or took any D16 pass
// for the lighting, ran DLSS before some effects in one frame and after them in the next, and the picture flickered.
// The point is also taken only where it held for FX_STEADY frames in a row with nothing of the scene drawn after it
// (fx_watch: a G-buffer pass, or the lighting's depth into the light target again, up to the bloom): a frame that
// breaks it puts DLSS back at the bloom until it holds again, so a frame the rule does not fit changes the picture at
// most once a second instead of from frame to frame.
// dlaa_effects_after = 0 (the Screen tab, read each frame): DLSS at the bloom, effects included.
#define FX_STEADY 60u

static int effects_point(const VkExec *ex) {
    const VkExecTarget *c = &ex->color[0], *z = &ex->depth;
    if (!D.fx_on || D.fx_bad || !D.glight || D.ended || ex->pass_ncolor != 1 || c->image != D.glight || c->level) return 0;
    if (!D.light_z) {
        if (z->image && z->format == VK_FORMAT_D16_UNORM) D.light_z = z->image;
        return 0;
    }
    if (z->image == D.light_z) return 0;
    unsigned o[2], s[2];
    res_sizes(o, s);
    if (c->width < o[0] || !scene_shaped(c) || !scene_large(c)) return 0;
    D.fx_seen = D.fx_open = 1;
    return D.fx_steady >= FX_STEADY;
}

static void fx_watch(const VkExec *ex) {
    const VkExecTarget *z = &ex->depth;
    if (bloom_start(ex, D.glight_z.width)) {
        D.fx_open = 0;
        return;
    }
    int light = 0;
    for (uint32_t i = 0; i < ex->pass_ncolor && i < 8; i++) light |= ex->color[i].image == D.glight;
    int geometry = ex->pass_ncolor >= 3 && z->image && z->format == VK_FORMAT_D32_SFLOAT && z->width >= D.gbuf_w;
    if (geometry || (light && z->image && z->image == D.light_z)) D.fx_seen = D.fx_open = 0, D.fx_bad = 1;
}

int vk_dlaa_plan(const VkExec *ex, VkExecJob *j) {
    const VkExecTarget *c = &ex->color[0], *z = &ex->depth;
    if (D.fx_open && dl_active()) fx_watch(ex);
    if (!dl_active() || D.done) return 0;
    // The G-buffer: several colour targets with a D32F depth of at least DLAA_SCENE_MIN_W wide. Only the light target drawn after it
    // arms the frame; at night the game draws into the light target alone with the scene depth before the G-buffer too,
    // and DLAA then ran at a small pass ahead of the whole scene, which reached the screen jittered.
    if (ex->pass_ncolor >= 3 && z->image && z->format == VK_FORMAT_D32_SFLOAT && scene_wide(z->width)) {
        D.gbuf_w = D.gbuf && D.gbuf_w > z->width ? D.gbuf_w : z->width;
        D.gbuf = 1, D.armed = 0;
        // target 0 is the object-class buffer (RGBA8, the scene size): the characters' bias mask reads its green. A
        // smaller pass of the same shape (640x360, seen while loading) does not replace the scene's in the same frame.
        if (c->image && c->format == VK_FORMAT_R8G8B8A8_UNORM && c->width == z->width && c->height == z->height &&
            c->samples <= 1 && !c->is3d && (!D.ids_ok || c->width >= D.ids.width))
            D.ids = *c, D.ids_ok = 1;
        if (z->width >= D.gbuf_w) gbuf_light(ex);
        return 0;
    }
    if (effects_point(ex)) {
        D.color = *c, D.depth = D.glight_z, D.armed = 1;
        D.end_fence = ex->fence, D.end_pos = ex->pos;
        __atomic_store_n(&D.ended, 1, __ATOMIC_RELEASE);
        D.done = 1, D.fx_frames++;
        *j = (VkExecJob){.kind = VK_JOB_DLSS};   // DLAA in place
        return 1;
    }
    // A pass into one scene colour target of the G-buffer's size or larger without depth while nothing is armed ends
    // the scene once the bloom chain follows with still nothing armed: in the inventory (1.4.3) the preview's light
    // target is drawn that way before the bloom, and with the scene depth only after it, while the menu is composed;
    // DLAA ran on the finished menu picture with the previous frame's history, which left stray dark pixels around Link.
    // Arming cancels the end, on that target too: at some camera angles the field's effects composite (a full-screen
    // draw without depth into the light target) comes before the first pass with the scene depth, and with that target
    // barred from arming DLSS stopped for as long as the view held (in the inventory the bloom chain always ended the
    // scene first, in both modes, menu opening included). While the scope zooms in, a second G-buffer pass disarms the
    // frame, the scene is copied into an output-sized target without depth, and only then is the light target drawn
    // again with the scene depth.
    // The G-buffer's width is the widest of the frame: the game also draws a half-size G-buffer, after which a
    // half-size pass without depth ended the scene at some camera angles.
    if (D.gbuf && !D.armed && !D.ended && !z->image && ex->pass_ncolor == 1 && c->image && scene_color(c->format) &&
        c->width >= D.gbuf_w && !c->level)
        D.nodepth = c->image;
    if (D.nodepth && !D.armed && !D.ended && bloom_start(ex, D.gbuf_w)) {
        D.end_fence = ex->fence, D.end_pos = ex->pos;
        __atomic_store_n(&D.ended, 1, __ATOMIC_RELEASE);
    }
    // the scene depth is D32F; a D16 target of the scene size also serves one composite pass before the transparents.
    // A smaller pair never takes over an armed one: the camera rune draws a half-size RGBA16F target with a half-size
    // D32F depth after the lighting (852x480 under a 1704x960 scene), and DLSS ran on that and wrote its picture into
    // the scene's own light target, which left every object black. Nor does a pair narrower than the frame's widest
    // G-buffer arm at all: the game draws its particles into a half-size RGBA16F target with a half-size D32F depth, and
    // with the scope open, where the light target is drawn with a D16 depth and never arms, that effects pass was the
    // first pair to arm; DLSS then scaled the effects into the light target, which filled the lens with garbage in the
    // DLAA mode.
    if (D.gbuf && !D.ended && ex->pass_ncolor == 1 && c->image && scene_color(c->format) && z->image && z->format == VK_FORMAT_D32_SFLOAT &&
        c->width == z->width && c->height == z->height && scene_wide(c->width) && c->width >= D.gbuf_w && scene_shaped(c) &&
        (!D.armed || (c->width >= D.color.width && c->height >= D.color.height)) &&
        c->samples <= 1 && !c->is3d && scene_large(c)) {
        int first = !D.armed;
        D.color = *c, D.depth = *z, D.armed = 1, D.nodepth = VK_NULL_HANDLE;
        if (!first) return 0;
        *j = (VkExecJob){.kind = VK_JOB_DLSS_MASK, .scene = *c};   // the lit scene, before the transparents (reactive mask)
        return 1;
    }
    if (!D.armed) return 0;
    if (!D.ended) {
        // The bloom chain's first pass ends the scene (bloom_start). With the camera rune or the scope open the game
        // draws a 160-wide depth-only pass and 160x90 RG16F and RGBA8 passes right after the lighting, then more
        // geometry and the transparents; DLSS ended the scene at those, the next G-buffer pass disarmed it and the
        // scaling pass found nothing to evaluate.
        if (!bloom_start(ex, D.color.width)) return 0;
        D.end_fence = ex->fence, D.end_pos = ex->pos;
        __atomic_store_n(&D.ended, 1, __ATOMIC_RELEASE);
        unsigned o[2], s[2];
        res_sizes(o, s);
        if (D.color.width < o[0]) return 0;   // wait for the scaling pass
        D.done = 1;
        *j = (VkExecJob){.kind = VK_JOB_DLSS};   // DLAA in place
        return 1;
    }
    // the game's scaling pass: one colour target of the output size, no depth
    unsigned o[2], s[2];
    res_sizes(o, s);
    if (ex->pass_ncolor == 1 && c->image && !z->image && scene_color(c->format) && c->width > D.color.width &&
        c->width == o[0] && c->height == o[1] && c->samples <= 1 && !c->is3d) {
        D.done = 1;
        *j = (VkExecJob){.kind = VK_JOB_DLSS, .scene = *c};
        return 1;
    }
    return 0;
}

// The scan resolved its targets without making entries (vk_texture_revive); a record made on a chunk takes their images
// now, as the scan's pointers may be stale by then.
static void target_now(VkExecTarget *t) {
    const VkTexImage *i = t->tex ? vk_texture_get(t->tex) : NULL;
    if (i) t->img = i, t->image = i->image;
}

void vk_dlaa_exec(VkExec *ex, const VkExecJob *j) {
    VkExecTarget t = j->scene;
    if (ex->chunked) {
        target_now(&t), target_now(&D.color), target_now(&D.depth);
        if (D.ids_ok) target_now(&D.ids);
    }
    if (j->kind == VK_JOB_DLSS_MASK) return mask_snapshot(ex, &t);
    if (!t.tex) return evaluate(ex, NULL);
    D.up = 1;
    evaluate(ex, &t);
}

void vk_dlaa_pass(VkExec *ex) {
    cam_unjitter(ex);
    VkExecJob j;
    if (!ex->chunked && vk_dlaa_plan(ex, &j)) vk_dlaa_exec(ex, &j);
}

// TOTK_DLSS, read at each present (the menu switches it live): the scene size of the mode (resolution.c) and the
// texture bias that goes with it while DLSS or FSR runs. The two ask for different biases: DLSS log2(scene / output),
// FSR one level more (res_fsr_lod_bias), and FSR's applies at native size as well. The bias is looked up every frame, as
// the scene size a mode change sets moves it; the samplers are only touched when it differs from the one in force.
static void dlss_mode(void) {
    static char mode[32];
    static float bias;   // what the samplers were last given; they start with none
    const char *m = cfg_value("TOTK_DLSS");
    if (strcmp(m, mode)) {
        snprintf(mode, sizeof mode, "%s", m);
        res_dlss_mode(m);
    }
    float b = !dl_active() ? 0.0f : fsr_backend() ? res_fsr_lod_bias() : res_dlss_lod_bias();
    if (b == bias) return;
    bias = b, vk_sampler_dlss_bias(b);
    // What goes into the samplers (the game's own bias plus this one, clamped to the device's limit in vk_texture.c
    // make_sampler), and what it was worked out from: the nominal scene size of resolution.c, which the game's light
    // target can undercut (evaluate logs the render resolution it really got).
    unsigned o[2], s[2];
    res_sizes(o, s);
    const VkCtx *c = vk_ctx();
    rt_log("dlaa: mipmap bias %.3f added to the material samplers (%s; nominal scene %ux%u, presentation resolution %ux%u; "
           "device limit %.2f)", (double)b, !dl_active() ? "no upscaling" : fsr_backend() ? "FSR: log2(k) - 1" : "DLSS: log2(k)",
           s[0], s[1], o[0], o[1], c ? (double)c->props.limits.maxSamplerLodBias : 0.0);
}


// The preset and dlss_fixed_exposure, read again when a setting changed (the menu); a different one recreates the
// features at the next DLAA run.
static void preset_check(void) {
    if (fsr_backend()) return;   // DLSS models only: FSR's version is fixed at start (vk_ffx_init)
    unsigned v = cfg_version();
    if (v == D.cfg_seen) return;
    D.cfg_seen = v;
    int p = preset_value(), x = cfg_bool("TOTK_DLSS_FIXED_EXPOSURE");
    if (p == D.preset && x == D.fixed_exposure) return;
    if (D.evals && p != D.preset) {
        if (p) rt_log("dlaa: DLSS preset %c in every mode; the features are created again", 'A' + p - 1);
        else rt_log("dlaa: DLSS presets per mode; the features are created again");
    }
    if (D.evals && x != D.fixed_exposure)
        rt_log("dlaa: DLSS %s; the features are created again", x ? "exposure fixed at 1" : "auto exposure");
    D.preset = p, D.fixed_exposure = x, D.preset_dirty = 1, D.reset = 1;
}

void vk_dlaa_frame(void) {
    vk_dlaa_swap_img = NULL, vk_dlaa_swap_view = VK_NULL_HANDLE;
    dlss_mode();
    preset_check();
    int on = be_available() && cfg_bool("TOTK_DLAA");
    if (on != D.on) {
        rt_log("dlaa: %s%s%s", on ? "on" : "off", on && fsr_backend() ? ", with " : "", on && fsr_backend() ? vk_ffx_version() : "");
        D.on = on;
        // either way the next DLAA frame starts a new history from an unjittered frame
        D.reset = 1, D.cam_prev_ok = 0, D.jit_ok = D.jit_used = D.armed = D.done = D.gbuf = D.ended = D.up = 0;
        D.fx_seen = D.fx_open = D.fx_bad = 0, D.fx_steady = 0;
        D.nodepth = D.glight = D.light_z = VK_NULL_HANDLE;
        D.hold = 0;
        return;
    }
    if (!dl_active()) return;
    D.fx_on = cfg_bool("TOTK_DLAA_EFFECTS_AFTER");
    if (!D.done) D.frames_missed++;
    else D.fx_steady = D.fx_seen ? D.fx_steady + (D.fx_steady < FX_STEADY) : 0;
    D.fx_seen = D.fx_open = D.fx_bad = 0;
    if (D.jit_used && !D.done) D.hold = 60, D.holds++;   // jittered but not resolved: that frame shook
    else if (D.hold) D.hold--;
    if (!D.done) D.jit_ok = 0;
    D.armed = D.done = D.jit_used = D.gbuf = D.ended = D.up = D.ids_ok = 0;
    D.nodepth = D.glight = D.light_z = VK_NULL_HANDLE;
    D.cam_addr = 0;
}

// ---------------------------------------------------------------- the game's FXAA (TOTK_FXAA, live)
// TotK's FXAA is two full-screen passes after the bloom, just before the HUD: one copies the scene target into a
// scratch target, the other draws the anti-aliased result back over the scene (found by diffing frame dumps with the
// game's own switch, ModelSceneExtensionParam EnableFXAA, on and off). With fxaa = 0 the draws of that second pass's
// fragment shader are skipped, so the scene reaches the HUD as it was. Shaders are known by the FNV-1a hash of their
// SPIR-V, as vk_dump.c names them; a translator change gives new hashes and the switch then does nothing.
// With a scene smaller than the output (the game's own 5/6 render scale, or a DLSS mode) the same shader draws the
// scaled picture into the output-sized target, in a pass without the depth attachment the in-place FXAA has: there it
// is always drawn, whatever fxaa says (skipping it would leave the 3D picture out), unless DLSS already wrote that
// target this frame.
// The stock translator's hash, the one with tools/xlate patch 0010 (PCSS, PR #89) applied, the one with patches 0010
// and 0011 (the shadow filter spread) applied, and that one with the zero_locals job flag (Mesa, vk_caps.c).
// A scaling draw this list misses still scales DLSS's picture, not
// the jittered scene: after DLSS ran, passes larger than the light target sample DLSS's output (vk_dlaa_swap_img).
static const uint64_t FXAA_FS[] = {0xf450003ebeb3dc52ull, 0x0a12f4bc2a9a4fbeull, 0x5c43ae18948d52cbull,
                                   0xaad42238801d31d8ull};
// The fragment shader of the FXAA's first pass, the copy of the scene target into the scratch target (this build's
// translator; another hash leaves the draw alone). See vk_dlaa_skip_draw for why FSR's frames skip it.
static const uint64_t FXAA_COPY_FS[] = {0xa0fd34391f2af811ull};

// Chunks of one submission look shaders up side by side: an entry's hash is stored before its shader, and entries are
// added under the lock.
static uint64_t spirv_hash(const GfxShader *s) {
    static struct { const GfxShader *s; uint64_t h; } tab[8192];
    static PlatMutex lk = PLAT_MUTEX_INIT;
    uintptr_t k = ((uintptr_t)s >> 4) * 0x9E3779B97F4A7C15ull;
    for (uint32_t i = 0, j = (uint32_t)(k >> 51); i < 8192; i++, j = (j + 1) & 8191) {
        const GfxShader *e = __atomic_load_n(&tab[j].s, __ATOMIC_ACQUIRE);
        if (e == s) return tab[j].h;
        if (e) continue;
        plat_mutex_lock(&lk);
        e = tab[j].s;
        if (!e) {
            uint64_t words = 0, h = 0xcbf29ce484222325ull;
            const uint8_t *b = (const uint8_t *)gfx_shader_spirv(s, &words);
            for (uint64_t n = 0; b && n < words * 4; n++) h = (h ^ b[n]) * 0x100000001b3ull;
            tab[j].h = h;
            __atomic_store_n(&tab[j].s, s, __ATOMIC_RELEASE);
            plat_mutex_unlock(&lk);
            return h;
        }
        plat_mutex_unlock(&lk);
        if (e == s) return tab[j].h;
    }
    return 0;   // table full: no skip
}

int vk_dlaa_skip_draw(VkExec *ex, const GfxShader *fs) {
    static uint64_t frame_read = ~0ull;
    static int fxaa = 1;
    // fxaa = 0 reports once whether it found the game's FXAA draw: the first skip, or a minute of frames (3600) with
    // none, which is what a translator change that moves FXAA_FS looks like on every GPU, with or without DLSS
    static uint64_t fx_off_frames;
    static int fx_found, fx_reported;
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (f != frame_read) {   // once a frame: the menu switches it live
        frame_read = f, fxaa = cfg_bool("TOTK_FXAA");
        if (!fxaa && !fx_found && !fx_reported && ++fx_off_frames == 3600) {
            fx_reported = 1;
            rt_log("dlaa: fxaa = 0 found no draw of the game's FXAA in %llu frames (its fragment shader is not in "
                   "FXAA_FS): the FXAA stays on", (unsigned long long)fx_off_frames);
        }
    }
    // FSR in place (the scene at least as large as the output, so no scaling pass follows) goes without the game's
    // FXAA altogether, because with FSR on the game does not run that pass on every frame. Measured on 1.4.3 at a
    // 2560x1440 scene and output, dynamic_res = 0, a still view: for 17 frames in every 96 the game drew the copy
    // shader into its scratch target and then the FXAA; for the other 79 it drew the copy shader straight into the
    // scene target, from that same target, and no FXAA. Without DLAA it ran the FXAA on every frame. The cause was not
    // found; the period suggests the dynamic resolution controller, which keeps stepping through its tiers under the
    // fixres patch (that only makes every tier's scale 1.0).
    // The FXAA pass sharpens as well (that view measured 27.7 with it and 19.6 without, DLAA off, as the mean absolute
    // Laplacian of the picture), so FSR's picture came out sharp for those 17 frames and soft for the other 79 (16.5
    // and 8.8), and the copy of the scene onto itself softened those further (10.2 without that draw). Both draws are
    // skipped on every frame instead and FSR sharpens its own output (evaluate): 16.8 on every frame at sharpness 80.
    int fsr_in_place = D.done && !D.up && fsr_backend();
    if (fxaa && !D.up && !fsr_in_place) return 0;   // nothing to skip: no shader lookup per draw at the defaults
    if (!fs) return 0;
    // 1.2.1 scales the light target to the output with an upscaler of its own (12 texelFetch taps around the source
    // pixel, fragment shader e6f7ae35b8479ef3 with this build's translator), not with the FXAA one, in a pass without
    // depth. It addresses its source in the scene's pixels (constant bank 3), so DLSS's output-sized picture swapped in
    // (tex_info) showed only its top-left part, the scene's share of the output (two thirds at DLSS quality), over
    // the whole screen (#1106). DLSS already wrote its picture into that pass's target
    // (evaluate), so on 1.2.1 a draw there that samples the light target is skipped instead; the HUD drawn later into
    // the same target samples other textures and stays. On 1.4.3 a tonemap can be the draw that scales (the comment
    // above struct D), and it keeps the swap.
    if (D.up && !RT_V143 && !ex->depth.image && vk_dlaa_swap_img && ex->pass_w > vk_dlaa_swap_img->width + 1 &&
        vk_exec_draw_samples(ex, fs, vk_dlaa_swap_img)) {
        static int logged;
        if (!logged) logged = 1, rt_log("dlaa: DLSS replaces the game's scaling draw (fragment shader %016llx)",
                                        (unsigned long long)spirv_hash(fs));
        return 1;
    }
    uint64_t h = spirv_hash(fs);
    int known = 0;
    for (size_t i = 0; i < sizeof FXAA_FS / sizeof FXAA_FS[0]; i++) known |= h == FXAA_FS[i];
    if (fsr_in_place) {
        static int logged_fxaa, logged_copy;
        if (known && ex->depth.image) {
            if (!logged_fxaa) logged_fxaa = 1, rt_log("dlaa: FSR skips the game's FXAA (fragment shader %016llx) and sharpens its own picture (fsr_sharpness)", (unsigned long long)h);
            return 1;
        }
        // the copy shader drawing the scene target onto itself: the frames below the first resolution tier
        int copy = 0;
        for (size_t i = 0; i < sizeof FXAA_COPY_FS / sizeof FXAA_COPY_FS[0]; i++) copy |= h == FXAA_COPY_FS[i];
        if (copy && ex->color[0].image == D.color.image && vk_exec_draw_samples(ex, fs, D.color.img)) {
            if (!logged_copy) logged_copy = 1, rt_log("dlaa: FSR skips the game's copy of the scene target onto itself (fragment shader %016llx)", (unsigned long long)h);
            return 1;
        }
        if (fxaa) return 0;
    }
    if (!known) return 0;
    if (!ex->depth.image) return D.up;   // the scaling pass, which DLSS replaced
    if (!fxaa && !fx_found) {
        fx_found = 1;
        rt_log("dlaa: fxaa = 0 skips the game's FXAA (fragment shader %016llx)", (unsigned long long)h);
    }
    return !fxaa;
}

