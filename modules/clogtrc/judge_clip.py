#!/usr/bin/env python3
"""Measure the picture ceiling of recorded clips (raw luma codes, no range conversion).

usage: judge_clip.py CLIP...      needs ffmpeg, ffprobe, numpy
Prints per clip: top luma code reached by 0.1 % of the pixels, the most common
code within 12 codes below it and the share of pixels there. A clamp in the gamma
shows as a low ceiling that holds a large share of pixels.
"""
import json, subprocess, sys
import numpy as np
for clip in sys.argv[1:]:
    s = json.loads(subprocess.check_output(['ffprobe', '-v', 'error', '-select_streams', 'v:0', '-show_entries',
        'stream=width,height,pix_fmt,color_range', '-of', 'json', clip]))['streams'][0]
    ten = '10' in s['pix_fmt']
    n = s['width'] * s['height']
    p = subprocess.Popen(['ffmpeg', '-v', 'error', '-i', clip, '-vf', "select='not(mod(n,12))'", '-vsync', '0', '-frames:v', '6',
        '-f', 'rawvideo', '-pix_fmt', s['pix_fmt'], '-'], stdout=subprocess.PIPE)
    raw = np.frombuffer(p.stdout.read(), '<u2' if ten else 'u1')
    size = n * 2 if '422' in s['pix_fmt'] else n * 3 // 2
    f = raw[:raw.size // size * size].reshape(-1, size)[:, :n]
    h = np.bincount(f.ravel(), minlength=1024 if ten else 256)
    top = int(np.searchsorted(np.cumsum(h), f.size * 0.999))
    lo = max(0, top - 12); peak = lo + int(h[lo:top + 1].argmax())
    share = h[max(0, peak - 2):peak + 3].sum() / f.size
    print('%s: %s range=%s frames=%d ceiling=%d peak=%d share=%.1f%% min=%d' % (
        clip, s['pix_fmt'], s.get('color_range', '?'), len(f), top, peak, share * 100, int(np.flatnonzero(h)[0])))
