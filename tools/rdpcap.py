#!/usr/bin/env python3
"""One RDP frame of a running ROM with the RDRAM it reads, for an RDP replay on the console.
   python tools/rdpcap.py ROM OUTDIR [--until-log REGEX] [--fields N] [--pads start,a]
                         [--every 90] [--port 9474] [--wall 170] [--exe kestrel64.exe]
Boots ROM (cwd = its folder), presses the pad sequence every --every VI fields (wall clock
free: frame_advance), until a line of the emulator's log matches --until-log (or --fields VI
fields passed), records one frame with the debugger (dbg.rdp.frame) and writes:
  OUTDIR/cmds.bin   the frame's RDP words (big-endian u64)
  OUTDIR/rdram.bin  the whole RDRAM right after it (KESTREL_RDRAM sizes it)
  OUTDIR/shot.png   the screen
kestrel64-sdk tools/rdpreplay_pack.py turns them into the replay ROM's SD file."""
import argparse, os, re, struct, subprocess, sys, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'mcp'))
ap = argparse.ArgumentParser()
ap.add_argument('rom')
ap.add_argument('out')
ap.add_argument('--until-log')
ap.add_argument('--fields', type=int, default=3000)
ap.add_argument('--pads', default='start,a')
ap.add_argument('--every', type=int, default=90)
ap.add_argument('--port', default='9474')
ap.add_argument('--wall', type=float, default=170)
ap.add_argument('--rec', type=int, default=4)
ap.add_argument('--exe', default=os.environ.get('KESTREL_EXE', os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'build-static', 'kestrel64.exe')))
a = ap.parse_args()
os.makedirs(a.out, exist_ok=True)
os.environ['KESTREL_TELEMETRY_PORT'] = a.port
import kestrel_mcp as k
env = dict(os.environ, KESTREL_HUD_OFF='1', KESTREL_AUDIO='0')
env.setdefault('KESTREL_RDRAM', '8')
logpath = os.path.join(a.out, 'emu.log')
logf = open(logpath, 'wb')
proc = subprocess.Popen([a.exe, os.path.abspath(a.rom), '--port', a.port], env=env, cwd=os.path.dirname(os.path.abspath(a.rom)),
                        stdin=subprocess.DEVNULL, stdout=logf, stderr=subprocess.STDOUT)
t0 = time.time()
try:
    for _ in range(200):
        try:
            if k.emu_status() is not None: break
        except Exception: time.sleep(0.25)
    seq = [s for s in a.pads.split(',') if s]
    rx = re.compile(a.until_log.encode()) if a.until_log else None
    n, vi = 0, 0
    while vi < a.fields and time.time() - t0 < a.wall:
        k.frame_advance(a.every, timeout_ms=600000)
        vi += a.every
        if rx and rx.search(open(logpath, 'rb').read()): break
        if b'PANIC' in open(logpath, 'rb').read(): sys.exit('PANIC, see ' + logpath)
        if seq:
            k.controller_set(seq[n % len(seq)], polls=6)
            n += 1
    k.dbg_enable(True)
    k.frame_advance(4, timeout_ms=600000)
    k.frame_advance(a.rec, timeout_ms=600000)
    k.dbg_freeze(True)
    cmds, start = [], 0
    while True:
        d = k.dbg_rdp_frame(frame=0, start=start, count=5000, decode=False)
        cmds += d['cmds']
        start += len(d['cmds'])
        if not d['cmds'] or start >= d['total']: break
    with open(os.path.join(a.out, 'cmds.bin'), 'wb') as f:
        for c in cmds:
            for x in c['words']: f.write(struct.pack('>Q', int(x, 16)))
    size = int(env['KESTREL_RDRAM']) << 20
    with open(os.path.join(a.out, 'rdram.bin'), 'wb') as f:
        for o in range(0, size, 1 << 20):
            r = k.read_memory('rdram', o, 1 << 20, coherent=True)
            f.write(bytes.fromhex(r['hex']))
    try: k.capture_framebuffer(os.path.join(a.out, 'shot.png'))
    except Exception: pass
    print('cmds', len(cmds), 'vi fields', vi, 'presses', n, 'secs', round(time.time() - t0))
finally:
    proc.kill()
