"""Synthesise snow footstep crunches: SNOW_WALK_01..16 and SNOW_RUN_01..12 (44.1 kHz mono 16-bit WAV).

A step is a heel burst then a toe roll, each a stream of short resonant noise grains (snow crystals
breaking) over a soft low thump. Seeded, so every run gives the same files.
    python tools/gen_snow_steps.py <out_dir>
"""
import math
import sys
import wave
from pathlib import Path

import numpy as np

RATE = 44100


def resonate(x, freq, q):
    r = math.exp(-math.pi * freq / (q * RATE))
    c1, c2 = 2.0 * r * math.cos(2.0 * math.pi * freq / RATE), -r * r
    y = np.zeros_like(x)
    y1 = y2 = 0.0
    for n, v in enumerate(x):
        y0 = v + c1 * y1 + c2 * y2
        y[n] = y0
        y2, y1 = y1, y0
    return y * (1.0 - r)


def one_pole_lp(x, cutoff):
    a = math.exp(-2.0 * math.pi * cutoff / RATE)
    y = np.zeros_like(x)
    acc = 0.0
    for n, v in enumerate(x):
        acc = (1.0 - a) * v + a * acc
        y[n] = acc
    return y


def burst(rng, out, start, length, density, gain, bright):
    """Grains in [start, start + length): density grains/s, rising then falling."""
    t = start
    end = start + length
    while True:
        t += rng.exponential(1.0 / density)
        if t >= end:
            break
        phase = (t - start) / length
        env = math.sin(math.pi * min(phase * 1.4, 1.0)) ** 0.7
        n = int(rng.uniform(0.0006, 0.0035) * RATE)
        grain = rng.standard_normal(n) * np.exp(-np.linspace(0.0, rng.uniform(4.0, 9.0), n))
        grain = resonate(grain, rng.uniform(1400.0, 5200.0) * bright, rng.uniform(1.5, 4.0))
        amp = gain * env * rng.lognormal(0.0, 0.6)
        i = int(t * RATE)
        seg = out[i:i + n]
        seg += amp * grain[:len(seg)]


def step(rng, run):
    dur = rng.uniform(0.17, 0.23) if run else rng.uniform(0.28, 0.38)
    out = np.zeros(int((dur + 0.08) * RATE))
    bright = rng.uniform(0.85, 1.15)
    heel = dur * rng.uniform(0.30, 0.40)
    burst(rng, out, 0.004, heel, rng.uniform(380.0, 520.0) * (1.3 if run else 1.0), 1.0, bright)
    toe_at = heel * rng.uniform(0.7, 0.95)
    burst(rng, out, toe_at, dur - toe_at, rng.uniform(220.0, 360.0), rng.uniform(0.55, 0.8), bright * 1.08)
    # Compressed snow under the sole: a short low thump at the heel
    thump_n = int(0.06 * RATE)
    thump = one_pole_lp(rng.standard_normal(thump_n), rng.uniform(120.0, 220.0))
    thump *= np.exp(-np.linspace(0.0, 6.0, thump_n)) * rng.uniform(4.0, 7.0)
    out[:thump_n] += thump
    # Gentle high-pass (remove DC / rumble), soft limiting (sparse grains have little loudness for their peak),
    # fades, then every file to the same loudest-50 ms level (-16 dB, about Gothic's stone steps), peaks at most -1 dBFS
    out = out - one_pole_lp(out, 60.0)
    out = np.tanh(1.0 * out / (np.max(np.abs(out)) or 1.0))
    fade = int(0.004 * RATE)
    out[:fade] *= np.linspace(0.0, 1.0, fade)
    out[-fade * 6:] *= np.linspace(1.0, 0.0, fade * 6)
    win = int(0.05 * RATE)
    for _ in range(8):   # peaky files: limit harder until the level fits under the peak
        out /= np.max(np.abs(out)) or 1.0
        loud = math.sqrt(max(np.max(np.convolve(out * out, np.ones(win) / win, "valid")), 1e-12))
        if 10 ** (-16.0 / 20.0) / loud <= 10 ** (-1.0 / 20.0):
            break
        out = np.tanh(1.6 * out)
    gain = min(10 ** (-16.0 / 20.0) / loud, 10 ** (-1.0 / 20.0))
    return out * gain * rng.uniform(0.9, 1.0)


def write(path, data):
    pcm = np.clip(data * 32767.0, -32768, 32767).astype("<i2")
    with wave.open(str(path), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(RATE)
        w.writeframes(pcm.tobytes())


def main():
    out_dir = Path(sys.argv[1] if len(sys.argv) > 1 else "snow_steps")
    out_dir.mkdir(parents=True, exist_ok=True)
    rng = np.random.default_rng(20261220)
    for name, count, run in (("SNOW_WALK", 16, False), ("SNOW_RUN", 12, True)):
        for i in range(1, count + 1):
            write(out_dir / f"{name}_{i:02d}.WAV", step(rng, run))
    print(f"wrote 28 files to {out_dir}")


if __name__ == "__main__":
    main()
