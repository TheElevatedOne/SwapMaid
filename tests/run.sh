#!/bin/sh
# Command-line tests against made-up /proc files, as an ordinary user. --proc implies --dry-run,
# so nothing here can reach the real swap. Usage: tests/run.sh ./build/swapmaid
bin=$(realpath "$1")
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
proc="$tmp/proc"
conf="$tmp/swapmaid.conf"
failed=0
mkdir -p "$proc"
: > "$proc/fstab"

GIB=1048576 # in kB, as /proc counts

machine() { # RAM_GIB AVAILABLE_GIB, then swap lines on stdin: PATH TYPE SIZE_GIB USED_GIB PRIORITY
    rm -rf "$proc"/[0-9]*
    total=0
    used=0
    printf 'Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n' > "$proc/swaps"
    while read -r path type size in prio; do
        [ -n "$path" ] || continue
        printf '%s\t%s\t%s\t%s\t%s\n' "$path" "$type" $((size * GIB)) $((in * GIB)) "$prio" >> "$proc/swaps"
        total=$((total + size))
        used=$((used + in))
    done
    printf 'MemTotal: %s kB\nMemFree: 1 kB\nMemAvailable: %s kB\nSwapTotal: %s kB\nSwapFree: %s kB\n' \
        $(($1 * GIB)) $(($2 * GIB)) $((total * GIB)) $(((total - used) * GIB)) > "$proc/meminfo"
}

program() { # PID NAME SWAP_GIB: a program with this much in swap
    mkdir -p "$proc/$1"
    printf 'Name:\t%s\nState:\tS (sleeping)\nVmSwap:\t%s kB\n' "$2" $(($3 * GIB)) > "$proc/$1/status"
}

run() { "$bin" --proc "$proc" --config "$conf" "$@"; }

check() { # NAME EXPECTED_STATUS EXPECTED_TEXT COMMAND...
    name=$1
    want=$2
    text=$3
    shift 3
    out=$("$@" 2>&1)
    got=$?
    if [ "$got" != "$want" ]; then
        echo "FAIL $name: exit $got, expected $want"
        echo "$out" | sed 's/^/    /'
        failed=$((failed + 1))
    elif [ -n "$text" ] && ! printf '%s\n' "$out" | grep -qF -- "$text"; then
        echo "FAIL $name: no \"$text\" in the output"
        echo "$out" | sed 's/^/    /'
        failed=$((failed + 1))
    fi
}

: > "$conf"

# Options
check "version" 0 "swapmaid " "$bin" --version
check "help" 0 "Usage: swapmaid" "$bin" --help
check "bad option" 2 "Try 'swapmaid --help'" "$bin" --nope
check "unknown command" 2 "unknown command 'sweep'" "$bin" sweep
check "extra argument" 2 "unexpected argument" "$bin" status now
check "missing config" 1 "No such file" "$bin" --config "$tmp/none.conf" status

# This machine: 31 GiB RAM, 14 available, 7 of 8 GiB swap used
machine 31 14 <<'EOF'
/dev/nvme0n1p3 partition 8 7 -1
EOF
check "status RAM" 0 "RAM   17.0 GiB of 31.0 GiB used (55%)" run status
check "status swap" 0 "Swap  7.0 GiB of 8.0 GiB used (88%)" run status
check "status device" 0 "/dev/nvme0n1p3  partition  7.0 GiB of 8.0 GiB  priority -1" run status
check "status is the default" 0 "A clean now would move all of it" run
program 4242 firefox 3
program 4243 clangd 1
check "status biggest program" 0 "The biggest program in swap is firefox (4242) with 3.0 GiB." run status
check "status service waits" 0 "The service waits for RAM use to stay under 15.5 GiB for 60s" run status
check "clean fits" 0 "Would move 7.0 GiB back into RAM, swap is empty." run clean
check "clean names the device" 0 "/dev/nvme0n1p3: would move 7.0 GiB." run clean
check "quiet" 0 "" run --quiet clean
[ -z "$(run --quiet clean 2>&1)" ] || { echo "FAIL quiet prints something"; failed=$((failed + 1)); }

# RAM use is low: the service would act
machine 31 20 <<'EOF'
/dev/nvme0n1p3 partition 8 7 -1
EOF
check "status service due" 0 "The service cleans once RAM use has stayed under 15.5 GiB for 60s." run status

# Little in swap
machine 31 20 <<'EOF'
/dev/nvme0n1p3 partition 8 2 -1
EOF
check "status under min_swap" 0 "The service cleans once more than 4.0 GiB of swap is used." run status
check "clean moves it anyway" 0 "Would move 2.0 GiB" run clean

# More in swap than fits: 8 GiB RAM, 5 available, 10% (819 MiB) kept free
machine 8 5 <<'EOF'
/dev/sda2 partition 16 6 -2
EOF
for pid in 1 2 3 4 5 6; do program "30$pid" "tab$pid" 1; done
check "status partial" 0 "A clean now would move up to 4.2 GiB, no more fits while 819 MiB of RAM is kept free." run status
check "clean partial" 3 "Would move up to 4.2 GiB back into RAM, at least 1.8 GiB stays in swap" run clean
check "clean partial device" 3 "/dev/sda2: would move up to 4.2 GiB of 6.0 GiB." run clean

# The same, but it all belongs to one program: that cannot come back in part
machine 8 5 <<'EOF'
/dev/sda2 partition 16 6 -2
EOF
program 500 blender 6
check "status one big program" 0 "A clean now would move nothing: 4.2 GiB of RAM can be used and the next step needs 6.0 GiB." run status
check "clean one big program" 3 "/dev/sda2: no room for it: 4.2 GiB of RAM can be used, it needs 6.0 GiB." run clean

# No room at all
machine 8 0 <<'EOF'
/dev/sda2 partition 16 6 -2
EOF
check "status no room" 0 "A clean now would move nothing: 0 B of RAM can be used" run status
check "clean no room" 3 "no room for it" run clean

# Two big programs and little room: the next step is one of them
machine 8 3 <<'EOF'
/dev/sda2 partition 16 6 -2
EOF
program 600 blender 4
program 601 krita 2
check "clean names the program" 3 "no room for the next step: 2.2 GiB of RAM can be used, and blender (600) alone has 4.0 GiB in swap." run clean
check "clean moves nothing" 3 "Would move nothing, 6.0 GiB stays in swap." run clean

# Empty swap, and none
machine 16 8 <<'EOF'
/swapfile file 4 0 -2
EOF
check "status empty" 0 "Swap is empty, nothing to clean." run status
check "clean empty" 0 "Swap is empty, nothing to clean." run clean
machine 16 8 < /dev/null
check "status no swap" 0 "Swap  none active" run status
check "clean no swap" 0 "No swap is active." run clean

# Configuration
machine 8 5 <<'EOF'
/dev/sda2 partition 16 6 -2
EOF
for pid in 1 2 3 4 5 6; do program "30$pid" "tab$pid" 1; done
printf 'reserve = 3G\nmin_swap = 1G\nmax_ram = 80%%\nsettle = 2m\n' > "$conf"
check "config reserve" 3 "Would move up to 2.0 GiB back into RAM, at least 4.0 GiB stays in swap" run clean
check "config settle" 0 "has stayed under 6.4 GiB for 120s" run status
printf 'reserve = most\n' > "$conf"
check "config bad value" 1 "swapmaid.conf:1: reserve:" run status
printf 'colour = pink\n' > "$conf"
check "config unknown setting" 1 "colour: unknown setting" run status
: > "$conf"

# Without --proc the real thing needs root, and says so before doing anything
if [ "$(id -u)" != 0 ]; then
    check "clean needs root" 1 "clean needs root" "$bin" --config "$conf" clean
    check "watch needs root" 1 "watch needs root" "$bin" --config "$conf" watch
fi

if [ "$failed" -eq 0 ]; then
    echo "cli: all passed"
else
    echo "cli: $failed failed"
    exit 1
fi
