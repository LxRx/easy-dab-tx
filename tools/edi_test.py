"""Stand-in for ODR-DabMux: receives EDI over TCP on one or more ports and checks every byte.
Usage: python edi_test.py [seconds] [port ...]        (default: 60 s, ports 9001 and 9002)
Checks AF packet CRCs and counters, the tags, the superframe header, all AU CRCs and Reed-Solomon.
Also simulates the mux buffer, small (40 frames, start at 20) and as in dab-v3.mux (320, start at 160),
to show whether it would run empty or overflow."""
import socket, struct, sys, threading, time

def crc16(b, poly=0x1021, crc=0xFFFF):
    for x in b:
        crc ^= x << 8
        for _ in range(8): crc = (crc << 1 ^ poly if crc & 0x8000 else crc << 1) & 0xFFFF
    return crc
T = [crc16(bytes([i]), crc=0) for i in range(256)]
def crc(b):
    c = 0xFFFF
    for x in b: c = (c << 8 & 0xFFFF) ^ T[c >> 8 ^ x]
    return c ^ 0xFFFF

EXP, LOG, v = [0] * 512, [0] * 256, 1
for i in range(255):
    EXP[i] = EXP[i + 255] = v; LOG[v] = i; v <<= 1
    if v & 256: v ^= 0x11D
MUL = [bytes(EXP[LOG[a] + r] if a else 0 for a in range(256)) for r in range(10)]
def rs_ok(sf):
    s = len(sf) // 120
    for r in range(10):                                     # all columns at once: acc = acc * a^r + row
        acc = bytes(s)
        for i in range(120):
            acc = (int.from_bytes(acc.translate(MUL[r])) ^ int.from_bytes(sf[i * s:(i + 1) * s])).to_bytes(s)
        if any(acc): return False
    return True
def superframe_error(sf):
    n = len(sf) // 120 * 110
    if struct.unpack(">H", sf[:2])[0] != crc16(sf[2:11], 0x782F, 0): return "Fire code"
    if sf[2] & 0x78 != 0x50: return "not 48 kHz AAC-LC stereo"
    bits = int.from_bytes(sf[3:11])
    start = [11] + [bits >> (64 - 12 * (i + 1)) & 0xFFF for i in range(5)] + [n]
    for a, b in zip(start, start[1:]):
        if not a + 3 <= b <= n or crc(sf[a:b - 2]) != struct.unpack(">H", sf[b - 2:b])[0]: return "AU CRC"
    return None if rs_ok(sf) else "Reed-Solomon"

def tags(p):
    i, out = 0, {}
    while i + 8 < len(p):
        bits = struct.unpack(">I", p[i + 4:i + 8])[0]
        if bits % 8 or i + 8 + bits // 8 > len(p): raise ValueError("bad tag length")
        out[p[i:i + 4]] = p[i + 8:i + 8 + bits // 8]; i += 8 + bits // 8
    return out

class Port:
    def __init__(s, port):
        s.port, s.err, s.first, s.last, s.frames, s.sf, s.connects, s.gap = port, {}, 0, 0, 0, 0, 0, 0.0
        s.peak, s.version, s.size, s.times, s.conn = (0, 0), "", 0, [], []
        s.reset()
    def reset(s): s.buf, s.part, s.seq, s.dlfc = b"", [], None, None
    def bad(s, what): s.err[what] = s.err.get(what, 0) + 1
    def feed(s, data):
        s.buf += data
        while len(s.buf) >= 10:
            if s.buf[:2] != b"AF": s.bad("AF sync"); s.buf = s.buf[1:]; continue
            n, seq = struct.unpack(">IH", s.buf[2:8]); end = 12 + n
            if n > 4000: s.bad("AF length"); s.buf = s.buf[2:]; continue
            if len(s.buf) < end: return
            p, s.buf = s.buf[:end], s.buf[end:]
            if p[8:10] != b"\x90T": s.bad("AF header")
            if crc(p[:-2]) != struct.unpack(">H", p[-2:])[0]: s.bad("AF CRC"); continue
            if s.seq is not None and seq != (s.seq + 1) & 0xFFFF: s.bad("AF counter")
            s.seq = seq
            try: s.frame(tags(p[10:-2]))
            except (ValueError, KeyError, struct.error) as e: s.bad("tags: " + repr(e))
    def frame(s, t):
        now = time.time()
        if t[b"*ptr"] != b"DSTI\0\0\0\0": s.bad("*ptr")
        h = t[b"dsti"]; d = (h[0] & 31) * 250 + h[1]
        if len(h) != 2 or h[0] & 0xE0: s.bad("dsti")
        if s.dlfc is not None and d != (s.dlfc + 1) % 5000: s.bad("dsti counter")
        s.dlfc = d
        ss = t[b"ss\0\1"]
        if ss[:3] != bytes(3): s.bad("ss header")
        s.peak = struct.unpack(">hh", t[b"ODRa"])
        if b"ODRv" in t: s.version = t[b"ODRv"][:-4].decode() + f", up {struct.unpack('>I', t[b'ODRv'][-4:])[0]} s"
        s.size = len(ss) - 3; s.first = s.first or now
        if s.last: s.gap = max(s.gap, now - s.last)
        s.last = now; s.frames += 1; s.times.append(now); s.part.append(ss[3:])
        if len(s.part) == 5:
            e = superframe_error(b"".join(s.part))
            if e: s.bad("superframe " + e); s.part.pop(0)   # search for the start
            else: s.sf += 1; s.part = []
    def serve(s, end):
        try: srv = socket.create_server(("0.0.0.0", s.port))
        except OSError as e: print(f"port {s.port}: this computer does not allow it ({e.strerror}), use another port", flush=True); return
        srv.settimeout(1)
        while time.time() < end:
            try: c, a = srv.accept()
            except TimeoutError: continue
            s.connects += 1; s.conn.append(time.time()); s.reset(); c.settimeout(1); print(f"port {s.port}: connected from {a[0]}", flush=True)
            while time.time() < end:
                try: d = c.recv(65536)
                except TimeoutError: continue
                except OSError: break
                if not d: break
                s.feed(d)
            c.close()
    def mux_buffer(s, size, start):                         # the mux takes one frame every 24 ms
        level, pre, empty, over, lo, hi, k, t, run = 0, True, 0, 0, 999, 0, 0, s.first, 0
        while t < s.last:
            while k < len(s.times) and s.times[k] <= t: level += 1; k += 1
            if pre: pre = level < start
            if not pre:
                if not level: empty += 1; pre = True
                else:
                    level -= 1; run += 1
                    if run > 50: lo, hi = min(lo, level), max(hi, level)
                    if level > size: over += 1; level = start
            t += 0.024
        return f"level {lo}..{hi} of {size} frames, ran empty {empty}, overflowed {over}"
    def report(s):
        print(f"\nport {s.port}: {s.frames} frames, {s.sf} good superframes, connects {s.connects}, errors: {s.err or 'none'}")
        if s.frames < 2: return
        t = s.last - s.first
        print(f"  {s.size} bytes per frame = {s.size // 3} kbit/s subchannel | {s.frames / max(t, .1) * .024 * 100:.2f}% of real time | longest pause {s.gap * 1000:.0f} ms")
        print(f"  peak L/R {s.peak} | {s.version}")
        for b in ((40, 20), (320, 160)): print(f"  mux buffer: {s.mux_buffer(*b)}")
        late = [(x - s.first - i * .024, x - s.first) for i, x in enumerate(s.times)]
        print("  latest arrivals: " + ", ".join(f"{l * 1000:.0f} ms at {a:.1f} s" for l, a in sorted(late, reverse=True)[:25:6]))

if __name__ == "__main__":
    a = [int(x) for x in sys.argv[1:]]
    ports = [Port(p) for p in (a[1:] or [9001, 9002])]
    end = time.time() + (a[0] if a else 60)
    th = [threading.Thread(target=p.serve, args=(end,)) for p in ports]
    [x.start() for x in th]; [x.join() for x in th]
    [p.report() for p in ports]
