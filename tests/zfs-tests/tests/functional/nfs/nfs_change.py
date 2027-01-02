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

"""Print the change attribute that NFS clients get for a file or symlink.

nfs_change.py get PATH
    Print the change attribute of PATH.  A symlink isn't followed.
On Linux, user space can't read the attribute, so ask the NFS server on this
system, with NFSv4.1.  PATH has to be exported.  On FreeBSD it is st_filerev.
The exit status is 4 if the attribute isn't available.
"""

import ctypes
import os
import socket
import struct
import sys

UNSUPPORTED = 4

OP_GETATTR, OP_LOOKUP, OP_PUTROOTFH = 9, 15, 24
OP_EXCHANGE_ID, OP_CREATE_SESSION, OP_DESTROY_SESSION = 42, 43, 44
OP_SEQUENCE, OP_DESTROY_CLIENTID = 53, 57


def u32(*values):
    return struct.pack('>%dI' % len(values), *values)


def opaque(data):
    return u32(len(data)) + data + bytes(-len(data) % 4)


class Reply:
    def __init__(self, data):
        self.data, self.pos = data, 0

    def raw(self, size):
        self.pos += size
        return self.data[self.pos - size:self.pos]

    def u32(self):
        return struct.unpack('>I', self.raw(4))[0]

    def u64(self):
        return struct.unpack('>Q', self.raw(8))[0]

    def opaque(self):
        size = self.u32()
        data = self.raw(size)
        self.raw(-size % 4)
        return data

    def op(self, expected):
        """Check the start of one operation's result."""
        op, status = self.u32(), self.u32()
        if op != expected or status != 0:
            sys.exit('operation %d: result %d, status %d' %
                     (expected, op, status))


class NFSServer:
    """The NFSv4.1 server on this system."""

    def __init__(self):
        try:
            self.sock = socket.socket()
            self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            for port in range(1023, 700, -1):    # exports are "secure"
                try:
                    self.sock.bind(('127.0.0.1', port))
                    break
                except OSError:
                    continue
            self.sock.settimeout(60)
            self.sock.connect(('127.0.0.1', 2049))
        except OSError as e:
            print('no NFS server: %s' % e, file=sys.stderr)
            sys.exit(UNSUPPORTED)
        self.xid = self.seq = 0

        r = self.compound([
            u32(OP_EXCHANGE_ID) + os.urandom(8) +
            opaque(b'zfs-tests %d' % os.getpid()) + u32(0, 0, 0)])
        r.op(OP_EXCHANGE_ID)
        self.client, sequence = r.raw(8), r.u32()

        channel = u32(0, 65536, 65536, 4096, 16, 1, 0)
        r = self.compound([
            u32(OP_CREATE_SESSION) + self.client + u32(sequence, 0) +
            channel + channel + u32(0x40000000, 1, 0)])
        r.op(OP_CREATE_SESSION)
        self.session = r.raw(16)

    def close(self):
        """Else the server keeps the client until its lease ends."""
        r = self.compound([u32(OP_DESTROY_SESSION) + self.session])
        r.op(OP_DESTROY_SESSION)
        r = self.compound([u32(OP_DESTROY_CLIENTID) + self.client])
        r.op(OP_DESTROY_CLIENTID)
        self.sock.close()

    def recv(self, size):
        data = b''
        while len(data) < size:
            part = self.sock.recv(size - len(data))
            if not part:
                sys.exit('the NFS server closed the connection')
            data += part
        return data

    def compound(self, ops):
        self.xid += 1
        cred = u32(0) + opaque(b'localhost') + u32(0, 0, 0)
        call = (u32(self.xid, 0, 2, 100003, 4, 1, 1) + opaque(cred) +
                u32(0, 0) + opaque(b'') + u32(1, len(ops)) + b''.join(ops))
        self.sock.sendall(u32(0x80000000 | len(call)) + call)

        data, last = b'', False
        while not last:
            mark = struct.unpack('>I', self.recv(4))[0]
            last = bool(mark & 0x80000000)
            data += self.recv(mark & 0x7fffffff)
        r = Reply(data)
        xid, kind, denied = r.u32(), r.u32(), r.u32()
        if xid != self.xid or kind != 1 or denied:
            sys.exit('the NFS server rejected the call')
        r.u32()         # verifier: flavor, body
        r.opaque()
        accept = r.u32()
        if accept == 2:
            print('no NFSv4 on this server', file=sys.stderr)
            sys.exit(UNSUPPORTED)
        if accept:
            sys.exit('RPC error %d' % accept)
        status = r.u32()
        if status == 10021:
            print('no NFSv4.1 on this server', file=sys.stderr)
            sys.exit(UNSUPPORTED)
        r.opaque()      # tag
        r.u32()         # number of results; each is checked
        return r

    def change(self, path):
        names = [n.encode() for n in path.split('/') if n]
        self.seq += 1
        r = self.compound(
            [u32(OP_SEQUENCE) + self.session + u32(self.seq, 0, 0, 0),
             u32(OP_PUTROOTFH)] +
            [u32(OP_LOOKUP) + opaque(n) for n in names] +
            [u32(OP_GETATTR, 1, 1 << 3)])
        r.op(OP_SEQUENCE)
        r.raw(16 + 5 * 4)
        r.op(OP_PUTROOTFH)
        for _ in names:
            r.op(OP_LOOKUP)
        r.op(OP_GETATTR)
        for _ in range(r.u32()):
            r.u32()     # bitmap
        return struct.unpack('>Q', r.opaque())[0]


class FreeBSD:
    """st_filerev, at offset 144 in struct stat.  Before 15.0 that is zero."""

    def __init__(self):
        self.libc = ctypes.CDLL(None, use_errno=True)

    def change(self, path):
        buf = ctypes.create_string_buffer(512)
        if self.libc.lstat(path.encode(), buf) != 0:
            sys.exit('%s: %s' % (path, os.strerror(ctypes.get_errno())))
        value = struct.unpack_from('Q', buf, 144)[0]
        if value == 0:
            print('no st_filerev', file=sys.stderr)
            sys.exit(UNSUPPORTED)
        return value

    def close(self):
        pass


def main():
    if len(sys.argv) != 3 or sys.argv[1] != 'get':
        sys.exit(__doc__)
    path = os.path.join(os.path.realpath(os.path.dirname(sys.argv[2])),
                        os.path.basename(sys.argv[2]))
    server = FreeBSD() if sys.platform.startswith('freebsd') else NFSServer()
    print(server.change(path))
    server.close()


main()
