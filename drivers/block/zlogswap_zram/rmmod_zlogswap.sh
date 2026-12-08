#!/system/bin/sh
set -eu

fail() {
    printf 'zlogswap: %s\n' "$*" >&2
    exit 1
}

[ "$(id -u)" -eq 0 ] || fail 'Run as root.'

block_devno() (
    hex=$(stat -Lc '%t:%T' "$1") || exit 1
    printf '%d:%d\n' "$((0x${hex%:*}))" "$((0x${hex#*:}))"
)

# /proc/swaps may list a different path for the same block device.
active_swap_path() (
    while read -r path type rest; do
        [ "$type" = partition ] && [ -b "$path" ] || continue
        actual=$(block_devno "$path") || exit 1
        if [ "$actual" = "$1" ]; then
            printf '%s\n' "$path"
            exit 0
        fi
    done < /proc/swaps || exit 1
    exit 0
)

for device in /sys/block/zlogswap_zram*; do
    [ -d "$device" ] || continue
    devno=$(cat "$device/dev") || fail "Could not read device number for $device."
    swap_path=$(active_swap_path "$devno") || fail 'Could not read active swap devices.'
    if [ -n "$swap_path" ]; then
        printf 'Disabling swap on %s\n' "$swap_path"
        swapoff "$swap_path" || fail "Could not disable swap on $swap_path."
    fi

    initstate=$(cat "$device/initstate") || fail "Could not read initstate for $device."
    if [ "$initstate" != 0 ]; then
        printf 'Resetting %s\n' "${device##*/}"
        printf '1\n' > "$device/reset" || fail "Could not reset $device."
    fi
    initstate=$(cat "$device/initstate") || fail "Could not verify reset for $device."
    [ "$initstate" = 0 ] || fail "$device is still initialized."
    backend=$(cat "$device/zlogswap_loop_device") || fail "Could not verify backend for $device."
    [ -z "$backend" ] || fail "$device still has a backend bound: $backend"
done

# The compressor modules depend on the zram module.
for module in zlogswap_zcomp_cpu zlogswap_zcomp_eh zlogswap_zram; do
    if [ -d "/sys/module/$module" ]; then
        printf 'Unloading %s\n' "$module"
        rmmod "$module" || fail "Could not unload $module. Check /proc/modules for references."
    fi
done

# Match by DM name so an absent mapper is a successful no-op.
for dm_name_file in /sys/block/dm-*/dm/name; do
    [ -r "$dm_name_file" ] || continue
    name=$(cat "$dm_name_file") || fail "Could not read $dm_name_file."
    [ "$name" = swap_area_dev ] || continue
    printf 'Removing mapper %s\n' "$name"
    dmctl delete "$name" || fail "Could not remove mapper $name."
    break
done

printf '%s\n' 'zlogswap unloaded.'
