// Method 8 of the FSR mask sources: the semantic replay. The settings, the choice of draws by shader hash list, the journal,
// the images and the merge pass. See fsr_mask_sem.h; the replay of the draws is `sem_draw` in vk_exec_draw.c and the merge
// shader is shaders/dlaa_sem.comp.
#include "fsr_mask_sem.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "cfg.h"
#include "dlaa_sem_spv.h"
#include "fsr_mask_group.h"
#include "host.h"
#include "vk_rec.h"

// The shader's loop runs over five groups (dlaa_sem.comp).
_Static_assert(FSRS_GROUPS == 5, "shaders/dlaa_sem.comp loops over five groups");

#define R FSRM_REACTIVE
#define T FSRM_TC
#define M FSRM_SEMANTIC
// Every key has a row in cfg.c (known, sections, metas) and in totk.ini.example and docs/settings.md. The level keys are
// percent. Reactive first, then T&C, a group's two sources in the same order; the menu shows each mask's together. The
// last field is the list of the group's shader hashes, one setting for the two masks.
static const FsrMaskSource SRC[] = {
    {"TOTK_FSR_MASK_R_SEM_WATER", R, M, FSRS_WATER, UI_MENU_FSRM_L_SEM_WATER, UI_MENU_FSRM_R_SEM_WATER_DESC,
     "TOTK_FSR_MASK_R_SEM_WATER_LEVEL", UI_MENU_FSRM_LEVEL, UI_MENU_FSRM_R_SEM_LEVEL_DESC, "TOTK_FSR_SEM_WATER_SHADERS"},
    {"TOTK_FSR_MASK_R_SEM_SCREEN", R, M, FSRS_SCREEN, UI_MENU_FSRM_L_SEM_SCREEN, UI_MENU_FSRM_R_SEM_SCREEN_DESC,
     "TOTK_FSR_MASK_R_SEM_SCREEN_LEVEL", UI_MENU_FSRM_LEVEL, UI_MENU_FSRM_R_SEM_LEVEL_DESC, "TOTK_FSR_SEM_SCREEN_SHADERS"},
    {"TOTK_FSR_MASK_R_SEM_PANEL", R, M, FSRS_PANEL, UI_MENU_FSRM_L_SEM_PANEL, UI_MENU_FSRM_R_SEM_PANEL_DESC,
     "TOTK_FSR_MASK_R_SEM_PANEL_LEVEL", UI_MENU_FSRM_LEVEL, UI_MENU_FSRM_R_SEM_LEVEL_DESC, "TOTK_FSR_SEM_PANEL_SHADERS"},
    {"TOTK_FSR_MASK_R_SEM_GLASS", R, M, FSRS_GLASS, UI_MENU_FSRM_L_SEM_GLASS, UI_MENU_FSRM_R_SEM_GLASS_DESC,
     "TOTK_FSR_MASK_R_SEM_GLASS_LEVEL", UI_MENU_FSRM_LEVEL, UI_MENU_FSRM_R_SEM_LEVEL_DESC, "TOTK_FSR_SEM_GLASS_SHADERS"},
    {"TOTK_FSR_MASK_R_SEM_REFLECT", R, M, FSRS_REFLECT, UI_MENU_FSRM_L_SEM_REFLECT, UI_MENU_FSRM_R_SEM_REFLECT_DESC,
     "TOTK_FSR_MASK_R_SEM_REFLECT_LEVEL", UI_MENU_FSRM_LEVEL, UI_MENU_FSRM_R_SEM_LEVEL_DESC, "TOTK_FSR_SEM_REFLECT_SHADERS"},
    {"TOTK_FSR_MASK_TC_SEM_WATER", T, M, FSRS_WATER, UI_MENU_FSRM_L_SEM_WATER, UI_MENU_FSRM_TC_SEM_WATER_DESC,
     "TOTK_FSR_MASK_TC_SEM_WATER_LEVEL", UI_MENU_FSRM_LEVEL, UI_MENU_FSRM_TC_SEM_LEVEL_DESC, "TOTK_FSR_SEM_WATER_SHADERS"},
    {"TOTK_FSR_MASK_TC_SEM_SCREEN", T, M, FSRS_SCREEN, UI_MENU_FSRM_L_SEM_SCREEN, UI_MENU_FSRM_TC_SEM_SCREEN_DESC,
     "TOTK_FSR_MASK_TC_SEM_SCREEN_LEVEL", UI_MENU_FSRM_LEVEL, UI_MENU_FSRM_TC_SEM_LEVEL_DESC, "TOTK_FSR_SEM_SCREEN_SHADERS"},
    {"TOTK_FSR_MASK_TC_SEM_PANEL", T, M, FSRS_PANEL, UI_MENU_FSRM_L_SEM_PANEL, UI_MENU_FSRM_TC_SEM_PANEL_DESC,
     "TOTK_FSR_MASK_TC_SEM_PANEL_LEVEL", UI_MENU_FSRM_LEVEL, UI_MENU_FSRM_TC_SEM_LEVEL_DESC, "TOTK_FSR_SEM_PANEL_SHADERS"},
    {"TOTK_FSR_MASK_TC_SEM_GLASS", T, M, FSRS_GLASS, UI_MENU_FSRM_L_SEM_GLASS, UI_MENU_FSRM_TC_SEM_GLASS_DESC,
     "TOTK_FSR_MASK_TC_SEM_GLASS_LEVEL", UI_MENU_FSRM_LEVEL, UI_MENU_FSRM_TC_SEM_LEVEL_DESC, "TOTK_FSR_SEM_GLASS_SHADERS"},
    {"TOTK_FSR_MASK_TC_SEM_REFLECT", T, M, FSRS_REFLECT, UI_MENU_FSRM_L_SEM_REFLECT, UI_MENU_FSRM_TC_SEM_REFLECT_DESC,
     "TOTK_FSR_MASK_TC_SEM_REFLECT_LEVEL", UI_MENU_FSRM_LEVEL, UI_MENU_FSRM_TC_SEM_LEVEL_DESC, "TOTK_FSR_SEM_REFLECT_SHADERS"},
};
#undef R
#undef T
#undef M
#define NSRC ((int)(sizeof SRC / sizeof SRC[0]))

// The lists and the names the log uses, per group.
static const char *const LIST_KEY[FSRS_GROUPS] = {"TOTK_FSR_SEM_WATER_SHADERS", "TOTK_FSR_SEM_SCREEN_SHADERS",
                                                  "TOTK_FSR_SEM_PANEL_SHADERS", "TOTK_FSR_SEM_GLASS_SHADERS",
                                                  "TOTK_FSR_SEM_REFLECT_SHADERS"};
static const char *const GROUP_NAME[FSRS_GROUPS] = {"water", "screens", "panels", "glass", "reflections"};

static const FsrMaskDiag DIAG[] = {
    {"TOTK_FSR_SEM_VIEW", UI_MENU_FSRM_L_DIAG_SEM_VIEW, UI_MENU_FSRM_DIAG_SEM_VIEW_DESC},
    {"TOTK_FSR_SEM_LOG", UI_MENU_FSRM_L_DIAG_SEM_LOG, UI_MENU_FSRM_DIAG_SEM_LOG_DESC},
};

int fsrsem_source_count(void) { return NSRC; }
const FsrMaskSource *fsrsem_source(int i) { return i >= 0 && i < NSRC ? &SRC[i] : NULL; }
int fsrsem_diag_count(void) { return (int)(sizeof DIAG / sizeof *DIAG); }
const FsrMaskDiag *fsrsem_diag(int i) { return i >= 0 && i < fsrsem_diag_count() ? &DIAG[i] : NULL; }

// ---- the settings, as the replay's threads read them
// One lock for the parsed settings, the memo of draws and the journal. Every critical section is short; the replay calls in
// on several threads when it is chunked.
static atomic_flag lock = ATOMIC_FLAG_INIT;
static void lk(void) { while (atomic_flag_test_and_set_explicit(&lock, memory_order_acquire)) {} }
static void unlk(void) { atomic_flag_clear_explicit(&lock, memory_order_release); }

static struct {
    int on[FSRM_TARGETS][FSRS_GROUPS];         // the source's switch
    float level[FSRM_TARGETS][FSRS_GROUPS];    // its strength, 0..the mask's cap
    FsrAllowList list[FSRS_GROUPS];            // the group's shader list
    int view, journal;
    unsigned src_dests;                        // FSRM_DEST_* bits of the sources that are on, have a strength and a list
    int any_list;
    unsigned version;
} C = {.version = ~0u};
static _Atomic unsigned pub_version = ~0u, pub_src_dests, pub_flags;   // the gate's copy: flags bit 0 view with a list, bit 1 journal, bit 2 some list

static float level_of(const FsrMaskSource *s) {
    double v = cfg_double(s->level_key) / 100.0, cap = fsrmask_level_cap(s->target);
    return v <= 0 ? 0.0f : v >= cap ? (float)cap : (float)v;
}

// Reads the settings again when one changed. Caller holds the lock.
static void refresh(void) {
    unsigned v = cfg_version();
    if (C.version == v) return;
    memset(&C, 0, sizeof C);
    C.version = v;
    for (int i = 0; i < NSRC; i++) {
        const FsrMaskSource *s = &SRC[i];
        C.on[s->target][s->what] = cfg_bool(s->key);
        C.level[s->target][s->what] = level_of(s);
    }
    for (int g = 0; g < FSRS_GROUPS; g++) {
        fsrgroup_list_parse(&C.list[g], "fsr semantic", LIST_KEY[g], cfg_get(LIST_KEY[g]));
        C.any_list |= C.list[g].n > 0;
        for (int t = 0; t < FSRM_TARGETS; t++)
            if (C.on[t][g] && C.level[t][g] > 0 && C.list[g].n > 0) C.src_dests |= t == FSRM_TC ? FSRM_DEST_TC : FSRM_DEST_REACTIVE;
    }
    C.view = cfg_bool("TOTK_FSR_SEM_VIEW"), C.journal = cfg_bool("TOTK_FSR_SEM_LOG");
    char b[512];
    int n = 0;
    for (int g = 0; g < FSRS_GROUPS && n < (int)sizeof b - 80; g++)
        n += snprintf(b + n, sizeof b - (size_t)n, "%s%s: %d entries, Reactive %s %.2f, T&C %s %.2f", g ? "; " : "", GROUP_NAME[g],
                      C.list[g].n, C.on[FSRM_REACTIVE][g] ? "on" : "off", C.level[FSRM_REACTIVE][g],
                      C.on[FSRM_TC][g] ? "on" : "off", C.level[FSRM_TC][g]);
    rt_log("fsr semantic: settings read: %s; coverage view %s, journal %s", b, C.view ? "on" : "off", C.journal ? "on" : "off");
    atomic_store_explicit(&pub_src_dests, C.src_dests, memory_order_relaxed);
    atomic_store_explicit(&pub_flags, (C.view && C.any_list ? 1u : 0u) | (C.journal ? 2u : 0u) | (C.any_list ? 4u : 0u),
                          memory_order_relaxed);
    atomic_store_explicit(&pub_version, v, memory_order_release);
}

static void ensure(void) {
    if (atomic_load_explicit(&pub_version, memory_order_acquire) == cfg_version()) return;
    lk();
    refresh();
    unlk();
}

unsigned fsrsem_plan_dests(int take_reactive, int take_tc) {
    ensure();
    unsigned d = atomic_load_explicit(&pub_src_dests, memory_order_relaxed);
    return d & ((take_reactive ? FSRM_DEST_REACTIVE : 0u) | (take_tc ? FSRM_DEST_TC : 0u));
}

int fsrsem_active(unsigned takes) {
    ensure();
    unsigned f = atomic_load_explicit(&pub_flags, memory_order_relaxed);
    return (f & 3u) != 0 || (atomic_load_explicit(&pub_src_dests, memory_order_relaxed) & takes) != 0;
}

int fsrsem_journal_on(void) {
    ensure();
    return (atomic_load_explicit(&pub_flags, memory_order_relaxed) & 2u) != 0;
}

// The images a draw that groups (a bit set of 1 << group) list is recorded into. Caller holds the lock.
static unsigned route(unsigned groups, unsigned takes) {
    unsigned bits = 0;
    for (int g = 0; g < FSRS_GROUPS; g++) {
        if (!(groups >> g & 1u)) continue;
        if (C.on[FSRM_REACTIVE][g] && C.level[FSRM_REACTIVE][g] > 0 && (takes & FSRM_DEST_REACTIVE)) bits |= FSRSEM_BIT_R(g);
        if (C.on[FSRM_TC][g] && C.level[FSRM_TC][g] > 0 && (takes & FSRM_DEST_TC)) bits |= FSRSEM_BIT_TC(g);
    }
    if (groups && C.view) bits |= FSRSEM_BIT_VIEW;
    return bits;
}

// Per draw: memo of (vs, fs) -> the groups whose lists name it, thrown away when a setting changes.
#define MEMO_SLOTS 1024
static struct { const GfxShader *vs, *fs; unsigned groups, version; int used; } memo[MEMO_SLOTS];

unsigned fsrsem_dests(const GfxShader *vs, const GfxShader *fs, unsigned takes, unsigned *groups_out) {
    if (groups_out) *groups_out = 0;
    if (!fs) return 0;
    ensure();
    if (!(atomic_load_explicit(&pub_flags, memory_order_relaxed) & 4u)) return 0;   // no list: nothing to look up
    size_t i = (((uintptr_t)vs >> 4) * 31u + ((uintptr_t)fs >> 4)) * 0x9e3779b1u % MEMO_SLOTS;
    unsigned groups, bits;
    lk();
    if (memo[i].used && memo[i].vs == vs && memo[i].fs == fs && memo[i].version == C.version) {
        groups = memo[i].groups;
    } else {
        unlk();   // hashing takes the group file's lock
        uint64_t hv = fsrgroup_shader_hash(vs), hf = fsrgroup_shader_hash(fs);
        lk();
        refresh();   // a setting may have changed meanwhile
        groups = 0;
        for (int g = 0; g < FSRS_GROUPS; g++)
            if (C.list[g].n > 0 && fsrgroup_list_match(&C.list[g], hv, hf)) groups |= 1u << g;
        memo[i].vs = vs, memo[i].fs = fs, memo[i].groups = groups, memo[i].version = C.version, memo[i].used = 1;
    }
    bits = route(groups, takes);
    unlk();
    if (groups_out) *groups_out = groups;
    return bits;
}

// ---- journal
#define JOURNAL_PERIOD 600
#define JOURNAL_SIGS 1024
static const char *const VERDICT[FSRS_V_VERDICTS] = {"recorded",            "no group lists it",   "no source takes its group",
                                                     "no depth test",       "reads its attachment", "not an ordinary draw",
                                                     "storage resources",   "pipeline building",
                                                     "other (no state, MSAA, depth format)"};
static struct {
    uint64_t vs, fs, count[FSRS_V_VERDICTS], shown[FSRS_V_VERDICTS];
    unsigned groups, bits;
    int used;
} jr[JOURNAL_SIGS];
static uint64_t jr_period = ~0ull;
static int jr_full;

static void groups_text(unsigned groups, char *out, size_t cap) {
    size_t n = 0;
    out[0] = 0;
    for (int g = 0; g < FSRS_GROUPS; g++)
        if (groups >> g & 1u) n += (size_t)snprintf(out + n, cap - n, "%s%s", n ? "+" : "", GROUP_NAME[g]);
    if (!n) snprintf(out, cap, "none");
}

void fsrsem_note(uint64_t vs_hash, uint64_t fs_hash, unsigned groups, const FsrSemDraw *d, FsrSemVerdict v, unsigned bits,
                 uint64_t frame) {
    lk();
    int idx = -1;
    for (int i = 0; i < JOURNAL_SIGS && jr[i].used; i++)
        if (jr[i].vs == vs_hash && jr[i].fs == fs_hash) { idx = i; break; }
    int fresh = 0;
    if (idx < 0) {
        for (int i = 0; i < JOURNAL_SIGS; i++)
            if (!jr[i].used) { idx = i; break; }
        if (idx < 0) {
            if (!jr_full) jr_full = 1, rt_log("fsr semantic: journal full (%d signatures): new ones are not listed", JOURNAL_SIGS);
            unlk();
            return;
        }
        jr[idx].used = 1, jr[idx].vs = vs_hash, jr[idx].fs = fs_hash, fresh = 1;
    }
    jr[idx].count[v]++;
    jr[idx].groups = groups;
    jr[idx].bits |= bits;
    if (fresh) {
        char g[96];
        groups_text(groups, g, sizeof g);
        rt_log("fsr semantic: new signature vs %016llx fs %016llx: %s (src %d dst %d eq %d), depth test %d write %d, target format "
               "%d, draw type %d; listed by: %s; first verdict: %s", (unsigned long long)vs_hash, (unsigned long long)fs_hash,
               d->blend ? "blend on" : "blend off", d->src_rgb, d->dst_rgb, d->eq_rgb, d->depth_test, d->depth_write, d->color_fmt,
               d->draw_type, g, VERDICT[v]);
    }
    if (frame / JOURNAL_PERIOD != jr_period) {   // the draws a list names: what the replay did with them since the last line
        jr_period = frame / JOURNAL_PERIOD;
        for (int i = 0; i < JOURNAL_SIGS && jr[i].used; i++) {
            if (!jr[i].groups) continue;
            char b[256], g[96];
            int n = 0, any = 0;
            for (int k = 0; k < FSRS_V_VERDICTS; k++)
                if (jr[i].count[k] != jr[i].shown[k]) {
                    n += snprintf(b + n, sizeof b - (size_t)n, "%s%s %llu", any ? ", " : "", VERDICT[k],
                                  (unsigned long long)(jr[i].count[k] - jr[i].shown[k]));
                    jr[i].shown[k] = jr[i].count[k], any = 1;
                    if (n >= (int)sizeof b - 40) break;
                }
            groups_text(jr[i].groups, g, sizeof g);
            if (any)
                rt_log("fsr semantic: vs %016llx fs %016llx (%s) since the last line: %s", (unsigned long long)jr[i].vs,
                       (unsigned long long)jr[i].fs, g, b);
        }
        for (int i = 0; i < JOURNAL_SIGS && jr[i].used; i++)   // the unlisted ones only count: their lines were the first ones
            if (!jr[i].groups)
                for (int k = 0; k < FSRS_V_VERDICTS; k++) jr[i].shown[k] = jr[i].count[k];
    }
    unlk();
}

// ---- resources: a small pipeline and, per render size, the coverage images and the map
#define SIZES 4
typedef struct {
    uint32_t w, h;
    VkImage cov[FSRM_TARGETS], view, map;                       // cov: one image per mask, a layer per group
    VmaAllocation cov_mem[FSRM_TARGETS], view_mem, map_mem;
    VkImageView layer[FSRM_TARGETS][FSRS_GROUPS], array[FSRM_TARGETS], view_view, map_view;
    uint64_t used;
} Sz;

static struct {
    int ok;                         // -1 not set up, 0 failed, 1 ready
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipe;
    VkSampler samp;
    Sz sz[SIZES];
    uint64_t uses;
    int logged;                     // the last run state logged
    // the frame between fsrsem_prepare and fsrsem_run (one thread)
    Sz *z;
    int have;
    unsigned used;                  // FSRSEM_BIT_* of the images that got draws
    unsigned dests;                 // FSRM_DEST_* of the masks the prepared frame's sources feed
    int view;                       // the diagnostic view is on this frame
    float level[FSRM_TARGETS][FSRS_GROUPS];
} S = {.ok = -1};

static int make_image(uint32_t w, uint32_t h, uint32_t layers, VkImageUsageFlags usage, VkImage *img, VmaAllocation *mem) {
    const VkCtx *c = vk_ctx();
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                            .format = VK_FORMAT_R8_UNORM, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = layers,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    return vmaCreateImage(c->vma, &ii, &ai, img, mem, NULL) == VK_SUCCESS;
}

static int make_view(VkImage img, VkImageViewType type, uint32_t base, uint32_t count, VkImageView *view) {
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = type,
                                .format = VK_FORMAT_R8_UNORM,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, base, count}};
    return vkCreateImageView(vk_ctx()->device, &vi, NULL, view) == VK_SUCCESS;
}

static void free_sz(Sz *z) {
    const VkCtx *c = vk_ctx();
    vkDeviceWaitIdle(c->device);   // the evicted images may still be in flight
    for (int t = 0; t < FSRM_TARGETS; t++) {
        for (int g = 0; g < FSRS_GROUPS; g++)
            if (z->layer[t][g]) vkDestroyImageView(c->device, z->layer[t][g], NULL);
        if (z->array[t]) vkDestroyImageView(c->device, z->array[t], NULL);
        if (z->cov[t]) vmaDestroyImage(c->vma, z->cov[t], z->cov_mem[t]);
    }
    if (z->view_view) vkDestroyImageView(c->device, z->view_view, NULL);
    if (z->view) vmaDestroyImage(c->vma, z->view, z->view_mem);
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
    // the coverage images are drawn into (colour attachment), cleared (transfer destination) and read by the merge pass
    const VkImageUsageFlags draw = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    int ok = 1;
    for (int t = 0; t < FSRM_TARGETS && ok; t++) {
        ok = make_image(w, h, FSRS_GROUPS, draw, &z->cov[t], &z->cov_mem[t]) &&
             make_view(z->cov[t], VK_IMAGE_VIEW_TYPE_2D_ARRAY, 0, FSRS_GROUPS, &z->array[t]);
        for (int g = 0; g < FSRS_GROUPS && ok; g++) ok = make_view(z->cov[t], VK_IMAGE_VIEW_TYPE_2D, (uint32_t)g, 1, &z->layer[t][g]);
    }
    ok = ok && make_image(w, h, 1, draw, &z->view, &z->view_mem) && make_view(z->view, VK_IMAGE_VIEW_TYPE_2D, 0, 1, &z->view_view) &&
         make_image(w, h, 1, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &z->map, &z->map_mem) &&
         make_view(z->map, VK_IMAGE_VIEW_TYPE_2D, 0, 1, &z->map_view);
    if (!ok) {
        free_sz(z);
        return NULL;
    }
    VkImage im[4] = {z->cov[FSRM_REACTIVE], z->cov[FSRM_TC], z->view, z->map};
    uint32_t layers[4] = {FSRS_GROUPS, FSRS_GROUPS, 1, 1};
    VkImageMemoryBarrier2 ib[4];
    for (int i = 0; i < 4; i++)
        ib[i] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = im[i],
                                        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers[i]}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 4, .pImageMemoryBarriers = ib};
    vkCmdPipelineBarrier2(cb, &di);
    z->w = w, z->h = h, z->used = ++S.uses;
    return z;
}

#define PUSH_BYTES 112u   // dlaa_sem.comp's block: 28 floats

static int init(void) {
    if (S.ok >= 0) return S.ok;
    S.ok = 0;
    const VkCtx *c = vk_ctx();
    VkDescriptorSetLayoutBinding b[6];
    for (uint32_t i = 0; i < 6; i++)
        b[i] = (VkDescriptorSetLayoutBinding){i, i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                              1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 6, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, PUSH_BYTES};
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
                              .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof dlaa_sem_spv,
                                   .pCode = dlaa_sem_spv};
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
    rt_log("fsr semantic: the merge pass could not be set up: the semantic sources and the coverage view do nothing");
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

int fsrsem_prepare(VkCommandBuffer cb, uint32_t w, uint32_t h, int take_reactive, int take_tc, FsrSemTargets *t) {
    memset(t, 0, sizeof *t);
    S.have = 0, S.z = NULL, S.used = 0, S.dests = 0, S.view = 0;
    unsigned takes = (take_reactive ? FSRM_DEST_REACTIVE : 0u) | (take_tc ? FSRM_DEST_TC : 0u);
    if (!fsrsem_active(takes)) return 0;
    // The frame's settings, as the replay's threads saw them: the strengths the merge pass applies and the images to clear.
    lk();
    refresh();
    unsigned dests = C.src_dests & takes;
    int view = C.view && C.any_list;
    memcpy(S.level, C.level, sizeof S.level);
    unlk();
    if (!dests && !view) return 0;   // only the journal is on: draws are looked at, none is recorded
    if (!init()) return 0;
    Sz *z = size_for(cb, w, h);
    if (!z) {
        rt_log("fsr semantic: the coverage images could not be made: the semantic sources and the coverage view do nothing");
        return 0;
    }
    VkClearColorValue one = {{1, 1, 1, 1}};
    VkImageSubresourceRange layers = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, FSRS_GROUPS};
    VkImageSubresourceRange single = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    for (int m = 0; m < FSRM_TARGETS; m++) {
        if (!(dests >> m & 1u)) continue;   // FSRM_DEST_REACTIVE is bit 0 and FSRM_DEST_TC bit 1, as FSRM_REACTIVE, FSRM_TC
        vkCmdClearColorImage(cb, z->cov[m], VK_IMAGE_LAYOUT_GENERAL, &one, 1, &layers);
        for (int g = 0; g < FSRS_GROUPS; g++) t->layer[m][g] = z->layer[m][g];
    }
    if (view) {
        vkCmdClearColorImage(cb, z->view, VK_IMAGE_LAYOUT_GENERAL, &one, 1, &single);
        t->view = z->view_view;
    }
    barrier(cb);
    S.have = 1, S.z = z, S.dests = dests, S.view = view;
    return 1;
}

void fsrsem_executed(unsigned used) { S.used = used; }

unsigned fsrsem_run(const FsrSemFrame *f, VkImageView *map) {
    *map = VK_NULL_HANDLE;
    if (!S.have) return 0;
    S.have = 0;
    Sz *z = S.z;
    // the masks written: a mask whose sources are on and whose image got draws this frame; the view is drawn whenever it is on
    unsigned layer_bits[FSRM_TARGETS] = {0, 0};
    for (int g = 0; g < FSRS_GROUPS; g++) {
        layer_bits[FSRM_REACTIVE] |= FSRSEM_BIT_R(g);
        layer_bits[FSRM_TC] |= FSRSEM_BIT_TC(g);
    }
    int wr = (S.dests & FSRM_DEST_REACTIVE) && (S.used & layer_bits[FSRM_REACTIVE]);
    int wt = (S.dests & FSRM_DEST_TC) && (S.used & layer_bits[FSRM_TC]);
    int wm = S.view;
    int state = (wr ? 1 : 0) | (wt ? 2 : 0) | (wm ? 4 : 0) | (S.dests & FSRM_DEST_REACTIVE ? 8 : 0) | (S.dests & FSRM_DEST_TC ? 16 : 0);
    if (state != S.logged) {
        S.logged = state;
        rt_log("fsr semantic: pass state: Reactive %s, T&C %s, coverage map %s (a mask is written only in a frame in which a draw of a "
               "group that feeds it was recorded; sources on: Reactive %s, T&C %s)",
               wr ? "written" : "not written", wt ? "written" : "not written", wm ? "drawn" : "off",
               S.dests & FSRM_DEST_REACTIVE ? "yes" : "none", S.dests & FSRM_DEST_TC ? "yes" : "none");
    }
    if (!wr && !wt && !wm) return 0;
    VkCommandBuffer cb = f->cb;
    VkDescriptorImageInfo cr = {S.samp, z->array[FSRM_REACTIVE], VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ct = {S.samp, z->array[FSRM_TC], VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo cv = {S.samp, z->view_view, VK_IMAGE_LAYOUT_GENERAL};   // an image not drawn this frame is not read
    VkDescriptorImageInfo mo = {VK_NULL_HANDLE, f->mask_view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo to = {VK_NULL_HANDLE, f->tc_view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo mp = {VK_NULL_HANDLE, z->map_view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr_set[6];
    const VkDescriptorImageInfo *info[6] = {&cr, &ct, &cv, &mo, &to, &mp};
    for (uint32_t i = 0; i < 6; i++)
        wr_set[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1,
                                           .descriptorType = i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                                   : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                           .pImageInfo = info[i]};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, S.pipe);
    rec_push(vk_pipeline_push_fn(), cb, VK_PIPELINE_BIND_POINT_COMPUTE, S.layout, 0, 6, wr_set);
    float pc[PUSH_BYTES / 4] = {(float)f->w, (float)f->h, 0.0f, 0.0f,
                                wr ? 1.0f : 0.0f, wr && (f->masks_in & FSRM_DEST_REACTIVE) ? 1.0f : 0.0f,
                                wt ? 1.0f : 0.0f, wt && (f->masks_in & FSRM_DEST_TC) ? 1.0f : 0.0f,
                                wm ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f};
    for (int g = 0; g < FSRS_GROUPS; g++) {
        // a group feeds a mask only when its source is on, which a strength above zero says (a source that is off is recorded
        // nowhere, its layer is untouched and stays 1); lr at floats 12..19, lt at 20..27
        pc[12 + g] = wr ? S.level[FSRM_REACTIVE][g] : 0.0f;
        pc[20 + g] = wt ? S.level[FSRM_TC][g] : 0.0f;
    }
    vkCmdPushConstants(cb, S.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    vkCmdDispatch(cb, (f->w + 7) / 8, (f->h + 7) / 8, 1);
    barrier(cb);
    if (wm) *map = z->map_view;
    return (wr ? FSRM_DEST_REACTIVE : 0u) | (wt ? FSRM_DEST_TC : 0u);
}
