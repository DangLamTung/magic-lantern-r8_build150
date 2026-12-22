#!/usr/bin/env python3
"""Judge the 64-row stripes of an Open Gate clip.

  judge_clip.py CLIP.MP4 START_SECONDS [QPMIN QPMAX]     one clip
  judge_clip.py --abc A.MP4 B.MP4 C.MP4 START_SECONDS [QPMIN QPMAX]

START_SECONDS must lie inside the pan. 36 frames are read from the key frame at
or before it. With QPMIN QPMAX (e.g. 12 20) it also checks that every block of
the clip (of clip B in --abc mode) stays inside that range.

Per 64-row unit it compares rows 32-63 (second CTU row) with rows 0-31:
  QP gap   mean QP second - first                     (HEVC only)
  data     share of the CABAC bytes in the second row (HEVC only, 32-row CTUs)
  detail   horizontal fine detail, second / first
  r64      row step at multiples of 64 / median row step (as og_stripe_measure.py)
Medians over all units of all frames that move enough.

Verdict (limits fixed before the camera test, OGATE_10BIT_FIX_PLAN.md):
  CLEAN      detail >= 0.85 and QP gap within 3
  UNEVEN QP  detail >= 0.85 but the QP gap is larger
  WEAK       detail 0.60 .. 0.85
  STRIPES    detail < 0.60
  TOO STILL  no stripes, but not enough motion either: the clip proves nothing
Needs ffmpeg/ffprobe and ./build.sh run once. Python standard library only.
"""
import array, os, statistics as st, struct, subprocess, sys, tempfile

QPDUMP = os.path.join(os.path.dirname(os.path.abspath(__file__)), "build", "qpdump")
FRAMES = 36
MIN_MOTION = 2.0        # mean |frame difference|, 8-bit codes, 1/4 grid (MVI_7713: still 1.1-2.6, pan 2.9-8.3)
MIN_MOVING = 8          # frames
QP_TOLERANCE = 0.001    # share of blocks allowed outside the range


def probe(clip):
    o = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
                        "stream=codec_name,width,height,pix_fmt", "-of", "csv=p=0", clip],
                       capture_output=True, text=True, check=True).stdout.strip().split(",")
    return o[0], int(o[1]), int(o[2]), o[3]


def read_dump(path):
    d = open(path, "rb").read(); p = 0
    while p < len(d):
        w, h, ctb, poc = struct.unpack_from("<4i", d, p); p += 16
        f = {"w": w, "h": h, "ctb": ctb, "motion": struct.unpack_from("<d", d, p)[0]}; p += 8
        for k in ("detail", "step"):
            f[k] = array.array("d", d[p:p + 8 * h]); p += 8 * h
        if ctb:
            f["nx"], f["ny"] = w // 8, h // 8
            n = f["nx"] * f["ny"]; f["qp"] = array.array("b", d[p:p + n]); p += n
            f["cw"], f["ch"] = -(-w // ctb), -(-h // ctb)
            n = f["cw"] * f["ch"]; f["bytes"] = array.array("i", d[p:p + 4 * n]); p += 4 * n
        yield f


def measure(clip, start):
    codec, w, h, pix = probe(clip)
    if not os.path.exists(QPDUMP):
        sys.exit(f"{QPDUMP} is missing, run build.sh first")
    ten = "10" in pix
    with tempfile.TemporaryDirectory() as t:
        out = f"{t}/d.bin"
        cut = ["ffmpeg", "-v", "error", "-ss", str(start), "-i", clip, "-map", "0:v:0", "-frames:v", str(FRAMES)]
        if codec == "hevc":
            subprocess.run(cut + ["-c", "copy", "-bsf:v", "hevc_mp4toannexb", f"{t}/c.hevc"], check=True)
            r = subprocess.run([QPDUMP, f"{t}/c.hevc", out], capture_output=True, text=True)
            if r.returncode:
                print("  note from the decoder:", r.stderr.strip().replace("\n", "; "))
        else:
            ff = subprocess.Popen(cut + ["-vf", "extractplanes=y", "-f", "rawvideo", "-"], stdout=subprocess.PIPE)
            subprocess.run([QPDUMP, "--raw", str(w), str(h), "2" if ten else "1", out], stdin=ff.stdout, check=True)
            ff.wait()
        frames = list(read_dump(out))
    m = {"clip": os.path.basename(clip), "codec": codec, "w": w, "h": h, "pix": pix, "frames": len(frames)}
    scale = 4.0 if ten else 1.0
    mov = [f for f in frames if f["motion"] / scale >= MIN_MOTION]
    m["moving"] = len(mov)
    m["motion"] = st.median([f["motion"] / scale for f in frames if f["motion"] >= 0] or [0])
    use = mov if len(mov) >= MIN_MOVING else frames
    det, gap, share, top, bot, r64, hist = [], [], [], [], [], [], {}
    for f in use:
        s = f["step"]; md = st.median(s[1:]) or 1e-9
        r64.append(st.mean(s[y] for y in range(64, f["h"], 64)) / md)
        for y in range(0, f["h"] - 63, 64):
            a = sum(f["detail"][y:y + 32]); b = sum(f["detail"][y + 32:y + 64])
            if a > 0: det.append(b / a)
            if f["ctb"]:
                n = f["nx"] * 4; i = y // 8 * f["nx"]
                qa = sum(f["qp"][i:i + n]) / n; qb = sum(f["qp"][i + n:i + 2 * n]) / n
                top.append(qa); bot.append(qb); gap.append(qb - qa)
                if f["ctb"] == 32:
                    c = y // 32 * f["cw"]; k = f["cw"]
                    ba = sum(f["bytes"][c:c + k]); bb = sum(f["bytes"][c + k:c + 2 * k])
                    if ba + bb: share.append(bb / (ba + bb))
    for f in frames:            # the range check uses every frame, moving or not
        if f["ctb"]:
            for v in f["qp"]: hist[v] = hist.get(v, 0) + 1
    m["detail"] = st.median(det); m["r64"] = st.median(r64)
    m["gap"] = st.median(gap) if gap else None
    m["share"] = st.median(share) if share else None
    m["top"] = st.median(top) if top else None
    m["bot"] = st.median(bot) if bot else None
    m["hist"] = hist
    if m["detail"] < 0.60: m["verdict"] = "STRIPES"
    elif len(mov) < MIN_MOVING: m["verdict"] = "TOO STILL"
    elif m["detail"] < 0.85: m["verdict"] = "WEAK"
    elif m["gap"] is not None and abs(m["gap"]) > 3: m["verdict"] = "UNEVEN QP"
    else: m["verdict"] = "CLEAN"
    return m


def in_range(m, lo, hi):
    n = sum(m["hist"].values())
    if not n: return None
    return 1 - sum(c for q, c in m["hist"].items() if not lo <= q <= hi) / n


def show(m, rng=None):
    print(f"{m['clip']}: {m['codec']} {m['w']}x{m['h']} {m['pix']}, {m['frames']} frames read, "
          f"{m['moving']} moving (median motion {m['motion']:.2f})")
    if m["gap"] is not None:
        print(f"  QP rows 0-31 {m['top']:.1f}, rows 32-63 {m['bot']:.1f}, gap {m['gap']:+.1f}; "
              f"blocks use QP {min(m['hist'])}..{max(m['hist'])}")
    else:
        print("  QP: not available for this codec, the verdict rests on detail only")
    if m["share"] is not None: print(f"  data in rows 32-63: {100 * m['share']:.1f} %")
    print(f"  detail second/first {m['detail']:.2f}, r64 {m['r64']:.2f}")
    active = None
    if rng:
        s = in_range(m, *rng)
        if s is None: print("  range check: not possible for this codec")
        else:
            active = s >= 1 - QP_TOLERANCE
            print(f"  blocks inside QP {rng[0]}-{rng[1]}: {100 * s:.2f} %  "
                  f"-> {'PATCH ACTIVE' if active else 'PATCH NOT ACTIVE'}")
    print(f"  VERDICT: {m['verdict']}", flush=True)
    return active


def main():
    a = sys.argv[1:]
    abc = bool(a) and a[0] == "--abc"
    if abc: a = a[1:]
    n = 3 if abc else 1
    if len(a) not in (n + 1, n + 3): sys.exit(__doc__)
    clips, start = a[:n], float(a[n])
    rng = (int(a[n + 1]), int(a[n + 2])) if len(a) == n + 3 else None
    ms = [measure(c, start) for c in clips]
    if not abc:
        show(ms[0], rng); return
    act = None
    for name, m in zip("ABC", ms):
        print(f"[{name}] ", end=""); r = show(m, rng if name == "B" else None)
        if name == "B": act = r
    if any((m["codec"], m["w"], m["h"]) != ("hevc", 3840, 2560) for m in ms):
        print("RESULT: INVALID, all three clips must be 3840x2560 HEVC 10-bit"); return
    A, B, C = (m["verdict"] for m in ms)
    if ms[1]["motion"] < 0.5 * min(ms[0]["motion"], ms[2]["motion"]):
        print("NOTE: B moves much less than A or C, so B looks better than it is. Repeat the same pan")
    if A != "STRIPES": t = "INVALID: clip A shows no stripes. Repeat with more detail or a faster pan"
    elif B == "TOO STILL" or C == "TOO STILL": t = "INVALID: too little motion in B or C. Repeat that clip"
    elif act is False: t = "PATCH NOT ACTIVE in clip B. Says nothing about the fix; send ML/LOGS/OGQPMAX.LOG"
    elif C != "STRIPES": t = "INCONCLUSIVE: stripes did not come back in C. Cold boot and repeat C"
    elif B == "CLEAN": t = "THE FIX WORKS on this scene, and the module made the difference"
    elif B == "UNEVEN QP": t = "rows still differ in QP but detail is kept. Judge B by eye at 100 %"
    elif B == "WEAK": t = "PARTLY WORKS. Judge B by eye at 100 %"
    else: t = "THE FIX DOES NOT WORK: stripes remain" + (" although QP stayed inside the range" if act else "")
    print("RESULT:", t)


main()
