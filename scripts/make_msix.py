#!/usr/bin/env python3
"""Package the fcc installer EXE as a Microsoft official MSIX (makeappx.exe).

Design (per owner directive): the MSIX is ONLY a distribution wrapper for the
self-contained installer EXE - the actual install UI and whole install flow
stays inside the installer (fcc-setup EXE wizard). Package layout:

    fcc-setup.exe            <- the fcc-setup-<M.m.b>-x64.exe itself (verbatim
                                copy, nested Authenticode stays intact: AppxSip
                                fails on e+z joined binaries with a broken
                                inner signature - signtool 0x800700C1)
    AppxManifest.xml         <- Application Executable=fcc-setup.exe,
                                uap10:RuntimeBehavior="win32App" (real Win32:
                                no virtualization, no PLM lifetime control)
    assets StoreLogo/Square44x44Logo/Square150x150Logo logos generated from
    res/fcc.ico (stdlib PNG decode + box-filter downscale)

The MSIX itself must be signed (build.bat does that right after this script)
and its Identity Publisher must equal the signing cert subject.

Pure stdlib, no third-party deps. Usage:
  python make_msix.py --out . --publisher "CN=fcc"
"""
import argparse
import glob
import os
import re
import shutil
import struct
import subprocess
import sys
import zlib
from xml.sax.saxutils import escape as xml_escape

# (file name, pixel size) of the assets referenced by AppxManifest.xml.
ASSETS = [
    ('StoreLogo.png', 50),          # Properties/Logo (50x50)
    ('Square44x44Logo.png', 44),    # VisualElements (44x44)
    ('Square150x150Logo.png', 150), # VisualElements (150x150)
]

MANIFEST_MIN_VERSION = '10.0.19041.0'  # 2004: uap10 RuntimeBehavior=win32App
MANIFEST_MAX_TESTED = '10.0.26100.0'

# Executable keeps a FIXED name inside the package so AppxManifest.xml does
# not depend on the version; Application Id must match what install uses to
# activate the wizard (shell:AppsFolder\<PFN>!<AppId>).
PKG_SETUP_NAME = 'fcc-setup.exe'
APP_ID = 'fcc'

APPX_MANIFEST_TEMPLATE = '''<?xml version="1.0" encoding="utf-8"?>
<Package
  xmlns="http://schemas.microsoft.com/appx/manifest/foundation/windows10"
  xmlns:uap="http://schemas.microsoft.com/appx/manifest/uap/windows10"
  xmlns:uap10="http://schemas.microsoft.com/appx/manifest/uap/windows10/10"
  xmlns:rescap="http://schemas.microsoft.com/appx/manifest/foundation/windows10/restrictedcapabilities">
  <Identity Name="{name}" Publisher="{publisher}" Version="{version}" ProcessorArchitecture="x64"/>
  <Properties>
    <DisplayName>{display}</DisplayName>
    <PublisherDisplayName>{display}</PublisherDisplayName>
    <Logo>assets\\StoreLogo.png</Logo>
  </Properties>
  <Dependencies>
    <TargetDeviceFamily Name="Windows.Desktop" MinVersion="{minver}" MaxVersionTested="{maxver}"/>
  </Dependencies>
  <Applications>
    <!-- uap10:RuntimeBehavior=win32App 时 schema 禁止声明 EntryPoint(实测
         makeappx 0x80080204) - 省略即默认全信任 Win32 入口 -->
    <Application Id="{app_id}" Executable="{exe}"
      uap10:RuntimeBehavior="win32App" uap10:TrustLevel="mediumIL">
      <uap:VisualElements DisplayName="{display}" Description="{display}" BackgroundColor="#1e1e28"
        Square150x150Logo="assets\\Square150x150Logo.png"
        Square44x44Logo="assets\\Square44x44Logo.png"/>
    </Application>
  </Applications>
  <Capabilities>
    <rescap:Capability Name="runFullTrust"/>
  </Capabilities>
</Package>
'''


# ---------------------------------------------------------------- PNG codec
def png_decode(data):
    """Decode a PNG file to (width, height, RGBA bytearray). Stdlib only."""
    if data[:8] != b'\x89PNG\r\n\x1a\n':
        raise ValueError('not a PNG file')
    pos, width, height, bitdepth, colortype = 8, 0, 0, 0, 0
    idat, palette, trns = b'', b'', b''
    while pos < len(data):
        (length,) = struct.unpack('>I', data[pos:pos + 4])
        ctype = data[pos + 4:pos + 8]
        chunk = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if ctype == b'IHDR':
            width, height, bitdepth, colortype = struct.unpack('>IIBB', chunk[:10])
        elif ctype == b'PLTE':
            palette = chunk
        elif ctype == b'tRNS':
            trns = chunk
        elif ctype == b'IDAT':
            idat += chunk
        elif ctype == b'IEND':
            break
    if colortype == 3:  # palette: tRNS gives per-entry alpha
        raw_ch = 1
    elif colortype in (0, 2, 4, 6):
        raw_ch = {0: 1, 2: 3, 4: 2, 6: 4}[colortype]
    else:
        raise ValueError(f'unsupported color type {colortype}')
    if bitdepth not in (1, 2, 4, 8, 16) or (colortype in (2, 4, 6) and bitdepth not in (8, 16)):
        raise ValueError(f'unsupported bit depth {bitdepth} for color type {colortype}')
    raw = zlib.decompress(idat)
    stride = (width * raw_ch * bitdepth + 7) // 8
    if len(raw) < (stride + 1) * height:
        raise ValueError('truncated PNG data')
    bpp = max(1, raw_ch * bitdepth // 8)  # filter unit
    out = bytearray(width * height * 4)
    prev = bytearray(stride)
    for y in range(height):
        ftype = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        if ftype == 1:  # Sub
            for i in range(bpp, stride):
                line[i] = (line[i] + line[i - bpp]) & 0xFF
        elif ftype == 2:  # Up
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 0xFF
        elif ftype == 3:  # Average
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + ((a + prev[i]) >> 1)) & 0xFF
        elif ftype == 4:  # Paeth
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                line[i] = (line[i] + pr) & 0xFF
        _row_to_rgba(line, out, y, width, bitdepth, colortype, raw_ch,
                     palette, trns)
        prev = line
    return width, height, out


def _row_to_rgba(line, out, y, width, bitdepth, colortype, raw_ch,
                 palette, trns):
    """Convert one unfiltered scanline to RGBA pixels in `out`."""
    base = y * width * 4
    if colortype == 3:  # palette
        for x in range(width):
            v = _sample(line, x, 0, bitdepth, 1)
            o = base + x * 4
            if v * 3 + 2 < len(palette):
                out[o] = palette[v * 3]
                out[o + 1] = palette[v * 3 + 1]
                out[o + 2] = palette[v * 3 + 2]
                out[o + 3] = trns[v] if v < len(trns) else 255
        return
    for x in range(width):
        vals = [_sample(line, x, c, bitdepth, raw_ch) for c in range(raw_ch)]
        if bitdepth == 16:
            vals = [v >> 8 for v in vals]
        if colortype == 0:
            r = g = b = vals[0]
            a = 255
        elif colortype == 2:
            r, g, b, a = vals[0], vals[1], vals[2], 255
        elif colortype == 4:
            r = g = b = vals[0]
            a = vals[1]
        else:  # 6
            r, g, b, a = vals
        o = base + x * 4
        out[o], out[o + 1], out[o + 2], out[o + 3] = r, g, b, a


def _sample(line, x, ch, bitdepth, raw_ch):
    """Sample channel `ch` of pixel `x` from an unfiltered scanline."""
    if bitdepth == 8:
        return line[x * raw_ch + ch]
    if bitdepth == 16:
        o = (x * raw_ch + ch) * 2
        return (line[o] << 8) | line[o + 1]
    # sub-byte depths (palette / gray): single-channel samples
    bit_off = x * bitdepth
    byte = line[bit_off >> 3]
    shift = 8 - bitdepth - (bit_off & 7)
    return (byte >> shift) & ((1 << bitdepth) - 1)


def png_encode(width, height, rgba):
    """Encode RGBA pixels as a PNG (filter 0, zlib level 9)."""
    raw = bytearray()
    stride = width * 4
    for y in range(height):
        raw.append(0)
        raw += rgba[y * stride:(y + 1) * stride]
    comp = zlib.compress(bytes(raw), 9)

    def chunk(ctype, payload):
        return (struct.pack('>I', len(payload)) + ctype + payload +
                struct.pack('>I', zlib.crc32(ctype + payload) & 0xFFFFFFFF))

    ihdr = struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0)
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', ihdr) +
            chunk(b'IDAT', comp) + chunk(b'IEND', b''))


# ------------------------------------------------------------------- icons
def ico_extract_largest(icon_path):
    """Return (width, height, RGBA) of the largest image inside an ICO file.
    Supports PNG-compressed and 32-bpp BMP entries."""
    data = open(icon_path, 'rb').read()
    res, typ, count = struct.unpack('<HHH', data[:6])
    if typ != 1:
        raise ValueError('not an ICO file')
    best = None
    off = 6
    for _ in range(count):
        w, h, colors, _r, planes, bpp, size, offset = struct.unpack(
            '<BBBBHHII', data[off:off + 16])
        off += 16
        w = 256 if w == 0 else w
        h = 256 if h == 0 else h
        area = w * h
        if best is None or area > best[0]:
            best = (area, w, h, bpp, size, offset)
    _, w, h, bpp, size, offset = best
    blob = data[offset:offset + size]
    if blob[:8] == b'\x89PNG\r\n\x1a\n':
        return png_decode(blob)
    if bpp == 32:  # BITMAPINFOHEADER + bottom-up BGRA + AND mask
        (hdr_size, bw, bh2, _planes, _bc, _compr, _imgsz,
         _xppm, _yppm, _clrused, _clrimp) = struct.unpack('<IiiHHIIiiII', blob[:40])
        bh = bh2 // 2
        if hdr_size < 40 or bw != w or bh != h:
            raise ValueError('unexpected BMP header in ICO')
        px = bytearray(w * h * 4)
        src = 40
        for y in range(h):
            for x in range(w):
                o = ((h - 1 - y) * w + x) * 4
                b, g, r, a = blob[src + 0], blob[src + 1], blob[src + 2], blob[src + 3]
                px[o:o + 4] = bytes((r, g, b, a))
                src += 4
        return w, h, px
    raise ValueError(f'unsupported ICO entry: {w}x{h} bpp={bpp}')


def downscale(w, h, px, dw, dh):
    """Box-filter downscale (premultiplied alpha). Exact when w%dw==0."""
    if (w, h) == (dw, dh):
        return px
    out = bytearray(dw * dh * 4)
    for dy in range(dh):
        y0 = dy * h // dh
        y1 = max((dy + 1) * h // dh, y0 + 1)
        for dx in range(dw):
            x0 = dx * w // dw
            x1 = max((dx + 1) * w // dw, x0 + 1)
            ar = ag = ab = aa = n = 0
            for y in range(y0, y1):
                o = (y * w + x0) * 4
                for _x in range(x0, x1):
                    a = px[o + 3]
                    ar += px[o] * a
                    ag += px[o + 1] * a
                    ab += px[o + 2] * a
                    aa += a
                    n += 1
                    o += 4
            d = dx * 4 + dy * dw * 4
            if aa:
                out[d] = round(ar / aa)
                out[d + 1] = round(ag / aa)
                out[d + 2] = round(ab / aa)
                out[d + 3] = round(aa / n)
    return out


# ------------------------------------------------------------------ packer
def find_setup(out_dir):
    """Locate the newest fcc-setup-<M.m.b>-x64.exe and derive the versions."""
    exes = []
    for e in glob.glob(os.path.join(out_dir, 'fcc-setup-*-x64.exe')):
        m = re.search(r'fcc-setup-(\d+)\.(\d+)\.(\d+)-x64\.exe$', os.path.basename(e))
        if m:
            exes.append((tuple(int(g) for g in m.groups()), e))
    if not exes:
        raise SystemExit('ERROR: no fcc-setup-<M.m.b>-x64.exe found in ' + out_dir +
                         ' - the installer EXE must be built first')
    (M, m, b), exe = max(exes)
    return exe, f'{M}.{m}.{b}', f'{M}.{m}.{b}.0'


def find_makeappx():
    roots = [os.environ.get('ProgramFiles(x86)', r'C:\Program Files (x86)'),
             os.environ.get('ProgramFiles', r'C:\Program Files')]
    cands = []
    for root in roots:
        for p in glob.glob(os.path.join(root, 'Windows Kits', '10', 'bin', '*', 'x64', 'makeappx.exe')):
            m = re.search(r'bin\\(\d+\.\d+\.\d+\.\d+)\\', p)
            key = tuple(int(x) for x in m.group(1).split('.')) if m else (0,)
            cands.append((key, p))
    if not cands:
        which = shutil.which('makeappx')
        if which:
            cands.append(((0,), which))
    if not cands:
        raise SystemExit('ERROR: makeappx.exe not found - install the Windows 10 SDK'
                         ' (signing tools component)')
    return max(cands)[1]


def main():
    ap = argparse.ArgumentParser(description='Wrap the fcc installer EXE in an official MSIX')
    ap.add_argument('--out', required=True, help='build dir: holds the setup EXE, gets the .msix')
    ap.add_argument('--publisher', required=True,
                    help='Identity Publisher - must equal the signing cert subject')
    ap.add_argument('--icon', default=os.path.join(os.path.dirname(__file__), '..', 'res', 'fcc.ico'),
                    help='icon source for the logo assets (default: res/fcc.ico)')
    ap.add_argument('--name', default='fcc', help='package identity name')
    ap.add_argument('--display', default='fcc', help='display name')
    args = ap.parse_args()

    out_dir = os.path.abspath(args.out)
    setup_exe, ver3, ver4 = find_setup(out_dir)
    pkg_dir = os.path.join(out_dir, 'msix_staging')
    # 包内 = 完整 setup EXE 原样副本: 其 Authenticode(覆盖 stub+追加 payload)
    # 完好有效。激活 = stub 启动: 剥离 AppX 注入参数后解压 e+z 到 TEMP 启动
    # 安装向导并等待。win32App 语义无 PLM 限时/无虚拟化, stub 中转安全。
    # (不能放 e+z 拼接的 FanSeeSee.exe: AppxSip 签包时解析内嵌 Authenticode, 拼接
    # 损坏嵌套签名结构 -> signtool 0x800700C1, 实测二分确认)
    if os.path.isdir(pkg_dir):
        shutil.rmtree(pkg_dir)
    os.makedirs(pkg_dir)
    print(f'=== MSIX: {os.path.basename(setup_exe)} -> {pkg_dir}\\{PKG_SETUP_NAME}'
          f' ({os.path.getsize(setup_exe)} bytes)')
    shutil.copyfile(setup_exe, os.path.join(pkg_dir, PKG_SETUP_NAME))

    # logo assets from the app icon
    icon = os.path.abspath(args.icon)
    iw, ih, ipx = ico_extract_largest(icon)
    print(f'=== MSIX: logos from {icon} ({iw}x{ih})')
    assets = os.path.join(pkg_dir, 'assets')
    os.makedirs(assets, exist_ok=True)
    for fname, size in ASSETS:
        scaled = downscale(iw, ih, ipx, size, size)
        with open(os.path.join(assets, fname), 'wb') as f:
            f.write(png_encode(size, size, scaled))

    manifest = APPX_MANIFEST_TEMPLATE.format(
        name=xml_escape(args.name), display=xml_escape(args.display),
        app_id=APP_ID, exe=PKG_SETUP_NAME,
        publisher=xml_escape(args.publisher), version=ver4,
        minver=MANIFEST_MIN_VERSION, maxver=MANIFEST_MAX_TESTED)
    with open(os.path.join(pkg_dir, 'AppxManifest.xml'), 'w', encoding='utf-8') as f:
        f.write(manifest)

    msix = os.path.join(out_dir, f'fcc-{ver3}-x64.msix')
    if os.path.isfile(msix):
        os.remove(msix)
    makeappx = find_makeappx()
    print(f'=== MSIX: {os.path.basename(makeappx)} pack -> {os.path.basename(msix)}')
    proc = subprocess.run([makeappx, 'pack', '/o', '/p', msix, '/d', pkg_dir],
                          capture_output=True, text=True, encoding='utf-8', errors='replace')
    if proc.returncode != 0:
        sys.stdout.write(proc.stdout or '')
        sys.stderr.write(proc.stderr or '')
        raise SystemExit(f'ERROR: makeappx pack failed (rc={proc.returncode})')
    shutil.rmtree(pkg_dir)  # keep the build dir clean; rebuilt per-pack
    size_mb = os.path.getsize(msix) / (1024 * 1024)
    print(f'OK: {msix} ({size_mb:.1f} MB, version {ver4})')


if __name__ == '__main__':
    main()
