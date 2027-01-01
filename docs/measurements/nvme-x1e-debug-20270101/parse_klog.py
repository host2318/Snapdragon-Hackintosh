#!/usr/bin/env python3
"""Parse the x1e-nvme klog ring (X1ELOG01) from a raw 1MiB dump.
Usage: python3 parse_klog.py <dump.bin> [out.txt]
Header (64B): magic[8] seq u32 pos u32 cap u32 wrapped u32
pos is CUMULATIVE bytes ever written -> ring offset = pos % cap.
Body is plain appended text (vprintf), ring-wrapped.
"""
import struct, re, sys

def main():
    d = open(sys.argv[1], 'rb').read()
    magic = d[0:8]
    if magic != b'X1ELOG01':
        print('BAD MAGIC:', magic); sys.exit(1)
    seq, pos, cap, wrapped = struct.unpack_from('<IIII', d, 8)
    print(f'seq={seq} pos={pos} cap={cap} wrapped={wrapped} dumpsize={len(d)}')
    body = d[64:64 + cap]
    off = pos % cap if cap else 0
    ring = body[off:] + body[:off]
    txt = ring.decode('latin1')
    # printable runs; drop obvious binary noise
    lines = re.findall(r'[\x20-\x7e]{6,}', txt)
    out = sys.argv[2] if len(sys.argv) > 2 else None
    if out:
        with open(out, 'w') as f:
            f.write('\n'.join(lines) + '\n')
    # summary: first + last lines, and key event lines
    print(f'total lines {len(lines)}')
    print('--- first 5 ---')
    for l in lines[:5]: print(l)
    print('--- last 60 ---')
    for l in lines[-60:]: print(l)
    keys = ('auth-blob','extract_root','import_iboot','nx_mount','arv','BLOCKED','v9 ','stage-1','whitelist','flush#','io#','chunk st')
    hits = [l for l in lines if any(k in l for k in keys)]
    print(f'--- key hits {len(hits)} (first 40) ---')
    for l in hits[:40]: print(l)

if __name__ == '__main__':
    main()
