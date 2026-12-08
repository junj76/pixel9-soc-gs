#!/system/bin/sh
set -eu

fail() {
    printf 'zlogswap: %s\n' "$*" >&2
    exit 1
}

[ "$(id -u)" -eq 0 ] || fail 'Run as root.'
cd "$(dirname "$0")"

zram_sysfs=/sys/block/zlogswap_zram0
zram_dev=/dev/block/zlogswap_zram0
old_zram_dev=/dev/block/zram0
swap_partition=/dev/block/by-name/swap_area
dm_name=swap_area_dev
size_bytes=$((1024 * 1024 * 1024))
size_sectors=$((size_bytes / 512))

block_devno() (
    hex=$(stat -Lc '%t:%T' "$1") || exit 1
    printf '%d:%d\n' "$((0x${hex%:*}))" "$((0x${hex#*:}))"
)

active_swap_path() (
    [ -b "$1" ] || exit 0
    wanted=$(block_devno "$1") || exit 1
    while read -r path type rest; do
        [ "$type" = partition ] && [ -b "$path" ] || continue
        actual=$(block_devno "$path") || exit 1
        if [ "$actual" = "$wanted" ]; then
            printf '%s\n' "$path"
            exit 0
        fi
    done < /proc/swaps || exit 1
    exit 0
)

wait_for_block_device() {
    retries=5
    while [ ! -b "$1" ]; do
        [ "$retries" -gt 0 ] || fail "Block device did not appear: $1"
        sleep 1
        retries=$((retries - 1))
    done
}

[ -b "$swap_partition" ] || fail "Missing block device: $swap_partition"
partition_dev=$(block_devno "$swap_partition")
partition_sectors=$(cat "/sys/dev/block/$partition_dev/size")
[ "$partition_sectors" -ge "$size_sectors" ] || fail 'Swap partition is smaller than 1 GiB.'

# Check the replacement files before changing the running swap configuration.
[ -r ./rmmod_zlogswap.sh ] || fail 'Missing rmmod_zlogswap.sh.'
for module in zlogswap_zram zlogswap_zcomp_cpu zlogswap_zcomp_eh; do
    [ -r "./$module.ko" ] || fail "Missing module: $module.ko"
done
sh ./rmmod_zlogswap.sh || fail 'Unloading the previous installation failed.'

# The compressor modules depend on the zram module.
for module in zlogswap_zram zlogswap_zcomp_cpu zlogswap_zcomp_eh; do
    insmod "./$module.ko" || fail "Could not load $module."
done

[ -r "$zram_sysfs/dev" ] || fail "Missing sysfs device: $zram_sysfs"
wait_for_block_device "$zram_dev"
zram_devno=$(block_devno "$zram_dev")
[ "$zram_devno" = "$(cat "$zram_sysfs/dev")" ] || fail "Device number mismatch: $zram_dev"

current_size=$(cat "$zram_sysfs/disksize")
case "$current_size" in
    0) printf '%s\n' "$size_bytes" > "$zram_sysfs/disksize" ;;
    "$size_bytes") ;;
    *) fail "Unexpected zlogswap disksize ($current_size bytes). Reset it before resizing." ;;
esac

if ! device_path=$(dmctl getpath "$dm_name" 2>/dev/null); then
    dmctl create "$dm_name" linear 0 "$size_sectors" "$swap_partition" 0 ||
        fail "Could not create mapper $dm_name."
    device_path=$(dmctl getpath "$dm_name") || fail "Could not resolve mapper $dm_name."
fi
wait_for_block_device "$device_path"

# Android dmctl prints one header followed by the table targets.
mapper_table=$(dmctl table "$dm_name") || fail "Could not read the table for $dm_name."
printf '%s\n' "$mapper_table" | awk -v range="0-$size_sectors:" -v dev="$partition_dev" '
    NR == 2 && NF == 4 && $1 == range && $2 == "linear," && $3 == dev && $4 == "0" { valid = 1 }
    END { exit !(NR == 2 && valid) }
' || fail "Unexpected table for mapper $dm_name."

backend_attr=$zram_sysfs/zlogswap_loop_device
bound_path=$(cat "$backend_attr")
if [ -z "$bound_path" ]; then
    printf '%s\n' "$device_path" > "$backend_attr" || fail 'Could not bind the backend.'
else
    [ -b "$bound_path" ] || fail "Bound device is missing: $bound_path"
    bound_devno=$(block_devno "$bound_path")
    mapper_devno=$(block_devno "$device_path")
    [ "$bound_devno" = "$mapper_devno" ] || fail "A different backend is bound: $bound_path"
fi
printf 'zlogswap backend: %s\n' "$device_path"

active_new=$(active_swap_path "$zram_dev") || fail 'Could not read current zlogswap swap state.'
active_old=$(active_swap_path "$old_zram_dev") || fail 'Could not read original zram swap state.'
if [ "$active_old" = "$active_new" ]; then
    active_old=
fi

if [ -z "$active_new" ]; then
    mkswap "$zram_dev" || fail "Could not initialize swap on $zram_dev."
fi
if [ -n "$active_old" ]; then
    swapoff "$active_old" || fail "Could not disable swap on $active_old."
fi
if [ -z "$active_new" ] && ! swapon "$zram_dev"; then
    if [ -n "$active_old" ]; then
        swapon "$active_old" || fail "Could not activate $zram_dev or restore $active_old."
        printf 'Restored swap on %s\n' "$active_old" >&2
    fi
    fail "Could not activate swap on $zram_dev."
fi

printf 'Active swap device: %s\n' "$zram_dev"
cat /proc/swaps

printf '\nZlogswap sysfs (%s)\n' "$zram_sysfs"
for attr in disksize initstate comp_algorithm zlogswap_loop_device zswapd_low_mb zswapd_high_mb; do
    if value=$(cat "$zram_sysfs/$attr" 2>/dev/null); then
        printf '%s=%s\n' "$attr" "$value"
    else
        printf 'zlogswap: could not read %s\n' "$zram_sysfs/$attr" >&2
    fi
done

if [ -r "$zram_sysfs/zlogswap_show" ]; then
    printf '\nZlogswap status\n'
    cat "$zram_sysfs/zlogswap_show" ||
        printf 'zlogswap: could not read %s\n' "$zram_sysfs/zlogswap_show" >&2
fi
