#!/usr/bin/env python3
"""Stage a fresh PCSX2 or USB validation suite using synthetic fixtures."""

import argparse
import hashlib
import json
import math
from pathlib import Path
import shutil
import struct
import subprocess
import wave

from PIL import Image
from pack_texture_pages import pack_archive

ROOT = Path(__file__).resolve().parents[1]
TESTS = ROOT / "tests/pcsx2/runtime_improvements"


def tone(path, frequency):
    rate = 22050
    with wave.open(str(path), "wb") as audio:
        audio.setparams((1, 2, rate, 0, "NONE", "not compressed"))
        pcm = (int(3000 * math.sin(2 * math.pi * frequency * i / rate)) for i in range(2 * rate))
        audio.writeframes(b"".join(struct.pack("<h", sample) for sample in pcm))


def page(path, bpp):
    image = Image.new("P", (512, 512))
    image.putpalette([channel for i in range(1 << bpp)
                      for channel in (i * 53 % 256, i * 91 % 256, i * 139 % 256)])
    image.frombytes(bytes((x // 64 + y // 64) for y in range(512) for x in range(512)))
    image.save(path, bits=bpp)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--runtime", required=True, choices=("native", "quickjs"))
    parser.add_argument("--target", required=True, choices=("pcsx2", "ps2"))
    parser.add_argument("--media", choices=("hostfs", "usb", "iso", "optical"))
    parser.add_argument("--model", help="PS2 model or PCSX2 version")
    parser.add_argument("--disc-lock", action="store_true", help="enable the optical A/B coordination")
    parser.add_argument("--pad-parallel", action="store_true", help="load and upload SFX while padman negotiates")
    parser.add_argument("--pad-expected", choices=("any", "ready", "absent"), default="any")
    parser.add_argument("--iop-reset", action="store_true", help="exercise reset and SFX re-upload in native test")
    parser.add_argument("--log-path", default="improvements.log", help="path writable on the target")
    parser.add_argument("--iso", type=Path, help="also create a bootable homebrew disc image with xorriso")
    args = parser.parse_args()
    if (args.disc_lock or args.pad_parallel or args.iop_reset or args.iso) and args.runtime != "native":
        parser.error("disc, pad overlap and reset tests require the native suite")
    if args.iso and (args.iso.exists() or args.iso.resolve().is_relative_to(args.out.resolve())):
        parser.error("--iso must be a new file outside the package directory")
    if args.iso and args.media not in ("iso", "optical"):
        parser.error("--iso requires --media iso or --media optical")
    if "\n" in args.log_path or "\r" in args.log_path:
        parser.error("--log-path must fit on one line")
    binary = args.elf.read_bytes()
    if binary[:6] != b"\x7fELF\x01\x01" or binary[18:20] != b"\x08\x00":
        parser.error("--elf must be a little-endian MIPS ELF")
    try:
        args.out.mkdir(parents=True)
    except FileExistsError:
        parser.error("--out already exists")
    (args.out / "athena.elf").write_bytes(binary)
    config = "audsrv = true\n"
    if args.runtime == "quickjs":
        config += 'default_script = "reload.js"\n'
        for script in ("quickjs.js", "reload.js"):
            shutil.copyfile(TESTS / script, args.out / script)
    (args.out / "athena.ini").write_text(config)

    tone(args.out / "tone.wav", 440)
    tone(args.out / "loop.wav", 660)
    subprocess.run(["ffmpeg", "-v", "error", "-nostdin", "-i", str(args.out / "loop.wav"),
                    "-c:a", "libvorbis", "-fflags", "+bitexact", "-flags:a", "+bitexact",
                    "-serial_offset", "101", str(args.out / "loop.ogg")], check=True)
    expected = {"any": 0, "ready": 1, "absent": 2}[args.pad_expected]
    (args.out / "flags.txt").write_text(
        f"{int(args.disc_lock)} {int(args.iop_reset)} {int(args.pad_parallel)} {expected}\n"
        f"{args.log_path}\n")
    if args.runtime == "native":
        files = [args.out / f"page{bpp}.png" for bpp in (8, 4)]
        for path, bpp in zip(files, (8, 4)):
            page(path, bpp)
        pack_archive(args.out / "pages.pak", files)
        adpcm = bytearray(32)
        adpcm[:13] = b"APCM\x01\x01\0\0\0\x10\0\0\x1c"
        adpcm[17] = 1
        (args.out / "pad.adp").write_bytes(adpcm)
        (args.out / "sound.pak").write_bytes(b"PACK" + adpcm + b"TAIL")

    commit = subprocess.check_output(["git", "-C", ROOT, "rev-parse", "HEAD"], text=True).strip()
    source_changes = subprocess.check_output(
        ["git", "-C", ROOT, "status", "--porcelain", "--", "src", "Makefile"], text=True)
    manifest = {
        "commit": commit,
        "sourceDirty": bool(source_changes.strip()),
        "target": args.target,
        "runtime": args.runtime,
        "media": args.media or ("usb" if args.target == "ps2" else "hostfs"),
        "model": args.model,
        "elfSha256": hashlib.sha256(binary).hexdigest(),
        "discLock": args.disc_lock,
        "iopReset": args.iop_reset,
        "padParallel": args.pad_parallel,
        "padExpected": args.pad_expected,
    }
    (args.out / "validation.json").write_text(json.dumps(manifest, indent=2) + "\n")
    if args.iso:
        (args.out / "SYSTEM.CNF").write_text("BOOT2 = cdrom0:\\athena.elf;1\nVER = 1.00\nVMODE = NTSC\n")
        subprocess.run(["xorriso", "-as", "mkisofs", "-quiet", "-iso-level", "3", "-allow-lowercase",
                        "-full-iso9660-filenames", "-V", "ATHENAVAL", "-o", str(args.iso),
                        str(args.out)], check=True)


if __name__ == "__main__":
    main()
