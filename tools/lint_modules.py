#!/usr/bin/env python3
"""Lint every R8 ML module (.c and .h) for hazards that have burned this project.

R1  log buffer overflow must not `return` silently
R2  no `%u` in printf-family calls
R3  no field width needing space padding (`%-24s`, `%5d`)
R4  no task_create() inside MODULE_INIT
R5  xpan_mmu must register no CBR at all
R6  no apply_patches(p, COUNT) on an array that may contain holes
R7  no call to FA_ModeChange (0xE03037D2) from a module
R8  README.rst must be Latin-1
R9  menu_add() must not count MENU_EOL
R10 no unsupported Canon vsnprintf specifiers (%f, %.Nf, %.*s, %.Ns, %+d, %lu, %llu, %zu)
R11 no direct FIO_* calls inside MODULE_INIT (outside #ifdef *_BOOT_RUN / *_TEST) or CBR_VSYNC
R12 no raw vsnprintf(buf, sizeof(buf), ...) (Canon writes NUL at buf[max_len] -> must be sizeof(buf)-1)
R13 no exact ROM patch address collision across modules in ML_MODULES (modules/Makefile)

    python3 tools/lint_modules.py [modules directory]
Exit 0 = clean, 1 = violations.
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MODDIR = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "modules")

XPAN = "xpan_mmu.c"

# Zero allowed exceptions after refactor.
KNOWN = {}

R8_MOD_DIRS = [
    "r8_common",
    "ogate",
    "ogqpmax",
    "gyro_probe",
    "raw_video/mlv_lite",
    "fsgui",
    "fspost",
    "lvlut",
    "xpan_mmu",
    "audiose",
    "batt_v",
    "dev_tools/eislog",
    "dev_tools/ogprobe",
    "dev_tools/fshook",
    "dev_tools/mmutest",
    "dev_tools/mvtest",
    "yuvhook",
]

SKIP_BASENAMES = {"dng2raw.c", "crm_repair.c"}
SKIP_PATH_PARTS = {"test", "tests", "host_tests", "build"}


def strip_comments(src):
    src = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), src, flags=re.S)
    src = re.sub(r"//[^\n]*", "", src)
    return src


def strip_ifdef_blocks(src, macro_pat):
    """Blank out `#ifdef <macro>` blocks (best-effort, handles nesting)."""
    out = []
    skip_depth = 0
    in_else_of_skip = False
    stack = []
    for line in src.splitlines():
        s = line.strip()
        if re.match(r"#\s*if(def|ndef)?\b", s):
            is_match = bool(re.match(r"#\s*ifdef\s+(" + macro_pat + r")\b", s))
            stack.append(is_match)
            if is_match:
                skip_depth += 1
            out.append("")
            continue
        if re.match(r"#\s*else\b", s) and stack:
            was = stack[-1]
            if was:
                skip_depth -= 1
                stack[-1] = False
            out.append("")
            continue
        if re.match(r"#\s*endif\b", s) and stack:
            was = stack.pop()
            if was:
                skip_depth -= 1
            out.append("")
            continue
        out.append("" if skip_depth > 0 else line)
    return "\n".join(out)


def extract_func_body(code, fn_name):
    fm = re.search(
        r"(?:static\s+)?(?:unsigned\s+int|int|void)\s+" + re.escape(fn_name) + r"\s*\([^)]*\)\s*\{",
        code,
    )
    if not fm:
        return None, 0
    i = code.index("{", fm.start())
    depth = 0
    for j in range(i, len(code)):
        if code[j] == "{":
            depth += 1
        elif code[j] == "}":
            depth -= 1
            if depth == 0:
                return code[i:j + 1], i
    return None, 0


def check_file(path, is_header=False):
    name = os.path.basename(path)
    raw = open(path, encoding="utf-8", errors="replace").read()
    code = strip_comments(raw)
    code_noboot = strip_ifdef_blocks(
        code, r"OGATE_DIAG|OGPROBE_BOOT_RUN|MMUTEST_BOOT_RUN|LVLUT_QEMU_TEST|XPAN_QEMU_TEST|FSGUI_QEMU_TEST|YUVHOOK_BOOT_RUN|R8_HOST_TEST"
    )
    bad = []

    # Skip host-only wrappers inside #ifdef *_HOST_TEST for FIO/printf rules
    code_target = strip_ifdef_blocks(code, r"[A-Z0-9_]*HOST_TEST")

    # R1: silent drop on buffer overflow
    for m in re.finditer(r"if\s*\([^)]*sizeof\s*\(\s*\w*buf\w*\s*\)[^)]*\)\s*\{?\s*return\s*;", code_target):
        bad.append(("R1", "log buffer overflow does 'return' silently", m.start()))
    for m in re.finditer(r"if\s*\(\s*room\s*<=\s*0\s*\)\s*\{?\s*return\s*;", code_target):
        bad.append(("R1", "log buffer overflow does 'return' silently (room<=0)", m.start()))

    # R2: %u in printf-family call
    for m in re.finditer(r"\b(?:snprintf|vsnprintf|bmp_printf|NotifyBox|dbg_printf|qprintf|r8_sb_printf|r8_safe_snprintf)\s*\(", code_target):
        tail = code_target[m.start():m.start() + 300]
        # Extract first string literal in call args
        sm = re.search(r'"((?:\\.|[^"\\])*)"', tail)
        if sm and re.search(r"%[0-9\-\.\+]*u", sm.group(1)):
            bad.append(("R2", f"printf uses %u: {sm.group(1)[:48]}", m.start()))

    # R3: width needing space padding (%-Ns, %5d)
    for m in re.finditer(r'"((?:\\.|[^"\\])*)"', code_target):
        lit = m.group(1)
        if re.search(r"%(-[0-9]+|[1-9][0-9]*[dsf])", lit):
            bad.append(("R3", f"format width needs space padding: {lit[:48]}", m.start()))

    # R10: unsupported Canon vsnprintf specifiers (%f, %.Nf, %.*s, %.Ns, %+d, %lu, %llu, %zu)
    # Exclude literal non-printf strings by checking nearby printf/log/MENU_SET calls.
    bad_r10 = re.compile(r"%(?:\.[0-9]*[fs]|\.\*s|\+[0-9]*d|l{1,2}u|z[udx]|(?:[0-9]*\.?[0-9]*)f)")
    for m in re.finditer(r'\b(?:snprintf|vsnprintf|bmp_printf|NotifyBox|dbg_printf|qprintf|r8_sb_printf|r8_safe_snprintf|MENU_SET_VALUE|MENU_SET_WARNING|MENU_SET_HELP|gp_logf|el_logf|fsgui_log_line|fp_log_line|og|ogq_log|ogate_log)\s*\(', code_target):
        tail = code_target[m.start():m.start() + 300]
        sm = re.search(r'"((?:\\.|[^"\\])*)"', tail)
        if sm:
            lit = sm.group(1)
            # ignore %% literal percent
            lit_no_esc = lit.replace("%%", "")
            hm = bad_r10.search(lit_no_esc)
            if hm:
                bad.append(("R10", f"unsupported Canon vsnprintf specifier '{hm.group(0)}' in \"{lit[:40]}\"", m.start()))

    # R12: raw vsnprintf(buf, sizeof(buf), ...) missing - 1
    for m in re.finditer(r"\bvsnprintf\s*\(\s*[^,]+,\s*sizeof\s*\([^)]+\)\s*,", code_target):
        bad.append(("R12", "vsnprintf passes sizeof(buf) instead of sizeof(buf)-1", m.start()))

    if not is_header:
        # R4 & R11(init): MODULE_INIT body checks
        m = re.search(r"MODULE_INIT\s*\(\s*(\w+)\s*\)", code_noboot)
        if m:
            body, pos = extract_func_body(code_noboot, m.group(1))
            if body:
                if "task_create" in body:
                    bad.append(("R4", "task_create() inside MODULE_INIT", pos))
                if re.search(r"\bFIO_[A-Za-z0-9_]+\s*\(", body):
                    bad.append(("R11", "direct FIO_* inside MODULE_INIT", pos))

        # R11(vsync): CBR_VSYNC handler checks
        for vm in re.finditer(r"MODULE_CBR\s*\(\s*CBR_VSYNC\s*,\s*(\w+)", code_noboot):
            body, pos = extract_func_body(code_noboot, vm.group(1))
            if body and re.search(r"\bFIO_[A-Za-z0-9_]+\s*\(", body):
                bad.append(("R11", f"direct FIO_* inside CBR_VSYNC ({vm.group(1)})", pos))

        # R5: no CBR in xpan_mmu
        if name == XPAN and "MODULE_CBR" in code:
            bad.append(("R5", "xpan_mmu registers a CBR (caused 21 crashes)", 0))

        # R6: apply_patches(p, COUNT) with holes
        if re.search(r"apply_patches\s*\(\s*p\s*,\s*\(?\s*(?!row_count)[A-Z_0-9]+\s*\)?\s*\)", code):
            if re.search(r"continue;", code) and re.search(r"p\[i\]\.addr\s*=", code):
                bad.append(("R6", "patch array may contain holes (fill p[n++], not p[i])", 0))

        # R7: calling FA_ModeChange
        if re.search(r"OG_FN_FA_MODE_CHANGE|0xE03037D2", code):
            bad.append(("R7", "calls FA_ModeChange (hangs; removed in round 111)", 0))

        # R9: COUNT(menu) including MENU_EOL
        for m in re.finditer(r"struct\s+menu_entry\s+(\w+)\s*\[\s*\]\s*=\s*\{(.*?)\n\};", code, re.S):
            if (re.search(r"\bMENU_EOL\b,?\s*$", m.group(2)) and
                    re.search(r"menu_add\s*\([^;]*COUNT\(\s*%s\s*\)\s*\)" % m.group(1), code)):
                bad.append(("R9", "menu_add counts MENU_EOL, menu.c will assert", 0))

        # R8: README Latin-1 check (only once per dir on matching module .c)
        mod_dir = os.path.dirname(path)
        readme = os.path.join(mod_dir, "README.rst")
        if os.path.exists(readme) and os.path.splitext(name)[0] == os.path.basename(mod_dir):
            text = open(readme, encoding="utf-8", errors="replace").read()
            odd = sorted({c for c in text if ord(c) > 255})
            if odd:
                bad.append(("R8", "README.rst has characters outside Latin-1: " + " ".join(odd), 0))

    return bad


def parse_ml_modules():
    mk = os.path.join(MODDIR, "Makefile")
    if not os.path.exists(mk):
        return []
    txt = open(mk, encoding="utf-8", errors="replace").read()
    m = re.search(r"ML_MODULES\s*=\s*((?:[^\n\\]*\\\n)*[^\n]*)", txt)
    if not m:
        return []
    block = m.group(1).replace("\\\n", " ")
    return [tok for tok in block.split() if tok]


def check_rom_collisions():
    """R13: detect exact ROM patch address collisions across modules in ML_MODULES."""
    ml_mods = set(parse_ml_modules())
    # Map addr -> set of mod_dir for known patch declarations (not read-only constants)
    owners = {}
    addr_re = re.compile(r"\.addr\s*=\s*\([^)]*\)\s*(0x[Ee][0123][0-9A-Fa-f]{6})[uUlL]*")
    hook_re = re.compile(r"#define\s+\w*HOOK_ADDR\s+(0x[Ee][0123][0-9A-Fa-f]{6})[uUlL]*")
    for rel_dir in R8_MOD_DIRS:
        if rel_dir not in ml_mods:
            continue
        full = os.path.join(MODDIR, rel_dir)
        if not os.path.isdir(full):
            continue
        for root, dirs, files in os.walk(full):
            dirs[:] = [d for d in dirs if d not in SKIP_PATH_PARTS]
            for fn in files:
                if not fn.endswith((".c", ".h")) or fn in SKIP_BASENAMES:
                    continue
                fp = os.path.join(root, fn)
                code = strip_comments(open(fp, encoding="utf-8", errors="replace").read())
                for rx in (addr_re, hook_re):
                    for m in rx.finditer(code):
                        a = int(m.group(1), 16)
                        owners.setdefault(a, set()).add(rel_dir)
    issues = []
    for a, mods in sorted(owners.items()):
        if len(mods) > 1:
            issues.append(f"R13 ROM patch collision at 0x{a:08X}: {', '.join(sorted(mods))}")
    return issues


def collect_files():
    files = []
    for rel_dir in R8_MOD_DIRS:
        full = os.path.join(MODDIR, rel_dir)
        if not os.path.isdir(full):
            continue
        for root, dirs, fns in os.walk(full):
            dirs[:] = [d for d in dirs if d not in SKIP_PATH_PARTS]
            for fn in sorted(fns):
                if not fn.endswith((".c", ".h")):
                    continue
                if fn in SKIP_BASENAMES or fn.startswith("test_"):
                    continue
                files.append(os.path.join(root, fn))
    return files


def main():
    files = collect_files()
    if not files:
        print("no module sources found", file=sys.stderr)
        return 2

    total = 0
    for path in files:
        is_h = path.endswith(".h")
        bad = check_file(path, is_header=is_h)
        rel = os.path.relpath(path, MODDIR)
        if not bad:
            continue
        for rule, why, _ in bad:
            key = (rel, rule)
            if key in KNOWN:
                print(f"[warn] {rel}: {rule} allowed - {KNOWN[key]}")
                continue
            total += 1
            print(f"[FAIL] {rel}: {rule} {why}")

    for msg in check_rom_collisions():
        total += 1
        print(f"[FAIL] {msg}")

    print()
    if total:
        print(f"[FAIL] lint_modules.py: {total} violation(s) across {len(files)} file(s)")
        return 1
    print(f"[PASS] lint_modules.py: {len(files)} module source/header file(s) clean (0 warnings, 0 exceptions)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
