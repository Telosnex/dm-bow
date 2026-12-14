#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Builds the pinned host test image and runs the recovery suites:
# B01 (recovery_test.cpp), B02 (b02_replay.cpp), F01 (f01_replay.cpp),
# D13 (driver head/mirror tears), R03 (recovery journal tears), D05 (two
# live block-0 moves in one trial) and B04 (each release in compat/ against
# the current recovery, both directions).
# Usage: recovery_test/run.sh [F01 seed count]
# RESTORE_SOURCE=<path under bow/> tests another restore.inc (see README.md).
# The run stops at the first failing suite (set -e in the container).
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
bow=$(dirname "$here")
seeds=${1:-60}
define=
if [ -n "${RESTORE_SOURCE:-}" ]; then
  define="-DRESTORE_SOURCE=\"/bow/${RESTORE_SOURCE}\""
fi
tag=tnx-bow-recovery-test:$(cat "$here/Dockerfile" | sha256sum | cut -c1-12)
docker build -q --platform linux/arm64 -t "$tag" "$here" >/dev/null
docker run --rm --platform linux/arm64 --network=none \
  --mount type=bind,src="$bow",dst=/bow,readonly \
  --tmpfs /tmp:exec -w /bow -e DEFINE="$define" -e SEEDS="$seeds" "$tag" sh -ec '
sha256sum /packages.txt
echo "== B01 recovery_test"
g++ -std=c++17 -O2 $DEFINE -DB01_INJECT_SHORT_READ -Wl,--wrap=read recovery_test/recovery_test.cpp -o /tmp/recovery-test
/tmp/recovery-test
echo "== B02 b02_replay"
g++ -std=c++17 -O2 -Wall -Wextra $DEFINE recovery_test/b02_replay.cpp -Wl,--wrap=lseek64,--wrap=write,--wrap=fsync -o /tmp/b02
/tmp/b02
echo "== F01 f01_replay"
g++ -std=c++17 -O2 -Wall -Wextra $DEFINE recovery_test/f01_replay.cpp -Wl,--wrap=write,--wrap=fsync -o /tmp/f01
/tmp/f01 "$SEEDS"
echo "== D13 d13_mirror"
g++ -std=c++17 -O2 -Wall -Wextra $DEFINE recovery_test/d13_mirror.cpp -o /tmp/d13
/tmp/d13
echo "== R03 r03_journal"
g++ -std=c++17 -O2 -Wall -Wextra $DEFINE recovery_test/r03_journal.cpp -Wl,--wrap=write,--wrap=pwrite,--wrap=pread,--wrap=fsync -o /tmp/r03
/tmp/r03
echo "== D05 d05_replay"
g++ -std=c++17 -O2 -Wall -Wextra $DEFINE recovery_test/d05_replay.cpp -Wl,--wrap=write,--wrap=pwrite,--wrap=pread,--wrap=fsync -o /tmp/d05
/tmp/d05
for compat in recovery_test/compat/*.inc; do
  echo "== B04 b04_versions $compat"
  g++ -std=c++17 -O2 -Wall -Wextra $DEFINE -DCOMPAT_SOURCE="\"/bow/$compat\"" recovery_test/b04_versions.cpp -Wl,--wrap=write,--wrap=pwrite,--wrap=pread,--wrap=fsync -o /tmp/b04
  /tmp/b04
done
'
