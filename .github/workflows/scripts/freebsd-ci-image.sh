#!/usr/bin/env bash

######################################################################
# Look up or download the FreeBSD CI test image that freebsd16-0c boots
#
# freebsd-ci-image.sh revision        print the latest image revision
# freebsd-ci-image.sh fetch REV DIR [RUNS]
#                                     download that image to DIR
#
# DIR gets disk-test.img.zst, and revision.txt once the image is
# complete.  freebsd-ci-image.yml keeps DIR in the Actions cache.
# axel runs up to RUNS (default 3) times, 20 minutes each, before curl
# starts over.
######################################################################

set -eu

CI_URL="https://artifact.ci.freebsd.org/snapshot/main"

case "$1" in
  revision)
    rev=$(curl --fail -LSs --max-time 30 --retry 2 \
      "$CI_URL/latest_testvm/amd64/amd64/revision.txt")
    [[ "$rev" =~ ^[0-9a-f]{40}$ ]]
    echo "$rev"
    ;;
  fetch)
    rev="$2"
    dir="$3"
    runs="${4:-3}"
    img="$dir/disk-test.img.zst"
    url="$CI_URL/$rev/amd64/amd64/disk-test.img.zst"
    mkdir -p "$dir"
    rm -f "$dir/revision.txt"
    # axel can stall without exiting, so bound it.  A stopped axel
    # resumes from its state file when run again.  Let curl give up on
    # a stalled transfer.
    for ((i = 1; i <= runs; i++)); do
      timeout -k 1m 20m axel -p -n 8 -o "$img" "$url" && break
      if [ $i = "$runs" ]; then
        rm -f "$img" "$img.st"
        curl --fail -LSs --speed-limit 10240 --speed-time 60 --retry 3 \
          -o "$img" "$url"
      fi
    done
    zstd -tq "$img"
    echo "$rev" > "$dir/revision.txt"
    ;;
  *)
    echo "Usage: $0 revision | fetch REV DIR [RUNS]" >&2
    exit 1
    ;;
esac
