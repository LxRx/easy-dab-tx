"""Independent DAB receiver for IQ files: demodulates, decodes and checks everything back to the DAB+ audio frames.
    python iq_test.py file.iq [complexf|s16|s8]        needs numpy; Mode I, 2.048 MS/s, sub-channels EEP 3-A
Checks: frame timing, null symbol, spectrum, modulation quality (MER), FIC CRCs, labels, every DAB+ superframe."""
import sys
import numpy as np
from edi_test import crc, superframe_error

FS, TF, TNULL, TS, TG = 2048000, 196608, 2656, 2552, 504
fmt = sys.argv[2] if len(sys.argv) > 2 else "complexf"
raw = np.fromfile(sys.argv[1], dtype={"complexf": "<f4", "s16": "<i2", "s8": "i1"}[fmt]).astype("f4")
x = raw[: len(raw) // 2 * 2].view("c8"); del raw
print(f"{len(x) / FS:.2f} s of signal")

# ---- spectrum and level
n = len(x) // 8192; w = np.hanning(8192).astype("f4")
psd = np.mean([np.abs(np.fft.fftshift(np.fft.fft(x[i * 8192:(i + 1) * 8192] * w))) ** 2 for i in range(0, n, max(1, n // 400))], axis=0)
f = (np.arange(8192) - 4096) * FS / 8192e3; inb = psd[np.abs(f) < 750].mean()
print("spectrum relative to the signal: " + ", ".join(f"{k} kHz {10 * np.log10(psd[np.abs(np.abs(f) - k) < 5].mean() / inb + 1e-12):.1f} dB" for k in (760, 800, 850, 970, 1000)))
peak = np.abs(np.concatenate([x.real, x.imag])).max(); rms = np.sqrt(np.mean(np.abs(x) ** 2))
print(f"peak value {peak:.4g}, RMS {rms:.4g}, peak to average {20 * np.log10(np.abs(x).max() / rms):.1f} dB")

# ---- frame start: the null symbol is the quietest stretch
p = np.abs(x[:2 * TF + TNULL]) ** 2; c = np.cumsum(np.r_[0, p]); e = c[TNULL:] - c[:-TNULL]
start = int(np.argmin(e[:TF])) + TNULL
def guard(s): return abs(np.vdot(x[s:s + TG], x[s + 2048:s + 2048 + TG]))     # finer: the guard interval repeats the symbol's end
start += max(range(-60, 61), key=lambda d: sum(guard(start + d + l * TS) for l in range(1, 30)))
frames = (len(x) - start) // TF
if frames * TF + start > len(x) - TS: frames -= 1
nul = np.mean([np.mean(np.abs(x[start + i * TF - TNULL + 200:start + i * TF - 200]) ** 2) for i in range(1, frames)])
print(f"{frames} frames, null symbol {10 * np.log10(nul / rms ** 2 + 1e-12):.1f} dB")

# ---- OFDM: differential QPSK, frequency de-interleaving
pi = [0]
for i in range(2047): pi.append((13 * pi[-1] + 511) % 2048)
car = np.array([d for d in pi if 256 <= d <= 1792 and d != 1024]) - 1024
bits = np.empty((frames, 75, 3072), "f4"); err = pw = 0.0
for i in range(frames):
    s = start + i * TF + np.arange(76)[:, None] * TS + 480 + np.arange(2048)      # a little inside the guard interval
    z = np.fft.fft(x[s], axis=1)[:, car % 2048]
    y = z[1:] * np.conj(z[:-1]); y /= np.abs(y).mean()
    ideal = (np.sign(y.real) + 1j * np.sign(y.imag)) * np.mean(np.abs(y.real) + np.abs(y.imag)) / 2
    err += np.mean(np.abs(y - ideal) ** 2); pw += np.mean(np.abs(ideal) ** 2)
    bits[i, :, :1536] = y.real; bits[i, :, 1536:] = y.imag                      # positive = 0
print(f"modulation quality after differential decoding: {10 * np.log10(pw / err):.1f} dB")

# ---- channel decoding
PAR = np.array([bin(i).count("1") & 1 for i in range(128)])
OUT = np.array([[1 - 2 * PAR[r & g] for g in (0o133, 0o171, 0o145, 0o133)] for r in range(128)], "f4")   # register: newest bit first
PREV = np.array([[(s << 1) & 63 | b for b in (0, 1)] for s in range(64)]); REG = np.arange(64)[:, None] << 1 | np.array([0, 1])
def viterbi(soft):                                          # (blocks, steps, 4) -> bits; the code starts and ends in state 0
    B, N, _ = soft.shape; m = np.full((B, 64), -1e9, "f4"); m[:, 0] = 0; dec = np.empty((N, B, 64), bool)
    for t in range(N):
        cand = m[:, PREV] + (soft[:, t] @ OUT.T)[:, REG]
        dec[t] = cand[..., 1] > cand[..., 0]; m = cand.max(-1)
    s = np.zeros(B, int); out = np.empty((B, N), "u1"); a = np.arange(B)
    for t in range(N - 1, -1, -1): out[:, t] = s >> 5; s = (s << 1) & 63 | dec[t, a, s]
    return out
def PI(i):
    v = np.zeros((8, 4), bool); v[:, 0] = True
    for k in range(i): v[[0, 4, 2, 6, 1, 5, 3, 7][k % 8], 1 + k // 8] = True
    return v.ravel()
def mask(*parts): return np.concatenate([np.tile(PI(i), 4 * n) for n, i in parts] + [np.tile([True, True, False, False], 6)])
def decode(soft, mk):                                       # depuncture, Viterbi, energy dispersal, pack
    full = np.zeros((len(soft), len(mk)), "f4"); full[:, mk] = soft
    b = viterbi(full.reshape(len(soft), -1, 4))[:, :-6]; r = [1] * 9; prbs = []
    for _ in range(b.shape[1]): v = r[8] ^ r[4]; prbs.append(v); r = [v] + r[:8]
    return np.packbits(b ^ np.array(prbs, "u1"), axis=1)
fibs = bad = 0; labels = {}
for d in decode(bits[:, :3].reshape(-1, 2304), mask((21, 16), (3, 15))):
    for q in (d[:32], d[32:64], d[64:]):
        q = q.tobytes(); fibs += 1
        if crc(q[:30]) != int.from_bytes(q[30:], "big"): bad += 1; continue
        o = 0
        while o < 30 and q[o] != 0xFF:
            t, n = q[o] >> 5, q[o] & 31; b = q[o + 1:o + 1 + n]; o += 1 + n
            if t == 1 and len(b) == 21 and b[0] & 7 in (0, 1): labels[f"{b[1] << 8 | b[2]:04x}"] = b[3:19].decode("latin1").strip()
print(f"FIC: {fibs} blocks, {bad} with CRC errors, labels {labels}")
cif = bits[:, 3:].reshape(-1, 55296); DL = np.array([0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15])
for k in range(2):                                          # two sub-channels of 96 CU, as in dab-v3.mux
    sub = cif[:, k * 6144:(k + 1) * 6144]; N = len(sub) - 15
    de = np.stack([sub[DL[i % 16]:DL[i % 16] + N, i] for i in range(6144)], axis=1)
    data = decode(de, mask((93, 8), (3, 7))); good = lost = 0; at = 0; first = None
    while at + 5 <= N:
        e = superframe_error(data[at:at + 5].tobytes())
        if e: lost += first is not None; at += 1
        else: good += 1; first = at if first is None else first; at += 5
    print(f"audio {k + 1}: {N} frames of 24 ms, good superframes {good}, frames lost after the first good one {lost}")
