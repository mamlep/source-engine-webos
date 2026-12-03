#!/usr/bin/env python3
"""Build the webOS Portal port and package it as an IPK.

usage: python3 webos/pack.py --sdk DIR --sdl DIR [--compiler clang|gcc] [--pgo PROFILE] [...]  (--help lists all options)
Result: <build-dir>/<appid>_<version>_arm.ipk (install with ares-install or the Homebrew Channel).
"""
import argparse, glob, gzip, io, json, lzma, os, re, shutil, struct, subprocess, sys, tarfile, time, zlib

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APPID = 'org.sourceengine.portal'
# provided by the TV firmware; never bundle
SYSTEM = re.compile(r'^(libc|libm|libdl|libpthread|librt|libstdc\+\+|libgcc_s|ld-linux|libEGL|libGLESv\d|'
                    r'libwayland-[a-z]+|libresolv|libutil|libnsl|libcrypt)\.so')
# proprietary GPU driver files: never packaged or redistributed
PROPRIETARY = re.compile(r'(^|/)(libmali|libMali|maliid|libgbm|libGLES_mali|ld-r46)|(^|/)(mali-r46|r46)(/|$)')
# -game ... +host_thread_mode 1: simulation on a worker thread; +snd_async_fullyasync 1: sounds never wait for disk.
# A cmdline.txt in the data dir overrides this one.
CMDLINE = ('-game portal -fullscreen -w 1280 -h 720 -nosteam -insecure -nouserclip +cl_showfps 1 '
           '+host_thread_mode 1 +snd_async_fullyasync 1\n')


def pkg_config(argv):
    """Minimal pkg-config for waf: reads .pc files from the sysroot and rewrites /usr paths into it."""
    sysroot = os.environ['WEBOS_SYSROOT']
    ops = ('=', '>=', '<=', '>', '<', '!=')

    def load(name):
        for d in ('/usr/lib/pkgconfig', '/usr/share/pkgconfig'):
            if os.path.isfile(sysroot + d + '/' + name + '.pc'):
                break
        else:
            sys.exit("Package '%s' was not found" % name)
        var, fields = {'pc_sysrootdir': sysroot}, {}
        for line in open(sysroot + d + '/' + name + '.pc', errors='replace'):
            m = re.match(r'^\s*([\w.]+)\s*([=:])\s*(.*?)\s*$', line)
            if m and not line.lstrip().startswith('#'):
                val = m.group(3)
                for _ in range(20):  # nested ${var} references
                    val = re.sub(r'\$\{([^}]+)\}', lambda v: var.get(v.group(1), ''), val)
                if m.group(2) == '=':
                    var[m.group(1)] = val.strip('"')
                else:
                    fields[m.group(1)] = val
        return fields

    def parse(toks):  # "a >= 1.0 b" -> [(a, '>=', '1.0'), (b, None, None)]
        out, i = [], 0
        while i < len(toks):
            if i + 2 < len(toks) and toks[i + 1] in ops:
                out.append((toks[i], toks[i + 1], toks[i + 2])); i += 3
            else:
                out.append((toks[i], None, None)); i += 1
        return out

    def fix(flag):
        p = flag[2:]
        if flag[:2] in ('-I', '-L'):
            if p in ('/usr/include', '/usr/lib', '/lib') or p.endswith('sysroot/usr/lib'):
                return None
            if p.startswith(('/usr/', '/lib/')):
                return flag[:2] + sysroot + p
        return flag

    def collect(names, key, seen, out):
        for n in names:
            if n not in seen:
                seen.add(n)
                f = load(n)
                out += [x for x in map(fix, f.get(key, '').split()) if x and x not in out]
                collect([r[0] for r in parse(f.get('Requires', '').replace(',', ' ').split())], key, seen, out)
        return out

    def vkey(v):
        return [int(x) if x.isdigit() else x for x in re.findall(r'\d+|[^\d.]+', v)]

    opts = [a for a in argv if a.startswith('--')]
    pkgs = parse(' '.join(a for a in argv if not a.startswith('--')).replace(',', ' ').split())
    if '--version' in opts and not pkgs:
        return print('0.29.2')
    for o in opts:
        m = re.match(r'--(atleast|exact|max)-version=(.*)', o)
        if m:
            pkgs = [(p, {'atleast': '>=', 'exact': '=', 'max': '<='}[m.group(1)], m.group(2)) for p, _, _ in pkgs]
    for name, op, ver in pkgs:
        have = load(name).get('Version', '0')
        a, b = vkey(have), vkey(ver or '')
        if op and not {'=': a == b, '>=': a >= b, '<=': a <= b, '>': a > b, '<': a < b, '!=': a != b}[op]:
            sys.exit('Requested %s %s %s but version is %s' % (name, op, ver, have))
    names = [p[0] for p in pkgs]
    if '--modversion' in opts:
        return print('\n'.join(load(n).get('Version', '') for n in names))
    out = []
    if any(o.startswith('--cflags') for o in opts):
        out += collect(names, 'Cflags', set(), [])
    if any(o.startswith('--libs') for o in opts):
        out += collect(names, 'Libs', set(), [])
    if out:
        print(' '.join(out))


def newest_llvm():
    dirs = glob.glob(os.path.expanduser('~/llvm*/LLVM-*/bin'))
    best = max(dirs, key=lambda d: [int(x) for x in re.findall(r'\d+', os.path.basename(os.path.dirname(d)))],
               default=None)
    clang = shutil.which('clang')
    return best or (os.path.dirname(os.path.realpath(clang)) if clang else None)


def build(a):
    sysroot = os.path.join(a.sdk, 'arm-webos-linux-gnueabi', 'sysroot')
    os.makedirs(a.build_dir, exist_ok=True)
    if a.compiler == 'gcc':	# the NDK's own cross-GCC, binutils and built-in sysroot
        t = os.path.join(a.sdk, 'bin', 'arm-webos-linux-gnueabi-')
        tools = dict(CC=t + 'gcc -mfloat-abi=softfp', CXX=t + 'g++ -mfloat-abi=softfp', AR=t + 'gcc-ar', STRIP=t + 'strip',
                     OBJCOPY=t + 'objcopy', PATH=os.path.join(a.sdk, 'bin') + os.pathsep + os.environ['PATH'])
        check = ['--check-c-compiler=gcc', '--check-cxx-compiler=g++']
    else:
        cfg = os.path.join(a.build_dir, 'webos-clang.cfg')
        with open(cfg, 'w') as f:
            f.write('--target=arm-webos-linux-gnueabi\n--sysroot=%s\n--gcc-toolchain=%s\n'
                    '-mcpu=cortex-a55\n-mfpu=neon-fp-armv8\n-mfloat-abi=softfp\n-fuse-ld=lld\n' % (sysroot, a.sdk))
        llvm = a.llvm
        tools = dict(CC='%s/clang --config=%s' % (llvm, cfg), CXX='%s/clang++ --config=%s' % (llvm, cfg),
                     AR=llvm + '/llvm-ar', STRIP=llvm + '/llvm-strip', OBJCOPY=llvm + '/llvm-objcopy',
                     PATH=llvm + os.pathsep + os.environ['PATH'])
        check = ['--check-c-compiler=clang', '--check-cxx-compiler=clang++']
    if a.pgo and a.pgo.endswith('.xz'):	# compressed profile (webos/pgo/): unpack it next to the build
        prof = os.path.join(a.build_dir, os.path.basename(a.pgo)[:-3])
        if not os.path.isfile(prof) or os.path.getmtime(prof) < os.path.getmtime(a.pgo):
            with lzma.open(a.pgo) as fi, open(prof, 'wb') as fo:
                shutil.copyfileobj(fi, fo)
        a.pgo = prof
    env = dict(os.environ, WEBOS_SYSROOT=sysroot, **tools,
               PKGCONFIG='%s -I %s --pkg-config' % (sys.executable, os.path.abspath(__file__)),
               WAFLOCK='.lock-waf_webos_' + os.path.basename(a.build_dir),	# one per build dir: waf builds the dir its lock names
               WEBOS_EXTRA_FLAGS=' '.join(filter(None, [a.extra_flags, ('-fprofile-use=%s -Wno-profile-instr-out-of-date '
                                  '-Wno-profile-instr-unprofiled -Wno-backend-plugin' % os.path.abspath(a.pgo)) if a.pgo else ''])))
    install = os.path.join(a.build_dir, 'install')
    configure = ['configure', '-o', a.build_dir, '-T', 'release', '--webos', '--togles', '--use-sdl=1',
                 '--use-togl=1', '--disable-warns', '--build-games=portal', '--prefix=' + install] + check
    # flags are fixed at configure time: configure again when anything that goes into them changed
    stamp, want = os.path.join(a.build_dir, 'pack-configure.txt'), repr((configure, env['CC'], env['WEBOS_EXTRA_FLAGS']))
    waf = lambda *args: subprocess.run([sys.executable, 'waf'] + list(args), cwd=REPO, env=env, check=True)
    if not os.path.isfile(os.path.join(a.build_dir, 'c4che', '_cache.py')) or \
            not os.path.isfile(os.path.join(REPO, env['WAFLOCK'])) or \
            not os.path.isfile(stamp) or open(stamp).read() != want:
        waf(*configure)
        open(stamp, 'w').write(want)
    waf('build', '-j%d' % a.j)
    shutil.rmtree(install, ignore_errors=True)
    waf('install')
    return install, sysroot


def needed(path):
    """DT_NEEDED entries of a little-endian ELF file (what `readelf -d` lists as NEEDED)."""
    d = open(path, 'rb').read()
    b64 = d[4] == 2
    shoff, = struct.unpack_from('<Q' if b64 else '<I', d, 0x28 if b64 else 0x20)
    shentsize, shnum = struct.unpack_from('<HH', d, 0x3A if b64 else 0x2E)
    sh = [struct.unpack_from('<IIQQQQII' if b64 else '<IIIIIIII', d, shoff + i * shentsize) for i in range(shnum)]
    out = []
    for _, typ, _, _, off, size, link, _ in sh:
        if typ == 6:  # SHT_DYNAMIC; link = its string table
            strtab = sh[link][4]
            for i in range(0, size, 16 if b64 else 8):
                tag, val = struct.unpack_from('<qQ' if b64 else '<iI', d, off + i)
                if tag == 1:  # DT_NEEDED
                    out.append(d[strtab + val:d.index(b'\0', strtab + val)].decode())
    return out


def black_png(path, w=1920, h=1080):  # the game later replaces it with its own startup graphic
    def chunk(tag, data):
        return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data))
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) +
                chunk(b'IDAT', zlib.compress(b'\0' * (w * 3 + 1) * h, 9)) + chunk(b'IEND', b''))


def stage(a, install, sysroot):
    st = os.path.join(a.build_dir, 'pkg', APPID)
    shutil.rmtree(st, ignore_errors=True)
    os.makedirs(os.path.join(st, 'bin'))
    os.makedirs(os.path.join(st, 'lib'))
    shutil.copy2(os.path.join(install, 'hl2_launcher'), st)
    for f in glob.glob(install + '/bin/*.so') + glob.glob(install + '/portal/bin/*.so'):
        shutil.copy2(f, os.path.join(st, 'bin'))

    # bundle the non-system libraries the binaries need: the webosbrew SDL first, then the SDK
    sources = [os.path.join(a.sdl, 'lib'), sysroot + '/usr/lib', sysroot + '/lib',
               os.path.join(a.sdk, 'arm-webos-linux-gnueabi', 'lib')]
    have = set(os.listdir(os.path.join(st, 'bin')))
    queue = [os.path.join(st, 'hl2_launcher')] + [os.path.join(st, 'bin', f) for f in have]
    bundled, missing = [], set()
    while queue:
        for lib in needed(queue.pop()):
            if lib in have or SYSTEM.match(lib) or PROPRIETARY.search(lib):
                continue
            src = next((os.path.join(d, lib) for d in sources if os.path.isfile(os.path.join(d, lib))), None)
            if not src:
                missing.add(lib)
                continue
            queue.append(shutil.copy2(src, os.path.join(st, 'lib', lib)))
            have.add(lib)
            bundled.append('%s  <- %s' % (lib, os.path.dirname(src)))
    assert 'libSDL2-2.0.so.0' in have, 'libSDL2-2.0.so.0 not bundled'

    app = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'app')
    for f in os.listdir(app):
        shutil.copy2(os.path.join(app, f), st)
    with open(os.path.join(st, 'cmdline.txt'), 'w', newline='\n') as f:
        f.write(CMDLINE)
    black_png(os.path.join(st, 'splash.png'))
    with open(os.path.join(st, 'appinfo.json'), 'w', newline='\n') as f:
        json.dump({'id': APPID, 'version': a.version, 'vendor': 'source-engine (nillerusr) webOS port',
                   'type': 'native', 'main': 'portal.sh', 'title': 'Portal', 'icon': 'icon.png',
                   'largeIcon': 'largeIcon.png', 'iconColor': '#000000', 'splashBackground': 'splash.png',
                   'resolution': '1920x1080', 'nativeLifeCycleInterfaceVersion': 2, 'useAllMouseButtons': True},
                  f, indent=2)
    if a.overlay:  # replaces or adds app files
        shutil.copytree(a.overlay, st, dirs_exist_ok=True)

    # last line of defence: nothing proprietary may end up in the package
    bad = [os.path.relpath(os.path.join(r, f), st) for r, _, fs in os.walk(st) for f in fs
           if PROPRIETARY.search(os.path.relpath(os.path.join(r, f), st))]
    if bad:
        shutil.rmtree(st)
        sys.exit('refusing to package proprietary driver files: ' + ', '.join(bad))
    print('bundled libs:\n  ' + '\n  '.join(sorted(bundled)))
    if missing:
        print('MISSING libs:', sorted(missing))
    return st


def targz(add):
    buf = io.BytesIO()
    with gzip.GzipFile(fileobj=buf, mode='wb', mtime=0) as gz, tarfile.open(fileobj=gz, mode='w') as tar:
        add(tar)
    return buf.getvalue()


def ipk(a, st):
    now = int(time.time())

    def entry(tar, name, data=None, mode=0o755):
        ti = tarfile.TarInfo(name)
        ti.mtime, ti.mode = now, mode
        if data is None:
            ti.type = tarfile.DIRTYPE
        else:
            ti.size = len(data)
        tar.addfile(ti, io.BytesIO(data) if data is not None else None)

    size = [0]

    def data(tar):
        root = 'usr/palm/applications/' + APPID
        for d in ('usr', 'usr/palm', 'usr/palm/applications', 'usr/palm/packages', root, 'usr/palm/packages/' + APPID):
            entry(tar, d)
        for r, dirs, files in os.walk(st):
            dirs.sort()
            rel = os.path.relpath(r, st)
            for d in dirs:
                entry(tar, os.path.normpath(os.path.join(root, rel, d)))
            for f in sorted(files):
                body = open(os.path.join(r, f), 'rb').read()
                size[0] += len(body)
                entry(tar, os.path.normpath(os.path.join(root, rel, f)), body,
                      0o755 if body[:4] == b'\x7fELF' or body[:2] == b'#!' else 0o644)
        info = json.dumps({'id': APPID, 'version': a.version, 'app': APPID}, indent=2).encode() + b'\n'
        size[0] += len(info)
        entry(tar, 'usr/palm/packages/%s/packageinfo.json' % APPID, info, 0o644)

    data_tgz = targz(data)
    control = ('Package: %s\nVersion: %s\nSection: misc\nPriority: optional\nArchitecture: arm\nInstalled-Size: %d\n'
               'Maintainer: N/A <nobody@example.com>\nDescription: This is a webOS application.\n'
               'webOS-Package-Format-Version: 2\nwebOS-Packager-Version: x.y.x\n' % (APPID, a.version, size[0]))
    control_tgz = targz(lambda tar: entry(tar, 'control', control.encode(), 0o644))
    out = os.path.join(a.build_dir, '%s_%s_arm.ipk' % (APPID, a.version))
    with open(out, 'wb') as f:
        f.write(b'!<arch>\n')
        for name, body in (('debian-binary', b'2.0\n'), ('control.tar.gz', control_tgz), ('data.tar.gz', data_tgz)):
            f.write(('%-16s%-12d%-6s%-6s%-8s%-10d`\n' % (name, now, '0', '0', '100644', len(body))).encode())
            f.write(body + (b'\n' if len(body) & 1 else b''))
    print('wrote %s (%.1f MB)' % (out, os.path.getsize(out) / 1e6))


def main():
    if sys.argv[1:2] == ['--pkg-config']:  # waf calls this script back as its pkg-config
        return pkg_config(sys.argv[2:])
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument('--compiler', choices=('clang', 'gcc'), default='clang',
                   help='clang from --llvm (default), or the cross-GCC of the webOS NDK given as --sdk')
    p.add_argument('--llvm', default=newest_llvm(), help='LLVM bin dir with clang (default: newest ~/llvm*/LLVM-*/bin, else clang on PATH)')
    p.add_argument('--sdk', default=os.path.join(os.path.dirname(REPO), 'sdk'),
                   help='webOS NDK root containing arm-webos-linux-gnueabi/sysroot (default: ../sdk)')
    p.add_argument('--sdl', default=os.path.join(os.path.dirname(REPO), 'dl', 'sdl', 'abi'),
                   help='webosbrew SDL build dir; its lib/libSDL2-2.0.so.0 is the one bundled (default: ../dl/sdl/abi)')
    p.add_argument('--pgo', help='clang profile (.profdata or .profdata.xz) for a profile-guided build, e.g. webos/pgo/portal.profdata.xz')
    p.add_argument('--extra-flags', default='', help="compiler flags added after the build's own, e.g. '-O3 -funroll-loops'")
    p.add_argument('--overlay', help='dir whose files replace or add app files')
    p.add_argument('--build-dir', default=os.path.join(REPO, 'build-webos'))
    p.add_argument('--version', default='0.1.0')
    p.add_argument('-j', type=int, default=os.cpu_count())
    a = p.parse_args()
    if a.compiler == 'gcc' and a.pgo:
        p.error('--pgo takes a clang profile; GCC uses its own format')
    if a.compiler == 'clang' and (not a.llvm or not os.path.isfile(os.path.join(a.llvm, 'clang'))):
        p.error('no clang in --llvm %s' % a.llvm)
    for d in ('sdk', 'sdl', 'build_dir', 'overlay', 'llvm'):
        if getattr(a, d):
            setattr(a, d, os.path.abspath(getattr(a, d)))
    t = time.time()
    ipk(a, stage(a, *build(a)))
    print('done in %d s' % (time.time() - t))


if __name__ == '__main__':
    main()
