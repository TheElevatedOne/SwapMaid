# Changelog

## 0.1.0

First release.

- `swapmaid status` shows RAM and swap use, every swap device and how much a clean would move
- `swapmaid clean` moves swap back into RAM and puts every device back with its priority and discard policy
- A clean keeps `reserve` (10% of the RAM) available: it moves back whole programs while they fit, and what
  does not fit stays in swap, with swap on
- `swapmaid.service` cleans on its own once more than 4 GiB of swap is used and RAM use has stayed under 50%
  for 60 seconds
- `/etc/swapmaid.conf` for the thresholds, `--dry-run`, bash, zsh and fish completions
