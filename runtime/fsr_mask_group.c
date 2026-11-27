// Method 5 of the FSR mask sources: draw groups by shader hash, the allowlists and the journal. See fsr_mask_group.h.
#include "fsr_mask_group.h"

#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"

#define R FSRM_REACTIVE
#define T FSRM_TC
#define G FSRM_DRAW_GROUP
// Every key has a row in cfg.c (known, groups, metas) and in totk.ini.example or docs/settings.md.
static const FsrMaskSource SRC[] = {
    {"TOTK_FSR_MASK_R_DRAW_GROUP", R, G, 0, UI_MENU_FSRM_L_DRAW_GROUP, UI_MENU_FSRM_R_DRAW_GROUP_DESC, NULL, 0, 0},
    {"TOTK_FSR_MASK_TC_DRAW_GROUP", T, G, 0, UI_MENU_FSRM_L_DRAW_GROUP, UI_MENU_FSRM_TC_DRAW_GROUP_DESC, NULL, 0, 0},
};
#undef R
#undef T
#undef G
static const char *const LIST_KEY[FSRM_TARGETS] = {"TOTK_FSR_DRAW_ALLOW_R", "TOTK_FSR_DRAW_ALLOW_TC"};

static const FsrMaskDiag DIAG[] = {
    {"TOTK_FSR_DRAW_LOG", UI_MENU_FSRM_L_DIAG_DRAW_LOG, UI_MENU_FSRM_DIAG_DRAW_LOG_DESC},
};

int fsrgroup_source_count(void) { return (int)(sizeof SRC / sizeof *SRC); }
const FsrMaskSource *fsrgroup_source(int i) { return i >= 0 && i < fsrgroup_source_count() ? &SRC[i] : NULL; }
int fsrgroup_diag_count(void) { return (int)(sizeof DIAG / sizeof *DIAG); }
const FsrMaskDiag *fsrgroup_diag(int i) { return i >= 0 && i < fsrgroup_diag_count() ? &DIAG[i] : NULL; }

// One lock for the caches below. Every critical section is short; the replay calls in on several threads when chunked.
static atomic_flag lock = ATOMIC_FLAG_INIT;
static void lk(void) { while (atomic_flag_test_and_set_explicit(&lock, memory_order_acquire)) {} }
static void unlk(void) { atomic_flag_clear_explicit(&lock, memory_order_release); }

// ---- shader hashes (the same FNV-1a 64 as vk_dump.c shader_hash)
#define HASH_SLOTS 2048
static struct { const GfxShader *s; uint64_t h; } htab[HASH_SLOTS];

static uint64_t hash_spirv(const GfxShader *s) {
    uint64_t words = 0, h = 0xcbf29ce484222325ull;
    const uint32_t *w = gfx_shader_spirv(s, &words);
    const uint8_t *b = (const uint8_t *)w;
    for (uint64_t i = 0; w && i < words * 4; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

uint64_t fsrgroup_shader_hash(const GfxShader *s) {
    if (!s) return 0;
    size_t i = ((uintptr_t)s >> 4) * 0x9e3779b1u % HASH_SLOTS;
    lk();
    for (int n = 0; n < HASH_SLOTS; n++, i = (i + 1) % HASH_SLOTS) {
        if (htab[i].s == s) { uint64_t h = htab[i].h; unlk(); return h; }
        if (!htab[i].s) {
            htab[i].h = hash_spirv(s);
            htab[i].s = s;
            uint64_t h = htab[i].h;
            unlk();
            return h;
        }
    }
    unlk();
    return hash_spirv(s);   // table full: no memo
}

// ---- allowlists: "fs", "vs:fs", "*:fs", "vs:*"; hex, optional 0x; separated by commas, semicolons or blanks
static FsrAllowList lists[FSRM_TARGETS];
static struct { int on[FSRM_TARGETS]; unsigned version; int off; } cache = {.version = ~0u};

static int parse_hex(const char *s, size_t n, uint64_t *out, int *any) {
    *any = 0;
    if (n == 1 && *s == '*') { *any = 1; *out = 0; return 1; }
    if (n > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2, n -= 2;
    if (!n || n > 16) return 0;
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) {
        if (!isxdigit((unsigned char)s[i])) return 0;
        v = v << 4 | (uint64_t)(isdigit((unsigned char)s[i]) ? s[i] - '0' : (tolower((unsigned char)s[i]) - 'a' + 10));
    }
    *out = v;
    return 1;
}

int fsrgroup_list_parse(FsrAllowList *l, const char *who, const char *key, const char *text) {
    l->n = 0;
    for (const char *p = text ? text : ""; *p;) {
        while (*p == ',' || *p == ';' || isspace((unsigned char)*p)) p++;
        const char *b = p;
        while (*p && *p != ',' && *p != ';' && !isspace((unsigned char)*p)) p++;
        if (p == b || l->n >= FSRG_LIST_MAX) continue;
        const char *colon = memchr(b, ':', (size_t)(p - b));
        FsrAllowEntry e = {0};
        int ok;
        if (colon) {
            int a1 = 0, a2 = 0;
            ok = parse_hex(b, (size_t)(colon - b), &e.vs, &a1) && parse_hex(colon + 1, (size_t)(p - colon - 1), &e.fs, &a2);
            e.any_vs = a1, e.any_fs = a2;
            if (e.any_vs && e.any_fs) ok = 0;   // "*:*" would take every draw: not a group
        } else {
            e.any_vs = 1;
            ok = parse_hex(b, (size_t)(p - b), &e.fs, &e.any_fs) && !e.any_fs;
        }
        if (ok) l->e[l->n++] = e;
        else rt_log("%s: allowlist entry \"%.*s\" of %s is not a hash, \"vs:fs\", \"*:fs\" or \"vs:*\": ignored", who,
                    (int)(p - b), b, key);
    }
    return l->n;
}

int fsrgroup_list_match(const FsrAllowList *l, uint64_t vs, uint64_t fs) {
    for (int i = 0; i < l->n; i++) {
        const FsrAllowEntry *e = &l->e[i];
        if ((e->any_vs || e->vs == vs) && (e->any_fs || e->fs == fs)) return 1;
    }
    return 0;
}

static void parse_list(int t, const char *text) { fsrgroup_list_parse(&lists[t], "fsr group", LIST_KEY[t], text); }

// Refreshes the parsed lists and switches when a setting changed. Caller holds the lock.
static void refresh(void) {
    unsigned v = cfg_version();
    if (v == cache.version) return;
    cache.version = v;
    cache.off = fsrmask_alpha_off();
    for (int t = 0; t < FSRM_TARGETS; t++) {
        cache.on[t] = cfg_bool(SRC[t].key);   // SRC is in target order
        parse_list(t, cfg_get(LIST_KEY[t]));
    }
    rt_log("fsr group: allowlists reloaded: Reactive %s with %d entries, T&C %s with %d entries", cache.on[0] ? "on" : "off",
           lists[0].n, cache.on[1] ? "on" : "off", lists[1].n);
}

static int listed(int t, uint64_t vs, uint64_t fs) { return fsrgroup_list_match(&lists[t], vs, fs); }

unsigned fsrgroup_plan_dests(int take_reactive, int take_tc) {
    lk();
    refresh();
    unsigned d = 0;
    if (!cache.off) {
        if (cache.on[FSRM_REACTIVE] && lists[FSRM_REACTIVE].n && take_reactive) d |= FSRM_DEST_REACTIVE;
        if (cache.on[FSRM_TC] && lists[FSRM_TC].n && take_tc) d |= FSRM_DEST_TC;
    }
    unlk();
    return d;
}

// Per draw: memo of (vs, fs) -> destinations, thrown away when a setting changes.
#define MEMO_SLOTS 512
static struct { const GfxShader *vs, *fs; unsigned dests; unsigned version; int used; } memo[MEMO_SLOTS];

unsigned fsrgroup_dests(const GfxShader *vs, const GfxShader *fs) {
    if (!fs) return 0;
    lk();
    refresh();
    unsigned d = 0;
    if (!cache.off && ((cache.on[0] && lists[0].n) || (cache.on[1] && lists[1].n))) {
        size_t i = (((uintptr_t)vs >> 4) * 31u + ((uintptr_t)fs >> 4)) * 0x9e3779b1u % MEMO_SLOTS;
        if (memo[i].used && memo[i].vs == vs && memo[i].fs == fs && memo[i].version == cache.version) {
            d = memo[i].dests;
        } else {
            unlk();   // hashing takes the lock itself
            uint64_t hv = fsrgroup_shader_hash(vs), hf = fsrgroup_shader_hash(fs);
            lk();
            refresh();
            for (int t = 0; t < FSRM_TARGETS; t++)
                if (cache.on[t] && listed(t, hv, hf)) d |= t == FSRM_TC ? FSRM_DEST_TC : FSRM_DEST_REACTIVE;
            memo[i].vs = vs, memo[i].fs = fs, memo[i].dests = d, memo[i].version = cache.version, memo[i].used = 1;
        }
    }
    unlk();
    return d;
}

// ---- journal
#define JOURNAL_PERIOD 600
#define JOURNAL_SIGS 256
static const char *const VERDICT[FSRG_VERDICTS] = {"recorded",           "no depth test",     "writes depth",
                                                   "reads its attachment", "no alpha factor", "no source takes its kind/type",
                                                   "storage resources",  "pipeline building", "other (no state, MSAA, depth format)"};
static struct {
    uint64_t vs, fs, count[FSRG_VERDICTS], shown[FSRG_VERDICTS];
    unsigned dests;
    int used;
} jr[JOURNAL_SIGS];
static uint64_t jr_period = ~0ull;
static int jr_full;

int fsrgroup_journal_on(void) { return cfg_bool("TOTK_FSR_DRAW_LOG"); }

static const char *kind_name(int c) { return c == FSRM_ALPHA_BLEND ? "alpha blend" : c == FSRM_ALPHA_ADD ? "alpha-scaled add" : "other blend"; }

void fsrgroup_note(const GfxShader *vs, const GfxShader *fs, const FsrGroupDraw *d, FsrGroupVerdict v, unsigned dests,
                   uint64_t frame) {
    uint64_t hv = fsrgroup_shader_hash(vs), hf = fsrgroup_shader_hash(fs);
    lk();
    int idx = -1;
    for (int i = 0; i < JOURNAL_SIGS && jr[i].used; i++)
        if (jr[i].vs == hv && jr[i].fs == hf) { idx = i; break; }
    int fresh = 0;
    if (idx < 0) {
        for (int i = 0; i < JOURNAL_SIGS; i++)
            if (!jr[i].used) { idx = i; break; }
        if (idx < 0) {
            if (!jr_full) jr_full = 1, rt_log("fsr group: journal full (%d signatures): new ones are not listed", JOURNAL_SIGS);
            unlk();
            return;
        }
        jr[idx].used = 1, jr[idx].vs = hv, jr[idx].fs = hf, fresh = 1;
    }
    jr[idx].count[v]++;
    jr[idx].dests |= dests;
    if (fresh)
        rt_log("fsr group: new signature vs %016llx fs %016llx: %s (src %d dst %d eq %d), depth test %d write %d, target format %d, "
               "draw type %d; first verdict: %s", (unsigned long long)hv, (unsigned long long)hf, kind_name(d->blend_class),
               d->src_rgb, d->dst_rgb, d->eq_rgb, d->depth_test, d->depth_write, d->color_fmt, d->draw_type, VERDICT[v]);
    if (frame / JOURNAL_PERIOD != jr_period) {
        jr_period = frame / JOURNAL_PERIOD;
        for (int i = 0; i < JOURNAL_SIGS && jr[i].used; i++) {
            char b[256];
            int n = 0, any = 0;
            for (int k = 0; k < FSRG_VERDICTS; k++)
                if (jr[i].count[k] != jr[i].shown[k]) {
                    n += snprintf(b + n, sizeof b - (size_t)n, "%s%s %llu", any ? ", " : "", VERDICT[k],
                                  (unsigned long long)(jr[i].count[k] - jr[i].shown[k]));
                    jr[i].shown[k] = jr[i].count[k], any = 1;
                    if (n >= (int)sizeof b - 40) break;
                }
            if (any)
                rt_log("fsr group: vs %016llx fs %016llx since the last line: %s (masks so far: reactive %s, T&C %s)",
                       (unsigned long long)jr[i].vs, (unsigned long long)jr[i].fs, b,
                       jr[i].dests & FSRM_DEST_REACTIVE ? "yes" : "no", jr[i].dests & FSRM_DEST_TC ? "yes" : "no");
        }
    }
    unlk();
}
