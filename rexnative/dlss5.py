"""Which DLSS 5 look suits a game (renderer/src/native/dlss5_looks.h): its default, written into
the game's settings by `project` (the settings HUD changes it, and a choice made there stays).

The pick: a game checked by eye (KNOWN, by title id), else a word of its name (KEYWORDS: the
cel-shaded, anime, 2D and abstract games, stylized 3D, racing), else cinematic, the look for
realistic games. Looks, from the gentlest: cel (cel-shaded, anime, 2D: flat colours kept),
stylized (cartoon and painterly 3D: hues kept), natural, cinematic, cinematic2 (two passes),
strong.

Since 2026-11-28 DLSS 5 runs on the finished image (rexnative.dlss5_stage auto), with the full
network: there one Cinematic pass changed as much as two did on the HDR scene, and the second pass
greyed Forza Horizon's sunlight and stained The Bureau's dark street purple (Natural did too),
so racing games take Cinematic now, not Cinematic with two passes (docs/NOTES.md, DLSS 5: what the
model is given).

The pick written into a settings file is marked (PICK_NOTE, the comment above the key): `project`
replaces a look that is still its own earlier pick when the pick changes, and leaves one the player
chose.
"""
import json
import os
import re

LOOKS = ('cinematic', 'cinematic2', 'natural', 'stylized', 'cel', 'strong', 'custom')

# Title id -> look, for the games prepared so far (2026-11-18).
KNOWN = {
    '58411247': 'cel',         # Jet Set Radio: cel-shaded
    '58410847': 'cel',         # Castlevania: Symphony of the Night: 2D sprites
    '584109BE': 'cel',         # Spelunky: 2D
    '58410A5A': 'cel',         # Super Meat Boy: 2D
    '584113C3': 'cel',         # Dungeons & Dragons: Chronicles of Mystara: 2D sprites
    '58410841': 'stylized',    # 3D Ultra Minigolf Adventures: cartoon
    '584108F1': 'stylized',    # Bionic Commando: Rearmed: 2.5D, saturated
    '584112A5': 'stylized',    # Brothers: A Tale of Two Sons: painterly
    '58411252': 'stylized',    # Double Dragon: Neon: neon cartoon
    '584111F7': 'stylized',    # Minecraft: blocks
    '584111EB': 'stylized',    # Orcs Must Die!: cartoon
    '434D07D5': 'stylized',    # Overlord: storybook fantasy
    '434D0809': 'stylized',    # Overlord II
    '4D5307F1': 'stylized',    # Fable II: painterly fantasy
    '545407F8': 'cinematic',   # Midnight Club: Los Angeles: racing
    '465307E4': 'cinematic',   # Dark Souls II
    '4D5309B1': 'cinematic',   # Halo: Combat Evolved Anniversary
    '584109C2': 'cinematic',   # Perfect Dark (XBLA)
    '54540859': 'cinematic',   # Top Spin 4
    # 2026-11-28, by their art (a realistic look had been picked for them):
    '43430817': 'stylized',    # Asura's Wrath: anime 3D
    '58410822': 'cel',         # Darwinia: abstract polygons and sprites
    '584107ED': 'cel',         # Geometry Wars: Retro Evolved: neon vectors
    '58411453': 'cel',         # Geometry Wars 3: Dimensions: neon vectors
    '58410A95': 'stylized',    # Iron Brigade: cartoon steampunk
    '58410A34': 'stylized',    # Crazy Taxi: saturated arcade
    '58410B5D': 'stylized',    # Burnout Crash: saturated arcade (was 'crash', meant for Crash Bandicoot)
}

# Words of a game's name (lower case) -> look; the first list that matches wins.
KEYWORDS = [
    ('cel', ['jet set radio', 'borderlands', 'naruto', 'dragon ball', 'one piece', 'tales of',
             'eternal sonata', 'simpsons', 'crackdown', 'afro samurai', 'catherine',
             'prince of persia', 'el shaddai', 'castle crashers', 'xiii', 'street fighter',
             'marvel vs', 'metal slug', 'castlevania', 'spelunky', 'meat boy', 'braid', 'limbo',
             'elysian tail', 'mega man', 'rayman', 'scott pilgrim', 'battleblock', 'shank',
             'guilty gear', 'blazblue', 'persona', 'ninja gaiden 3', 'sonic', 'okami',
             'cel damage', 'viewtiful', 'zone of the enders', 'darkstalkers', 'king of fighters',
             'mystara', 'contra', 'outland', 'trials', 'mark of the ninja', 'fez']),
    ('stylized', ['overlord', 'orcs must die', 'minecraft', 'diablo', 'fable', 'viva pinata',
                  'banjo', 'kameo', 'brothers', 'double dragon', 'minigolf', 'plants vs',
                  'torchlight', 'trine', 'lego', 'ratchet', 'spyro', 'crash bandicoot',
                  'psychonauts',
                  'costume quest', 'brutal legend', 'bionic commando rearmed', 'world of warcraft',
                  'darksiders', 'kingdom hearts', 'dishonored', 'team fortress', 'portal',
                  'mirror\'s edge', 'alice', 'splosion', 'raskulls', 'peggle']),
    ('cel', ['geometry wars', 'darwinia', 'asteroids', 'pac-man', 'space invaders']),
    ('cinematic', ['midnight club', 'forza', 'need for speed', 'burnout', 'project gotham',
                    'dirt', 'grid', 'ridge racer', 'test drive', 'split/second', 'blur',
                    'motorstorm', 'f1 20', 'gran turismo', 'race driver', 'colin mcrae', 'nascar',
                    'motogp', 'pure', 'sega rally', 'hot pursuit', 'driver: san francisco']),
    ('natural', ['deus ex']),
]


def look_for(work):
    """(look, why) for the prepared game in work."""
    try:
        prep = json.load(open(os.path.join(work, 'prepare.json'), encoding='utf-8'))
    except (OSError, ValueError):
        prep = {}
    tid = ((prep.get('xex') or {}).get('title_id') or '').upper()
    if tid in KNOWN:
        return KNOWN[tid], 'checked by eye (%s)' % tid
    from .deck import title_of
    name = ' ' + re.sub(r'[^a-z0-9/\' ]+', ' ', title_of(work).lower()) + ' '
    for look, words in KEYWORDS:
        for w in words:
            if ' ' + w in name:
                return look, 'its name has "%s"' % w
    return 'cinematic', 'the default (realistic)'


PICK_NOTE = '# dlss5_look picked by rexnative: %s'
_NOTE_RE = re.compile(r'(?m)^# dlss5_look picked by rexnative: ([a-z0-9]+)\r?\n')
_LOOK_RE = re.compile(r'(?m)^\s*dlss5_look\s*=\s*"([^"]*)"')


def set_look(text, look):
    """text with [rexnative] dlss5_look = look, marked as the tool's pick (PICK_NOTE above it)."""
    from .deck import toml_set
    text = _NOTE_RE.sub('', text)
    text = toml_set(text, 'rexnative', 'dlss5_look', '"%s"' % look)
    return re.sub(r'(?m)^(\s*dlss5_look\s*=)', (PICK_NOTE % look).replace('\\', '\\\\') + '\n\\1',
                  text, count=1)


def apply(work, settings_files, log=print):
    """Sets [rexnative] dlss5_look in each settings file: where it has none, or where the look there
    is still this tool's earlier pick (PICK_NOTE) and the pick changed. A look the player chose in
    the HUD stays. Returns the look."""
    look, why = look_for(work)
    for path in settings_files:
        if not os.path.exists(path):
            continue
        text = open(path, encoding='utf-8').read()
        m = _LOOK_RE.search(text)
        note = _NOTE_RE.search(text)
        if m and not (note and note.group(1) == m.group(1) and m.group(1) != look):
            continue
        with open(path, 'w', encoding='utf-8', newline='\n') as f:
            f.write(set_look(text, look))
    log('%s: DLSS 5 look %s (%s)' % (os.path.basename(os.path.normpath(work)), look, why))
    return look
