#!/usr/bin/env python3
"""Turn render_notes output into SFZ instruments for Schwung's Multisampler.
usage: make_sfz.py <raw-dir> <out-dir>     (needs numpy)"""
import os, re, sys, wave
from pathlib import Path
import numpy as np

SR, HOLD = 44100, 4.0
LOOP_START, LOOP_END, XFADE = int(2.0 * SR), int(3.8 * SR), int(0.5 * SR)

def read(path):
    with wave.open(path) as w:
        b = np.frombuffer(w.readframes(w.getnframes()), np.uint8).reshape(-1, 3).astype(np.int32)
    v = b[:, 0] | b[:, 1] << 8 | b[:, 2] << 16
    v = np.where(v >= 1 << 23, v - (1 << 24), v)
    return v.reshape(-1, 2).astype(np.float64) / (1 << 23)

def write(path, x):
    with wave.open(path, "wb") as w:
        w.setnchannels(2); w.setsampwidth(2); w.setframerate(SR)
        w.writeframes(np.round(np.clip(x, -1, 1) * 32767).astype("<i2").tobytes())

def rms(x):
    return float(np.sqrt(np.mean(x ** 2))) if len(x) else 0.0

def main(src, dst):
    for pid in sorted(os.listdir(src)):
        d = os.path.join(src, pid)
        name = re.sub(r"[^A-Za-z0-9 _-]", "", Path(d, "name.txt").read_text()).strip() or "patch"
        notes = {int(f[:-4]): read(os.path.join(d, f)) for f in os.listdir(d) if f.endswith(".wav")}
        peak = max(np.abs(x).max() for x in notes.values())
        if peak < 1e-4:
            print(f"{pid} {name}: silent, skipped"); continue
        gain = 0.89 / peak
        out = os.path.join(dst, f"{pid} {name}")
        os.makedirs(os.path.join(out, "samples"), exist_ok=True)
        keys = sorted(k for k in notes if np.abs(notes[k] * gain).max() >= 1e-3)
        regions, looped = [], 0
        for i, k in enumerate(keys):
            x = notes[k] * gain
            held_end = int(HOLD * SR)
            block = SR // 20
            loud = max(rms(x[j:j + block]) for j in range(0, held_end, block))
            sustained = rms(x[int(3.0 * SR):held_end]) > 0.1 * loud
            # Release time: how long after key-up the level takes to fall 40 dB.
            ref = rms(x[held_end - 4 * block:held_end]) or loud
            rel = next((j / SR for j in range(0, len(x) - held_end, block)
                        if rms(x[held_end + j:held_end + j + block]) < 0.01 * ref), 2.0)
            opts = f"ampeg_release={max(rel, 0.02):.2f}"
            if sustained:
                # Bake an equal-power crossfade so the loop point is seamless in any player.
                t = np.linspace(0, np.pi / 2, XFADE)[:, None]
                x[LOOP_END - XFADE:LOOP_END] = (x[LOOP_END - XFADE:LOOP_END] * np.cos(t)
                                                + x[LOOP_START - XFADE:LOOP_START] * np.sin(t))
                x = x[:LOOP_END + 64]
                opts += f" loop_mode=loop_continuous loop_start={LOOP_START} loop_end={LOOP_END - 1}"
                looped += 1
            else:
                live = np.nonzero(np.abs(x).max(axis=1) > 3e-4)[0]
                x = x[:live[-1] + 1] if len(live) else x
                opts += " loop_mode=no_loop"
            write(os.path.join(out, "samples", f"{k:03}.wav"), x)
            lo = 0 if i == 0 else (keys[i - 1] + k) // 2 + 1
            hi = 127 if i == len(keys) - 1 else (k + keys[i + 1]) // 2
            regions.append(f"<region> sample=samples/{k:03}.wav lokey={lo} hikey={hi} pitch_keycenter={k} {opts}")
        with open(os.path.join(out, f"{name}.sfz"), "w") as f:
            f.write("<group> amp_veltrack=70\n" + "\n".join(regions) + "\n")
        print(f"{pid} {name}: {len(regions)} zones, {looped} looped")

if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
