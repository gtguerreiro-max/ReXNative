"""Triage of a ReXNative snapshot: finds the frames that went wrong and says what the renderer
counted there, in a short report of a fixed form (triage.md) that a person or a model reads
instead of logs and pictures.

    python scripts/triage.py <snapshot folder> [--play [--run <game run folder>]] [--variant NAME=FLAGS ...]

A snapshot (renderer/src/native/snapshot.h, the settings menu's Y or `snapshot` in the control
file) holds, besides its picture and trace, the frame journal of the seconds before it
(journal.h, frame_signature.h): journal.csv (a row of counters a frame), events.csv (each draw
that was skipped or went wrong: its shaders, render target, what happened), tiles.bin (each
frame's 32 x 18 tile signature: mean colour, darkest and brightest pixel) and thumbs.bin
(256 x 144 thumbnails of the last frames, as shown). From those alone, without the game:

- glitch frames: tiles that differ from the frames before and after while those two agree (a
  flicker of one or two frames: a draw missing, a black or bright patch), with where they are;
- what the renderer counted: draws skipped while their pipelines compiled, drawn on their
  unspecialized shaders, failed, unsupported, textures missing or stale, frames held or shown
  with draws missing, slow frames, a draw list unlike its neighbours';
- the two put together: which of the glitch frames had which fault, and the shaders behind it;
- a verdict from fixed rules, and where to look next.

With --play the snapshot's trace is also played on this PC with the game's own executable (stock,
as the Manager's tests): whether the played frames are the same every time through, and whether
they look like the frames the journal kept of them (the picture of the same frames on the machine
that took the snapshot). Each --variant plays it again with more flags and says whether the
picture changes (a setting that makes a fault go is a lead).

Writes triage.md, triage.json and triage-f<frame>.png (the thumbnails before, at and after a
glitch frame, the tiles marked, and their difference) into the snapshot folder (--out for
another). Also reads a played trace's journal (--rexnative_trace_play_journal). Needs numpy and
Pillow.
"""
import argparse
import csv
import json
import os
import struct
import subprocess
import sys
import time

import numpy as np
from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
TX, TY = 32, 18                # tiles
TW, TH = 256, 144              # thumbnails
REPORT_CHARS = 6000            # triage.md stays under ~1500 tokens

COLOR_FORMATS = {0: '8_8_8_8', 1: '8_8_8_8_GAMMA', 2: '2_10_10_10', 3: '2_10_10_10_FLOAT',
                 4: '16_16', 5: '16_16_16_16', 6: '16_16_FLOAT', 7: '16_16_16_16_FLOAT',
                 10: '2_10_10_10_AS_10_10_10_10', 12: '2_10_10_10_FLOAT_AS_16_16_16_16',
                 14: '32_FLOAT', 15: '32_32_FLOAT'}
PRIMITIVES = {1: 'points', 2: 'lines', 3: 'line strip', 4: 'triangles', 5: 'fan', 6: 'strip',
              8: 'rectangles', 13: 'quads', 14: 'quad strip'}
FAULTS = ('pending', 'generic', 'failed', 'unsupported', 'tex_missing', 'tex_stale',
          'test_skipped')
KIND_TO_COLUMN = {'pending': 'pending', 'generic': 'generic', 'failed': 'failed',
                  'unsupported': 'unsupported', 'texture_missing': 'tex_missing',
                  'texture_stale': 'tex_stale', 'test_skip': 'test_skipped'}


# -- reading ---------------------------------------------------------------------------------------
HEX_COLUMNS = {'vs', 'ps', 'surface_info', 'color_info', 'depth_info', 'front_base', 'list_hash',
               'set_hash', 'pad_buttons'}


def read_csv(path):
    """Rows of numbers (the hex columns stay text)."""
    if not os.path.exists(path):
        return []
    with open(path, newline='', encoding='utf-8') as f:
        rows = list(csv.DictReader(f))
    for r in rows:
        for k, v in r.items():
            if k in HEX_COLUMNS:
                continue
            try:
                r[k] = float(v) if '.' in v else int(v)
            except (TypeError, ValueError):
                pass
    return rows


def read_frames_file(path, magic):
    """tiles.bin / thumbs.bin: (frames, t_us, sizes, kinds, data bytes per frame list)."""
    if not os.path.exists(path):
        return None
    with open(path, 'rb') as f:
        head = f.read(24)
        if head[:8] != magic:
            raise SystemExit('%s: not a %s file' % (path, magic.decode()))
        a, b, count, _ = struct.unpack('<4I', head[8:])
        per = a * b * (8 if magic == b'RXTILES1' else 3)
        frames, t_us, sizes, kinds, data = [], [], [], [], []
        for _ in range(count):
            fh = f.read(24)
            if len(fh) < 24:
                break
            fr, t, size, kind = struct.unpack('<QQII', fh)
            blob = f.read(per)
            if len(blob) < per:
                break
            frames.append(fr)
            t_us.append(t)
            sizes.append((size >> 16, size & 0xFFFF))
            kinds.append(kind)
            data.append(blob)
    return np.array(frames, dtype=np.int64), np.array(t_us, dtype=np.int64), sizes, kinds, data


def read_tiles(d):
    got = read_frames_file(os.path.join(d, 'tiles.bin'), b'RXTILES1')
    if not got or not len(got[0]):
        return None
    frames, t_us, sizes, kinds, data = got
    raw = np.frombuffer(b''.join(data), dtype='<u4').reshape(len(frames), TY, TX, 2)
    w0, w1 = raw[..., 0].astype(np.int64), raw[..., 1].astype(np.int64)
    mean = np.stack([(w0 & 0xFFFF) / 256.0, (w0 >> 16) / 256.0, (w1 & 0xFFFF) / 256.0], -1)
    lo = ((w1 >> 16) & 0xFF).astype(np.float64)
    hi = (w1 >> 24).astype(np.float64)
    return {'frames': frames, 't_us': t_us, 'sizes': sizes, 'kinds': kinds,
            'mean': mean.astype(np.float32), 'lo': lo, 'hi': hi}


def read_thumbs(d):
    got = read_frames_file(os.path.join(d, 'thumbs.bin'), b'RXTHUMB1')
    if not got or not len(got[0]):
        return None
    frames, _, _, _, data = got
    rgb = np.frombuffer(b''.join(data), dtype=np.uint8).reshape(len(frames), TH, TW, 3)
    return {'frames': frames, 'rgb': rgb}


def read_snapshot_txt(d):
    out = {}
    p = os.path.join(d, 'snapshot.txt')
    if os.path.exists(p):
        for line in open(p, encoding='utf-8', errors='replace'):
            k, _, v = line.strip().partition(' ')
            if k:
                out[k] = v
    return out


def trace_header(path):
    """(game executable's name, first frame) of a .rxt."""
    with open(path, 'rb') as f:
        h = f.read(96)
    if h[:8] != b'RXTRACE1':
        return None, None
    first = struct.unpack('<Q', h[24:32])[0]
    game = h[32:96].split(b'\0', 1)[0].decode(errors='replace')
    return game, first


# -- finding ---------------------------------------------------------------------------------------
def segments(frames, gap=4):
    """Index ranges [a, b) of frames shown one after the other (a gap: the menu, a pause)."""
    out, a = [], 0
    for i in range(1, len(frames) + 1):
        if i == len(frames) or frames[i] - frames[i - 1] > gap:
            out.append((a, i))
            a = i
    return out


def dmean(m, a, b):
    return np.abs(m[a] - m[b]).max(-1)


def dext(t, a, b):
    return np.maximum(np.abs(t['hi'][a] - t['hi'][b]), np.abs(t['lo'][a] - t['lo'][b]))


def spikes(m, a, b, c):
    """How far frame b stands apart from both a and c beyond how far a and c are apart."""
    return np.minimum(np.abs(m[b] - m[a]), np.abs(m[b] - m[c])) - np.abs(m[c] - m[a])


def find_glitches(t):
    """Frames (or pairs of frames) whose tiles differ from both neighbours while the neighbours
    agree. Each tile has its own threshold: above its frame-to-frame noise (film grain, water)
    and above what it does by itself now and then (a game's flickering light, thin lines that
    shimmer, edges in motion: twice the 99th percentile of its own one-frame spikes), so what is
    left is rare for that tile."""
    mean = t['mean']
    n = len(mean)
    found = []
    if n < 3:
        return found, np.zeros(n), 0.0
    frames = t['frames']
    ok = np.zeros(n, dtype=bool)  # frame i has both neighbours shown just before and after it
    for a, b in segments(frames):
        ok[a + 1:b - 1] = True
    steps = np.abs(np.diff(mean, axis=0)).max(-1)
    noise_m = np.median(steps, axis=0)
    esteps = np.maximum(np.abs(np.diff(t['hi'], axis=0)), np.abs(np.diff(t['lo'], axis=0)))
    noise_e = np.median(esteps, axis=0)
    # One-frame spikes of every frame, for the tiles' own thresholds.
    idx = np.arange(1, n - 1)
    s_m = (np.minimum(np.abs(mean[idx] - mean[idx - 1]), np.abs(mean[idx] - mean[idx + 1])) -
           np.abs(mean[idx + 1] - mean[idx - 1])).max(-1)
    s_e = np.maximum(spikes(t['hi'], idx - 1, idx, idx + 1), spikes(t['lo'], idx - 1, idx, idx + 1))
    valid = ok[1:-1]
    q_m = np.quantile(s_m[valid], 0.99, axis=0) if valid.sum() > 30 else np.zeros((TY, TX))
    q_e = np.quantile(s_e[valid], 0.99, axis=0) if valid.sum() > 30 else np.zeros((TY, TX))
    thr_m = np.maximum.reduce([np.full((TY, TX), 3.0), 4.0 * noise_m + 1.0, 2.0 * q_m + 1.0])
    thr_e = np.maximum.reduce([np.full((TY, TX), 32.0), 4.0 * noise_e + 8.0, 2.0 * q_e + 8.0])
    busy = float(((q_m > 3.0) | (q_e > 32.0)).mean())
    motion = np.zeros(n)
    motion[1:] = (steps > np.maximum(3.0, 4.0 * noise_m + 1.0)).mean(axis=(1, 2))
    used = set()
    luma = mean[..., 0] * 0.299 + mean[..., 1] * 0.587 + mean[..., 2] * 0.114
    for length in (1, 2, 3, 4):
        for i in range(1, n - length):
            block = list(range(i, i + length))
            before, after = i - 1, i + length
            if any(j in used for j in block) or not all(ok[j] or length > 1 for j in block):
                continue
            if frames[after] - frames[before] > length + 1 + 2 * (length > 1):
                continue
            base_m = dmean(mean, before, after)
            base_e = dext(t, before, after)
            # The tile's own motion just outside the block (the steps into `before` and out of
            # `after`): an edge that moves unevenly spikes by a part of its step, a draw left out
            # by its own contrast.
            outer = [(before - 1, before)] if before >= 1 and frames[before] - frames[before - 1] == 1 else []
            if after + 1 < n and frames[after + 1] - frames[after] == 1:
                outer.append((after, after + 1))
            act_m = np.max([dmean(mean, a, b) for a, b in outer], axis=0) if outer else 0.0
            act_e = np.max([dext(t, a, b) for a, b in outer], axis=0) if outer else 0.0
            sm = np.min([dmean(mean, j, k) for j in block for k in (before, after)], axis=0) - base_m - act_m
            se = np.min([dext(t, j, k) for j in block for k in (before, after)], axis=0) - base_e - act_e
            hit = (sm > thr_m) | (se > thr_e)
            if not hit.any():
                continue
            score = float((np.maximum(sm / thr_m, se / thr_e) * hit).sum())
            ys, xs = np.nonzero(hit)
            around = (luma[before] + luma[after]) / 2
            delta = float(np.mean([(luma[j] - around)[hit].mean() for j in block]))
            lo_d = float(np.mean([(t['lo'][j] - (t['lo'][before] + t['lo'][after]) / 2)[hit].mean()
                                  for j in block]))
            hi_d = float(np.mean([(t['hi'][j] - (t['hi'][before] + t['hi'][after]) / 2)[hit].mean()
                                  for j in block]))
            found.append({
                'index': i, 'frame': int(frames[i]), 'length': length,
                'frames': [int(frames[j]) for j in block],
                'tiles': int(hit.sum()), 'score': round(score, 1),
                'box': [int(xs.min()), int(ys.min()), int(xs.max()), int(ys.max())],
                'hit': hit, 'luma_delta': round(delta, 1),
                'lo_delta': round(lo_d, 1), 'hi_delta': round(hi_d, 1),
                'motion': round(float(motion[i]), 3),
                'extremes_only': bool(((se > thr_e) & ~(sm > thr_m))[hit].all()),
            })
            used.update(block)
    found.sort(key=lambda g: -g['score'])
    return found, motion, busy


def describe_box(box):
    x0, y0, x1, y1 = box
    return 'x %d-%d%% y %d-%d%%' % (round(100 * x0 / TX), round(100 * (x1 + 1) / TX),
                                     round(100 * y0 / TY), round(100 * (y1 + 1) / TY))


def glitch_kind(g):
    if g['lo_delta'] < -24 and g['luma_delta'] < 0:
        what = 'dark'
    elif g['hi_delta'] > 24 and g['luma_delta'] > 0:
        what = 'bright'
    elif g['luma_delta'] < -2:
        what = 'darker'
    elif g['luma_delta'] > 2:
        what = 'brighter'
    else:
        what = 'colour'
    return '%s, %d frame%s' % (what, g['length'], '' if g['length'] == 1 else 's')


def odd_lists(rows):
    """Frames whose draw list is unlike both neighbours' while those two are the same, and seen
    once in the journal (a list the game cycles through is not odd)."""
    out = []
    seen = {}
    for r in rows:
        seen[r.get('list_hash')] = seen.get(r.get('list_hash'), 0) + 1
    for i in range(1, len(rows) - 1):
        a, b, c = rows[i - 1], rows[i], rows[i + 1]
        if b.get('classic') or not b.get('draws'):
            continue
        if (a['list_hash'] == c['list_hash'] and b['list_hash'] != a['list_hash']
                and seen.get(b['list_hash'], 0) == 1 and c['frame'] - a['frame'] == 2):
            out.append({'frame': b['frame'], 'draws': b['draws'], 'neighbours': a['draws']})
    return out


def slow_frames(rows):
    ms = [r['frame_ms'] for r in rows if r.get('shown') and not r.get('menu')]
    if len(ms) < 8:
        return [], 0.0
    med = float(np.median(ms))
    limit = max(2.5 * med, med + 20.0)
    return [{'frame': r['frame'], 'ms': r['frame_ms']} for r in rows
            if r.get('shown') and not r.get('menu') and r['frame_ms'] > limit], med


def fault_frames(rows, t, events, at_most=8):
    """The shown frames where the renderer counted a fault, each with how far its picture stood
    apart from the frames around it (the largest tile deviation from their mean) against how far
    a frame usually does in this journal: a draw left out that shows, or one lost in the motion."""
    if t is None:
        return []
    idx = {int(f): i for i, f in enumerate(t['frames'])}
    devs = {}
    for f, i in idx.items():
        if f - 1 in idx and f + 1 in idx:
            a, c = idx[f - 1], idx[f + 1]
            d = np.abs(t['mean'][i] - (t['mean'][a] + t['mean'][c]) / 2).max(-1)
            y, x = np.unravel_index(int(d.argmax()), d.shape)
            devs[f] = (float(d.max()), int(x), int(y))
    usual = float(np.median([v[0] for v in devs.values()])) if devs else 0.0
    out = []
    for r in rows:
        counted = {k: r[k] for k in FAULTS if r.get(k)}
        if not counted or not r.get('shown'):
            continue
        dev = devs.get(r['frame'])
        ev = [e for e in events if e['frame'] == r['frame']][:3]
        out.append({'frame': r['frame'], 'faults': counted,
                    'deviation': round(dev[0], 1) if dev else None,
                    'where': describe_box([dev[1], dev[2], dev[1], dev[2]]) if dev else None,
                    'usual': round(usual, 1),
                    'draws': ['d%s vs %s ps %s' % (e['draw'], e['vs'], e['ps']) for e in ev]})
    out.sort(key=lambda f: -(f['deviation'] or 0) / max(f['usual'], 0.5))
    return out[:at_most]


def rt_name(e):
    ci, si = int(e['color_info'], 16), int(e['surface_info'], 16)
    fmt = COLOR_FORMATS.get((ci >> 16) & 0xF, str((ci >> 16) & 0xF))
    msaa = (si >> 16) & 3
    return 'rt @%d %s pitch %d%s' % (ci & 0xFFF, fmt, si & 0x3FFF, ' x%d' % (1 << msaa) if msaa else '')


def group_events(events):
    groups = {}
    for e in events:
        key = (e['kind'], e['vs'], e['ps'])
        g = groups.setdefault(key, {'kind': e['kind'], 'vs': e['vs'], 'ps': e['ps'], 'draws': 0,
                                    'frames': [], 'rts': {}, 'prims': {}, 'first_draw': e['draw']})
        g['draws'] += 1
        if e['frame'] not in g['frames']:
            g['frames'].append(e['frame'])
        rt = rt_name(e)
        g['rts'][rt] = g['rts'].get(rt, 0) + 1
        p = PRIMITIVES.get(e['primitive'], str(e['primitive']))
        g['prims'][p] = g['prims'].get(p, 0) + 1
    return sorted(groups.values(), key=lambda g: (-len(g['frames']), -g['draws']))


def frame_list(frames, at_most=8):
    frames = sorted(frames)
    if len(frames) <= at_most:
        return ', '.join(str(f) for f in frames)
    return '%s ... %s (%d frames)' % (', '.join(str(f) for f in frames[:at_most - 2]),
                                      frames[-1], len(frames))


# -- the replay ------------------------------------------------------------------------------------
def stock_flags():
    p = os.path.join(HERE, 'stock_flags.txt')
    return [l.strip() for l in open(p, encoding='utf-8') if l.strip().startswith('--')]


def play(trace, run, exe, out, extra, timeout=300, journal=True):
    """Plays the trace three times with its journal (journal=False: the third time captured as
    f<frame>-native.png instead, for a build without the journal); returns (folder, seconds)."""
    os.makedirs(out, exist_ok=True)
    for f in os.listdir(out):
        p = os.path.join(out, f)
        if os.path.isfile(p):
            os.remove(p)
    log = os.path.join(out, 'play.log')
    what = (['--rexnative_trace_play_journal=%s' % out] if journal else
            ['--rexnative_trace_play_dump=true', '--rexnative_capture_dir=%s' % out])
    args = [os.path.join(run, exe + '.exe'), '--log_file=%s' % log, '--fullscreen=false',
            '--window_width=1280', '--window_height=720',
            '--ui.title=%s - ReXNative triage replay' % exe,
            '--rexnative_trace_play=%s' % trace, '--rexnative_trace_play_loops=3',
            '--rexnative_trace_play_fps=0'] + what + extra
    t0 = time.time()
    p = subprocess.Popen(args, cwd=run, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL)
    try:
        code = p.wait(timeout)
    except subprocess.TimeoutExpired:
        p.kill()
        raise ReplayError('it did not end in %d s: the game may not reach its first Swap '
                          'without input (see %s)' % (timeout, out))
    if code:
        lines = []
        for name in os.listdir(out):  # the log gets a numbered name (play.log_001.log)
            if name.startswith('play.log'):
                lines = open(os.path.join(out, name), encoding='utf-8', errors='replace').readlines()
        why = [l.strip() for l in lines if 'ReXNative trace:' in l and (
            'another build' in l or 'not a frame trace' in l or 'no whole frame' in l)]
        raise ReplayError(why[0].split('ReXNative trace: ', 1)[-1] if why else
                          'exit %d: %s' % (code, ''.join(lines[-3:]).strip()[-300:]))
    return out, time.time() - t0


class ReplayError(Exception):
    pass


def tiles_from_png(path):
    """The tile signature of a picture as the renderer's frame_signature.cpp makes it (32 x 18
    tiles: mean colour, darkest and brightest luma), and the picture's size."""
    a = np.asarray(Image.open(path).convert('RGB'), dtype=np.float32)
    h, w, _ = a.shape
    xs = [x * w // TX for x in range(TX + 1)]
    ys = [y * h // TY for y in range(TY + 1)]
    mean = np.zeros((TY, TX, 3), np.float32)
    lo = np.zeros((TY, TX))
    hi = np.zeros((TY, TX))
    luma = a[..., 0] * 0.299 + a[..., 1] * 0.587 + a[..., 2] * 0.114
    for ty in range(TY):
        for tx in range(TX):
            mean[ty, tx] = a[ys[ty]:ys[ty + 1], xs[tx]:xs[tx + 1]].reshape(-1, 3).mean(0)
            lb = luma[ys[ty]:ys[ty + 1], xs[tx]:xs[tx + 1]]
            lo[ty, tx], hi[ty, tx] = np.round(lb.min()), np.round(lb.max())
    return mean, lo, hi, (w, h)


def tiles_of_pngs(paths):
    got = [tiles_from_png(p) for p in paths]
    return {'frames': np.arange(len(paths)), 'mean': np.stack([g[0] for g in got]),
            'lo': np.stack([g[1] for g in got]), 'hi': np.stack([g[2] for g in got]),
            'sizes': [g[3] for g in got]}


def loops_of(t, frames_per_loop):
    """The replay's tiles as (loop, frame in the trace) -> index."""
    out = {}
    for i, f in enumerate(t['frames']):
        out[(int(f) // frames_per_loop, int(f) % frames_per_loop)] = i
    return out


def compare_tiles(ta, ia, tb, ib):
    """Mean and max tile difference (0-255) and the box of tiles over 4."""
    d = np.abs(ta['mean'][ia] - tb['mean'][ib]).max(-1)
    e = np.maximum(np.abs(ta['hi'][ia] - tb['hi'][ib]), np.abs(ta['lo'][ia] - tb['lo'][ib]))
    hit = (d > 4) | (e > 48)
    box = None
    if hit.any():
        ys, xs = np.nonzero(hit)
        box = [int(xs.min()), int(ys.min()), int(xs.max()), int(ys.max())]
    return float(d.mean()), float(d.max()), int(hit.sum()), box


def replay_checks(snap, deck_tiles, args, report):
    traces = [f for f in os.listdir(snap) if f.endswith('.rxt')]
    if not traces:
        report['replay'] = {'skipped': 'no trace in the snapshot (classic renderer?)'}
        return
    trace = os.path.join(snap, traces[0])
    game, first = trace_header(trace)
    run = find_run(snap, game, args)
    if not run:
        report['replay'] = {'skipped': 'the game run folder with %s.exe not found (--run)' % game}
        return
    extra = [] if args.no_stock else stock_flags()
    out = os.path.join(args.out, 'replay')
    try:
        _, secs = play(trace, run, game, out, extra)
    except ReplayError as e:
        report['replay'] = {'trace': os.path.basename(trace), 'error': 'the replay failed: %s' % e}
        return
    rows = read_csv(os.path.join(out, 'journal.csv'))
    t = read_tiles(out)
    rep = {'trace': os.path.basename(trace), 'first_frame': first, 'seconds': round(secs, 1),
           'stock': not args.no_stock}
    if not t or not rows:
        rep['error'] = 'the replay wrote no journal'
        report['replay'] = rep
        return
    loops = 3
    per = max(1, len(rows) // loops)
    rep['frames_per_loop'] = per
    first_loop = rows[:per]
    # 'partial': frames shown with draws missing, what a player sees as a flicker (a fix checked on
    # the snapshot's own trace removes them: the ReXNative Manager's first pass).
    rep['first_time'] = {k: sum(r.get(k, 0) for r in first_loop) for k in FAULTS + ('held', 'partial')}
    later = rows[per:]
    rep['later'] = {k: sum(r.get(k, 0) for r in later) for k in FAULTS + ('held', 'partial')}
    idx = loops_of(t, per)
    det = []
    for j in range(per):
        if (1, j) in idx and (2, j) in idx:
            det.append(compare_tiles(t, idx[(1, j)], t, idx[(2, j)])[1])
    rep['deterministic'] = bool(det) and max(det) < 1.0
    rep['loop_diff_max'] = round(max(det), 2) if det else None
    # Against the journal's frames of the same trace frames (the machine that took it).
    if deck_tiles is not None and first is not None:
        frames = {int(f): i for i, f in enumerate(deck_tiles['frames'])}
        best = None
        for off in (-1, 0, 1):
            pairs = [(frames[first + j + off], idx[(2, j)]) for j in range(per)
                     if first + j + off in frames and (2, j) in idx]
            if not pairs:
                continue
            diffs = [compare_tiles(deck_tiles, a, t, b) for a, b in pairs]
            mean = float(np.mean([d[0] for d in diffs]))
            if best is None or mean < best[0]:
                best = (mean, off, diffs, pairs)
        if best:
            rep['against_journal'] = [
                {'frame': int(deck_tiles['frames'][a]), 'mean': round(d[0], 2), 'max': round(d[1], 1),
                 'tiles_apart': d[2], 'where': describe_box(d[3]) if d[3] else None}
                for d, (a, _) in zip(best[2], best[3])]
    variants = []
    for v in args.variant:
        name, _, flags = v.partition('=')
        vout = os.path.join(args.out, 'replay-' + ''.join(c if c.isalnum() else '_' for c in name))
        play(trace, run, game, vout, extra + flags.split())
        vt = read_tiles(vout)
        vrows = read_csv(os.path.join(vout, 'journal.csv'))
        if not vt:
            variants.append({'name': name, 'flags': flags, 'error': 'no journal'})
            continue
        vidx = loops_of(vt, per)
        diffs = [compare_tiles(t, idx[(2, j)], vt, vidx[(2, j)]) for j in range(per)
                 if (2, j) in idx and (2, j) in vidx]
        worst = max(diffs, key=lambda d: d[1]) if diffs else (0, 0, 0, None)
        variants.append({'name': name, 'flags': flags, 'changes': worst[1] > 4,
                         'max': round(worst[1], 1), 'tiles_apart': worst[2],
                         'where': describe_box(worst[3]) if worst[3] else None,
                         'first_time': {k: sum(r.get(k, 0) for r in vrows[:per])
                                        for k in FAULTS + ('held', 'partial')},
                         'later': {k: sum(r.get(k, 0) for r in vrows[per:])
                                   for k in FAULTS + ('held', 'partial')}})
    rep['variants'] = variants
    report['replay'] = rep


# -- pictures --------------------------------------------------------------------------------------
def crop_picture(thumbs, g, path):
    """Before | at | after the glitch (2x), the tiles hit outlined, then |at - mean(before, after)| x4."""
    idx = {int(f): i for i, f in enumerate(thumbs['frames'])}
    fb, fa = g['frames'][0], g['frames'][-1]
    before = max((f for f in idx if f < fb), default=None)
    after = min((f for f in idx if f > fa), default=None)
    if fb not in idx or before is None or after is None:
        return False
    imgs = [thumbs['rgb'][idx[before]], thumbs['rgb'][idx[fb]], thumbs['rgb'][idx[after]]]
    diff = np.abs(imgs[1].astype(np.int16) - (imgs[0].astype(np.int16) + imgs[2]) // 2)
    diff = np.clip(diff * 4, 0, 255).astype(np.uint8)
    panels = imgs + [diff]
    s = 2
    out = Image.new('RGB', (TW * s * 4 + 9, TH * s), (40, 40, 40))
    for k, p in enumerate(panels):
        im = Image.fromarray(p).resize((TW * s, TH * s), Image.NEAREST)
        dr = ImageDraw.Draw(im)
        ys, xs = np.nonzero(g['hit'])
        for y, x in zip(ys, xs):
            dr.rectangle([x * 8 * s, y * 8 * s, (x + 1) * 8 * s - 1, (y + 1) * 8 * s - 1],
                         outline=(255, 40, 40))
        out.paste(im, (k * (TW * s + 3), 0))
    out.save(path)
    return True


# -- the report ------------------------------------------------------------------------------------
NEXT = {
    'test': [
        'A test: the renderer left these draws out on purpose. A draw hidden behind others, or a '
        'few pixels, leaves no mark in the tiles.',
    ],
    'pipelines': [
        'The draws came back once their pipelines compiled (a first time: the pipeline cache '
        'userdata/cache/rexnative/pipelines.bin keeps them for the next run).',
        'Setting: --rexnative_pipeline_hold_min (default 8): a frame with fewer pipelines still '
        'compiling is shown without their draws. =1 holds such a frame (a short stutter instead '
        'of a flicker); --rexnative_async_pipelines=false compiles each at its draw.',
        'Code: renderer/src/native/draw.cpp SelectPipeline (the skip: `++stats.pso_pending`), '
        'WaitForPipelines and Holds (the hold), the must_draw rule before SelectPipeline.',
    ],
    'generic': [
        'Drawn on the unspecialized shaders while the specialization (bool constants, texture '
        'signs) compiled: the same image unless the specialization changes the result.',
        'Setting: --rexnative_generic_pipelines=false waits for the specialization instead.',
        'Code: draw.cpp SelectPipeline (variant, generic_pipelines).',
    ],
    'textures': [
        'A null texture was bound (missing) or one older than the guest\'s last write (stale).',
        'Tools: live.ps1 audit (textures whose memory changed unseen), control "set '
        'rexnative_texture_reload true".',
        'Code: draw.cpp BindTextures (textures_missing, textures_stale), textures.cpp.',
    ],
    'failed': [
        'A shader, pipeline, render target or upload failed for those draws: the log says which '
        '(search the shader hashes).',
        'Code: draw.cpp Draw (each `++stats.failed`).',
    ],
    'draw_list': [
        'The frame\'s draw list is unlike the frames around it, with no fault counted: the game '
        'drew it so, or a draw or resolve was not seen by the hooks (an inline draw, a command '
        'buffer).',
        'Tools: live.ps1 drawlog on a replay, rdoc.ps1 summary of a capture of that moment.',
    ],
    'image': [
        'A glitch in the picture with no fault the renderer counts: the data, the drawing, or '
        'timing.',
        'Next: triage --play (the trace on this PC): the same every time and wrong, the data or '
        'how it is drawn (live.ps1 play, capture, rdoc.ps1); right in the replay, timing or state '
        'kept from earlier frames (live.ps1 compare, audit, idle; --rexnative_gpu_serialize).',
    ],
    'none': [
        'Nothing in the last frames: the fault may be older than the journal ({seconds:.0f} s '
        'here), or steady (look at the snapshot\'s picture and play its trace).',
    ],
}


def verdict(glitches, faults_at, odd, totals):
    """(class, sentence, confidence) from fixed rules."""
    if glitches:
        n = len(glitches)
        with_pending = sum(1 for g in glitches if faults_at[g['frame']].get('pending'))
        with_tex = sum(1 for g in glitches if faults_at[g['frame']].get('tex_missing')
                       or faults_at[g['frame']].get('tex_stale'))
        with_generic = sum(1 for g in glitches if faults_at[g['frame']].get('generic'))
        with_failed = sum(1 for g in glitches if faults_at[g['frame']].get('failed'))
        with_test = sum(1 for g in glitches if faults_at[g['frame']].get('test_skipped'))
        odd_frames = {o['frame'] for o in odd}
        with_odd = sum(1 for g in glitches if set(g['frames']) & odd_frames)
        ranked = sorted([(with_test, 'test', 'draws left out on purpose (--rexnative_journal_test_skip)'),
                         (with_pending, 'pipelines', 'draws skipped while their pipelines compiled'),
                         (with_tex, 'textures', 'textures missing or stale'),
                         (with_generic, 'generic', 'draws on unspecialized shaders'),
                         (with_failed, 'failed', 'draws that failed'),
                         (with_odd, 'draw_list', 'a draw list unlike its neighbours\'')],
                        key=lambda x: -x[0])
        best = ranked[0]
        if best[0]:
            conf = 'high' if best[0] * 2 >= n else 'medium'
            return best[1], '%s, in %d of the %d glitch frames' % (best[2], best[0], n), conf
        if totals.get('shown_faults'):
            # A fault counted in a frame shown is certain; a glitch frame no fault explains is not.
            cls, sentence, conf = verdict([], faults_at, odd, totals)
            return cls, sentence + '; and %d glitch frame%s elsewhere with no fault counted' % (
                n, '' if n == 1 else 's'), conf
        moving = sum(1 for g in glitches if g['motion'] > 0.3)
        conf = 'low' if moving * 2 > n else 'medium'
        return 'image', ('%d glitch frame%s with no fault counted there%s' %
                         (n, '' if n == 1 else 's',
                          ' (most while the picture moved a lot: some may be motion)' if conf == 'low'
                          else '')), conf
    if any(totals.get(k) for k in FAULTS):
        top = max(FAULTS, key=lambda k: totals.get(k, 0))
        if totals.get('shown_faults'):
            cls = {'test_skipped': 'test', 'pending': 'pipelines', 'generic': 'generic',
                   'tex_missing': 'textures', 'tex_stale': 'textures', 'failed': 'failed',
                   'unsupported': 'failed'}[top]
            return cls, ('%s draws in %d shown frames, but no glitch told apart in the tiles there (the '
                         'picture around moves as much, or the draws hardly show)' %
                         (top, totals['shown_faults'])), 'low'
        cls = {'test_skipped': 'test', 'pending': 'pipelines', 'generic': 'generic', 'tex_missing': 'textures',
               'tex_stale': 'textures', 'failed': 'failed', 'unsupported': 'failed'}[top]
        return cls, 'no glitch frame found in the tiles; the renderer counted %s draws' % top, 'low'
    return 'none', 'no glitch frame found and no fault counted', 'medium'


def write_report(path, r):
    L = []
    s = r['summary']
    L.append('# Triage: %s, snapshot %s' % (s['game'] or '?', s['name']))
    L.append('')
    L.append('Journal: %d frames (%s-%s, %.1f s), renderer %s, median frame %.1f ms; tiles %d, '
             'thumbnails %d; settings menu frames left out: %d.' % (
                 s['frames'], s['first'], s['last'], s['seconds'], s['renderer'], s['median_ms'],
                 s['tiles'], s['thumbs'], s['menu_frames']))
    if s.get('picture'):
        L.append('Snapshot picture: %s; trace: %s.' % (s['picture'], s.get('trace') or 'none'))
    L.append('')
    L.append('## Verdict')
    v = r['verdict']
    L.append('%s (confidence %s).' % (v['sentence'][0].upper() + v['sentence'][1:], v['confidence']))
    L.append('')
    L.append('## Glitch frames')
    if not r['glitches']:
        L.append('None found (a tile that differs from the frames before and after while those agree).')
    else:
        quiet = lambda g: bool(g['weak'] or g['slow'] or g['global']) and not g['faults']
        weak = sum(1 for g in r['glitches'] if quiet(g))
        if weak:
            L.append('%d of the %d are weak (a few pixels in at most 4 tiles: sparks, thin lines that '
                     'shimmer), global (most of the screen lighter or darker while it all moves: a '
                     'flash, a cut) or beside slow frames (the snapshot\'s own trace): the verdict '
                     'leaves them out.' % (weak, len(r['glitches'])))
        L.append('| frame | what | where | tiles | motion | faults there |')
        L.append('|---|---|---|---|---|---|')
        shown = sorted(r['glitches'], key=lambda g: (quiet(g), -g['score']))
        rows_shown = 3 if weak == len(r['glitches']) else 8
        for g in shown[:rows_shown]:
            f = g['faults'] or {}
            faults = ', '.join('%s %d' % (k, v) for k, v in f.items()) or 'none'
            notes = [n for n, on in (('extremes only', g['extremes_only']), ('weak', g['weak']),
                                     ('global', g['global']), ('slow frames around', g['slow']))
                     if on]
            L.append('| %s | %s%s | %s | %d | %d%% | %s |' % (
                '-'.join(str(x) for x in g['frames']), g['kind'],
                (' (%s)' % ', '.join(notes)) if notes else '', g['where'], g['tiles'],
                round(100 * g['motion']), faults))
        if len(r['glitches']) > rows_shown:
            L.append('... and %d more (triage.json).' % (len(r['glitches']) - rows_shown))
        pics = [g['picture'] for g in r['glitches'] if g.get('picture')]
        if pics:
            L.append('Pictures (before | at | after | difference x4): %s' % ', '.join(pics[:3]))
    L.append('')
    L.append('## What the renderer counted')
    t = r['totals']
    if not any(t.get(k) for k in FAULTS + ('held', 'partial')):
        L.append('No draw skipped, failed or short of a texture; no frame held.')
    else:
        parts = ['%s %d draws in %d frames' % (k, t[k], t['frames_with'][k]) for k in FAULTS if t.get(k)]
        if t.get('held'):
            parts.append('held %d frames' % t['held'])
        if t.get('partial'):
            parts.append('shown with draws missing %d frames' % t['partial'])
        L.append('; '.join(parts) + '.')
    for g in r['events'][:6]:
        L.append('- %s: vs %s ps %s, %d draws in frames %s; %s; %s' % (
            g['kind'], g['vs'], g['ps'], g['draws'], frame_list(g['frames'], 6),
            ', '.join('%s x%d' % kv for kv in sorted(g['rts'].items(), key=lambda kv: -kv[1])[:2]),
            ', '.join('%s %d' % kv for kv in g['prims'].items())))
    if len(r['events']) > 6:
        L.append('- ... %d more shader pairs (events.csv).' % (len(r['events']) - 6))
    ff = r.get('fault_frames') or []
    if ff:
        L.append('Shown frames with faults, and how far each stood apart from the frames around it '
                 '(largest tile deviation; a frame here usually %.1f):' % ff[0]['usual'])
        for f in ff[:6]:
            L.append('- %d: %s; deviation %s%s; %s' % (
                f['frame'], ', '.join('%s %d' % kv for kv in f['faults'].items()),
                f['deviation'] if f['deviation'] is not None else '?',
                ' at %s' % f['where'] if f['where'] else '', '; '.join(f['draws']) or 'no event'))
    if r['odd_lists']:
        L.append('Draw lists unlike both neighbours: frames %s.' % frame_list([o['frame'] for o in r['odd_lists']]))
    if r['slow']:
        L.append('Slow frames (over %.0f ms): %s.' % (max(2.5 * s['median_ms'], s['median_ms'] + 20),
                                                     frame_list([x['frame'] for x in r['slow']])))
    if r.get('empty'):
        e = r['empty']
        L.append('Frames with no draw between frames with draws (the game presented without drawing, '
                 'or its draws did not reach the renderer): %d, %d of them shown: %s.' % (
                     len(e), sum(1 for x in e if x['shown']), frame_list([x['frame'] for x in e])))
    ts = r.get('test_skips')
    if ts:
        L.append('')
        L.append('## Test skips (--rexnative_journal_test_skip)')
        L.append('%d draws left out on purpose, in %d frames; found as glitch frames: %d (%s); '
                 'glitch frames elsewhere: %d.' % (ts['draws'], len(ts['frames']), len(ts['found']),
                                                   frame_list(ts['found']) or 'none', len(ts['other'])))
    rep = r.get('replay')
    if rep:
        L.append('')
        L.append('## Replay on this PC')
        if rep.get('skipped') or rep.get('error'):
            L.append(rep.get('skipped') or rep.get('error'))
        else:
            L.append('%s played 3 times (%s, %.0f s): %s every time%s.' % (
                rep['trace'], 'stock' if rep['stock'] else 'its settings', rep['seconds'],
                'the same' if rep['deterministic'] else 'NOT the same',
                '' if rep['deterministic'] else ' (up to %.1f apart)' % rep['loop_diff_max']))
            ft = ', '.join('%s %d' % (k, v) for k, v in rep['first_time'].items() if v)
            lt = ', '.join('%s %d' % (k, v) for k, v in rep['later'].items() if v)
            L.append('First time through: %s; later: %s.' % (ft or 'no fault', lt or 'no fault'))
            against = rep.get('against_journal', [])
            for a in against:
                L.append('- frame %d against the journal\'s: mean %.2f, max %.1f%s' % (
                    a['frame'], a['mean'], a['max'],
                    ', apart at %s (%d tiles)' % (a['where'], a['tiles_apart']) if a['where'] else ''))
            if against and max(a['mean'] for a in against) < 0.5:
                L.append('Reading: the same picture as on the machine that took it: this PC draws '
                         'these frames as it did, and the trace is the loop to work in.')
            elif against and max(a['mean'] for a in against) < 4:
                L.append('Reading: the same picture as on the machine that took it, but for small '
                         'differences all over (its settings: the upscaler, anti-aliasing; its GPU).')
            elif against and max(a['mean'] for a in against) > 8:
                L.append('Reading: the replay is not the picture the machine that took it drew: '
                         'state kept from earlier frames there, or that machine (its GPU, driver, '
                         'settings: play again with them, --no-stock with its settings file).')
            for vv in rep.get('variants', []):
                L.append('- variant %s (%s): %s' % (
                    vv['name'], vv['flags'],
                    vv.get('error') or ('changes the picture at %s (max %.1f)' % (vv['where'], vv['max'])
                                        if vv['changes'] else 'no change')))
    L.append('')
    L.append('## Next')
    for line in NEXT[v['class']]:
        L.append('- ' + line.replace('{seconds:.0f}', '%.0f' % s['seconds']))
    text = '\n'.join(L) + '\n'
    if len(text) > REPORT_CHARS:
        text = text[:REPORT_CHARS - 40].rsplit('\n', 1)[0] + '\n\n(cut: the rest in triage.json)\n'
    with open(path, 'w', encoding='utf-8') as f:
        f.write(text)
    return text


def find_run(snap, game, args):
    """The game's run folder (its executable): --run, the snapshot's own (<run>/snapshots/<name>),
    or <root>/<slug>/run of --work-roots when the snapshot is under <...>/<slug>/snapshots/<name>
    (the ReXNative Manager's work folders, and its copies of the Deck's snapshots)."""
    if args.run:
        return args.run if os.path.exists(os.path.join(args.run, game + '.exe')) else None
    up = os.path.dirname(os.path.dirname(os.path.abspath(snap)))
    if os.path.exists(os.path.join(up, game + '.exe')):
        return up
    slug = os.path.basename(up)
    for root in (args.work_roots or '').split(';'):
        cand = os.path.join(root, slug, 'run')
        if root and os.path.exists(os.path.join(cand, game + '.exe')):
            return cand
    return None


def triage_pictures(snap, args, info):
    """A snapshot from before the frame journal: its picture and, with --play, its trace played on
    this PC (the third time through captured), set against the picture."""
    traces = [f for f in os.listdir(snap) if f.endswith('.rxt')]
    pictures = sorted(f for f in os.listdir(snap) if f.endswith('-native.png'))
    game = trace_header(os.path.join(snap, traces[0]))[0] if traces else None
    r = {'summary': {'name': os.path.basename(os.path.abspath(snap)), 'game': game,
                     'renderer': info.get('renderer', '?'), 'frame': info.get('frame'),
                     'picture': pictures[0] if pictures else None,
                     'trace': traces[0] if traces else None}}
    L = ['# Triage: %s, snapshot %s (no frame journal)' % (game or '?', r['summary']['name']), '',
         'A snapshot from a build before the frame journal: its picture (%s, renderer %s) and its '
         'trace (%s), nothing of the frames before it.' % (
             r['summary']['picture'] or 'none', r['summary']['renderer'],
             r['summary']['trace'] or 'none')]
    if args.play and traces:
        L += ['', '## Replay on this PC']
        run = find_run(snap, game, args)
        if not run:
            L.append("The game's run folder with %s.exe not found (--run, --work-roots)." % game)
        else:
            out = os.path.join(args.out, 'replay')
            try:
                _, secs = play(os.path.join(snap, traces[0]), run, game, out,
                               [] if args.no_stock else stock_flags(), journal=False)
                caps = sorted((f for f in os.listdir(out) if f.endswith('-native.png')),
                              key=lambda f: int(f[1:].split('-')[0]))
                rep_ = {'run': run, 'seconds': round(secs, 1), 'frames': len(caps)}
                L.append('%s played with %s (%s, %.0f s): %d frames captured.' % (
                    traces[0], os.path.join(run, game + '.exe'),
                    'its settings' if args.no_stock else 'stock', secs, len(caps)))
                if caps and pictures:
                    t = tiles_of_pngs([os.path.join(snap, pictures[0])] +
                                      [os.path.join(out, c) for c in caps])
                    if len(set(t['sizes'])) > 1:
                        L.append('Sizes differ (picture %dx%d, replay %dx%d): the tiles compare by '
                                 'place.' % (t['sizes'][0] + t['sizes'][1]))
                    # The picture is the frame just before the trace's first.
                    d = compare_tiles(t, 0, t, 1)
                    rep_['against_picture'] = {'mean': round(d[0], 2), 'max': round(d[1], 1),
                                               'tiles_apart': d[2],
                                               'where': describe_box(d[3]) if d[3] else None}
                    L.append("- the trace's first frame against the snapshot's picture (the frame "
                             'before it): mean %.2f, max %.1f%s' % (
                                 d[0], d[1], ', apart at %s (%d tiles)' % (describe_box(d[3]), d[2])
                                 if d[3] else ': the same picture'))
                    rep_['steps'] = [round(compare_tiles(t, k - 1, t, k)[0], 2)
                                     for k in range(2, len(caps) + 1)]
                    L.append('- frame to frame in the replay (mean): %s' %
                             ', '.join(str(x) for x in rep_['steps']))
                    still = rep_['steps'] and max(rep_['steps']) < 1.0
                    if d[0] > 8 and still:
                        rep_['reading'] = 'apart'
                        L.append('Reading: a still scene, and the replay does not look like the '
                                 'picture: what the picture shows is not in the trace\'s data nor in '
                                 'how this build draws it. Images kept from earlier frames (live.ps1 '
                                 'idle, audit), the other machine (its GPU and driver, its settings) '
                                 'or a fault fixed since.')
                    elif d[0] <= 3:
                        rep_['reading'] = 'same'
                        L.append('Reading: the replay looks like the picture: what it shows is in the '
                                 'trace (the data, or how it is drawn), and this trace is the loop to '
                                 'fix it in.')
                    if len(caps) >= 3:
                        g, _, _ = find_glitches({'frames': np.arange(len(caps)),
                                                 'mean': t['mean'][1:], 'lo': t['lo'][1:],
                                                 'hi': t['hi'][1:]})
                        rep_['glitches'] = [{k: v for k, v in x.items() if k != 'hit'} for x in g]
                        L.append('- a frame of the replay unlike both neighbours: %s' % (
                            ', '.join('%d (%s)' % (x['frame'], describe_box(x['box'])) for x in g)
                            or 'none'))
                r['replay'] = rep_
                L.append('Pictures: %s' % out)
            except ReplayError as e:
                r['replay'] = {'error': str(e)}
                L.append('The replay failed: %s. A trace plays only in a build whose command '
                         'structures are the ones it was recorded with: take the snapshot again '
                         'with the current build.' % e)
    elif args.play:
        L += ['', 'No trace to play (taken on the classic renderer).']
    L += ['', '## Next', '- Take the snapshot again with a current build (it then has the frame '
          'journal of the seconds before it), right after the glitch.']
    text = '\n'.join(L) + '\n'
    with open(os.path.join(args.out, 'triage.md'), 'w', encoding='utf-8') as f:
        f.write(text)
    r['verdict'] = {'class': 'none', 'sentence': 'no frame journal', 'confidence': 'low'}
    with open(os.path.join(args.out, 'triage.json'), 'w', encoding='utf-8') as f:
        json.dump(r, f, indent=1, default=str)
    return text


def triage(snap, args):
    rows = read_csv(os.path.join(snap, 'journal.csv'))
    events = read_csv(os.path.join(snap, 'events.csv'))
    tiles = read_tiles(snap)
    thumbs = read_thumbs(snap)
    info = read_snapshot_txt(snap)
    if not rows and tiles is None:
        return triage_pictures(snap, args, info)
    traces = [f for f in os.listdir(snap) if f.endswith('.rxt')]
    game = trace_header(os.path.join(snap, traces[0]))[0] if traces else None
    pictures = [f for f in os.listdir(snap) if f.endswith('-native.png')]
    menu = sum(1 for r in rows if r.get('menu'))
    slow, med = slow_frames(rows)
    seconds = ((rows[-1]['t_ms'] - rows[0]['t_ms']) / 1000.0) if len(rows) > 1 else 0.0
    report = {'summary': {
        'game': game, 'name': os.path.basename(os.path.abspath(snap)), 'frames': len(rows),
        'first': rows[0]['frame'] if rows else None, 'last': rows[-1]['frame'] if rows else None,
        'seconds': seconds, 'renderer': info.get('renderer', 'classic' if rows and rows[-1].get('classic') else 'native'),
        'median_ms': med, 'tiles': len(tiles['frames']) if tiles else 0,
        'thumbs': len(thumbs['frames']) if thumbs else 0, 'menu_frames': menu,
        'picture': pictures[0] if pictures else None, 'trace': traces[0] if traces else None}}
    by_frame = {r['frame']: r for r in rows}
    totals = {k: sum(r.get(k, 0) for r in rows) for k in FAULTS + ('held', 'partial')}
    totals['frames_with'] = {k: sum(1 for r in rows if r.get(k)) for k in FAULTS}
    totals['shown_faults'] = sum(1 for r in rows if r.get('shown') and any(r.get(k) for k in FAULTS))
    report['totals'] = totals
    glitches, _, busy = find_glitches(tiles) if tiles else ([], None, 0.0)
    report['summary']['busy_tiles'] = round(busy, 3)
    faults_at = {}
    for g in glitches:
        f = {}
        for fr in range(g['frames'][0], g['frames'][-1] + 1):
            r = by_frame.get(fr, {})
            for k in FAULTS + ('held', 'partial'):
                if r.get(k):
                    f[k] = f.get(k, 0) + r[k]
        faults_at[g['frame']] = f
        g['faults'] = f
        g['where'] = describe_box(g['box'])
        g['kind'] = glitch_kind(g)
        g['events'] = [e for e in events if g['frames'][0] <= e['frame'] <= g['frames'][-1]][:12]
    slow_set = {x['frame'] for x in slow}
    for g in glitches:
        # One or two tiles, or a few pixels: what sparks, particles and thin lines do by themselves.
        g['weak'] = g['tiles'] <= 2 or (g['extremes_only'] and g['tiles'] <= 4)
        # Most of the screen a little lighter or darker while it all moves: a game's flash or strobe,
        # a camera cut (a frame gone black is 'dark' and still counts).
        bx0, by0, bx1, by1 = g['box']
        g['global'] = (g['motion'] > 0.6 and (bx1 - bx0 + 1) * (by1 - by0 + 1) > TX * TY // 2 and
                       g['kind'].split(',')[0] in ('brighter', 'darker', 'colour'))
        g['slow'] = any(f in slow_set for f in range(g['frames'][0] - 1, g['frames'][-1] + 2))
    report['fault_frames'] = fault_frames(rows, tiles, events)
    odd = odd_lists(rows)
    injected = [r['frame'] for r in rows if r.get('test_skipped')]
    if injected:
        hit = {f for g in glitches for f in g['frames']}
        report['test_skips'] = {
            'draws': totals.get('test_skipped', 0), 'frames': injected,
            'found': [f for f in injected if f in hit],
            'other': [g['frame'] for g in glitches if not set(g['frames']) & set(injected)]}
    telling = [g for g in glitches
               if faults_at[g['frame']] or not (g['weak'] or g['slow'] or g['global'])]
    cls, sentence, conf = verdict(telling, faults_at, odd, totals)
    report['verdict'] = {'class': cls, 'sentence': sentence, 'confidence': conf}
    report['events'] = group_events(events)
    report['odd_lists'] = odd
    report['slow'] = slow
    report['empty'] = [{'frame': r['frame'], 'shown': bool(r.get('shown')), 'ms': r.get('frame_ms')}
                       for i, r in enumerate(rows)
                       if not r.get('classic') and not r.get('draws') and not r.get('menu') and
                       any(x.get('draws') for x in rows[max(0, i - 3):i]) and
                       any(x.get('draws') for x in rows[i + 1:i + 4])]
    if thumbs:
        # The first three that the thumbnails (the last 150 frames) hold.
        made = 0
        for g in (telling or glitches):
            name = 'triage-f%d.png' % g['frame']
            if made < 3 and crop_picture(thumbs, g, os.path.join(args.out, name)):
                g['picture'] = name
                made += 1
    if args.play:
        replay_checks(snap, tiles, args, report)
    report['glitches'] = [{k: v for k, v in g.items() if k not in ('hit', 'index')}
                          for g in glitches]
    text = write_report(os.path.join(args.out, 'triage.md'), report)
    with open(os.path.join(args.out, 'triage.json'), 'w', encoding='utf-8') as f:
        json.dump(report, f, indent=1, default=str)
    return text


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('snapshot', help='a snapshot folder (or a played trace\'s journal folder)')
    ap.add_argument('--out', help='where the report goes (default: the snapshot folder)')
    ap.add_argument('--play', action='store_true', help='play the snapshot\'s trace on this PC too')
    ap.add_argument('--run', help='the game\'s run folder (its executable) for --play')
    ap.add_argument('--work-roots', default=os.environ.get('REXNATIVE_WORK_ROOTS', ''),
                    help='folders of the games\' work folders (;-separated): <root>/<slug>/run '
                         'is the run folder of a snapshot under <...>/<slug>/snapshots/<name>')
    ap.add_argument('--no-stock', action='store_true', help='play with the run folder\'s settings')
    ap.add_argument('--variant', action='append', default=[],
                    help='NAME=FLAGS: play again with these flags and compare (with --play)')
    ap.add_argument('--quiet', action='store_true')
    args = ap.parse_args()
    args.out = args.out or args.snapshot
    os.makedirs(args.out, exist_ok=True)
    text = triage(args.snapshot, args)
    if not args.quiet:
        sys.stdout.write(text)


if __name__ == '__main__':
    main()
