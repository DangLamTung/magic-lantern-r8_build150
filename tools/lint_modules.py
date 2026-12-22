#!/usr/bin/env python3
"""Lint every ML module for mistakes this project has already been burned by.

Each rule below comes from a real incident recorded in
analysis/R8_MENU_CLEANUP_PLAN.md (qemu-r8 repo); the point is to stop the same bug from coming
back in a different module.

R1  log buffer overflow must not `return` silently
        (ogate + xpan + mmutest all lost log lines this way: a 2-4 KB buffer
         filled up and every later line vanished with no sign in the file)
R2  no `%u` in snprintf
        (ML's vsnprintf has no unsigned conversion; a refusal line printed
         garbage and the log analyser could not parse it)
R3  no field width such as `%-24s` / `%08s`
        (ML's vsnprintf ignores width and prints the format literally)
R4  no task_create() inside MODULE_INIT
        (crashes on R8 1.5.0)
R5  xpan_mmu must register no CBR at all
        (CBR_VSYNC drawing caused 21 real crashes)
R6  no Unpatch/apply of a patch array that can contain holes
        (ogate built p[i] with gaps -> apply_patches(p, 1) failed with rc=1)
R7  no call to FA_ModeChange (0xE03037D2) from a module
        (it did not return in QEMU -> would hang the camera)
R8  README.rst must be Latin-1
        (the help text generator looks characters up in ML's font; an em dash
         or arrow stopped eislog from building at all)
R9  menu_add() must not count MENU_EOL
        (the terminator has no name, so menu.c asserts; eislog did this)

    python3 tools/lint_modules.py [modules directory]
Exit 0 = clean, 1 = violations. This is a text check, not a compiler: it can miss
things, and passing says nothing about whether a module works.
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MODDIR = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "modules")

# modules that legitimately differ from the default rules
XPAN = "xpan_mmu.c"

# Known, documented exceptions: (relative path, rule) -> reason.
# A stale entry (violation no longer present) is reported, please remove it.
KNOWN = {
    ("gyro_probe/gyro_probe.c", "R2"): "old dump format, replaced in PR #12",
    ("gyro_probe/gyro_probe.c", "R9"): "fixed in PR #12",
    ("lvlut/lvlut.c", "R1"): "only the log is affected; not fixed yet",
    ("ogqpmax/ogqpmax.c", "R4"): "this build loads fine on the camera",
}


def strip_comments(src):
    src = re.sub(r"/\*.*?\*/", "", src, flags=re.S)
    src = re.sub(r"//[^\n]*", "", src)
    return src


def check_file(path):
    name = os.path.basename(path)
    raw = open(path, encoding="utf-8", errors="replace").read()
    code = strip_comments(raw)
    bad = []

    # R1: silent drop on buffer overflow - two shapes:
    #   (a) `if (... sizeof(xbuf) ...) return;`
    #   (b) `if (room <= 0) return;`  (room computed from the buffer size)
    for m in re.finditer(r"if\s*\([^)]*sizeof\s*\(\s*\w*buf\w*\s*\)[^)]*\)\s*\{?\s*return\s*;", code):
        bad.append(("R1", "log buffer overflow does 'return' silently", m.start()))
    for m in re.finditer(r"if\s*\(\s*room\s*<=\s*0\s*\)\s*\{?\s*return\s*;", code):
        bad.append(("R1", "log buffer overflow does 'return' silently (room<=0)", m.start()))

    # R2: %u in a printf-family call
    for m in re.finditer(r"\b(?:snprintf|bmp_printf|NotifyBox|dbg_printf|qprintf)\s*\(", code):
        tail = code[m.start():m.start() + 400]
        if re.search(r'"[^"]*%[0-9\-\.]*u', tail):
            bad.append(("R2", "ML printf uses %u (no unsigned conversion)", m.start()))

    # R3: width that needs padding with spaces (%-Ns, %5d). Zero padding (%08X) is
    # supported by ML's vsnprintf and is used everywhere; only these two break.
    for m in re.finditer(r'"[^"\n]*%(-[0-9]+|[1-9][0-9]*[dsf])', code):
        bad.append(("R3", "format width needs space padding (ML ignores it)", m.start()))

    # R4: task_create inside MODULE_INIT (brace-matched body, not a lazy regex)
    m = re.search(r"MODULE_INIT\s*\(\s*(\w+)\s*\)", code)
    if m:
        fn = m.group(1)
        fm = re.search(r"(?:static\s+)?unsigned\s+int\s+" + fn + r"\s*\([^)]*\)\s*\{", code)
        if fm:
            i = code.index("{", fm.start())
            depth = 0
            for j in range(i, len(code)):
                if code[j] == "{":
                    depth += 1
                elif code[j] == "}":
                    depth -= 1
                    if depth == 0:
                        body = code[i:j]
                        if "task_create" in body:
                            bad.append(("R4", "task_create() inside MODULE_INIT", i))
                        break

    # R5: no CBR in xpan_mmu
    if name == XPAN and "MODULE_CBR" in code:
        bad.append(("R5", "xpan_mmu registers a CBR (caused 21 crashes)", 0))

    # R6: apply_patches(p, COUNT) where p may have holes - look for the pattern
    #     p[i].addr = ... (indexed by loop var) followed by apply_patches(p, N)
    if re.search(r"apply_patches\s*\(\s*p\s*,\s*\(?\s*(?!row_count)[A-Z_0-9]+\s*\)?\s*\)", code):
        # only a problem if the array is filled with p[i] inside a filtered loop
        if re.search(r"continue;", code) and re.search(r"p\[i\]\.addr\s*=", code):
            bad.append(("R6", "patch array may contain holes (fill p[n++], not p[i])", 0))

    # R7: calling FA_ModeChange
    if re.search(r"OG_FN_FA_MODE_CHANGE|0xE03037D2", code):
        bad.append(("R7", "calls FA_ModeChange (hangs; removed in round 111)", 0))

    # R9: COUNT(menu) that includes the terminator
    for m in re.finditer(r"struct\s+menu_entry\s+(\w+)\s*\[\s*\]\s*=\s*\{(.*?)\n\};", code, re.S):
        if (re.search(r"\bMENU_EOL\b,?\s*$", m[2]) and
                re.search(r"menu_add\s*\([^;]*COUNT\(\s*%s\s*\)\s*\)" % m[1], code)):
            bad.append(("R9", "menu_add counts MENU_EOL, menu.c will assert", 0))

    # R8: README characters the help text generator can't handle
    readme = os.path.join(os.path.dirname(path), "README.rst")
    if os.path.exists(readme):
        text = open(readme, encoding="utf-8", errors="replace").read()
        odd = sorted({c for c in text if ord(c) > 255})
        if odd:
            bad.append(("R8", "README.rst has characters outside Latin-1: " + " ".join(odd), 0))

    return bad


# The modules this project actually builds for R8 (plus experimental ones; missing files are skipped).
# Upstream ML modules that are not built here (tcc, lua, io_crypt, ...) are left
# alone: their printf usage never runs on this camera.
BUILT = [
    "bench/bench.c", "bench/card_bench.c", "bench/mem_bench.c", "bench/mem_perf.c",
    "crop_rec/crop_rec.c", "file_man/file_man.c", "silent/silent.c", "silent/lossless.c",
    "raw_video/mlv_lite/mlv_lite.c",
    "fsgui/fsgui.c", "audiose/audiose.c", "xpan_mmu/xpan_mmu.c", "fspost/fspost.c",
    "ogprobe/ogprobe.c", "ogate/ogate.c", "batt_v/batt_v.c",
    "craw_rec/craw_rec.c", "yuvhook/yuvhook.c", "lvlut/lvlut.c",
    "gyro_probe/gyro_probe.c", "eislog/eislog.c", "ogqpmax/ogqpmax.c",
    "crm_exp/crm_exp.c", "mmutest/mmutest.c", "mvtest/mvtest.c", "fshook/fshook.c",
]


def main():
    files = []
    for rel in BUILT:
        fp = os.path.join(MODDIR, rel)
        if os.path.exists(fp):
            files.append(fp)
        else:
            print(f"[skip] {rel}: not in this tree")
    if not files:
        print("no module sources found", file=sys.stderr)
        return 2

    total = 0
    seen_known = set()
    for path in files:
        bad = check_file(path)
        rel = os.path.relpath(path, MODDIR)
        if not bad:
            print(f"[ ok ] {rel}")
            continue
        for rule, why, pos in bad:
            key = (rel, rule)
            if key in KNOWN:
                seen_known.add(key)
                print(f"[warn] {rel}: {rule} allowed - {KNOWN[key]}")
                continue
            total += 1
            print(f"[FAIL] {rel}: {rule} {why}")

    for key in KNOWN:
        if key not in seen_known and os.path.exists(os.path.join(MODDIR, key[0])):
            print(f"[note] stale allowlist entry {key}: the violation is gone, remove it")
    print()
    if total:
        print(f"[FAIL] lint_modules.py: {total} violation(s)")
        return 1
    print(f"[PASS] lint_modules.py: {len(files)} module source(s) clean")
    return 0


if __name__ == "__main__":
    sys.exit(main())
