#!/bin/sh
# make_rootfs.sh - build the root filesystem that becomes "/" inside a box.
#
# Two modes:
#
#   sudo ./scripts/make_rootfs.sh [DIR]
#       Full mode (default, use this on WSL/Ubuntu): debootstrap a minimal
#       Ubuntu 22.04 (jammy) into DIR (default ./rootfs) and install python3
#       and python3-pytest inside it. Needs `sudo apt install debootstrap`
#       and internet. Takes a few minutes, done once. Boxes then need no
#       --ro flags at all.
#
#   sudo ./scripts/make_rootfs.sh --lite [DIR]      (alias: --bind-host)
#       Lite mode (no debootstrap, no internet): DIR (default ./rootfs-lite)
#       is only an empty skeleton - a few directories, /bin -> usr/bin style
#       symlinks and a minimal /etc. The programs come from the HOST, which
#       Kage bind-mounts READ-ONLY at run time:
#           kage run --rootfs ./rootfs-lite --ro /usr:/usr -- python3 -V
#       The box can run host programs but cannot change them.
set -eu

MODE=full
if [ "${1:-}" = "--lite" ] || [ "${1:-}" = "--bind-host" ]; then
    MODE=lite
    shift
fi

if [ "$(id -u)" -ne 0 ]; then
    echo "make_rootfs.sh: run me with sudo" >&2
    exit 1
fi

if [ "$MODE" = full ]; then
    DIR="${1:-./rootfs}"
    if [ -x "$DIR/usr/bin/python3" ]; then
        echo "[KAGE] $DIR already has python3, nothing to do"
        exit 0
    fi
    if ! command -v debootstrap >/dev/null 2>&1; then
        echo "debootstrap not found: sudo apt install debootstrap" >&2
        echo "(or use: $0 --lite)" >&2
        exit 1
    fi
    # minbase = smallest set of packages; universe is needed for python3-pytest
    debootstrap --variant=minbase --components=main,universe jammy "$DIR" \
        http://archive.ubuntu.com/ubuntu/
    # apt inside the chroot wants /proc; unmount it again afterwards
    mount -t proc proc "$DIR/proc"
    trap 'umount "$DIR/proc" 2>/dev/null || true' EXIT
    chroot "$DIR" apt-get update
    chroot "$DIR" apt-get install -y --no-install-recommends python3 python3-pytest
    chroot "$DIR" apt-get clean
    mkdir -p "$DIR/work"
    echo "[KAGE] full rootfs ready in $DIR"
    echo "[KAGE] try: sudo ./kage run --rootfs $DIR -- python3 -m pytest --version"
    exit 0
fi

# ---- lite mode ----
DIR="${1:-./rootfs-lite}"
mkdir -p "$DIR"
cd "$DIR"
mkdir -p usr etc proc dev tmp work root var/tmp

# Copy the host's layout for the top-level program dirs. On modern Ubuntu
# they are symlinks into /usr (merged /usr), so --ro /usr:/usr covers them.
NEED_RO=""
for d in bin sbin lib lib32 lib64 libx32; do
    if [ -L "/$d" ]; then
        rm -rf "./$d"
        ln -s "$(readlink "/$d")" "./$d"
    elif [ -d "/$d" ]; then
        # old-style system: a real directory, must be bind-mounted too
        mkdir -p "./$d"
        NEED_RO="$NEED_RO --ro /$d:/$d"
    fi
done

# Minimal /etc: user names (so `id`/`whoami` work), localhost, and the
# dynamic linker cache (tells ld.so where the shared libraries live).
for f in passwd group nsswitch.conf ld.so.cache; do
    [ -f "/etc/$f" ] && cp "/etc/$f" "./etc/$f"
done
printf '127.0.0.1 localhost kage\n::1 localhost\n' > ./etc/hosts
chmod 1777 tmp var/tmp

echo "[KAGE] lite rootfs ready in $DIR"
echo "[KAGE] run boxes with:  --rootfs $DIR --ro /usr:/usr$NEED_RO"
