#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
#
# The kernel as a flat image: one piece of file that a boot loader copies to
# one physical address, followed in memory by zeroes only (the bss). Such a
# loader does not read the ELF headers, so nothing tells it to leave a hole
# or to move a part.
#
#   flat_image.py --check <elf>           check that the ELF file is loadable
#                                         that way, as it is
#   flat_image.py --output <file> <elf>   make the same check, then write the
#                                         contents of the segments to a raw
#                                         file: no ELF headers around them
#
# An ELF file is flat when:
#
#   - its PT_LOAD segments are all at the same distance, in the file, from
#     their physical address;
#   - only the last of them in memory is longer there than in the file.
#
# This works on the segments and not on the sections, because the segments
# are what a loader uses, and because the build changes the flags and the
# addresses of the kernel's sections after the link (see elfhack's --copy
# and --move-metadata).

import argparse
import struct
import sys

from collections import namedtuple

PT_LOAD = 1

ELFCLASS32 = 1
ELFCLASS64 = 2
ELFDATA2LSB = 1

# Per ELF class: the format of the ELF header after e_ident, the format of a
# program header and the order of its fields.
ELF_FORMATS = {
    ELFCLASS32: (
        '<HHIIIIIHHHHHH',
        '<IIIIIIII',
        ('type', 'offset', 'vaddr', 'paddr', 'filesz', 'memsz', 'flags',
         'align'),
    ),
    ELFCLASS64: (
        '<HHIQQQIHHHHHH',
        '<IIQQQQQQ',
        ('type', 'flags', 'offset', 'vaddr', 'paddr', 'filesz', 'memsz',
         'align'),
    ),
}

# A PT_LOAD segment, with its index in the table of the program headers
Segment = namedtuple('Segment', ['index', 'paddr', 'offset', 'filesz',
                                 'memsz'])

class FlatImageError(Exception):
    pass

# The PT_LOAD segments of an ELF file, the lowest physical address first
def load_segments(elf):

    if elf[:4] != b'\x7fELF':
        raise FlatImageError("not an ELF file")

    if elf[4] not in ELF_FORMATS or elf[5] != ELFDATA2LSB:
        raise FlatImageError("not a little endian ELF file of a known class")

    ehdr_fmt, phdr_fmt, phdr_fields = ELF_FORMATS[elf[4]]
    ehdr = struct.unpack_from(ehdr_fmt, elf, 16)
    phoff, phentsize, phnum = ehdr[4], ehdr[8], ehdr[9]
    segments = []

    for i in range(phnum):

        values = struct.unpack_from(phdr_fmt, elf, phoff + i * phentsize)
        phdr = dict(zip(phdr_fields, values))

        if phdr['type'] != PT_LOAD:
            continue

        if phdr['offset'] + phdr['filesz'] > len(elf):
            raise FlatImageError(f"segment {i} ends after the end of the file")

        segments.append(Segment(i,
                                phdr['paddr'],
                                phdr['offset'],
                                phdr['filesz'],
                                phdr['memsz']))

    if not segments:
        raise FlatImageError("no PT_LOAD segments")

    return sorted(segments, key=lambda s: s.paddr)

def check_flat(segments):

    first, last = segments[0], segments[-1]

    for s in segments:

        if s.paddr - s.offset != first.paddr - first.offset:
            raise FlatImageError(
                f"segment {s.index} (paddr {s.paddr:#x}, file offset "
                f"{s.offset:#x}) and segment {first.index} (paddr "
                f"{first.paddr:#x}, file offset {first.offset:#x}) are not "
                "at the same distance in the file and in memory"
            )

        if s.filesz < s.memsz and s is not last:
            raise FlatImageError(
                f"segment {s.index} (paddr {s.paddr:#x}) has a part that is "
                "not in the file, but it is not the last one in memory"
            )

# The contents of the segments, each one at its place, zeroes between them
def make_flat_image(elf, segments):

    base = segments[0].paddr
    end = max(s.paddr + s.filesz for s in segments)
    image = bytearray(end - base)

    for s in segments:
        pos = s.paddr - base
        image[pos : pos + s.filesz] = elf[s.offset : s.offset + s.filesz]

    return image

def parse_args():

    parser = argparse.ArgumentParser(
        description="Check that an ELF file is flat, or make a flat image of it"
    )

    group = parser.add_mutually_exclusive_group(required=True)

    group.add_argument(
        '--check',
        action='store_true',
        help="only check that the file can be loaded as one flat piece"
    )

    group.add_argument(
        '--output',
        metavar='FILE',
        help="check it, then write its flat image to FILE"
    )

    parser.add_argument('elf', help="the ELF file")
    return parser.parse_args()

def main():

    args = parse_args()

    with open(args.elf, 'rb') as fh:
        elf = fh.read()

    try:
        segments = load_segments(elf)
        check_flat(segments)
    except FlatImageError as e:
        sys.exit(f"ERROR: {args.elf} is not a flat image: {e}")

    if args.output:
        with open(args.output, 'wb') as fh:
            fh.write(make_flat_image(elf, segments))

###############################################################################

if __name__ == '__main__':
    main()
