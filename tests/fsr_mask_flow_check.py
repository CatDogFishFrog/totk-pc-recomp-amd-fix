"""Check the data-flow tracker of the FSR mask sources (runtime/fsr_mask_flow.c, Method 7) without game data.

Usage: python tests/fsr_mask_flow_check.py --cc <clang or gcc>

Compiles fsr_mask_flow.c with stand-ins for the settings and the log, then walks the cases the tracker exists for: a
scene copy makes a refraction reader, a copy of the depth as well makes a screen-space reader, another pass's colour
target is an other-target reader, a new frame forgets, the per-mask shader list restricts the destinations. It does not
run the replay (vk_exec_draw.c flow_draw), which needs the game.
"""
import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HARNESS = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "flow_under_test.c"

static unsigned version = 1;
static int on[16];                    /* by index of SRC */
static const char *only[2] = {"", ""};
static int alpha_off, log_on;
unsigned cfg_version(void) { return version; }
int cfg_bool(const char *k) {
    if (!strcmp(k, "TOTK_FSR_FLOW_LOG")) return log_on;
    for (int i = 0; i < NSRC; i++) if (!strcmp(k, SRC[i].key)) return on[i];
    return 0;
}
const char *cfg_get(const char *k) { return !strcmp(k, "TOTK_FSR_FLOW_ONLY_R") ? only[0] : !strcmp(k, "TOTK_FSR_FLOW_ONLY_TC") ? only[1] : NULL; }
int fsrmask_alpha_off(void) { return alpha_off; }
int fsrmask_parse_hashes(const char *text, uint64_t *out, int max) {
    int n = 0;
    while (text && *text && n < max) { char *e; uint64_t v = strtoull(text, &e, 16); if (e == text) { text++; continue; } text = e; if (v) out[n++] = v; }
    return n;
}
void rt_log(const char *fmt, ...) { (void)fmt; }

#define LIGHT 0x100
#define DEPTH 0x200
#define COPY 0x300
#define DCOPY 0x400
#define OFFSCR 0x500
#define GBUF 0x600
static void set(int i, int v) { on[i] = v; version++; }

int main(void) {
    FsrFlowScene sc = {.light = LIGHT, .depth = DEPTH, .frame = 1};
    FsrFlowImage s[4];

    /* nothing copied yet: reading an unrelated image is no class */
    s[0] = GBUF;
    assert(fsrflow_classify(&sc, s, 1) == 0);

    /* a copy of the light target: a reader of the copy is a refraction reader */
    fsrflow_note_copy(&sc, LIGHT, COPY);
    s[0] = COPY;
    assert(fsrflow_classify(&sc, s, 1) == FSRF_BIT(FSRF_REFRACT));
    /* and a copy of the copy holds the scene too */
    fsrflow_note_copy(&sc, COPY, 0x350);
    s[0] = 0x350;
    assert(fsrflow_classify(&sc, s, 1) == FSRF_BIT(FSRF_REFRACT));

    /* colour and depth: screen-space; depth alone is no class */
    fsrflow_note_copy(&sc, DEPTH, DCOPY);
    s[0] = COPY, s[1] = DCOPY;
    assert(fsrflow_classify(&sc, s, 2) == FSRF_BIT(FSRF_SSR));
    s[0] = DEPTH, s[1] = GBUF;
    assert(fsrflow_classify(&sc, s, 2) == 0);
    s[0] = LIGHT, s[1] = DEPTH;   /* the light target itself and the scene depth */
    assert(fsrflow_classify(&sc, s, 2) == FSRF_BIT(FSRF_SSR));

    /* another pass's colour target: an other-target reader; one that was filled from the scene is a refraction reader */
    fsrflow_note_draw(&sc, OFFSCR, NULL, 0);
    s[0] = OFFSCR;
    assert(fsrflow_classify(&sc, s, 1) == FSRF_BIT(FSRF_TARGET));
    s[0] = COPY;
    fsrflow_note_draw(&sc, 0x700, s, 1);   /* a draw that samples the scene copy writes 0x700 */
    s[0] = 0x700;
    assert(fsrflow_classify(&sc, s, 1) == FSRF_BIT(FSRF_REFRACT));
    s[0] = OFFSCR, s[1] = COPY;
    assert(fsrflow_classify(&sc, s, 2) == (FSRF_BIT(FSRF_TARGET) | FSRF_BIT(FSRF_REFRACT)));
    /* a draw into the scene's own targets never joins the sets */
    fsrflow_note_draw(&sc, LIGHT, NULL, 0);
    assert(fsrflow_has_images(&sc));

    /* a new frame forgets everything */
    FsrFlowScene sc2 = {.light = LIGHT, .depth = DEPTH, .frame = 2};
    assert(!fsrflow_has_images(&sc2));
    s[0] = COPY;
    assert(fsrflow_classify(&sc2, s, 1) == 0);
    s[0] = OFFSCR;
    assert(fsrflow_classify(&sc2, s, 1) == 0);

    /* a copy before the scene is armed (no light target) follows nothing */
    FsrFlowScene early = {.light = 0, .depth = 0, .frame = 3};
    fsrflow_note_copy(&early, LIGHT, COPY);
    assert(!fsrflow_has_images(&early));

    /* a different light target in the same frame drops the colour and depth sets */
    FsrFlowScene a = {.light = LIGHT, .depth = DEPTH, .frame = 4}, b = {.light = 0x111, .depth = 0x222, .frame = 4};
    fsrflow_note_copy(&a, LIGHT, COPY);
    assert(fsrflow_has_images(&a));
    assert(!fsrflow_has_images(&b));

    /* destinations: nothing on gives none; a source gives its mask; the list restricts */
    assert(fsrflow_dests(FSRF_BIT(FSRF_REFRACT), 0xabc) == 0 && !fsrflow_active());
    set(0, 1);   /* R refract */
    assert(fsrflow_active());
    assert(fsrflow_dests(FSRF_BIT(FSRF_REFRACT), 0xabc) == FSRM_DEST_REACTIVE);
    assert(fsrflow_dests(FSRF_BIT(FSRF_SSR), 0xabc) == 0);
    set(5, 1);   /* TC target */
    assert(fsrflow_dests(FSRF_BIT(FSRF_REFRACT) | FSRF_BIT(FSRF_TARGET), 1) == (FSRM_DEST_REACTIVE | FSRM_DEST_TC));
    only[0] = "0xabc, 12"; version++;
    assert(fsrflow_dests(FSRF_BIT(FSRF_REFRACT), 0xabc) == FSRM_DEST_REACTIVE);
    assert(fsrflow_dests(FSRF_BIT(FSRF_REFRACT), 0x12) == FSRM_DEST_REACTIVE);
    assert(fsrflow_dests(FSRF_BIT(FSRF_REFRACT), 0x999) == 0);
    assert(fsrflow_dests(FSRF_BIT(FSRF_REFRACT), 0) == 0);   /* an unknown hash is on no list */
    assert(fsrflow_dests(FSRF_BIT(FSRF_TARGET), 0x999) == FSRM_DEST_TC);   /* the T&C list is empty */
    assert(fsrflow_plan_dests(1, 1) == (FSRM_DEST_REACTIVE | FSRM_DEST_TC));
    assert(fsrflow_plan_dests(1, 0) == FSRM_DEST_REACTIVE);
    assert(fsrflow_plan_dests(0, 0) == 0);
    alpha_off = 1; version++;   /* TOTK_FSR_ALPHA=0 turns the shared replay off */
    assert(!fsrflow_active() && fsrflow_plan_dests(1, 1) == 0 && fsrflow_dests(FSRF_BIT(FSRF_REFRACT), 0xabc) == 0);
    alpha_off = 0; log_on = 1; for (int i = 0; i < 16; i++) on[i] = 0; version++;
    assert(fsrflow_active() && fsrflow_journal_on());   /* the journal alone keeps the draw path looking */

    /* the source table: three per mask, each with its own switch, none sharing a key */
    assert(fsrflow_source_count() == 2 * FSRF_CLASSES);
    for (int i = 0; i < NSRC; i++) for (int j = i + 1; j < NSRC; j++) assert(strcmp(SRC[i].key, SRC[j].key));
    puts("ok");
    return 0;
}
'''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--cc', default=os.environ.get('CC', 'cc'))
    args = ap.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        src, exe = Path(tmp) / 'check.c', Path(tmp) / ('check.exe' if os.name == 'nt' else 'check')
        src.write_text(HARNESS, encoding='utf-8')
        # the module under test without host.h (the whole host header is not needed for a log call)
        body = (ROOT / 'runtime' / 'fsr_mask_flow.c').read_text(encoding='utf-8').replace(
            '#include "host.h"', 'void rt_log(const char *fmt, ...);')
        (Path(tmp) / 'flow_under_test.c').write_text(body, encoding='utf-8')
        r = subprocess.run([args.cc, '-std=gnu17', '-O1', '-Wall', '-Wno-unused-function', f'-I{ROOT / "runtime"}', f'-I{tmp}',
                            str(src), '-o', str(exe)], capture_output=True, text=True)
        if r.returncode:
            print(r.stdout + r.stderr)
            return 1
        r = subprocess.run([str(exe)], capture_output=True, text=True)
        print(r.stdout + r.stderr, end='')
        return r.returncode


if __name__ == '__main__':
    sys.exit(main())
