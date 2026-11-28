"""A local model's reading of a triage report (scripts/triage.py): the cause, the draws and the
code to look at, a fix and how to check it, as JSON, from the report and the code the report's
class points to, picked by this script (the model reads no logs, pictures or files of its own).

    python scripts/triage_llm.py <snapshot folder> [--url http://127.0.0.1:8081/v1] [--model inkling]
                                 [--effort none|low|medium|high|max] [--timeout 1800]

Calls an OpenAI-compatible server directly (llama.cpp's llama-server; no agent harness, so a
time-out leaves nothing running), once. Made for Inkling 2 Mini: its chat template's
reasoning_effort (low by default here: none still thinks, and longer at temperature 1), and the
sampling Thinking Machines evaluates it at (docs/DEBUGGING.md has what it did on real reports). Writes triage-llm.json (the answer, the time it took and
the tokens) and triage-llm.md beside triage.md, and prints the answer. The model and a running
game cannot share a 16 GB GPU: triage (and its --play) first, then this.
"""
import argparse
import base64
import glob
import json
import os
import re
import sys
import time
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DRAW = os.path.join('renderer', 'src', 'native', 'draw.cpp')
TEXTURES = os.path.join('renderer', 'src', 'native', 'textures.cpp')

# What each class of the report brings along: (file, the line a piece starts at (regex), how it
# ends: 'function' for a whole function, or a number of lines).
EXCERPTS = {
    'pipelines': [
        (DRAW, r'^REXCVAR_DEFINE_BOOL\(rexnative_async_pipelines', 22),
        (DRAW, r'^ID3D12PipelineState\* DrawRenderer::Impl::SelectPipeline\(', 'function'),
        (DRAW, r'^void DrawRenderer::Impl::WaitForPipelines\(\)', 'function'),
        (DRAW, r'^  bool Holds\(\) const', 1),
        (DRAW, r'Draws whose result is not drawn again next frame wait for their pipeline', 26),
    ],
    'generic': [
        (DRAW, r'^ID3D12PipelineState\* DrawRenderer::Impl::SelectPipeline\(', 'function'),
    ],
    'textures': [
        (DRAW, r'^uint32_t DrawRenderer::Impl::BindTextures\(', 'function'),
    ],
    'failed': [
        (DRAW, r'^void DrawRenderer::Impl::Draw\(const DrawState& s, const DrawPrep\* prep\)', 120),
    ],
    'test': [],
    'draw_list': [],
    'image': [],
    'none': [],
}
MAX_CODE_CHARS = 40000
STORE_H = os.path.join('renderer', 'src', 'native', 'pipeline_store.h')
# --wide: more of the code around it, for a model with room for it (Bonsai 2.5's 262k context on
# 7.6 GB of weights): the whole draw path and what feeds it.
EXCERPTS_WIDE = {
    'pipelines': EXCERPTS['pipelines'] + [
        (DRAW, r'Pipelines by PipelineKey hash\. With --rexnative_async_pipelines', 30),
        (DRAW, r'^DrawRenderer::Impl::Pipeline\* DrawRenderer::Impl::GetPipeline\(', 'function'),
        (DRAW, r'^void DrawRenderer::Impl::WaitForPipeline\(Pipeline\* p\)', 'function'),
        (DRAW, r'^void DrawRenderer::Impl::PipelineWorker\(', 'function'),
        (STORE_H, r'^// ReXNative renderer: pipelines that survive runs', 19),
        (DRAW, r'^void DrawRenderer::Impl::Draw\(const DrawState& s, const DrawPrep\* prep\)', 'function'),
    ],
    'generic': EXCERPTS['generic'] + [
        (DRAW, r'^void DrawRenderer::Impl::Draw\(const DrawState& s, const DrawPrep\* prep\)', 'function'),
    ],
    'textures': EXCERPTS['textures'] + [
        (TEXTURES, r'^void TextureCache::MarkUsed\(', 'function'),
        (DRAW, r'^void DrawRenderer::Impl::Draw\(const DrawState& s, const DrawPrep\* prep\)', 'function'),
    ],
    'failed': [
        (DRAW, r'^void DrawRenderer::Impl::Draw\(const DrawState& s, const DrawPrep\* prep\)', 'function'),
    ],
}
MAX_CODE_CHARS_WIDE = 160000

# Per model: its sampling, reasoning effort and output budget, from its card.
PROFILES = {
    # Inkling 2 Mini (Thinking Machines): evaluated at temperature 1; reasoning_effort none (0.0,
    # still thinks), minimal, low, medium, high (default), xhigh, max, or 0.0-0.99.
    'inkling': {'sampling': 'temperature=1.0,top_p=1.0,top_k=0,min_p=0.0', 'effort': 'low',
                'max_tokens': 8192},
    # Ternary Bonsai 2.5 27B (PrismML, from Qwen3.8-27B; best as its PTQ1_0-mtp file on PrismML's
    # llama.cpp build with --spec-type draft-mtp, docs/DEBUGGING.md): thinks by default; reasoning_effort
    # medium or xhigh (default; low behaves as xhigh); thinking sampling below, min_p 0 given
    # explicitly (llama.cpp's default is 0.05); 16k tokens leave room for the thinking.
    'bonsai': {'sampling': 'temperature=1.0,top_p=0.95,top_k=20,min_p=0.0,presence_penalty=0.0',
               'effort': 'medium', 'max_tokens': 16384},
}

PROMPT = """You help debug ReXNative, a native Direct3D 12 renderer for Xbox 360 games recompiled
with ReXGlue (the game's own D3D calls are hooked; each guest draw becomes a host draw). A player
saw a small visual glitch, now and then, and took a snapshot. A script compared the last frames
(each frame's 32x18 tile signature, its counters, and the draws that went wrong) and wrote the
report below. Its verdict comes from fixed rules: check it against the numbers.

Answer with one JSON object and nothing else:
{{
 "cause": "the cause in one or two sentences, from the report's numbers",
 "draws": [{{"frame": 0, "draw": 0, "vs": "hash", "ps": "hash", "why": "short"}}],
 "code": [{{"file": "path", "function": "name", "why": "what in it causes or allows the glitch"}}],
 "fix": "the change to make, in a few sentences: what to do instead, and its cost",
 "patch": "a unified diff against the code shown, or an empty string when unsure",
 "check": ["how to check the fix: a flag, a command, what to look for"],
 "confidence": "high, medium or low"
}}
Name only files and functions that appear in the code below (or none when there is no code).
At most 3 draws (the ones the glitch frames point to), 3 code entries and 4 checks.

=== triage.md
{report}
=== code
{code}
"""


def excerpt(path, start, end):
    lines = open(os.path.join(ROOT, path), encoding='utf-8').read().split('\n')
    rx = re.compile(start)
    for i, line in enumerate(lines):
        if rx.search(line):
            break
    else:
        return None
    if end == 'function':
        j = i
        while j < len(lines) and lines[j] != '}':
            j += 1
        j += 1
    else:
        j = i + end
    return '// %s:%d\n%s' % (path.replace('\\', '/'), i + 1, '\n'.join(lines[i:j]))


def code_for(cls, wide=False):
    out, size = [], 0
    table, limit = (EXCERPTS_WIDE, MAX_CODE_CHARS_WIDE) if wide else (EXCERPTS, MAX_CODE_CHARS)
    for path, start, end in table.get(cls, EXCERPTS.get(cls, [])):
        piece = excerpt(path, start, end)
        if piece and size + len(piece) <= limit:
            out.append(piece)
            size += len(piece)
    return '\n\n'.join(out) if out else '(none: this class has no code to point at; say what to try next)'


# The answer's form, for --schema (llama-server turns it into a grammar the output must follow).
SCHEMA = {
    'type': 'object',
    'properties': {
        'cause': {'type': 'string'},
        'draws': {'type': 'array', 'maxItems': 3, 'items': {
            'type': 'object',
            'properties': {'frame': {'type': 'integer'}, 'draw': {'type': 'integer'},
                           'vs': {'type': 'string'}, 'ps': {'type': 'string'},
                           'why': {'type': 'string'}},
            'required': ['frame', 'draw', 'vs', 'ps', 'why']}},
        'code': {'type': 'array', 'maxItems': 3, 'items': {
            'type': 'object',
            'properties': {'file': {'type': 'string'}, 'function': {'type': 'string'},
                           'why': {'type': 'string'}},
            'required': ['file', 'function', 'why']}},
        'fix': {'type': 'string'},
        'patch': {'type': 'string'},
        'check': {'type': 'array', 'maxItems': 4, 'items': {'type': 'string'}},
        'confidence': {'type': 'string', 'enum': ['high', 'medium', 'low']},
    },
    'required': ['cause', 'draws', 'code', 'fix', 'patch', 'check', 'confidence'],
}


def effort_value(effort):
    """A level name (none, minimal, low, medium, high, xhigh, max) or a number 0.0 to 0.99."""
    try:
        return float(effort)
    except ValueError:
        return effort


PICTURES = """
=== pictures
Attached, one per glitch frame of the report (its name gives the frame): four panels side by side,
the thumbnails (256x144, shown at 2x) of the frame before, the glitch frame, the frame after, and
the glitch frame's difference from the mean of the other two (x4); the tiles found outlined in red.
Look at them: a draw missing or broken (an object, a part of the scene gone or wrong for a frame or
two) is a fault; a hit flash, sparks, an animation, a fade or a camera cut is the game's own. Add
to your JSON a "pictures" list: [{{"file": "name", "seen": "what changes in it", "fault": true or
false, "why": "short"}}], and let it weigh on "cause" and "confidence".
"""


def content_with_pictures(prompt, files):
    """The user message: the prompt, then each picture (a data URI, as OpenAI's image_url)."""
    parts = [{'type': 'text', 'text': prompt}]
    for f in files:
        parts.append({'type': 'text', 'text': 'Picture %s:' % os.path.basename(f)})
        with open(f, 'rb') as fh:
            data = base64.b64encode(fh.read()).decode()
        parts.append({'type': 'image_url', 'image_url': {'url': 'data:image/png;base64,' + data}})
    return parts


def ask(url, model, prompt, effort, timeout, max_tokens, sampling, schema=False, pictures=()):
    # Inkling 2's chat template takes reasoning_effort (a level or 0.0-0.99, default high = 0.9)
    # and puts it in a system message of its own; `none` (0.0) still thinks a little. Sampling as
    # Thinking Machines evaluates it and Unsloth recommends: temperature 1, top-p 1, top-k 0,
    # min-p 0 (--sampling).
    content = content_with_pictures(prompt, pictures) if pictures else prompt
    body = {'model': model, 'messages': [{'role': 'user', 'content': content}],
            'max_tokens': max_tokens,
            'chat_template_kwargs': {'reasoning_effort': effort_value(effort)}}
    body.update(sampling)
    if schema:
        body['response_format'] = {'type': 'json_schema',
                                   'json_schema': {'name': 'triage', 'schema': SCHEMA}}
    req = urllib.request.Request(url.rstrip('/') + '/chat/completions', data=json.dumps(body).encode(),
                                 headers={'Content-Type': 'application/json'})
    t0 = time.time()
    with urllib.request.urlopen(req, timeout=timeout) as r:
        d = json.load(r)
    c = d['choices'][0]
    return (c['message'].get('content') or '', c['message'].get('reasoning_content') or '',
            c.get('finish_reason'), d.get('usage') or {}, d.get('timings') or {}, time.time() - t0)


def sampling_of(text):
    """'temperature=1,top_p=1,top_k=0,min_p=0' -> the request's sampling fields."""
    out = {}
    for part in filter(None, text.split(',')):
        k, _, v = part.partition('=')
        out[k.strip()] = float(v) if '.' in v or k.strip() != 'top_k' else int(v)
    return out


def parse(text):
    m = re.search(r'```(?:json)?\s*(\{.*\})\s*```', text, re.S)
    raw = m.group(1) if m else text[text.find('{'):text.rfind('}') + 1]
    return json.loads(raw)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('snapshot')
    ap.add_argument('--url', default=os.environ.get('REXNATIVE_LOCAL_LLM_URL') or 'http://127.0.0.1:8081/v1')
    ap.add_argument('--model', default='inkling', help='the server\'s model alias')
    ap.add_argument('--profile', choices=sorted(PROFILES),
                    help='the model\'s card settings (default: the one named like --model, else '
                         'inkling)')
    ap.add_argument('--effort', help='reasoning effort (Inkling: none, minimal, low, medium, high, '
                    'xhigh, max, or 0.0-0.99; Bonsai: medium or xhigh)')
    ap.add_argument('--sampling', help='the request\'s sampling, k=v,... (default: the profile\'s)')
    ap.add_argument('--wide', action='store_true',
                    help='more of the code (the whole draw path; ~40k tokens): for a model with '
                         'room for it')
    ap.add_argument('--images', action='store_true',
                    help='attach the triage\'s pictures of the glitch frames (triage-f*.png; a '
                         'model with vision: Bonsai 2.5 with its mmproj)')
    ap.add_argument('--schema', action='store_true',
                    help='constrain the answer to the JSON form (a grammar on the server)')
    ap.add_argument('--timeout', type=int, default=1800)
    ap.add_argument('--max-tokens', type=int,
                    help='its thinking and answer together (Inkling at medium effort thought past '
                         '21,000 tokens and 20 minutes without answering)')
    ap.add_argument('--tag', default='', help='suffix of the output files (comparing runs)')
    a = ap.parse_args()
    prof = PROFILES[a.profile or next((k for k in PROFILES if k in a.model.lower()), 'inkling')]
    a.effort = a.effort or prof['effort']
    a.sampling = a.sampling or prof['sampling']
    a.max_tokens = a.max_tokens or prof['max_tokens']
    report_path = os.path.join(a.snapshot, 'triage.md')
    meta_path = os.path.join(a.snapshot, 'triage.json')
    if not os.path.exists(report_path):
        raise SystemExit('no triage.md: run scripts/triage.py first')
    report = open(report_path, encoding='utf-8').read()
    cls = json.load(open(meta_path, encoding='utf-8'))['verdict']['class'] if os.path.exists(meta_path) else 'image'
    prompt = PROMPT.format(report=report, code=code_for(cls, a.wide))
    pictures = sorted(glob.glob(os.path.join(a.snapshot, 'triage-f*.png')))[:3] if a.images else []
    if pictures:
        prompt += PICTURES.format()
    content, reasoning, finish, usage, timings, secs = ask(a.url, a.model, prompt, a.effort, a.timeout,
                                                          a.max_tokens, sampling_of(a.sampling),
                                                          a.schema, pictures)
    out = {'class': cls, 'model': a.model, 'effort': a.effort, 'sampling': a.sampling,
           'wide': a.wide, 'max_tokens': a.max_tokens, 'schema': a.schema,
           'pictures': [os.path.basename(f) for f in pictures],
           'seconds': round(secs, 1), 'finish': finish,
           'usage': usage, 'prompt_chars': len(prompt), 'reasoning_chars': len(reasoning),
           'tokens_per_s': timings.get('predicted_per_second')}
    try:
        out['answer'] = parse(content)
    except (ValueError, json.JSONDecodeError) as e:
        out['answer'] = None
        out['error'] = 'not JSON: %s' % e
        out['raw'] = content[-4000:]
    stem = os.path.join(a.snapshot, 'triage-llm' + (('-' + a.tag) if a.tag else ''))
    with open(stem + '.json', 'w', encoding='utf-8') as f:
        json.dump(out, f, indent=1)
    with open(stem + '.md', 'w', encoding='utf-8') as f:
        f.write('# %s (%s, effort %s, %.0f s)\n\n```json\n%s\n```\n' % (
            a.model, cls, a.effort, secs, json.dumps(out.get('answer') or out.get('raw'), indent=1)))
    json.dump(out, sys.stdout, indent=1)
    sys.stdout.write('\n')


if __name__ == '__main__':
    main()
