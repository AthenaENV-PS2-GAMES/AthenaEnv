#!/usr/bin/env python3
"""Pack indexed PNGs in argument order for athena_page_archive_open()."""

import argparse
import ctypes
import ctypes.util
import io
from pathlib import Path
import struct

from PIL import Image


def compressor():
    library = ctypes.util.find_library("lz4")
    if not library:
        raise ValueError("install liblz4 on the host")
    lz4 = ctypes.CDLL(library)
    lz4.LZ4_compressBound.argtypes = [ctypes.c_int]
    lz4.LZ4_compress_default.argtypes = [
        ctypes.c_char_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_int
    ]

    def compress(data):
        capacity = lz4.LZ4_compressBound(len(data))
        target = ctypes.create_string_buffer(capacity)
        used = lz4.LZ4_compress_default(data, target, len(data), capacity)
        if used <= 0:
            raise ValueError("LZ4 compression failed")
        return target.raw[:used]

    return compress


def pack_page(path, compress):
    source = path.read_bytes()
    if len(source) < 33 or source[:16] != b"\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR":
        raise ValueError(f"{path} has an invalid PNG header")
    w, h, bpp, color = struct.unpack_from(">IIBB", source, 16)
    if (color != 3 or bpp not in (4, 8) or not 1 <= w <= 1024 or
            not 1 <= h <= 1024 or (bpp == 4 and w % 2)):
        raise ValueError(f"{path} must be a 1..1024 pixel T4/T8 PNG with even width for T4")

    with Image.open(io.BytesIO(source)) as image:
        indices = image.tobytes()
        palette = image.getpalette()
        alpha = image.info.get("transparency", b"")
    if not palette or max(indices) >= min(len(palette) // 3, 1 << bpp):
        raise ValueError(f"{path} uses an index outside its palette")

    clut = bytearray((1 << bpp) * 4)
    for index in range(min(len(palette) // 3, 1 << bpp)):
        slot = index if bpp == 4 else ((index & ~24) | ((index & 8) << 1) | ((index & 16) >> 1))
        opacity = ((0 if index == alpha else 0x80) if isinstance(alpha, int) else
                   (alpha[index] >> 1 if index < len(alpha) else 0x80))
        clut[slot * 4:slot * 4 + 4] = bytes(palette[index * 3:index * 3 + 3] + [opacity])

    pixels = (bytes(low | (high << 4) for low, high in zip(indices[::2], indices[1::2]))
              if bpp == 4 else indices)
    payload = compress(pixels)
    return struct.pack("<4sHHB3xIII", b"ATPG", w, h, bpp, len(pixels), len(clut), len(payload)) + clut + payload


def pack_archive(output, paths):
    if len(paths) > 65536:
        raise ValueError("too many pages")
    compress = compressor()
    with output.open("xb") as archive:
        try:
            archive.write(struct.pack("<4sI", b"ATPK", len(paths)))
            archive.write(bytes(len(paths) * 8))
            index = []
            for path in paths:
                archive.write(bytes(-archive.tell() % 2048))
                entry = pack_page(path, compress)
                offset = archive.tell()
                if offset + len(entry) >= 2**31:
                    raise ValueError("archive exceeds the seek range on PS2")
                index.append(struct.pack("<II", offset, len(entry)))
                archive.write(entry)
            archive.seek(8)
            archive.writelines(index)
        except BaseException:
            output.unlink()
            raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("png", nargs="+", type=Path)
    args = parser.parse_args()
    try:
        pack_archive(args.output, args.png)
    except (OSError, ValueError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
