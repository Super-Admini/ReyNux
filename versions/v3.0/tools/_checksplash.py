import struct
d = open('D:/ReyNux3/art/splash.bmp', 'rb').read()
print('magic', d[:2], 'size', struct.unpack('<I', d[2:6])[0], 'filelen', len(d))
w, h = struct.unpack('<ii', d[18:26])
print('dims', w, h, 'bpp', struct.unpack('<H', d[28:30])[0], 'comp', struct.unpack('<I', d[30:34])[0])
off = struct.unpack('<I', d[10:14])[0]
stride = w * 4
def px(x, y):
    o = off + (h - 1 - y) * stride + x * 4
    return (d[o+2], d[o+1], d[o])
print('TL', px(2, 2), 'TR', px(w-3, 2), 'BL', px(2, h-3), 'BR', px(w-3, h-3))
print('C', px(w//2, h//2), 'text-top', px(w//2, 250), 'text-bot', px(w//2, 365))

# 预览：BMP -> PNG（无滤波，zlib 直接压），供人工目检
import zlib
def chunk(t, data):
    c = t + data
    return struct.pack('>I', len(data)) + c + struct.pack('>I', zlib.crc32(c) & 0xFFFFFFFF)
raw = b''
for y in range(h):
    row = bytearray()
    for x in range(w):
        o = off + (h - 1 - y) * stride + x * 4
        row += bytes((d[o+2], d[o+1], d[o]))   # 文件 BGRX → PNG RGB
    raw += b'\x00' + bytes(row)
png = (b'\x89PNG\r\n\x1a\n'
       + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0))
       + chunk(b'IDAT', zlib.compress(raw, 6))
       + chunk(b'IEND', b''))
open('D:/ReyNux3/build/ppt10/splash_preview.png', 'wb').write(png)
print('preview written')
