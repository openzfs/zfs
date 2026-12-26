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

#
# Copyright (c) 2026 by Will Rouesnel. All rights reserved.
#

"""Hold a read lease on a file and say what happens.

usage: lease_hold.py FILE DIR release|keep

DIR/ready    the lease is held
DIR/told     the kernel is breaking the lease; the contents of FILE then
DIR/later    "release" only: the contents 2 seconds later, right before the
             lease is given up

"keep" doesn't give the lease up.  Both end when DIR/stop exists.
"""

import fcntl
import os
import signal
import sys
import time

F_SETLEASE = 1024  # not in all versions of the module


def main():
    path, state, mode = sys.argv[1:]

    def say(name):
        with open(path) as f:
            text = f.read()
        with open(os.path.join(state, name + '.tmp'), 'w') as f:
            f.write(text)
        os.rename(os.path.join(state, name + '.tmp'),
                  os.path.join(state, name))

    told = []
    signal.signal(signal.SIGIO, lambda signum, frame: told.append(1))
    fd = os.open(path, os.O_RDONLY)
    fcntl.fcntl(fd, F_SETLEASE, fcntl.F_RDLCK)
    say('ready')
    done = False
    while not os.path.exists(os.path.join(state, 'stop')):
        if told and not done:
            say('told')
            if mode == 'release':
                time.sleep(2)
                say('later')
                fcntl.fcntl(fd, F_SETLEASE, fcntl.F_UNLCK)
            done = True
        time.sleep(0.1)


if __name__ == '__main__':
    main()
