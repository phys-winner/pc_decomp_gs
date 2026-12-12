"""Write the Ogg Vorbis test vectors for tools/vorbis_native_selftest.c.

Needs numpy and soundfile (libsndfile with libvorbis). Each vector <name> gets
<name>.ogg (libvorbis encode), <name>.f32 (libvorbis float decode of that
.ogg, interleaved) and <name>.txt ("rate channels frames").
"""
import argparse
from pathlib import Path

import numpy as np
import soundfile as sf

ROOT = Path(__file__).resolve().parents[1]


def signal(rate, seconds, channels, seed):
    t = np.arange(int(rate * seconds)) / rate
    rng = np.random.default_rng(seed)
    am = 0.6 + 0.4 * np.sin(2 * np.pi * 0.7 * t)
    left = am * (0.22 * np.sin(2 * np.pi * 220 * t) + 0.12 * np.sin(2 * np.pi * 1000 * t)
                 + 0.06 * np.sin(2 * np.pi * min(5000, rate / 5) * t))
    top = min(15000, rate * 0.45)
    phase = 2 * np.pi * (100 * t + (top - 100) * t * t / (2 * seconds))
    bursts = (np.sin(2 * np.pi * 1.3 * t) > 0.8) * rng.normal(0, 0.08, t.size)
    right = 0.3 * np.sin(phase) + bursts
    data = np.stack([left, right], axis=1) if channels == 2 else (0.5 * (left + right))[:, None]
    return data.astype(np.float32)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", default=str(ROOT / "build/selftest/vorbis"))
    args = parser.parse_args()
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    for name, rate, seconds, channels, seed in (("st44", 44100, 12.0, 2, 1), ("mono22", 22050, 3.0, 1, 2)):
        path = out / (name + ".ogg")
        sf.write(str(path), signal(rate, seconds, channels, seed), rate, format="OGG", subtype="VORBIS")
        decoded, decoded_rate = sf.read(str(path), dtype="float32", always_2d=True)
        assert decoded_rate == rate and decoded.shape[1] == channels
        decoded.astype("<f4").tofile(out / (name + ".f32"))
        (out / (name + ".txt")).write_text(f"{rate} {channels} {decoded.shape[0]}\n")
        print(f"{name}: {path.stat().st_size} bytes, {decoded.shape[0]} frames, peak {np.abs(decoded).max():.3f}")


if __name__ == "__main__":
    main()
