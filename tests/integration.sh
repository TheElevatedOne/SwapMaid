#!/bin/sh
# Integration test on a real kernel, as root: the real swapoff and swapon, and the real service.
#
# It makes its own swap file and loop device, but "swapmaid clean" empties whatever other swap the
# machine has as well. It is written for CI runners (.github/workflows/build.yml), not for your
# computer, and refuses to run unless SWAPMAID_INTEGRATION=yes is set.
#
# Usage: sudo SWAPMAID_INTEGRATION=yes sh tests/integration.sh BINARY PAGEOUT SERVICE_FILE
set -u

if [ "${SWAPMAID_INTEGRATION:-}" != yes ]; then
    echo "Not run: this test turns the swap of this machine off and on. Set SWAPMAID_INTEGRATION=yes if you mean it."
    exit 2
fi
if [ "$(id -u)" != 0 ] || [ $# != 3 ]; then
    echo "Usage: sudo SWAPMAID_INTEGRATION=yes sh tests/integration.sh BINARY PAGEOUT SERVICE_FILE"
    exit 2
fi

bin=$(realpath "$1")
pageout=$(realpath "$2")
template=$(realpath "$3")
work=$(mktemp -d /var/tmp/swapmaid-it.XXXXXX)
file="$work/swapfile"
image="$work/loop.img"
conf="$work/swapmaid.conf"
unit=swapmaid-integration.service
loop=""
helpers=""
failed=0

cleanup() {
    systemctl stop "$unit" 2>/dev/null
    rm -f "/run/systemd/system/$unit"
    systemctl daemon-reload 2>/dev/null
    for helper in $helpers; do
        kill "$helper" 2>/dev/null
    done
    swapoff "$file" 2>/dev/null
    if [ -n "$loop" ]; then
        swapoff "$loop" 2>/dev/null
        losetup -d "$loop" 2>/dev/null
    fi
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 1' INT TERM

fail() {
    echo "FAIL: $*"
    failed=$((failed + 1))
}

# A column of /proc/swaps for one device: 4 = used kB, 5 = priority. Empty when it is off.
field() {
    awk -v path="$1" -v column="$2" '$1 == path { print $column }' /proc/swaps
}

# PATH PRIORITY: the device is on, at this priority.
active() {
    got=$(field "$1" 5)
    if [ "$got" = "$2" ]; then
        echo "   ok: $1 is on at priority $2"
    else
        fail "$1: priority '$got', expected $2 (nothing means it is off)"
    fi
}

# PATH: nothing left in it.
emptied() {
    got=$(field "$1" 4)
    if [ -n "$got" ] && [ "$got" -le 1024 ]; then
        echo "   ok: $1 is empty"
    else
        fail "$1: ${got:-?} kB still used"
    fi
}

# NAME SIZE_MIB [scope]: starts a helper and waits until its memory is in swap. Sets $pid.
# With "scope" the helper gets a cgroup of its own, for evict().
page_out() {
    if [ "${3:-}" = scope ]; then
        systemd-run --quiet --scope --collect "$pageout" "$2" "$work/$1" &
    else
        "$pageout" "$2" "$work/$1" &
    fi
    pid=$!
    helpers="$helpers $pid"
    tries=0
    while [ ! -e "$work/$1.ready" ]; do
        tries=$((tries + 1))
        if [ "$tries" -gt 1200 ] || ! kill -0 "$pid" 2>/dev/null; then
            fail "$1: its memory did not go into swap"
            return 1
        fi
        sleep 0.1
    done
    paged=$(cat "$work/$1.ready")
    if [ "$paged" -lt $(($2 * 512)) ]; then
        fail "$1: only $paged kB of $2 MiB went into swap"
        return 1
    fi
    echo "   $1: $((paged / 1024)) MiB paged out"
}

# PID: pages that were just written to swap are still in RAM as well, in the swap cache, and
# reading them back costs no memory. This makes the kernel drop them, so that it does.
evict() {
    group="/sys/fs/cgroup$(sed -n 's/^0:://p' "/proc/$1/cgroup")"
    for round in 1 2 3; do
        cat "$group/memory.current" > "$group/memory.reclaim" 2>/dev/null
    done
    now=$(cat "$group/memory.current")
    echo "   $((now / 1048576)) MiB of it left in RAM"
    [ "$now" -lt 134217728 ] || fail "could not get the helper's memory out of RAM"
}

# NAME PID MAX_KB: wakes the helper; its memory has to be intact, with at most MAX_KB still in swap.
finish() {
    kill -USR1 "$2" 2>/dev/null
    wait "$2"
    status=$?
    left=""
    verdict="missing"
    [ -e "$work/$1.done" ] && read -r left verdict < "$work/$1.done"
    if [ "$verdict" != intact ] || [ "$status" != 0 ]; then
        fail "$1: memory is $verdict (helper exit $status)"
    elif [ "$left" -gt "$3" ]; then
        fail "$1: $left kB still in swap, expected at most $3"
    else
        echo "   ok: $1 has its memory back intact, $left kB in swap"
    fi
}

zram=$(awk '$1 ~ /^\/dev\/zram/ { print $1; exit }' /proc/swaps)
if [ -n "$zram" ]; then
    echo "== 0. This machine has zram swap: a clean empties it and puts it back"
    priority=$(field "$zram" 5)
    page_out z 64
    pid_z=$pid
    sed 's/^/   /' /proc/swaps
    "$bin" --config /dev/null clean > "$work/clean.log" 2>&1
    status=$?
    sed 's/^/   /' "$work/clean.log"
    [ "$status" = 0 ] || fail "clean: exit $status, expected 0"
    active "$zram" "$priority"
    emptied "$zram"
    finish z "$pid_z" 1024
fi

echo "== Setting up a swap file and a loop device"
dd if=/dev/zero of="$file" bs=1M count=1536 status=none
chmod 600 "$file"
mkswap "$file" > /dev/null
dd if=/dev/zero of="$image" bs=1M count=256 status=none
loop=$(losetup --find --show "$image")
mkswap "$loop" > /dev/null
swapon -p 90 "$loop"
: > "$conf"

echo "== 1. A clean empties a partition and a file and puts both back as they were"
page_out a 64 # into the loop device, the highest priority there is so far
pid_a=$pid
swapon -p 100 "$file"
page_out b 64 # into the file
pid_b=$pid
sed 's/^/   /' /proc/swaps
[ "$(field "$loop" 4)" -ge 32768 ] || fail "nothing went into $loop"
[ "$(field "$file" 4)" -ge 32768 ] || fail "nothing went into $file"
"$bin" --config "$conf" status | sed 's/^/   /'
"$bin" --config "$conf" clean > "$work/clean.log" 2>&1
status=$?
sed 's/^/   /' "$work/clean.log"
[ "$status" = 0 ] || fail "clean: exit $status, expected 0"
grep -q 'swap is empty' "$work/clean.log" || fail "clean does not say that swap is empty"
active "$loop" 90
active "$file" 100
emptied "$loop"
emptied "$file"
finish a "$pid_a" 1024
finish b "$pid_b" 1024

echo "== 2. With little room it moves whole programs while they fit, stops, and leaves swap on"
# swapoff cannot stop in the middle of a program, so this takes several: 8 x 128 MiB, 448 MiB of room.
pids_c=""
for number in 1 2 3 4 5 6 7 8; do
    page_out "c$number" 128 scope
    evict "$pid"
    pids_c="$pids_c $pid"
done
before=$(field "$file" 4)
available=$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo)
printf 'reserve = %sK\n' $((available - 448 * 1024)) > "$conf"
"$bin" --config "$conf" status | sed 's/^/   /'
"$bin" --config "$conf" clean > "$work/clean.log" 2>&1
status=$?
sed 's/^/   /' "$work/clean.log"
[ "$status" = 3 ] || fail "clean with 448 MiB of room: exit $status, expected 3"
active "$file" 100
active "$loop" 90
after=$(field "$file" 4)
after=${after:-0}
echo "   $(((before - after) / 1024)) of $((before / 1024)) MiB moved, $((after / 1024)) MiB left"
[ "$after" -gt 0 ] || fail "everything moved although there was room for 448 MiB only"
[ "$after" -lt "$before" ] || fail "nothing moved although there was room for 448 MiB"
# What it promises is that the reserve stays available. More than 448 MiB may well have moved:
# the kernel hands out memory it keeps per CPU first, and that is not counted as available.
floor=$((available - 448 * 1024))
now=$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo)
echo "   $(((now - floor) / 1024)) MiB above the reserve"
[ "$now" -ge $((floor - 32 * 1024)) ] || fail "available RAM is $(((floor - now) / 1024)) MiB under the reserve"
number=0
for helper in $pids_c; do
    number=$((number + 1))
    finish "c$number" "$helper" 140000
done

echo "== 3. The service does the same on its own, inside its sandbox"
printf 'min_swap = 16M\nmax_ram = 100%%\nsettle = 2s\ninterval = 1s\n' > "$conf"
sed "s|^ExecStart=.*|ExecStart=$bin --config $conf watch|" "$template" > "/run/systemd/system/$unit"
systemctl daemon-reload
page_out d 64
pid_d=$pid
systemctl start "$unit" || fail "the service did not start"
tries=0
while :; do
    used=$(field "$file" 4)
    [ -n "$used" ] && [ "$used" -le 1024 ] && break
    tries=$((tries + 1))
    if [ "$tries" -gt 60 ]; then
        fail "the service did not clean within 60 s"
        break
    fi
    sleep 1
done
sleep 1
systemctl is-active --quiet "$unit" || fail "the service is not running any more"
active "$file" 100
active "$loop" 90
emptied "$file"
finish d "$pid_d" 1024
systemctl reload "$unit" || fail "the service did not take a reload"
sleep 2
systemctl stop "$unit"
journalctl --sync 2>/dev/null
journalctl -u "$unit" --no-pager -o cat > "$work/journal.log" 2>&1
sed 's/^/   /' "$work/journal.log"
grep -q 'back into RAM' "$work/journal.log" || fail "the journal says nothing about a clean"
grep -q 'Read the configuration again' "$work/journal.log" || fail "the journal says nothing about the reload"
grep -q 'Stopping' "$work/journal.log" || fail "the service did not stop cleanly"

if [ "$failed" -eq 0 ]; then
    echo "integration: all passed"
else
    echo "integration: $failed failed"
    exit 1
fi
