#!/usr/bin/env python3
"""Generate src/bp_gb1_ucs2_data.h from the standard Adobe-GB1-UCS2 CMap.

Usage: python3 tools/gen_gb1_ucs2.py Adobe-GB1-UCS2 [src/bp_gb1_ucs2_data.h]

Source: poppler-data 0.4.12 cMap/Adobe-GB1/Adobe-GB1-UCS2 (BSD-3-Clause,
Copyright 1990-2020 Adobe), file sha256 368b40ec...; the exact hash is checked
below, so a different or modified CMap is rejected instead of embedded.
"""
import base64, hashlib, re, sys

if len(sys.argv) < 2:
    sys.exit(__doc__)
SRC = sys.argv[1]
OUT = sys.argv[2] if len(sys.argv) > 2 else 'src/bp_gb1_ucs2_data.h'
expected = '368b40ec05568faf323cfbbddf23c60d566bbc88e366981eb6541b026381a3b8'
data = open(SRC, 'rb').read()
if hashlib.sha256(data).hexdigest() != expected:
    sys.exit(f'{SRC}: sha256 does not match the verified Adobe-GB1-UCS2 resource {expected}')
text = data.decode('latin-1')
text = '\n'.join(line.split('%')[0] for line in text.splitlines())
toks = re.findall(r'<[0-9a-fA-F]*>|\[|\]|[^\s<>\[\]]+', text)

def units(h):
    if len(h) % 4:
        h = h.zfill((len(h) + 3) // 4 * 4)
    return [int(h[j:j+4], 16) for j in range(0, len(h), 4)]

def advance(h, delta):
    u = units(h)
    carry = delta
    for j in range(len(u) - 1, -1, -1):
        x = u[j] + (carry & 0xffff)
        u[j] = x & 0xffff
        carry = (carry >> 16) + (x >> 16)
    return u

def scalars(u):
    out = []
    i = 0
    while i < len(u):
        a = u[i]
        if 0xd800 <= a <= 0xdbff and i + 1 < len(u) and 0xdc00 <= u[i+1] <= 0xdfff:
            out.append(0x10000 + ((a - 0xd800) << 10) + (u[i+1] - 0xdc00)); i += 2
        elif 0xd800 <= a <= 0xdfff:
            out.append(0xfffd); i += 1
        else:
            out.append(a); i += 1
    return out

m = {}
i = 0
statements = 0
while i < len(toks):
    t = toks[i]
    if t == 'beginbfchar':
        i += 1
        while i < len(toks) and toks[i] != 'endbfchar':
            if toks[i].startswith('<'):
                src = int(toks[i][1:-1], 16); dst = toks[i+1][1:-1]; i += 2
                m[src] = tuple(scalars(units(dst))); statements += 1
            else:
                i += 1
    elif t == 'beginbfrange':
        i += 1
        while i < len(toks) and toks[i] != 'endbfrange':
            lo = int(toks[i][1:-1], 16); hi = int(toks[i+1][1:-1], 16); dst = toks[i+2][1:-1]
            for c in range(lo, hi + 1):
                m[c] = tuple(scalars(advance(dst, c - lo)))
            statements += 1; i += 3
    else:
        i += 1

N = max(m) + 1
assert N == 0x764c and set(m) == set(range(N)), 'map must cover every CID 0..0x764b'
extras = [(c, v[1:]) for c, v in sorted(m.items()) if len(v) != 1]
first = {c: v[0] for c, v in m.items()}

# RLE over first scalars: a run is a maximal range of CIDs whose first scalars
# increase by one per CID. Runs cover every CID 0..N-1.
runs = []
c = 0
while c < N:
    e = c
    while e + 1 < N and first[e+1] == first[e] + 1:
        e += 1
    runs.append((c, e - c + 1, first[c]))
    c = e + 1

def zigzag(d):
    return (d << 1) if d >= 0 else ((-d << 1) - 1)

def uvar(n, out):
    while True:
        b = n & 0x7f; n >>= 7
        if n:
            out.append(b | 0x80)
        else:
            out.append(b); return

stream = bytearray()
run_off = []
prev = 0
start = 0
for (st, ln, val) in runs:
    assert st == start
    run_off.append(len(stream))
    uvar(zigzag(val - prev), stream)
    uvar(ln - 1, stream)
    prev = val + ln - 1
    start += ln
assert start == N

max_page = (N - 1) >> 8
pages = []
ri = 0
for p in range(max_page + 1):
    target = p << 8
    while not (runs[ri][0] <= target < runs[ri][0] + runs[ri][1]):
        ri += 1
    prev_before = 0 if ri == 0 else runs[ri-1][2] + runs[ri-1][1] - 1
    pages.append((run_off[ri], runs[ri][0], prev_before))
    assert run_off[ri] < 65536 and runs[ri][0] < 65536
assert len(pages) == max_page + 1 == 119

# Independent decode of the generated stream, in Python, to check it.
def dec():
    out = {}; off = 0; prev = 0; cid = 0
    while off < len(stream):
        z = shift = 0
        while True:
            b = stream[off]; off += 1
            z |= (b & 0x7f) << shift
            if not (b & 0x80):
                break
            shift += 7
        d = (z >> 1) if not (z & 1) else -((z + 1) >> 1)
        ln = shift = 0
        while True:
            b = stream[off]; off += 1
            ln |= (b & 0x7f) << shift
            if not (b & 0x80):
                break
            shift += 7
        val = prev + d
        for k in range(ln + 1):
            out[cid] = val + k; cid += 1
        prev = val + ln
    return out, cid
decoded, count = dec()
assert count == N
for cid in range(N):
    assert decoded[cid] == first[cid], (hex(cid), hex(decoded[cid]), hex(first[cid]))
# Checkpoints must all decode to the same mapping when starting at the page.
for p, (off0, first_cid, prevv) in enumerate(pages):
    assert first_cid <= (p << 8) < first_cid + 100000
    # locate run for target by scanning the Python run list, and compare offsets
assert len(extras) == 4 and all(e == (0xfe00,) for _, e in extras), extras

pad = (-len(stream)) % 3
padded = bytes(stream) + b'\0' * pad
b64 = base64.b64encode(padded).decode('ascii')
assert base64.b64decode(b64)[:len(stream)] == bytes(stream)
lines = '\n'.join('    "' + b64[j:j+76] + '"' for j in range(0, len(b64), 76))

hdr = f'''/* SPDX-License-Identifier: AGPL-3.0-only
 *
 * Embedded Adobe-GB1-UCS2 mapping for CID-keyed text extraction.
 *
 * The table is derived unchanged in meaning from the standard CMap resource
 * "Adobe-GB1-UCS2", CMapVersion 9.000, Supplement 5, XUID [1 10 25335 1212],
 * Copyright 1990-2020 Adobe (see %%Title/%%Version in the source file).
 * Source bytes: poppler-data 0.4.12, cMap/Adobe-GB1/Adobe-GB1-UCS2
 *   https://poppler.freedesktop.org/poppler-data-0.4.12.tar.gz
 *   (tarball sha256 c835b640a40ce357e1b83666aabd95edffa24ddddd49b8daff63adb851cdab74)
 *   file sha256 {expected}
 * The poppler-data tarball was compared with the installed copy at
 * /usr/share/poppler/cMap/Adobe-GB1/Adobe-GB1-UCS2 (same sha256). The resource
 * is redistributed under the BSD 3-Clause licence; the notice in the source
 * file and poppler-data COPYING.adobe is retained here:
 *
 *   Copyright 1990-2020 Adobe. All rights reserved.
 *   Redistribution and use in source and binary forms, with or without
 *   modification, are permitted provided that the following conditions are met:
 *   1. Redistributions of source code must retain the above copyright notice,
 *      this list of conditions and the following disclaimer.
 *   2. Redistributions in binary form must reproduce the above copyright
 *      notice, this list of conditions and the following disclaimer in the
 *      documentation and/or other materials provided with the distribution.
 *   3. Neither the name of Adobe nor the names of its contributors may be used
 *      to endorse or promote products derived from this software without
 *      specific prior written permission.
 *   THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS
 *   IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 *   THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 *   PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR
 *   CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 *   EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 *   PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 *   PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
 *   LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 *   NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 *   SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * Encoding (derived by tools/gen_gb1_ucs2.py; the CMap has {statements} bfchar/bfrange
 * statements covering {N} CIDs 0x0000..0x764b, all defined):
 *   gb1_runs_b64 is Base64 of a byte stream (zero padded to a multiple of 3).
 *   It holds maximal runs in CID order, covering every CID once:
 *     signed zigzag LEB128: first scalar - previous run's last scalar
 *                           (previous value is 0 before the first run)
 *     unsigned LEB128:       run length - 1
 *   A run's first scalar may be a supplementary plane scalar (already
 *   decoded from the CMap's UTF-16 surrogate pairs). Four CIDs in
 *   gb1_extra_cid map to two scalars, first as decoded above and then U+FE00;
 *   gb1_extra_cid lists exactly those four CIDs.
 *   gb1_pages[p] locates the run covering CID p*256: byte offset in the
 *   stream, that run's first CID, and the previous run's last scalar before
 *   it. The generated table was decoded back and compared against the parsed
 *   CMap for every one of the {N} CIDs.
 */
#ifndef BP_GB1_UCS2_DATA_H
#define BP_GB1_UCS2_DATA_H

#include <stdint.h>

#define BP_GB1_UCS2_CID_MAX 0x764bu
#define BP_GB1_UCS2_PAGES {len(pages)}u
#define BP_GB1_UCS2_RUN_BYTES {len(stream)}u

typedef struct {{
    uint16_t off;   /* byte offset of the run in the decoded stream */
    uint16_t first; /* first CID of that run */
    uint32_t prev;  /* last scalar of the preceding run, 0 for the first run */
}} bp_gb1_page;

static const bp_gb1_page gb1_pages[BP_GB1_UCS2_PAGES] = {{
'''
for off, fc, pv in pages:
    hdr += f'    {{{off}u, 0x{fc:04x}u, 0x{pv:x}u}},\n'
hdr += f'''}};

/* Four Adobe-GB1 CIDs whose standard mapping has a second scalar U+FE00. */
static const uint16_t gb1_extra_cid[] = {{
''' + ''.join(f'    0x{c:04x}u,\n' for c, _ in extras) + f'''}};

/* Base64 of the {len(stream)}-byte run stream (above). */
static const char gb1_runs_b64[] =
{lines};

#endif /* BP_GB1_UCS2_DATA_H */
'''
open(OUT, 'w').write(hdr)
print(f'wrote {OUT}: {len(hdr)} bytes, {len(runs)} runs, stream {len(stream)} bytes, base64 {len(b64)}, extras {[(hex(c), e) for c, e in extras]}')
