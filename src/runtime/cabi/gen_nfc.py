#!/usr/bin/env python3
"""生成 unicode_nfc_data.inc：NFC 规范化需要的 Unicode 数据。

数据来自 Python 的 unicodedata(版本写在输出文件头)。重新生成:
  python3 src/runtime/cabi/gen_nfc.py > src/runtime/cabi/unicode_nfc_data.inc
韩文音节（Hangul）由算法直接分解和合成，因此不需要逐个写入数据表。
"""
import sys
import unicodedata as ud

HANGUL = range(0xAC00, 0xD7A4)

def full_decomp(cp):
    d = ud.decomposition(chr(cp))
    if not d or d.startswith('<'):
        return [cp]
    out = []
    for part in d.split():
        out.extend(full_decomp(int(part, 16)))
    return out

ccc_ranges = []
for cp in range(0x110000):
    c = ud.combining(chr(cp))
    if c == 0:
        continue
    if ccc_ranges and ccc_ranges[-1][1] + 1 == cp and ccc_ranges[-1][2] == c:
        ccc_ranges[-1][1] = cp
    else:
        ccc_ranges.append([cp, cp, c])

decomps = []   # 每项记录原字符码点、分解结果在 pool 中的起始位置、分解后的码点数量。
pool = []
pairs = []     # 每项记录两个待合成的码点，以及合成后的单个字符码点。
for cp in range(0x110000):
    if cp in HANGUL or 0xD800 <= cp <= 0xDFFF:
        continue
    d = ud.decomposition(chr(cp))
    if not d or d.startswith('<'):
        continue
    full = full_decomp(cp)
    decomps.append((cp, len(pool), len(full)))
    pool.extend(full)
    parts = d.split()
    if len(parts) == 2 and ud.normalize('NFC', chr(cp)) == chr(cp):
        pairs.append((int(parts[0], 16), int(parts[1], 16), cp))
pairs.sort()

def emit(name, ctype, rows):
    print(f'static const {ctype} {name}[] = {{')
    line = ''
    for row in rows:
        item = '{' + ','.join(f'0x{v:X}' if isinstance(v, int) else str(v) for v in row) + '},'
        if len(line) + len(item) > 110:
            print(line)
            line = ''
        line += item
    if line:
        print(line)
    print('};')

print(f'// 由 gen_nfc.py 生成，Unicode {ud.unidata_version}。不要手工修改。')
print('struct NfcCcc { uint32_t first, last; uint8_t ccc; };')
print('struct NfcDecomp { uint32_t cp; uint32_t offset; uint32_t length; };')
print('struct NfcPair { uint32_t first, second, composite; };')
emit('kNfcCcc', 'NfcCcc', ccc_ranges)
emit('kNfcDecomp', 'NfcDecomp', decomps)
print('static const uint32_t kNfcPool[] = {')
line = ''
for v in pool:
    item = f'0x{v:X},'
    if len(line) + len(item) > 110:
        print(line)
        line = ''
    line += item
print(line)
print('};')
emit('kNfcPairs', 'NfcPair', pairs)
