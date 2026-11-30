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
# Copyright 2026 Oxide Computer Company
#

"""
Keep state that one test, or an earlier aborted run, leaves behind from
failing the tests that come after it.

zfs_hygiene preflight [-n]
    Run once before the suite starts.  Look for state that the suite
    left behind and a clean machine would not have: pools on $DISKS or
    on test files, ZFS labels on $DISKS and test pools' labels on files
    under $TEST_BASE_DIR, tunables that an aborted test saved and did
    not restore, zinject handlers, test users and groups, mounts, loop,
    lofi and md devices, swap on test devices, scsi_debug and files
    under $TEST_BASE_DIR.  Clean up what is clearly the suite's own
    (-n: only report it).  Exit 1 if anything is left that would make
    tests fail, or that the run would destroy without owning it.

zfs_hygiene record <statefile>
    Run by the test runner before a group's setup script and before its
    first test.  Save the state that a test must leave as it found it in
    <statefile>, for check to compare with.

zfs_hygiene check [-n] <statefile> <label> [<pgid> <groupstatefile>]
    Run by the test runner after every test and after a group's cleanup
    script.
    Print one "<label>: ..." line for each difference from the state in
    <statefile>.  Undo what is safe to undo without knowing the test
    (tunables, the ARC's limits, zinject handlers, the properties of the
    suite's pools, vdevs and datasets, and pools, datasets, labels of
    exported pools, devices, mounts, users, saved tunables and mount
    points that the suite owns), so that one leak does not fail the
    rest of the run.
    Other files in $TEST_BASE_DIR are only reported, as other programs
    keep files there too, but a test pool's label on one is cleared.
    Save the state in <statefile> for the next check.  With <pgid>, also
    report and kill the processes the test left running in its process
    group; <groupstatefile> is the statefile of the test's group.  With -n,
    only report: undo nothing and kill nothing.

zfs_hygiene state
    Print the state that check records.

Runs as root, on FreeBSD, Linux or illumos.  Reads DISKS, FILES, KEEP,
STF_SUITE, STF_PATH, PATHDIR, PATH, SUDO_UID and TEST_BASE_DIR (or FILEDIR)
from the environment.

Text from commands and files is decoded as file names are (os.fsdecode),
so that names with any bytes in them survive a round trip through a
statefile and can be printed.
"""

import argparse
import collections
import contextlib
import functools
import glob
import io
import os
import pwd
import re
import stat
import subprocess
import sys
import time


#
# Settings, and the names of what the suite creates.
#

UNAME = os.uname().sysname


def base_dir(environ):
    """The test directory: TEST_BASE_DIR or FILEDIR, normalized."""
    path = os.path.normpath(environ.get('TEST_BASE_DIR') or
                            environ.get('FILEDIR') or '/var/tmp')
    return path[1:] if path.startswith('//') else path


BASEDIR = base_dir(os.environ)
DISKS = os.environ.get('DISKS', '')
# The vdev files that zfs-tests.sh makes when DISKS is empty.
FILES = os.environ.get('FILES', '')
KEEP = os.environ.get('KEEP', '')
STF_SUITE = os.environ.get('STF_SUITE', '')
SUDO_USER = os.environ.get('SUDO_USER', '')
SUDO_UID = int(os.environ.get('SUDO_UID') or 0)
# The run's own PATH directories: STF_PATH (zfs-tests.sh) or PATHDIR
# (zfstest), and PATH as it was before main() sets it.
RUN_PATH = [d for d in [os.environ.get('STF_PATH'), os.environ.get('PATHDIR')]
            + os.environ.get('PATH', '').split(':') if d]

HYGIENE_DIR = '/var/tmp/zfs_hygiene'
# Names and sizes of the kernel variables that are tunables (illumos),
# found once per run.
TUNABLE_LIST = f'{HYGIENE_DIR}/tunables.list'

# KEEP is a list of pool names, or an egrep expression of them.
KEEP_POOLS = set(re.sub(r'[\]\[^$|()]', ' ', KEEP).split())

# Test users get their home directory in here (see add_user()).
TEST_HOMES = (BASEDIR, '/var/tmp')
# ... or in these directories in $TESTDIR (pam_recursive and
# pam_mount_recursively).
PAM_HOMES = ('rec', 'mrec')
# Users the tests create and delete (see add_user() callers and acl.cfg).
TEST_USERS = ('everyone huser other1 other2 pamtestuser pamtestusermrec '
              'pamtestuserrec puser quser1 quser2 staff1 staff2 zfsgrp '
              'zfsrbac zfstest zsuser zxtr').split()
# Groups the suite creates (see add_group() callers).
TEST_GROUPS = ('everyone hgroup othergrp pamtestgroup pgroup qgroup qgroup1 '
               'qgroup2 zfsgrp').split()

# The vdev files of zfs-tests.sh (FILES).
VDEV_FILES = re.compile(r'file-vdev[0-9]+')
# Files in the test directory that are not the tests': the scratch files of
# log_must(), and the runner's results, configuration and vdev files.
NOT_TEST_FILES = re.compile(
    rf'err|out|test_results|constrained_path\..*|zts-.*|{VDEV_FILES.pattern}|'
    r'systemd-private-.*|cloud-init.*|zfs_hygiene')
# The smallest vdev (SPA_MINDEVSIZE): a smaller file has no ZFS label.
MIN_VDEV_SIZE = 64 << 20
# The state in the label of an exported pool.
POOL_STATE_EXPORTED = '1'
# The defaults of the dataset properties that zfs inherit cannot reset, as
# zfs get -p shows them.  Set to its default, such a property is the same
# as one not set.
NOT_INHERITED = {
    'canmount': 'on', 'volthreading': 'on',
    **dict.fromkeys(('quota refquota reservation refreservation '
                     'defaultuserquota defaultgroupquota '
                     'defaultprojectquota defaultuserobjquota '
                     'defaultgroupobjquota defaultprojectobjquota').split(),
                    '0'),
    **dict.fromkeys(('filesystem_limit snapshot_limit keylocation context '
                     'fscontext defcontext rootcontext').split(), 'none')}
# How much of an undo's error and a leaked process's command line a report
# keeps, in bytes: enough for a zfs error, not for a usage message.
ERROR_BYTES = 160
ARGS_BYTES = 100
# The file of a tunable that save_tunable() saved: tunable-<NAME>, with the
# NAME from tunables.cfg.
SAVED_TUNABLE = re.compile(r'tunable-[A-Z0-9_]+')
# The mount points of the test file systems: $TESTDIR, $TESTDIR0-2, and
# $TESTDIR<n> for tests that make more.
TESTDIRS = re.compile(r'testdir[0-9]*')
# Those and the other mount points that tests make there, which setup does
# not recreate: $TESTDIR.<n> (mount, clone), testdir_tgt (mv_files),
# testdir_notexisting<pid> (zfs_set) and those of pam.
TEST_MOUNT_DIRS = re.compile(
    r'testdir([0-9]*|\.[0-9]+|_tgt|_notexisting[0-9]+|-multi-home[0-9]*|_run)')
# The files in the test directory, relative to it, that show that a pool
# with another name than testpool* is the suite's: the vdev files of
# zfs-tests.sh, and files in a test file system's mount point.
POOL_FILES = re.compile(rf'{VDEV_FILES.pattern}|({TESTDIRS.pattern})/.+',
                        re.S)
# The files there that the suite makes loop, lofi or md devices on: those,
# the files that tests make (zpool_add, zpool_expand, zpool_create_errinfo,
# zhack, migration), and the files in a test's directory of vdev files
# (slog, zstream).  Another file there may be anyone's.
DEVICE_FILES = re.compile(
    rf'{POOL_FILES.pattern}|vdev([0-9]+|_lo|_errinfo)|disk|mirrordisk|'
    r'migration_ufs|(disk2?-slog|backdir-[a-z]+)/.+', re.S)
# How to detach a loop, lofi or md device.
DETACH = {'loop': ('losetup', '-d'), 'lofi': ('lofiadm', '-d'),
          'md': ('mdconfig', '-d', '-u')}
# What the pre-flight removes from the test directory: those, the temporary
# files that default.cfg names (tempfile<pid>), the test zed's directory and
# the results of zfs-tests.sh.
LEFTOVER_FILES = re.compile(
    rf'{TESTDIRS.pattern}|tempfile[0-9]+|zed|zts-(results|leakcheck)\..*')
# The mount points that tests make in the test directory.
TEST_MOUNTS = re.compile(rf'{TESTDIRS.pattern}|mnt(\..*)?|null-source',
                         re.S)
# zed raises zfs_zevent_len_max when it misses events.
UNSTABLE_TUNABLES = ('zfs/zfs_dbgmsg_enable', 'zfs/zfs_zevent_len_max')
# How the tests name the kernel variable they change (illumos).
TUNABLE_USE = re.compile(
    r'(?:set|get|save|restore)_tunable(?:32|64)? +"?([a-z_0-9]+)')
# illumos prints disks as cXtYdZsN, also with zpool list -P.
CTD_DISK = re.compile(r'c[0-9]+(t[0-9A-Fa-f]+)?d[0-9]+([sp][0-9]+)?$')
# Undo in an order that works: the ARC's limits before their tunables,
# handlers, mounts, swap and dump before the datasets and pools they hold
# busy, pools and labels before the devices and files they are on.
UNDO_ORDER = ('arc tunable zinject mount swap dump property pool-property '
              'vdev-property dataset pool label loop lofi md user group '
              'module file').split()
# The state lines of properties, and how many words their keys have.
PROPERTY_KEYS = {'property': 3, 'pool-property': 3, 'vdev-property': 4}


class Failed(Exception):
    """A cleanup was not done.  The message is what the command that failed
    said, and is empty if the script does not do this cleanup at all."""


#
# Text, files and commands.
#

def lines(text):
    """Split text at newlines only: a name may hold \\r, \\f and so on."""
    if text.endswith('\n'):
        text = text[:-1]
    return text.split('\n') if text else []


def words(line):
    """The words of a line, split at blanks and tabs as awk does."""
    return [word for word in re.split('[ \t]+', line) if word]


def rows(text, skip=0):
    """The words of each line of text after the first skip lines.  As in awk,
    a word that is not there is empty."""
    return [words(line) + [''] * 8 for line in lines(text)[skip:]]


def cut(text, size):
    """The first size bytes of text."""
    return os.fsdecode(os.fsencode(text)[:size])


def read(path):
    """The contents of a file, nothing if it can't be read."""
    try:
        with open(path, 'rb') as f:
            return os.fsdecode(f.read())
    except OSError:
        return ''


def write(path, content, mode='wb'):
    """Write lines to a file."""
    with open(path, mode) as f:
        f.write(os.fsencode(''.join(f"{line}\n" for line in content)))


def find(top, is_wanted):
    """The paths under top whose mode is wanted (e.g. stat.S_ISLNK)."""
    found = []
    for parent, dirs, files in os.walk(top):
        for path in [os.path.join(parent, name) for name in dirs + files]:
            try:
                if is_wanted(os.lstat(path).st_mode):
                    found.append(path)
            except OSError:
                pass    # It is gone already.
    return sorted(found)


Result = collections.namedtuple('Result', 'rc out err')


def run(*argv, stdin='', timeout=None):
    """Run a command and return its exit status and what it printed.  Kill it
    if it takes longer than timeout seconds."""
    try:
        proc = subprocess.Popen(argv, stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE)
    except OSError as e:
        return Result(127, '', f'{argv[0]}: {e.strerror}')
    try:
        out, err = proc.communicate(os.fsencode(stdin), timeout)
    except subprocess.TimeoutExpired:
        proc.kill()
        try:
            proc.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            pass    # A command stuck in the kernel does not die.
        return Result(124, '', '')
    return Result(proc.returncode, os.fsdecode(out), os.fsdecode(err))


def out(*argv, **kwargs):
    """What a command prints; nothing if it can't run."""
    return run(*argv, **kwargs).out


def ok(*argv):
    return run(*argv).rc == 0


def must(*argv, **kwargs):
    result = run(*argv, **kwargs)
    if result.rc != 0:
        raise Failed(result.err)


def msg(text):
    print(f'zfs_hygiene: {text}')


#
# What the suite owns.
#

def default_keep():
    """zfs-tests.sh runs the pre-flight before it sets its default KEEP (every
    imported pool), so that a pool an earlier run left is not kept.  Keep
    every imported pool that the suite did not make.  Being on $DISKS is not
    enough to show that: DISKS may name the wrong disks.  Not a pool with a
    test pool's name, which would be in the tests' way: the pre-flight
    refuses to run if it is not the suite's."""
    if not KEEP:
        for pool in imported_pools():
            if not (pool.startswith('testpool') or
                    is_test_pool(pool, disks_suffice=False)):
                KEEP_POOLS.add(pool)


def imported_pools():
    return out('zpool', 'list', '-H', '-o', 'name').split()


def is_zvol(path):
    return path.startswith(('/dev/zvol/', '/dev/zd'))


def zvol_pool(path):
    """The pool of a zvol device (/dev/zvol/[r]dsk/pool/vol or /dev/zdN)."""
    if path.startswith('/dev/zd'):
        links = find('/dev/zvol', stat.S_ISLNK)
        path = next((ln for ln in links if os.path.realpath(ln) == path), '')
    if not path.startswith('/dev/zvol/'):
        return ''
    return pool_of(re.sub(r'^(r?dsk/)?', '', path[len('/dev/zvol/'):]))


def under_basedir(path):
    return os.path.normpath(path).startswith(f'{BASEDIR}/')


def is_suite_file(path, names):
    """Is this one of the suite's files in the test directory: names is a
    pattern of their paths relative to it (POOL_FILES or DEVICE_FILES)."""
    path = os.path.normpath(path) if path else ''
    return (under_basedir(path) and
            bool(names.fullmatch(path[len(BASEDIR) + 1:])))


def unescape(field):
    """/proc/self/mounts and mount -p write a blank, tab, newline or
    backslash in a name as \\ooo."""
    return re.sub(r'\\([0-7]{3})', lambda m: chr(int(m.group(1), 8)), field)


def escape(field):
    """A name for a state line, which holds one mount: a newline and a
    backslash as unescape() reads them."""
    return field.replace('\\', '\\134').replace('\n', '\\012')


def mounts():
    """Mounted file systems: [special, mountpoint, fstype]."""
    if UNAME == 'SunOS':
        # The fields are separated by tabs, and names are not escaped.
        return [(line.split('\t') + ['', ''])[:3]
                for line in lines(read('/etc/mnttab'))]
    if UNAME == 'Linux':
        text = read('/proc/self/mounts')
    elif UNAME == 'FreeBSD':
        text = out('mount', '-p')
    return [[unescape(field) for field in row[:3]] for row in rows(text)]


def mounted_under(path):
    """Is a file system mounted on or under this path?  The mount table may
    give the path that the symbolic links in it lead to."""
    paths = (path, os.path.realpath(path))
    return any(mnt == p or mnt.startswith(f'{p}/')
               for _, mnt, _ in mounts() for p in paths)


def run_files():
    """The vdev files that zfs-tests.sh makes (FILES), if DISKS is empty."""
    return [] if DISKS else [os.path.normpath(f) for f in FILES.split()]


def in_use_under(path, used):
    """The first of the files in use (files_in_use()) that is this path or
    under it, or ''."""
    return min((f for f in used if f == path or f.startswith(f'{path}/')),
               default='')


def label_fields(path):
    """The name, GUID and state (POOL_STATE_*) of the pool whose ZFS label
    is on a device or file: (name, guid, state), with None for what it does
    not have."""
    text = out('zdb', '-l', path)
    found = [re.search(rf'^ *{field}$', text, re.M)
             for field in ("name: '(.*)'", 'pool_guid: ([0-9]+)',
                           'state: ([0-9]+)')]
    return tuple(m.group(1) if m else None for m in found)


def label(path):
    """The name and GUID of the pool whose ZFS label is on a device or
    file: (name, guid), with None for what it does not have."""
    return label_fields(path)[:2]


def label_pool(path):
    """The name of the pool whose ZFS label is on a device or file."""
    return label(path)[0]


def listdir(path):
    try:
        return [f'{path}/{name}' for name in sorted(os.listdir(path))]
    except OSError:
        return []


def vdev_sized_files(top=None):
    """Regular files big enough to be vdevs, among these paths in
    $TEST_BASE_DIR and in the ones that are directories (by default all in
    it other than the runner's own)."""
    if top is None:
        top = [path for path in listdir(BASEDIR)
               if not NOT_TEST_FILES.fullmatch(os.path.basename(path))]
    files = []
    for path in top:
        if os.path.isdir(path) and not os.path.islink(path):
            if not mounted_under(path):
                files += listdir(path)
        else:
            files.append(path)
    found = []
    for path in files:
        try:
            st = os.lstat(path)
        except OSError:
            continue
        if stat.S_ISREG(st.st_mode) and st.st_size >= MIN_VDEV_SIZE:
            found.append(path)
    return found


def files_in_use():
    """The files that an imported pool, swap, dump or a loop, lofi or md
    device uses.  Not the loop, lofi or md device itself, unless a pool or
    swap uses it: a test may leave an exported pool on one of $DISKS."""
    used = set(vdev_names())
    used.update(swap_devices() + dump_devices())
    if UNAME == 'Linux':
        used.update(loop.partition(' ')[2] for loop in loop_devices())
    elif UNAME == 'SunOS':
        used.update(backing for _, backing in lofi_devices())
    elif UNAME == 'FreeBSD':
        used.update(backing for _, backing in md_devices())
    # A path is as the test gave it, which may be /var/tmp//testdir/vdev.
    return {os.path.normpath(f) if f.startswith('/') else f for f in used}


def stale_test_labels(paths, used):
    """The files among these that have the label of a test pool that is not
    imported, and that are not in used: [(path, pool)].  An exported pool may
    have the name of one that is imported: tell them apart by GUID."""
    imported = set(out('zpool', 'get', '-H', '-o', 'value', 'guid').split())
    found = []
    for path in paths:
        pool, guid = label(path) if path not in used else (None, None)
        if (pool and pool.startswith('testpool') and pool not in KEEP_POOLS and
                guid not in imported):
            found.append((path, pool))
    return found


def exported_labels():
    """The labels of exported pools that are not in use: any pool's on
    $DISKS, a test pool's on a vdev-sized file in the test directory, as
    [(pool, path)].  "zpool import" finds them.  Not those of destroyed
    pools, which every "zpool destroy" leaves."""
    imported = set(out('zpool', 'get', '-H', '-o', 'value', 'guid').split())
    used = files_in_use()
    disks = [path for disk in test_disks() for path in disk_paths(disk)]
    disks += [path for path in DISKS.split() if os.path.isfile(path)]
    found = []
    for path in disks + vdev_sized_files():
        if path in used:
            continue
        pool, guid, state = label_fields(path)
        if (state == POOL_STATE_EXPORTED and pool and guid not in imported and
                pool not in KEEP_POOLS and not re.search(r'\s', pool) and
                (path in disks or pool.startswith('testpool'))):
            found.append((pool, path))
    return found


def devices_under(vdev):
    """The names of a vdev's device and of the devices under it."""
    if UNAME == 'Linux':
        path = os.path.realpath(vdev)
        return ({path.split('/')[-1]} |
                set(out('lsblk', '-snlo', 'NAME', path).split()))
    return {vdev.split('/')[-1]} | set(disks_of(vdev))


def unmount(mnt):
    """Unmount a file system by force, or without force if it cannot be
    forced: illumos cannot force tmpfs or lofs."""
    if not ok('umount', '-f', mnt):
        must('umount', mnt)


def del_account(kind, name):
    """Delete a user or a group."""
    if UNAME == 'FreeBSD':
        must('pw', f'{kind}del', name)
    else:
        must(f'{kind}del', name)


def disk_of(dev):
    """The disk of a disk or partition: on illumos, the device name without
    /dev/dsk/ or the partition or slice suffix."""
    if UNAME in ('FreeBSD', 'Linux'):
        return disks_of(dev)[-1]
    return re.sub(r'[sp][0-9]+$', '', dev.split('/')[-1])


@functools.lru_cache(maxsize=None)
def geom_disks():
    """FreeBSD: the disks and md devices under each GEOM provider (a
    partition, a label such as gpt/rootfs, an eli or mirror device), from
    the GEOM tree that kern.geom.conftxt prints depth first."""
    disks, stack = {}, []
    for row in rows(out('sysctl', '-n', 'kern.geom.conftxt')):
        if not row[2] or not row[0].isdigit():
            continue
        del stack[int(row[0]):]
        stack.append((row[1], row[2]))
        disks.setdefault(row[2], set()).update(
            name for kind, name in stack if kind in ('DISK', 'MD'))
    return disks


@functools.lru_cache(maxsize=None)
def geom_partitions():
    """FreeBSD: the GEOM providers that are partitions or on one."""
    found, stack = set(), []
    for row in rows(out('sysctl', '-n', 'kern.geom.conftxt')):
        if not row[2] or not row[0].isdigit():
            continue
        del stack[int(row[0]):]
        stack.append(row[1])
        if 'PART' in stack:
            found.add(row[2])
    return found


def disks_of(dev):
    """The disks under a disk, partition, dm, md or GEOM device: more than
    one for a device on several disks.  A loop device counts as a disk."""
    if UNAME == 'FreeBSD':
        name = dev[len('/dev/'):] if dev.startswith('/dev/') else dev
        return (sorted(geom_disks().get(name, ())) or
                [re.sub(r'[ps][0-9]+[a-h]?$', '', name.split('/')[-1])])
    if UNAME != 'Linux':
        return [disk_of(dev)]
    path = os.path.realpath(dev if dev.startswith('/') else f'/dev/{dev}')
    disks = [row[0] for row in rows(out('lsblk', '-snlo', 'NAME,TYPE', path))
             if row[1] in ('disk', 'loop')]
    return disks or [path.split('/')[-1]]


@functools.lru_cache(maxsize=None)
def test_disks():
    """The disks of $DISKS, and the ones under a DISKS entry that is a
    device on disks (a FreeBSD gpt/ label, an eli or mirror device)."""
    return sorted({d for disk in DISKS.split() for d in disks_of(disk)})


def test_disks_of(dev):
    """The disks of $DISKS that a device is on."""
    return [disk for disk in disks_of(dev) if disk in test_disks()]


def is_test_disk(dev):
    """Is this one of $DISKS, or on one?"""
    return bool(test_disks_of(dev))


# The devices that the suite makes on its files.
FILE_DEVICES = ('/dev/loop', '/dev/lofi/', '/dev/md')


def undeleted(path):
    """losetup adds " (deleted)" to a backing file that was removed."""
    return re.sub(r' \(deleted\)$', '', path)


def backing_file(dev):
    """The file behind a loop, lofi or md device, if any."""
    if UNAME == 'Linux':
        return undeleted(out('losetup', '-nO', 'BACK-FILE', dev).rstrip('\n'))
    if UNAME == 'SunOS':
        return out('lofiadm', dev).rstrip('\n')
    if UNAME == 'FreeBSD':
        return dict(md_devices()).get(dev.split('/')[-1], '')


def is_scsi_debug(disk):
    return read(f'/sys/block/{disk}/device/model').startswith('scsi_debug')


def scsi_debug_disks():
    """The disks that scsi_debug provides."""
    disks = [path.split('/')[-1] for path in listdir('/sys/block')]
    return {disk for disk in disks if is_scsi_debug(disk)}


def is_test_vdev(path):
    """Is this vdev path something the suite creates its pools on: one of
    $DISKS, a file under the test directory, a loop, lofi or md device on
    one of the suite's files, a zvol, or a scsi_debug disk?"""
    if under_basedir(path):
        return True
    if is_zvol(path):
        pool = zvol_pool(path)
        return bool(pool) and pool not in KEEP_POOLS
    if (path.startswith(FILE_DEVICES) and
            is_suite_file(backing_file(path), DEVICE_FILES)):
        return True
    # All of the disks under it: a device on DISKS and another disk is
    # not the suite's.
    return all(disk in test_disks() or
               UNAME == 'Linux' and is_scsi_debug(disk)
               for disk in disks_of(path))


def is_test_swap(dev):
    """Is this swap device one that a test added: a zvol of a pool that is
    not kept?  Tests add swap only on zvols; other swap, also in the test
    directory, may be the host's."""
    return is_zvol(dev) and is_test_vdev(dev)


def vdev_names(*pools):
    """The names of the vdevs of these pools (by default all), as
    "zpool list -vHP" gives them.  A vdev's row starts with a tab, and its
    name, which may have blanks in it, ends at the next tab."""
    return [line.split('\t')[1] for line in
            lines(out('zpool', 'list', '-vHP', *pools))
            if line.startswith('\t')]


def pool_vdevs(pool):
    """The leaf vdevs of a pool."""
    return [name if name.startswith('/') else f'/dev/dsk/{name}'
            for name in vdev_names(pool)
            if name.startswith('/') or CTD_DISK.match(name)]


def is_test_pool(pool, disks_suffice=True):
    """A pool the suite made and left behind: all its vdevs are test vdevs,
    and it has a test pool's name or is on the suite's vdev files, on a
    loop, lofi or md device on one of them, on scsi_debug, or (if
    disks_suffice) on $DISKS."""
    vdevs = pool_vdevs(pool)
    strong = pool.startswith('testpool')
    for vdev in vdevs:
        if not is_test_vdev(vdev):
            return False
        if is_suite_file(vdev, POOL_FILES):
            strong = True
        elif vdev.startswith(FILE_DEVICES):
            if (is_suite_file(backing_file(vdev), POOL_FILES) or
                    disks_suffice and is_test_disk(vdev)):
                strong = True
        elif (vdev.startswith('/dev/') and not is_zvol(vdev) and
              (disks_suffice or not is_test_disk(vdev))):
            strong = True
    return bool(vdevs) and strong


def is_test_home(user, home):
    """Is this a test user, with the home directory that add_user() gives
    it?"""
    return (user in TEST_USERS and
            home in [f'{homes}/{user}' for homes in TEST_HOMES] +
            [f'{BASEDIR}/testdir/{homes}/{user}' for homes in PAM_HOMES])


def test_zed_pattern():
    """How pgrep and pkill find a zed that zed_start() started."""
    basedir = re.sub(r'([][.^$*+?(){}|\\])', r'\\\1', BASEDIR)
    return f'zed .*-d {basedir}/zed( |$)'


def trusted_path(path):
    """Could only root, or the user who runs the suite, have made path lead
    where it does: is each directory above it a real directory that one of
    them owns, which no one else can write in, or only with the sticky
    bit?"""
    owners = {0, os.geteuid()}
    groups = {0, os.getegid()}
    with contextlib.suppress(KeyError):
        user = pwd.getpwnam(SUDO_USER)
        owners.add(user.pw_uid)
        groups.add(user.pw_gid)
    parent = path
    while parent != '/':
        parent = os.path.dirname(parent)
        try:
            st = os.lstat(parent)
        except OSError:
            return False
        writable = (st.st_mode & 0o002 or
                    st.st_mode & 0o020 and st.st_gid not in groups)
        if (not stat.S_ISDIR(st.st_mode) or st.st_uid not in owners or
                writable and not st.st_mode & stat.S_ISVTX):
            return False
    return True


def is_test_mount(mnt, fstype, dev):
    """Is this a mount that a test made: on one of the test mount points in
    the test directory, or of a test vdev?  Not a FUSE mount, which any user
    can make, nor one on a path that another user could change."""
    if fstype.startswith('fuse') or not trusted_path(mnt):
        return False
    if under_basedir(mnt):
        top = mnt[len(BASEDIR) + 1:].split('/')[0]
        if TEST_MOUNTS.fullmatch(top):
            return True
    return dev.startswith('/dev/') and is_test_vdev(dev)


def pool_suspended(pool):
    """Whether a pool is suspended.  Its health does not say so on illumos."""
    return bool(re.search(
        'faulted in response to IO failures|pool is suspended',
        out('zpool', 'status', pool)))


def pool_health(pool):
    return out('zpool', 'list', '-H', '-o', 'health', pool).strip()


def destroy_pool(pool):
    """Destroy a pool the suite left behind.  Destroying a suspended pool can
    hang, but zpool clear resumes it if what made its I/O fail is gone, e.g.
    a tunable that the check has undone.  Not if it is faulted: that needs a
    reboot."""
    if pool_suspended(pool):
        # zpool clear sleeps in the kernel if the pool suspends again.
        run('zpool', 'clear', pool, timeout=60)
        if pool_suspended(pool):
            raise Failed(f'pool {pool} is suspended')
    health = pool_health(pool)
    if health not in ('ONLINE', 'DEGRADED'):
        raise Failed(f'pool {pool} is {health}')
    must('zpool', 'destroy', '-f', pool, timeout=300)


#
# The state a test must leave as it found it, one "<type> <name> [value]"
# line per item.
#

def dataset_ids(target, recurse=True):
    """The names and IDs of a dataset, snapshot or bookmark, and with
    recurse of all under it: {name: id}.  An ID ("<guid>:<createtxg>") does
    not change when a dataset is renamed or a clone promoted, and tells a
    received snapshot from its source, which has the same GUID.  A bookmark
    has its snapshot's GUID and createtxg; it cannot be renamed, but moves
    with its file system: its ID is its file system's and its own name."""
    ids = {}
    for row in lines(out('zfs', 'list', '-H', '-t', 'all', '-o',
                         'guid,createtxg,name', *(['-r'] if recurse else []),
                         target)):
        guid, txg, name = (row.split('\t', 2) + ['', ''])[:3]
        ids[name] = f'{guid}:{txg}'
    for name in ids:
        if '#' in name:
            fs, mark = name.split('#', 1)
            fs_id = ids.get(fs) or dataset_ids(fs, False).get(fs, '')
            ids[name] = f'{fs_id}#{mark}'
    return ids


def state_datasets(pools):
    """The datasets, snapshots and bookmarks in the suite's pools that are
    not suspended, and their IDs ("dsid <pool> <id>", see dataset_ids())."""
    found = []
    for pool in pools:
        for name, ident in dataset_ids(pool).items():
            if re.search('[/@#]', name):
                found += [f'dataset {name}', f'dsid {pool} {ident}']
    return found


def properties(*argv):
    """The rows of "zfs get" or "zpool get" with -H -p -o
    name,property,value,source: [(name, property, value, source)], but not
    the properties of a name with blanks in it.  A value may have tabs."""
    found = []
    for row in lines(out(*argv[:2], '-H', '-p', '-o',
                         'name,property,value,source', *argv[2:])):
        field = row.split('\t')
        if len(field) >= 4 and not re.search(r'\s', field[0] + field[1]):
            found.append((field[0], field[1], '\t'.join(field[2:-1]),
                          field[-1]))
    return found


def state_properties(pools):
    """The properties of the suite's pools that are not suspended, their
    vdevs and datasets (not snapshots):
        property <dataset> <property> <value>
        pool-property <pool> <property> <value>
        vdev-property <pool> <vdev> <property> <value>
    Of a dataset, the properties set on it, which zfs inherit resets, but
    not one that zfs inherit cannot reset set to its default.  Of a pool or
    vdev, all that can be set, as only a value sets one back; but not the
    version or features, which go only up."""
    found = []
    for pool in pools:
        found += [f'property {name} {prop} {value}'
                  for name, prop, value, _ in properties(
                      'zfs', 'get', '-r', '-t', 'filesystem,volume', '-s',
                      'local', 'all', pool)
                  if NOT_INHERITED.get(prop) != value]
        found += [f'pool-property {pool} {prop} {value}'
                  for _, prop, value, source in properties(
                      'zpool', 'get', 'all', pool)
                  if source in ('local', 'default') and
                  prop != 'version' and not prop.startswith('feature@')]
        found += [f'vdev-property {pool} {vdev} {prop} {value}'
                  for vdev, prop, value, source in properties(
                      'zpool', 'get', 'all', pool, 'all-vdevs')
                  if source in ('local', 'default')]
    return found


def parameters(module):
    """Where Linux has a module's tunables."""
    return f'/sys/module/{module}/parameters'


def choice(value):
    """The chosen value of "cycle [fastest] original", or the value."""
    return re.sub(r'.*\[([^]]*)\].*', r'\1', value)


def linux_tunable(name, text):
    """The state of a tunable (module/parameter) that reads as text.  For a
    choice like "cycle [fastest] original", keep the choice."""
    if name in UNSTABLE_TUNABLES:
        return []
    return [f'tunable {name} {choice(value)}'
            for value in lines(text) if value]


def sunos_tunable_sizes(symbols, names):
    """The lines of the tunable list: the name and size (in hex) of each of
    the named kernel variables in the output of mdb's ::nm."""
    sizes = []
    for line in lines(symbols):
        field = line.split('|')
        if len(field) >= 7 and 'OBJT' in field[2]:
            name = field[6].replace(' ', '')
            if name in names:
                sizes.append(f"{name} {re.sub('^0x0*', '', field[1])}")
    return sizes


def hygiene_dir_trusted():
    """Is HYGIENE_DIR a directory that only root can write, not a symbolic
    link that someone else made?"""
    try:
        st = os.lstat(HYGIENE_DIR)
    except OSError:
        return False
    return (stat.S_ISDIR(st.st_mode) and st.st_uid == os.geteuid() and
            not st.st_mode & 0o022)


def sunos_tunable_list():
    """The size of each tunable, found once per run."""
    try:
        os.mkdir(HYGIENE_DIR, 0o755)
    except FileExistsError:
        pass
    trusted = hygiene_dir_trusted()
    sizes = lines(read(TUNABLE_LIST)) if trusted else []
    if not sizes:
        # The kernel variables the tests change.  kmem_mtb_move is set with
        # mdb -kw by tests on some branches.
        names = {'kmem_mtb_move'}
        for top in (f'{STF_SUITE}/tests', f'{STF_SUITE}/include'):
            for path in find(top, stat.S_ISREG):
                names.update(TUNABLE_USE.findall(read(path)))
        symbols = out('mdb', '-k', stdin='::nm\n')
        sizes = sunos_tunable_sizes(symbols, names)
        if trusted:
            write(TUNABLE_LIST, sizes)
    # Only names go to mdb, where a line starting with ! runs a command.
    return {row[0]: row[1] for row in rows('\n'.join(sizes))
            if re.match('[a-z_0-9]+$', row[0])}


def sunos_tunables(mdb_output):
    """The state of the tunables that mdb printed with name/X or name/J."""
    values = [line.split(':') for line in lines(mdb_output)]
    return [f'tunable {v[0]} 0x{"".join(v[1].split())}'
            for v in values if len(v) == 2 and v[1].strip(' ')]


def state_tunables():
    if UNAME == 'Linux':
        return [line
                for module in ('zfs', 'spl')
                for path in find(parameters(module), lambda mode:
                                 stat.S_ISREG(mode) and mode & stat.S_IWUSR)
                for line in linux_tunable(
                    f'{module}/{os.path.basename(path)}', read(path))]
    if UNAME == 'FreeBSD':
        # -W leaves out the read-only ones, such as counters, which no test
        # can set.
        # For a choice like "cycle [fastest] original", keep the choice.
        return [f'tunable {name} {choice(value)}'
                for name, _, value in (line.partition('=') for line in
                                       lines(out('sysctl', '-W', '-e',
                                                 'vfs.zfs')))]
    if UNAME == 'SunOS':
        formats = {'4': 'X', '8': 'J'}
        prints = [f'{name}/{formats[size]}\n'
                  for name, size in sunos_tunable_list().items()
                  if size in formats]
        return sunos_tunables(out('mdb', '-k', stdin=''.join(prints)))


def set_tunable(name, value):
    if UNAME == 'Linux':
        module, _, parameter = name.partition('/')
        try:
            write(f'{parameters(module)}/{parameter}', [value])
        except OSError as e:
            raise Failed(str(e))
    elif UNAME == 'FreeBSD':
        must('sysctl', f'{name}={value}')
    elif UNAME == 'SunOS':
        fmt = {'4': 'W', '8': 'Z'}.get(sunos_tunable_list().get(name))
        if not fmt:
            raise Failed()
        must('mdb', '-kw', stdin=f'{name}/{fmt} {value}\n')


def arc_tunable():
    """The start of the names of the ARC's min and max tunables."""
    return {'Linux': 'zfs/zfs_arc_', 'FreeBSD': 'vfs.zfs.arc.'}.get(UNAME, '')


def arc_limits():
    """The ARC's limits, c_min and c_max, by name."""
    return {words(line)[1]: words(line)[2] for line in state_arc()}


def set_arc_limits(c_min, c_max):
    """Set the ARC's limits as set_arc_limits() in libtest.shlib does.  The
    ARC rejects or ignores a maximum at or below its current minimum, so
    lower the minimum out of its way first if needed."""
    tunable = arc_tunable()
    if int(c_max) <= int(arc_limits().get('c_min', '0')):
        # The smallest minimum the ARC accepts (2 << SPA_MAXBLOCKSHIFT)
        set_tunable(f'{tunable}min', str(32 << 20))
    set_tunable(f'{tunable}max', c_max)
    set_tunable(f'{tunable}min', c_min)


def zinject_handlers():
    """The words of each zinject handler: its id, its pool, ...; the last
    ones count the I/O it matched."""
    handlers = [words(line) for line in lines(out('zinject'))]
    return [h for h in handlers if h and re.match('[0-9]+$', h[0])]


def other_mounts():
    """Mounts that are not ZFS datasets: on disks, loop devices, zvols, or in
    the test directory."""
    return [(mnt, fstype, dev) for dev, mnt, fstype in mounts()
            if fstype != 'zfs' and
            (dev.startswith('/dev/') or under_basedir(mnt))]


def loop_devices():
    """"<device> <backing file>" for each loop device.  losetup pads the
    device names to the same width."""
    loops = []
    for line in lines(out('losetup', '-nO', 'NAME,BACK-FILE', '-l')):
        dev, _, backing = line.strip(' ').partition(' ')
        loops.append(f"{dev} {undeleted(backing.strip(' '))}".rstrip(' '))
    return loops


def swap_devices():
    if UNAME == 'Linux':
        text = read('/proc/swaps')
    elif UNAME == 'SunOS':
        text = out('swap', '-l')
    elif UNAME == 'FreeBSD':
        text = out('swapctl', '-l')
    return [row[0] for row in rows(text, skip=1)]


def dump_devices():
    """The dump device (illumos), as a list."""
    if UNAME != 'SunOS':
        return []
    return [row[2] for row in rows(out('dumpadm'))
            if row[:2] == ['Dump', 'device:']]


def lofi_devices():
    """[device, backing file] for each lofi device.  The file is between the
    device and the options, and may have blanks in it."""
    found = []
    for line in lines(out('lofiadm'))[1:]:
        dev, _, rest = line.strip(' \t').partition(' ')
        backing = rest.strip(' \t').rsplit(None, 1)
        if dev and len(backing) == 2:
            found.append([dev, backing[0]])
    return found


def md_devices():
    """[device, backing file] for each md device ("-" if it has none).  The
    fields are separated by tabs; the file may have blanks in it."""
    fields = [line.split('\t') for line in lines(out('mdconfig', '-lv'))]
    return [[row[0].strip(' '), row[3].strip(' ')] for row in fields
            if len(row) >= 4]


def state_devices():
    state = [f'swap {dev}' for dev in swap_devices()]
    state += [f'dump {dev}' for dev in dump_devices()]
    if UNAME == 'Linux':
        state += [f'loop {loop}' for loop in loop_devices()]
        state += [f'dm {row[0]}' for row in rows(out('dmsetup', 'ls'))
                  if row[0] != 'No']
        if os.path.isdir('/sys/module/scsi_debug'):
            state.append('module scsi_debug')
        # A write to /dev/zvol/... before udev makes the link leaves a
        # regular file there that udev never replaces.
        state += [f'zvolfile {f}' for f in find('/dev/zvol', stat.S_ISREG)]
    elif UNAME == 'SunOS':
        state += [f'lofi {dev} {backing}' for dev, backing in lofi_devices()]
    elif UNAME == 'FreeBSD':
        state += [f'md {dev} {backing}' for dev, backing in md_devices()]
    return state


def accounts():
    """The name and home directory of each user."""
    users = [line.split(':') for line in lines(read('/etc/passwd'))]
    return [(user[0], (user + [''] * 5)[5]) for user in users]


def groups():
    return [line.split(':')[0] for line in lines(read('/etc/group'))]


def test_files():
    """The files and directories the tests made in the test directory."""
    try:
        names = os.listdir(BASEDIR)
    except OSError:
        names = []
    return [name for name in lines('\n'.join(names))
            if not NOT_TEST_FILES.fullmatch(name)]


def state_misc():
    hostid = out('hostid').rstrip('\n')
    state = [f'hostid {hostid}']
    state += [f'user {user} {home}' for user, home in accounts()]
    state += [f'group {group}' for group in groups()]
    if UNAME == 'SunOS':
        state += [f'share {row[1]}' for row in rows(out('share'))]
    else:
        exports = (lines(read('/etc/exports.d/zfs.exports')) +
                   lines(read('/etc/zfs/exports')))
        state += [f'share {words(line)[0]}' for line in exports
                  if not line.startswith('#') and words(line)]
    # An in-tree build runs zed as lt-zed.
    if ok('pgrep', '-x', 'zed') or ok('pgrep', '-x', 'lt-zed'):
        state.append('process zed')
    return state + [f'file {name}' for name in test_files()]


def state_arc():
    """The ARC's size limits.  Writing 0 to zfs_arc_max or zfs_arc_min does not
    undo an earlier non-zero value, so the limits can stay changed while the
    tunables read as before."""
    if UNAME == 'Linux':
        return [f'arc {row[0]} {row[2]}'
                for row in rows(read('/proc/spl/kstat/zfs/arcstats'))
                if row[0] in ('c_max', 'c_min')]
    if UNAME == 'SunOS':
        stats = out('kstat', '-p', 'zfs:0:arcstats:c_max',
                    'zfs:0:arcstats:c_min')
    elif UNAME == 'FreeBSD':
        stats = out('sysctl', 'kstat.zfs.misc.arcstats.c_max',
                    'kstat.zfs.misc.arcstats.c_min')
    return [f"arc {re.sub('.*[:.]', '', row[0].rstrip(':'))} {row[1]}"
            for row in rows(stats)]


def state():
    """The state, sorted as sort does in the C locale."""
    pools = imported_pools()
    test_pools = [pool for pool in pools if is_test_pool(pool)]
    suspended = [pool for pool in test_pools if pool_suspended(pool)]
    live = [pool for pool in test_pools if pool not in suspended]
    found = ([f'pool {pool}' for pool in pools] +
             [f'suspended {pool}' for pool in suspended] +
             state_datasets(live) + state_properties(live) +
             [f'label {pool} {path}' for pool, path in exported_labels()] +
             state_tunables() + state_arc() +
             ['zinject ' + ' '.join((h + [''])[:2])
              for h in zinject_handlers()] +
             ['mount ' + ' '.join(escape(field) for field in mount)
              for mount in other_mounts()] +
             state_devices() + state_misc())
    return sorted(set('\n'.join(found).split('\n')), key=os.fsencode)


#
# The leak check: what changed since the last check, which changes
# to report, and how to undo them.
#

def key(line):
    """What identifies a state line; the rest of the line is its value."""
    field = words(line) + ['', '', '']
    if field[0] in ('hostid', 'dump'):
        return field[0]
    if field[0] in ('tunable', 'arc'):
        return f'{field[0]} {field[1]}'
    if field[0] in PROPERTY_KEYS:
        return ' '.join(field[:PROPERTY_KEYS[field[0]]])
    return line


def value(line):
    return line[len(key(line)) + 1:]


def of_kind(state, kind):
    """What follows "<kind> " in the lines of state of that kind."""
    prefix = f'{kind} '
    return [line[len(prefix):] for line in state if line.startswith(prefix)]


def pool_of(dataset):
    """The pool of a dataset, snapshot or bookmark."""
    return re.split('[/@#]', dataset)[0]


class Change:
    """One difference between two states: a state line that is new ("leaked"),
    is gone ("removed"), or has another value than the line it was
    ("changed").  The text is what the check reports:
        leaked <line>
        removed <line>
        changed <type> <name> <old> -> <new>
    """
    def __init__(self, what, line, was=None):
        self.what = what
        self.line = line
        self.was = was
        self.kind, self.name = (words(line) + ['', ''])[:2]
        # The line without its type: "<name> [value]".
        self.rest = line[len(self.kind) + 1:]
        self.text = f'{what} {line}'
        if what == 'changed':
            self.text = f'changed {key(line)} {value(was)} -> {value(line)}'


def state_diff(old, new):
    """The changes from the old state to the new one, sorted by text."""
    was = {key(line): line for line in old}
    now = {key(line) for line in new}
    changes = [Change('leaked', line) for line in new if key(line) not in was]
    changes += [Change('changed', line, was[key(line)]) for line in new
                if was.get(key(line), line) != line]
    changes += [Change('removed', line) for k, line in was.items()
                if k not in now]
    return sorted(changes, key=lambda change: os.fsencode(change.text))


def to_report(changes, base, group_base, reported, is_test):
    """Leave out the changes that are not the leak of the script that just
    ran.  base and group_base are the states before the first script of
    this statefile and of the group, reported is what was reported before,
    and is_test says that the script is a test, not a setup or cleanup."""
    gone = {change.name for change in changes if change.kind == 'pool'}
    made = {change.rest for change in changes if change.kind == 'dataset'}

    def went_with_its_holder(change):
        """Is this the property of a dataset, pool or vdev made or destroyed?
        A pool or vdev has every property that can be set but a user
        property: another one comes or goes with it."""
        if change.kind == 'property':
            return change.name in made or pool_of(change.name) in gone
        prop = words(change.line)[PROPERTY_KEYS[change.kind] - 1]
        return (change.name in gone or
                (change.what != 'changed' and ':' not in prop))

    def skip(change):
        what = change.what
        line = change.line
        return (
            # The tests of a group may set the hostid, which its setup
            # saves and its cleanup restores (mmp): check it for the whole
            # group.
            (is_test and what == 'changed' and change.kind == 'hostid') or
            # What the group setup made is the group to manage (a test that
            # destroys it is left to the tests after it), and what an
            # earlier test made was a leak by that test.  A property
            # unset is changed, not destroyed.
            (what == 'removed' and line not in group_base and
             change.kind not in PROPERTY_KEYS) or
            # Something there before the first test is not a leak.
            (what == 'leaked' and line in base) or
            # Setup recreates the testdir* mount points.
            (what == 'removed' and change.kind == 'file' and
             TEST_MOUNT_DIRS.fullmatch(change.rest)) or
            # The IDs only tell renamed datasets from leaked ones.
            change.kind == 'dsid' or
            # Reported before and not undone: do not blame the group
            # cleanup.
            change.text.strip(' \t') in reported or
            # The datasets of a pool made or destroyed went with it.
            (change.kind == 'dataset' and pool_of(change.name) in gone) or
            (change.kind in PROPERTY_KEYS and went_with_its_holder(change)) or
            # A leaked pool that is suspended is reported as a pool.
            (change.kind == 'suspended' and change.name in gone) or
            # A label that a test removed, or that a pool imported before
            # left when it was exported, which is reported as the pool.
            (change.kind == 'label' and
             (what != 'leaked' or change.name in gone)))

    return [change for change in changes if not skip(change)]


def still_true(text, now):
    """Does a reported change still describe the state now (a set of
    lines)?  A leak that is gone, e.g. removed by a cleanup, may come back
    from a later test, which is then to blame for it."""
    what, _, rest = text.partition(' ')
    if what == 'leaked':
        return rest in now
    if what == 'removed':
        return rest not in now
    if what == 'changed':
        return any(rest.startswith(f'{key(line)} ') and
                   rest.endswith(f' -> {value(line)}') for line in now)
    return True


def file_owner(path):
    try:
        uid = os.lstat(path).st_uid
        return pwd.getpwuid(uid).pw_name
    except OSError as e:
        raise Failed(str(e))
    except KeyError:
        return str(uid)


def undo(change, known=frozenset(), recorded=None):
    """Undo one change, if it is safe without knowing the test: put tunables
    back, and remove what the test added and the suite owns.  known is the
    (pool, ID) of each dataset that was there before (see dataset_ids()),
    recorded the value of each ARC limit and tunable before, by key.
    Raise Failed if it was not undone.  Return what to report if it was
    partly undone, else None."""
    def owned(is_ours):
        # Only undo a change to something that is the suite's.
        if not is_ours:
            raise Failed()

    op = f'{change.what} {change.kind}'
    name = change.name
    if op == 'changed arc':
        restore_arc(recorded or {})
    elif op == 'changed tunable':
        set_tunable(name, value(change.was))
    elif op == 'leaked zinject':     # zinject <id> <pool>
        owned((words(change.rest) + ['', ''])[1] not in KEEP_POOLS)
        must('zinject', '-c', name)
    elif op == 'leaked mount':      # mount <mountpoint> <fstype> <special>
        # Its fields may have blanks in them: find the mount it is.
        found = [mount for mount in other_mounts()
                 if ' '.join(escape(field) for field in mount) == change.rest]
        owned(len(found) == 1 and is_test_mount(*found[0]))
        unmount(found[0][0])
    elif op == 'leaked dataset':
        # Names may have spaces.  Its descendants and clones are leaks
        # too, and may be gone already.
        dataset = change.rest
        owned(pool_of(dataset) not in KEEP_POOLS)
        if ok('zfs', 'list', '-t', 'all', dataset):
            # A dataset that was there before, renamed (or a snapshot moved
            # by "zfs promote"), may be it or under it: leave it.
            recurse = not re.search('[@#]', dataset)
            ids = dataset_ids(dataset, recurse).values()
            if {(pool_of(dataset), ident) for ident in ids} & known:
                return 'left: it holds a dataset that was there before'
            # Not -R: a dataset that was there before may be a clone of
            # it (after "zfs promote"), and must be left.
            must('zfs', 'destroy', *(['-rf'] if recurse else []), dataset)
    elif op == 'leaked pool':
        # After the tunables, which may have suspended it.
        owned(name not in KEEP_POOLS and is_test_pool(name))
        destroy_pool(name)
    elif change.kind == 'property':     # property <dataset> <property> <value>
        prop = words(change.line)[2]
        owned(pool_of(name) not in KEEP_POOLS)
        if change.what != 'leaked':
            must('zfs', 'set', f'{prop}={value(change.was or change.line)}',
                 name)
        elif prop in NOT_INHERITED:
            # Not quota=0, which zfs set refuses.
            default = NOT_INHERITED[prop]
            must('zfs', 'set',
                 f'{prop}={"none" if default == "0" else default}', name)
        else:
            must('zfs', 'inherit', prop, name)
    elif change.kind in ('pool-property', 'vdev-property'):
        # <kind> <pool> [<vdev>] <property> <value>
        field = words(change.line)
        where = field[1:PROPERTY_KEYS[change.kind] - 1]
        owned(name not in KEEP_POOLS)
        prop = field[len(where) + 1]
        was = '' if change.what == 'leaked' else value(change.was or
                                                       change.line)
        # Setting nothing removes a user property and unsets a string
        # that was not set ("-"); "none" unsets a number.
        if was == '-' and ok('zpool', 'set', f'{prop}=', *where):
            return None
        must('zpool', 'set', f"{prop}={'none' if was == '-' else was}",
             *where)
    elif op == 'leaked label':      # label <pool> <path>
        path = change.rest[len(name) + 1:]
        owned((name, path) in exported_labels())
        must('zpool', 'labelclear', '-f', path)
    elif op == 'changed dump':
        must('dumpadm', '-d', value(change.was).strip())
    elif op == 'leaked process':
        # A test zed (zed_start()) left running, not some other zed.
        owned(name == 'zed' and ok('pgrep', '-f', test_zed_pattern()))
        must('pkill', '-f', test_zed_pattern())
    elif change.what == 'leaked' and change.kind in DETACH:  # <dev> <file>
        owned(is_suite_file(change.rest[len(name) + 1:], DEVICE_FILES))
        must(*DETACH[change.kind], name)
    elif op == 'leaked swap':
        owned(is_test_swap(name))
        must(*(['swap', '-d'] if UNAME == 'SunOS' else ['swapoff']), name)
    elif op == 'leaked user':       # user <name> <home>
        home = (words(change.line) + ['', ''])[2]
        owned(is_test_home(name, home))
        del_account('user', name)
        must('rm', '-rf', home)
    elif op == 'leaked group':
        owned(name in TEST_GROUPS)
        del_account('group', name)
    elif op == 'leaked zvolfile':
        owned(name.startswith('/dev/zvol/'))
        must('rm', '-f', name)
    elif op == 'leaked module':
        must('modprobe', '-r', name)
    elif op == 'leaked file':
        # Package managers, editors and builds also keep files in the test
        # directory (/var/tmp by default), which come and go while a test
        # runs.  Remove only a saved tunable, which fails the next test that
        # saves it, and a test file system's mount point, which fails the
        # next setup that makes it.
        path = f'{BASEDIR}/{change.rest}'
        if SAVED_TUNABLE.fullmatch(change.rest):
            owned(os.path.isfile(path) and not os.path.islink(path) and
                  file_owner(path) == 'root')
            must('rm', '-f', path)
            return None
        if TESTDIRS.fullmatch(change.rest):
            owned(not mounted_under(path))
            # A leaked pool that could not be destroyed may be on it.
            busy = in_use_under(path, files_in_use())
            if busy:
                raise Failed(f'a pool or device uses {busy}')
            must('rm', '-rf', path)
            return None
        # Of another file, clear a test pool's label, which a later test's
        # "zpool import -d $TEST_BASE_DIR" would find, and leave the file.
        files = vdev_sized_files([path])
        stale = stale_test_labels(files, files_in_use()) if files else []
        owned(stale)
        for vdev, _ in stale:
            must('zpool', 'labelclear', '-f', vdev)
        pools = ' '.join(sorted({pool for _, pool in stale}))
        return f'cleared the label of pool {pools}; left the file'
    else:
        raise Failed()
    return None


UNDONE = ' (undone)'


def restore_arc(recorded):
    """Set the ARC's limits, then their tunables, back as recorded holds
    them, as restore_arc_limits() in libtest.shlib does: writing a tunable's
    0 back alone leaves the limits as the test set them."""
    def now():
        limits = arc_limits()
        return (limits.get('c_min', ''), limits.get('c_max', ''))

    tunable = arc_tunable()
    limits = (recorded.get('arc c_min'), recorded.get('arc c_max'))
    if not tunable or None in limits:
        raise Failed()
    if now() != limits:
        set_arc_limits(*limits)
    for n in ('max', 'min'):
        if f'tunable {tunable}{n}' in recorded:
            set_tunable(f'{tunable}{n}', recorded[f'tunable {tunable}{n}'])
    if now() != limits:
        raise Failed('ARC limits are {} and {}'.format(*now()))


def undo_result(change, known=frozenset(), recorded=None):
    """Undo a change, and return what to add to its report."""
    try:
        note = undo(change, known, recorded)
    except Failed as e:
        error = ' '.join(str(e).split())
        return f' (undo failed: {cut(error, ERROR_BYTES)})' if error else ''
    return f' ({note})' if note else UNDONE


def ps(pid, column):
    """A column of ps for one process; nothing if it is gone, or if this ps
    cannot print it."""
    return out('ps', '-o', f'{column}=', '-p', pid).rstrip('\n')


def process_state(pid):
    """The state of a process, as ps prints it: D, R, S, Z and so on."""
    return ps(pid, 'state' if UNAME == 'FreeBSD' else 's')


def check_processes(statefile, label, pgid, report_only):
    """Report and kill the processes a test left running, e.g. background
    jobs.  The runner starts each test in a process group of its own."""
    zed_was_running = 'process zed' in lines(read(statefile))
    for pid in out('pgrep', '-g', pgid).split():
        # Skip a zombie: it holds nothing, and init reaps it, e.g. a
        # subshell that the test's shell left when it exited.
        state = process_state(pid)
        if state.startswith('Z'):
            continue
        # Nothing from ps: the process exited since pgrep, or ps cannot
        # describe it (busybox ps has no -p).  Report it unless it exited.
        args = ps(pid, 'args')
        if not (state and args) and not ok('kill', '-0', pid):
            continue
        # A test may restart the zed that was running before it (zed_stop,
        # then zed_start).
        command = ps(pid, 'comm')
        if command in ('zed', 'lt-zed') and zed_was_running:
            continue
        leak = f'{label}: leaked process {pid} {cut(args or "?", ARGS_BYTES)}'
        if report_only:
            print(leak)
            continue
        run('kill', '-9', pid)
        # A process stuck in the kernel does not die.
        for _ in range(10):
            if not ok('kill', '-0', pid):
                break
            time.sleep(0.5)
        if ok('kill', '-0', pid):
            print(f'{leak} (undo failed: still running, state '
                  f'{process_state(pid) or "?"})')
        else:
            print(leak + UNDONE)


def is_empty_testdir(change, remove):
    """Setup recreates the testdir* mount points, so an empty one left behind
    does no harm.  Remove it (rmdir removes only an empty directory), without
    a report."""
    if not (change.what == 'leaked' and change.kind == 'file' and
            TEST_MOUNT_DIRS.fullmatch(change.rest)):
        return False
    path = f'{BASEDIR}/{change.rest}'
    try:
        if remove:
            os.rmdir(path)
            return True
        return not (os.path.islink(path) or os.listdir(path))
    except OSError:
        return False


def still_reported(statefile, now, update=True):
    """The changes reported before that the state now still shows.  Forget
    the others (if update): a leak that is gone, e.g. removed by a cleanup
    or by a group's setup, is a new leak if it comes back."""
    reported = os.path.join(os.path.dirname(statefile), '.leakcheck-reported')
    was_reported = lines(read(reported))
    current = {line.strip(' \t') for line in now}
    still = [text for text in was_reported if still_true(text, current)]
    if update and still != was_reported:
        write(reported, still)
    return still


def record(statefile):
    """Save the state that check compares with, before a test or a group
    starts.  <statefile>.base keeps it for the whole test or group."""
    # Remove the last group's statefiles first, so that if this record
    # fails, the next check records instead of comparing with them.
    for path in (statefile, f'{statefile}.base'):
        if os.path.lexists(path):
            os.unlink(path)
    now = state()
    still_reported(statefile, now)
    write(f'{statefile}.base', now)
    write(statefile, now)


def check(statefile, label, pgid='', group='', report_only=False):
    if pgid:
        check_processes(statefile, label, pgid, report_only)

    was = lines(read(statefile))

    def state_held():
        """The state, with the datasets and properties of the pools that
        are suspended as they were: they can't be listed, and when the pool
        resumes, the ones that differ are the changes."""
        new = state()
        held = set(of_kind(new, 'suspended'))
        new += [f'dataset {ds}' for ds in of_kind(was, 'dataset')
                if pool_of(ds) in held]
        new += [f'dsid {ds}' for ds in of_kind(was, 'dsid')
                if ds.split(' ')[0] in held]
        new += [line for line in was if line.split(' ')[0] in PROPERTY_KEYS
                and pool_of(words(line)[1]) in held]
        return sorted(set(new), key=os.fsencode)

    if not os.path.isfile(statefile):
        # There is nothing to compare with: say so, so that a caller that
        # did not record first finds out.
        print(f'{label}: no state was recorded before it; recording it now')
        record(statefile)
        return

    now = state_held()
    base = f'{statefile}.base'

    group_base = f'{group}.base'
    if not os.path.isfile(group_base):
        group_base = base
    reported = os.path.join(os.path.dirname(statefile), '.leakcheck-reported')
    still = still_reported(statefile, now, update=not report_only)
    changes = to_report(
        state_diff(was, now), set(lines(read(base))),
        set(lines(read(group_base))), set(still),
        is_test=bool(pgid))     # Only a test's check has a pgid.
    known = {tuple(ds.split(' ', 1)) for ds in of_kind(was, 'dsid')}
    recorded = {key(line): value(line) for line in was
                if line.startswith(('arc ', 'tunable '))}

    def undo_order(change):
        if change.kind not in UNDO_ORDER:
            return (len(UNDO_ORDER), 0)
        depth = 0
        if change.kind == 'mount':      # Unmount the deepest first.
            depth = -change.rest.rsplit(' ', 2)[0].count('/')
        elif change.kind == 'dataset':  # Snapshots after file systems.
            depth = bool(re.search('[@#]', change.rest))
        return (UNDO_ORDER.index(change.kind), depth)

    def report(change, result):
        text = change.text.strip(' \t')
        print(f'{label}: {text}{result}')
        if result != UNDONE:
            write(reported, [text], mode='ab')

    failed, destroyed = {}, False
    for change in sorted(changes, key=undo_order):
        if is_empty_testdir(change, remove=not report_only):
            continue
        result = '' if report_only else undo_result(change, known, recorded)
        destroys = (change.kind == 'dataset' or
                    change.kind == 'pool' and change.what == 'leaked')
        if destroys and result != UNDONE and not report_only:
            failed[change] = result     # Reported after the retries below.
            continue
        destroyed |= destroys and result == UNDONE
        report(change, result)
    # A leaked file system cannot be destroyed while a clone of it is left,
    # nor a pool while a pool on its zvol is, which may come after it: try
    # again while that helps.
    retry = list(failed) if destroyed else []
    while retry:
        failed.update((change, undo_result(change, known, recorded))
                      for change in retry)
        left = [change for change in retry if failed[change] != UNDONE]
        retry = left if len(left) < len(retry) else []
    for change, result in failed.items():
        report(change, result)
    # With no changes, nothing was undone or removed: the state is as found.
    write(statefile, state_held() if changes and not report_only else now)


#
# The pre-flight check.
#

def is_whole_disk(dev):
    """Is a DISKS entry a whole disk (or a file, loop or multipath device),
    not a partition or a device on top of one?"""
    if dev.startswith('/') and os.path.isfile(dev):
        return True
    if UNAME == 'Linux':
        path = os.path.realpath(dev if dev.startswith('/') else f'/dev/{dev}')
        kind = out('lsblk', '-dno', 'TYPE', path).strip()
        return kind in ('', 'disk', 'loop', 'mpath')
    name = dev.split('/')[-1]
    if UNAME == 'FreeBSD':
        provider = dev[len('/dev/'):] if dev.startswith('/dev/') else dev
        if provider in geom_disks():
            return provider not in geom_partitions()
        return re.sub(r'[ps][0-9]+[a-h]?$', '', name) == name
    return disk_of(dev) == name


def uses_test_disk(pool):
    return any(is_test_disk(vdev) for vdev in pool_vdevs(pool))


def disk_paths(disk):
    """The device paths of a disk and its partitions or slices."""
    if UNAME == 'Linux':
        return out('lsblk', '-lnpo', 'NAME', f'/dev/{disk}').split()
    if UNAME == 'SunOS':
        slices = [f'/dev/rdsk/{disk}s{s}'
                  for s in (0, 1, 2, 3, 4, 5, 6, 8)]
        return ([f'/dev/rdsk/{disk}p0'] +
                [path for path in slices if os.path.exists(path)])
    if UNAME == 'FreeBSD':
        return sorted(path for path in glob.glob(f'/dev/{glob.escape(disk)}*')
                      if disk_of(path) == disk)


class Preflight:
    """The pre-flight checks."""

    # What fix() can do that is not a command.
    actions = {'destroy_pool': destroy_pool, 'del_account': del_account,
               'set_tunable': set_tunable, 'set_arc_limits': set_arc_limits,
               'unmount': unmount}

    def __init__(self, dryrun=False):
        self.dryrun = dryrun
        self.problems = 0
        self.cleaned = 0

    def problem(self, text):
        """Something is wrong that we leave alone: the run must not start."""
        msg(f'PROBLEM: {text}')
        self.problems += 1

    def fix(self, what, *command, last=True):
        """Run a cleanup command, or only say what it would be with -n.
        Return whether it is done.  If it fails and is not the last try,
        it is not a problem yet."""
        shown = ' '.join(command)
        if self.dryrun:
            self.problem(f'{what} (would run: {shown})')
            return True
        try:
            if command[0] in self.actions:
                self.actions[command[0]](*command[1:])
            else:
                must(*command)
        except Failed:
            if last:
                self.problem(f'{what} (failed: {shown})')
            return False
        msg(f'cleaned: {what} ({shown})')
        self.cleaned += 1
        return True

    def check_env(self):
        runner = (r'^[^ ]*python[0-9.]* [^ ]*'
                  r'(test-runner\.py|/bin/run)( |$)')
        if ok('pgrep', '-f', runner):
            running = ''.join(lines(out('pgrep', '-fl', runner))[:1])
            self.problem(f'another test runner is running: {running}')
        disks = [d for disk in DISKS.split() for d in disks_of(disk)]
        dups = sorted({disk for disk in disks if disks.count(disk) > 1})
        if dups:
            self.problem(f"DISKS lists {' '.join(dups)} more than once")
        # The suite takes the whole disk of each entry as its own.
        for dev in DISKS.split():
            if not is_whole_disk(dev):
                self.problem(f'DISKS includes {dev}, which is not a whole '
                             'disk; the suite would take all of '
                             f'{" ".join(disks_of(dev))}')
        if SUDO_USER in TEST_USERS:
            self.problem(f'the tests create and delete user {SUDO_USER}; '
                         'run the suite as another user')
        df = words((lines(out('df', '-k', BASEDIR)) or [''])[-1])
        avail = df[-3] if len(df) > 2 else ''
        if re.match('[0-9]+$', avail) and int(avail) < 2 * 1024 * 1024:
            self.problem(f'only {int(avail) // 1024} MB free in {BASEDIR}')

        # A disk in $DISKS that holds a file system mounted outside the test
        # directory, swap or dump is not the suite's: DISKS is wrong, e.g.
        # because device names changed at boot.
        for dev, mnt, fstype in mounts():
            if (dev.startswith('/dev/') and fstype != 'zfs' and
                    not under_basedir(mnt) and is_test_disk(dev)):
                self.problem(f"DISKS includes {' '.join(test_disks_of(dev))}, "
                             f'which has {mnt} mounted; check DISKS')
        for dev in swap_devices() + dump_devices():
            if not is_zvol(dev) and is_test_disk(dev):
                self.problem(f"DISKS includes {' '.join(test_disks_of(dev))}, "
                             'which holds swap or dump; check DISKS')

    def check_foreign_pools(self):
        """Imported pools that are not the suite's but are in its way."""
        imported = imported_pools()
        for pool in imported:
            if pool in KEEP_POOLS:
                if uses_test_disk(pool):
                    self.problem(f'kept pool {pool} uses DISKS' if KEEP else
                                 f'pool {pool} uses DISKS, but is not a '
                                 'test pool; check DISKS')
            elif is_test_pool(pool):
                pass
            elif pool.startswith('testpool') or uses_test_disk(pool):
                self.problem(' '.join(
                    [f'pool {pool} uses devices outside DISKS and the test '
                     'directory:'] + pool_vdevs(pool)))
            elif UNAME == 'SunOS':
                # default_cleanup destroys every pool not in KEEP.
                self.problem(f'pool {pool} is not in KEEP; the suite would '
                             'destroy it')
        # clean_disks() clears the labels on DISKS, also an exported pool's.
        # An exported pool may have the name of one that is imported: tell
        # them apart by GUID.
        guids = set(out('zpool', 'get', '-H', '-o', 'value', 'guid').split())
        for disk in test_disks():
            for path in disk_paths(disk):
                pool, guid = label(path)
                if pool in KEEP_POOLS and guid not in guids:
                    self.problem(f'{path} has a label of kept pool {pool}; '
                                 'check DISKS and KEEP')
        # clean_files() removes the run's vdev files.
        for path in run_files():
            pool, guid = label(path) if os.path.isfile(path) else (None, None)
            if pool in KEEP_POOLS and guid not in guids:
                self.problem(f'{path} has a label of kept pool {pool}; '
                             'check FILES and KEEP')

    def clean_zinject(self):
        for handler in zinject_handlers():
            ident, pool = (handler + [''])[:2]
            if pool in KEEP_POOLS:
                msg(f'note: zinject handler {ident} on kept pool {pool}')
            else:
                self.fix(f'zinject handler {ident} on {pool}',
                         'zinject', '-c', ident)

    def clean_mounts(self):
        # The deepest first: a file system mounted in another keeps it busy.
        for mnt, fstype, dev in sorted(other_mounts(), reverse=True,
                                       key=lambda m: m[0].count('/')):
            if is_test_mount(mnt, fstype, dev):
                self.fix(f'{fstype} mount of {dev} on {mnt}', 'unmount', mnt)
            elif under_basedir(mnt) or is_test_vdev(dev):
                msg(f'note: {fstype} mount of {dev} on {mnt} is not the '
                    "suite's; left alone")

    def clean_swap(self):
        """Swap and dump devices on test pools' zvols keep the pools busy."""
        swapoff = ['swap', '-d'] if UNAME == 'SunOS' else ['swapoff']
        for dev in swap_devices():
            if is_test_swap(dev):
                self.fix(f'swap on {dev}', *(swapoff + [dev]))
        for dev in dump_devices():
            if not is_test_vdev(dev):
                continue
            # Move it to the dump zvol of a pool that stays.
            kept = [path for path in sorted(glob.glob('/dev/zvol/dsk/*/dump'))
                    if zvol_pool(path) in KEEP_POOLS]
            if kept:
                self.fix(f'dump device on {dev}', 'dumpadm', '-d', kept[0])
            else:
                self.problem(f'dump device is {dev}; move it with dumpadm -d')

    def clean_pools(self):
        """Destroy the pools the suite created and left behind; more than one
        pass for pools on other test pools' zvols."""
        done = set()
        for last in (False, False, True):
            for pool in imported_pools():
                if (pool in KEEP_POOLS or pool in done or
                        not is_test_pool(pool)):
                    continue
                health = pool_health(pool)
                if pool_suspended(pool):
                    health = 'SUSPENDED'
                if health in ('ONLINE', 'DEGRADED'):
                    if self.fix(f'destroy leftover pool {pool}',
                                'destroy_pool', pool, last=last):
                        done.add(pool)
                elif last:
                    self.problem(f'leftover pool {pool} is {health}; clear '
                                 'it or reboot')

    def clean_devices(self):
        """Loop, lofi and md devices on the suite's files in the test
        directory, and scsi_debug.  Not those in DISKS, in swap, or under a
        pool that is left: a kept pool, or one that could not be destroyed."""
        used = set(test_disks())
        for pool in imported_pools():
            for vdev in pool_vdevs(pool):
                used |= devices_under(vdev)
        for dev in swap_devices():
            if dev.startswith('/dev/'):
                used |= devices_under(dev)

        def ours(dev, backing):
            if not is_suite_file(backing, DEVICE_FILES):
                if under_basedir(backing):
                    msg(f"note: {dev} on {backing} is not the suite's; left "
                        'alone')
                return False
            if {dev.split('/')[-1], disk_of(dev)} & used:
                msg(f'note: {dev} on {backing} is in DISKS, a pool or swap; '
                    'left alone')
                return False
            return True

        if UNAME == 'Linux':
            for loop in loop_devices():
                dev, _, backing = loop.partition(' ')
                if not ours(dev, backing):
                    continue
                for dm in [row[0] for row in rows(out('dmsetup', 'ls'))]:
                    deps = out('dmsetup', 'deps', '-o', 'devname', dm)
                    if f"({dev.split('/')[-1]})" in deps:
                        self.fix(f'dm device {dm} on {dev}',
                                 'dmsetup', 'remove', dm)
                self.fix(f'loop device {dev} on {backing}',
                         'losetup', '-d', dev)
            if os.path.isdir('/sys/module/scsi_debug'):
                held = sorted(scsi_debug_disks() & used)
                if held:
                    msg(f"note: scsi_debug has {' '.join(held)}, in DISKS, "
                        'a pool or swap; left loaded')
                else:
                    self.fix('scsi_debug module loaded',
                             'modprobe', '-r', 'scsi_debug')
            for path in find('/dev/zvol', stat.S_ISREG):
                self.fix(f'regular file {path} in /dev/zvol',
                         'rm', '-f', path)
        elif UNAME == 'SunOS':
            for dev, backing in lofi_devices():
                if ours(dev, backing):
                    self.fix(f'lofi device {dev} on {backing}',
                             'lofiadm', '-d', dev)
        elif UNAME == 'FreeBSD':
            for dev, backing in md_devices():
                if ours(dev, backing):
                    self.fix(f'md device {dev} on {backing}',
                             'mdconfig', '-d', '-u', dev)

    def clean_disks(self):
        """Labels of exported or destroyed pools make "zpool import" find more
        than the test expects."""
        for disk in test_disks():
            for path in disk_paths(disk):
                if ok('zdb', '-l', path):
                    self.fix(f'ZFS label on {path}',
                             'zpool', 'labelclear', '-f', path)

    def check_cachefile(self):
        """Pools in the cache file that are not imported come back at the next
        boot."""
        cache = '/etc/zfs/zpool.cache'
        if not os.path.isfile(cache):
            return
        imported = imported_pools()
        for line in lines(out('zdb', '-C', '-U', cache)):
            pool = line[:-1].strip()
            if re.match('[^ \t].*:$', line) and pool not in imported:
                msg(f'note: pool {pool} is in {cache} but not imported; the '
                    'next boot will try to import it')

    def clean_tunables(self):
        # Find the tunables again: the kernel may have changed since the
        # last run.
        if (not self.dryrun and hygiene_dir_trusted() and
                os.path.exists(TUNABLE_LIST)):
            os.remove(TUNABLE_LIST)

        # Tunables that save_tunable() saved and an aborted test did not
        # restore.  Only Linux and FreeBSD have save_tunable(): illumos tests
        # keep the old value in a variable, and an aborted test's change
        # shows up in the leak check instead.
        if UNAME == 'SunOS':
            return
        column = {'FreeBSD': 1, 'Linux': 2}[UNAME]
        names = {row[0]: row[column] for row in rows(
            read(f'{STF_SUITE}/include/tunables.cfg'))}
        # save_arc_limits() saves the ARC's limits too, which
        # restore_arc_limits() sets back before the tunables.
        arc_saved = [f'{BASEDIR}/tunable-arc_c_min',
                     f'{BASEDIR}/tunable-arc_c_max']
        arc_done = self.clean_arc_limits(arc_saved)
        for path in sorted(glob.glob(f'{glob.escape(BASEDIR)}/tunable-*')):
            if path in arc_saved or not self.saved_file_ours(path):
                continue
            saved = path.split('/tunable-')[-1]
            if saved in ('ARC_MAX', 'ARC_MIN') and not arc_done:
                continue        # restore_arc_limits() needs it.
            name = names.get(saved, '')
            if name in ('', 'UNSUPPORTED'):
                self.problem(f'{path} saves a tunable that this script '
                             'cannot restore; restore it and remove the file')
                continue
            if UNAME == 'Linux':
                tunable = f'zfs/{name}'
                new = read(f"{parameters('zfs')}/{name}")
            elif UNAME == 'FreeBSD':
                tunable = f'vfs.zfs.{name}'
                new = out('sysctl', '-n', tunable)
            old = read(path).rstrip('\n')
            new = new.rstrip('\n')
            if new != old and not self.fix(
                    f'tunable {tunable} is {new}, saved {old}',
                    'set_tunable', tunable, old):
                continue        # Keep what it should be.
            self.fix(f'saved tunable file {path}', 'rm', '-f', path)

    def saved_file_ours(self, path):
        """Is a file that a test saved one that only root can have
        written?  Anyone can make a file in /var/tmp: trust only ours."""
        try:
            st = os.lstat(path)
        except OSError:
            return False
        if (not stat.S_ISREG(st.st_mode) or st.st_uid != os.geteuid() or
                st.st_nlink != 1 or st.st_mode & 0o022):
            self.problem(f'{path} is not a regular file that only root can '
                         'write; check it and remove it')
            return False
        return True

    def clean_arc_limits(self, paths):
        """Set back the ARC limits that save_arc_limits() saved in paths
        (c_min, c_max), as restore_arc_limits() does, and remove the files.
        Return whether that is done."""
        found = [path for path in paths if os.path.lexists(path)]
        if not all([self.saved_file_ours(path) for path in found]):
            return False
        saved = [read(path).strip() for path in found]
        if len(found) == 2 and all(saved):
            if not all(value.isdigit() for value in saved):
                self.problem(f'{found[0]} and {found[1]} do not save ARC '
                             'sizes; check them and remove them')
                return False
            limits = arc_limits()
            now = [limits.get('c_min', ''), limits.get('c_max', '')]
            if now != saved and not self.fix(
                    f'ARC limits are {now[0]} and {now[1]}, saved '
                    f'{saved[0]} and {saved[1]}',
                    'set_arc_limits', *saved):
                return False    # Keep what they should be.
        for path in found:
            self.fix(f'saved ARC limit file {path}', 'rm', '-f', path)
        return True

    def clean_users(self):
        for user, home in accounts():
            if user != SUDO_USER and is_test_home(user, home):
                self.fix(f'test user {user}', 'del_account', 'user', user)
                if os.path.isdir(home):
                    self.fix(f'home of test user {user}', 'rm', '-rf', home)
        existing = groups()
        for group in TEST_GROUPS:
            if group in existing:
                self.fix(f'test group {group}', 'del_account', 'group', group)

    def clean_files(self):
        base = glob.escape(BASEDIR)
        # A test zed (zed_start()) that an aborted run left running.
        if ok('pgrep', '-f', test_zed_pattern()):
            self.fix('test zed', 'pkill', '-f', test_zed_pattern())
        # A pool or a loop, lofi or md device may still use files in them.
        used = files_in_use()
        for path in listdir(BASEDIR):
            if (not LEFTOVER_FILES.fullmatch(os.path.basename(path)) or
                    not os.path.exists(path)):
                continue
            busy = in_use_under(path, used)
            if mounted_under(path):
                self.problem(f'leftover {path} has a file system '
                             'mounted in it')
                continue
            kept = [(f, pool) for f in vdev_sized_files(
                        find(path, stat.S_ISREG) or [path])
                    for pool in [label_pool(f)] if pool in KEEP_POOLS]
            if busy:
                self.problem(f'leftover {path} has {busy} in it, which '
                             'a pool or device uses')
            elif kept:
                self.problem(f'leftover {path} has {kept[0][0]} in it, '
                             f'which has a label of kept pool {kept[0][1]}')
            else:
                self.fix(f'leftover {path}', 'rm', '-rf', path)
        # zfs-tests.sh refuses to start if its vdev files exist; remove them
        # unless a pool or a loop device still uses them, or they are not
        # the user's.
        real_used = {os.path.realpath(f) for f in used if f.startswith('/')}
        for path in run_files():
            if (not os.path.isfile(path) or os.path.islink(path) or
                    os.path.realpath(path) in real_used):
                continue
            if os.lstat(path).st_uid != SUDO_UID:
                self.problem(f'{path} in FILES is not yours; check FILES')
            else:
                self.fix(f'leftover vdev file {path}', 'rm', '-f', path)
        # A run that crashed leaves its tests' vdev files, and the next run's
        # tests that use the same files find them "part of exported pool".
        # So may another run's vdev files.  Clear only a test pool's label:
        # other files may be anyone's.
        vdevs = [path for path in listdir(BASEDIR)
                 if VDEV_FILES.fullmatch(os.path.basename(path))]
        for path, pool in stale_test_labels(
                vdev_sized_files() + vdev_sized_files(vdevs), used):
            self.fix(f'ZFS label of pool {pool} on {path}',
                     'zpool', 'labelclear', '-f', path)
        # The run removes its PATH directory when it exits, but not when it
        # is killed or the system crashes.
        current = {os.path.realpath(d) for d in RUN_PATH}
        for path in sorted(glob.glob(f'{base}/constrained_path.*')):
            if os.path.isdir(path) and os.path.realpath(path) not in current:
                self.fix(f'leftover {path}', 'rm', '-rf', path)

    def run(self):
        # Clean up nothing if DISKS looks wrong, a pool that is not ours is
        # in the way, or another run is going on.
        self.check_env()
        self.check_foreign_pools()
        if self.problems:
            msg(f'{self.problems} problem(s); fix them before running the ZFS '
                'test suite')
            return 1
        for step in (self.clean_zinject, self.clean_mounts, self.clean_swap,
                     self.clean_pools, self.clean_devices, self.clean_disks,
                     self.check_cachefile, self.clean_tunables,
                     self.clean_users, self.clean_files):
            step()

        if self.problems:
            msg(f'{self.problems} problem(s) left; fix them before running '
                'the ZFS test suite')
            return 1
        if self.cleaned:
            msg(f'cleaned up {self.cleaned} item(s) left by an earlier run')
        return 0


#
# The command line.
#

def parse_args(argv):
    """The command and its arguments.  A usage error exits with status 2."""
    parser = argparse.ArgumentParser(
        prog='zfs_hygiene', description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', metavar='command')
    preflight = commands.add_parser(
        'preflight', help='clean up before the suite starts')
    preflight.add_argument('-n', action='store_true', help='only report')
    record = commands.add_parser(
        'record', help='save the state before a test or group starts')
    record.add_argument('statefile', help='where to save it')
    check = commands.add_parser(
        'check', help='report and undo what a test left behind')
    check.add_argument('-n', action='store_true', help='only report')
    check.add_argument('statefile',
                       help='the state that record or the last check saved')
    check.add_argument('label', help='what to start each report line with')
    check.add_argument('pgid', nargs='?', default='',
                       help='the process group the test ran in')
    check.add_argument('groupstatefile', nargs='?', default='',
                       help="the statefile of the test's group")
    commands.add_parser('state', help='print the state that check records')
    args = parser.parse_args(argv)
    if args.command is None:
        parser.error('a command is required')
    return args


def main(argv):
    try:
        args = parse_args(argv)
    except SystemExit as e:
        return e.code
    if UNAME not in ('FreeBSD', 'Linux', 'SunOS'):
        sys.stderr.write(f'zfs_hygiene: {UNAME} is not supported\n')
        return 2
    os.environ['LC_ALL'] = 'C'
    stf_path = os.environ.get('STF_PATH')
    os.environ['PATH'] = ((stf_path + ':' if stf_path else '') +
                          '/usr/sbin:/usr/bin:/sbin:/bin')
    # Print names as they are, whatever bytes they hold.
    sys.stdout = io.TextIOWrapper(
        sys.stdout.buffer, encoding=sys.getfilesystemencoding(),
        errors=sys.getfilesystemencodeerrors(), newline='\n',
        line_buffering=True)
    if os.geteuid() != 0:
        sys.stderr.write('zfs_hygiene: must run as root\n')
        return 2

    if args.command == 'preflight':
        # See every pool, also the ones the run will exclude.
        os.environ.pop('__ZFS_POOL_EXCLUDE', None)
        os.environ.pop('__ZFS_POOL_RESTRICT', None)
    default_keep()

    status = 0
    if args.command == 'preflight':
        status = Preflight(dryrun=args.n).run()
    elif args.command == 'record':
        record(args.statefile)
    elif args.command == 'check':
        check(args.statefile, args.label, args.pgid, args.groupstatefile,
              report_only=args.n)
    else:
        print('\n'.join(state()))
    sys.stdout.flush()
    return status


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
