# Changelog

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
