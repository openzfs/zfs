#!/usr/bin/env bash

# Run in the Debian QEMU guest with the two lsisas1068 controllers.
set -euxo pipefail
shopt -s nullglob

wwid=35000c50012345678
map=/dev/mapper/$wwid
config=/etc/zfs/vdev_id.conf

# Exercise the installed helper with Debian's POSIX shell and awk.
[[ /bin/sh -ef /bin/dash ]]
update-alternatives --set awk /usr/bin/mawk

hosts=(/sys/class/sas_host/host*)
[[ ${#hosts[@]} == 2 ]]
set -C
{
  echo 'multipath yes'
  echo 'slot phy'
  for host in "${hosts[@]}"; do
    pci=$(basename "$(realpath "$host/device/..")")
    echo "channel ${pci#*:} 0 A"
  done
} > "$config"
set +C
trap 'rm -f "$config"' EXIT

multipath -a "$wwid"
systemctl restart multipathd
multipath "$wwid"
udevadm settle
disk=$(readlink -e "$map")

check_paths() {
  local count=$1 i
  for ((i=0; i<30; i++)); do
    paths=(/sys/block/"${disk##*/}"/slaves/*)
    [[ ${#paths[@]} == "$count" ]] && return 0
    sleep 1
  done
  multipath -ll "$wwid"
  echo "Expected $count paths to $map, found ${#paths[@]}" >&2
  return 1
}

check_alias() {
  local mapper=$1 alias=$2 dev
  dev=$(readlink -e "$mapper")
  # Run the helper again so an alias left by an earlier event cannot pass.
  DM_NAME=${mapper##*/} DEVNAME=$dev DEVTYPE=disk \
    /lib/udev/vdev_id -d "${dev##*/}" | grep -Fx "ID_VDEV=$alias"
  udevadm trigger --settle --action=change "/sys/block/${dev##*/}"
  [[ /dev/disk/by-vdev/$alias -ef $mapper ]]
}

check_aliases() {
  check_alias "$map" A0
  check_alias "$map-part1" A0-part1
}

check_paths 2
check_aliases

device=${paths[0]}/device
IFS=: read -r host bus target lun <<< "$(basename "$(realpath "$device")")"
echo 1 > "$device/delete"
check_paths 1
check_aliases

echo "$bus $target $lun" > "/sys/class/scsi_host/host$host/scan"
check_paths 2
check_aliases
