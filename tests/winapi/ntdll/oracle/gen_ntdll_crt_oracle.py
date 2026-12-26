#!/usr/bin/env python3
"""Generate tests/winapi/ntdll/ntdll_crt_oracle.inc and the ctype tables
src/winapi/system/ntdll/ntdll_crt_ctype.inc from the saved Windows outputs of
ntdll_crt_probe.c (x86 and x64), and check the probe's export-presence rows
against the census of the real Windows export tables
(windows_exports.tsv beside this script, when it is there). ntdll's towupper is
not emitted here: it must equal the RtlUpcaseUnicodeChar runs that
gen_rtl_upcase_runs.py writes to include/vitreo/rtl_upcase_runs.inc, and this
script fails if the two measurements disagree.

    gen_ntdll_crt_oracle.py           rewrite both .inc files
    gen_ntdll_crt_oracle.py --check   fail if either is stale
"""
from pathlib import Path
import sys

here = Path(__file__).resolve().parent
root = here.parents[3]
target = here.parent / 'ntdll_crt_oracle.inc'
table_target = root / 'src/winapi/system/ntdll/ntdll_crt_ctype.inc'
KNOWN = set('betackTWmxsj')


def load(bits):
    lines = []
    for l in (here / f'ntdll_crt_probe{bits}.expected').read_text(errors='replace').splitlines():
        l = l.rstrip('\r')
        if not l or l[0] not in KNOWN or (len(l) > 1 and l[1] != '\t'):
            continue
        lines.append(l.split('\t'))
    assert lines[0] == ['b', '4' if bits == 32 else '8'], (bits, lines[0])
    return lines


rows = {b: load(b) for b in (32, 64)}

# Export presence == the census, both ABIs.
census = here / 'windows_exports.tsv'
if census.exists():
    exported = set()
    for l in census.read_text().splitlines():
        f = l.split('\t')
        if len(f) >= 3 and f[1] == 'ntdll.dll':
            exported.add((f[0], f[2]))
    for bits in (32, 64):
        for r in rows[bits]:
            if r[0] == 'e':
                want = (str(bits), r[1]) in exported
                assert want == (r[2] == '1'), ('census disagrees with the probe', bits, r)

# ---- the ctype tables (identical on both ABIs) ----
NARROW = {'isalnum': 0x107, 'isalpha': 0x103, 'iscntrl': 0x20, 'isdigit': 0x04, 'isgraph': 0x117,
          'islower': 0x02, 'isprint': 0x157, 'ispunct': 0x10, 'isspace': 0x08, 'isupper': 0x01,
          'isxdigit': 0x80}
WIDE = {'iswalnum': 0x107, 'iswalpha': 0x103, 'iswdigit': 0x04, 'iswgraph': 0x117,
        'iswlower': 0x02, 'iswprint': 0x157, 'iswspace': 0x08, 'iswxdigit': 0x80}


def tables(bits):
    t = {}
    w = {}
    for r in rows[bits]:
        if r[0] == 'T':
            b = bytes.fromhex(r[4])
            t[r[1]] = [int.from_bytes(b[i:i + 2], 'little') for i in range(0, len(b), 2)]
        elif r[0] == 'W':
            w.setdefault(r[1], []).append((int(r[2], 16), int(r[3], 16), int(r[4], 16)))
    return t, w


def expand(runs, signed=False):
    out = [0] * 0x10000
    for a, z, v in runs:
        if signed and v >= 0x80000000:
            v -= 1 << 32
        for c in range(a, z + 1):
            out[c] = v
    return out


t32, w32 = tables(32)
t64, w64 = tables(64)
assert t32 == t64 and w32 == w64, 'ctype differs between x86 and x64'
ctype = [0] * 256
for name in NARROW:
    for c in range(256):
        ctype[c] |= t64[name][c + 1]
for name, mask in NARROW.items():
    for c in range(256):
        assert ctype[c] & mask == t64[name][c + 1], (name, c)
    assert t64[name][0] == ctype[255] & mask, (name, 'EOF reads entry 0xff')
wct = expand(w64['iswctype'])
assert all(v == 0 for v in wct[256:]), 'wide classification above U+00FF'
for name, mask in WIDE.items():
    got = expand(w64[name])
    assert all(got[c] == wct[c] & mask for c in range(0x10000)), name
assert all(v == (1 if c < 0x80 else 0) for c, v in enumerate(expand(w64['iswascii'])))
one_bit = expand(w64['iswctype/100'])
assert all(one_bit[c] == wct[c] & 0x100 for c in range(0x10000))
lower = expand(w64['towlower'], True)
for c in range(0x10000):
    want = 0x20 if (0x41 <= c <= 0x5a or (0xc0 <= c <= 0xde and c != 0xd7)) else 0
    assert lower[c] == want, ('towlower is not the Latin-1 rule', hex(c))
upruns = []
for a, z, v in w64['towupper']:
    if v >= 0x80000000:
        v -= 1 << 32
    if v:
        upruns.append((a, z, v))
sys.path.insert(0, str(here))
from gen_rtl_upcase_runs import load_runs as load_rtl_upcase_runs  # noqa: E402
assert [(a, z, v % 0x10000) for a, z, v in upruns] == \
    [(a, z, v % 0x10000) for a, z, v in load_rtl_upcase_runs()], \
    'ntdll towupper differs from RtlUpcaseUnicodeChar (rtl_strings_probe "up" rows)'

# The wide integer parsers' digits (wcstol base 36 over each unit): ASCII
# 0-9 A-Z a-z, plus the Unicode decimal digit runs, as {first, last, value of
# first}; and their white space (= iswspace).
digit = expand(w64['wcstol_digit36'])
for c in range(0x80):
    ch = chr(c)
    want = int(ch, 36) if ch.isalnum() else 0xff
    assert digit[c] == want, ('ASCII digit', c)
druns = []
for c in range(0x80, 0x10000):
    v = digit[c]
    if v == 0xff:
        continue
    assert v < 10, ('non-ASCII letter digit', hex(c))
    if druns and druns[-1][1] == c - 1 and druns[-1][2] + (c - druns[-1][0]) == v:
        druns[-1][1] = c
    else:
        druns.append([c, c, v])
skip = expand(w64['wcstol_skip'])
for c in range(0x10000):
    space = (wct[c] & 8) != 0
    zero = digit[c] == 0
    assert skip[c] == (1 if (space or zero or c == 0x2b) else 0), ('wide skip', hex(c))
nskip = t64['strtol_skip']
ndig = t64['strtol_digit36']
for c in range(256):
    ch = chr(c)
    assert ndig[c] == (int(ch, 36) if c < 0x80 and ch.isalnum() else 0xff), ('narrow digit', c)
    assert nskip[c] == (1 if c in (9, 10, 11, 12, 13, 32, 43, 48) else 0), ('narrow skip', c)

tl = ['// Generated by tests/winapi/ntdll/oracle/gen_ntdll_crt_oracle.py from the',
      '// ntdll_crt_probe T/W rows (identical on x86 and x64): the ctype table of',
      '// ntdll\'s is* functions (index = unsigned char), iswctype(c, 0xffff) for',
      '// U+0000..U+00FF (0 above). towupper is RtlUpcaseUnicodeChar:',
      '// include/vitreo/rtl_upcase_runs.inc.', '',
      'static constexpr u16 kCtype[256] = {']
for i in range(0, 256, 16):
    tl.append('    ' + ', '.join('0x%03x' % v for v in ctype[i:i + 16]) + ',')
tl.append('};')
tl.append('static constexpr u16 kWctype[256] = {')
for i in range(0, 256, 16):
    tl.append('    ' + ', '.join('0x%03x' % v for v in wct[i:i + 16]) + ',')
tl.append('};')
tl.append('struct DigitRun { u16 first, last; u8 value; };')
tl.append('static constexpr DigitRun kWideDigitRuns[] = {')
for i in range(0, len(druns), 6):
    tl.append('    ' + ' '.join('{0x%04x, 0x%04x, %d},' % tuple(r) for r in druns[i:i + 6]))
tl.append('};')
table_text = '\n'.join(tl) + '\n'

# ---- the test rows ----
out = ['// Generated by tests/winapi/ntdll/oracle/gen_ntdll_crt_oracle.py from',
       '// real-Windows ntdll.dll outputs (ntdll_crt_probe{32,64}.expected).',
       '// Row formats: ntdll_crt_probe.c.', '']


def lit(r):
    s = '\t'.join(r)
    return '"%s"' % s.replace('\\', '\\\\').replace('"', '\\"').replace('\t', '\\t')


for bits in (32, 64):
    out.append('static constexpr const char* kNtdllCrtRows%d[] = {' % bits)
    for r in rows[bits]:
        if r[0] in 'cakmxsjteTW':
            out.append('    %s,' % lit(r))
    out.append('};')
text = '\n'.join(out) + '\n'

if '--check' in sys.argv:
    if not target.exists() or target.read_text() != text:
        sys.exit('ntdll_crt_oracle.inc is stale: run gen_ntdll_crt_oracle.py')
    if not table_target.exists() or table_target.read_text() != table_text:
        sys.exit('ntdll_crt_ctype.inc is stale: run gen_ntdll_crt_oracle.py')
    sys.exit(0)
target.write_text(text)
table_target.write_text(table_text)
