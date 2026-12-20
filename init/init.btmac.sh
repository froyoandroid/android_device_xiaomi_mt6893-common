#!/vendor/bin/sh
#
# init.btmac.sh - publish the factory Bluetooth address as vendor.bt.macaddr
#
# Runs once per boot (exec_start from init.btmac.rc) BEFORE the BT HAL starts.
# The patched libbluetooth_mtk.so reads vendor.bt.macaddr (instead of
# ro.boot.btmacaddr) while nvdata BT_Addr still holds the 00:00:46:00:00:01
# template, and no longer writes anything back to NVRAM.
#
# READ-ONLY: the nvram partition is only read with dd. Nothing is ever written
# to /dev/block/by-name/nvram or /mnt/vendor/nvdata.
#
# $1 = ${ro.boot.serialno} expanded by init (this domain may not read
#      serialno_prop itself: AOSP neverallow). Used only for the fallback.

PROP=vendor.bt.macaddr
BLK=/dev/block/by-name/nvram
# Factory BinRegion BT record: 6 address bytes, then this radio header.
PATTERN=6000231000000800
# Search window: first 1 MiB (16 x 64 KiB). Factory record is at 0x20006 on chopin.
WIN_BS=65536
WIN_CNT=16
SERIAL="$1"

info() { log -t btmac -p i "$*"; }
warn() { log -t btmac -p w "$*"; }

# $1: 12 lowercase hex digits. Accept unicast, not all-0, not all-f, not template.
valid() {
    case "$1" in
        [0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]) ;;
        *) return 1 ;;
    esac
    case "$1" in
        000000000000|ffffffffffff|000046000001) return 1 ;;
    esac
    # bit 0 of the first octet = group/multicast address
    case "$1" in
        ?[13579bdf]*) return 1 ;;
    esac
    return 0
}

# 04e59816e03f -> 04:E5:98:16:E0:3F
fmt() {
    echo "$1" | sed 's/\(..\)/\1:/g; s/:$//' | tr 'a-f' 'A-F'
}

mac=""
src=""

if [ -r "$BLK" ]; then
    # (some toybox xxd -p builds pad lines with a space: strip spaces too)
    # Byte offsets (in the hex stream) of every PATTERN hit inside the window.
    for hoff in $(dd if="$BLK" bs=$WIN_BS count=$WIN_CNT 2>/dev/null | xxd -p | tr -d ' \n' \
                  | grep -o -b "$PATTERN" | cut -d: -f1); do
        [ $((hoff % 2)) -eq 0 ] || continue          # must be byte aligned
        boff=$((hoff / 2))
        [ $boff -ge 6 ] || continue
        cand=$(dd if="$BLK" bs=1 skip=$((boff - 6)) count=6 2>/dev/null | xxd -p | tr -d ' \n')
        if valid "$cand"; then
            mac=$cand
            src=$(printf 'nvram+0x%x' $((boff - 6)))
            break
        fi
    done
else
    warn "$BLK not readable"
fi

if [ -z "$mac" ]; then
    # Fallback: stable, locally administered unicast address from the serial.
    if [ -n "$SERIAL" ] && [ "$SERIAL" != "none" ]; then
        h=$(printf '%s' "btmac:$SERIAL" | sha256sum | cut -c1-10)
        mac="02$h"
        src="serialno fallback"
    fi
fi

if [ -n "$mac" ] && valid "$mac"; then
    setprop "$PROP" "$(fmt "$mac")"
    info "set $PROP from $src"
else
    warn "no usable BT address found; $PROP left unset"
fi
exit 0
