# OpenZFS zfs-2.4.5 - changes grouped: feature vs bugfix

Worked example for the release notes annotation scheme proposed in
the README.md in this directory (contrib/release-notes/).

Source: https://github.com/openzfs/zfs/releases/tag/zfs-2.4.5

Platform support stated in the release: **Linux kernels 4.18 - 7.3; FreeBSD 13.3+ / 14.0+**.

## Summary counts

- Bullets read in the Changes list: **206** (the release body has 211 dash lines; 5 are hard-wrapped continuation lines of the bullet above them, and 1 bullet - "Do not return ESTALE for open-unlinked files" - appears twice verbatim and is deduplicated, leaving **205** unique bullets).
- Unique changes after grouping bullets that belong to a single PR into one entry: **171**
- Features: **10**
- Bugfixes - known dangerous: **41**
- Bugfixes - known harmless: **13**
- Bugfixes - unclassified: **25**
- Infra & housekeeping (ZTS/CI/build/docs/license): **82**
- Reconciliation: 10 + 41 + 13 + 25 + 82 = 171 entries.

Classification notes: "known dangerous" means the bug being fixed could plausibly cause data loss or corruption, wrong data read back, an encryption/integrity failure, a panic/crash, a deadlock/hang, pool unavailability, or an unsafe operation being allowed - judged from the change title (and, for grouped entries, the set of titles). "Known harmless" is used only where the bug could not touch data integrity or availability. Everything else is honestly unclassified rather than guessed.

## Features

- Allow rewrite to skip cloned and snapshotted blocks (#18179)
- Add alloc factor logic (metaslab allocation) (#19026)
- Linux: report a snapshot's fsid from its .zfs/snapshot entry (#19174)
- zpool: add 'zpool status -c phy' for SAS PHY stats (new command option) (#19238)
- Speed up pool rewind and allow it to tolerate minor damage (incl. checkpoint accounting undo on vdev_free) (#18967)
- Linux 7.0 compat: kernel_neon_begin() takes a state buffer (#19546)
- Linux: copy whole multi-page bvecs at once (I/O performance) (#19114)
- Linux 7.3 compat: META (#19553)
- Linux 7.3 compat: host fs for kernel threads; inode_operations.create flag dropped; cpu_feature_enabled(); bvec_iter.bi_offset (#19082)
- Project quotas: inherit the project ID for every object type; allow renames within a directory under project inheritance (#18932)

## Bugfixes - known dangerous

- Don't busy-loop in txg_sync_thread() while the pool is suspended (#19815) - **Risk:** txg_sync thread spun in a busy-loop (livelock) on a suspended pool.
- Propagate vdev state change on probe failure (#19155) - **Risk:** a failed vdev probe did not change the vdev state, so a failed device was not faulted and kept receiving I/O.
- ZIL: avoid deadlock in xattr owner check (#19253) - **Risk:** deadlock in the ZIL xattr owner check.
- dbuf: restore BP_IS_HOLE() recheck after dnode_block_freed() (#19185, #19234) - **Risk:** after dnode_block_freed(), a block could be treated as live data without re-checking whether it had become a hole/freed.
- Fix double free when cloning a block with a pending free (#18842, #18853) - **Risk:** double free - panic / kernel heap corruption.
- Handle raidz errors <= nparity rather than ignoring (#18387) - **Risk:** RAIDZ errors within parity were ignored instead of reconstructed, so corrupt data could be served and never repaired.
- raidz: take the reflow range lock when spa_ubsync advances (#19705) - **Risk:** spa_ubsync could advance without the reflow range lock, racing RAIDZ expansion reflow.
- metaslab: use the physical birth to decide checkpointed frees (#19225, #19312) - **Risk:** checkpointed frees were decided by the wrong birth time, so blocks still referenced by the pool checkpoint could be freed.
- arc: fix use-after-free in synchronous L2ARC read retry (#19782) - **Risk:** use-after-free - panic / memory corruption.
- Linux: unhash zero-link znodes when resuming after rollback (#19678) - **Risk:** zero-link (deleted) znodes stayed hashed after a rollback, so deleted files could be looked up again against freed/reused blocks.
- Fix direct reads of blocks pending free (#19633) - **Risk:** direct reads could return the contents of blocks that were pending free / being reused - wrong data read back.
- ZIL: sync the txg that a suspended commit waits for (#19329) - **Risk:** a ZIL commit waiting on a suspended txg could hang indefinitely.
- dmu_recv: keep rrd->abd current in do_corrective_recv() (#19323) - **Risk:** corrective receive worked from a stale ABD buffer, so healed blocks could be written with stale contents.
- ZIL: don't acknowledge commits after a failed log block (#19481) - **Risk:** synchronous commits were acknowledged after a log block failed - acknowledged data could be lost on a crash, breaking sync semantics.
- L2ARC: do not write encrypted buffers whose MAC differs (#19631) - **Risk:** encrypted buffers whose MAC differed were written to L2ARC - encryption/integrity failure, cache poisoned with unverifiable data.
- Do not copy stale data from a mirror child in a rebuild (#19538) - **Risk:** a mirror rebuild could copy stale data from a mirror child - wrong data written during rebuild/resilver.
- icp: record the accelerated GCM hash-table allocation size (#19411) - **Risk:** the GCM hash-table allocation size was not recorded in the crypto context, risking a wrong-size free in the encryption path.
- vdev: avoid null member access in statistics updates (#19578) - **Risk:** NULL member dereference - panic.
- raidz: compute the aggregate copy offset before adding it (#19506) - **Risk:** the aggregate copy offset was computed after adding it, so RAIDZ copies landed at the wrong offset.
- ddt: fix NULL bp dereference in ddt_repair_entry_done() (#19301) - **Risk:** NULL block-pointer dereference - panic.
- Linux: don't dereference NULL z_ctldir in zfs_vget() for snapshots (#19290) - **Risk:** NULL dereference - panic.
- ZIL replay can apply part of a split WR_NEED_COPY write (#19356) - **Risk:** ZIL replay could apply only part of a split write, leaving torn file data after a crash.
- vdev_mirror: scrub every copy of a gang block in a sorted scrub (#19399) - **Risk:** a sorted scrub skipped mirror copies of gang blocks, so corruption on those copies was never checked or healed.
- vdev_rebuild: wait for the syncing txg before rebuilding a metaslab (#19198) - **Risk:** a metaslab could be rebuilt before the txg it depends on had synced - rebuild from stale state.
- raidz: resilver every child a block born before an expansion spans (#19395) - **Risk:** resilver skipped children that a pre-expansion block spans, leaving blocks without full redundancy.
- ZIL: zero the header bp in zil_crash() only if lwbs own it (#19320) - **Risk:** zil_crash() could zero a header block pointer owned by another log write block - ZIL corruption on the crash path.
- Fix out-of-bound access when resizing in receive_spill (#18861) - **Risk:** out-of-bounds memory access during receive - panic / memory corruption.
- Do not complete a device removal that hit IO errors (#19041) - **Risk:** device removal completed despite IO errors - data could be lost when the device left the pool.
- Wait for the initialize and trim threads to exit (#19042) - **Risk:** initialize/trim threads were not waited on at teardown, racing the vdev structures they operate on.
- dsl_crypt: validate every key change-key will rewrap (#17425, #18969) - **Risk:** zfs change-key could proceed without validating that every key would be rewrapped, risking an inconsistent key state on encrypted datasets.
- dnode: fix heap-use-after-free in dnode_rele_and_unlock() (#19016) - **Risk:** heap use-after-free - panic / memory corruption.
- Linux: drop cached pages in zfs_rezget() (#10931, #19013) - **Risk:** stale page-cache pages survived zfs_rezget(), so reads could return pre-change data.
- linux: fix write cache detection on 6.11+ kernels (#19001) - **Risk:** write cache was misdetected on 6.11+ kernels, so cache-flush behaviour could be wrong - data loss on power failure.
- Do not return ESTALE for open-unlinked files (#18699, #18718) - **Risk:** open-but-unlinked files returned ESTALE, breaking live file handles (listed twice in the notes; deduplicated).
- arc: fix race between arc_release() and arc_read_done() (#18897) - **Risk:** race in the ARC buffer lifecycle - use-after-free / panic class.
- L2ARC: preserve L2HDR in arc_release() for in-flight writes; reorder header destruction for in-flight L2 writes (#18093) - **Risk:** L2ARC headers could be released/destroyed while writes were still in flight - use-after-free.
- Remove forced zfs_umount() from zfs_resume_fs() bail path (#18309, #18310) - **Risk:** a failed resume force-unmounted a live filesystem - loss of access to open data.
- zio/ddt/raidz: DDT extension across RAIDZ expansion (prevent extension across expansion; consume DDT fallback errors; balance allocation depth on refused extensions; fix chained extension rollback; contain vdev_raidz maps that exceed their DVA allocation) (#18826) - **Risk:** DDT extension during RAIDZ expansion could produce vdev_raidz maps exceeding their DVA allocation - writes outside allocated space.
- zio: don't strip gang stages from the DDT free pipeline; ddt: select traditional phys by block identity, not BP DVA count (#18819) - **Risk:** gang stages were stripped from the dedup free pipeline and phys entries were selected by DVA count instead of block identity, so dedup blocks could be freed or referenced incorrectly.
- raidz: refuse too small replacements during expansion (#19279) - **Risk:** an undersized replacement device was allowed during RAIDZ expansion - an unsafe operation that risked data loss mid-expansion.
- raidz: reconstruct rows not yet reflowed with their own width; hold the expansion rangelock until repair writes finish (#19433) - **Risk:** unreflowed rows were reconstructed with the wrong width (wrong data), and the expansion rangelock could drop before repair writes finished (race with repair).

## Bugfixes - known harmless

- simd_aarch64: unsplit statement expression (Linux); fix FreeBSD fallout from simd_aarch64 changes (#19650, #19769)
- zdb: account pending DDT-log frees in leak detection exactly once; don't index an indirect vdev's metaslabs in the --class filter (#18820)
- Fix user accounting after incremental receives into encrypted datasets (#19516)
- libzfs: reject malformed numeric ids in userquota props (#19292)
- zdb: exit non-zero when block traversal finds leaked space (#19606)
- libzfs: don't abort when a recv target's origin is outside the tree (#17087, #19308)
- Linux: report correct d_ino for .zfs/snapshot entries (#19286)
- Linux: avoid waking kswapd when growing vmem slabs (#18893, #19276)
- Linux: don't fail send/recv on job control stop (#14305, #19221)
- linux/uio: don't require wrapped data to be const (#18884)
- Fix metaslab count assertion in metaslab_group_alloc() for small vdevs (#19031)
- spl: honour forced Linux slab cache selection (#19095)
- libzfs_core: block delivery of SIGUSR1 in send_worker thread (#19098)

## Bugfixes - unclassified

- Write uberblocks only to vdevs used by the txg (#19003)
- zio: drop a queued scan read only when its block is freed (#19170)
- nvpair_match: when duplicates allowed, only match the exact pair (#19700)
- dbuf: use dirty record size for overridden writes (#18812)
- dnode_sync: relax constraint on indirect freeing (#18822)
- dmu_recv: fix corrective recv of zstd compressed blocks (#19281)
- zed: don't count solved cases as peers of a new diagnosis (#19666)
- recv: check the temporary clone name length (#19554)
- Wait for dataset evictions when exporting a read-only pool (#19588)
- Release the upgrade hold before clearing os_upgrade_id (#19556)
- Linux: fix zfs_sha256_available() on ARM CPUs that also have SHA-512 (#19536)
- vdev: atomically account checkpoint space during parallel load (#11946, #12053, #19511)
- dsl_crypt: only expect an IVset guid on snapshots (#19018, #19310)
- zio: find large gang headers while the pool is loading (#19189, #19314)
- Accept the dedup NOP of zfs rewrite -P in arc_write_done() (#19402)
- zio: free the gang header ABD when its read fails (#19391)
- metaslab: don't gang every block on a degraded single-disk vdev (#19351)
- Linux: sleep instead of spinning when zfs_zget() races eviction; feed the superblock shrinker in batches from zfs_prune() (#19266, #19275)
- vdev_disk_open: fix ENOENT retry & cleanup error handling (#18993)
- dmu_objset_open_impl: unregister prop callbacks on error (#18903)
- dmu_redact_snap: do proper cleanup on ENAMETOOLONG (#18962)
- dmu_recv_begin_check: dsl_dataset_rele() should be called on ds (#18961)
- zgenhostid: seed the generated hostid from the system CSPRNG (#18934)
- Linux: reject mounts without a source (#18911)
- raidz: fix write ASSERTs for scratch area columns; keep the scratch copy when import recovery fails (#19590)

## Infra & housekeeping

- ZTS: detach: pass the pool to the zpool detach that must fail (#19471)
- ZTS: resilver_restart_001 improvements (#18434)
- ZTS: wait for dRAID unspare after clearing a device (#19888)
- ZTS: redundancy tests: replacing a device can fail with "is busy" (#19788)
- ZTS: use consistent host identities in concurrent imports (#19585)
- ZTS: keep the simulated MMP host alive through import probes (#19686)
- ZTS: wait for the zhack pids mmp_concurrent_import started (#19045)
- ZTS: fix zinject argument order in mmp_write_uberblocks (#18994)
- ZTS: mmp_reset_interval: resume a suspended pool in cleanup; give it headroom above the suspend window (#18977)
- ZTS: fix mmp_set_hostid on Alpine Linux (musl libc) (#18979)
- license: fix CDDL license headers identified by spdxcheck (#18914)
- CI: update Alpine Linux 3.24 image to 3.24.4 (#20033)
- CI: calculate and prioritize fast apt mirrors in QEMU setup (#20027)
- ZTS: txg_sync must not spin on a suspended pool (test coverage for #19815) (#19815)
- ZTS: use IPv4 loopback explicitly in HTTPS key tests; CI: wait for SSH after restarting sshd on FreeBSD (#19265)
- CI: temporarily ignore Lustre build result (#19946)
- CI: update the FreeBSD 15 STABLE CI runner to 15.2-STABLE (#19899)
- CI: give the Linux test VMs 6 GiB, as FreeBSD's (#19898, #19910)
- CI: fetch source matching the FreeBSD image kernel (#19876)
- ZTS: zvol_stress: no fio verify_async on FreeBSD (#19854)
- CI: wait for fork QEMU jobs still running on a PR push (#19819, #19855)
- ZTS: refreserv_004_pos fails: its space limits are off (#19786)
- CI: reuse fork results of commits with the same tree (#19855)
- CI: install userspace build dependencies for unit tests (#19456)
- CI: let the labels jobs ride out GitHub server errors (#19829)
- CI: add AlmaLinux 10 x86-64-v2 package build (#19811)
- build: fix uninitialized errors in 'make rpm-utils' (#19386)
- ZTS: make redundancy tests faster (#19140)
- ZTS: speed up replace_resilver_sit_out (#19156)
- ZTS: change zpool_initialize_multiple_pools devsize (#19134)
- ZTS: make zpool_prefetch_001_pos faster (#19133)
- ZTS: import_rewind_metadata_damaged: allow the checkpointed state (#19501)
- ZTS: fix the dRAID case of import_rewind_device_replaced; test_replace_vdev: take the expected configuration of the rewound pool (#19287)
- CI: split up tests evenly on runner VMs (#19084)
- ZTS: pass only numbers to return (#19530)
- test-runner: preserve command argument boundaries (#19575)
- test-runner: write the kmemleak report into the log (#19472)
- ZTS: fix test-runner crashing immediately under -m (#19117)
- ZTS: use 'zpool trim -w' in zpool_trim_partial.ksh (#18496)
- ZTS: fix trim test portability for FreeBSD (#18398)
- ZTS: preserve failures across repeated test executions (#19438)
- ZTS: select failed tests from current runner logs (#19437)
- ZTS: reject incomplete test selections (#19436)
- CI: PR labelling automation (12 bullets: reviewer/age/type-box/conflict/maintainer/author/ask-for-review/dependency/issue-label-copy/build-only/priority labelling) (#19800)
- CI: label PRs with the priority picked when opened; label PRs that change only CI/tests/docs; label PRs by lines changed (#19777)
- zfsprops.7: explain 'available' on RAID-Z with small blocks (docs) (#19663)
- CI: FreeBSD 15.2 PRERELEASE ((no PR cited))
- CI: add Fedora 45 (#19710)
- CI: install Alpine PAM development headers (#19584)
- CI: quote QEMU OS configuration expansions (#19619)
- CI: stop QEMU dependency preparation on failure (#19462)
- CI: allow more time for bootstrap (#19624)
- CI: run only the dependency part of qemu-3-deps-vm.sh in zfs-arm (#19502)
- CI: do not install linux-modules-extra on the runner (#19492, #19497)
- CI: reuse fork jobs from any recent push run of the PR head (#19431)
- CI: make kmemleak and no CPU mitigations the Alpine default (#19426)
- CI: cancel outdated push runs on the same branch; extend fork result reuse and honor requested reruns (#19412)
- CI: reuse successful QEMU jobs from forks (#19394)
- CI: add an alpine3-24-kmemleak variant (#19359)
- CI: start only one dhcpcd on the Alpine runner (#19363)
- CI: add Alpine Linux to the default runners (#19349)
- CI: update Alpine Linux to 3.24.2 and its Limine boot (#19347)
- CI: verify "failing test, then fix" PRs (#19270)
- CI: apt-get update before installing smatch dependencies (#19237)
- CI: enable configure caching by default (#19173)
- CI: remove centos-streamX from default builders (#19182)
- linux: remove _KERNEL gates; remove platform gates from platform headers (code housekeeping) (#19153)
- CI: mask amx-tile in the QEMU build VMs (#19150)
- CI: install diffutils on the Alpine runner (#19139)
- CI: stop cloud-init stalling every Alpine boot (#19132)
- CI: update the FreeBSD STABLE CI runner to 14.5-STABLE (#19058)
- ZTS: increase timeout as some PRs exceed the limit (#18997)
- CI: force GRUB onto serial console for headless VM (#19002)
- CI: add tzdata, libcap-utils, and ksh93's stable branch to Alpine (#18988)
- CI: boot linux-stable instead of linux-virt on the Alpine runner (#18980)
- CI: run zloop with multihost testing enabled (#18918, #18964)
- ZTS: makedir helper command (#18847)
- build: add configure option to disable zfs channel programs (#18658)
- kmodtool: use kABI-baseline naming on RHEL to prevent kmod accumulation (packaging) ((no PR cited))
- rpm: add support for building akmod packages (packaging) (#19099)
- arc: harness buf_hdr's anon state invariant checks (in-code invariant harness) (#18968)
- ZTS: check project ID inheritance and renames within a project directory (test coverage for #18932) (#18932)
