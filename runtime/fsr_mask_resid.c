// Method 6 of the FSR mask sources: the temporal residual pass. See fsr_mask_resid.h and shaders/dlaa_resid.comp.
#include "fsr_mask_resid.h"

#include <math.h>
#include <string.h>

#include "cfg.h"
#include "dlaa_resid_spv.h"
#include "host.h"
#include "vk_rec.h"

#define T FSRM_TC
#define C FSRM_RESIDUAL
// Every key has a row in cfg.c (known, groups, metas) and in totk.ini.example or docs/settings.md. Only T&C sources.
static const FsrMaskSource SRC[] = {
    {"TOTK_FSR_MASK_TC_RESID_FOLIAGE", T, C, FSRM_CLASS_FOLIAGE, UI_MENU_FSRM_L_RESID_FOLIAGE,
     UI_MENU_FSRM_TC_RESID_FOLIAGE_DESC, "TOTK_FSR_MASK_TC_RESID_FOLIAGE_LEVEL", UI_MENU_FSRM_LEVEL, UI_MENU_FSRM_TC_RESID_LEVEL_DESC},
    {"TOTK_FSR_MASK_TC_RESID_CLASS", T, C, FSRM_CLASSES, UI_MENU_FSRM_L_RESID_CLASS, UI_MENU_FSRM_TC_RESID_CLASS_DESC,
     "TOTK_FSR_MASK_TC_RESID_CLASS_LEVEL", UI_MENU_FSRM_LEVEL, UI_MENU_FSRM_TC_RESID_LEVEL_DESC},
    {"TOTK_FSR_MASK_TC_RESID_ALL", T, C, FSRM_CLASSES + 1, UI_MENU_FSRM_L_RESID_ALL, UI_MENU_FSRM_TC_RESID_ALL_DESC,
     "TOTK_FSR_MASK_TC_RESID_ALL_LEVEL", UI_MENU_FSRM_LEVEL, UI_MENU_FSRM_TC_RESID_LEVEL_DESC},
};
#undef T
#undef C
enum { SRC_FOLIAGE, SRC_CLASS, SRC_ALL, SRC_N };

static const FsrMaskDiag DIAG[] = {
    {"TOTK_FSR_RESID_VIEW", UI_MENU_FSRM_L_DIAG_RESID_VIEW, UI_MENU_FSRM_DIAG_RESID_VIEW_DESC},
};

int fsrresid_source_count(void) { return SRC_N; }
const FsrMaskSource *fsrresid_source(int i) { return i >= 0 && i < SRC_N ? &SRC[i] : NULL; }
int fsrresid_diag_count(void) { return (int)(sizeof DIAG / sizeof *DIAG); }
const FsrMaskDiag *fsrresid_diag(int i) { return i >= 0 && i < fsrresid_diag_count() ? &DIAG[i] : NULL; }

// ---- the plan: the settings of one frame (one thread: the one that records the DLAA frame)
typedef struct {
    int tc;                         // some source feeds the T&C mask
    int map;                        // the map view is on
    float all;                      // level of the whole-picture source
    struct { int lo, hi; float level; int on; } cls[2];   // the foliage band, the custom band
    float threshold, edge;
} Plan;

static float level_pct(const char *key) {
    double v = cfg_double(key) / 100.0;
    return v <= 0 ? 0.0f : v >= 1.0 ? 1.0f : (float)v;
}

static Plan plan_now(int take_tc) {
    static Plan p;
    static unsigned seen = ~0u;
    static int seen_take = -1;
    unsigned v = cfg_version();
    if (v != seen || take_tc != seen_take) {
        memset(&p, 0, sizeof p);
        seen = v, seen_take = take_tc;
        p.map = cfg_bool("TOTK_FSR_RESID_VIEW");
        double thr = cfg_double("TOTK_FSR_RESID_THRESHOLD") / 100.0;
        p.threshold = thr < 0 ? 0.0f : thr > 0.95 ? 0.95f : (float)thr;
        double edge = cfg_double("TOTK_FSR_RESID_EDGE");
        p.edge = edge < 0 ? 0.0f : (float)edge;
        if (take_tc) {
            if (cfg_bool(SRC[SRC_FOLIAGE].key) && (p.cls[0].level = level_pct(SRC[SRC_FOLIAGE].level_key)) > 0 &&
                fsrmask_class_band(FSRM_CLASS_FOLIAGE, &p.cls[0].lo, &p.cls[0].hi))
                p.cls[0].on = 1;
            if (cfg_bool(SRC[SRC_CLASS].key) && (p.cls[1].level = level_pct(SRC[SRC_CLASS].level_key)) > 0) {
                int lo = cfg_int("TOTK_FSR_RESID_CLASS_LO"), hi = cfg_int("TOTK_FSR_RESID_CLASS_HI");
                p.cls[1].lo = lo < 0 ? 0 : lo > 255 ? 255 : lo, p.cls[1].hi = hi < 0 ? 0 : hi > 255 ? 255 : hi;
                p.cls[1].on = 1;
            }
            if (cfg_bool(SRC[SRC_ALL].key)) p.all = level_pct(SRC[SRC_ALL].level_key);
            p.tc = p.cls[0].on || p.cls[1].on || p.all > 0;
        }
        rt_log("fsr residual: T&C sources: foliage %s (level %.2f), class %s (band %d..%d, level %.2f), whole picture %s (level "
               "%.2f); map view %s; threshold %.2f, edge %.1f px%s", p.cls[0].on ? "on" : "off", p.cls[0].level,
               p.cls[1].on ? "on" : "off", p.cls[1].lo, p.cls[1].hi, p.cls[1].level, p.all > 0 ? "on" : "off", p.all,
               p.map ? "on" : "off", p.threshold, p.edge, take_tc ? "" : " (the FSR context does not take T&C)");
    }
    return p;
}

// ---- resources: a small pipeline and, per render size, two luminance histories and the map
#define SIZES 4
typedef struct {
    uint32_t w, h;
    VkImage hist[2], map;
    VmaAllocation hist_mem[2], map_mem;
    VkImageView hist_view[2], map_view;
    int cur;                     // hist[cur] is written this frame; the other holds the previous frame's
    uint64_t last_frame;         // the frame that wrote the history; 0: none
    float jx, jy;                // the jitter of that frame
    uint64_t used;
} Sz;

static struct {
    int ok;                       // -1 not set up, 0 failed, 1 ready
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipe;
    VkSampler samp;
    Sz sz[SIZES];
    uint64_t uses;
    int logged;                   // the last run state logged
} S = {.ok = -1};

static int make_image(uint32_t w, uint32_t h, VkFormat f, VkImage *img, VmaAllocation *mem, VkImageView *view) {
    const VkCtx *c = vk_ctx();
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(c->vma, &ii, &ai, img, mem, NULL) != VK_SUCCESS) return 0;
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = *img,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = f,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    return vkCreateImageView(c->device, &vi, NULL, view) == VK_SUCCESS;
}

static void free_sz(Sz *z) {
    const VkCtx *c = vk_ctx();
    vkDeviceWaitIdle(c->device);   // the evicted images may still be in flight
    for (int i = 0; i < 2; i++) {
        if (z->hist_view[i]) vkDestroyImageView(c->device, z->hist_view[i], NULL);
        if (z->hist[i]) vmaDestroyImage(c->vma, z->hist[i], z->hist_mem[i]);
    }
    if (z->map_view) vkDestroyImageView(c->device, z->map_view, NULL);
    if (z->map) vmaDestroyImage(c->vma, z->map, z->map_mem);
    memset(z, 0, sizeof *z);
}

static Sz *size_for(VkCommandBuffer cb, uint32_t w, uint32_t h) {
    Sz *z = NULL, *lru = &S.sz[0];
    for (int i = 0; i < SIZES; i++) {
        if (S.sz[i].w == w && S.sz[i].h == h) return S.sz[i].used = ++S.uses, &S.sz[i];
        if (!S.sz[i].w && !z) z = &S.sz[i];
        if (S.sz[i].used < lru->used) lru = &S.sz[i];
    }
    if (!z) free_sz(z = lru);
    if (!make_image(w, h, VK_FORMAT_R16_SFLOAT, &z->hist[0], &z->hist_mem[0], &z->hist_view[0]) ||
        !make_image(w, h, VK_FORMAT_R16_SFLOAT, &z->hist[1], &z->hist_mem[1], &z->hist_view[1]) ||
        !make_image(w, h, VK_FORMAT_R8_UNORM, &z->map, &z->map_mem, &z->map_view)) {
        free_sz(z);
        return NULL;
    }
    VkImage im[3] = {z->hist[0], z->hist[1], z->map};
    VkImageMemoryBarrier2 ib[3];
    for (int i = 0; i < 3; i++)
        ib[i] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = im[i],
                                        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 3, .pImageMemoryBarriers = ib};
    vkCmdPipelineBarrier2(cb, &di);
    z->w = w, z->h = h, z->used = ++S.uses;
    return z;
}

#define PUSH_BYTES 112u   // dlaa_resid.comp's block: 28 floats

static int init(void) {
    if (S.ok >= 0) return S.ok;
    S.ok = 0;
    const VkCtx *c = vk_ctx();
    VkDescriptorSetLayoutBinding b[7];
    for (uint32_t i = 0; i < 7; i++)
        b[i] = (VkDescriptorSetLayoutBinding){i, i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                              1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 7, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, PUSH_BYTES};
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
                              .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof dlaa_resid_spv,
                                   .pCode = dlaa_resid_spv};
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateDescriptorSetLayout(c->device, &dci, NULL, &S.dsl) != VK_SUCCESS) goto fail;
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &S.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vkCreatePipelineLayout(c->device, &li, NULL, &S.layout) != VK_SUCCESS ||
        vkCreateSampler(c->device, &si, NULL, &S.samp) != VK_SUCCESS ||
        vkCreateShaderModule(c->device, &mi, NULL, &m) != VK_SUCCESS)
        goto fail;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = S.layout};
    VkResult r = vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &ci, NULL, &S.pipe);
    vkDestroyShaderModule(c->device, m, NULL);
    if (r != VK_SUCCESS) goto fail;
    return S.ok = 1;
fail:
    rt_log("fsr residual: the residual pass could not be set up: its sources and map view do nothing");
    return 0;
}

static void barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}

unsigned fsrresid_run(const FsrResidFrame *f, VkImageView *map) {
    *map = VK_NULL_HANDLE;
    Plan p = plan_now(f->take_tc);
    if (!p.tc && !p.map) return 0;
    if (!f->color || !f->mv || !init()) return 0;
    VkCommandBuffer cb = f->cb;
    Sz *z = size_for(cb, f->w, f->h);
    if (!z) return 0;
    int chain = z->last_frame && f->frame == z->last_frame + 1 && !f->reset;
    int prev = z->cur ^ 1;
    int use_ids = f->ids != VK_NULL_HANDLE;
    int merge = (f->masks_in & FSRM_DEST_TC) != 0;
    VkDescriptorImageInfo ci = {S.samp, f->color, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo mi = {S.samp, f->mv, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ii = {S.samp, use_ids ? f->ids : f->mv, VK_IMAGE_LAYOUT_GENERAL};   // the mv view stands in, unread
    VkDescriptorImageInfo hp = {VK_NULL_HANDLE, z->hist_view[prev], VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo hc = {VK_NULL_HANDLE, z->hist_view[z->cur], VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo tc = {VK_NULL_HANDLE, p.tc ? f->tc_view : z->map_view, VK_IMAGE_LAYOUT_GENERAL};   // map: unwritten
    VkDescriptorImageInfo mo = {VK_NULL_HANDLE, z->map_view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr[7];
    const VkDescriptorImageInfo *info[7] = {&ci, &mi, &ii, &hp, &hc, &tc, &mo};
    for (uint32_t i = 0; i < 7; i++)
        wr[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1,
                                       .descriptorType = i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                               : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                       .pImageInfo = info[i]};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, S.pipe);
    rec_push(vk_pipeline_push_fn(), cb, VK_PIPELINE_BIND_POINT_COMPUTE, S.layout, 0, 7, wr);
    float pc[PUSH_BYTES / 4] = {(float)f->w, (float)f->h, f->jx, f->jy, chain ? z->jx : 0.0f, chain ? z->jy : 0.0f,
                                p.threshold, p.edge,
                                chain ? 1.0f : 0.0f, use_ids ? 1.0f : 0.0f, merge ? 1.0f : 0.0f, 0.0f,
                                p.map ? 1.0f : 0.0f, p.tc ? 1.0f : 0.0f, 0.0f, 0.0f};
    for (int i = 0; i < 2; i++) {
        pc[16 + 4 * i] = (float)p.cls[i].lo, pc[17 + 4 * i] = (float)p.cls[i].hi;
        pc[18 + 4 * i] = p.cls[i].level, pc[19 + 4 * i] = p.cls[i].on && use_ids ? 1.0f : 0.0f;
    }
    pc[24] = p.all;
    vkCmdPushConstants(cb, S.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    vkCmdDispatch(cb, (f->w + 7) / 8, (f->h + 7) / 8, 1);
    barrier(cb);
    z->cur ^= 1, z->last_frame = f->frame, z->jx = f->jx, z->jy = f->jy;
    int state = (p.tc ? 1 : 0) | (p.map ? 2 : 0) | (chain ? 4 : 0) | (use_ids ? 8 : 0);
    if (state != S.logged) {
        S.logged = state;
        rt_log("fsr residual: pass ran: T&C %s, map %s, history %s, G-buffer classes %s", p.tc ? "written" : "not written",
               p.map ? "drawn" : "off", chain ? "chained" : "started", use_ids ? "available" : "not available (class sources do nothing)");
    }
    if (p.map) *map = z->map_view;
    return p.tc ? FSRM_DEST_TC : 0;
}
