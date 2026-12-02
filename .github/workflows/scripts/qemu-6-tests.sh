#!/usr/bin/env bash

######################################################################
# 6) load openzfs module and run the tests
#
# called on runner:  qemu-6-tests.sh
# called on qemu-vm: qemu-6-tests.sh $OS --setup|--run-tag|--finish ...
#
# --lustre: Test build lustre in addition to the normal tests
# --builtin: Test build ZFS as a kernel built-in in addition to the normal tests
######################################################################

set -euo pipefail

function prefix() {
  ID="$1"
  LINE="$2"
  CURRENT=$(date +%s)
  TSSTART=$(cat /tmp/tsstart)
  DIFF=$((CURRENT-TSSTART))
  H=$((DIFF/3600))
  DIFF=$((DIFF-(H*3600)))
  M=$((DIFF/60))
  S=$((DIFF-(M*60)))

  CTR=$(cat /tmp/ctr-vm${ID})
  if [[ "$LINE" =~ ^\[.*\]\ Test[:\ ] ]]; then
    # Publish the counter with a rename so it is never momentarily empty: the
    # other VM's reader reads this file, and a plain redirect truncates before
    # it writes.  A read landing in that window fails, which under set -e ends
    # the reader and silently stops prefixing that VM's output.
    CTR=$((CTR+1))
    echo "$CTR" > "/tmp/ctr-vm${ID}.new"
    mv "/tmp/ctr-vm${ID}.new" "/tmp/ctr-vm${ID}"

    BASE="$HOME/work/zfs/zfs"
    COLOR="$BASE/scripts/zfs-tests-color.sh"
    CLINE=$(printf '%s\n' "$LINE" \
      | sed -e 's|^\[.*] Test|Test|g' \
            -e 's|/usr/local|/usr|g' \
            -e 's| /usr/share/zfs/zfs-tests/tests/| |g' \
      | $COLOR)

    TOTAL=0
    BREAKDOWN=""
    TOTAL_VMS="$3"
    for ((v=1; v<=TOTAL_VMS; v++)); do
      read -r val < "/tmp/ctr-vm${v}"
      TOTAL=$((TOTAL + val))
      BREAKDOWN="${BREAKDOWN}${BREAKDOWN:+|}${val}"
    done
    # [vm2: 00:15:54  256(200|56)] Test: functional/checksum/setup (run as root) [00:00] [PASS]
    printf "[vm${ID}: %02d:%02d:%02d %4d(%s)] %s\n" \
      "$H" "$M" "$S" "$TOTAL" "$BREAKDOWN" "$CLINE"
  else
    printf "vm${ID}: %s\n" "$LINE"
  fi
}

function do_lustre_build() {
  local rc=0
  $HOME/zfs/.github/workflows/scripts/qemu-6-lustre-tests-vm.sh &> /var/tmp/lustre.txt || rc=$?

  # TEMPORARY WORKAROUND:
  # As of 11/17/26, Lustre was not building against the Almalinux kernel.
  # Ignore its return code for now.
  rc=0

  echo "$rc" > /var/tmp/lustre-exitcode.txt
  if [ "$rc" != "0" ] ; then
      echo "$rc" > /var/tmp/tests-exitcode.txt
  fi
}
export -f do_lustre_build

# Test build ZFS into the kernel directly
function do_builtin_build() {
  local rc=0
  # Get currently full kernel version (like '6.18.8')
  fullver=$(uname -r | grep -Eo '^[0-9]+\.[0-9]+\.[0-9]+')

  # Get just the major ('6')
  major=$(echo $fullver | grep -Eo '^[0-9]+')
  (
  set -e

  wget https://cdn.kernel.org/pub/linux/kernel/v${major}.x/linux-$fullver.tar.xz
  tar -xf $HOME/linux-$fullver.tar.xz
  cd $HOME/linux-$fullver
  make tinyconfig
  ./scripts/config --enable EFI_PARTITON
  ./scripts/config --enable BLOCK
  # BTRFS_FS is easiest config option to enable CONFIG_ZLIB_INFLATE|DEFLATE
  ./scripts/config --enable BTRFS_FS
  yes "" | make oldconfig
  make prepare

  cd $HOME/zfs
  ./configure --with-linux=$HOME/linux-$fullver --enable-linux-builtin --enable-debug
  ./copy-builtin $HOME/linux-$fullver

  cd $HOME/linux-$fullver
  ./scripts/config --enable ZFS
  ./scripts/config --enable ZFS_DEBUG
  yes "" | make oldconfig
  make -j `nproc`
  ) &> /var/tmp/builtin.txt || rc=$?
  echo "$rc" > /var/tmp/builtin-exitcode.txt
  if [ "$rc" != "0" ] ; then
      echo "$rc" > /var/tmp/tests-exitcode.txt
  fi
}
export -f do_builtin_build

build_tag_queue() {
  local base="$1" os="$2" ci_type="$3" runfiles
  if [ "$ci_type" == "quick" ]; then
    runfiles="$base/tests/runfiles/sanity.run"
  elif [[ "$os" == freebsd* ]]; then
    runfiles="$base/tests/runfiles/common.run $base/tests/runfiles/freebsd.run"
  else
    runfiles="$base/tests/runfiles/common.run $base/tests/runfiles/linux.run"
  fi

  # Sort longest-first using testdb and pack tags into ~300s comma-separated
  # batches so heavy groups run solo while tiny groups avoid per-tag overhead.
  awk -v zfs_tests="$base/scripts/zfs-tests.sh" '
    BEGIN {
      sum = 0; cnt = 0
      while ((getline line < zfs_tests) > 0) {
        while (match(line, /\["[^"]+"\]=[0-9]+/)) {
          pair = substr(line, RSTART, RLENGTH)
          split(pair, kv, "=")
          gsub(/[\["\]]/, "", kv[1])
          db[kv[1]] = kv[2] + 0
          sum += db[kv[1]]; cnt++
          line = substr(line, RSTART + RLENGTH)
        }
      }
      close(zfs_tests)
      avg = (cnt > 0) ? int(sum / cnt) : 10
    }
    /tags = / {
      gsub(/[\[\],'\''"]/, "")
      tag = $NF
      if (tag != "functional") {
        nf[tag] = 1
        n = ++sec_cnt
        sec_tag[n] = tag
        sec_all[n] = ""
        for (i = 3; i < NF; i++) {
          if ($i != "functional") {
            sec_all[n] = sec_all[n] " " $i " "
          }
        }
      }
    }
    END {
      for (n = 1; n <= sec_cnt; n++) {
        tag = sec_tag[n]
        covered = 0
        m = split(sec_all[n], arr, " ")
        for (i = 1; i <= m; i++) {
          if (arr[i] != "" && (arr[i] in nf)) {
            covered = 1
            break
          }
        }
        if (!covered && !seen[tag]++) {
          w = (tag in db) ? db[tag] : avg
          printf "%d %s\n", w, tag
        }
      }
    }
  ' $runfiles | LC_ALL=C sort -rn -k1,1 -k2,2 | awk '
    BEGIN { batch = ""; bsum = 0; bcnt = 0; target = 300; max_tags = 12 }
    {
      w = $1 + 0; t = $2
      if (batch != "" && (bsum + w > target || bcnt >= max_tags)) {
        print batch
        batch = ""; bsum = 0; bcnt = 0
      }
      batch = (batch == "") ? t : batch "," t
      bsum += w; bcnt++
    }
    END { if (batch != "") print batch }
  '
}

pop_next_tag() {
  local queue="$1" lock="$2" tag=""
  (
    flock -x 9
    if [ -s "$queue" ]; then
      IFS= read -r tag < "$queue" || true
      tail -n +2 "$queue" > "${queue}.tmp"
      mv "${queue}.tmp" "$queue"
    fi
    printf '%s\n' "$tag"
  ) 9>"$lock"
}

run_vm_worker() {
  local ip="$1" extra="$2"
  local ssh_cmd="ssh zfs@$ip"
  local tests='$HOME/zfs/.github/workflows/scripts/qemu-6-tests.sh'
  local tag rc=0

  $ssh_cmd $tests "$OS" --setup $extra
  while tag=$(pop_next_tag /tmp/tag_queue /tmp/tag_queue.lock) && [ -n "$tag" ]; do
    if ! $ssh_cmd $tests "$OS" --run-tag "$tag" "${CI_TYPE:-default}"; then
      rc=1
      break
    fi
  done
  $ssh_cmd $tests "$OS" --finish "$rc" || rc=1
  return "$rc"
}

# called directly on the runner
if [ -z "${1:-}" ]; then
  cd "/var/tmp"
  source env.txt
  BASE="$HOME/work/zfs/zfs"
  date "+%s" > /tmp/tsstart
  build_tag_queue "$BASE" "$OS" "${CI_TYPE:-default}" > /tmp/tag_queue
  if [ ! -s /tmp/tag_queue ]; then
    echo "Failed to build ZTS tag queue" >&2
    exit 1
  fi
  : > /tmp/tag_queue.lock

  for ((i=1; i<=VMs; i++)); do
    echo 0 > "/tmp/ctr-vm${i}"
  done

  for ((i=1; i<=VMs; i++)); do
    IP="192.168.122.1$i"

    # We do an additional test build of Lustre against ZFS if we're vm2
    # on almalinux*.  At the time of writing, the vm2 tests were
    # completing roughly 15min before the vm1 tests, so it makes sense
    # to have vm2 do the build.
    #
    # In addition, we do an additional test build of ZFS as a Linux
    # kernel built-in on Fedora.  Again, we do it on vm2 to exploit vm2's
    # early finish time.
    extra=""
    if [[ "$OS" == almalinux* ]] && [[ "$i" == "2" ]] ; then
        extra="--lustre"
    elif [[ "$OS" == fedora* ]] && [[ "$i" == "2" ]] ; then
        extra="--builtin"
    fi

    : > "vm${i}log.txt"
    run_vm_worker "$IP" "$extra" >> "vm${i}log.txt" 2>&1 &
    worker_pid=$!
    echo "$worker_pid" > "vm${i}.pid"
    # handly line by line and add info prefix
    stdbuf -oL tail --pid="$worker_pid" -fq "vm${i}log.txt" \
      | while read -r line; do prefix "$i" "$line" "$VMs"; done &
    echo $! > "vm${i}log.pid"
    # don't mix up the initial --- Configuration --- part
    sleep 0.13
  done

  # wait for all vm's to finish
  for ((i=1; i<=VMs; i++)); do
    wait "$(cat "vm${i}.pid")" || true
    pid=$(cat "vm${i}log.pid")
    rm -f "vm${i}log.pid"
    wait "$pid" || true
  done

  exit 0
fi


#############################################
# Everything from here on runs inside qemu vm
#############################################

OS="$1"
MODE="$2"
shift 2

case "$OS" in
  freebsd*) TDIR="/usr/local/share/zfs" ;;
  *)        TDIR="/usr/share/zfs" ;;
esac

if [ "$MODE" == "--setup" ]; then
  BUILD_LUSTRE=0
  BUILD_BUILTIN=0
  if [ "${1:-}" == "--lustre" ] ; then
    BUILD_LUSTRE=1
  elif [ "${1:-}" == "--builtin" ] ; then
    BUILD_BUILTIN=1
  fi

  export PATH="$PATH:/bin:/sbin:/usr/bin:/usr/sbin:/usr/local/sbin:/usr/local/bin"
  case "$OS" in
    freebsd*)
      sudo kldstat -n zfs 2>/dev/null && sudo kldunload zfs
      sudo -E ./zfs/scripts/zfs.sh
      sudo mv -f /var/tmp/*.txt /tmp
      sudo newfs -U -t -L tmp /dev/vtbd1 >/dev/null
      sudo mount -o noatime /dev/vtbd1 /var/tmp
      sudo chmod 1777 /var/tmp
      sudo mv -f /tmp/*.txt /var/tmp
      ;;
    *)
      # use xfs @ /var/tmp for all distros
      sudo -E modprobe zfs
      sudo mv -f /var/tmp/*.txt /tmp
      sudo mkfs.xfs -fq /dev/vdb
      sudo mount -o noatime /dev/vdb /var/tmp
      sudo chmod 1777 /var/tmp
      sudo mv -f /tmp/*.txt /var/tmp

      # Allow for longer RCU and watchdog timeouts due to the heavily virtualized
      # and potentially over-subscribed nature of the CI environment.
      rcu_cpu_stall_timeout="/sys/module/rcupdate/parameters/rcu_cpu_stall_timeout"
      if test -f $rcu_cpu_stall_timeout; then
          echo 120 | sudo sh -c "cat > '$rcu_cpu_stall_timeout'"
      fi

      if test -c /dev/watchdog && command -v wdctl >/dev/null 2>&1; then
          sudo wdctl --settimeout 120 >/dev/null || true
      fi
      ;;
  esac

  # Distribution-specific settings.
  case "$OS" in
    almalinux9|almalinux10*|centos-stream*)
      # Enable io_uring on Enterprise Linux 9 and 10.
      sudo sysctl kernel.io_uring_disabled=0 > /dev/null
      ;;
    alpine*)
      # Ensure `/etc/zfs/zpool.cache` exists.
      sudo mkdir -p /etc/zfs
      sudo touch /etc/zfs/zpool.cache
      sudo chmod 644 /etc/zfs/zpool.cache
      ;;
  esac

  # Lustre calls a number of exported ZFS module symbols.  To make sure we don't
  # change the symbols and break Lustre, do a quick Lustre build of the latest
  # released Lustre against ZFS.
  #
  # Note that we do the Lustre test build in parallel with ZTS.  ZTS isn't very
  # CPU intensive, so we can use idle CPU cycles "guilt free" for the build.
  # The Lustre build on its own takes ~15min.
  mkdir -p /var/tmp/test_results/combined/output
  : > /var/tmp/test_results/combined/log
  rm -f /var/tmp/tests-exitcode.txt

  if [ "$BUILD_LUSTRE" == "1" ] ; then
    rm -f /var/tmp/lustre.pid
    nohup bash -c 'do_lustre_build' </dev/null >/dev/null 2>&1 &
    echo $! > /var/tmp/lustre.pid
  elif [ "$BUILD_BUILTIN" == "1" ] ; then
    # Try building ZFS directly into the Linux kernel (not as a module)
    rm -f /var/tmp/builtin.pid
    nohup bash -c 'do_builtin_build' </dev/null >/dev/null 2>&1 &
    echo $! > /var/tmp/builtin.pid
  fi

  cd /var/tmp
  case "$OS" in
    freebsd*) sudo dmesg -a > /var/tmp/dmesg-prerun.txt ;;
    *)        sudo dmesg -c > /var/tmp/dmesg-prerun.txt ;;
  esac
  mount > /var/tmp/mount.txt
  df -h > /var/tmp/df-prerun.txt
  exit 0
fi

if [ "$MODE" == "--run-tag" ]; then
  TAGS="$1"
  CI_TYPE="${2:-default}"
  if [ "$CI_TYPE" == "quick" ] ; then
    export RUNFILES="sanity.run"
  fi
  export PATH="$PATH:/bin:/sbin:/usr/bin:/usr/sbin:/usr/local/sbin:/usr/local/bin"
  export KEEP="rpool"

  cd /var/tmp
  rm -rf /var/tmp/test_results/current
  sudo zpool destroy -f testpool 2>/dev/null || true
  if [[ "$OS" != freebsd* ]]; then
    sudo losetup -D 2>/dev/null || true
  fi
  sudo rm -f /var/tmp/file-vdev* /etc/zfs/zpool.cache
  RV=0
  KMEMLEAK=""
  if [ -r /proc/cmdline ] && grep -qw kmemleak=on /proc/cmdline; then
    KMEMLEAK="-m"
  fi
  $TDIR/zfs-tests.sh -vxKO $KMEMLEAK -s 3GB -T "$TAGS" || RV=$?
  if [ "$RV" != "0" ]; then
    echo "$RV" > /var/tmp/tests-exitcode.txt
  fi
  if [ -L /var/tmp/test_results/current ] && [ -d /var/tmp/test_results/current ]; then
    batch_dir=$(basename "$(readlink -f /var/tmp/test_results/current)")
    if [ -s /var/tmp/test_results/current/log ]; then
      cat /var/tmp/test_results/current/log >> /var/tmp/test_results/combined/log
    fi
    if [ -d /var/tmp/test_results/current/output ]; then
      mkdir -p "/var/tmp/test_results/combined/output/$batch_dir"
      cp -a /var/tmp/test_results/current/output/. \
        "/var/tmp/test_results/combined/output/$batch_dir/" 2>/dev/null || true
    fi
  fi
  rm -rf /var/tmp/test_results/current
  ln -s /var/tmp/test_results/combined /var/tmp/test_results/current
  exit 0
fi

if [ "$MODE" == "--finish" ]; then
  worker_rc="${1:-0}"
  for pidfile in /var/tmp/lustre.pid /var/tmp/builtin.pid; do
    if [ -s "$pidfile" ]; then
      pid=$(cat "$pidfile")
      while kill -0 "$pid" 2>/dev/null; do
        sleep 5
      done
    fi
  done
  if [ ! -s /var/tmp/tests-exitcode.txt ]; then
    echo "$worker_rc" > /var/tmp/tests-exitcode.txt
  fi
  rm -rf /var/tmp/test_results/current
  ln -s /var/tmp/test_results/combined /var/tmp/test_results/current
  df -h > /var/tmp/df-postrun.txt
  sync
  exit 0
fi
