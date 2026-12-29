"""Tests for make_sfz.py on synthetic audio; no Roland files needed."""
import contextlib, io, re, sys, tempfile, unittest, wave
from pathlib import Path
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
import make_sfz as m

SR = m.SR

def write24(path, x):
    v = np.round(np.clip(x, -1, 1) * (2**23 - 1)).astype("<i4")
    with wave.open(str(path), "wb") as w:
        w.setnchannels(2); w.setsampwidth(3); w.setframerate(SR)
        w.writeframes(v.reshape(-1, 1).view(np.uint8)[:, :3].tobytes())

def tone(freq=220.0, decay=None, level=0.25):
    """4 s held plus 2 s release, fading out over 0.2 s after key-up."""
    t = np.arange(6 * SR) / SR
    env = np.clip(1 - (t - 4.0) / 0.2, 0, 1)
    if decay:
        env = env * np.exp(-t / decay)
    s = level * np.sin(2 * np.pi * freq * t) * env
    return np.stack([s, s], axis=1)

class MakeSfz(unittest.TestCase):
    def build(self, notes, name="Test"):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        src, dst = Path(tmp.name, "raw"), Path(tmp.name, "out")
        (src / "001").mkdir(parents=True)
        (src / "001" / "name.txt").write_text(name)
        for k, x in notes.items():
            write24(src / "001" / f"{k:03}.wav", x)
        with contextlib.redirect_stdout(io.StringIO()):
            m.main(str(src), str(dst))
        found = list(dst.glob("*/*.sfz"))
        if not found:
            return None, {}
        regions = {}
        for line in found[0].read_text().splitlines():
            if line.startswith("<region>"):
                d = dict(re.findall(r"(\w+)=(\S+)", line))
                regions[int(d["pitch_keycenter"])] = d
        return found[0].parent, regions

    def assert_covers_keyboard(self, regions):
        keys = []
        for d in regions.values():
            keys += range(int(d["lokey"]), int(d["hikey"]) + 1)
        self.assertEqual(sorted(keys), list(range(128)))

    def test_zones_cover_keyboard_once(self):
        _, r = self.build({36: tone(), 40: tone(), 44: tone()})
        self.assert_covers_keyboard(r)

    def test_silent_note_leaves_no_gap(self):
        _, r = self.build({36: tone(), 40: tone(level=0), 44: tone()})
        self.assertEqual(sorted(r), [36, 44])
        self.assert_covers_keyboard(r)

    def test_sustained_note_loops_without_a_jump(self):
        out, r = self.build({60: tone(261.6)})
        d = r[60]
        self.assertEqual(d["loop_mode"], "loop_continuous")
        with wave.open(str(out / d["sample"])) as w:
            x = np.frombuffer(w.readframes(w.getnframes()), "<i2").reshape(-1, 2) / 32767
        a, b = int(d["loop_start"]), int(d["loop_end"])
        normal = np.abs(np.diff(x[a:b, 0])).max()
        self.assertLessEqual(abs(x[a, 0] - x[b, 0]), 1.5 * normal)

    def test_decaying_note_is_not_looped(self):
        _, r = self.build({60: tone(decay=0.5)})
        self.assertEqual(r[60]["loop_mode"], "no_loop")

    def test_release_time_follows_the_recording(self):
        _, r = self.build({60: tone()})
        self.assertTrue(0.1 <= float(r[60]["ampeg_release"]) <= 0.3)

    def test_silent_patch_is_skipped(self):
        out, _ = self.build({60: tone(level=0)})
        self.assertIsNone(out)

    def test_name_is_made_safe_for_a_path(self):
        out, _ = self.build({60: tone()}, name="Raw'N/Beasty")
        self.assertEqual(out.name, "001 RawNBeasty")

if __name__ == "__main__":
    unittest.main()
