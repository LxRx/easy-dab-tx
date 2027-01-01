"""Checks the output of a running ODR-DabMux. Run it on the Pi, next to edi_test.py:
    python3 ensemble_test.py [seconds]        (default 60)
Reads the ensemble from EDI/TCP port 13000 and checks packet CRCs, counters, FIC CRCs, labels and every
DAB+ superframe of every subchannel. Also reads the input buffer levels from the management port 12720."""
import json, socket, struct, sys, threading, time
from edi_test import crc, tags, superframe_error

def stats(port=12720):                                      # minimal ZeroMQ request, so that no extra package is needed
    s = socket.create_connection(("127.0.0.1", port), 3); f = s.makefile("rb")
    s.sendall(b"\xff" + bytes(8) + b"\x7f\x03\x00" + b"NULL".ljust(20, b"\0") + bytes(32)); f.read(64)
    b = b"\x05READY\x0bSocket-Type\0\0\0\x03REQ\x08Identity\0\0\0\0"
    s.sendall(bytes([4, len(b)]) + b)
    def frame():
        fl = f.read(1)[0]; n = struct.unpack(">Q", f.read(8))[0] if fl & 2 else f.read(1)[0]
        return fl, f.read(n)
    frame(); s.sendall(b"\x01\0\0\x06values")
    fl, d = frame()
    while fl & 1: fl, d = frame()
    s.close(); return json.loads(d)["values"]

T = float(sys.argv[1]) if len(sys.argv) > 1 else 60
end, err, labels, streams, fills = time.time() + T, {}, {}, {}, {}
def bad(w): err[w] = err.get(w, 0) + 1
def poll():
    while time.time() < end:
        try:
            for k, v in stats().items():
                i = v["inputstat"]; fills.setdefault(k, []).append((i["min_fill"], i["max_fill"], i["num_underruns"], i["num_overruns"], i.get("state")))
        except Exception as e: bad("statistics: " + repr(e)); return
        time.sleep(2)
def fic(d):
    for i in range(0, 96, 32):
        fib = d[i:i + 32]
        if crc(fib[:30]) != struct.unpack(">H", fib[30:])[0]: bad("FIC CRC"); continue
        p = 0
        while p < 30 and fib[p] != 0xFF:
            t, n = fib[p] >> 5, fib[p] & 31; b = fib[p + 1:p + 1 + n]; p += 1 + n
            if t == 1 and len(b) == 21 and b[0] & 7 in (0, 1): labels[f"{b[1] << 8 | b[2]:04x}"] = b[3:19].decode("latin1").strip()
def stream(n, d):
    st = streams.setdefault(n, {"parts": [], "good": 0, "empty": 0, "bad": {}, "synced": False, "log": []})
    st["parts"].append(d[3:]); st["size"] = len(d) - 3
    if len(st["parts"]) < 5: return
    sf = b"".join(st["parts"]); e = superframe_error(sf)
    if not e: st["good"] += 1; st["parts"] = []; st["synced"] = True; return
    st["parts"].pop(0)                                      # search again, one frame later
    if not any(d[3:]): st["empty"] += 1
    elif st["synced"]: st["bad"][e] = st["bad"].get(e, 0) + 1
    if st["synced"] and len(st["log"]) < 5: st["log"].append(round(time.time() - t0, 1))
threading.Thread(target=poll, daemon=True).start()
s = socket.create_connection(("127.0.0.1", 13000), 5); s.settimeout(3)
buf, frames, last, seq, t0 = b"", 0, None, None, time.time()
while time.time() < end:
    try: d = s.recv(65536)
    except TimeoutError: bad("no data for 3 s"); break
    if not d: bad("connection closed"); break
    buf += d
    while len(buf) >= 10:
        if buf[:2] != b"AF": bad("AF sync"); buf = buf[1:]; continue
        n = struct.unpack(">I", buf[2:6])[0] + 12
        if len(buf) < n: break
        p, buf = buf[:n], buf[n:]
        if crc(p[:-2]) != struct.unpack(">H", p[-2:])[0]: bad("AF CRC"); continue
        t = tags(p[10:-2]); h = t[b"deti"]; frames += 1
        c = (h[0] & 31) * 250 + h[1]
        if last is not None and c != (last + 1) % 5000: bad("frame counter")
        last = c
        if h[0] & 0x40: fic(h[14 if h[0] & 0x80 else 6:][:96])
        else: bad("no FIC")
        for k, v in t.items():
            if k[:3] == b"est": stream(k[3], v)
el = time.time() - t0
print(f"ensemble: {frames} frames in {el:.1f} s = {frames * 2.4 / el:.2f}% of real time, errors: {err or 'none'}\nlabels: {labels}")
for n, st in sorted(streams.items()):
    print(f"stream {n}: {st['size']} bytes per frame, good superframes {st['good']}, empty frames {st['empty']}, bad {st['bad'] or 'none'}, first breaks at {st['log'] or '-'} s")
for k, v in sorted(fills.items()):
    print(f"input {k}: buffer {min(x[0] for x in v)}..{max(x[1] for x in v)}, underruns {v[0][2]} -> {v[-1][2]}, overruns {v[0][3]} -> {v[-1][3]}, state {v[-1][4]}")
