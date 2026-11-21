// Method 7 of the FSR mask sources: draws that read the scene as it has been drawn so far, found by data flow. See
// fsr_mask_flow.h for the idea, docs/dlaa.md ("Method 7") for what is and is not established.
#include "fsr_mask_flow.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "cfg.h"
#include "host.h"

#define R FSRM_REACTIVE
#define T FSRM_TC
#define F FSRM_DATA_FLOW
// Every key has a row in cfg.c (known, groups, metas) and in totk.ini.example or docs/settings.md. The order is the
// order of the rows in the menu: each mask's sources together (fsrmask_source). A reader that is both a copy reader and
// a screen-space one is the second kind only (the classes do not overlap), so the three sources of a mask never take the
// same draw twice for different reasons.
static const FsrMaskSource SRC[] = {
    {"TOTK_FSR_MASK_R_FLOW_REFRACT", R, F, FSRF_REFRACT, UI_MENU_FSRM_L_FLOW_REFRACT, UI_MENU_FSRM_R_FLOW_REFRACT_DESC, NULL, 0, 0},
    {"TOTK_FSR_MASK_R_FLOW_SSR", R, F, FSRF_SSR, UI_MENU_FSRM_L_FLOW_SSR, UI_MENU_FSRM_R_FLOW_SSR_DESC, NULL, 0, 0},
    {"TOTK_FSR_MASK_R_FLOW_TARGET", R, F, FSRF_TARGET, UI_MENU_FSRM_L_FLOW_TARGET, UI_MENU_FSRM_R_FLOW_TARGET_DESC, NULL, 0, 0},
    {"TOTK_FSR_MASK_TC_FLOW_REFRACT", T, F, FSRF_REFRACT, UI_MENU_FSRM_L_FLOW_REFRACT, UI_MENU_FSRM_TC_FLOW_REFRACT_DESC, NULL, 0, 0},
    {"TOTK_FSR_MASK_TC_FLOW_SSR", T, F, FSRF_SSR, UI_MENU_FSRM_L_FLOW_SSR, UI_MENU_FSRM_TC_FLOW_SSR_DESC, NULL, 0, 0},
    {"TOTK_FSR_MASK_TC_FLOW_TARGET", T, F, FSRF_TARGET, UI_MENU_FSRM_L_FLOW_TARGET, UI_MENU_FSRM_TC_FLOW_TARGET_DESC, NULL, 0, 0},
};
#undef R
#undef T
#undef F
#define NSRC ((int)(sizeof SRC / sizeof SRC[0]))

// The optional restriction of each mask's data-flow sources to confirmed draws: hex fragment shader hashes.
static const char *const ONLY_KEY[FSRM_TARGETS] = {"TOTK_FSR_FLOW_ONLY_R", "TOTK_FSR_FLOW_ONLY_TC"};

static const FsrMaskDiag DIAG[] = {
    {"TOTK_FSR_FLOW_LOG", UI_MENU_FSRM_L_DIAG_FLOW_LOG, UI_MENU_FSRM_DIAG_FLOW_LOG_DESC},
};

int fsrflow_source_count(void) { return NSRC; }
const FsrMaskSource *fsrflow_source(int i) { return i >= 0 && i < NSRC ? &SRC[i] : NULL; }
int fsrflow_diag_count(void) { return (int)(sizeof DIAG / sizeof *DIAG); }
const FsrMaskDiag *fsrflow_diag(int i) { return i >= 0 && i < fsrflow_diag_count() ? &DIAG[i] : NULL; }

// ---- the settings, kept per cfg_version
// The draw path asks on every draw into the scene targets, so the answers are kept: whoever sees a stale copy works it out
// again under the lock (the lists are arrays, which an atomic cannot publish). The fast path reads only the atomics.
#define ONLY_MAX 64   // hashes read from one list; the rest of a longer one is ignored
static struct {
    unsigned on[FSRM_TARGETS];                   // FSRF_BIT bits of the classes a mask's enabled sources take
    int n_only[FSRM_TARGETS];                    // hashes in the mask's list, 0: no restriction
    uint64_t only[FSRM_TARGETS][ONLY_MAX];
} S;
static atomic_flag s_lock = ATOMIC_FLAG_INIT;
static _Atomic unsigned s_seen = ~0u, s_active, s_log;

static void s_acquire(void) { while (atomic_flag_test_and_set_explicit(&s_lock, memory_order_acquire)) {} }
static void s_release(void) { atomic_flag_clear_explicit(&s_lock, memory_order_release); }

// The copy of the settings again when one changed; called with s_lock held.
static void s_refresh(void) {
    unsigned v = cfg_version();
    if (atomic_load_explicit(&s_seen, memory_order_relaxed) == v) return;
    memset(&S, 0, sizeof S);
    unsigned any = 0;
    for (int i = 0; i < NSRC; i++)
        if (cfg_bool(SRC[i].key)) S.on[SRC[i].target] |= FSRF_BIT(SRC[i].what), any = 1;
    for (int t = 0; t < FSRM_TARGETS; t++) S.n_only[t] = fsrmask_parse_hashes(cfg_get(ONLY_KEY[t]), S.only[t], ONLY_MAX);
    unsigned log = cfg_bool("TOTK_FSR_FLOW_LOG") ? 1u : 0u;
    atomic_store_explicit(&s_log, log, memory_order_relaxed);
    atomic_store_explicit(&s_active, (any || log) && !fsrmask_alpha_off() ? 1u : 0u, memory_order_relaxed);
    atomic_store_explicit(&s_seen, v, memory_order_release);
}

static void s_ensure(void) {
    if (atomic_load_explicit(&s_seen, memory_order_acquire) == cfg_version()) return;
    s_acquire();
    s_refresh();
    s_release();
}

int fsrflow_active(void) {
    s_ensure();
    return (int)atomic_load_explicit(&s_active, memory_order_relaxed);
}

int fsrflow_journal_on(void) {
    s_ensure();
    return (int)atomic_load_explicit(&s_log, memory_order_relaxed);
}

unsigned fsrflow_plan_dests(int take_reactive, int take_tc) {
    s_acquire();
    s_refresh();
    unsigned d = 0;
    if (!fsrmask_alpha_off()) {
        if (S.on[FSRM_REACTIVE] && take_reactive) d |= FSRM_DEST_REACTIVE;
        if (S.on[FSRM_TC] && take_tc) d |= FSRM_DEST_TC;
    }
    s_release();
    return d;
}

unsigned fsrflow_dests(unsigned classes, uint64_t fs_hash) {
    s_acquire();
    s_refresh();
    unsigned d = 0;
    for (int t = 0; t < FSRM_TARGETS; t++) {
        if (!(S.on[t] & classes)) continue;
        int pass = S.n_only[t] == 0;   // no list: every draw of the class
        for (int j = 0; !pass && fs_hash && j < S.n_only[t]; j++) pass = S.only[t][j] == fs_hash;
        if (pass) d |= t == FSRM_TC ? FSRM_DEST_TC : FSRM_DEST_REACTIVE;
    }
    if (fsrmask_alpha_off()) d = 0;
    s_release();
    return d;
}

// ---- the tracker
// The images of this frame, by identity. Three sets: what holds the scene's colour (copies of the light target, and
// targets a draw filled from one), what holds its depth (copies of the depth), and the colour targets other passes drew.
// A set only grows within a frame and is cleared when the frame changes: an image that held the scene once is taken to
// hold it until the frame ends, which over-approximates when the game reuses the image for something else meanwhile. The
// replay of one frame is on one thread (the sources do nothing with chunks on), so there is no lock.
#define IMG_MAX 64
static struct {
    uint64_t frame;
    FsrFlowImage light, depth;
    int started;
    FsrFlowImage col[IMG_MAX], dep[IMG_MAX], rt[IMG_MAX];
    int ncol, ndep, nrt;
    int full_logged;
} TR;

static int has(const FsrFlowImage *a, int n, FsrFlowImage img) {
    for (int i = 0; i < n; i++)
        if (a[i] == img) return 1;
    return 0;
}

static void add(FsrFlowImage *a, int *n, FsrFlowImage img, const char *what) {
    if (!img || has(a, *n, img)) return;
    if (*n >= IMG_MAX) {
        if (!TR.full_logged) TR.full_logged = 1, rt_log("fsr flow: more than %d images in the set of %s in a frame: the rest are not followed", IMG_MAX, what);
        return;
    }
    a[(*n)++] = img;
}

// A new frame, or a different light target or depth than the last call's, starts the sets again (the colour and depth
// sets hang from the light target and the depth; the targets other passes drew do not).
static void frame_sync(const FsrFlowScene *sc) {
    if (!TR.started || TR.frame != sc->frame) {
        TR.ncol = TR.ndep = TR.nrt = 0;
        TR.started = 1, TR.frame = sc->frame;
        TR.light = sc->light, TR.depth = sc->depth;
    } else if (TR.light != sc->light || TR.depth != sc->depth) {
        TR.ncol = TR.ndep = 0;
        TR.light = sc->light, TR.depth = sc->depth;
    }
}

static int holds_colour(const FsrFlowScene *sc, FsrFlowImage img) {
    return (sc->light && img == sc->light) || has(TR.col, TR.ncol, img);
}

static int holds_depth(const FsrFlowScene *sc, FsrFlowImage img) {
    return (sc->depth && img == sc->depth) || has(TR.dep, TR.ndep, img);
}

void fsrflow_note_copy(const FsrFlowScene *sc, FsrFlowImage src, FsrFlowImage dst) {
    frame_sync(sc);
    if (!sc->light || !dst || dst == sc->light || dst == sc->depth) return;
    if (holds_colour(sc, src)) add(TR.col, &TR.ncol, dst, "scene colour");
    if (holds_depth(sc, src)) add(TR.dep, &TR.ndep, dst, "scene depth");
}

void fsrflow_note_draw(const FsrFlowScene *sc, FsrFlowImage target, const FsrFlowImage *sampled, int n) {
    frame_sync(sc);
    if (!target || target == sc->light || target == sc->depth) return;
    add(TR.rt, &TR.nrt, target, "colour targets");
    int col = 0, dep = 0;
    for (int i = 0; i < n; i++) col |= holds_colour(sc, sampled[i]), dep |= holds_depth(sc, sampled[i]);
    if (col && sc->light) add(TR.col, &TR.ncol, target, "scene colour");
    if (dep && sc->depth) add(TR.dep, &TR.ndep, target, "scene depth");
}

int fsrflow_has_images(const FsrFlowScene *sc) {
    frame_sync(sc);
    return TR.ncol > 0 || TR.ndep > 0;
}

unsigned fsrflow_classify(const FsrFlowScene *sc, const FsrFlowImage *sampled, int n) {
    frame_sync(sc);
    int col = 0, dep = 0, tgt = 0;
    for (int i = 0; i < n; i++) {
        FsrFlowImage s = sampled[i];
        if (!s) continue;
        int c = holds_colour(sc, s), d = holds_depth(sc, s);
        col |= c, dep |= d;
        // another pass's colour target that holds neither: the light target and the depth are the scene's own
        if (!c && !d && has(TR.rt, TR.nrt, s)) tgt = 1;
    }
    unsigned cl = 0;
    if (col) cl |= dep ? FSRF_BIT(FSRF_SSR) : FSRF_BIT(FSRF_REFRACT);
    if (tgt) cl |= FSRF_BIT(FSRF_TARGET);
    return cl;
}

// ---- journal
// For every distinct (vertex shader, fragment shader, classes) of the draws that were sorted into a class: the state of its
// first draw and the replay's verdict, and every JOURNAL_PERIOD frames the verdict counts that changed. How a candidate is
// found, and why one was left out.
#define JOURNAL_PERIOD 600
#define JOURNAL_SIGS 256
static const char *const VERDICT[FSRF_V_VERDICTS] = {"recorded", "no enabled source or not on the shader list", "no depth test",
                                                     "reads its attachment", "storage resources", "pipeline building",
                                                     "line loop, byte index or indirect draw",
                                                     "other (no state, MSAA, depth format)"};
static struct {
    uint64_t vs, fs, count[FSRF_V_VERDICTS], shown[FSRF_V_VERDICTS];
    unsigned classes, dests;
    int used;
} jr[JOURNAL_SIGS];
static uint64_t jr_period = ~0ull;
static int jr_full;

static const char *class_names(unsigned c, char *b, size_t n) {
    static const char *const name[FSRF_CLASSES] = {"refraction", "screen-space", "other target"};
    size_t o = 0;
    b[0] = 0;
    for (int i = 0; i < FSRF_CLASSES; i++)
        if (c & FSRF_BIT(i)) o += (size_t)snprintf(b + o, o < n ? n - o : 0, "%s%s", o ? "+" : "", name[i]);
    return b;
}

void fsrflow_note(uint64_t vs_hash, uint64_t fs_hash, unsigned classes, const FsrFlowDraw *d, FsrFlowVerdict v, unsigned dests,
                  uint64_t frame) {
    int idx = -1, fresh = 0;
    for (int i = 0; i < JOURNAL_SIGS && jr[i].used; i++)
        if (jr[i].vs == vs_hash && jr[i].fs == fs_hash && jr[i].classes == classes) {
            idx = i;
            break;
        }
    if (idx < 0) {
        for (int i = 0; i < JOURNAL_SIGS; i++)
            if (!jr[i].used) {
                idx = i;
                break;
            }
        if (idx < 0) {
            if (!jr_full) jr_full = 1, rt_log("fsr flow: journal full (%d signatures): new ones are not listed", JOURNAL_SIGS);
            return;
        }
        jr[idx].used = 1, jr[idx].vs = vs_hash, jr[idx].fs = fs_hash, jr[idx].classes = classes, fresh = 1;
    }
    jr[idx].count[v]++;
    jr[idx].dests |= dests;
    char cn[64];
    if (fresh)
        rt_log("fsr flow: new signature vs %016llx fs %016llx reads the scene as %s; depth test %d write %d, blend %d, target "
               "format %d; first verdict: %s", (unsigned long long)vs_hash, (unsigned long long)fs_hash,
               class_names(classes, cn, sizeof cn), d->depth_test, d->depth_write, d->blend, d->color_fmt, VERDICT[v]);
    if (frame / JOURNAL_PERIOD != jr_period) {
        jr_period = frame / JOURNAL_PERIOD;
        for (int i = 0; i < JOURNAL_SIGS && jr[i].used; i++) {
            char b[256];
            int n = 0, any = 0;
            for (int k = 0; k < FSRF_V_VERDICTS; k++)
                if (jr[i].count[k] != jr[i].shown[k]) {
                    n += snprintf(b + n, sizeof b - (size_t)n, "%s%s %llu", any ? ", " : "", VERDICT[k],
                                  (unsigned long long)(jr[i].count[k] - jr[i].shown[k]));
                    jr[i].shown[k] = jr[i].count[k], any = 1;
                    if (n >= (int)sizeof b - 60) break;
                }
            if (any)
                rt_log("fsr flow: vs %016llx fs %016llx (%s) since the last line: %s (masks so far: reactive %s, T&C %s)",
                       (unsigned long long)jr[i].vs, (unsigned long long)jr[i].fs, class_names(jr[i].classes, cn, sizeof cn), b,
                       jr[i].dests & FSRM_DEST_REACTIVE ? "yes" : "no", jr[i].dests & FSRM_DEST_TC ? "yes" : "no");
        }
    }
}
