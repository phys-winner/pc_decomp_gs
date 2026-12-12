"""Build tools/audio_mix_selftest.c with the production mixer for ARM64 and ARM32 and run it on a device."""
import argparse
import os
from pathlib import Path
import subprocess

from android_tools import ADB, CLANG
from build_android import ARM32_FLAGS

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", default=os.environ.get("ANDROID_SERIAL", "6C7F3A49"))
    parser.add_argument("--abi", choices=("arm64", "arm32", "both"), default="both")
    args = parser.parse_args()
    out = ROOT / "build/selftest"
    out.mkdir(parents=True, exist_ok=True)
    targets = [("arm64", "aarch64-linux-android24", []), ("arm32", "armv7a-linux-androideabi24", ARM32_FLAGS)]
    for abi, target, flags in targets:
        if args.abi not in (abi, "both"):
            continue
        executable = out / ("audio-mix-selftest-" + abi)
        subprocess.run([str(CLANG), "--target=" + target, *flags, "-O2", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                        "-fno-strict-aliasing", "-fwrapv", "-Iapp/native/host",
                        "tools/audio_mix_selftest.c", "app/native/host/audio_mix.c", "-lm", "-o", str(executable)],
                       cwd=ROOT, check=True)
        remote = "/data/local/tmp/" + executable.name
        subprocess.run([str(ADB), "-s", args.serial, "push", str(executable), remote], check=True,
                       stdout=subprocess.DEVNULL)
        print(f"== {abi}", flush=True)
        subprocess.run([str(ADB), "-s", args.serial, "shell", f"chmod 755 {remote} && {remote}"], check=True)


if __name__ == "__main__":
    main()
