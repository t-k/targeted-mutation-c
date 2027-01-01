# Changelog

## 0.29.0 (2027-01-01)

### Added

- **`--clone-preflight` (`clone_preflight` in `tmt.toml`)**: Validate the isolated build copy (external dependencies such as `--clone-include` targets) before running long baseline test suites, and report the source-replay compiler wrapper name (`tmt-source-cc`) and object-cache guidance before copy verification begins.
- **Repeatable `--test-files`**: Multiple `--test-files` flags are now accumulated and deduplicated (like `--include`/`--exclude`) instead of silently overwriting with the last value, with a startup summary line showing the selected test file count and names. TOML `test_files` also enforces the same length bounds as CLI.
- **`--skip-killed-from <REPORT.json>` reuse**: Loads eligible directly-observed `killed` findings (`replayed`, `replayed-crash`, `source-replay`) from validated `evaluation: "complete"` JSON reports before baseline build, matching compile-time / snapshot SHA-256 and mutation identity via O(N log N) sorted ID lookup. Excludes inherited equivalent-mutant kills (`observed`), interrupted/truncated reports, `--audit` targets, equivalent-mutant checkpoint propagation, and `--require-reached` evidence.
- **`Makefile` `check-proved-c-list` target**: Runs the proved-C list check without temporary Git-commit fixture tests while preserving the full `check-proved-c` gate.

### Changed

- **Baseline & copy failure diagnostics**: Preserve up to 400 bytes of output tail per stream (with failure reason placed before the log path in `detail`) and save full bounded failure logs (up to 32 MiB per stream, with 64 MiB runtime stdout cap on unlinked temp files so surviving background fixtures do not receive `SIGPIPE`). Falls back cleanly to `stderr_tail` if log creation fails, and propagates copy-check timeouts via an explicit boolean rather than substring matching.
- **`--since` target selection & zero-site diagnostics**: Include `.inc` and header extensions in `--since` Git diff selection (skipping auto-selected non-C extra-extension files with diagnostics when `--fail-on-parse-error` is off and no sites were parsed), diagnose unmatched selections individually after generated sources are available, and preserve `--candidate` exit code `3` on empty Git selections.
- **Startup & replay advice**: High-load startup warnings now show effective values of both `--build-timeout` and `--baseline-timeout`; header-mutation recompilation advice identifies the triggering header and translation unit and notes when dependent `.c` recompilation is expected.

### Fixed

- **Process-group timeout termination**: Verified process-group establishment (`setpgid`) and strengthened `SIGTERM` → `SIGKILL` group escalation with non-blocking `waitpid` reaping for `--test-file-cmd` and infinite-loop mutants.
- **CMake ABI probe warnings**: Excluded CMake configure-time compiler ABI probe files (`CMakeCCompilerABI.c`, `CMakeTmp/`, etc.) from `incomplete include graph` warnings while keeping warnings for normal translation units.
- **CI stability**: Eliminated the `section_d25` baseline trap startup race (`BaselineTrap.tla`) and standardized explicit `--timeout 30` in `test_cli-config-include`.

### Verification

- Added PAL-proved policy kernels (64 total, with negative mutation tests for `tmt_cmake_probe` and `tmt_reuse_kill`), TLA+ models (`BaselineTrap`, `TimeoutGroup`, 58 total incl. 27 negative), and PICT suites (`baseline_failure`, `selection_reuse`, 65 tables total).

## 0.28.0 (2026-12-29)

### Changed

- **Soundness of SIGKILL / OOM & candidate selection**: Child `SIGKILL`, exit `137`, and runner-reported `Killed` / `Cannot allocate memory` failures are now classified as retryable `error` rather than `killed` (while preserving timeout priority). When `--candidate` filters out unmatched, unreached, non-viable, or ignored candidates, the run is marked incomplete (exit `3`, score omitted) instead of reporting 100% / exit `0`.
- **Checkpoint fingerprinting & concurrency safety**:
  - Upgraded checkpoint fingerprint generation to hash `--clone-include` file modes (`07777`), empty directories, and symlink targets accurately, re-resolve output paths after build, and disable checkpoint reuse/append when scanning is incomplete (including when `--work-dir` is the project root or an ancestor, or when external directory symlinks escape scanned roots).
  - Excluded CMake/CTest build management artifacts (`CMakeFiles/`, `Testing/`, `CTestTestfile.cmake`, etc.) from input fingerprints while preserving `CMakeLists.txt` change detection so CMake projects resume reliably.
  - Added per-checkpoint file locking and pre-audit invalidation (`UNEVALUATED` + `fsync`) so concurrent runs or interrupted audits cannot resurrect stale verdicts; indexed checkpoint lookups for faster resume (10k files: 10.46s → 1.68s).
- **Output path protection**: Output options (`--out`, `--json-out`, etc.) now reject collisions with analyzed source files and loaded config files (`tmt.toml`), including through symlinks and hardlinks.

### Verification

- Added PAL-proved policy kernels (62 total), TLA+ models (`CheckpointAudit`, `CheckpointKillTrust`, `CheckpointMode`, 29 positive + 22 negative), and PICT combinatorial suites (`checkpoint_inputs`, `output_inputs`, 63 tables total).

## 0.27.0 (2026-12-29)

### Added

- `fail_on_gaps = true|false` in `tmt.toml` (top-level and `[c]` sections) for parity with `--fail-on-gaps` / `--no-fail-on-gaps` and the other TMT tools. Invalid or quoted values are rejected with exit `1`; explicit CLI flags override `tmt.toml`, and `baseline --out <FILE>` still defaults to `fail_on_gaps = false` unless `--fail-on-gaps` is passed on the CLI.
- `--sanitizer-baseline-log <FILE>` (`sanitizer_baseline_log` in `tmt.toml`): when the unmutated sanitizer precheck fails (build failure, test failure, timeout, or child signal), atomically saves the failing phase metadata (`phase`, `command`, `exit_code`, `term_sig`, `timed_out`, `detail`, and spawn failure info) plus up to 16 MiB each of `stdout` and `stderr` (with truncation markers) to `<FILE>` (`0600`, relative to the working directory). Reports (`json` / `jsonl` `sanitizer_baseline_log`, `text`, `markdown`, `html`) and `stderr` reference the path only after a successful write; successful prechecks and external interruptions leave the file untouched; non-regular targets (symlinks, FIFOs, directories) and output path collisions with other output options are rejected; and a regular log file inside `--dir` is excluded from checkpoint content fingerprints.

## 0.26.0 (2026-12-28)

### Added

- `--clone-include <PATH>` (`clone_include` in `tmt.toml`): explicitly bundle directories or regular files outside the project root (relative to `--dir`, starting with `../`, repeatable up to 16 distinct normalized paths of up to 255 bytes each) into source replay, sanitizer replay, and `--proof-cmd` build copies while preserving their relative layout (including deeper ancestor paths such as `../../shared`). Paths are validated before the baseline build and tests run; symlinks at the target or along the relative path, paths overlapping the project or lying inside the work directory, and non-existent paths are rejected with exit `1`. Included directories apply default exclusions (`.git`, `.tmt-c-work`, `.worktree`, `.claude/worktrees`, and `workdir`), single-file includes preserve permissions and timestamps, and included paths are recorded in checkpoint fingerprints.
- Before running the unmutated build copy check for source replay or sanitizer replay, `stderr` now prints the sanitized `test_cmd` (or `sanitizer_test_cmd`) and the copy scope (project, `clone_include`, and `clone_exclude` paths) unless `--quiet` is set.

## 0.25.0 (2026-12-24)

### Added

- `guard-outcome`: `if (bad) return ...;` (also `break`, `continue` and `goto`) tests its condition and goes on.
- `--list-rules` shows the profile that makes each rule's mutants, and the options for comparisons only.
- `--allow-signal-code` runs the mutants of files that send signals (see Security).
- `--fail-on-gaps` (the default) and `--no-fail-on-gaps`, which exits `0` when a complete run leaves gaps. Errors (`1`), incomplete runs (`3`) and `--min-score` (`2`) are unchanged.
- `make verify-cbmc`, and `scripts/check-proved-c.py` in `make test` and `scripts/check-toolchain-lock.sh`, which refuses a new C function with neither a proof nor an entry in `verification/unproved-c.tsv`.

### Changed

- The default profile, `targeted`, mutates more than comparisons: `&&` and `||`, `!`, conditions that are plain values, guards that leave, and `+ - * / %` where no operand is a pointer (`logic` takes them as well). Where safe, they switch at run time in one instrumented build and skip mutants that no test reaches. Floating-point arithmetic, constant contexts, C++ operator conversions and expressions with lifetime constraints use source rebuilds. `arithmetic-op`, `unary-op` (`!`) and `condition-negate` are switched under `--full` as well, which built each of them before. A run makes more mutants and may find gaps that were not reported: for the mutants of before, pass `--rule comparison-boundary --rule comparison-negation --rule integer-threshold --rule comparison-margin`. The ids of existing mutants do not change; a `--baseline` file written before lacks the new ones.
- The operator of integer `x + 0`, `x - 0` and `x * 0`, and of `x * 1` and `x / 1`, is no longer exchanged by `arithmetic-op`, also under `--full`: the mutants are equivalent, or always divide by zero. In C++ this holds for built-in operators only: where an operand is a class, an enumeration or of a template's type, `x + 0` still becomes `x - 0`. `--full` still drops the right operand of `x + 0`, whose type can differ from that of `x`.
- A survivor of `arithmetic-op`, `unary-op`, `condition-negate` or `guard-outcome` that was reached and never changed a value is an `input-gap`.
- `tmt.toml` sections are no longer skipped as if they were not there. Keys at the top level and in `[c]` apply; `[rust]`, `[go]`, `[kotlin]`, `[swift]`, `[python]`, `[ts]` and `[fstar]` are skipped with their subsections; any other section stops the run with exit `1`. A file with a section of its own, whose keys tmtc used to read, must move them to the top level or to `[c]`. A header TOML does not allow (`[rust.]`, `[go..build]`) is an error too; a quoted name (`["c"]`) is the section of that name.
- Two options that name one output file, or an output and the file `--baseline` reads, stop the run with exit `1` before anything is built or written. Before, the later report replaced the earlier one. `--baseline f --write-baseline f` still works. The files are compared again before they are written, as a build can link one to another.
- An output or baseline path that is missing, empty, longer than 511 bytes, or starts with `-` (`--out --format=json`, `--out -j2`) is an error. It was cut short, or the next option was taken for it. Write `./-name` for a file whose name starts with `-`.
- `--list` with `baseline` or `explain` is an error.

### Security

- `analyze` no longer runs the mutants of a file that sends signals (`kill`, `killpg`, `raise`, `pthread_kill`, `tkill`, `tgkill`, `sigqueue` and the like, by call, by address, in a macro or by system call number). It reports them as `ignored` with the reason, and exits `1` when no other mutant is left to judge. Before, it only warned, and one such mutant ended every process of a logged-in user. The text is checked again as it is compiled, and before, during and after a rebuild. A missing or damaged record of the compile, and an old text Git cannot deliver, count as code that sends signals; a file the change added has no old text. A run that judged no mutant for that reason, or because of `--report-only`, does not write a baseline, also with `--replace-baseline`; nor does one in which `tmt:ignore` covers some mutants and no test reaches the others. A record of the compile that is no regular file (a FIFO, a symbolic link) counts as missing.
- `--candidates-from` with `--allow-signal-code` also takes the mutants a report ignored for that reason; without it, stderr tells how many there are.

### Fixed

- `comparison-margin` mutants are rebuilt with GCC in C++ too, which has no `__auto_type` there: all of them were `non-viable`.
- `if (init; condition)` (C++17) mutates its condition. The initializer was taken for it.
- In C++, the probe of `a && b` and `a || b` wrote `!!(a)`, which calls a class's `operator!` where the source calls its `operator bool`.
- The `baseline` subcommand ran a plain `analyze` and wrote its report to `--out`. `baseline --out <FILE>` now writes a baseline, exits `0` with gaps, and without `--out` is an error.

## 0.24.0 (2026-12-23)

### Added

- Parallel test runner (`tests/run_tests_parallel.py`, `TEST_JOBS=<N>`) and `make verify-pict` (`scripts/verify-pict.sh`) wired into `make verify-all`.
- Scan diagnostics and stderr warnings when libclang encounters unexposed OpenMP regions (`openmp_regions_not_scanned`).
- `SECURITY.md` documenting threat model and vulnerability reporting for untrusted repositories.

### Changed

- All-`non-viable` runs (mutants exist, none killed/survived/unreached, all `non-viable`) now exit with status `3` (inconclusive) instead of `0`, and print the first build error by default.
- Isolated source replays (both default mode and `--source-only`) now route builds through `tmt-source-cc`, place copies one directory deeper (`iso-XXXXXX/<proj>`), and refuse builds writing outputs outside the copy and dedicated `TMPDIR` (exit `3`) to prevent polluting the user's build directory.
- Unmutated build and test verification in a copy now runs whenever any mutant uses source replay (not only when `--clone-exclude` is set), and a final unmutated control test runs after replays to detect leftover-file pollution (marking affected kills `unstable`, exit `3`).
- Kills of a parallel run (`-j N`), by probes and by source rebuilds alike, are now judged again one at a time: all of them when there are at most 8 or when the tests write to the project (probe kills), otherwise a sample of at least 8, expanded to all remaining kills as soon as one does not repeat. stderr says how many kills only the parallel run judged; `--jobs 1` judges every mutant alone.
- `--checkpoint` now saves a `killed` verdict only after the serial re-check and the final unmutated control confirmed it. A run interrupted before that judges those mutants again when it resumes, instead of keeping kills that interference or a leftover file may have caused.
- `--candidates-from` runs in which a selected ID matches no mutant (so it was not judged) are now incomplete (exit `3`) and say so also with `--quiet`, instead of only warning.
- `--test-killed-exit` and `--test-error-exit` on the CLI now override `tmt.toml` values instead of merging with them.
- `tmt.toml` parsing now rejects TOML array syntax (except `test_killed_exit`/`test_error_exit`), unclosed quotes, trailing tokens, and empty values with exit `1`; `--shard` rejects trailing characters; `--candidates-from` verifies JSONL summary `mutants_total` to reject truncated files.
- C++ methods and namespace-qualified functions now include enclosing scope in mutant IDs (`Class::method`), and long expressions (>= 255 bytes) incorporate mutation parameters in their IDs. Regenerate saved `--candidates-from` or baseline files targeting those mutants.
- Checkpoint fingerprints now hash environment variables broadly, except those of the shell session, terminal, editor and CI job (such as `SHLVL`, `TERM_*`, `WEZTERM_*`, `VSCODE_*`, `SSH_*`, `XDG_*`, `CI`, `GITHUB_*`), and exclude transient temporary `.c` paths; start a fresh checkpoint on upgrade.
- `--network none` now also applies to build commands; on Linux it calls `unshare(CLONE_NEWUSER | CLONE_NEWNET)` directly while preserving real uid/gid and bringing up `lo` (`127.0.0.1`), and on macOS it allows local UNIX domain sockets under the project, `TMPDIR`, `/tmp` (`/private/tmp`, without launchd's own sockets), `/private/var/tmp` and `/private/var/folders`.
- `SIGHUP` (exit `129`) and `SIGQUIT` (exit `131`) now stop child processes and clean up instrumented outputs like `SIGINT`/`SIGTERM`.

### Security

- Rejected dangerous file-writing and code-loading flags (`-MD`, `-MMD`, `-MF`, `-MT`, `-MQ`, `-MJ`, `-o`, `--config`, `-Xclang=`, `-Xarch_*`, `-gen-cdb-fragment-path`, `-fmodules-cache-path`, etc.) and response files (`@file`, whose contents would not be checked) in `parse_arg` / `--parse-arg` so `tmtc list` on untrusted repositories cannot overwrite files outside the tree.
- Escaped Markdown and todo code fences dynamically (longer than any backtick run in content) and table cells to prevent output injection from test stderr/stdout or filenames.
- Unified copy and workdir removal onto fd-based `tmt_runner_rm_rf_safe`, preventing recursive cleanup from crossing mount boundaries.

### Fixed

- Dropped baseline instrumented outputs (`.o`, etc.) from source-replay copies so incremental builds no longer fail with undefined `_tmt_rt_*` symbols (and classified any remaining `tmt_rt_` undefined errors as `error`).
- Matched object files by content hash at link time so renamed/copied `.o` files no longer silently drop mutants, and fixed the empty-manifest safety net (`SITE2` check) and marker verification.
- Switched runtime probe event recording in `tmt_c_rt.c` to direct syscalls without public `open`/`write`/`close` or mutexes, preventing false `killed` under mocked/`--wrap=close` tests and preventing `error` verdicts from probes inside signal handlers.
- Fixed `--restore-outputs` losing original binaries after post-link `strip` or `codesign`.
- Restored `SIGPIPE` to `SIG_DFL` in child processes and stopped `TMT_C_MUTANT`/`TMT_C_TRACE_DIR` from leaking into nested `tmtc` runs.
- Fixed v0.23.0 `--source-only` regressions: in-project `TMPDIR`, compiled temporary `$TMPDIR/*.c`, headers compiled only by tests, unrelated absolute symlinks, hardcoded compiler in `--sanitizer-build-cmd`, and temporary `.c` checkpoint mismatches.
- Fixed a build in a copy being allowed to write into the original project by absolute path when the project itself lies under a `--shared-tmpdir` `TMPDIR`.
- Fixed `.d` dependency files with original-tree absolute paths and detected absolute `-I` paths pointing into the original tree during source replay.
- Fixed `--report-only --require-reached`, `--write-baseline` preserving `unreached` entries, and whitespace before `[rule]` in `tmt:ignore` comments.
- Fixed AST/instrumentation issues: long-LHS comparison truncation (>= 255 bytes), macro-terminated expression ranges, C++ `list`/`analyze` ID alignment, `--since`/`--lines` matching any line of multiline expressions, multiline rewrite token splitting, UTF-8 BOM, `__FILE__`, `_Complex`/wide bitfield/constant-expression contexts, `case` immediate statements, C++ constructors/destructors/templates, `-Werror`/`-std=c89`/`-ansi` runtime header compatibility, `-sectcreate`/`-force_load`/`-save-temps`, nested `-iquote`, and `./configure`-style failing probe compiles.
- Strengthened C-with-PAL contracts for all 15 runtime kernels (4 comparisons + 6 `slot_merge` helpers + 5 existing) and hardened `verify-pal.sh`, `verify-fstar.sh`, `check-toolchain-lock.sh`, TLA+ (`NoFalseKilled`, `ForkChildClean`, `PublishedObserved` + negative configs), PICT F64 verification, `Makefile` `-MMD -MP` header dependencies, `test_cli.sh` checks, and `fuzz/fuzz_text.c` `**/` boundary matching.

## 0.23.0 (2026-12-22)

### Changed

- `--baseline`, `--write-baseline`, and `--replace-baseline` now validate existing files up front and refuse non-baseline files (such as C sources, `#include`-only headers, empty files on write, or unreadable files) without modifying them. Legacy BLV1 baselines remain replaceable via `--write-baseline <file> --replace-baseline`.
- Configuration parsing (`tmt.toml` and CLI flags) now strictly rejects invalid booleans, non-numeric or negative timeouts/jobs, unknown `network`/`profile` values, and malformed `--lines` ranges with exit code 1.
- `--min-score <PCT>` with `PCT > 0` now fails with exit code 2 when all mutants are `unreached` (`killed + survived == 0 && unreached > 0`) instead of passing silently.
- Multiline expression mutant IDs are now normalized consistently across `list`, `analyze`, and `--candidates-from` using the same character sanitization as instrumented manifests. Regenerate any saved `--source-only` baselines or candidate lists that targeted multiline expressions.
- Isolated source replays under `--source-only` now verify via the compiler wrapper that the build compiles the mutated copy rather than original-tree absolute paths, and refuse builds that write `-o`, `-MJ`, linker, or dependency outputs back into the original project tree.
- Checkpoint fingerprints now include external included headers (across all build translation units) and build/test environment variables (such as `CFLAGS`, `CPPFLAGS`, `CXXFLAGS`, `LDFLAGS`, `CPATH`, `SDKROOT`, and sanitizer options). Start a fresh checkpoint on upgrade.

### Security

- Fixed macOS `--network none` sandbox profile (`(remote ip "localhost:*")` instead of `(local ip)`), blocking outbound TCP and UDP traffic with `EPERM` while keeping loopback working.

### Fixed

- Preserved and rewrote `-Wp,-MMD`, `-Wp,-MD`, `-Wp,-MF`, `-Xpreprocessor`, and `--write-dependencies` dependency files in both instrumented and `--source-only` builds, stripping dependency flags from libclang scans so subsequent `make` runs succeed.
- Detected compiled objects and archives by file header content (ELF `ET_REL`, Mach-O `MH_OBJECT`, fat Mach-O, LLVM bitcode, archives) rather than extension alone, supporting `.os` and extensionless objects, with a safety net if compiled sidecars produce an empty manifest.
- Preserved enclosing function state across local function prototype declarations and nested definitions in AST scans, kept constant-expression contexts (static initializers, constant array lengths, bit-field widths) out of runtime probes via source replay, and fixed stacked `case` labels.
- Used the command's logical source directory for `-iquote` and libclang input paths when compiling through symlinks so quoted includes match normal compilation.
- Fixed `src/**/foo.c` glob matching so `**/` only matches on directory boundaries (no longer matching `src/barfoo.c`).
- Handled large `@response` files (writing temporary response files to avoid `E2BIG` and reporting errors), `--` argument separators, and `-Wno-*`/`-w` warning suppression flags.
- Rendered baseline failures properly in HTML reports instead of an empty normal report.
- Handled probes executed during process teardown (`atexit`/destructors) without turning all mutants into `error`: replay mode keeps recording events, and baseline mode disables shortcuts safely via `LATE_OBS` markers.
- Synchronized `verification/toolchain.lock` with `scripts/verify-fstar.sh` and `scripts/verify-pal.sh`, added negative TLA+ invariant checks to `scripts/verify-tla.sh`, and added release tag/version validation in CI.

## 0.22.1 (2026-12-20)

### Fixed

- `analyze --candidates-from` now accepts JSON from `list` directly. It selects findings marked `unknown` and still skips `killed`, `ignored` and `non-viable` findings.

## 0.22.0 (2026-12-20)

### Added

- Mutant test commands receive the function, file, line and ID in `TMT_MUTANT_FN`, `TMT_MUTANT_FILE`, `TMT_MUTANT_LINE` and `TMT_MUTANT_ID` for both source and instrumented replay.

### Changed

- tmtc reserves those four environment variables and clears inherited values for builds, baselines and controls. Rename any unrelated variables using those names.

### Fixed

- Linux scans now look for missing builtin headers such as `arm_neon.h` beside the loaded libclang, using its major version and preserving the target's include search order and explicit resource settings.

## 0.21.0 (2026-12-18)

### Added

- `--test-killed-exit <CODES>` (`test_killed_exit`) and `--test-error-exit <CODES>` (`test_error_exit`) classify non-zero test exit codes (1–125, comma-separated or repeatable) between `killed` and `error`, allowing proof or test wrappers to separate assertion/contract failures from tool errors.
- `macro-swap` rule (in `full` and standalone `--source-only`): swaps a call to a same-file function-like macro with another active function-like macro of the same arity defined earlier in that file.
- `return-value` now flips direct `<stdbool.h>` `return true;` / `return false;` literals.
- `list` reports per-line `macro_generated` skip counts (`scan.macro_generated_lines` in JSON and `macro-generated (not mutated):` in text output).
- A one-line stderr notice showing the effective `--timeout` and `--baseline-timeout` limits when the baseline test exceeds 60 seconds.
- Host-safe unit test (`tests/test_proc_stop.c`) that mocks `kill()` to record signal destinations without signalling real processes.

### Changed

- `--source-only` (`source_only = true` in `tmt.toml`) now composes with `--mutators <PROFILE>` in either order (e.g., `--source-only --mutators targeted` runs the targeted rule set in source-only mode instead of silently overriding `--source-only`). Standalone `--source-only` keeps the `full` rule set.
- With `--source-only` and `--clone-exclude`, the unmutated baseline test runs once in the build copy instead of running twice (in the project directory and again in the copy).

## 0.20.0 (2026-12-16)

### Added

- `--candidates-from <FILE>` judges only the mutants a file names: one ID a line, or those that an earlier JSON or JSONL report left open (all but the killed, ignored and non-viable ones).
- A warning when IDs given with `--candidate` or `--candidates-from` match no mutant of the run.
- A warning from `list` and `analyze`, also with `--quiet`, when a file with a selected mutant calls `kill` or a similar function. Run such code in a VM or container with its own PID namespace, as a mutant of it may signal unrelated processes.

### Changed

- `--candidate` can be given any number of times (it was 256), and its error for a prefix of the wrong length gives the length.

## 0.19.1 (2026-12-16)

### Changed

- With `--restore-outputs`, a link whose end cannot be recorded fails.

### Fixed

- A command stopped by a timeout or a signal no longer leaves running what it had moved to another process group, such as the builds of a nested tmtc. They get `SIGTERM` too, once the process that moved them is gone, and share the command's `--kill-grace`. A process that leaves both the group and its parent (a daemon) can still escape.
- What is left of a build or test that something else than tmtc stopped with a signal is stopped as well, before tmtc cleans up.
- An instrumented output is deleted only from the directory it was written to, not from a new one at the same path.
- `--restore-outputs` does not overwrite a file that another program may have written, nor delete it unless the disk has no room for it: what stands in the program's place after a link that failed or was cut short is kept beside it as `.tmtc-aside-*`, with a warning, unless it is known to be an instrumented output. An existing program, unless it is an instrumented one, is not linked over when its name has a tab or a line break. It also copes with an incomplete record in its log, and follows up to 64 symbolic links to a missing output (it was 31).

## 0.19.0 (2026-12-16)

### Added

- `--restore-outputs` (`restore_outputs`) puts back programs that the instrumented build linked over, with their permissions and modification times. Without it, stderr now names the replaced programs before the tests run.
- `--source-only` reuses compiler flags recorded by an earlier run when an incremental build skips a file and its output has not changed. Records are kept in `.tmt-c-work/compiles` in the project and ignored by Git.

### Changed

- Headers are scanned inside the translation unit that includes them, as `.inc` files already were, so declarations and macros before the `#include` are visible. This can find mutants that were missed before. If the unit has parse errors, the header is scanned on its own when that gives fewer errors and exactly the same mutation sites, or when the unit stops before the header.

### Fixed

- The help text explains that the build command replaces the project's outputs and deletes them at the end.

## 0.18.0 (2026-12-15)

### Added

- Run bounded checks on surviving bound mutations with `--proof-cmd` or `proof_cmd`. Confirmed counterexamples count as kills with evidence `proof`.
- Select a counterexample status with `--proof-failure-exit` or `proof_failure_exit` (default 10). Timeouts and inconclusive checks preserve the survivor.

## 0.17.0 (2026-12-15)

### Added

- Read build commands up to 65,535 bytes with `--build-cmd-file PATH`.
- Recheck variable comparison margins across executables or independently of a probe with `--source-only --rule comparison-margin`. The default selection is unchanged.

## 0.16.1 (2026-12-15)

### Fixed

- Report how many comparison margins were excluded from the score across build copies and explain how to check each executable separately.

## 0.16.0 (2026-12-15)

### Added

- Show periodic setup progress on stderr during baseline builds, per-file and full tests, and copy and sanitizer checks, including when redirected.
- Suggest an incremental prebuild once when source replays appear to recompile the same non-target file.

## 0.15.1 (2026-12-15)

### Fixed

- Instrumented sources can explicitly include the runtime header and use its full types and functions without losing control of feature-test macros.
- The CLI explains why duplicate build copies require source replay and how to share an object when compile flags permit it. Verdicts and JSON output are unchanged.

## 0.15.0 (2026-12-15)

### Added

- Periodic progress shows the mutant ID, elapsed time and limit of the longest-running probe command. `--progress` shows each test file's limit as it starts.

### Changed

- With selected test files, each file's probe has its own time limit of 5 seconds plus five times its baseline duration. `--timeout` still sets one fixed limit for all mutant tests.

## 0.14.0 (2026-12-14)

### Added

- `--sanitizer-scope` (`sanitizer_scope`) selects which survivors are re-run in the sanitizer build: `oob-suspect` (default) or `all`.
- Periodic `sanitizer-progress` lines show counts, elapsed time and an estimate of the time left.

### Changed

- The sanitizer baseline build is skipped when no survivor can be re-run. A checkpoint is reused only with the same sanitizer scope.

## 0.13.0 (2026-12-14)

### Added

- Headers included by C++ translation units inherit their parser flags, and inline C++ methods are scanned. Use `$CXX` to compile C++ owners.
- Nested clamps such as `a < b ? upper ? b : a : upper ? a : b` can be marked `likely_equivalent`.

## 0.12.0 (2026-12-13)

### Added

- The `memcpy-length` rule shortens a positive `memcpy` length by one byte.
- A build that links an unchanged instrumented object from an earlier run removes it and retries once.

### Changed

- A selected `.inc` file is scanned inside the translation unit that includes it.
- `--trial-stderr` labels the tail as `control stderr` or `recheck stderr`.

## 0.11.0 (2026-12-13)

### Added

- `--trial-stderr` includes a short, sanitized end of stderr for failed mutant tests.
- `--candidate` can be repeated up to 256 times, and `-jN` is accepted.
- A warning and `scan.unscanned_files` in JSON name explicitly selected C files that the build did not scan.
- Witness reports estimate the return range of simple `snprintf` calls.

### Changed

- Comparison IDs use the same numbering in every profile. Regenerate saved IDs. Schema 1 baselines are rejected: rerun with `--write-baseline`, and start a new checkpoint.
- Mutations in a C file that is compiled on its own and also included by another source are judged by rebuilding the source.
- JSON `timed_out` also counts source test timeouts.
