# Rules for work in this repository

`2.11BSD-Ports` holds standalone utilities and clean-room ports for
[2.11BSD for NeoKB11](https://github.com/NeoChen1024/2.11BSD), compiled with
[kb11cc](https://github.com/NeoChen1024/kb11cc).

## Target environment

- **Compiler:** ports target `kb11cc` only (do not work around stock 2.11BSD
  `cc`, `/lib/cpp`, `/bin/as`, or `/bin/ld`).
- **Source model:** most ports are small, clean-room implementations whose
  sources live directly under `ports/<name>/`.
- **Host portability:** tools with a host-side peer (such as `iperf1nh`) must
  compile cleanly with both a modern host C compiler (`-Wall -Wextra -Werror`)
  and `kb11cc -O -lto`.
- **Address space:** every PDP-11 binary must fit within 64 KiB text and
  64 KiB data (including BSS and stack). Keep static buffers modest.

## Known `kb11cc` and 2.11BSD `libc` limits

- **Supported by `kb11cc`:** mixed declarations and statements, `for (int ...)`,
  `static inline`, variadic macros, struct return, `<stdint.h>`.
- **Not supported by `kb11cc` (avoid):** designated initializers, compound
  literals, `_Bool`, flexible array members, variable-length arrays.
- **No 64-bit integers:** `long long` and `int64_t` parse as 32-bit (`sizeof == 4`)
  in `kb11cc`. Use `double` (PDP-11 D-float has 56-bit exact integer precision)
  or explicit `(hi, lo)` `uint32_t` pairs for counters that can exceed 32 bits.
- **2.11BSD `libc` availability:**
  - Present: `snprintf`, `vsnprintf`, `strtol`, `strtoul`, `strerror`, `select`,
    `usleep`, `getopt`, `setvbuf`, `sigaction`, `writev`, `gettimeofday`,
    `inet_addr`, `gethostbyname`.
  - Absent: `<stddef.h>`, `<stdbool.h>`, `memmove`, `atexit`, `strtod`,
    `bsearch`, `vfprintf`, `inet_pton`, `inet_aton`, `getaddrinfo`, `poll`,
    `getopt_long`, `regcomp`, `nanosleep`, `clock_gettime`.
- **2.11BSD header and kernel quirks:**
  - `socklen_t` and `SHUT_RD`/`SHUT_WR`/`SHUT_RDWR` are absent from
    `<sys/socket.h>`; guard compatibility typedefs/macros with `#ifdef pdp11`.
  - `<sys/socket.h>` lacks function prototypes; provide `#ifdef pdp11` forward
    declarations only where needed.
  - `gettimeofday()` advances at the 60 Hz clock tick (~16.7 ms granularity);
    average over many iterations or >= 1 s when measuring short intervals.
  - `SO_SNDBUF` and `SO_RCVBUF` cap at `SB_MAX = 8192` bytes (larger values fail
    with `ENOBUFS`), and `sbreserve()` counts mbuf overhead inside that limit.
  - Prefer static buffers over `malloc`/`realloc` until all target tapes include
    the fixed allocator.

## Layout and build conventions

- Each port lives in `ports/<name>/` and is self-contained.
- **`ports/<name>/Makefile`** must use classic 2.11BSD `/bin/make` syntax only:
  no `ifeq`, `:=`, `+=`, `$(wildcard ...)`, `$(shell ...)`, `.PHONY`, or `%`
  pattern rules. Support `all`, `install` (`PREFIX=/usr/local`), and `clean`.
- **Top-level `Makefile`** runs on the host and orchestrates cross builds
  (`make pdp11`), host builds (`make host`), tests (`make check`), and V7 tar
  packaging (`make dist`) for transfer to 2.11BSD.
- Receive external tool paths through environment variables or gitignored
  `local.mk` (`KB11_CC`, `KB11_ROOT`, `KB11_EXEC`). Never hardcode local paths
  (and do not reuse the `KB11CC` variable name, which `kb11cc` reads for extra
  compiler flags).
- Do not add a shared `compat/` layer until at least two ports share the same
  helper.

## Verification

- Compile every host-capable port with `-Wall -Wextra -Werror`.
- Cross-compile every port with `kb11cc -O -lto` (using `KB11_ROOT`) and check
  text/data/bss sizes.
- Run `make check` (host tests and `neokb11-exec` tests). Report skipped tests
  as skipped, never as passed.
- Before a release, build and run the port natively inside 2.11BSD.

## Privacy and documentation

- Never commit real host names, user names, home directory paths, real/LAN IP
  or MAC addresses, or serial numbers.
- Write docs, comments, and commit messages (`type(scope): summary`) in clear,
  direct, idiomatic technical English in the project author's voice.
- Documents describe the current design and usage, not development history.
