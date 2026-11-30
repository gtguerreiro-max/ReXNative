"""adapt.indexed_up: BeginIndexedVertices found by its place in the D3D library, and never a
function that writes no draw packet. Run: python -m unittest discover -s tests"""
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from rexnative import adapt, listing  # noqa: E402

BEGIN_VERTICES, DRAW_VERTICES, MAKE_SPACE = 0x82100000, 0x82200000, 0x82300000


def fn(*body, calls=()):
    """A listing: a prologue, the body's instructions, a `bl` to each of `calls`, a return."""
    return ['mflr r12'] + list(body) + ['bl 0x%08x' % c for c in calls] + ['blr']


def tree(funcs):
    """A listing.Tree of {address: [instruction text]}."""
    return listing.Tree('test', {a: [(a + 4 * i, t) for i, t in enumerate(insns)]
                                 for a, insns in funcs.items()})


def rows():
    return {n: {'address': None} for n in ('BeginIndexedVertices', 'DrawIndexedVerticesUP',
                                           'DrawVerticesUP')} | {
        'DrawVertices': {'address': DRAW_VERTICES}, 'MakeSpace': {'address': MAKE_SPACE},
        'BeginVertices': {'address': BEGIN_VERTICES}}


# Grand Theft Auto V's (D3D 2.0.21250): BeginShaderConstantF4 calls only a push-buffer reserve,
# which calls MakeSpace, and writes a SET_SHADER_CONSTANTS header (0xC0005600).
RESERVE, SHADER_CONSTANTS = 0x82150000, 0x82140000
GTA = {
    RESERVE: fn('lwz r11,48(r3)', 'cmplw cr6,r11,r10', calls=(MAKE_SPACE,)),
    SHADER_CONSTANTS: fn('oris r10,r10,49152', 'ori r10,r10,22016', calls=(RESERVE,)),
    MAKE_SPACE: fn('nop'),
}
# A real BeginIndexedVertices: it tests the index format for 32-bit indices (r8) and writes a
# predicated DRAW_INDX header (0xC0032201); DrawIndexedVerticesUP calls only it.
BEGIN_INDEXED, DRAW_INDEXED_UP = 0x82160000, 0x82170000
REAL = {
    BEGIN_INDEXED: fn('rlwinm. r22,r8,0,29,29', 'lis r11,-16381', 'ori r11,r11,8705',
                      calls=(MAKE_SPACE,)),
    DRAW_INDEXED_UP: fn('mr r31,r3', calls=(BEGIN_INDEXED,)),
}


class IndexedUp(unittest.TestCase):
    def test_constant_writer_is_not_begin_indexed_vertices(self):
        funcs = rows()
        adapt.indexed_up(tree(GTA), funcs)
        self.assertIsNone(funcs['BeginIndexedVertices']['address'])
        self.assertIsNone(funcs['DrawIndexedVerticesUP']['address'])

    def test_the_pair_that_draws_is_found(self):
        funcs = rows()
        adapt.indexed_up(tree(GTA | REAL), funcs)
        self.assertEqual(funcs['BeginIndexedVertices']['address'], BEGIN_INDEXED)
        self.assertEqual(funcs['DrawIndexedVerticesUP']['address'], DRAW_INDEXED_UP)

    def test_begin_indexed_vertices_alone(self):
        # Grand Theft Auto V keeps BeginIndexedVertices without DrawIndexedVerticesUP.
        funcs = rows()
        adapt.indexed_up(tree(GTA | {BEGIN_INDEXED: REAL[BEGIN_INDEXED]}), funcs)
        self.assertEqual(funcs['BeginIndexedVertices']['address'], BEGIN_INDEXED)
        self.assertIsNone(funcs['DrawIndexedVerticesUP']['address'])

    def test_draw_header(self):
        t = tree({1: fn('li r5,8704'), 2: fn('ori r10,r10,22016'), 3: fn('ori r9,r9,13825')})
        self.assertTrue(adapt.writes_draw_packet(t, 1))
        self.assertFalse(adapt.writes_draw_packet(t, 2))
        self.assertTrue(adapt.writes_draw_packet(t, 3))


if __name__ == '__main__':
    unittest.main()
