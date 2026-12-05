# targeted-mutation-c

[![CI](https://github.com/t-k/targeted-mutation-c/actions/workflows/ci.yml/badge.svg)](https://github.com/t-k/targeted-mutation-c/actions/workflows/ci.yml)
[![License: Apache-2.0](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)

**Targeted mutation testing for C (`targeted-mutation-c` / `tmtc` / `tmt-cc`)**: finds realistic wrong implementations your C tests would let through — and tells you the **exact distinguishing input or assertion gap** — powered by an **F\*/Pulse + C-with-PAL formally verified core** and **libclang** AST instrumentation.

> Part of the Targeted Mutation Testing series: [Rust](https://github.com/t-k/targeted-mutation) · [JavaScript/TypeScript](https://github.com/t-k/targeted-mutation-ts) · [Go](https://github.com/t-k/targeted-mutation-go) · [Kotlin](https://github.com/t-k/targeted-mutation-kotlin) · [Python](https://github.com/t-k/targeted-mutation-python) · [Swift](https://github.com/t-k/targeted-mutation-swift) · [F\*/Pulse](https://github.com/t-k/targeted-mutation-fstar)

![Classic Mutation Testing vs. Targeted Mutation Testing](docs/images/classic-vs-targeted.svg)

## Key Features

- **1-build runtime-switched probes (`tmt-cc` / `tmt-cxx`)**: Wraps your existing C/C++ build command (`make`, `cmake`, `meson`, `node scripts/build-compiler.mjs`, etc.) without editing build scripts. Compiles in-scope translation units once with runtime-switched probes and links an ABI-matched `-fvisibility=hidden` runtime archive.
- **Formally verified core**:
  - **F\* + Pulse → KaRaMeL C11** (`src/fstar/` → `src/generated/Custard.{c,h}`): Proved bounded interval arithmetic over `int32_t`, `uint32_t`, `int64_t` (including `INT64_MIN`), and `uint64_t` (up to `UINT64_MAX`), 4-bit order-class mask (including IEEE-754 NaN `unordered`), exit-code precedence, and Pulse-verified memory-safe span patching.
  - **C with PAL** (`src/runtime/tmt_c_rt_core.c`): 9 sequential runtime kernels (hex decoding, order-preserving signed/unsigned ranking, slot observation recording & merging, width-exact comparison evaluation) verified in F\*/Pulse via PAL.
  - **TLA+ & PICT** (`verification/tla/`, `verification/pict/`): Model-checked campaign worker/checkpoint/interrupt state machine and 60-case PICT combinatorial matrix.
- **Exact C11 semantics**: Respects C11 §6.3.1.8 usual arithmetic conversions, preserves short-circuit evaluation and evaluation counts on `&&`/`||`, skips macro-expanded operators and `volatile`/`_Atomic` side-effect expressions safely, and emits exact width-typed threshold literals (`INT64_C(...)`, `UINT32_C(...)`, etc.).
- **Build- and test-runner agnostic**: Works with native binaries, CUnit/Unity/Catch2, Node.js N-API addons (`node --test`), or Python C extensions via `--build-cmd` and `--test-cmd`.
- **Series-parity workflow**: `analyze`, `list`, `explain`, `--deterministic`, `--full`, `--source-only`, `--lines`, `--include`/`--exclude`, `--baseline`/`--write-baseline`, `--checkpoint`, `--shard`, `--jobs auto`, `--test-file-cmd`/`--test-files` (selective per-file replay with fail-fast kill; assumes independent test files), `--network none`, `--timeout-as-killed`, `--emit-todos`, and 6 report formats (`text`, `json`, `jsonl`, `sarif`, `markdown` + `--markdown-summary`, `html`).

## Quick Start

### Build & Install

Requires a C11 compiler (`clang` or `gcc`) and `libclang` (loaded dynamically at runtime; set `TMT_LIBCLANG` if installed in a non-standard path). No F\*, KaRaMeL, or PAL installation is required to build or run from the checked-in `src/generated/Custard.{c,h}`.

```sh
make build
make test
make install PREFIX=~/.local
```

### Run on a C Project

```sh
tmtc analyze \
  --dir . \
  --include "src/*.c" \
  --build-cmd '$CC -std=c11 -O2 src/elig.c -o build/elig_test' \
  --test-cmd './build/elig_test' \
  --deterministic
```

### Run on a Node.js Native Addon (e.g. `pulsec`)

```sh
tmtc analyze \
  --dir /path/to/pulsec \
  --include "native/compiler/minifier.c" \
  --lines "native/compiler/minifier.c:1-220" \
  --deterministic \
  --build-cmd 'node scripts/build-compiler.mjs' \
  --test-cmd 'node --test packages/minifier/test/minifier.test.mjs'
```

## Exit Codes

| Code | Meaning |
|---|---|
| `0` | Complete run with zero unsuppressed gaps (or `list` / `explain` / `--version` / `--help`) |
| `1` | CLI/config error, baseline build/test failure, or `--fail-on-empty` / `--require-reached` failure |
| `2` | Complete run (`incomplete == 0`) with unsuppressed gaps or score below `--min-score` |
| `3` | Incomplete run (`incomplete > 0`: trace integrity error, timeout, unstable, audit disagreement) |
| `130` / `143` | Interrupted by `SIGINT` / `SIGTERM` (child process groups reaped, partial report flushed) |

## Formal Verification (Maintainers)

```sh
make verify-fstar   # F* + Pulse proofs (--report_assumes error) & KaRaMeL diff reproducibility
make verify-pal     # C-with-PAL proofs for all 9 runtime kernels
make verify-tla     # TLA+ TLC model checking of CampaignState.tla
```

## License

Apache-2.0 — see [LICENSE](LICENSE).
