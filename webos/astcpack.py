"""Build the ASTC texture pack for the webOS build (optional, but recommended).

The TV's Mali has no S3TC, so without the pack the GL layer expands every DXT texture to RGBA8 (4-8x the memory
and bus traffic). This tool re-encodes every DXT mip of every VTF in the game content to ASTC 4x4 (8 bits per
pixel, the same rate as DXT5) and writes one pack file. The GL layer looks a mip up by the checksum of its
DXT bytes (see WebOS_ASTC in togles/linuxwin/cglmtex.cpp), so no file names are involved.

usage: astcpack.py survey GAME_ROOT
       astcpack.py build GAME_ROOT OUT_PACK [--astcenc PATH] [--quality -thorough] [--workers 5] [--limit N]

GAME_ROOT is the folder that holds hl2/, portal/ and platform/. Install the result as
<game data>/astc/textures.wastc. Needs Python 3 with numpy and Pillow, and ARM's astcenc
(https://github.com/ARM-software/astc-encoder; default: the first astcenc-avx2 / astcenc-sse4.1 / astcenc on PATH).

Pack layout (little endian): "WASTC1\0\0", u32 count, u32 reserved, then count entries sorted by key
  { u32 crc32, u32 adler32, u16 width, u16 height, u8 dxt (1/3/5), u8 pad[3], u64 offset, u32 size, u32 pad }
followed by the ASTC block data (raw 16-byte blocks, row major, no per-image header).
"""
import io
import multiprocessing
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zipfile
import zlib

ATLAS = 4096

DXT_FORMATS = {13: 1, 14: 3, 15: 5, 20: 1, 21: 5}   # VTF image format -> DXTn (20/21: one-bit-alpha flavours)
BLOCK_BYTES = {1: 8, 3: 16, 5: 16}
# bytes per pixel of the uncompressed VTF formats (to step over them), by image format id
RAW_BPP = {0: 4, 1: 4, 2: 3, 3: 3, 4: 2, 5: 1, 6: 2, 7: 1, 8: 1, 9: 3, 10: 3, 11: 4, 12: 4, 16: 4, 17: 2, 18: 2, 19: 2,
           22: 2, 23: 4, 24: 8, 25: 8, 26: 4, 27: 4, 28: 4, 29: 12, 30: 16}


def read_tree(path):
    f = open(path, 'rb')
    sig, ver, tree_size = struct.unpack('<III', f.read(12))
    assert sig == 0x55AA1234, hex(sig)
    if ver == 2:
        f.read(16)
    hdr = f.tell()
    entries = {}

    def cstr():
        b = bytearray()
        while True:
            c = f.read(1)
            if c == b'\0' or not c:
                return b.decode('latin-1')
            b += c

    while True:
        ext = cstr()
        if not ext:
            break
        while True:
            d = cstr()
            if not d:
                break
            while True:
                n = cstr()
                if not n:
                    break
                crc, preload, arch, off, length, term = struct.unpack('<IHHIIH', f.read(18))
                pre = f.read(preload)
                full = ('' if d == ' ' else d + '/') + n + '.' + ext
                entries[full.lower()] = (arch, off, length, pre, hdr + tree_size)
    return entries


def pad4(n):
    return (n + 3) & ~3


def mip_bytes(fmt, w, h):
    if fmt in DXT_FORMATS:
        return max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * BLOCK_BYTES[DXT_FORMATS[fmt]]
    return w * h * RAW_BPP[fmt]


def vtf_blobs(data):
    """Yield (dxt, width, height, bytes) for every DXT mip/frame/face."""
    if data[:4] != b'VTF\0' or len(data) < 64:
        return
    vmaj, vmin, hdr_size = struct.unpack_from('<III', data, 4)
    width, height, flags, frames, first_frame = struct.unpack_from('<HHIHH', data, 16)
    fmt, mips, low_fmt, low_w, low_h = struct.unpack_from('<iBiBB', data, 52)
    depth = 1
    if vmin >= 2:
        depth = struct.unpack_from('<H', data, 63)[0] or 1
    if fmt not in DXT_FORMATS or depth != 1:
        return
    faces = 1
    if flags & 0x4000:
        faces = 7 if (vmin < 5 and first_frame != 0xFFFF) else 6
    offset = None
    if vmin >= 3:
        nres = struct.unpack_from('<I', data, 68)[0]
        for i in range(nres):
            tag, rflags, roff = struct.unpack_from('<3sBI', data, 80 + i * 8)
            if tag == b'\x30\0\0':
                offset = roff
    if offset is None:
        offset = hdr_size
        if low_fmt != -1 and low_w and low_h:
            offset += mip_bytes(low_fmt, low_w, low_h)
    dxt = DXT_FORMATS[fmt]
    for mip in range(mips - 1, -1, -1):       # stored smallest first
        w = max(1, width >> mip)
        h = max(1, height >> mip)
        size = mip_bytes(fmt, w, h)
        for _ in range(frames * faces):
            if offset + size > len(data):
                return
            if w <= ATLAS and h <= ATLAS:
                yield dxt, w, h, data[offset:offset + size]
            offset += size


def sources(game_root):
    """Yield (label, bytes) for every VTF in the VPKs, loose folders and map pak lumps."""
    for sub in ('hl2', 'portal', 'platform'):
        d = os.path.join(game_root, sub)
        if not os.path.isdir(d):
            continue
        for fn in sorted(os.listdir(d)):
            if fn.endswith('_dir.vpk'):
                path = os.path.join(d, fn)
                entries = read_tree(path)
                names = sorted((e[0], e[1], k) for k, e in entries.items() if k.endswith('.vtf'))
                handles = {}
                for arch, off, name in names:
                    a, o, length, pre, data_start = entries[name]
                    if length == 0:
                        yield fn + ':' + name, pre
                        continue
                    ap = path if a == 0x7FFF else path.replace('_dir.vpk', '_%03d.vpk' % a)
                    f = handles.get(ap)
                    if f is None:
                        f = handles[ap] = open(ap, 'rb')
                    f.seek((data_start + o) if a == 0x7FFF else o)
                    yield fn + ':' + name, pre + f.read(length)
                for f in handles.values():
                    f.close()
        for base, _, files in os.walk(d):
            for fn in files:
                p = os.path.join(base, fn)
                if fn.lower().endswith('.vtf'):
                    yield p, open(p, 'rb').read()
                elif fn.lower().endswith('.bsp'):
                    with open(p, 'rb') as f:
                        head = f.read(8 + 64 * 16)
                        if head[:4] != b'VBSP':
                            continue
                        off, length = struct.unpack_from('<ii', head, 8 + 40 * 16)
                        f.seek(off)
                        blob = f.read(length)
                    try:
                        z = zipfile.ZipFile(io.BytesIO(blob))
                    except zipfile.BadZipFile:
                        continue
                    for n in z.namelist():
                        if n.lower().endswith('.vtf'):
                            yield fn + ':' + n, z.read(n)


def collect(game_root, limit=0):
    blobs = {}
    stats = {'vtf': 0, 'dxt_vtf': 0, 'blobs': 0, 'texels': 0}
    for label, data in sources(game_root):
        stats['vtf'] += 1
        got = False
        for dxt, w, h, b in vtf_blobs(data):
            got = True
            stats['blobs'] += 1
            key = (zlib.crc32(b) & 0xFFFFFFFF, zlib.adler32(b) & 0xFFFFFFFF, w, h, dxt)
            if key not in blobs:
                blobs[key] = b
                stats['texels'] += w * h
        stats['dxt_vtf'] += got
        if limit and len(blobs) >= limit:
            break
    return blobs, stats


def dds_header(dxt, w, h, size):
    fourcc = {1: b'DXT1', 3: b'DXT3', 5: b'DXT5'}[dxt]
    pf = struct.pack('<II4sIIIII', 32, 0x4, fourcc, 0, 0, 0, 0, 0)
    return b'DDS ' + struct.pack('<IIIIIII', 124, 0x81007, h, w, size, 0, 1) + b'\0' * 44 + pf + struct.pack('<IIIII', 0x1000, 0, 0, 0, 0)


def encode_atlas(job):
    """Worker: decode the DXT blobs of one atlas, encode it with astcenc, return [(key, astc bytes)]."""
    index, width, height, items, quality, selftest, ASTCENC, TMP = job
    import numpy as np
    from PIL import Image
    atlas = np.zeros((height, width, 4), dtype=np.uint8)
    for key, x, y, blob in items:
        crc, adler, w, h, dxt = key
        pw, ph = pad4(w), pad4(h)
        img = Image.open(io.BytesIO(dds_header(dxt, pw, ph, len(blob)) + blob))
        img.load()
        a = np.asarray(img.convert('RGBA')).copy()
        if dxt == 1:
            a[:, :, 3] = 255          # D3DFMT_DXT1 is an opaque format in this engine
        if (pw, ph) != (w, h):        # small mips: only w x h texels are real, repeat the edge into the padding
            a = np.pad(a[:h, :w], ((0, ph - h), (0, pw - w), (0, 0)), mode='edge')
        atlas[y:y + ph, x:x + pw] = a
    src = os.path.join(TMP, 'atlas%05d.tga' % index)
    dst = os.path.join(TMP, 'atlas%05d.astc' % index)
    Image.fromarray(atlas, 'RGBA').save(src)
    subprocess.run([ASTCENC, '-cl', src, dst, '4x4', quality, '-silent', '-j', '3'], check=True, stdout=subprocess.DEVNULL)
    raw = open(dst, 'rb').read()
    assert raw[:4] == b'\x13\xAB\xA1\x5C' and raw[4:7] == b'\x04\x04\x01', 'not an ASTC 4x4 file'
    bw, bh = width // 4, height // 4
    blocks = np.frombuffer(raw, dtype=np.uint8, offset=16).reshape(bh, bw, 16)
    psnr = None
    if selftest:
        back = os.path.join(TMP, 'atlas%05d_back.tga' % index)
        subprocess.run([ASTCENC, '-dl', dst, back, '-silent'], check=True, stdout=subprocess.DEVNULL)
        b = np.asarray(Image.open(back).convert('RGBA')).astype(np.float64)
        mask = np.zeros((height, width), dtype=bool)
        for key, x, y, blob in items:
            mask[y:y + pad4(key[3]), x:x + pad4(key[2])] = True
        err = ((b - atlas.astype(np.float64)) ** 2)[mask].mean()
        psnr = 99.0 if err == 0 else 10 * np.log10(255.0 * 255.0 / err)
        os.remove(back)
    out = []
    for key, x, y, blob in items:
        w, h = pad4(key[2]), pad4(key[3])
        out.append((key, blocks[y // 4:(y + h) // 4, x // 4:(x + w) // 4].tobytes()))
    os.remove(src)
    os.remove(dst)
    return index, out, psnr


def plan_atlases(blobs):
    """Shelf-pack the blobs into atlases. Returns [(width, height, [(key, x, y, blob)])]."""
    keys = sorted(blobs, key=lambda k: (-pad4(k[3]), -pad4(k[2]), k))
    atlases = []
    cur, x, y, shelf_h = [], 0, 0, 0
    for k in keys:
        w, h = pad4(k[2]), pad4(k[3])
        if x + w > ATLAS:
            x, y, shelf_h = 0, y + shelf_h, 0
        if y + h > ATLAS:
            atlases.append(cur)
            cur, x, y, shelf_h = [], 0, 0, 0
        cur.append((k, x, y, blobs[k]))
        x += w
        shelf_h = max(shelf_h, h)
    if cur:
        atlases.append(cur)
    out = []
    for items in atlases:
        aw = max(i[1] + pad4(i[0][2]) for i in items)
        ah = max(i[2] + pad4(i[0][3]) for i in items)
        out.append((aw, ah, items))
    return out


def main():
    if len(sys.argv) < 3 or sys.argv[1] not in ('survey', 'build') or (sys.argv[1] == 'build' and len(sys.argv) < 4):
        sys.exit(__doc__)
    cmd, game_root = sys.argv[1], sys.argv[2]
    args = sys.argv[3:]

    def opt(name, default):
        return args[args.index(name) + 1] if name in args else default

    t0 = time.time()
    blobs, stats = collect(game_root, int(opt('--limit', '0')))
    print('%d VTF files, %d with DXT data, %d DXT mips, %d unique, %.0f Mtexels unique (%.1f s)' % (
        stats['vtf'], stats['dxt_vtf'], stats['blobs'], len(blobs), stats['texels'] / 1e6, time.time() - t0))
    by = {}
    for k in blobs:
        by[k[4]] = by.get(k[4], 0) + k[2] * k[3]
    print('   by format:', ', '.join('DXT%d %.0f Mtexels' % (d, t / 1e6) for d, t in sorted(by.items())),
          '-> pack about %.0f MB' % (stats['texels'] / 1e6))
    if cmd != 'build':
        return
    out_path = args[0]
    quality = opt('--quality', '-thorough')
    astcenc = opt('--astcenc', None) or next(
        (p for p in map(shutil.which, ('astcenc-avx2', 'astcenc-sse4.1', 'astcenc')) if p), None)
    if not astcenc:
        sys.exit('astcenc not found: put it on PATH or pass --astcenc PATH')
    tmp = tempfile.mkdtemp(prefix='astcpack-')
    plans = plan_atlases(blobs)
    print('%d atlases, quality %s' % (len(plans), quality))
    jobs = [(i, w, h, items, quality, i % 16 == 0, astcenc, tmp) for i, (w, h, items) in enumerate(plans)]
    entries = []
    tmp_data = out_path + '.data'
    done = 0
    worst = 99.0
    with open(tmp_data, 'wb') as fd, multiprocessing.Pool(int(opt('--workers', '5'))) as pool:
        for index, out, psnr in pool.imap_unordered(encode_atlas, jobs):
            for key, data in out:
                assert len(data) == (pad4(key[2]) // 4) * (pad4(key[3]) // 4) * 16
                entries.append((key, fd.tell(), len(data)))
                fd.write(data)
            done += 1
            if psnr is not None:
                worst = min(worst, psnr)
            if done % 5 == 0 or done == len(jobs):
                print('   %d/%d atlases, %.0f s, worst self-test PSNR so far %.1f dB' % (done, len(jobs), time.time() - t0, worst), flush=True)
    entries.sort()
    head = 16 + len(entries) * 32
    with open(out_path, 'wb') as f:
        f.write(b'WASTC1\0\0' + struct.pack('<II', len(entries), 0))
        for (crc, adler, w, h, dxt), off, size in entries:
            f.write(struct.pack('<IIHHB3xQII', crc, adler, w, h, dxt, head + off, size, 0))
        with open(tmp_data, 'rb') as fd:
            while True:
                chunk = fd.read(16 << 20)
                if not chunk:
                    break
                f.write(chunk)
    os.remove(tmp_data)
    shutil.rmtree(tmp, ignore_errors=True)
    print('wrote %s: %d entries, %.0f MB, %.0f s' % (out_path, len(entries), os.path.getsize(out_path) / 1e6, time.time() - t0))


if __name__ == '__main__':
    main()
