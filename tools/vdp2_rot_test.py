#!/usr/bin/env python3
"""VDP2 enlarged rotation layers and rendering threads test, no BIOS or
content needed.

   python3 tools/vdp2_rot_test.py [SETUPS [FIRST]]

Needs the core built with make HAVE_VDP1_HWR=1 (mednafen_saturn_hw; or set
VDP1_HWR_CORE to its path) in the repository root, and an OpenGL 3.3 GPU.
Runs on Linux, and on Windows with gcc in the PATH.

Boots a program of its own in place of the BIOS, which copies a picture
into the VDP1 and VDP2 and stops.  Each setup (default 40, from number
FIRST, which seeds the random numbers) is another picture: one or both
rotation layers of any kind, with and without coefficient tables, over and
under scroll layers, sprites and meshes, through windows, colour calculation
and priority functions, at 320 to 704 wide, interlaced or not.  Checks, for
each, at a random output scale and deinterlacer:

 1. Savestates with rotation_hires and threads are those of the software
    renderer: the system sees none of it.
 2. The picture is the same with one rendering thread and with several.
 3. The same with MDFN_SS_VDP2_WIDE_BRUTE=1, which draws the rotation
    layers for every output pixel and mixes them all, instead of keeping
    what is as in the row above or in the line at its original size.
 4. For a third of the setups, plain ones (no sprites, nothing mirrored,
    whole steps through the coefficient table): the first output row and
    column of every original pixel are the software renderer's picture.

And over all setups: that rotation layers were drawn enlarged in most of
them, and that enlarging them changes the picture.
"""
import concurrent.futures
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FRAMES = 70
VRAM, CRAM, REGS = 0x25E00000, 0x25F00000, 0x25F80000
VDP1_VRAM, VDP1_REGS = 0x25C00000, 0x25D00000
PARAMS, PND, CG = 0x1F000, 0x20000, 0x40000


def program(blocks, fast):
    """The BIOS image: blocks are (address, halfwords), copied in order,
    after the clock change that the 352 and 704 wide modes need (fast)."""
    code = [
        0xD10D,          #        mov.l sf,r1
        0xD20E,          #        mov.l comreg,r2
        0xE001,          #        mov   #1,r0
        0x2100,          #        mov.b r0,@r1      SMPC busy
        0xE00E if fast else 0xE00F,  #  mov  #command,r0  CKCHG352, CKCHG320
        0x2200,          #        mov.b r0,@r2
        0x6010,          # wait:  mov.b @r1,r0
        0xC801,          #        tst   #1,r0
        0x8BFC,          #        bf    wait
        0xDE08,          #        mov.l table,r14
        0x61E6,          # next:  mov.l @r14+,r1    destination
        0x62E6,          #        mov.l @r14+,r2    halfwords, 0 at the end
        0x2228,          #        tst   r2,r2
        0x8907,          #        bt    done
        0x63E6,          #        mov.l @r14+,r3    source
        0x6035,          # copy:  mov.w @r3+,r0
        0x2101,          #        mov.w r0,@r1
        0x7102,          #        add   #2,r1
        0x4210,          #        dt    r2
        0x8BFA,          #        bf    copy
        0xAFF4,          #        bra   next
        0x0009,          #        nop
        0xAFFE,          # done:  bra   done
        0x0009,          #        nop
        0x002B,          # nmi:   rte               the clock has changed
        0x0009,          #        nop
        0x0000, 0x0200,  # table
        0x2010, 0x0063,  # sf
        0x2010, 0x001F,  # comreg
    ]
    table_at = 0x200
    image = bytearray(b"\xff" * (512 * 1024))
    struct.pack_into(">4I", image, 0, 0x100, 0x06100000, 0x100, 0x06100000)
    struct.pack_into(">%dH" % len(code), image, 0x100, *code)
    struct.pack_into(">I", image, 0x2C, 0x130)          # NMI
    at = table_at + 12 * (len(blocks) + 1)
    seen = {}
    for n, (addr, data) in enumerate(blocks):
        raw = struct.pack(">%dH" % len(data), *data)
        if raw not in seen:
            seen[raw] = at
            image[at:at + len(raw)] = raw
            at += len(raw)
        struct.pack_into(">3I", image, table_at + 12 * n, addr, len(data), seen[raw])
    struct.pack_into(">3I", image, table_at + 12 * len(blocks), 0, 0, 0)
    assert at <= len(image) and len(image) == 512 * 1024
    return image


def words(v):
    return [(v >> 16) & 0xFFFF, v & 0xFFFF]


def parameters(rnd, plain, perspective, bitmap):
    """A rotation parameter table, as halfwords."""
    fix = lambda f: int(round(f * 1024))
    neg = (lambda: 1) if plain else (lambda: rnd.choice((1, 1, -1)))
    zoom = rnd.choice((0.1, 0.25, 0.5, 1, 1, 1.5, 3))
    turn = 0 if rnd.random() < .3 else rnd.uniform(0, zoom)
    p = [0] * 48

    def put(at, v):
        p[at // 2:at // 2 + 2] = words(v & 0xFFFFFFFF)

    put(0x00, fix(rnd.uniform(-200, 200)) << 6)                 # Xst, Yst, Zst
    put(0x04, fix(rnd.uniform(-200, 200)) << 6)
    put(0x08, fix(rnd.uniform(-20, 20)) << 6)
    put(0x0C, fix(0 if rnd.random() < .7 else rnd.uniform(0, 1)) << 6)   # DXst, DYst
    put(0x10, fix(rnd.choice((1, 1, rnd.uniform(0, 2)))) << 6)
    put(0x14, fix(rnd.choice((1, 1, rnd.uniform(0, 2)))) << 6)           # DX, DY
    put(0x18, fix(0 if rnd.random() < .7 else rnd.uniform(0, 1)) << 6)
    for at, v in ((0x1C, zoom), (0x20, turn), (0x24, 0), (0x28, turn), (0x2C, zoom), (0x30, 0)):
        put(at, fix(neg() * v) << 6)                            # the matrix
    for at in (0x34, 0x36, 0x38, 0x3C, 0x3E, 0x40):             # viewpoint, center
        p[at // 2] = rnd.randrange(0, 200)
    put(0x44, fix(rnd.uniform(0, 300)) << 6)                    # Mx, My
    put(0x48, fix(rnd.uniform(0, 300)) << 6)
    put(0x4C, int(rnd.choice((1, 1, .3, 2.2)) * 65536))         # kx, ky
    put(0x50, int(rnd.choice((1, 1, .3, 2.2)) * 65536))
    step = lambda: rnd.randrange(0, 3) if plain or rnd.random() < .5 else rnd.uniform(0, 2)
    put(0x54, fix(rnd.randrange(0, 64) if plain else rnd.uniform(0, 64)) << 6)  # KAst, DKAst, DKAx
    put(0x58, fix(1 if perspective else step()) << 6)
    put(0x5C, fix(0 if perspective else step()) << 6)
    return p


def setup(seed):
    """BIOS image, core options for the scaled runs and for all, whether it is
    a plain one, scale, description, threads, and the width of a rotation
    layer's original pixels in the picture's."""
    rnd = random.Random(seed)
    plain = seed % 3 == 0
    r = [0] * 0x90                      # VDP2 registers, by halfword

    def reg(at, v):
        r[at // 2] = v & 0xFFFF

    hreso = rnd.choice((0, 0, 1, 2, 3))
    lsmd = 0 if plain else rnd.choice((0, 0, 2, 3, 3))
    reg(0x00, 0x8000 | (rnd.randrange(2) << 8) | (lsmd << 6) | (rnd.randrange(2) << 4) | hreso)
    crmd = rnd.randrange(3)
    crkte = rnd.random() < .15 and crmd == 1
    rdbs = 0xF9 if rnd.random() < .7 else rnd.randrange(256)    # A0 coefficients, A1 names, B0 and B1 characters
    if rnd.random() < .25:
        rdbs &= ~3                      # One coefficient a line.
    reg(0x0E, (crkte << 15) | (crmd << 12) | 0x300 | rdbs)
    for at in range(0x10, 0x20, 4):     # Cycle patterns: names of NBG0 to 3, then characters.
        reg(at, 0x0123)
        reg(at + 2, 0x4567)
    rbg1 = rnd.random() < .25
    nbg = 0 if rbg1 else (rnd.randrange(16) if rnd.random() < .6 else 0)
    reg(0x20, 0x10 | (rbg1 << 5) | nbg | (rnd.choice((0, 0, 0, 0x1F)) << 8))
    if not plain and rnd.random() < .12:
        reg(0x22, rnd.randrange(0x1000) << 4 | rnd.randrange(32))       # Mosaic.
    reg(0x24, rnd.randrange(32))
    reg(0x26, rnd.randrange(65536))
    bitmap = rnd.random() < .2
    colors = rnd.choice((0, 1, 1, 2, 3, 4))
    big = rnd.randrange(2)              # Characters of 2 by 2 cells.
    reg(0x28, (rnd.choice((0, 1, 1, 3)) << 4) | big | (rnd.choice((0, 1)) << 12) | (big << 8))
    reg(0x2A, (colors << 12) | (bitmap << 9) | (rnd.randrange(2) << 10) | (big * 0x111) | (rnd.randrange(4) * 0x22 & 0x22))
    reg(0x2C, rnd.randrange(0x40) | (rnd.randrange(0x40) << 8))
    reg(0x2E, rnd.randrange(0x40))
    one_word = rnd.random() < .3
    for at in (0x30, 0x32, 0x34, 0x36, 0x38):
        reg(at, 0x8008 | rnd.randrange(65536) & 0x43E0 if one_word else rnd.randrange(0x400))
    reg(0x3A, rnd.randrange(65536) if rnd.random() < .5 else 0)         # Plane sizes, what's outside.
    reg(0x3E, 0)
    plane = 8 << one_word << (2 * big)  # The one at PND, by their size.
    for at in range(0x40, 0x70, 2):
        reg(at, ((plane + rnd.randrange(8)) << 8 | (plane + rnd.randrange(8))) & 0x3F3F)
    if plane == 64:
        reg(0x3C, 0x1111)
        reg(0x3E, 0x11)
    if bitmap:
        reg(0x3E, 0x22)
    for at in (0x70, 0x74, 0x80, 0x84, 0x90, 0x92, 0x94, 0x96):
        reg(at, rnd.randrange(0x400))
    for at in (0x78, 0x7C, 0x88, 0x8C):
        reg(at, 1)
    reg(0xA8, 0)
    reg(0xAA, 0x100)
    reg(0xAC, 0)
    reg(0xAE, 0x200)
    reg(0xB0, 0 if rbg1 else rnd.randrange(4))
    coeff = rnd.random() < .75
    perspective = rnd.random() < .5
    words16 = rnd.randrange(2)
    ktctl = [(coeff and rnd.random() < .85) | (words16 << 1) | (rnd.choice((0, 0, 1, 2, 3)) << 2) | (rnd.randrange(2) << 4) for _ in range(2)]
    reg(0xB4, ktctl[0] | (ktctl[1] << 8))
    reg(0xB8, rnd.randrange(65536))
    reg(0xBA, rnd.randrange(65536))
    reg(0xBC, PARAMS >> 17)
    reg(0xBE, (PARAMS >> 1) & 0xFFFE)
    x = sorted(rnd.randrange(704) for _ in range(4))
    y = sorted(rnd.randrange(224) for _ in range(4))
    for n, at in enumerate((0xC0, 0xC8)):
        reg(at, x[n])
        reg(at + 2, y[n])
        reg(at + 4, x[n + 2])
        reg(at + 6, y[n + 2])
    if rnd.random() < .35:
        for at in (0xD0, 0xD2, 0xD4, 0xD6):
            reg(at, rnd.randrange(65536) & rnd.randrange(65536))
    sprites = not plain and rnd.random() < .8
    reg(0xE0, rnd.randrange(16) | (rnd.choice((0, 2)) << 4) | (rnd.randrange(2) << 4) | (rnd.randrange(8) << 8) | (rnd.randrange(4) << 12))
    reg(0xE2, rnd.randrange(0x200) if rnd.random() < .3 else 0)
    reg(0xE4, rnd.randrange(65536) & 0x7777)
    reg(0xE6, rnd.randrange(65536) & 0x77)
    if rnd.random() < .3:
        reg(0xE8, rnd.randrange(64))
    if rnd.random() < .5:
        reg(0xEA, rnd.randrange(0x400))
        reg(0xEE, rnd.randrange(0x400))
    if rnd.random() < .6:
        reg(0xEC, rnd.randrange(65536) & 0x777F)
    for at in range(0xF0, 0xFE, 2):
        reg(at, rnd.randrange(65536) & 0x0707)
    reg(0xF8, rnd.randrange(4, 8) if rbg1 else rnd.randrange(65536) & 0x0303)
    reg(0xFC, rnd.randrange(3, 8))
    for at in range(0x100, 0x110, 2):
        reg(at, rnd.randrange(65536) & 0x1F1F)
    if sprites and rnd.random() < .4:   # Blended sprites over the rotation layers.
        reg(0xE0, (r[0xE0 // 2] & 0x3F) | 0x700)
        reg(0xEC, 0x40 | rnd.randrange(65536) & 0x023F)
        for at in range(0xF0, 0xF8, 2):
            reg(at, 0x0707)
        reg(0xFC, rnd.randrange(3, 7))
    if rnd.random() < .3:
        reg(0x110, rnd.randrange(128))
        reg(0x112, rnd.randrange(128))
        for at in range(0x114, 0x120, 2):
            reg(at, rnd.randrange(512))

    params = parameters(rnd, plain, perspective, bitmap) + [0] * 16
    params += parameters(rnd, plain, perspective, bitmap)

    # Coefficients: a plane in perspective, or anything that changes slowly
    # with some jumps, or with the top bit set in places.
    coeffs = []
    v = 1.0
    off = rnd.randrange(0, 100)
    for n in range(1024):
        if perspective:
            f = 60.0 / (n - off + 0.5) if n > off else -1
        else:
            v += rnd.uniform(-.02, .02) if rnd.random() < .98 else rnd.uniform(-1, 1)
            v = min(max(v, .05), 4)
            f = v if rnd.random() < .97 else -1
        if words16:
            c = 0x8000 if f < 0 else min(int(f * 1024), 0x3FFF)
            coeffs.append(c)
        else:
            c = 0x80000000 if f < 0 else min(int(f * 65536), 0x3FFFFF)
            coeffs += words(c | (rnd.randrange(128) << 24))

    # 64 characters of 32 to 256 bytes, in 16 KiB which are repeated.
    cg = []
    for n in range(8192 // 16):
        kind = rnd.randrange(4)
        a, b = rnd.randrange(65536), rnd.randrange(65536)
        for h in range(16):
            cg.append(a if kind == 0 else 0 if kind == 1 and h & 4 else (a if h & 2 else b) if kind < 3 else rnd.randrange(65536))
    names = []
    tiles = [rnd.randrange(64) for _ in range(16)]
    for n in range(4096):
        if one_word:
            names.append(rnd.randrange(65536) & 0xFC3F)
        else:
            names += [rnd.randrange(65536) & 0xF07F, 0x2000 + rnd.choice(tiles) * 8]
    names = (names * 2)[:8192]
    colors = [rnd.randrange(65536) for _ in range(2048)]

    blocks = [(VRAM + (n << 14), names if n < 16 else cg) for n in range(8, 32)]
    blocks += [(VRAM, coeffs), (VRAM + PARAMS, params), (CRAM, colors)]

    # VDP1: commands of 16 halfwords, then their textures.
    cmds = [[9, 0, 0, 0, 0, 0, 0, 0, 0, 0, 703, 511, 0, 0, 0, 0],
            [10] + [0] * 15]
    if sprites:
        wide, high = (704 if hreso & 2 else 352), 240
        for n in range(rnd.randrange(3, 14)):
            cx, cy = rnd.randrange(wide), rnd.randrange(high)
            sx, sy = rnd.randrange(8, 160), rnd.randrange(8, 100)
            xy = []
            for dx, dy in ((-1, -1), (1, -1), (1, 1), (-1, 1)):
                xy += [(cx + dx * sx + rnd.randrange(-9, 10)) & 0xFFFF, (cy + dy * sy + rnd.randrange(-9, 10)) & 0xFFFF]
            mode = rnd.choice((0, 0, 0x100)) | (rnd.choice((0, 0, 3)) if rnd.random() < .5 else 0)
            kind = rnd.choice((2, 2, 4, 4, 5))
            rgb = rnd.random() < .5
            color = rnd.randrange(32768) | (0x8000 if rgb else 0)
            if kind == 2:
                mode |= (5 if rgb else 4) << 3
                color = 0 if rgb else color & 0xFF00
            cmds.append([kind, 0, mode | (0xC0 if kind != 2 else 0), color, 0x1000 >> 3, (4 << 8) | 32] + xy + [0, 0])
    cmds.append([0x8000] + [0] * 15)
    texture = [rnd.choice((0, rnd.randrange(65536), rnd.randrange(65536) | 0x8000)) for _ in range(32 * 32)]
    blocks += [(VDP1_VRAM, sum(cmds, [])), (VDP1_VRAM + 0x1000, texture)]
    blocks += [(VDP1_REGS, [0, 0, 2, 0, 0, (44 << 9) | 255] if not hreso & 2 else [0, 0, 2, 0, 0, (63 << 9) | 255])]
    blocks += [(REGS + 0x0E, r[7:]), (REGS, r[:1])]

    scale = rnd.choice((2, 4, 8)) if plain else rnd.randrange(2, 9)
    opts = ["beetle_saturn_vdp1_renderer=opengl", "beetle_saturn_vdp1_scale=%dx" % scale]
    if rnd.random() < .5:
        opts.append("beetle_saturn_vdp1_mesh_blend=enabled")
    di = rnd.choice(("weave", "bob", "bob_offset", "adaptive", "progressive", "off")) if lsmd else "weave"
    about = "%dx, %s wide, %s, %s%s%s%s" % (scale, (320, 352, 640, 704)[hreso], di if lsmd else "not interlaced",
                                            "RBG0 and 1" if rbg1 else "RBG0", ", coefficients" if coeff else "",
                                            ", sprites" if sprites else "", ", plain" if plain else "")
    return program(blocks, hreso & 1), opts, ["beetle_saturn_deinterlacer=" + di], plain, scale, about, 2 + rnd.randrange(7), 2 if hreso & 2 else 1


def ppm(path):
    with open(path, "rb") as f:
        d = f.read()
    head = d.split(b"\n", 3)
    w, h = map(int, head[1].split())
    return w, h, head[3]


def main():
    count = int(sys.argv[1]) if len(sys.argv) > 1 else 40
    first = int(sys.argv[2]) if len(sys.argv) > 2 else 0
    windows = os.name == "nt" or sys.platform in ("msys", "cygwin")
    core = os.environ.get("VDP1_HWR_CORE") or os.path.join(ROOT, "mednafen_saturn_hw_libretro." + ("dll" if windows else "so"))
    if not os.path.exists(core):
        print("no core at %s; build it with make HAVE_VDP1_HWR=1" % core)
        return 1
    work = tempfile.mkdtemp(prefix="vdp2_rot_test")
    try:
        return test(count, first, windows, core, work)
    finally:
        shutil.rmtree(work, ignore_errors=True)


def test(count, first, windows, core, work):
    cc = os.environ.get("CC", "gcc" if windows else "cc")
    runner = os.path.join(work, "runner" + (".exe" if windows else ""))
    subprocess.check_call([cc, "-O2", "-I" + os.path.join(ROOT, "libretro-common", "include"),
                           os.path.join(ROOT, "tools", "headless_runner.c"), "-o", runner] + ([] if windows else ["-ldl"]))
    base = dict(os.environ, RUNNER_FRAME_HASH="1", RUNNER_HASH_EVERY="20", RUNNER_VERBOSE="1")
    if not windows:
        subprocess.check_call([cc, "-O2", "-shared", "-fPIC", os.path.join(ROOT, "tools", "faketime.c"), "-o", os.path.join(work, "faketime.so")])
        base["LD_PRELOAD"] = os.path.join(work, "faketime.so")

    def run(d, name, opts, **env):
        env = dict(base, RUNNER_SYSDIR=d, **env)
        p = subprocess.run([runner, core, "/nonexistent", str(FRAMES)] + opts, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        out = p.stdout.decode("latin-1").splitlines()
        err = p.stderr.decode("latin-1")
        states = [l for l in out if l.startswith("frame") and " state " in l]
        frames = [l for l in out if l.startswith("frame") and " state " not in l]
        return p.returncode, states, frames, err

    def one(seed):
        image, opts, common, plain, scale, about, threads, step = setup(seed)
        d = os.path.join(work, str(seed))
        os.mkdir(d)
        for name in ("sega_101.bin", "mpr-17933.bin"):
            with open(os.path.join(d, name), "wb") as f:
                f.write(image)
        hires = opts + common + ["beetle_saturn_vdp2_rotation_hires=enabled"]
        several = hires + ["beetle_saturn_vdp2_threads=%d" % threads]
        soft = run(d, "soft", common, RUNNER_DUMP=os.path.join(d, "soft.ppm"))
        if soft[0] or not soft[1] or len(soft[2]) < FRAMES:
            return seed, about, ["software run failed (exit %d)" % soft[0]], 0, False
        a = run(d, "one", hires + ["beetle_saturn_vdp2_threads=1"], RUNNER_DUMP=os.path.join(d, "one.ppm"))
        if "hardware renderer unavailable" in a[3]:
            return seed, about, None, 0, False
        b = run(d, "several", several)
        c = run(d, "brute", several, MDFN_SS_VDP2_WIDE_BRUTE="1")
        flat = run(d, "flat", opts + common)
        bad = []
        for name, x in (("1 thread", a), ("%d threads" % threads, b), ("brute", c), ("rotation_hires off", flat)):
            if x[0]:
                bad.append("%s: exit %d" % (name, x[0]))
            if x[1] != soft[1]:
                bad.append("%s: savestates differ from software" % name)
        if "%d rendering threads" % threads not in b[3]:
            bad.append("no %d threads" % threads)
        if "every pixel mixed" not in c[3]:
            bad.append("brute run wasn't")
        if a[2] != b[2]:
            bad.append("1 and %d threads differ" % threads)
        if b[2] != c[2]:
            bad.append("every pixel mixed differs")
        m = re.search(r"(\d+) lines with enlarged rotation layers", a[3])
        lines = int(m.group(1)) if m else 0
        if plain:
            w, h, p = ppm(os.path.join(d, "soft.ppm"))
            ew, eh, ep = ppm(os.path.join(d, "one.ppm"))
            if (ew, eh) != (w * scale, h * scale):
                bad.append("size %dx%d isn't %d times %dx%d" % (ew, eh, scale, w, h))
            else:
                wrong = 0
                for y in range(h):
                    row = ep[y * scale * ew * 3:(y * scale + 1) * ew * 3]
                    want = p[y * w * 3:(y + 1) * w * 3]
                    for ch in range(3):
                        got, exp = row[ch::3 * scale * step], want[ch::3 * step]
                        if got != exp:
                            wrong += sum(g != e for g, e in zip(got, exp))
                if wrong:
                    bad.append("%d samples of the original pixels differ from software" % wrong)
        shutil.rmtree(d, ignore_errors=True)
        return seed, about, bad, lines, a[2] != flat[2]

    fail = drawn = changed = 0
    workers = max(1, min(6, (os.cpu_count() or 2) // 2))
    with concurrent.futures.ThreadPoolExecutor(workers) as ex:
        for seed, about, bad, lines, differs in ex.map(one, range(first, first + count)):
            if bad is None:
                print("SKIP: no OpenGL 3.3 here")
                return 77
            drawn += lines > 0
            changed += differs
            if bad:
                fail += 1
                print("FAIL setup %d (%s): %s" % (seed, about, "; ".join(bad)))
            elif os.environ.get("VERBOSE"):
                print("ok   setup %d (%s): %d lines%s" % (seed, about, lines, "" if differs else ", as without"))
    print("%d setups, %d with enlarged rotation layers, %d where that shows" % (count, drawn, changed))
    if drawn * 2 < count or changed * 3 < count:
        print("FAIL: too few of them to test anything")
        fail += 1
    print("vdp2_rot_test: " + ("FAIL" if fail else "PASS"))
    return 1 if fail else 0


if __name__ == "__main__":
    sys.exit(main())
