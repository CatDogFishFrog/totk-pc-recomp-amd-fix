// The sources of FSR's Reactive and T&C mask inputs: the table, the settings behind it and the per-frame plan the mask
// pass (vk_dlaa.c mv_pass, shaders/dlaa_mv.comp) and the alpha replay (vk_exec_draw.c alpha_draw) work from. The
// description of the idea and of the headers' words is in fsr_mask.h; what the masks hold and what is established
// about it is in docs/dlaa.md.
#include <ctype.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "fsr_mask.h"
#include "fsr_mask_flow.h"
#include "fsr_mask_group.h"
#include "fsr_mask_resid.h"
#include "fsr_mask_sem.h"

// The bands of the G-buffer's green channel (0..255) that select a class. Measured on single frames: Link 253, other
// characters and creatures 125, held items 160, foliage 32, terrain 0 (dlaa_mv.comp, docs/dlaa.md). The three character
// bands are contiguous and together are exactly the single threshold the characters' mask had before (above 64), so
// with all three on the characters' mask is unchanged; the borders between them are the midpoints of the measured
// values. Foliage is a narrow comparison round its one measured value, not a threshold, so that it cannot grow into
// the character bands or into classes nobody measured; if foliage is missing in the Debug view, widen it here.
static const struct { int lo, hi; } BANDS[FSRM_CLASSES] = {
    [FSRM_CLASS_LINK] = {207, 255},
    [FSRM_CLASS_CREATURE] = {65, 142},
    [FSRM_CLASS_HELD] = {143, 206},
    [FSRM_CLASS_FOLIAGE] = {28, 36},
};

// The most each mask is given: FSR's guide advises against 1.0 for a reactive value (it would take the history off those
// pixels entirely); the T&C mask has no such advice, and 1 is its top.
static const float TOP[FSRM_TARGETS] = {0.9f, 1.0f};

#define R FSRM_REACTIVE
#define T FSRM_TC
#define G FSRM_GBUFFER_CLASS
#define A FSRM_ALPHA_REPLAY
#define D FSRM_DRAW_TYPE
#define L FSRM_ADDITIVE_LIGHT
// The table. The order is the order of the rows in the menu: each target's sources together. Every key has a row in
// cfg.c (known, groups, metas) and in totk.ini.example; the level keys are percent.
static const FsrMaskSource SRC[] = {
    {"TOTK_FSR_MASK_R_LINK", R, G, FSRM_CLASS_LINK, UI_MENU_FSRM_L_LINK, UI_MENU_FSRM_R_LINK_DESC, NULL, 0, 0},
    {"TOTK_FSR_MASK_R_CREATURES", R, G, FSRM_CLASS_CREATURE, UI_MENU_FSRM_L_CREATURE, UI_MENU_FSRM_R_CREATURE_DESC, NULL, 0, 0},
    {"TOTK_FSR_MASK_R_HELD", R, G, FSRM_CLASS_HELD, UI_MENU_FSRM_L_HELD, UI_MENU_FSRM_R_HELD_DESC, NULL, 0, 0},
    {"TOTK_FSR_MASK_R_FOLIAGE", R, G, FSRM_CLASS_FOLIAGE, UI_MENU_FSRM_L_FOLIAGE, UI_MENU_FSRM_R_FOLIAGE_DESC,
     "TOTK_FSR_MASK_R_FOLIAGE_LEVEL", UI_MENU_FSRM_LEVEL, UI_MENU_FSRM_R_FOLIAGE_LEVEL_DESC},
    {"TOTK_FSR_MASK_R_ALPHA_BLEND", R, A, FSRM_ALPHA_BLEND, UI_MENU_FSRM_L_ALPHA_BLEND, UI_MENU_FSRM_R_ALPHA_BLEND_DESC, NULL, 0, 0},
    {"TOTK_FSR_MASK_R_ALPHA_ADD", R, A, FSRM_ALPHA_ADD, UI_MENU_FSRM_L_ALPHA_ADD, UI_MENU_FSRM_R_ALPHA_ADD_DESC, NULL, 0, 0},
    // Method 4, the additive light replay: the two sources that take every draw of a blend kind, then the four that take
    // only the draws whose fragment shader is on their list (the setting named last; the lists are in totk.ini).
    {"TOTK_FSR_MASK_R_ADD_PLAIN", R, L, FSRM_LIGHT_PLAIN, UI_MENU_FSRM_L_ADD_PLAIN, UI_MENU_FSRM_R_ADD_PLAIN_DESC, NULL, 0, 0, NULL},
    {"TOTK_FSR_MASK_R_ADD_ALPHA", R, L, FSRM_LIGHT_ALPHA, UI_MENU_FSRM_L_ADD_ALPHA, UI_MENU_FSRM_R_ADD_ALPHA_DESC, NULL, 0, 0, NULL},
    {"TOTK_FSR_MASK_R_ADD_SPARKS", R, L, FSRM_LIGHT_SPARKS, UI_MENU_FSRM_L_ADD_SPARKS, UI_MENU_FSRM_R_ADD_SPARKS_DESC, NULL, 0, 0,
     "TOTK_FSR_ADD_SHADERS_SPARKS"},
    {"TOTK_FSR_MASK_R_ADD_ELECTRIC", R, L, FSRM_LIGHT_ELECTRIC, UI_MENU_FSRM_L_ADD_ELECTRIC, UI_MENU_FSRM_R_ADD_ELECTRIC_DESC, NULL, 0, 0,
     "TOTK_FSR_ADD_SHADERS_ELECTRIC"},
    {"TOTK_FSR_MASK_R_ADD_MAGIC", R, L, FSRM_LIGHT_MAGIC, UI_MENU_FSRM_L_ADD_MAGIC, UI_MENU_FSRM_R_ADD_MAGIC_DESC, NULL, 0, 0,
     "TOTK_FSR_ADD_SHADERS_MAGIC"},
    {"TOTK_FSR_MASK_R_ADD_OTHER", R, L, FSRM_LIGHT_OTHER, UI_MENU_FSRM_L_ADD_OTHER, UI_MENU_FSRM_R_ADD_OTHER_DESC, NULL, 0, 0,
     "TOTK_FSR_ADD_SHADERS_OTHER"},
    {"TOTK_FSR_MASK_R_DRAW_LINE_LOOP", R, D, FSRM_DRAW_LINE_LOOP, UI_MENU_FSRM_L_DRAW_LINE_LOOP, UI_MENU_FSRM_R_DRAW_LINE_LOOP_DESC, NULL, 0, 0},
    {"TOTK_FSR_MASK_R_DRAW_BYTE_INDEX", R, D, FSRM_DRAW_BYTE_INDEX, UI_MENU_FSRM_L_DRAW_BYTE_INDEX, UI_MENU_FSRM_R_DRAW_BYTE_INDEX_DESC, NULL, 0, 0},
    {"TOTK_FSR_MASK_R_DRAW_INDIRECT", R, D, FSRM_DRAW_INDIRECT, UI_MENU_FSRM_L_DRAW_INDIRECT, UI_MENU_FSRM_R_DRAW_INDIRECT_DESC, NULL, 0, 0},
    {"TOTK_FSR_MASK_TC_FOLIAGE", T, G, FSRM_CLASS_FOLIAGE, UI_MENU_FSRM_L_FOLIAGE, UI_MENU_FSRM_TC_FOLIAGE_DESC,
     "TOTK_FSR_MASK_TC_FOLIAGE_LEVEL", UI_MENU_FSRM_LEVEL, UI_MENU_FSRM_TC_FOLIAGE_LEVEL_DESC},
    {"TOTK_FSR_MASK_TC_ALPHA_BLEND", T, A, FSRM_ALPHA_BLEND, UI_MENU_FSRM_L_ALPHA_BLEND, UI_MENU_FSRM_TC_ALPHA_BLEND_DESC, NULL, 0, 0},
    {"TOTK_FSR_MASK_TC_ALPHA_ADD", T, A, FSRM_ALPHA_ADD, UI_MENU_FSRM_L_ALPHA_ADD, UI_MENU_FSRM_TC_ALPHA_ADD_DESC, NULL, 0, 0},
    {"TOTK_FSR_MASK_TC_DRAW_LINE_LOOP", T, D, FSRM_DRAW_LINE_LOOP, UI_MENU_FSRM_L_DRAW_LINE_LOOP, UI_MENU_FSRM_TC_DRAW_LINE_LOOP_DESC, NULL, 0, 0},
    {"TOTK_FSR_MASK_TC_DRAW_BYTE_INDEX", T, D, FSRM_DRAW_BYTE_INDEX, UI_MENU_FSRM_L_DRAW_BYTE_INDEX, UI_MENU_FSRM_TC_DRAW_BYTE_INDEX_DESC, NULL, 0, 0},
    {"TOTK_FSR_MASK_TC_DRAW_INDIRECT", T, D, FSRM_DRAW_INDIRECT, UI_MENU_FSRM_L_DRAW_INDIRECT, UI_MENU_FSRM_TC_DRAW_INDIRECT_DESC, NULL, 0, 0},
};

// The settings of a method as a whole, shown under the sources of that method and mask. The additive light signal is one
// image shared by every light source, so its strength and threshold cannot differ per source: they are the method's.
static const FsrMaskParam PARAMS[] = {
    {"TOTK_FSR_ADD_LEVEL", R, L, UI_MENU_FSRM_ADD_LEVEL, UI_MENU_FSRM_ADD_LEVEL_DESC, 0, 90, 5},
    {"TOTK_FSR_ADD_THRESHOLD", R, L, UI_MENU_FSRM_ADD_THRESHOLD, UI_MENU_FSRM_ADD_THRESHOLD_DESC, 0, 90, 5},
};
#undef R
#undef T
#undef G
#undef A
#undef D
#undef L
#define NSRC ((int)(sizeof SRC / sizeof SRC[0]))
#define NPARAM ((int)(sizeof PARAMS / sizeof PARAMS[0]))

int fsrmask_param_count(void) { return NPARAM; }
const FsrMaskParam *fsrmask_param(int i) { return i >= 0 && i < NPARAM ? &PARAMS[i] : NULL; }

// The methods with a file of their own (one provider each): their sources and diagnostic switches join the table above in
// the menu. A new such method is one line here.
static const struct {
    int (*sources)(void);
    const FsrMaskSource *(*source)(int);
    int (*diags)(void);
    const FsrMaskDiag *(*diag)(int);
} PROVIDERS[] = {
    {fsrgroup_source_count, fsrgroup_source, fsrgroup_diag_count, fsrgroup_diag},
    {fsrresid_source_count, fsrresid_source, fsrresid_diag_count, fsrresid_diag},
    {fsrflow_source_count, fsrflow_source, fsrflow_diag_count, fsrflow_diag},
    {fsrsem_source_count, fsrsem_source, fsrsem_diag_count, fsrsem_diag},
};
#define NPROV ((int)(sizeof PROVIDERS / sizeof PROVIDERS[0]))

int fsrmask_source_count(void) {
    int n = NSRC;
    for (int p = 0; p < NPROV; p++) n += PROVIDERS[p].sources();
    return n;
}

// Target-major: every Reactive source (the table's first, then each provider's), then every T&C source, so that the
// menu's two headings stand once each whichever file a source comes from.
const FsrMaskSource *fsrmask_source(int i) {
    if (i < 0) return NULL;
    for (int t = 0; t < FSRM_TARGETS; t++) {
        for (int k = 0; k < NSRC; k++)
            if (SRC[k].target == (FsrMaskTarget)t && i-- == 0) return &SRC[k];
        for (int p = 0; p < NPROV; p++)
            for (int k = 0, n = PROVIDERS[p].sources(); k < n; k++) {
                const FsrMaskSource *s = PROVIDERS[p].source(k);
                if (s->target == (FsrMaskTarget)t && i-- == 0) return s;
            }
    }
    return NULL;
}

int fsrmask_diag_count(void) {
    int n = 0;
    for (int p = 0; p < NPROV; p++) n += PROVIDERS[p].diags();
    return n;
}

const FsrMaskDiag *fsrmask_diag(int i) {
    if (i < 0) return NULL;
    for (int p = 0; p < NPROV; p++) {
        int n = PROVIDERS[p].diags();
        if (i < n) return PROVIDERS[p].diag(i);
        i -= n;
    }
    return NULL;
}

float fsrmask_level_cap(FsrMaskTarget t) { return (unsigned)t < FSRM_TARGETS ? TOP[t] : 0.0f; }

int fsrmask_class_band(FsrMaskClass c, int *lo, int *hi) {
    if ((unsigned)c >= FSRM_CLASSES) return 0;
    *lo = BANDS[c].lo, *hi = BANDS[c].hi;
    return 1;
}

static unsigned dest_bit(FsrMaskTarget t) { return t == FSRM_TC ? FSRM_DEST_TC : FSRM_DEST_REACTIVE; }

// A percent setting as a fraction in 0..top.
static float clamp01(float v, float top) { return v <= 0 ? 0.0f : v >= top ? top : v; }

// The highest threshold of the additive light signal: at 1 nothing could pass.
#define LIGHT_FLOOR_MAX 0.95f

// TOTK_FSR_ALPHA=0, the switch of the alpha replay before it had a row per source: both alpha sources off, whatever
// their own settings say. Kept so a totk.ini or a test script that sets it still does.
static int alpha_switched_off(void) {
    const char *v = cfg_get("TOTK_FSR_ALPHA");
    return v && !strcmp(v, "0");
}
int fsrmask_alpha_off(void) { return alpha_switched_off(); }

static float level_of(const FsrMaskSource *s, float char_level) {
    if (s->method == FSRM_GBUFFER_CLASS && s->what < FSRM_CHARACTER_CLASSES) return char_level;   // Character trails
    if (!s->level_key) return TOP[s->target];
    double v = cfg_double(s->level_key) / 100.0;
    return v <= 0 ? 0.0f : v >= TOP[s->target] ? TOP[s->target] : (float)v;
}

void fsrmask_plan(FsrMaskPlan *p, int fsr, float char_level, int take_reactive, int take_tc) {
    memset(p, 0, sizeof *p);
    for (int i = 0; i < FSRM_CLASSES; i++) p->cls[i].lo = BANDS[i].lo, p->cls[i].hi = BANDS[i].hi;
    p->alpha_cap[FSRM_REACTIVE] = TOP[FSRM_REACTIVE], p->alpha_cap[FSRM_TC] = TOP[FSRM_TC];
    if (!fsr) {   // DLSS has the one bias mask: the characters, all three classes, at the Character trails strength
        for (int i = 0; i < FSRM_CHARACTER_CLASSES; i++) p->cls[i].reactive = char_level;
        p->footprint = char_level;
        p->classes_dests = char_level > 0 ? FSRM_DEST_REACTIVE : 0;
        return;
    }
    // The settings, read again when one changed (this runs on one thread, so the copy needs no lock)
    static unsigned seen = ~0u;
    static int on[NSRC], legacy_off;
    static float lvl[NSRC];
    static float light_level, light_floor;   // the additive light signal's strength and threshold (the method's PARAMS)
    static float seen_char = -1.0f;
    unsigned v = cfg_version();
    if (v != seen || char_level != seen_char) {
        for (int i = 0; i < NSRC; i++) on[i] = cfg_bool(SRC[i].key), lvl[i] = level_of(&SRC[i], char_level);
        legacy_off = alpha_switched_off();
        light_level = clamp01((float)(cfg_double("TOTK_FSR_ADD_LEVEL") / 100.0), TOP[FSRM_REACTIVE]);
        light_floor = clamp01((float)(cfg_double("TOTK_FSR_ADD_THRESHOLD") / 100.0), LIGHT_FLOOR_MAX);
        seen = v, seen_char = char_level;
    }
    for (int i = 0; i < NSRC; i++) {
        const FsrMaskSource *s = &SRC[i];
        if (!on[i] || !(s->target == FSRM_TC ? take_tc : take_reactive)) continue;
        unsigned d = dest_bit(s->target);
        if (s->method == FSRM_GBUFFER_CLASS) {
            if (lvl[i] <= 0) continue;
            if (s->target == FSRM_TC) p->cls[s->what].tc = lvl[i];
            else p->cls[s->what].reactive = lvl[i];
            p->classes_dests |= d;
        } else if (s->method == FSRM_ALPHA_REPLAY) {
            if (!legacy_off) p->alpha_dests |= d;
        } else if (s->method == FSRM_ADDITIVE_LIGHT) {
            if (light_level > 0) p->light_dests |= d;   // which draws it records: fsrmask_light_dests, per draw
        }
        // FSRM_DRAW_TYPE: no coverage of its own, so nothing in the plan; the replay asks fsrmask_draw_dests per draw
    }
    p->light_level = light_level, p->light_floor = light_floor;
    for (int i = 0; i < FSRM_CHARACTER_CLASSES; i++)
        if (p->cls[i].reactive > 0) p->footprint = char_level;   // where an enabled character class just was
    p->alpha_dests |= fsrgroup_plan_dests(take_reactive, take_tc);   // draw groups (fsr_mask_group.c) are alpha replay too
    p->alpha_dests |= fsrflow_plan_dests(take_reactive, take_tc);    // so are the data-flow draws (fsr_mask_flow.c): their coverage
                                                                     // goes into the same R8 images, as binary coverage
    p->sem_dests = fsrsem_plan_dests(take_reactive, take_tc);        // the semantic replay has images and a pass of its own
}

// The replay's destinations per blend kind and per draw type, from the settings. The replay asks for every blend draw on
// several threads, so it keeps one answer per cfg_version: whoever sees a stale answer works it out again (the same one
// from the same settings) and publishes it. The cache holds the blend kinds first, then the draw types.
#define DEST_SLOTS (FSRM_ALPHA_CLASSES + FSRM_DRAW_TYPES)
static _Atomic unsigned dest_cache[DEST_SLOTS];
static _Atomic unsigned dest_seen = ~0u;

static unsigned dest_slot(int slot) {
    unsigned v = cfg_version();
    if (atomic_load_explicit(&dest_seen, memory_order_acquire) != v) {
        unsigned d[DEST_SLOTS] = {0};
        for (int i = 0; i < NSRC; i++) {
            if (!cfg_bool(SRC[i].key)) continue;
            if (SRC[i].method == FSRM_ALPHA_REPLAY) {
                if (!alpha_switched_off()) d[SRC[i].what] |= dest_bit(SRC[i].target);
            } else if (SRC[i].method == FSRM_DRAW_TYPE) {
                d[FSRM_ALPHA_CLASSES + SRC[i].what] |= dest_bit(SRC[i].target);
            }
        }
        for (int i = 0; i < DEST_SLOTS; i++) atomic_store_explicit(&dest_cache[i], d[i], memory_order_relaxed);
        atomic_store_explicit(&dest_seen, v, memory_order_release);
    }
    return atomic_load_explicit(&dest_cache[slot], memory_order_relaxed);
}

unsigned fsrmask_alpha_dests(int blend_class) {
    return (unsigned)blend_class < FSRM_ALPHA_CLASSES ? dest_slot(blend_class) : 0;
}

unsigned fsrmask_draw_dests(int draw_type) {
    return (unsigned)draw_type < FSRM_DRAW_TYPES ? dest_slot(FSRM_ALPHA_CLASSES + draw_type) : 0;
}

// ---- the additive light replay's choice of draws (method 4)
// Which draws go into the light image is decided per draw, on several threads, from the settings: the sources that take
// every draw of a blend kind (a destination mask per kind) and the sources that take a draw whose fragment shader is on
// their list. The answers are kept per cfg_version. A whoever-sees-a-stale-answer thread works them out again under
// lt_lock (the lists are arrays, which an atomic cannot publish); the lock also covers the list reads.
#define LIGHT_LIST_MAX 64   // hashes read from one list; the rest of a longer one is ignored
static struct {
    unsigned by_kind[FSRM_ADD_KINDS];                  // destinations of the sources that take every draw of a blend kind
    unsigned list_dests[FSRM_LIGHT_LISTS];             // destinations of a list source that is on and holds a hash
    int n[FSRM_LIGHT_LISTS];
    uint64_t hash[FSRM_LIGHT_LISTS][LIGHT_LIST_MAX];
} LT;
static atomic_flag lt_lock = ATOMIC_FLAG_INIT;
static _Atomic unsigned lt_seen = ~0u, lt_any, lt_log;

static void lt_acquire(void) { while (atomic_flag_test_and_set_explicit(&lt_lock, memory_order_acquire)) {} }
static void lt_release(void) { atomic_flag_clear_explicit(&lt_lock, memory_order_release); }

// Hashes in hex, separated by anything that is not a hex digit ("0x" prefixes allowed); returns how many were read.
int fsrmask_parse_hashes(const char *text, uint64_t *out, int max) {
    int n = 0;
    while (text && *text && n < max) {
        if (!isxdigit((unsigned char)*text)) { text++; continue; }
        char *end;
        uint64_t v = strtoull(text, &end, 16);
        if (end == text) { text++; continue; }
        text = end;
        if (v) out[n++] = v;
    }
    return n;
}

// The answers again from the settings when they changed; called with lt_lock held.
static void light_refresh(void) {
    unsigned v = cfg_version();
    if (atomic_load_explicit(&lt_seen, memory_order_relaxed) == v) return;
    memset(&LT, 0, sizeof LT);
    unsigned any = 0;
    int live = cfg_double("TOTK_FSR_ADD_LEVEL") > 0;   // at strength 0 the light gives nothing: no draw is recorded
    for (int i = 0; i < NSRC; i++) {
        const FsrMaskSource *s = &SRC[i];
        if (s->method != FSRM_ADDITIVE_LIGHT || !live || !cfg_bool(s->key)) continue;
        unsigned d = dest_bit(s->target);
        if (!s->select_key) {
            LT.by_kind[s->what == FSRM_LIGHT_PLAIN ? FSRM_ADD_PLAIN : FSRM_ADD_ALPHA] |= d;
            any |= d;
        } else {
            int l = s->what - FSRM_LIGHT_SPARKS;   // an empty list takes no draw, so the source counts for nothing
            LT.n[l] = fsrmask_parse_hashes(cfg_get(s->select_key), LT.hash[l], LIGHT_LIST_MAX);
            if (LT.n[l] > 0) LT.list_dests[l] |= d, any |= d;
        }
    }
    atomic_store_explicit(&lt_any, any, memory_order_relaxed);
    atomic_store_explicit(&lt_log, cfg_bool("TOTK_FSR_ADD_LOG") ? 1u : 0u, memory_order_relaxed);
    atomic_store_explicit(&lt_seen, v, memory_order_release);
}

static void light_ensure(void) {
    if (atomic_load_explicit(&lt_seen, memory_order_acquire) == cfg_version()) return;
    lt_acquire();
    light_refresh();
    lt_release();
}

unsigned fsrmask_light_dests(int kind, uint64_t fs_hash) {
    unsigned d = 0;
    lt_acquire();
    light_refresh();
    if ((unsigned)kind < FSRM_ADD_KINDS) d = LT.by_kind[kind];
    for (int l = 0; l < FSRM_LIGHT_LISTS && fs_hash; l++) {
        if (!LT.list_dests[l]) continue;
        for (int j = 0; j < LT.n[l]; j++)
            if (LT.hash[l][j] == fs_hash) {
                d |= LT.list_dests[l];
                break;
            }
    }
    lt_release();
    return d;
}

unsigned fsrmask_light_any(void) {
    light_ensure();
    return atomic_load_explicit(&lt_any, memory_order_relaxed);
}

int fsrmask_light_log(void) {
    light_ensure();
    return (int)atomic_load_explicit(&lt_log, memory_order_relaxed);
}

uint64_t fsrmask_spirv_hash(const uint32_t *words, uint64_t count) {
    const uint8_t *b = (const uint8_t *)words;
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint64_t i = 0; words && i < count * 4; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}
