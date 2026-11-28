"""Guest data constants the renderer reads: the default clear colour of Resolve.

When Resolve's pClearColor is NULL the XDK D3D clears with a constant from the executable's
data: PGR4's (XDK 6132) loads one float (`lis; lfs f31,-30196(r11)` = 0x82258A0C) and stores
it four times; XDK 20353's inner Resolve copies a 16-byte vector (`lis; addi; lvx128`): From
Dust 0x82007F50, Iron Brigade 0x8202EED0. Found here by that shape: the first `lfs` from a
constant address, or constant address whose `lvx`/`lvx128` follows, after a null check of a
pointer, in the first quarter of the function.
"""
import re

from .abi import _ops, _writes

LIS = re.compile(r'^lis (r\d+),(-?\d+)$')
DFORM = re.compile(r'^(-?\d+)\((r\d+)\)$')


def data_refs(insns):
    """[(index, address, kind)] of constant data addresses (lis + displacement / addi)."""
    out = []
    hi = {}
    for i, (_, text) in enumerate(insns):
        m = LIS.match(text)
        if m:
            hi[m.group(1)] = (int(m.group(2)) << 16) & 0xFFFFFFFF
            continue
        mn, ops = _ops(text)
        if mn == 'addi' and len(ops) == 3 and ops[1] in hi:
            addr = (hi[ops[1]] + int(ops[2])) & 0xFFFFFFFF
            kind = 'address'
            for _, nxt in insns[i + 1:i + 6]:
                nm, nops = _ops(nxt)
                if nm.startswith('lvx') and ops[0] in nops:
                    kind = 'vector'
                    break
            out.append((i, addr, kind))
        elif len(ops) == 2 and DFORM.match(ops[1]) and DFORM.match(ops[1]).group(2) in hi:
            d = DFORM.match(ops[1])
            addr = (hi[d.group(2)] + int(d.group(1))) & 0xFFFFFFFF
            out.append((i, addr, 'float' if mn == 'lfs' else mn))
        dest = _writes(mn, ops)
        if dest in hi and not (mn == 'addi' and dest == ops[1] and False):
            hi.pop(dest, None)
    return out


def default_clear_color(insns):
    """{'address', 'vector', 'index'} or None."""
    limit = max(64, len(insns) // 4)
    for i, addr, kind in data_refs(insns[:limit]):
        if not 0x82000000 <= addr < 0x8A000000:
            continue
        if kind == 'float':
            # Splatted into four consecutive stack words (stfs f,192/196/200/204(r1)).
            stores = [t for _, t in insns[i + 1:i + 10] if t.startswith('stfs ')]
            if len(stores) >= 4:
                return {'address': addr, 'vector': False, 'index': i}
        elif kind == 'vector':
            return {'address': addr, 'vector': True, 'index': i}
    return None


LWZ = re.compile(r'^lwz (r\d+),(-?\d+)\((r\d+)\)$')
ORI_BIN_MASK_LO = re.compile(r'^ori (r\d+),\1,24576$')  # with lis rN,-16384: 0xC0006000


MR_FROM_R4 = re.compile(r'^mr (r\d+),r4$')
ADDI_R4 = re.compile(r'^addi r4,(r\d+),(\d+)$')


def texture_fetch_offset(T, swap):
    """Where a D3DBaseTexture keeps its fetch constant, from Swap(device, front buffer, ...): the
    address it hands VdSwap, `addi r4,rT,N` with rT the front buffer kept from r4 (`mr rT,r4`).
    D3D 2.0.2135 (Geometry Wars: Retro Evolved): 16; the later XDKs keep it at 28. None when Swap
    has no such pair."""
    insns = T.funcs.get(swap) if swap else None
    if not insns:
        return None
    kept = None
    for _, text in insns[:16]:
        m = MR_FROM_R4.match(text)
        if m:
            kept = m.group(1)
            break
    if not kept:
        return None
    for _, text in insns:
        m = ADDI_R4.match(text)
        if m and m.group(1) == kept and 8 <= int(m.group(2)) <= 64:
            return int(m.group(2))
    return None


LWZ_R3_DEVICE = re.compile(r'^lwz r3,(\d+)\((r\d+)\)$')
MR_FROM_R3 = re.compile(r'^mr (r\d+),r3$')
LD_DEVICE = re.compile(r'^ld r\d+,(\d+)\((r\d+)\)$')


def push_offset(T, make_space):
    """Where the D3D device keeps its push pointer (the last written dword), from MakeSpace:
    it returns it, `lwz r3,N(rD)` just before its `blr`, rD the device kept from r3. D3D
    2.0.2135 (Geometry Wars: Retro Evolved): 0; 2.0.3529 (DOOM, XBLA): 40. None when not found."""
    insns = T.funcs.get(make_space) if make_space else None
    if not insns:
        return None
    dev = next((m.group(1) for _, t in insns[:12] for m in [MR_FROM_R3.match(t)] if m), None)
    for i in range(len(insns) - 1, max(len(insns) - 8, 0), -1):
        m = LWZ_R3_DEVICE.match(insns[i][1])
        if m and m.group(2) == dev and int(m.group(1)) <= 64:
            return int(m.group(1))
    return None


def dirty_masks_offset(T, draw_vertices):
    """Where the D3D device's dirty masks start, from DrawVertices: it reads them first, `ld
    rX,N(rD)` with rD the device kept from r3; the lowest N. 2.0.3529: 0 (five masks, the push
    pointer after them at +40). None when not found."""
    insns = T.funcs.get(draw_vertices) if draw_vertices else None
    if not insns:
        return None
    dev = next((m.group(1) for _, t in insns[:12] for m in [MR_FROM_R3.match(t)] if m), None)
    offs = [int(m.group(1)) for _, t in insns[:24] for m in [LD_DEVICE.match(t)]
            if m and m.group(2) == dev and int(m.group(1)) <= 64]
    return min(offs) if len(offs) >= 3 else None


def bin_mask_offset(T):
    """The D3D device's bin mask offset: where the segment start reads the two words it writes
    after SET_BIN_MASK_LO / _HI (0xC0006000, 0xC0006100), `lwz rN,off(rDevice)` then
    `lwz rM,off+4(rDevice)` (Iron Brigade's and From Dust's 2.0.20353: 12956; PGR4's 6132:
    12700; Midnight Club: Los Angeles's 6995: 12708). A replayed command buffer starts from that
    mask (cmd_replay.cpp): read at the wrong offset, Midnight Club's predicated draws were all
    skipped. The most common offset found, or None."""
    from collections import Counter
    found = Counter()
    for insns in T.funcs.values():
        for i, (_, text) in enumerate(insns):
            if not ORI_BIN_MASK_LO.match(text):
                continue
            for j in range(i + 1, min(i + 9, len(insns))):
                m = LWZ.match(insns[j][1])
                if not m or not 8000 <= int(m.group(2)) <= 20000:
                    continue
                off, dev = int(m.group(2)), m.group(3)
                if any((LWZ.match(t) and LWZ.match(t).group(2) == str(off + 4) and
                        LWZ.match(t).group(3) == dev) for _, t in insns[j + 1:j + 8]):
                    found[off] += 1
                break
    return found.most_common(1)[0][0] if found else None
