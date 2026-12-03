# Generates src/app.ico (pure Python, no dependencies): dark rounded tile, blue "signal" mark.
import math, struct, zlib, sys

def render(size, ss=4):
    n = size * ss
    px = bytearray(size * size * 4)
    acc = [[0.0, 0.0, 0.0, 0.0] for _ in range(size * size)]
    r_tile = 0.22
    for y in range(n):
        v = (y + 0.5) / n
        for x in range(n):
            u = (x + 0.5) / n
            # rounded square tile
            dx = max(abs(u - 0.5) - (0.5 - r_tile), 0.0)
            dy = max(abs(v - 0.5) - (0.5 - r_tile), 0.0)
            if dx * dx + dy * dy > r_tile * r_tile:
                continue
            col = (0x12 + 10 * (1 - v), 0x15 + 12 * (1 - v), 0x1C + 16 * (1 - v))
            # mark: a dot and two arcs radiating to the right (a stream leaving a source)
            cx, cy = 0.30, 0.50
            d = math.hypot(u - cx, v - cy)
            ang = math.atan2(v - cy, u - cx)
            on = d < 0.085
            for rad in (0.22, 0.36, 0.50):
                if abs(d - rad) < 0.038 and abs(ang) < 0.80:
                    on = True
            if on:
                t = min(1.0, d / 0.5)
                col = (0x4F + (0x8A - 0x4F) * t, 0x8C + (0xC8 - 0x8C) * t, 0xFF)
            a = acc[(y // ss) * size + (x // ss)]
            a[0] += col[0]; a[1] += col[1]; a[2] += col[2]; a[3] += 1.0
    full = ss * ss
    for i, a in enumerate(acc):
        if a[3] > 0:
            px[i*4+0] = int(a[0] / a[3]); px[i*4+1] = int(a[1] / a[3]); px[i*4+2] = int(a[2] / a[3])
            px[i*4+3] = int(255 * a[3] / full)
    return bytes(px)

def png(size, rgba):
    raw = b''.join(b'\x00' + rgba[y*size*4:(y+1)*size*4] for y in range(size))
    def chunk(t, d):
        return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', size, size, 8, 6, 0, 0, 0))
            + chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))

sizes = [16, 24, 32, 48, 64, 256]
images = [png(s, render(s)) for s in sizes]
out = struct.pack('<HHH', 0, 1, len(sizes))
offset = 6 + 16 * len(sizes)
for s, img in zip(sizes, images):
    out += struct.pack('<BBBBHHII', s % 256, s % 256, 0, 0, 1, 32, len(img), offset)
    offset += len(img)
out += b''.join(images)
open(sys.argv[1], 'wb').write(out)
