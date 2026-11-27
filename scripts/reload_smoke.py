"""Determinismo de rom.reload: la salida del invitado tras recargar una ROM en el proceso debe
ser la de un arranque limpio.  Uso:
  python scripts/reload_smoke.py <exe> <romA> <romB> [--port 9148] [--fields 240]
Corre B limpia (A0) y A -> rom.reload(B) (A1) con KESTREL_FIELDHASH=1 (FNV del estado CPU por
campo) y compara los N primeros [fh] de B y las lineas [k64e] (self-test).  Imprime el veredicto."""
import os, re, struct, subprocess, sys, json, socket, time, tempfile

a = sys.argv[1:]
exe, romA, romB = a[0], a[1], a[2]
port = int(a[a.index('--port') + 1]) if '--port' in a else 9148
nf = int(a[a.index('--fields') + 1]) if '--fields' in a else 240


def q(cmd, **args):
    s = socket.create_connection(('127.0.0.1', port), 5)
    pj = json.dumps({'id': 1, 'cmd': cmd, 'args': args}).encode()
    pl = struct.pack('<I', len(pj)) + pj
    s.sendall(struct.pack('<I', len(pl)) + pl)
    def rd(n):
        b = b''
        while len(b) < n:
            c = s.recv(n - len(b))
            if not c: raise OSError('eof')
            b += c
        return b
    s.settimeout(20)
    (t,) = struct.unpack('<I', rd(4))
    body = rd(t)
    (jl,) = struct.unpack('<I', body[:4])
    s.close()
    return json.loads(body[4:4 + jl])


def run(first, reload_to, secs):
    env = dict(os.environ, KESTREL_FIELDHASH='1', KESTREL_GPURDP=os.environ.get('KESTREL_GPURDP', '1'))
    err = tempfile.NamedTemporaryFile(delete=False, suffix='.err')
    out = tempfile.NamedTemporaryFile(delete=False, suffix='.out')
    p = subprocess.Popen([exe, first, '--run', '--port', str(port)], cwd=os.path.dirname(first), env=env,
                         stdout=out, stderr=err)
    try:
        t0 = time.time()
        r = None
        if reload_to:
            for _ in range(100):
                try:
                    time.sleep(0.2)
                    r = q('ping') if False else None
                    break
                except OSError:
                    pass
            time.sleep(2.5)                        # que A corra un rato
            t1 = time.time()
            r = q('rom.reload', path=reload_to)
            print('rom.reload ->', r.get('ok'), r.get('data') or r.get('error'), '(%.0f ms round trip)' % ((time.time() - t1) * 1000))
        time.sleep(secs)
    finally:
        p.kill(); p.wait()
        err.close(); out.close()
    e = open(err.name, 'rb').read().decode('latin-1').splitlines()
    o = open(out.name, 'rb').read().decode('latin-1').splitlines()
    os.unlink(err.name); os.unlink(out.name)
    return e, o


eA, oA = run(romB, None, 14)
eB, oB = run(romA, romB, 14)
fhA = [l.split()[2] for l in eA if l.startswith('[fh]')]
idx = next((i for i, l in enumerate(eB) if l.startswith('[rom.reload]')), None)
if idx is None:
    print('FAIL: no [rom.reload] en stderr'); sys.exit(1)
fhB = [l.split()[2] for l in eB[idx:] if l.startswith('[fh]')]
n = min(len(fhA), len(fhB), nf)
st = lambda ls: [l for l in ls if l.startswith('[k64e]') and 'us=' not in l]
stA, stB = st(oA), st(oB[next((i for i, l in enumerate(oB) if 'loaded' in l and False), 0):])
# las lineas [k64e] del tramo B: las posteriores al cambio (la salida de A va antes)
keep = lambda ls: [l.strip() for l in ls if 'self-test' in l or ' scene ' in l]
selfA = keep(oA)
iB = max([i for i, l in enumerate(oB) if ' scene ' in l] or [0])
selfB = keep(oB[iB:])
print('campos comparados:', n, ' (limpio %d, recargado %d)' % (len(fhA), len(fhB)))
same = n > 0 and fhA[:n] == fhB[:n]
print('FIELDHASH idéntico:'.replace('é', 'e'), same)
if not same and n:
    d = next(i for i in range(n) if fhA[i] != fhB[i])
    print('primera diferencia en el campo', d + 1)
print('self-test limpio :', selfA)
print('self-test (todos, recargado):', selfB)
print('VEREDICTO:', 'OK' if same and selfA and selfA == selfB else 'NO')
