"""frames2png.py FRAMES OUTPREFIX [index...]: fpvrx --frames file (16-byte FPV1 header + RGBA) -> PNG files"""
import struct, sys, zlib
def png(fn, w, h, rgba):
    raw = b''.join(b'\0' + rgba[y * w * 4:(y + 1) * w * 4] for y in range(h))
    def ch(t, d): c = struct.pack('>I', len(d)) + t + d; return c + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    open(fn, 'wb').write(b'\x89PNG\r\n\x1a\n' + ch(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)) + ch(b'IDAT', zlib.compress(raw, 6)) + ch(b'IEND', b''))
d = open(sys.argv[1], 'rb').read()
want = [int(x) for x in sys.argv[3:]]
o = i = 0
while o + 16 <= len(d):
    m, w, h, seq = struct.unpack_from('<4I', d, o)
    if m != 0x31565046: print('bad header at', o); break
    n = w * h * 4
    if not want or i in want:
        fn = '%s_%03d.png' % (sys.argv[2], i); png(fn, w, h, d[o + 16:o + 16 + n]); print(fn, w, h, seq)
    o += 16 + n; i += 1
