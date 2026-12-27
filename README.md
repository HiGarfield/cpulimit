# CPULIMIT

Cpulimit limits a process's CPU usage to a percentage you choose, by sending
`SIGSTOP` to pause it and `SIGCONT` to resume it as needed. With `-i` the
limit covers the process and all of its descendants.

Cpulimit works on Linux, macOS, and FreeBSD. It was originally developed by
[Angelo Marletta](https://github.com/opsengine/cpulimit); this fork is
maintained by [HiGarfield](https://github.com/HiGarfield/cpulimit) and adds bug
fixes and improvements. Prebuilt binaries are published on
[Releases](https://github.com/HiGarfield/cpulimit/releases/latest).

## Installation

Pick **one** of the four methods below.

### 1. Prebuilt binary

Download the binary for your platform from
[Releases](https://github.com/HiGarfield/cpulimit/releases/latest), then:

  ```sh
  sudo install -d /usr/local/bin
  sudo install -m 755 cpulimit-* /usr/local/bin/cpulimit
  ```

### 2. `make` / `gmake`

Requires a C compiler.

- **Linux/macOS with `make`:**

  ```sh
  make
  sudo make install
  ```

- **FreeBSD with `gmake`:**

  ```sh
  gmake
  sudo gmake install
  ```

### 3. `cmake` (version 3.5 or higher)

  ```sh
  rm -rf build
  mkdir -p build
  cd build
  cmake .. -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr/local
  cmake --build .
  sudo cmake --build . --target install
  ```

### 4. `gcc` / `clang` only (no `make` / `cmake`)

Compile all sources directly and install. `gcc` and `clang` are
interchangeable; only the trailing link flag differs per platform
(`-lrt` on Linux, `-lproc` on macOS, `-lkvm` on FreeBSD).

  ```sh
  # Linux
  gcc -O2 -D_TIME_BITS=64 -D_FILE_OFFSET_BITS=64 src/*.c -o cpulimit -lrt

  # macOS
  clang -O2 -D_TIME_BITS=64 -D_FILE_OFFSET_BITS=64 src/*.c -o cpulimit -lproc

  # FreeBSD
  gcc -O2 -D_TIME_BITS=64 -D_FILE_OFFSET_BITS=64 src/*.c -o cpulimit -lkvm

  # install (any platform)
  sudo install -d /usr/local/bin
  sudo install -m 755 cpulimit /usr/local/bin/cpulimit
  ```

## Usage

  ```sh
  cpulimit OPTION... TARGET
  ```

### Options

| Option                  | Description                                                   |
| ----------------------- | ------------------------------------------------------------- |
| -l LIMIT, --limit=LIMIT | CPU percentage limit, range (0, N_CPU*100]                    |
| -v, --verbose           | show control statistics, progress, and non-fatal diagnostics  |
| -z, --lazy              | exit if the target process is not running                     |
| -i, --include-children  | limit total CPU usage of target and descendants               |
| -h, --help              | display this help message and exit                            |

### Output

Without `-v`, cpulimit prints no statistics, progress, or non-fatal errors.
Non-fatal conditions are handled silently: a watched target that is absent,
uncontrollable, renamed, or not yet verifiable; a failed scan, lookup, or
start-time probe that the run retries or handles by skipping or falling back;
and a failed signal delivery that does not leave a process stopped. These
conditions produce no `stderr` output at all without `-v`, not even a single
message per consecutive streak.

Only fatal errors are printed without `-v`: errors that prevent the requested
run, end it with a non-zero status, or leave a suspended process needing
`kill -CONT`. Examples are bad command-line arguments and their usage message,
a lazy run whose target does not exist, a command that cannot start, a failed
initial process-group build, and a process left stopped at shutdown. Fatal
errors are always printed, with or without `-v`.

With `-v`, cpulimit also reports statistics, progress, and every non-fatal
condition as it occurs, including repeated occurrences.

**`-l LIMIT` is required.** It is a percentage of **one CPU core**: `-l 50`
is half a core, `-l 100` is one fully used core, and the maximum is
`number_of_cores * 100` — `-l 250` on a 4-core machine allows about two and a
half cores. Numeric option values are unsigned decimal text: leading signs
and leading or trailing whitespace are rejected.

### Choosing a target

Exactly one target must be given:

| Target              | Description                                      |
| ------------------- | ------------------------------------------------ |
| -p PID, --pid=PID   | PID of the target process (implies -z)           |
| -e FILE, --exe=FILE | executable name or path                          |
| COMMAND [ARG]...    | run the command and limit CPU usage (implies -z) |

With `-e`, cpulimit matches the name each process was started with, not the
path of the executable on disk:

- An argument starting with `/` is compared in full, so `-e /usr/bin/myapp`
  does not match a process started as `myapp`.
- Any other argument is compared by name only, so `-e myapp` matches
  `/usr/bin/myapp` and `./dir/myapp` alike.
- An argument with an empty name (`-e /`, `-e bin/`) is rejected with
  `invalid match name`.
- An argument whose comparison name is too long for cpulimit's command
  buffer is rejected with `comparison name is too long`. Process command
  names are stored truncated to that buffer, so such an argument could
  never match; for a relative name only its basename has to fit.
- A process whose `argv[0]` had to be truncated is never matched by `-e`,
  because neither its full path nor its real basename is available to
  cpulimit.

When several processes match, the topmost ancestor wins; if the matches are
unrelated, the smaller PID wins. A match cpulimit cannot signal loses to any
match it can control.

### Examples

  ```sh
  # Limit process 1234 to 50% of one core.
  cpulimit -l 50 -p 1234

  # Limit the selected process named "myapp" to 50% of one core.
  cpulimit -l 50 -e myapp

  # Run "myapp --option" limited to 50% of one core.
  cpulimit -l 50 -- myapp --option

  # Limit "myapp" and its children to 50% of one core.
  cpulimit -l 50 -i -e myapp

  # Run ffmpeg and its children, limited to 200% (two cores), with stats.
  cpulimit -l 200 -v -i -- ffmpeg -i in.mkv -c:v libx264 out.mp4
  ```

## Things to keep in mind

- **Children are only included with `-i`.**
- **A suspended process makes no progress**: `SIGSTOP` freezes it, holding its
  locks and serving no I/O until `SIGCONT` arrives, so interactive and networked
  services gain latency.
- **Very short-lived children can be missed** and then run unthrottled.
- **Cpulimit controls only processes owned by the current user.** To limit a
  process owned by another user, run cpulimit as root (for example with
  `sudo`).
- **As root, cpulimit raises its own priority.** Run with `sudo`, it switches
  itself to a real-time scheduling policy (and lowers its `nice` value), so it
  reacts to usage spikes without delay and enforces the limit more precisely.
- **PID 1 (init) is never limited.** Suspending it would freeze or crash the
  system, so there is no exception on any platform. `-p 1` is rejected during
  input validation. On Linux, an `-e` name that resolves only to init is also
  rejected at argument-check time with a dedicated message. On macOS and
  FreeBSD that name resolves to no target, and the diagnostic is printed only
  in lazy mode or with `-v`.
- **`-p` and command mode exit when the target stops.** Use `-z` (or `-p`,
  which implies it) when the run should end as soon as the target is gone.
  Without it, `-e` keeps waiting and re-attaches whenever the target
  reappears, so a program that starts later is still limited.
- **Do not kill cpulimit with `SIGKILL`.** For example, `killall -9 cpulimit`,
  `killall -KILL cpulimit`, `kill -9 <cpulimit's PID>`, or
  `kill -KILL <cpulimit's PID>` skip the cleanup that sends `SIGCONT`, so any
  process cpulimit has paused with `SIGSTOP` stays frozen and never resumes.
  Stop cpulimit with `SIGTERM`/`SIGINT` (for example `kill -TERM <cpulimit's
  PID>` or `Ctrl-C`) instead, so it can restore the target to a running state.

## Exit codes

| Exit Code | Description                                              |
| --------- | -------------------------------------------------------- |
| 0         | Success                                                  |
| 1         | Bad args, target not found (-z), internal error          |
| 126       | Command found but not executable (command mode only)     |
| 127       | Command not found (command mode only)                    |
| 128+N     | Command terminated by signal N (command mode only)       |
| any other | In command mode with successful limiting, whatever the command itself exited with |

The 126 and 127 rows follow the shell's own conventions and apply only when
cpulimit cannot start the command. The 128+N row is the shell-convention
status of a command that did start and was then terminated by signal N. Once
the command runs and limiting completes without error, cpulimit steps aside
and reports the command's own status instead:
`cpulimit -l 50 -- sh -c 'exit 7'` exits 7. If limiting stops early or cannot
be applied, cpulimit warns with the command's status but exits 1. When the
command exits before cpulimit can build its target group, cpulimit reports the
command's own status without a warning. With `-p` or `-e` there is no command
to report on, so the status is always cpulimit's own.

## Uninstall

Use the method matching the one you installed with.

### 1. Prebuilt binary

  ```sh
  sudo rm -f /usr/local/bin/cpulimit
  ```

### 2. `make` / `gmake`

- **Linux/macOS with `make`:**

  ```sh
  sudo make uninstall
  ```

- **FreeBSD with `gmake`:**

  ```sh
  sudo gmake uninstall
  ```

### 3. `cmake`

  ```sh
  sudo cmake --build build --target uninstall
  ```

### 4. `gcc` / `clang` only

  ```sh
  sudo rm -f /usr/local/bin/cpulimit
  ```

## For developers

### Run tests

Run the CMake unit suite from the repository root:

```sh
ctest --test-dir build --output-on-failure
```

The legacy Make path starts the same suite from the repository root, so run it
separately:

```sh
make test
```

`./tests/cpulimit_test` from the build directory is also valid, but it does not
cover the repository-root scenarios exercised by `make test`.

- **Test cpulimit with a single process:**

  ```sh
  ./src/cpulimit -l 50 -v -- ./tests/busy
  ```

- **Test cpulimit with child processes:**

  ```sh
  ./src/cpulimit -l 50 -i -v -- ./tests/multi_process_busy
  ```

### Source code

Source code is available at <https://github.com/HiGarfield/cpulimit>, where bug
reports and feature requests are welcome.
