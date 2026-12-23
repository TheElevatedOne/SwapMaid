# SwapMaid

![Static Badge](https://img.shields.io/badge/CLAUDE-VIBECODED?style=for-the-badge&logo=claude&label=VIBECODED&labelColor=%23333333&color=%23de7356) [![AUR Version](https://img.shields.io/aur/version/swapmaid-bin?style=for-the-badge&logo=archlinux)](https://aur.archlinux.org/packages/swapmaid-bin) [![AUR Version](https://img.shields.io/aur/version/swapmaid-git?style=for-the-badge&logo=archlinux)](https://aur.archlinux.org/packages/swapmaid-git)

<p align="center"><img src="assets/icon.png" alt="SwapMaid icon: a memory chip in a maid's uniform, with a feather duster" width="128"></p>

Moves what sits in swap back into RAM on Linux, by hand with one command or on its own with a service.

Swap fills up when RAM runs out, and it stays full after the RAM is free again: the kernel only reads a page
back when a program touches it, so everything that was pushed out stays slow until the next reboot. SwapMaid
empties the swap once memory use has calmed down.

```console
$ swapmaid
RAM   9.6 GiB of 31.3 GiB used (31%)
Swap  7.8 GiB of 8.0 GiB used (98%)
  /dev/nvme0n1p3  partition  7.8 GiB of 8.0 GiB  priority -1

A clean now would move all of it back into RAM.
The biggest program in swap is firefox (4242) with 1.9 GiB.
The service cleans once RAM use has stayed under 15.6 GiB for 60s.
$ sudo swapmaid clean
/dev/nvme0n1p3: moving 7.8 GiB back into RAM.
Moved 7.8 GiB back into RAM, swap is empty.
```

- **Waits for a calm moment**: the service acts only when more than 4 GiB of swap is used and RAM use has
  stayed under 50% for 60 seconds. All three numbers are settings.
- **Never fills the RAM**: 10% of it stays available. If the swap holds more than fits, SwapMaid moves back
  as many whole programs as fit, stops, and leaves the rest in swap with swap still on.
- **Leaves swap as it found it**: every device comes back with the priority and discard policy it had.
- **Small**: about 1500 lines of C, no dependencies besides libc, nothing is ever executed.
- **Dry run**: `swapmaid clean -n` shows what would move and changes nothing.

## Sections

- **[Requirements](#requirements)**
- **[Install](#install)**
- **[Usage](#usage)**
- **[Configuration](#configuration)**
- **[How it works](#how-it-works)**
- **[What is tested](#what-is-tested)**
- **[License](#license)**

## Requirements

- Linux 3.14 or newer (for `MemAvailable` in `/proc/meminfo`).
- systemd, for the service. `swapmaid status` and `swapmaid clean` work without it.

## Install

### Arch Linux (AUR)

| Package | Built from |
|---|---|
| [`swapmaid-bin`](https://aur.archlinux.org/packages/swapmaid-bin) | the release tarball |
| [`swapmaid-git`](https://aur.archlinux.org/packages/swapmaid-git) | the latest commit |

```sh
paru -S swapmaid-bin
sudo systemctl enable --now swapmaid.service
```

### Release tarball

The [releases](https://github.com/TheElevatedOne/SwapMaid/releases) hold a tarball for x86_64 and one for aarch64,
laid out for `/`:

```sh
tar -xzf swapmaid-*-linux-x86_64.tar.gz
sudo cp -a swapmaid-*-linux-x86_64/usr /
sudo cp -n swapmaid-*-linux-x86_64/etc/swapmaid.conf /etc/
sudo systemctl daemon-reload
sudo systemctl enable --now swapmaid.service
```

### Building

Needs a C compiler and `make`.

```sh
make
sudo make install
sudo systemctl enable --now swapmaid.service
```

`make install` puts the program in `/usr/local/bin`, the service in `/etc/systemd/system`, the configuration in
`/etc/swapmaid.conf` (an existing one is kept) and the bash, zsh and fish completions in `/usr/local/share`. With
`PREFIX=/usr` the service goes to `/usr/lib`. `sudo make uninstall` removes them again and leaves
`/etc/swapmaid.conf`.

`make test` runs the test suite as an ordinary user against made-up `/proc` files. It never touches the real swap.

## Usage

```text
Usage: swapmaid [OPTION]... [COMMAND]

Moves what sits in swap back into RAM, as far as it fits.

Commands:
  status   show RAM and swap use and what a clean would do (the default)
  clean    move swap back into RAM now; needs root
  watch    keep running and clean when a lot of swap is used and RAM use has
           settled at a low level; this is what swapmaid.service runs

Options:
  -n, --dry-run       show what would be done and change nothing
  -c, --config FILE   read FILE instead of /etc/swapmaid.conf
  -q, --quiet         print errors only
  -h, --help          show this help
  -V, --version       show the version

Exit status: 0 all moved or nothing to do, 1 error, 2 wrong usage,
3 some of it stays in swap, 4 a swap device is off and did not come back.
```

| Command | What it does |
|---|---|
| `swapmaid` | Shows RAM and swap use, every swap device, how much a clean would move and what the service is waiting for. Needs no root. |
| `sudo swapmaid clean` | Cleans now. It ignores `min_swap`, `max_ram` and `settle`; only `reserve` applies. <kbd>Ctrl</kbd>+<kbd>C</kbd> stops it safely, swap stays on. |
| `swapmaid clean -n` | Shows what a clean would move. Needs no root. |
| `sudo systemctl enable --now swapmaid.service` | Starts the service now and at every boot. |
| `journalctl -u swapmaid.service` | Shows what the service did. |

When the swap holds more than the RAM has room for, a clean is partial:

```console
$ sudo swapmaid clean
/dev/sda2: moving 6.0 GiB back into RAM.
Moved 3.0 GiB back into RAM, 3.0 GiB stays in swap: no more fits while 819 MiB of RAM is kept free.
$ echo $?
3
```

The size of the swap does not matter for this, only how much of it is used. Swap that is bigger than the RAM is
fine.

The kernel brings memory back one program at a time and cannot stop in the middle of one. So a partial clean
moves whole programs, and it stops while the biggest one that is still in swap would fit. If a single program
has more in swap than the RAM has room for, nothing moves and SwapMaid names that program.

## Configuration

`/etc/swapmaid.conf`, one `setting = value` per line. The file is optional; the packages install it with every
line commented out. After a change run `sudo systemctl reload swapmaid.service`.

| Setting | Default | Meaning |
|---|---|---|
| `min_swap` | `4G` | The service cleans once more than this much swap is used. A size, or a percentage of the whole swap. |
| `max_ram` | `50%` | ... and RAM use has stayed below this. A percentage of the RAM, or a size. |
| `settle` | `60s` | ... for this long. One look above `max_ram` starts the wait again. |
| `interval` | `10s` | How often the service looks. |
| `reserve` | `10%` | RAM that is always left available. A clean stops when it gets there. Applies to `swapmaid clean` too. A percentage of the RAM up to 90%, or a size. |

Sizes take `K`, `M`, `G` or `T`, as powers of 1024. Times take `s`, `m` or `h`. RAM use is `MemTotal` minus
`MemAvailable`, the "used" that `free` shows.

## How it works

The only way to make the kernel empty a swap device is to turn it off. For each device with something in it,
highest priority first, SwapMaid:

1. checks that there is room for the next step. The room is available RAM minus `reserve`. The step is
   everything in the device, or, when that does not fit, the biggest program in swap plus the shared memory
   in swap plus 128 MiB;
2. checks that the device could be turned on again from where it runs, and works out its priority and discard
   policy (from `/proc/swaps`, `/etc/fstab` and systemd `.swap` units);
3. calls `swapoff(2)` in a child process and looks at `/proc` every 20 ms. When the room is too small for the
   next step, or on <kbd>Ctrl</kbd>+<kbd>C</kbd>, the child gets a signal. `swapoff` finishes the program it
   is at, gives up, and the kernel leaves the device on with whatever is still in it;
4. calls `swapon(2)` right after a `swapoff` that went through.

If a device ever fails to come back, SwapMaid says so, prints the `swapon` command for it and exits with
status 4. The service keeps retrying.

Things to know:

- While a device is being emptied it takes no new pages. With a single swap device there is no usable swap for
  that time, which is why `reserve` exists.
- Shared memory and tmpfs files in swap belong to no program. They come back first and in one piece. SwapMaid
  estimates their size as the used swap minus what the programs have in it.
- <kbd>Ctrl</kbd>+<kbd>C</kbd> and stopping the service take effect when the program that is being moved is
  done, which can take a while for a big one.
- Reading several GiB back takes from seconds to a few minutes. The service runs at the lowest CPU and I/O
  priority.
- Devices with a default (negative) priority can end up in a different order among themselves after a partial
  clean.
- Pages in swap cost nothing until a program needs them. If your swap fills up once and is never touched again,
  you do not need this.

## What is tested

Every push runs, on x86_64 and aarch64:

- unit tests of the parsers and of the clean logic against a made-up machine;
- an integration test as root on the runner's kernel: memory is pushed into a swap file, a swap partition (a
  loop device) and, on x86_64, the runner's zram swap. `swapmaid clean` and the sandboxed service have to
  empty them, put them back at their priority and leave the memory intact. A second run with eight programs
  and too little room has to stop early, within the room it had, with swap still on.

Not tested: encrypted swap, and a discard policy on a real SSD.

## License

[GPL-3.0-or-later](LICENSE)
