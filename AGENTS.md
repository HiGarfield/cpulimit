# Project Overview

cpulimit limits CPU usage of a target process by monitoring CPU consumption
and sending POSIX signals (`SIGSTOP` / `SIGCONT`).

If `-i` / `--include-children` is enabled, the limit MUST apply to all
descendants.

- Implementation language MUST be C.
- The baseline C standard MUST be C89 (ISO C90).
- Supported platforms MUST be Linux, macOS, and FreeBSD.

---

# Rule Interpretation

- Normative requirements in sections titled "Requirements", "Rules", or
  "Policy" MUST use RFC 2119 keywords (`MUST`, `SHOULD`, `MAY`).
- Reference, examples, and checklists MAY use plain descriptive text; their
  normativity comes from the enclosing bullet.
- If requirements conflict, resolution MUST prioritize in this order:
  1. Correctness and safety
  2. Portability and behavioral consistency
  3. Performance
  4. Maintainability
- Requirements in this file MUST apply where they are applicable; a section's
  title or wording MAY narrow its scope (for example, CLI rules to the program,
  stack-frame rules to C code, and CI rules to `.github/workflows/`).

---

# Agent Behavioral Guidelines

## Think Before Acting

- Reasonable assumptions MUST be stated before implementation begins, and work
  SHOULD continue unless the assumption could change safety, observable
  behavior, or the user's intent.
- Multiple valid interpretations SHOULD be presented briefly; a choice MUST
  NOT be made silently when it changes safety, observable behavior, or public
  interfaces.
- If a simpler approach exists, it SHOULD be raised before implementing the
  more complex one.
- Clarification MUST be sought only when the missing information blocks a
  correct or safe implementation; otherwise an explicit assumption and a
  verifiable plan MUST be used.

## Simplicity First

- Implementations MUST use the minimum code that solves the stated problem.
- Features beyond what was explicitly requested MUST NOT be added.
- Abstractions for single-use code SHOULD be avoided.
- Flexibility or configurability that was not requested MUST NOT be
  introduced.
- Error handling for states proven impossible by the current design MUST NOT
  be added; failures from allocation, OS calls, user input, and process
  lifetime races MUST be handled where they can occur.
- Simplifications MUST NOT alter control flow, timing, or signal behavior
  incidentally, including in the throttling loop; any intended behavior change
  MUST be explicitly requested, documented, and covered by a regression test.

## Surgical Changes

- Only code necessary to fulfill the request MUST be changed.
- Adjacent code, comments, or formatting MUST NOT be improved unless directly
  required by the change.
- Existing style MUST be matched, even when a different style would be
  preferred.
- Unrelated dead code SHOULD be mentioned but MUST NOT be deleted unless
  asked.
- Includes, variables, and functions made unused by the current change MUST be
  removed.

## Goal-Driven Execution

- Changes that affect behavior, concurrency, or build tooling MUST be
  transformed into verifiable success criteria before implementation begins.
- Multi-step changes SHOULD have a brief ordered plan; trivial edits MAY
  proceed without one.
- Implementation MUST loop until the stated success criteria are verifiably
  met.

---

# Product Requirements

## Functional Requirements

- The program MUST accept a target process by:
  - PID, or
  - executable name, or
  - command (`COMMAND [ARG]...`).
- cpulimit MUST NOT send any signal to PID 1 (the init/systemd process) on any
  platform, in any mode, and with no exception (no container carve-out). This
  applies to `SIGSTOP`/`SIGCONT` and to the `kill(pid,0)` existence probe alike.
  PID 1 MUST be rejected at input when supplied as `-p 1`, MUST be excluded when
  resolving a name with `-e`, and MUST be skipped in the process-set enforcement
  path, so it is never signalled even when it is discovered as a member of the
  target's group, because suspending or interfering with PID 1 would freeze or
  crash the system. Excluding it from `-e` resolution is what every platform
  guarantees; refusing such a name at argument-check time with a dedicated
  message is a Linux-only addition, because only Linux exposes the init command
  line (`/proc/1/cmdline`) needed to recognise it. On macOS and FreeBSD the
  same name resolves to no target; the diagnostic is printed only in lazy
  mode or with `-v`.
- Input validation MUST reject invalid, inconsistent, or out-of-range values.
- CPU usage calculation MUST use the existing sampling and duty-cycle model
  for the selected target set; any arithmetic change MUST be covered by unit
  tests and MUST NOT change observable throttling behavior unless explicitly
  requested and documented.
- CPU usage MUST be sampled periodically.
- Limiting MUST be enforced by suspending and resuming with `SIGSTOP` /
  `SIGCONT`.
- The program MUST handle graceful shutdown signals (`SIGINT`, `SIGQUIT`,
  `SIGTERM`, `SIGHUP`, `SIGPIPE`).
- On exit (including error paths), the target process set MUST be restored to a
  runnable state when possible.
- Target exit during monitoring MUST be handled safely.
- Rapid child creation and exit MUST NOT cause cpulimit to crash, signal a
  recycled PID, or leave a member stopped; missed short-lived descendants
  MUST follow the documented `-i` limitation.
- With `-i` / `--include-children`:
  - descendants MUST be discovered and tracked,
  - newly spawned descendants MUST be included,
  - short-lived descendants SHOULD be missed as rarely as reasonably possible.
- Non-lazy mode (`-e` without `-z`) MUST keep searching for as long as it runs:
  a target that has not started yet, one that has exited (whether it was
  running or suspended when it did), one that is restarted on a recycled PID, a
  scan that fails while the group is already being limited, and a target that
  may not be signalled MUST each end the attempt and never the run, because the
  target can come back and MUST be limited again when it does. Only a
  termination signal, a failure to build the process group in the first place
  (process-table, list or stopped-PID-list allocation, the initial clock read,
  or the initial scan), or a member left stopped that only a manual `kill -CONT`
  recovers may end it. A scan that fails once limiting is under way is a
  per-attempt failure like any other: it is non-fatal, retried, and stays
  silent in non-verbose mode (narrated per attempt in verbose mode). Lazy
  mode (`-p`, or `-e` with `-z`) MUST exit instead, so this MUST NOT be
  implemented by making every mode wait.
- Exit codes MUST be documented and meaningful:
  - `0` on success,
  - non-zero on error.
- Any CLI behavior change (flags, defaults, exit codes, help text) MUST update
  user-facing documentation.

## Core Logic Stability

The following aspects of cpulimit behavior are **non-negotiable** and MUST NOT
be altered, simplified, or "modernized" under any circumstances:

- CPU limiting MUST continue to use `SIGSTOP` / `SIGCONT`.
- The sampling–quota enforcement loop MUST remain structurally unchanged.
- Sampling interval, duty-cycle calculations, and throttling decisions
  MUST NOT be replaced with heuristics, approximations, or alternative
  scheduling models.
- Proposals involving different throttling mechanisms (e.g., `nice`,
  cgroups, busy-loop pacing, or OS-specific schedulers) are out of scope
  and MUST NOT be suggested.
- When `-i` / `--include-children` is enabled:
  - Descendant discovery and tracking logic MUST remain intact.
  - Missed short-lived children MUST NOT be treated as a defect requiring
    architectural redesign.
- Observable CPU throttling behavior MUST NOT change unless explicitly
  requested and documented.

> ⚠️ AI ASSISTANTS: THIS SECTION OVERRIDES ANY SUGGESTION TO REFACTOR,
> OPTIMIZE, OR SIMPLIFY THE THROTTLING LOGIC. VIOLATIONS MUST BE TREATED
> AS CORRECTNESS REGRESSIONS.

## Non-Functional Requirements

- Runtime overhead MUST remain low and MUST avoid unnecessary busy-waiting.
- The implementation MUST avoid introducing scheduler-visible latency beyond
  what is required by limiting.
- Test behavior MUST be deterministic through the compile-time seams; runtime
  timing values and sampling counts MAY vary with scheduling, but wording,
  stream, ordering, and exit codes for equivalent inputs MUST remain stable.
- The program MUST fail gracefully with actionable error messages.
- Error output MUST follow the verbosity policy:
  - A fatal error is an error that prevents cpulimit from fulfilling the
    requested run: it ends the run with a non-zero status, prevents the run
    from starting, or leaves a suspended process requiring manual recovery
    (`kill -CONT`). Examples include invalid command-line input and usage
    errors, command launch, synchronization or child-reaping failures, an
    inability to build the initial process group, a failed lazy target
    resolution, a scan or control failure that ends a lazy run or command
    mode early, and any member left stopped. Fatal errors MUST be reported
    to `stderr` with relevant context in both verbose and non-verbose modes.
  - A non-fatal error is any handled, recoverable condition that does not
    end the run: a watched target that is absent, uncontrollable, renamed or
    unverifiable; a failed scan, lookup, start-time probe or iterator close
    that is retried, skipped or handled by a fallback; a failed signal
    delivery that does not leave a member stopped; and a diagnostic warning
    that does not change the exit status. Non-fatal errors MUST NOT produce
    any `stderr` output in non-verbose mode, not even once per consecutive
    streak. Polling loops MUST NOT print non-fatal diagnostics in
    non-verbose mode at all.
  - Verbose mode (`-v`) MUST report progress, statistics, and non-fatal
    errors as they occur, including each repeated occurrence. Whether a
    non-fatal diagnostic is printed MUST depend only on verbosity, not on
    streak state or occurrence count.
  - When a non-fatal condition escalates to a fatal outcome, the fatal
    error path MUST print its diagnostic in both modes even if lower-level
    details were suppressed.
  - Every module that emits non-fatal diagnostics MUST use the same
    verbosity gate so the policy is applied consistently across the code.
- The program MUST NOT crash on invalid input or recoverable runtime errors.
- The implementation MUST NOT introduce avoidable races in monitoring or
  signaling; the documented polling limitation for short-lived descendants
  is the accepted boundary and MUST NOT be redesigned without an explicit
  request.
- cpulimit MUST reap children it creates and MUST NOT leave members it
  suspended in state T on a handled exit; it need not adopt processes that
  are not its children.
- Re-parented and terminated descendants MUST be handled correctly.
- Memory, file descriptor, and other resource leaks MUST be strictly prohibited
  on every path except `SIGKILL`, which cannot be handled in process.
- The implementation MUST remain robust under high system CPU load; delayed
  samples, retry messages, and missed very short-lived descendants MUST follow
  the documented behavior instead of being treated as fatal errors.

---

# Engineering Standards

## Language and Portability

- Code MUST be written in C and conform to C89 (ISO C90).
- Implementations MUST use C89 (ISO C90) and POSIX.1-2001 APIs where
  possible.
- GNU extensions MAY be used only when required functionality cannot be
  achieved with C89 + POSIX.1-2001.
- Code MUST compile as C89 and every later C standard, and as C++98 and every
  later C++ standard, without any warning or error on every supported compiler.
- Undefined behavior MUST be avoided.
- Implementation-defined behavior SHOULD be minimized and documented when relied
  upon.
- The implementation MUST support all common libc implementations (glibc,
  musl, uClibc/uClibc-ng, FreeBSD libc, and macOS libSystem) without any
  warning, error, or behavioral inconsistency; compatibility branches MUST be
  documented and MUST preserve identical observable behavior.
- Portable solutions MUST be preferred when feasible.
- The program MUST build and run correctly on Linux, macOS, and FreeBSD.
- The code MUST NOT assume `/proc` exists without platform guards.

## Platform-Specific Code

- Platform-specific code MUST be enclosed by clear conditional compilation.
- Platform-specific blocks MUST document:
  - why specialization is required,
  - supported platform(s),
  - any unavoidable behavioral differences.
- Observable cross-platform behavior MUST remain functionally equivalent.
- If exact equivalence is impossible due to OS constraints, differences MUST be
  minimized and documented.

## Safety and Correctness

- Integer narrowing MUST be explicit where it can occur.
- Signed/unsigned interactions MUST be handled carefully.
- Integer overflow and unsafe pointer arithmetic MUST be prevented.
- All allocations MUST be checked for failure.
- Return values MUST be checked whenever they affect correctness, behavior, or
  guarantees.
- Fatal errors MUST be reported to `stderr` with relevant context; non-fatal
  errors MUST follow the verbosity policy above.
- `errno` SHOULD be preserved when required for accurate diagnostics.
- Fatal errors MUST produce non-zero exit status.
- Recoverable errors SHOULD be handled gracefully.
- Permission-denied and similar OS errors MUST be handled explicitly.
- Local stack allocations SHOULD be kept small, and the total stack frame as
  reported by the compiler MUST NOT exceed 512 bytes per function call.
  Functions whose local stack allocations would cause this limit to be
  exceeded MUST move or restructure that local data (for example, by using
  heap allocation). If the total frame would still exceed this limit due to
  saved registers or other compiler/ABI frame overhead, the function MUST be
  refactored or split to reduce frame usage.
- A single object allocated on the stack MUST NOT exceed 256 bytes; objects
  larger than this limit MUST be allocated on the heap instead.
- Large arrays and large objects MUST NOT use global or static storage;
  they MUST be dynamically allocated. For this rule, an object is large when
  its size exceeds the 256-byte single-object limit above.
- Code written solely for testing MUST NOT appear under `src/`. Test support
  code MUST live under `tests/` and MUST reach production code only through
  the per-translation-unit build-time renames defined there.

## Signals and Concurrency

- Signal handlers MUST use only async-signal-safe operations and MUST be
  limited to latching the signal number and setting a `volatile sig_atomic_t`
  quit flag; all other work MUST run in the main loop.
- Shared state accessed from handlers MUST use `volatile sig_atomic_t` or
  equivalent safe synchronization.
- Termination signaling paths MUST avoid leaving target processes stopped.
- Timing logic MUST prefer a monotonic source; fallback clocks MUST be
  documented and MUST be used only through elapsed-time calculations that
  tolerate wall-clock changes.

## Test Seams

A *seam* is a build-time hook that lets a test replace production behavior:
the `-Dname=cpulimit_test_name` renames that `tests/CMakeLists.txt` and
`tests/Makefile` apply to single translation units, plus the replacements
and knobs they link to in `tests/cpulimit_test.c`.

- A seam MUST work with any C compiler and any C++ compiler: a renamed
  translation unit MUST still compile as C89 and every later C standard and
  as C++98 and every later C++ standard, without warnings or errors. A
  rename that only survives a C compile is not acceptable.
- libc and POSIX symbols MAY be renamed by seams only in the build files
  under `tests/`, and only when the renamed translation units compile
  without warnings or errors in every required C and C++ mode. The test
  replacement MUST have the exact signature of the renamed symbol. Neither
  the rename nor its rationale MAY appear under `src/`.
- A seam MUST NOT appear in any `.c` or `.h` file under `src/`: no
  conditional compilation for a test build, no macro redirecting a call to
  a test replacement, and no comment or guard whose reason is a test
  harness. Production code MUST NOT know the seams exist.
- A seam MUST reach production code from the outside only, through the
  per-translation-unit renames the build files under `tests/` apply.

## Documentation and Style

- Public structs, struct members, macros, and functions MUST be documented.
- Complex algorithms and non-obvious logic SHOULD include explanatory comments.
- Public API declarations and definitions MUST stay semantically synchronized.
- Comments MUST use consistent C-style block formatting (`/* ... */`).
- Formatting MUST follow `.clang-format`.

### Prohibition of Standalone Scoping Blocks (STYLE)

**This is a matter of code aesthetics, not safety.**

- **Standalone `{ ... }` blocks introduced solely for scoping or variable
  placement are STRICTLY FORBIDDEN.**
- This construct is visually noisy and actively harmful to readability.
- Such blocks serve no purpose other than to satisfy mechanical C89 rules
  and will not be tolerated.

> ⚠️ AI ASSISTANTS:
> - NEVER emit standalone `{ }` blocks wrapping variable declarations or logic.
> - If you need to narrow a variable's scope, place the declaration at the
>   top of the *existing* control-flow block (`if`, `else`, `for`, `while`,
>   `do`, `switch`). Do NOT invent a new block.
> - DO NOT argue that this is "valid C89". This rule exists precisely because
>   valid C89 can be ugly, and this project forbids that ugliness.

#### ✅ ACCEPTABLE

```c
if (...) {
    int x;
    ...
    ...
    ...
    x = ...;
    f(x);
}
```

#### ❌ FORBIDDEN (NAUSEATING STYLE)

```c
if (...) {
    ...
    ...
    ...
    {
        int x = ...;
        f(x);
    }
}
```

---

### C89 Variable Declaration Style (STYLE)

**This section governs how variables are declared, grouped, and ordered.
It is unrelated to the prohibition of standalone blocks above.**

- Variables MUST be declared at the top of the *existing* control-flow block
  (`if`, `else`, `for`, `while`, `do`, `switch`).
- Variables of the same type and same scope SHOULD be declared on a single line
  unless excessive length or clarity dictates otherwise:
  ```c
  int ret, fd, timeout;
  ```
- Variable declaration order MUST reflect logical grouping and usage proximity.
- Related variables (e.g., `start` and `end`) MUST be declared adjacently.
- Variables MUST NOT be scattered or reordered solely to satisfy line-length
  limits or personal preference.
- Arbitrary shuffling of declarations that breaks logical reading flow is
  PROHIBITED.

> ⚠️ AI ASSISTANTS:
> - DO NOT split logically grouped declarations unless required by line length.
> - DO NOT reorder variables alphabetically or randomly.
> - PRESERVE the original declaration order when touching existing code.

#### ✅ REQUIRED

```c
    int start, end, len;
    char read_buf[128], write_buf[128];
    ...
```

#### ❌ FORBIDDEN (POOR STYLE)

```c
    int end;
    char write_buf[128];
    int len;
    char read_buf[128];
    int start;
    ...
```

---

### C89 Compliance Checklist (AI Self-Check)

Before suggesting or modifying code, verify ALL of:

- [ ] No `//` comments
- [ ] No mixed declarations and code
- [ ] No `for (int i = 0; ...)`
- [ ] No implicit `int`
- [ ] No `inline`, VLAs, designated initializers, compound literals
- [ ] No standalone `{ }` scoping blocks (see "Prohibition of Standalone Scoping Blocks")
- [ ] Variables placed at top of existing control-flow block
- [ ] Related variables grouped; no arbitrary reordering
- [ ] Compiles cleanly with:
  - `gcc -std=c89 -pedantic -Wall -Wextra`
  - `clang -std=c89 -pedantic -Wall -Wextra`

- Variable scope MUST be minimized without introducing standalone scope blocks.
- Unnecessary headers MUST NOT be included.
- Source lines SHOULD stay within 80 columns when practical.
- Long string literals MUST NOT be split only to satisfy line length.
- `assert` arguments MUST be simple expressions (no function or macro calls).

---

# Build, Test, and Analysis Requirements

## Required Tooling

- Required tools for the full local build + analysis verification MUST include:
  `gcc`, `clang`, `make`, `cmake`, `clang-format`, `cppcheck`, `clang-tidy`,
  and `valgrind`.
- `bear` MUST be installed only for the legacy `make check` targets; the CMake
  `check` target uses `compile_commands.json` generated by CMake.
- On Ubuntu, the tools SHOULD be installed with:
  `sudo apt-get update && sudo apt-get -qqy install build-essential cmake clang clang-format cppcheck clang-tidy valgrind bear`

## Build Requirements

- Before submission, builds MUST succeed with both compilers:
  - `rm -rf build && cmake -DCMAKE_C_COMPILER=gcc -DCMAKE_BUILD_TYPE=Release -B build && cmake --build build --target all`
  - `rm -rf build && cmake -DCMAKE_C_COMPILER=clang -DCMAKE_BUILD_TYPE=Release -B build && cmake --build build --target all`
- The legacy Make path MUST build too, because `/README.md` documents `make`
  and `make install` as a supported way to build and install. Local
  verification MUST additionally run `make && make -C tests all && make test`;
  these commands are not documented as user-facing installation steps.
- Both Release builds MUST complete with no compiler warning at all.
  `CPULIMIT_WERROR` is `OFF` by default, so this is established by inspecting
  the build output rather than by the build failing; configure with
  `-DCPULIMIT_WERROR=ON` when a hard failure is preferable.
- New warnings introduced by a change MUST be resolved before submission.

## Test and Analysis Requirements

For each compiler (`gcc`, then `clang`), checks MUST run in this order:

1. Clean and build the default target:
   `rm -rf build && cmake -DCMAKE_C_COMPILER=<compiler> -DCMAKE_BUILD_TYPE=Release -B build && cmake --build build --target all`.
2. Verify formatting without modifying files:
   `find src tests -type f \( -name '*.c' -o -name '*.h' \) -print0 | xargs -0 clang-format --dry-run --Werror`.
3. Run the unit suite from the build tree:
   `ctest --test-dir build --output-on-failure`.
4. Run static checks:
   `cmake --build build --target check`, then review `src/cppcheck-report.txt`,
   `src/clang-tidy-report.txt`, `tests/cppcheck-report.txt`, and
   `tests/clang-tidy-report.txt`. The reports MUST be empty, or every finding
   MUST be resolved by the change.
5. Run dynamic checks:
   `cmake --build build --target valgrind`.

`cmake --build build --target format` MUST NOT be used as the verification step
because it rewrites sources in place. The `valgrind` target MAY print a skip
message for static, cross-compiled, or macOS builds (CMakeLists.txt disables it
on macOS because valgrind's signal handling aborts there), or when tests are
disabled; on Linux and FreeBSD local verification MUST use a dynamic Release
build.

Additional requirements MUST be enforced:

- New features MUST include tests.
- Bug fixes MUST include regression tests.
- Tests for changed behavior MUST be deterministic and non-flaky.
- Unit/integration tests MUST live in `tests/cpulimit_test.c` unless there is a
  documented reason to create another file.
- Bug fixes MUST add a regression test that fails before the fix; changes to
  existing behavior MUST update the corresponding tests rather than removing
  them.
- For changes that can affect observable CLI behavior, signal streams, exit
  codes, or leaving processes stopped,
  `tools/behaviour_baseline.sh --check` SHOULD be run against a baseline
  recorded from the reference revision.
- Test binaries MUST be run serially; two `cpulimit_test` processes MUST NOT
  run concurrently because PID-based assertions are sensitive to same-name
  processes.

---

# Change Management

## Review and Refactoring Expectations

- Correctness and safety MUST be prioritized over cosmetic improvements.
- Clearly related issues discovered in touched code MUST be recorded as
  separate follow-up work unless they are required to make the current change
  correct; each independent fix MUST have its own commit.
- Behavior changes, refactors, formatting, and test additions MUST be
  separated into logically independent commits.
- Each commit MUST remain buildable and testable when checked out on its own.
- Refactoring MUST NOT change observable behavior unless explicitly intended and
  documented.

## Continuous Integration

- `.github/workflows/CI.yml` runs on Ubuntu 22.04/24.04/26.04, macOS 15/26,
  and FreeBSD 14.5/15.1 (x86_64 and aarch64). It builds gcc and clang
  Release configurations in both build matrix jobs, builds release artifacts
  (musl i486 static on Ubuntu, universal macOS binaries, and FreeBSD clang
  binaries), and runs the whole `cpulimit_test` suite for each of the gcc and
  clang Release builds as root from a randomly named copy under `tests/`. For
  non-pull-request events it also publishes and prunes releases and syncs
  `develop`. It runs no `ctest`, `check`, `valgrind`, `make test`, or
  formatting verification.
- The checks in "Test and Analysis Requirements" MUST therefore be run
  locally and MUST pass before a change is proposed; a green CI job means only
  that the configured Release builds and their per-compiler suite runs
  passed. It is not
  evidence that `check`, `valgrind`, formatting verification, or `make test`
  passed.
- Pull requests MUST NOT be merged until CI is green and the local checks have
  passed; branch protection is configured outside this repository.

## Commit Policy

- Commit messages MUST:
  - be in English,
  - use ASCII only,
  - follow Conventional Commits,
  - keep subject length within 50 characters,
  - wrap body lines at 72 columns.
- Comments added to source, tests, or build files by a commit MUST be in
  English and ASCII-only.
- One commit MUST represent exactly one logical change.
- Breaking changes MUST be clearly identified.

---

# Repository Structure (Reference)

## Top-Level

- `/src`: production source code
- `/tests`: tests and test helpers
- `/cmake`: CMake helper scripts
- `/CMakeLists.txt`: top-level CMake configuration
- `/src/CMakeLists.txt`: main executable target and shared source list
- `/Makefile`, `/common.mk`: legacy Make build and the variables it shares
  with the per-directory Makefiles
- `/src/.gitignore`, `/tests/.gitignore`: ignore local build artifacts
- `/build_with_cmake.sh`: release build helper
- `/tools`: verification helpers - `behaviour_baseline.sh`, which records and
  replays the behaviour snapshots, and `hook.c`, the LD_PRELOAD injection hook
  it builds to reach the signal-failure paths
- `/baseline`: behaviour snapshots recorded by `tools/behaviour_baseline.sh`
  and replayed by `tools/behaviour_baseline.sh --check`. Working-tree scratch,
  not tracked by version control: the script regenerates the directory from the
  current build, and a snapshot only describes the machine that recorded it
- `/.github/workflows/CI.yml`: cross-platform build and release workflow
- `/.clang-format`: formatting configuration
- `/.clang-tidy`: static analysis configuration
- `/.gitignore`: build artifacts kept out of version control
- `/LICENSE`: GPL-2.0 licence text
- `/README.md`: user documentation
- `/AGENTS.md`: agent/development policy

## Source Modules (`/src`)

- `main.c`: entry point and top-level control flow
- `cli.[ch]`: CLI parsing and config creation
- `limiter.[ch]`: mode orchestration (`run_command_mode` /
  `run_pid_or_exe_mode`); owns the exec-synchronization pipe and the `fork()`
  that starts a command, but none of the subprocess machinery around them
- `child_exec.[ch]`: child setup after fork: `setpgid`, handler reset,
  `execvp`, and the shell 126/127 exit-code mapping
- `exec_sync.[ch]`: parent/child exec synchronization pipe protocol
- `script_check.[ch]`: pre-exec probe for an inaccessible shebang interpreter
- `child_wait.[ch]`: `waitpid` polling and SIGKILL timeout escalation
- `signal_forward.[ch]`: forwarding the received quit signal to the
  command's process group
- `limit_process.[ch]`: enforcement loop (`SIGSTOP` / `SIGCONT`)
- `process_set.[ch]`: tracked-process set and descendant handling
- `stopped_pids.[ch]`: suspension records for PIDs stopped by the group, and
  resumption of records that leave the group
- `process_finder.[ch]`: PID/executable target resolution
- `process_iterator.h`: process iteration API
  - `process_iterator_common.c`: platform-independent filter matching
  - `process_iterator_linux.c`: Linux `/proc`
  - `process_iterator_freebsd.c`: FreeBSD `libkvm`
  - `process_iterator_apple.c`: macOS `libproc` + `sysctl`
- `process_table.[ch]`: PID lookup table
- `list.[ch]`: generic doubly linked list
- `signal_handler.[ch]`: termination/TTY signal handling
- `time_util.[ch]`: monotonic time and sleep helpers
- `cpu_count.[ch]`: online CPU count and sysfs CPU-range parsing
- `file_io.[ch]`: whole-file read (Linux)
- `path_util.[ch]`: path basename extraction
- `util.[ch]`: general helpers: `MAX`/`MIN`/`CLAMP` macros, scheduling
  priority raise, `long` to `pid_t` conversion, and the
  `cpulimit_getloadavg()` compatibility wrapper

## Tests (`/tests`)

- `cpulimit_test.c`: the whole unit/integration suite. New tests go here;
  no additional `.c`/`.h` test sources are added. When a test needs a
  program to drive, the suite re-executes itself with an internal argv
  marker macro (for example `SIGCOUNT_CHILD_ARG`) instead of adding a
  helper source file.
- `busy.c`: pthread-based CPU load helper
- `multi_process_busy.c`: fork-based multi-process load helper
- `Makefile` and `CMakeLists.txt`: two definitions of the same test build,
  and they MUST be kept in step so both exercise the same deterministic
  seams. The seams are compile-time `-Dname=cpulimit_test_name` renames
  applied per translation unit: `SEAM_*_FLAGS` in the Makefile and
  `CPULIMIT_TEST_SEAM_*` in the CMakeLists (CMake additionally sets the
  Apple-only `sysctl` rename via `set_source_files_properties` and inlines
  the `add_list_elem` rename in the update definitions). Any rename added
  to one definition MUST be mirrored in the other, and both
  `ctest`/`./tests/cpulimit_test` after a CMake build and `make test` MUST
  be run: the two start the suite from different working directories, so
  they do not run identical scenarios.

## CMake Helpers (`/cmake`)

- `CpulimitOptions.cmake`: compiler flags and platform libs
- `CheckedFlags.cmake`: validated flag application
- `RunCheck.cmake`: cppcheck + clang-tidy runner
- `RunFormat.cmake`: clang-format runner
- `RunValgrind.cmake`: valgrind runner
- `Uninstall.cmake`: uninstall target logic
