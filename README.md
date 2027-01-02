# 2.11BSD-Ports

Standalone utilities and clean-room ports for
[2.11BSD for NeoKB11](https://github.com/NeoChen1024/2.11BSD), built with
[kb11cc](https://github.com/NeoChen1024/kb11cc).

Each port under `ports/<name>/` is self-contained: it builds natively on
2.11BSD using `/bin/make` and `kb11cc`, and cross-compiles on a modern host.
Tools that talk to a host peer also compile as native host binaries from the
same sources.

## Ports

| Port | Description |
|---|---|
| [`iperf1nh`](ports/iperf1nh/) | Minimal TCP/UDP throughput and ping-pong RTT benchmark tool (2.11BSD and host) |
| [`ecalc`](ports/ecalc/) | High-precision Euler's constant *e* calculator with FP11 `MODD` kernel and `libtmpmem` paged memory |

## Building on a host

Set paths via environment variables or a gitignored `local.mk`:

| Variable | Purpose |
|---|---|
| `KB11_CC` | Path to host `kb11cc` binary (default: `kb11cc` in `PATH`; `-B` is added automatically when a path is given) |
| `KB11_PASSES` | Optional override for the `-B` pass directory |
| `KB11_SRC` | Path to `kb11cc/src` (for `libtmpmem` on host builds, and fallback when `KB11_ROOT` lacks `libtmpmem.a`; auto-detected from `KB11_CC` when adjacent) |
| `KB11_ROOT` | Root directory of a 2.11BSD tree (headers and `libc.a`) for cross-compilation |
| `KB11_EXEC` | Path to `neokb11-exec` for running PDP-11 tests on the host |

```sh
make host      # build native host binaries into build/host/
make pdp11     # cross-compile PDP-11 binaries into build/pdp11/
make check     # run host and neokb11-exec tests
make dist      # package ports/ into a 2.11BSD-compatible build/ports.tar
```

## Building natively on 2.11BSD

Transfer `build/ports.tar` (or a single `ports/<name>/` directory) to 2.11BSD,
extract it, and run:

```sh
cd iperf1nh
make
make install
```

By default, `make install` installs binaries into `/usr/local/bin` and man
pages into `/usr/local/man/man1` (override with `PREFIX=...`).
