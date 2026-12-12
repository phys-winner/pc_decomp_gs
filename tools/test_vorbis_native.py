"""Build tools/vorbis_native_selftest.c with the production decoder for ARM64 and ARM32 and run it on a device.

Vectors come from tools/make_vorbis_vectors.py (default build/selftest/vorbis).
"""
import argparse
import os
from pathlib import Path
import subprocess

from android_tools import ADB, CLANG
from build_android import ARM32_FLAGS

ROOT = Path(__file__).resolve().parents[1]
REMOTE_VECTORS = "/data/local/tmp/vorbis-vectors"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", default=os.environ.get("ANDROID_SERIAL", "6C7F3A49"))
    parser.add_argument("--abi", choices=("arm64", "arm32", "both"), default="both")
    parser.add_argument("--vectors", default=str(ROOT / "build/selftest/vorbis"))
    args = parser.parse_args()
    vectors = Path(args.vectors)
    names = sorted(p.name for p in vectors.glob("*") if p.suffix in (".ogg", ".f32", ".txt"))
    if len(names) < 6:
        raise SystemExit(f"missing vectors in {vectors}: run tools/make_vorbis_vectors.py")
    adb = [str(ADB), "-s", args.serial]
    subprocess.run([*adb, "shell", f"mkdir -p {REMOTE_VECTORS}"], check=True)
    for name in names:
        subprocess.run([*adb, "push", str(vectors / name), f"{REMOTE_VECTORS}/{name}"], check=True,
                       stdout=subprocess.DEVNULL)
    out = ROOT / "build/selftest"
    targets = [("arm64", "aarch64-linux-android24", []), ("arm32", "armv7a-linux-androideabi24", ARM32_FLAGS)]
    for abi, target, flags in targets:
        if args.abi not in (abi, "both"):
            continue
        executable = out / ("vorbis-native-selftest-" + abi)
        subprocess.run([str(CLANG), "--target=" + target, *flags, "-O2", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                        "-fno-strict-aliasing", "-fwrapv", "-Iapp/native/host",
                        "tools/vorbis_native_selftest.c", "app/native/host/vorbis_native.c", "-lm", "-o",
                        str(executable)], cwd=ROOT, check=True)
        remote = "/data/local/tmp/" + executable.name
        subprocess.run([*adb, "push", str(executable), remote], check=True, stdout=subprocess.DEVNULL)
        print(f"== {abi}", flush=True)
        subprocess.run([*adb, "shell", f"chmod 755 {remote} && {remote} {REMOTE_VECTORS}"], check=True)


if __name__ == "__main__":
    main()
