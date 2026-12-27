#!/bin/sh
set -eu
probe=$1
sys=$(mktemp -d)
trap 'rm -rf "$sys"' EXIT
card() {
    dir="$sys/class/drm/card$1"
    mkdir -p "$dir/device" "$dir-DP-1"
    ln -sfn "/bus/pci/drivers/$2" "$dir/device/driver"
    echo "$3" >"$dir/device/boot_vga"
    echo "$4" >"$dir-DP-1/status"
}
expect() {
    result=$("$probe" "$sys")
    if [ "$result" != "$1" ]; then
        echo "Expected $1, got $result" >&2
        exit 1
    fi
}
expect 'unknown kms'
mkdir -p "$sys/bus/pci/drivers/nvidia/0000:07:00.0"
expect 'nvidia vulkan'
for driver in amdgpu radeon xe i915 nouveau; do
    card 0 "$driver" 1 connected
    expect "$driver kms"
done
card 0 nvidia 1 disconnected
expect 'nvidia vulkan'
card 12 i915 0 connected
expect 'i915 kms'
card 0 nvidia 1 connected
expect 'nvidia kms'
mkdir -p "$sys/module/nvidia_drm/parameters"
echo N >"$sys/module/nvidia_drm/parameters/modeset"
expect 'i915 kms'
card 12 i915 0 disconnected
expect 'nvidia vulkan'
