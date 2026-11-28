"""A crash's card: the few lines of a game log that say why the game stopped, in a short report of
a fixed form (crash.md) that a person or a model reads instead of the whole log.

    python scripts/crash_card.py <game log> [--out <folder>]

From the log alone, without the game:

- the crash report (`==== <name> crash report` to `==== end of crash report ====`): the exception,
  its address in the executable, the guest address and thread, and the backtrace with the
  exception handler's own frames left out;
- the critical, error and warning lines of the seconds before it, each told once with how many
  times it came (a missing file asked for 40 times is one line), and the last few info lines:
  what the game was doing;
- a class from fixed rules: `missing_function` (a call to code codegen did not make a function
  of: hints.txt, `python -m rexnative project <work> --functions-from <log>`), `gpu` (the D3D12
  device removed or hung: the renderer), `mount` (a drive the title opens that is not there),
  `null_read` / `fault` (a guest or host access violation), `assert`, `no_report` (the log ends
  without a crash report: a freeze, a quit, the process killed).

Writes crash.md and crash.json into --out (default: the log's folder) and prints crash.md.
"""
import argparse
import json
import os
import re
import sys

CARD_CHARS = 6000              # crash.md stays under ~1500 tokens

LINE = re.compile(r'^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d{3}) ([A-Z]) (\S+)\s+(t[0-9a-fA-F]+) (.*)$')
START = re.compile(r'==== (\S+) crash report, (.*) ====')
END = '==== end of crash report ===='
# rexnative/project.py MISSING: code reached that codegen did not make a function of.
MISSING = [re.compile(r'No function registered at ([0-9A-Fa-f]{8})'),
           re.compile(r'unregistered function at guest address 0x([0-9A-Fa-f]{8})'),
           re.compile(r'Unresolved call from 0x[0-9A-Fa-f]+ to 0x([0-9A-Fa-f]{8})')]
GPU = re.compile(r'DEVICE_REMOVED|DEVICE_HUNG|device removed|device hung|GPU hang|TDR', re.I)
MOUNT = re.compile(r"no mount covers '([A-Za-z][A-Za-z0-9_]*:)")  # a drive (cache:), not a bare file name
GUEST = re.compile(r'guest address 0x([0-9A-Fa-f]+), guest thread (\S+) (.*)$')
EXC = re.compile(r'exception: (\S+) \((0x[0-9a-fA-F]+)\) at (0x[0-9a-fA-F]+) \(([^)]+)\)')
FRAME = re.compile(r'\[\s*\d+\] 0x[0-9a-fA-F]+ \(([^)]+)\)')
HANDLER = ('rexbase.dll', 'kernelbase.dll', 'ntdll.dll')
# A number in a message (an address, a handle, a count): lines that differ only there are the same.
NUMBERS = re.compile(r'\b(0x)?[0-9A-Fa-f]{4,}\b|\b\d+\b')


def parse(path):
    rows = []
    with open(path, encoding='utf-8', errors='replace') as f:
        for raw in f:
            m = LINE.match(raw.rstrip('\n'))
            if m:
                rows.append({'t': m.group(1), 'level': m.group(2), 'cat': m.group(3),
                             'thread': m.group(4), 'text': m.group(5)})
            elif rows:  # a message that runs over several lines
                rows[-1]['text'] += ' ' + raw.strip()
    return rows


def seconds(t):
    h, m, s = t[11:].split(':')
    return int(h) * 3600 + int(m) * 60 + float(s)


def last_report(rows):
    """(index of its first line, index after its last) of the last crash report, or None."""
    start = None
    for i, r in enumerate(rows):
        if START.search(r['text']):
            start = i
    if start is None:
        return None
    end = next((j for j in range(start, len(rows)) if END in rows[j]['text']), len(rows) - 1)
    return start, end + 1


def compress(rows):
    """[(count, row)] with the lines that differ only in their numbers told once, in order."""
    out, at = [], {}
    for r in rows:
        key = (r['level'], r['cat'], NUMBERS.sub('#', r['text']))
        if key in at:
            out[at[key]][0] += 1
        else:
            at[key] = len(out)
            out.append([1, r])
    return out


def card(path):
    rows = parse(path)
    c = {'log': path, 'lines': len(rows), 'class': 'no_report', 'missing': [], 'mounts': [],
         'exception': None, 'guest': None, 'backtrace': [], 'before': [], 'doing': [],
         'game': None, 'build': None}
    if not rows:
        c['class'] = 'empty'
        return c
    span = last_report(rows)
    if span:
        a, b = span
        head = START.search(rows[a]['text'])
        c['game'], c['build'] = head.group(1), head.group(2)
        body = rows[a:b]
        for r in body:
            m = EXC.search(r['text'])
            if m and not c['exception']:
                c['exception'] = {'code': m.group(1), 'value': m.group(2), 'at': m.group(4)}
            m = GUEST.search(r['text'])
            if m and not c['guest']:
                c['guest'] = {'address': '0x' + m.group(1).upper().rjust(8, '0'),
                              'thread': '%s %s' % (m.group(2), m.group(3).strip())}
            if r['text'].startswith('unhandled') or r['text'].startswith('fault address'):
                c.setdefault('fault', []).append(r['text'][:200])
        # The backtrace from the first frame past the exception handler (rexbase, kernelbase,
        # ntdll) on: the code that faulted and its callers.
        frames = [m.group(1) for r in body for m in [FRAME.search(r['text'])] if m]
        i = 0
        while i < len(frames) and frames[i].split('+')[0].lower() in HANDLER:
            i += 1
        c['backtrace'] = frames[i:i + 12]
        t_crash = seconds(rows[a]['t'])
        before = [r for r in rows[max(0, a - 4000):a] if t_crash - seconds(r['t']) < 10]
        tail_rows = rows[:a]
    else:
        t_crash = seconds(rows[-1]['t'])
        before = [r for r in rows[-4000:] if t_crash - seconds(r['t']) < 10]
        tail_rows = rows
    loud = [r for r in before if r['level'] in 'CEW']
    c['before'] = [{'n': n, 'level': r['level'], 'cat': r['cat'], 'text': r['text'][:240],
                    't': r['t'][11:]} for n, r in compress(loud)][-24:]
    info = [r for r in tail_rows[-400:] if r['level'] == 'I']
    c['doing'] = [{'n': n, 'cat': r['cat'], 'text': r['text'][:200], 't': r['t'][11:]}
                  for n, r in compress(info)][-8:]
    text = '\n'.join(r['text'] for r in rows[-6000:])
    for pat in MISSING:
        for m in pat.finditer(text):
            a_ = '0x' + m.group(1).upper()
            if a_ not in c['missing']:
                c['missing'].append(a_)
    c['mounts'] = sorted(set(MOUNT.findall('\n'.join(r['text'] for r in before))))
    gpu = any(GPU.search(r['text']) for r in before + (rows[span[0]:span[1]] if span else []))
    if c['missing']:
        c['class'] = 'missing_function'
    elif gpu:
        c['class'] = 'gpu'
    elif span and c['mounts']:
        c['class'] = 'mount'
    elif span and c['guest'] and int(c['guest']['address'], 16) < 0x10000:
        c['class'] = 'null_read'
    elif span and any('assert' in r['text'].lower() for r in rows[span[0]:span[1]]):
        c['class'] = 'assert'
    elif span:
        c['class'] = 'fault'
    return c


NEXT = {
    'missing_function': [
        'The game reached code that codegen did not make a function of (a callback, a table, a '
        'thread entry). `python -m rexnative project <work> --functions-from <this log>` adds '
        'each address to hints.txt, runs codegen and builds again (an address in a DLL module '
        'goes through its own entry in the manifest; rexnative/functions.py).',
        'An address that was already a hint (codegen dropped it again) needs a look at the code '
        'around it: not-starts.txt, functions.py.',
    ],
    'gpu': [
        'The D3D12 device was removed or hung: a draw, dispatch or copy the GPU could not finish '
        '(a resource state, an out-of-range access, a shader loop). The renderer: the lines '
        'before it name what it was doing; --rexnative_gpu_serialize and the D3D12 debug layer '
        'on a replay of the place find the call.',
    ],
    'mount': [
        'The title opened a drive the runtime does not mount (the line names it), and read '
        'through a null handle after. rexnative/host (the drives a title gets: game:, cache:, '
        'update:...).',
    ],
    'null_read': [
        'The guest read address 0 (a null pointer): an object the game expected was not made. '
        'The errors and warnings just before it (a file not found, an unimplemented call, a '
        'failed create) usually say which.',
    ],
    'fault': [
        'An access violation in the recompiled code or the runtime: the backtrace\'s first '
        'frame says which module; the lines before it what the game was doing.',
    ],
    'assert': [
        'An assertion stopped the game: its line in the crash report says which and where.',
    ],
    'no_report': [
        'The log ends without a crash report: a freeze, the game quitting, or the process killed. '
        'The last lines say what it was doing.',
    ],
    'empty': ['The log has no lines in the runtime\'s format.'],
}


def write(c, out):
    L = ['# Crash card: %s' % (c['game'] or os.path.basename(c['log'])), '']
    L.append('Log: %s (%d lines)%s.' % (c['log'], c['lines'], (', build %s' % c['build']) if c['build'] else ''))
    L.append('')
    L.append('## Class')
    L.append('%s.' % c['class'])
    if c['missing']:
        L.append('Missing functions (guest addresses): %s.' % ', '.join(c['missing'][:12]))
    if c['mounts']:
        L.append('Drives not mounted: %s.' % ', '.join(c['mounts']))
    L.append('')
    if c['exception'] or c['guest']:
        L.append('## Crash report')
        if c['exception']:
            e = c['exception']
            L.append('Exception %s (%s) at %s.' % (e['code'], e['value'], e['at']))
        for f in c.get('fault') or []:
            L.append(f)
        if c['backtrace']:
            L.append('Backtrace (past the handler): %s.' % ' <- '.join(c['backtrace']))
        L.append('')
    L.append('## Errors and warnings in the 10 s before')
    if not c['before']:
        L.append('None.')
    for b in c['before']:
        L.append('- %s %s %s%s: %s' % (b['t'], b['level'], b['cat'],
                                       (' x%d' % b['n']) if b['n'] > 1 else '', b['text']))
    L.append('')
    L.append('## What it was doing (the last info lines)')
    for d in c['doing']:
        L.append('- %s %s%s: %s' % (d['t'], d['cat'], (' x%d' % d['n']) if d['n'] > 1 else '', d['text']))
    L.append('')
    L.append('## Next')
    for line in NEXT[c['class']]:
        L.append('- ' + line)
    text = '\n'.join(L) + '\n'
    if len(text) > CARD_CHARS:
        text = text[:CARD_CHARS - 40].rsplit('\n', 1)[0] + '\n\n(cut: the rest in crash.json)\n'
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, 'crash.md'), 'w', encoding='utf-8') as f:
        f.write(text)
    with open(os.path.join(out, 'crash.json'), 'w', encoding='utf-8') as f:
        json.dump(c, f, indent=1)
    return text


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('log')
    ap.add_argument('--out', help='where crash.md goes (default: the log\'s folder)')
    ap.add_argument('--quiet', action='store_true')
    a = ap.parse_args()
    text = write(card(a.log), a.out or os.path.dirname(os.path.abspath(a.log)))
    if not a.quiet:
        sys.stdout.write(text)


if __name__ == '__main__':
    main()
