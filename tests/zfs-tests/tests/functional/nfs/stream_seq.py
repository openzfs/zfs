#!/usr/bin/env python3
# SPDX-License-Identifier: CDDL-1.0
#
# This file and its contents are supplied under the terms of the
# Common Development and Distribution License ("CDDL"), version 1.0.
# You may only use this file in accordance with the terms of version
# 1.0 of the CDDL.
#
# A full copy of the text of the CDDL should have accompanied this
# source.  A copy of the CDDL is also available via the Internet at
# https://opensource.org/license/CDDL-1.0.
#

"""Change the stored change attributes in a send stream.

stream_seq.py VALUE... < STREAM > STREAM
    Set the attribute (ZPL_SEQ) of each file, directory and symlink that has
    one to one of the values, in turn, and correct the checksums.  The stream
    must be a plain "zfs send" of a small file system on this system.
    The number of changed objects goes to stderr.
"""

import struct
import sys

HEADER = 312                    # sizeof (dmu_replay_record_t)
CHECKSUM = HEADER - 32          # the checksum at its end
BEGIN, OBJECT, FREEOBJECTS, WRITE, FREE, END = range(6)
DMU_OT_SA = 44
SA_MAGIC = 0x2F505A


class Fletcher4:
    def __init__(self):
        self.sums = (0, 0, 0, 0)

    def add(self, data):
        a, b, c, d = self.sums
        for (word,) in struct.iter_unpack('=I', data):
            a += word
            b += a
            c += b
            d += c
        self.sums = tuple(x & 0xffffffffffffffff for x in (a, b, c, d))

    def bytes(self):
        return struct.pack('=4Q', *self.sums)


def payload_size(kind, header):
    if kind == BEGIN:
        return struct.unpack_from('=I', header, 4)[0]
    if kind == OBJECT:
        bonus, raw = struct.unpack_from('=I4xI', header, 28)
        return raw or (bonus + 7) & ~7
    if kind == WRITE:
        logical = struct.unpack_from('=Q', header, 32)[0]
        compressed = struct.unpack_from('=Q', header, 96)[0]
        return compressed if header[50] else logical
    if kind in (FREEOBJECTS, FREE, END):
        return 0
    sys.exit('record type %d in the stream' % kind)


def set_seq(bonus, value):
    """Return the bonus buffer with another ZPL_SEQ, if it has one.

    That is by far the highest number in there.  It comes from the pool's
    counter, or from the ctime in seconds << 32.
    """
    if struct.unpack_from('=I', bonus)[0] != SA_MAGIC:
        sys.exit('no system attributes in the bonus buffer')
    words = list(struct.unpack('=%dQ' % (len(bonus) // 8), bonus))
    seq = max(words)
    if seq < 1 << 61:
        return None
    if words.count(seq) != 1:
        sys.exit("can't tell which attribute is ZPL_SEQ")
    words[words.index(seq)] = value
    return struct.pack('=%dQ' % len(words), *words)


def main():
    values = [int(v, 0) for v in sys.argv[1:]]
    if not values:
        sys.exit(__doc__)
    old, new, changed = sys.stdin.buffer, sys.stdout.buffer, 0
    checksum = Fletcher4()
    while True:
        header = bytearray(old.read(HEADER))
        if not header:
            break
        kind = struct.unpack_from('=I', header)[0]
        payload = old.read(payload_size(kind, header))
        if kind == OBJECT and \
                struct.unpack_from('=I', header, 20)[0] == DMU_OT_SA:
            changed_payload = set_seq(payload, values[changed % len(values)])
            if changed_payload:
                payload = changed_payload
                changed += 1
        if kind == END:
            header[8:40] = checksum.bytes()
        checksum.add(header[:CHECKSUM])
        if kind != BEGIN:
            header[CHECKSUM:] = checksum.bytes()
        checksum.add(header[CHECKSUM:])
        checksum.add(payload)
        new.write(header + payload)
    print(changed, file=sys.stderr)


main()
