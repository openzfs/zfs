#!/usr/bin/env bash

######################################################################
# Keep scheduled jobs (timers, cron, at) out of the test VMs
#
# qemu-no-jobs-vm.sh disable
#   Don't start any at boot.  Called when the dependencies are installed
#   (qemu-3-deps-vm.sh).
#
# qemu-no-jobs-vm.sh stop [NAME]
#   Stop what runs anyway, for example because it was installed later, and
#   print a warning for each one that is left.  Called right before the
#   tests (qemu-6-tests.sh).  NAME tells the VMs apart in the warnings.
#
# Nothing in the tests or in these scripts needs a scheduled job, and one
# that fires during a test can break it.
######################################################################

set -eu

# Every cron and at daemon we know of, on any OS.  Timers need no list.
DAEMONS="cron crond cronie dcron fcron anacron atd"

# Run an rc command for each installed daemon, on systems without systemd.
# $1: OpenRC command, $2: FreeBSD service action, "NAME" is the daemon
function rc_daemons() {
  local name
  for name in $DAEMONS; do
    if [ -x "/etc/init.d/$name" ]; then
      # shellcheck disable=SC2086
      sudo ${1/NAME/$name} || true
    elif [ -x "/etc/rc.d/$name" ] || [ -x "/usr/local/etc/rc.d/$name" ]; then
      sudo service "$name" "$2" || true
    fi
  done
}

# Print the scheduled jobs that are active: timers, then daemons
function active_jobs() {
  local name
  if command -v systemctl >/dev/null; then
    systemctl list-units --type=timer --state=active --no-legend --plain \
      | awk '{print $1}' || true
    systemctl --user list-units --type=timer --state=active --no-legend \
      --plain 2>/dev/null | awk '{print $1 " (user)"}' || true
  fi
  for name in $DAEMONS; do
    pgrep -l -x "$name" | awk '{print $2 " (process)"}' || true
  done
}

case "${1:-}" in
  disable)
    if command -v systemctl >/dev/null; then
      # Some timers are wanted by other units than timers.target, so mask
      # each one too.  A unit that isn't installed can also be masked.
      for unit in timers.target ${DAEMONS// /.service }.service \
          $(systemctl list-unit-files --type=timer --no-legend \
            | awk '{print $1}'); do
        sudo systemctl mask "$unit" || true
      done
      sudo systemctl --global mask timers.target || true
    else
      rc_daemons "rc-update --all del NAME" disable
    fi
    ;;
  stop)
    if command -v systemctl >/dev/null; then
      sudo systemctl stop '*.timer' || true
      systemctl --user stop '*.timer' 2>/dev/null || true
      for name in $DAEMONS; do
        sudo systemctl stop "$name.service" 2>/dev/null || true
      done
    else
      # They complain about a daemon that doesn't run.
      rc_daemons "rc-service NAME stop" onestop &>/dev/null
    fi
    for name in $DAEMONS; do
      sudo pkill -x "$name" || true
    done

    for ((i = 0; i < 5; i++)); do
      left=$(active_jobs)
      [ -n "$left" ] || break
      sleep 1
    done
    if [ -z "$left" ]; then
      echo "No scheduled jobs are active"
      exit 0
    fi
    # The runner puts a prefix before each line of a VM's output, where only
    # this form of the warning command still works.
    while read -r job; do
      echo "##[warning]${2:-VM}: scheduled job still active: $job"
    done <<< "$left"
    ;;
  *)
    echo "Usage: $0 disable | stop [NAME]" >&2
    exit 1
    ;;
esac
