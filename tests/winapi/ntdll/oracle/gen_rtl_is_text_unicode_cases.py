#!/usr/bin/env python3
"""Generate tests/winapi/ntdll/rtl_is_text_unicode_cases.inc: every buffer the
Windows RtlIsTextUnicode probes fed in, with Windows' return value and its
all-tests (0xFFFF) result mask.

Buffers are rebuilt exactly as tests/oracle_data/rtl_strings_probe.c,
rtl_strings_detail_probe.c, rtl_is_text_unicode_probe.c and
rtl_is_text_unicode_tail_probe.c build them (including their LCG); the
results come from their x64 .expected files (the .x86.expected files carry
the same IsText values). Only the first 512 bytes are emitted:
RtlIsTextUnicode examines no more (rtl_string_conversions.cpp).

Excluded: "neg" (Size -2 reads the probe's own memory past the buffer) and
the "F2 l=* s=7" family, which Windows flags ILLEGAL_CHARS for no rule the
other cases support (recorded in rtl_string_conversions.cpp).

Usage (repository root): python3 tests/winapi/ntdll/oracle/gen_rtl_is_text_unicode_cases.py
"""
import pathlib
import re
import struct

root = pathlib.Path(__file__).resolve().parents[4]
data = root / "tests/oracle_data"
def W(units): return b''.join(struct.pack('<H', u & 0xffff) for u in units)
def ws(s): return W([ord(c) for c in s])
cases = {}
t = "Hello World, this is a test."
tb = ws(t); n = len(tb)
cases['ascii16'] = (tb, n)
rev = bytes(b for i in range(0, n, 2) for b in (tb[i+1], tb[i]))
cases['rev_ascii16'] = (rev, n)
cases['bom'] = (b'\xff\xfe' + tb, n + 2)
cases['rev_bom'] = (b'\xfe\xff' + rev, n + 2)
cases['bom_only'] = (b'\xff\xfe', 2); cases['rev_bom_only'] = (b'\xfe\xff', 2)
cases['ansi'] = (t.encode(), len(t)); cases['ansi_short'] = (b'Hi', 2); cases['ansi4'] = (b'Hiya', 4)
cases['cjk'] = (W([0x4e00,0x4e8c,0x4e09,0x56db,0x4e94,0x516d,0x4e03,0x516b,0x4e5d,0x5341]), 20)
crlf = ws("line1\r\nline2\r\n"); cases['crlf'] = (crlf, len(crlf))
cases['rev_crlf'] = (bytes(b for i in range(0, len(crlf), 2) for b in (crlf[i+1], crlf[i])), len(crlf))
cases['odd'] = (tb, n - 1)
cases['binary'] = (bytes(((i * 37 + 11) & 0xff) for i in range(64)), 64)
cases['zeros'] = (bytes(64), 64)
cases['widenul'] = (ws("ab\0cd\0ef"), 16)
cases['fffe'] = (W([0x61,0x62,0xfffe,0x63,0x64]), 10); cases['ffff'] = (W([0x61,0x62,0xffff,0x63,0x64]), 10)
cases['feff_mid'] = (W([0x61,0x62,0xfeff,0x63,0x64]), 10)
cases['spaces'] = (ws(' ' * 10), 20); cases['tabs'] = (ws("a\tb\tc\td"), 14); cases['newlines'] = (ws("a\nb\nc\nd"), 14)
cases['0a0d'] = (W([0x0a0d, 0x0a0d, 0x41]), 6); cases['ansi_crlf'] = (b'\r\n' * 4, 8); cases['ansi_nulls'] = (b'ab\0\0cd', 6)
lat = "été à Paris, très chaud"; cases['latin1'] = (ws(lat), len(lat) * 2)
cyr = "Привет мир"; cases['cyrillic'] = (ws(cyr), len(cyr) * 2)
for k in range(17): cases['sweep%d' % k] = (W([(ord('a') + i) if i < k else (0x8000 + i * 0x1111) for i in range(16)]), 32)
for k in range(1, 9): cases['hidiv%d' % k] = (W([((0x30 + (i % k)) << 8) | (0x41 + i) for i in range(32)]), 64)
for k in range(1, 9): cases['lodiv%d' % k] = (W([((0x41 + i) << 8) | (0x30 + (i % k)) for i in range(32)]), 64)
base = [ord('a') + i for i in range(10)]
for name, v in (('ascii16_one_hi', 0x100), ('ascii16_e9', 0xe9), ('ascii16_rev_cr', 0xd00), ('ascii16_rev_space', 0x2000)):
    b2 = list(base); b2[5] = v; cases[name] = (W(b2), 20)
cases['ansi300'] = (bytes(ord('a') + (i % 26) for i in range(300)), 300)
cases['ascii16_300'] = (W([ord('a') + (i % 26) for i in range(150)]), 300)
cases['prefix_then_bin'] = (W([(ord('a') + (i % 26)) if i < 200 else (0x8000 + i * 0x0101) for i in range(400)]), 800)
cases['bin_then_text'] = (W([(0x8000 + i * 0x0101) if i < 200 else (ord('a') + (i % 26)) for i in range(400)]), 800)
cases['dbcsish'] = (b'\x82\xa0\x82\xa2', 4)
lcg = [12345]
def rnd():
    lcg[0] = (lcg[0] * 1103515245 + 12345) & 0xffffffff
    return (lcg[0] >> 16) & 0xffff
hs = [0, 1, 4, 0x30, 0x4e, 0x80, 0xff]; ss = [0, 1, 3, 7, 13, 37]
for h in hs:
    for s in ss: cases['F1 h=%02x s=%d' % (h, s)] = (W([(h << 8) | ((0x41 + i * s) & 0xff) for i in range(32)]), 64)
for h in hs:
    for s in ss: cases['F2 l=%02x s=%d' % (h, s)] = (W([(((0x41 + i * s) & 0xff) << 8) | h for i in range(32)]), 64)
masks = [0, 1, 3, 7, 0xf, 0x1f, 0x3f, 0x7f, 0xff]
for m in masks:
    for rep in range(3):
        u = []
        for i in range(32):
            r = rnd(); u.append((((r >> 8) & m) << 8) | (r & 0xff))
        cases['F3 mask=%02x rep=%d' % (m, rep)] = (W(u), 64)
for m in masks:
    for rep in range(2):
        u = []
        for i in range(32):
            r = rnd(); u.append((((r >> 8) & 0xff) << 8) | (r & m))
        cases['F3r mask=%02x rep=%d' % (m, rep)] = (W(u), 64)
cs = [0x01, 0x09, 0x0a, 0x0d, 0x1f, 0x20, 0x21, 0x41, 0x61, 0x70, 0x71, 0x7a, 0x7e, 0x7f, 0x80, 0xff, 0x100, 0x3000, 0x2000, 0x0d00, 0xa0]
for c in cs:
    for l in [2, 3, 4, 8, 16, 32]: cases['F4 c=%04x n=%d' % (c, l)] = (W([c] * l), l * 2)
for k in range(2, 41): cases['F5 seq%d' % k] = (W([ord('a') + i % 26 for i in range(k)]), k * 2)
for k in range(2, 41): cases['F5 jump%d' % k] = (W([ord('a') + (i * 7) % 26 for i in range(k)]), k * 2)
for k in range(2, 21): cases['F5 az%d' % k] = (W([ord('a') if i % 2 else ord('z') for i in range(k)]), k * 2)
for k in range(2, 21): cases['F5 ab%d' % k] = (W([ord('a') if i % 2 else ord('b') for i in range(k)]), k * 2)
for nn in range(3, 13): cases['F6 n=%d' % nn] = (W([ord('a')] * 8), nn)
vs = [0x0000, 0x00ff, 0x0100, 0x0a0d, 0x0d0a, 0xfffe, 0xffff, 0xfeff, 0x3000, 0x2000, 0x0900, 0x0a00, 0x0d00, 0x000d, 0x0009, 0x000a, 0xd800, 0xdc00]
for v in vs:
    for pos in range(3):
        u = [ord('a') + i for i in range(16)]; u[[0, 8, 15][pos]] = v
        cases['F7 v=%04x pos=%d' % (v, pos)] = (W(u), 32)
for cut in range(4, 201, 4):
    u = []
    for i in range(300): u.append((ord('a') + i % 26) if i < cut else (0x8000 | (rnd() & 0x7fff)))
    cases['F8 cut=%d' % cut] = (W(u), 600)
for cut in range(4, 201, 4):
    u = []
    for i in range(300): u.append((0x8000 | (rnd() & 0x7fff)) if i < cut else (ord('a') + i % 26))
    cases['F9 cut=%d' % cut] = (W(u), 600)
cases['F10 bom_ab'] = (W([0xfeff, 0x61, 0x62]), 6); cases['F10 rbom_ab'] = (W([0xfffe, 0x61, 0x62]), 6)
cases['F10 bom_a_odd'] = (W([0xfeff, 0x61, 0x62]), 5); cases['F10 bom_3'] = (W([0xfeff, 0x61, 0x62]), 3)
meas = {}
for l in open(data / 'rtl_strings_probe.expected'):
    m = re.match(r'IsText (\S+) n=(-?\d+) null=\d all=(\d)/([0-9a-f]+)', l)
    if m: meas[m.group(1)] = (int(m.group(3)), int(m.group(4), 16))
for l in open(data / 'rtl_strings_detail_probe.expected'):
    m = re.match(r'(F\d+ .*?) r=(\d) m=([0-9a-f]+)', l)
    if m: meas[m.group(1)] = (int(m.group(2)), int(m.group(3), 16))

B4141 = W([0x4141])
def add(name, units, n, tail=B4141):
    cases[name] = (W(units) + tail + bytes(8), n)
g1 = [0x0000, 0x0001, 0x0009, 0x000d, 0x0020, 0x0041, 0x0048, 0x007e, 0x007f, 0x0080, 0x00ff, 0x0100, 0x0d00, 0x2000, 0x3000, 0x4100, 0x4800, 0x6948, 0x4e00, 0x0a0d, 0x0d0a, 0xfeff, 0xfffe, 0xffff, 0x1234, 0x4141]
for v in g1: add('G1 %04x' % v, [v], 2)
vv = [0x01, 0x09, 0x10, 0x20, 0x30, 0x40, 0x41, 0x50, 0x60, 0x61, 0x70, 0x7a, 0x7e]
for a in vv:
    for b in vv: add('G2 %02x %02x' % (a, b), [a, b], 4)
for x in range(1, 0x7f, 5):
    add('G3 a %02x a' % x, [0x61, x, 0x61], 6); add('G3 %02x a %02x' % (x, x), [x, 0x61, x], 6)
    add('G3 a a %02x' % x, [0x61, 0x61, x], 6); add('G3 20 %02x 7e' % x, [0x20, x, 0x7e], 6)
g4 = [0x0000, 0x0a0d, 0x0d0a, 0xfffe, 0xffff, 0xfeff, 0x000d, 0x000a, 0x0009, 0x0020, 0x3000, 0x0d00, 0x0a00, 0x0900, 0x2000, 0x007f, 0x0080, 0x0100]
for v in g4:
    for pos in range(8):
        u = [ord('a') + i for i in range(8)]; u[pos] = v; add('G4 %04x @%d' % (v, pos), u, 16)
for j in range(16):
    b = bytearray(W([0x4141] * 9)); b[j] = 0; cases['G5 zero@%d' % j] = (bytes(b), 16); cases['G5 odd zero@%d' % j] = (bytes(b), 15)
hh = [10, 10, 10, 29, 30, 31, 0x20, 0x20, 0x20]; ll = [29, 30, 31, 10, 10, 10, 0x5f, 0x60, 0x61]
for k in range(9):
    for ln in (1, 2, 4, 8): add('G6 h=%02x l=%02x n=%d' % (hh[k], ll[k], ln), [(hh[k] << 8) | ll[k]] * ln, ln * 2)
for k in range(1, 5):
    u = [0x0a0d] * k + [0x41, 0x41]; add('G7 crlf%d+A' % k, u, (k + 1) * 2); add('G7 crlf%d+AA' % k, u, (k + 2) * 2)
add('G7 A crlf A', [0x41, 0x0a0d, 0x41, 0x41], 6); add('G7 A crlf A A', [0x41, 0x0a0d, 0x41, 0x41], 8)
add('G7 crlf A crlf A', [0x0a0d, 0x41, 0x0a0d, 0x41], 8); add('G7 lfcr lfcr A', [0x0d0a, 0x0d0a, 0x41, 0x41], 6)
for pos in range(12):
    u = [ord('a') + (i * 5) % 26 for i in range(12)]; u[pos] = ord('A'); add('G8 upper@%d' % pos, u, 24)
add('G8 base', [ord('a') + (i * 5) % 26 for i in range(12)], 24)
for b in [0x0000, 0x0041, 0x00a0, 0x4141, 0x4100, 0x0100, 0x00ff, 0xeeee]:
    for o in [0, 2, 4, 6, 8, 1]: add('H1 off=%d beyond=%04x' % (o, b), [ord('a') + i for i in range(8)], 16, W([b]))
for b in (0x4141, 0, 0x61):
    for lv in [0x68, 0x7f, 0x00, 0x30, 0x50, 0x60, 0x66, 0x67, 0x69, 0x6a, 0x70, 0x78, 0x41, 0x61]:
        u = [ord('a') + i for i in range(7)] + [lv]; add('H2 beyond=%04x last=%02x' % (b, lv), u, 16, W([b]))
for n in range(4, 13):
    for j in range(n):
        b = bytearray(b'\x41' * 32); b[j] = 0; cases['H3 n=%d zero@%d' % (n, j)] = (bytes(b), n)
pv = [0x01, 0x20, 0x41, 0x61, 0x7e]
for bb in (0x4141, 0):
    for a in pv:
        for c in pv: add('H4 beyond=%04x %02x %02x' % (bb, a, c), [a, c], 4, W([bb]))
for bb in (0x4141, 0):
    for k in range(1, 13): add('H5 beyond=%04x a*%d' % (bb, k), [0x61] * k, 2 * k, W([bb]))
for bb in (0x4141, 0):
    for k in range(2, 31): add('H6 beyond=%04x seq%d' % (bb, k), [ord('a') + i % 26 for i in range(k)], 2 * k, W([bb]))
for fn in (data / 'rtl_is_text_unicode_probe.expected', data / 'rtl_is_text_unicode_tail_probe.expected'):
    for l in open(fn):
        m = re.match(r'([GH]\d+ .*?) r=(\d) m=([0-9a-f]+)', l)
        if m: meas[m.group(1)] = (int(m.group(2)), int(m.group(3), 16))

out = ["// Generated by tests/winapi/ntdll/oracle/gen_rtl_is_text_unicode_cases.py; do not edit.",
       "// {tag, first min(size, 512) bytes as hex, size, Windows return, Windows mask}"]
count = 0
for k, (buf, n) in cases.items():
    if k not in meas or n < 0 or re.match(r"F2 l=.. s=7$", k):
        continue
    ret, mask = meas[k]
    out.append('{"%s", "%s", %d, %d, 0x%04x},' % (k, buf[:min(n, 512)].hex(), n, ret, mask))
    count += 1
(root / "tests/winapi/ntdll/rtl_is_text_unicode_cases.inc").write_text("\n".join(out) + "\n")
print("wrote", count, "cases")
