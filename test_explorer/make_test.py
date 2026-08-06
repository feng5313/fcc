import struct, zlib, os, subprocess

os.makedirs('D:/work/fcc/test_explorer', exist_ok=True)

def make_png(path, w, h, r, g, b):
    def chunk(ctype, data):
        c = ctype + data
        return struct.pack('>I', len(data)) + c + struct.pack('>I', zlib.crc32(c) & 0xffffffff)
    sig = b'\x89PNG\r\n\x1a\n'
    ihdr = struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)
    raw = b''
    for y in range(h):
        raw += b'\x00' + bytes([r, g, b]) * w
    idat = zlib.compress(raw)
    with open(path, 'wb') as f:
        f.write(sig + chunk(b'IHDR', ihdr) + chunk(b'IDAT', idat) + chunk(b'IEND', b''))

def make_gif(path, w, h):
    header = b'GIF89a'
    lsd = struct.pack('<HH', w, h) + bytes([0xF7, 0, 0])
    gct = b''
    for i in range(256):
        gct += bytes([i, (i*3)%256, (i*7)%256])
    nse = bytes([0x21, 0xFF, 11]) + b'NETSCAPE2.0' + bytes([3, 1, 0, 0, 0])
    frames_data = b''
    for frame_idx in range(3):
        gce = bytes([0x21, 0xF9, 4, 0x00, 10, 0, 0])
        id_ = bytes([0x2C]) + struct.pack('<HHHH', 0, 0, w, h) + bytes([0x00])
        lzw_min = 8
        clear = 256
        eoi = 257
        pixel_val = frame_idx * 80
        codes = [clear] + [pixel_val] * (w * h) + [eoi]
        bit_width = 9
        buf = 0
        bits = 0
        out = bytearray()
        for code in codes:
            buf |= (code << bits)
            bits += bit_width
            while bits >= 8:
                out.append(buf & 0xFF)
                buf >>= 8
                bits -= 8
        if bits > 0:
            out.append(buf & 0xFF)
        img_data = bytes([lzw_min])
        idx = 0
        while idx < len(out):
            block = out[idx:idx+255]
            img_data += bytes([len(block)]) + block
            idx += 255
        img_data += bytes([0])
        frames_data += gce + id_ + img_data
    trailer = bytes([0x3B])
    with open(path, 'wb') as f:
        f.write(header + lsd + gct + nse + frames_data + trailer)

make_gif('D:/work/fcc/test_explorer/test.gif', 100, 100)
make_png('D:/work/fcc/test_explorer/a_red.png', 200, 200, 255, 0, 0)
make_png('D:/work/fcc/test_explorer/b_green.png', 200, 200, 0, 255, 0)
make_png('D:/work/fcc/test_explorer/c_blue.png', 200, 200, 0, 0, 255)

# Try ffmpeg to create webp
result = subprocess.run(['where', 'ffmpeg'], capture_output=True, text=True)
print('ffmpeg:', result.stdout.strip(), result.returncode)

# If no ffmpeg, create webp from PNG using a hex dump approach
# Actually let's just copy a webp we create via Python struct
# A minimal WebP is complex. Let's use magick if available
result = subprocess.run(['where', 'magick'], capture_output=True, text=True)
print('magick:', result.stdout.strip(), result.returncode)

for f in sorted(os.listdir('D:/work/fcc/test_explorer')):
    fp = os.path.join('D:/work/fcc/test_explorer', f)
    print(f'{f}: {os.path.getsize(fp)} bytes')
