#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
firmware=boot-inputs/stock
if [ "${1:-}" = --firmware ]; then
    firmware="${2:?--firmware needs a directory}"
    shift 2
fi
if [ ! -d "$firmware" ]; then
    echo "Missing firmware directory: $firmware" >&2
    exit 1
fi
firmware=$(realpath -e -- "$firmware")
for input in Image dtb-dm2q.dtb ramdisk.cpio disk.img cmdline; do
    if [ ! -f "$firmware/$input" ]; then
        echo "Missing $firmware/$input (build it with python3 tools/build-firmware.py ZIP $firmware)" >&2
        exit 1
    fi
done
if [ ! -x build-linux/dm2q-emu ]; then
    echo 'Build first with sh tools/linux/build.sh' >&2
    exit 1
fi
mkdir -p run-linux
digest=$(printf '%s' "$firmware" | sha256sum)
name=$(printf '%.24s' "$digest")
disk="run-linux/$name-disk.img"
exec 9>"$disk.lock"
if ! flock -n 9; then
    echo "The working disk is already locked: $disk" >&2
    exit 1
fi
if [ ! -f "$disk" ]; then
    temporary=$(mktemp "$disk.partial.XXXXXX")
    trap 'rm -f "$temporary"' EXIT
    trap 'exit 1' HUP INT TERM
    cp --reflink=auto --sparse=always "$firmware/disk.img" "$temporary"
    mv "$temporary" "$disk"
    trap - EXIT HUP INT TERM
fi
DM2Q_GPU_BACKEND="${DM2Q_GPU_BACKEND:-software}"
export DM2Q_GPU_BACKEND
exec build-linux/dm2q-emu --backend kvm --display headless --samsung-rkp --arm32 --cores 8 \
    --kernel "$firmware/Image" --dtb "$firmware/dtb-dm2q.dtb" \
    --initrd "$firmware/ramdisk.cpio" --disk "$disk" \
    --keybox "${DM2Q_KEYBOX:-tools/macos/aosp-keybox.xml}" \
    --append "$(cat "$firmware/cmdline")" \
    --control-socket "run-linux/$name.sock" "$@"
