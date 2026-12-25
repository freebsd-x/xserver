#!/bin/sh
# xsessiond's disk.format, disk.mount and disk.unmount on a real (virtual) disk, as root, in a virtual
# machine: prepared here (no root needed), next to XTFS's own tests, whose machine it uses.
#   sh kernel/xtfs/vmtest/prepare.sh; sh core/xserver/tests/vm/prepare.sh
#   sudo sh ~/vm/xtfs/run.sh desktop
set -eu
H=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$H/../../../.." && pwd); VM=${XTFS_VM:-$HOME/vm/xtfs}
C=$VM/cd-desktop; rm -rf "$C" "$VM/cd-desktop.iso"; mkdir -p "$C"
F="-std=c++23 -O1 -Wall -I$ROOT/include -I$ROOT/core/xserver/include -I$ROOT"
c++ $F -o "$C/xsessiond" "$ROOT/core/xserver/daemons/xsessiond/xsessiond.cc" -lpam -lcrypt -lutil &
c++ $F -o "$C/privop" "$H/privop.cc" "$ROOT/core/xserver/src/xsessiond_client.cc" "$ROOT/core/xserver/src/xsessiond_device.cc" -lcrypt
wait $!
cp "$VM/cd-plain/xtfs.ko" "$VM/build/tools/newfs_xtfs" "$VM/build/tools/fsck_xtfs" "$C/"
cp "$H/user-data" "$C/"
printf 'instance-id: xtfs-desktop\nlocal-hostname: xtfs-desktop\n' > "$C/meta-data"
makefs -t cd9660 -o rockridge -o label=CIDATA "$VM/cd-desktop.iso" "$C"
touch "$VM/second-desktop"      # (run.sh gives this machine an empty second disk)
echo "ready: sudo sh $VM/run.sh desktop"
