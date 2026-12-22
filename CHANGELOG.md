# Changelog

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
