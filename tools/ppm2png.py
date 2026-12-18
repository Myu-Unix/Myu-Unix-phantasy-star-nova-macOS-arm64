"""Convert binary PPM (P6) files to PNG without third-party modules: ppm2png.py in.ppm [out.png]"""
import sys, zlib, struct
def convert(src, dst):
    d = open(src, 'rb').read()
    parts = d.split(maxsplit=4)
    w, h, data = int(parts[1]), int(parts[2]), parts[4]
    raw = b''.join(b'\0' + data[y * w * 3:(y + 1) * w * 3] for y in range(h))
    chunk = lambda t, b: struct.pack('>I', len(b)) + t + b + struct.pack('>I', zlib.crc32(t + b) & 0xffffffff)
    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) + \
          chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b'')
    open(dst, 'wb').write(png)
if __name__ == '__main__':
    convert(sys.argv[1], sys.argv[2] if len(sys.argv) > 2 else sys.argv[1].rsplit('.', 1)[0] + '.png')
