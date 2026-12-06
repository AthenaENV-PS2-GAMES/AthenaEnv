#!/usr/bin/env python3
"""Stage the local Chaos Faction 2 port's Zone 3 tour for an A/B comparison."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess


def prepare_ogg(audio):
    tracks = sorted(path for path in audio.glob("m*.wav") if path.stem[1:].isdigit())
    if not tracks:
        raise ValueError("no m<id>.wav tracks found in the supplied port assets")
    for index, track in enumerate(tracks, 1):
        subprocess.run([
            "ffmpeg", "-v", "error", "-nostdin", "-y", "-i", str(track),
            "-c:a", "libvorbis", "-q:a", "4", "-fflags", "+bitexact", "-flags:a", "+bitexact",
            "-serial_offset", str(index), str(track.with_suffix(".ogg")),
        ], check=True)
    (audio / "music_ogg.json").write_text(json.dumps([path.stem for path in tracks]) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, type=Path)
    parser.add_argument("--elf", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--commit", required=True, help="AthenaENV revision used to build the ELF")
    parser.add_argument("--media", required=True, choices=("hostfs", "iso", "usb", "optical"))
    parser.add_argument("--model", help="PCSX2 version or PS2 model")
    parser.add_argument("--tour", type=Path, help="override the default tests/tour_c/np_z3.txt")
    parser.add_argument("--music-ogg", action="store_true", help="prepare Ogg audio for the official stream API")
    parser.add_argument("--iso", type=Path, help="destination of the bootable homebrew image")
    args = parser.parse_args()
    if (args.media in ("iso", "optical")) != bool(args.iso):
        parser.error("--iso is required for iso and optical media")
    if args.out.exists() or (args.iso and (args.iso.exists() or args.iso.resolve().is_relative_to(args.out.resolve()))):
        parser.error("--out and --iso must be new, with the ISO outside the package directory")
    tour = args.tour or args.port / "tests/tour_c/np_z3.txt"
    if not tour.is_file() or not (args.port / "assets").is_dir():
        parser.error("the port assets directory and selected tour must exist")
    binary = args.elf.read_bytes()
    if binary[:6] != b"\x7fELF\x01\x01" or binary[18:20] != b"\x08\x00":
        parser.error("--elf must be a little-endian MIPS ELF")

    args.out.mkdir(parents=True)
    (args.out / "cf2.elf").write_bytes(binary)
    assets = args.out / "assets"
    shutil.copytree(args.port / "assets", assets, ignore=shutil.ignore_patterns("cf2_tour.txt"))
    shutil.copyfile(tour, assets / "cf2_tour.txt")
    if args.music_ogg:
        prepare_ogg(assets / "audio")

    manifest = {
        "commit": args.commit,
        "media": args.media,
        "model": args.model,
        "elfSha256": hashlib.sha256(binary).hexdigest(),
        "tour": tour.name,
        "tourSha256": hashlib.sha256(tour.read_bytes()).hexdigest(),
        "musicOgg": args.music_ogg,
    }
    (args.out / "validation.json").write_text(json.dumps(manifest, indent=2) + "\n")
    if args.iso:
        (args.out / "SYSTEM.CNF").write_text("BOOT2 = cdrom0:\\cf2.elf;1\nVER = 1.00\nVMODE = NTSC\n")
        subprocess.run([
            "xorriso", "-as", "mkisofs", "-quiet", "-iso-level", "3", "-allow-lowercase",
            "-full-iso9660-filenames", "-V", "ATHENAZ3", "-o", str(args.iso), str(args.out),
        ], check=True)


if __name__ == "__main__":
    main()
