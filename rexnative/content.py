"""The content an install disc carries, installed where the game finds it.

Some games come with a disc of content to install on the hard drive before they play: Grand Theft
Auto V's install disc (four 2 GB partitions; without them the game stops at "requires a one-time
8GB installation"), Forza Motorsport 4's car packs. A release keeps that disc beside the game's
(game-data/Disc2/ and the like), and on it the packages as the console's installer copies them:
content/0000000000000000/<title id>/<content type>/<package>. `prepare` installs those of the
game's title as `rexnative dlc` installs a DLC package (dlc.install: extracted into
run/userdata/0000000000000000/<title id>/00000002/<package>/, with its header), records them in
prepare.json (steps.disc_content: each package's size and time), and installs again only a package
that changed or whose installed copy is gone. It checks the free space first.

Once installed, the disc's copies are not read again: `rexnative deck` does not send them (and
removes a copy an older send left on the Deck), and on the Deck itself the installed copy is a
hard link to the work folder's. They stay in game-data unless asked:

  python -m rexnative content <work>/<game>... [--drop-sources]
"""
import json
import os
import re
import shutil

from . import dlc, title_update, xex

# A package under a disc's root: content/<the common profile>/<title id>/<content type>/<name>.
PACKAGE = re.compile(r'(?:^|/)content/(0{16})/([0-9A-Fa-f]{8})/([0-9A-Fa-f]{8})/([^/]+)$', re.I)
MARGIN = 512 << 20  # free space kept after an install
KIND = '%08X' % dlc.MARKETPLACE


def disc_packages(work):
    """[{'rel', 'path', 'title', 'type', 'name'}] of the files at content/<common>/<title id>/
    <type>/<name> anywhere in game-data (its root, or a folder such as a release's Disc2/); rel is
    the path in game-data, '/'-separated."""
    data = os.path.join(work, 'game-data')
    out = []
    for d, dirs, files in os.walk(data):
        dirs.sort()
        for f in sorted(files):
            p = os.path.join(d, f)
            rel = os.path.relpath(p, data).replace(os.sep, '/')
            m = PACKAGE.search(rel)
            if m and os.path.isfile(p):
                out.append({'rel': rel, 'path': p, 'title': m.group(2).upper(),
                            'type': m.group(3).upper(), 'name': m.group(4)})
    return out


def _status(work):
    try:
        with open(os.path.join(work, 'prepare.json'), encoding='utf-8') as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def _title(work, status=None):
    tid = ((status or {}).get('xex') or {}).get('title_id')
    if tid:
        return int(tid, 16)
    return int(xex.read(title_update.game_xex(work))['title_id'], 16)


def installed(work, title, name):
    """Whether the package `name` is installed for title (dlc.install's folder and header)."""
    root = dlc.content_root(work, title)
    return (os.path.isdir(os.path.join(root, KIND, name)) and
            os.path.isfile(os.path.join(root, 'Headers', KIND, name + '.header')))


def _free(path):
    while not os.path.isdir(path):
        up = os.path.dirname(path)
        if up == path:
            break
        path = up
    return shutil.disk_usage(path).free


def install(work, record=None, log=print):
    """Installs the install disc's packages of the game's title that are not installed as they
    are; returns the record for prepare.json's steps.disc_content ({'packages': {rel: {'name',
    'size', 'mtime', 'installed'}}, and 'left_out' / 'error' when there are), or {} when the game
    data has none. record: the one an earlier run returned."""
    work = os.path.abspath(work)
    found = disc_packages(work)
    old = dict((record or {}).get('packages') or {})
    if not found and not old:
        return {}
    title = _title(work)
    tid = '%08X' % title
    packages, todo, left = {}, [], {}
    for e in found:
        if e['title'] != tid:
            left[e['rel']] = 'for title %s, not %s' % (e['title'], tid)
            continue
        if e['type'] != KIND:
            left[e['rel']] = 'content type %s, not %s' % (e['type'], KIND)
            continue
        st = os.stat(e['path'])
        entry = {'name': e['name'], 'size': st.st_size, 'mtime': int(st.st_mtime)}
        have = old.get(e['rel']) or {}
        if (have.get('installed') and have.get('size') == entry['size'] and
                have.get('mtime') == entry['mtime'] and installed(work, title, e['name'])):
            packages[e['rel']] = have
        else:
            todo.append((e, entry))
    # A package whose disc copy was removed after it was installed (--drop-sources) stays recorded
    # while its installed copy is there.
    seen = {e['rel'] for e in found}
    for rel, have in old.items():
        if rel not in seen and have.get('installed') and installed(work, title, have.get('name', '')):
            packages[rel] = dict(have, source='removed')
    rec = {'packages': packages}
    for rel, why in left.items():
        log('  install disc: %s %s: left out' % (rel, why))
    if left:
        rec['left_out'] = left
    if not todo:
        if packages:
            log('  install disc: its %d package(s) installed before' % len(packages))
        return rec
    need = sum(entry['size'] for _, entry in todo)
    free = _free(dlc.content_root(work, title))
    if need + MARGIN > free:
        rec['error'] = ('the install disc\'s %d package(s) need %.1f GB and %.1f GB are free: not '
                        'installed' % (len(todo), need / 1e9, free / 1e9))
        log('  install disc: ' + rec['error'])
        for e, entry in todo:
            packages[e['rel']] = dict(entry, installed=False)
        return rec
    log('  install disc: %d package(s) of %s, %.1f GB, installed (%.1f GB free)' % (
        len(todo), tid, need / 1e9, free / 1e9))
    names = set(dlc.install(work, [e['path'] for e, _ in todo], log))
    failed = []
    for e, entry in todo:
        ok = e['name'] in names
        packages[e['rel']] = dict(entry, installed=ok)
        if not ok:
            failed.append(e['rel'])
    if failed:
        rec['error'] = 'not installed: ' + ', '.join(failed)
    return rec


def update(work, log=print):
    """install() with the record in prepare.json read and written back (the `content` command,
    for a game prepared before)."""
    work = os.path.abspath(work)
    path = os.path.join(work, 'prepare.json')
    status = _status(work)
    steps = status.setdefault('steps', {})
    rec = install(work, steps.get('disc_content'), log)
    if rec:
        steps['disc_content'] = rec
    else:
        steps.pop('disc_content', None)
    if os.path.exists(path) or rec:
        with open(path, 'w', encoding='utf-8', newline='\n') as f:
            json.dump(status, f, indent=1)
    return rec


def deck_skip(work):
    """The game-data paths ('/'-separated) of the install disc's packages whose installed copy is
    there: `deck` sends that copy, not these."""
    status = _status(work)
    rec = (status.get('steps') or {}).get('disc_content') or {}
    packages = rec.get('packages') or {}
    if not packages:
        return set()
    try:
        title = _title(work, status)
    except (OSError, ValueError, KeyError):
        return set()
    return {rel for rel, e in packages.items()
            if e.get('installed') and installed(work, title, e.get('name', ''))}


def drop_sources(work, log=print):
    """Removes the install disc's copies of the packages installed (deck_skip), and the folders
    that leaves empty up to content/; returns the bytes freed. Only when its user asks."""
    work = os.path.abspath(work)
    data = os.path.join(work, 'game-data')
    freed = 0
    for rel in sorted(deck_skip(work)):
        p = os.path.join(data, *rel.split('/'))
        if not os.path.isfile(p):
            continue
        freed += os.path.getsize(p)
        os.remove(p)
        log('  removed game-data/%s (installed)' % rel)
        d = os.path.dirname(p)
        while os.path.normcase(d) != os.path.normcase(data) and not os.listdir(d):
            os.rmdir(d)
            if os.path.basename(d).lower() == 'content':
                break
            d = os.path.dirname(d)
    if freed:
        status = _status(work)
        rec = (status.get('steps') or {}).get('disc_content') or {}
        for e in (rec.get('packages') or {}).values():
            if e.get('installed'):
                e['source'] = 'removed'
        with open(os.path.join(work, 'prepare.json'), 'w', encoding='utf-8', newline='\n') as f:
            json.dump(status, f, indent=1)
    return freed
