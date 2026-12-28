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
  - **C with PAL** (`src/runtime/tmt_c_rt_core.c`): 18 sequential runtime kernels (hex decoding, order-preserving signed/unsigned ranking, slot observation recording & directional merge helpers, width-exact comparison evaluation, whether an exchanged arithmetic operator changes its result) verified in F\*/Pulse via PAL. 34 more kernels (`src/c/tmt_gate_policy.h`) hold the last step of these decisions: which mutants a profile makes, which operator takes the place of another, and which mutants cannot be switched at run time; whether a use of a name that sends signals counts, given what stands around it, whether the record of a compile covers a mutant, and whether such a run is refused; which sections of `tmt.toml` are read, and what an escape in a quoted name stands for; where the values of a skipped section end; whether an argument can be a path; and whether a run may write a baseline. The code that reads the text for them is not proved. For C source (`src/c/candidates.c`) tests and a fuzzer check it, and a bounded check covers the joining of its lines; for `tmt.toml` bounded checks compare it with a second implementation (`make verify-cbmc`).
  - **TLA+ & PICT** (`verification/tla/`, `verification/pict/`): Model-checked campaign worker/checkpoint/interrupt state machine and 60-case PICT combinatorial matrix.
- **Exact C11 semantics**: Respects C11 §6.3.1.8 usual arithmetic conversions, preserves short-circuit evaluation and evaluation counts on `&&`/`||`, skips macro-expanded operators and `volatile`/`_Atomic` side-effect expressions safely, and emits exact width-typed threshold literals (`INT64_C(...)`, `UINT32_C(...)`, etc.).
- **Build- and test-runner agnostic**: Works with native binaries, CUnit/Unity/Catch2, Node.js N-API addons (`node --test`), or Python C extensions via `--build-cmd` and `--test-cmd`.
- **Series-parity workflow**: `analyze`, `baseline`, `list`, `explain`, `--deterministic`, `--full`, `--source-only`, `--lines`, `--include`/`--exclude`, `--baseline`/`--write-baseline`, `--checkpoint`, `--shard`, `--jobs auto`, `--test-file-cmd`/`--test-files` (selective per-file replay with fail-fast kill; assumes independent test files), `--network none`, `--timeout-as-killed`, `--emit-todos`, and 6 report formats (`text`, `json`, `jsonl`, `sarif`, `markdown` + `--markdown-summary`, `html`).

## Quick Start

### Build & Install

Requires a C11 compiler (`clang` or `gcc`) and `libclang` (loaded dynamically at runtime; set `TMT_LIBCLANG` if installed in a non-standard path). No F\*, KaRaMeL, or PAL installation is required to build or run from the checked-in `src/generated/Custard.{c,h}`.

On Linux, tmtc looks for `clang/<major>/include` beside the loaded libclang and adds it last with `-idirafter`. This resolves builtins such as `arm_neon.h` on Alpine without overriding existing include paths. An explicit `-resource-dir`, `-nostdinc` or `-nobuiltininc` disables the fallback. For a different layout, use the matching Clang executable to check `clang -print-resource-dir` and pass `--parse-arg -resource-dir --parse-arg "$(clang -print-resource-dir)"`.

```sh
make build
make test
make install PREFIX=~/.local
```

Prebuilt tarballs for `linux-x64`, `linux-arm64` and `darwin-arm64` are attached to each [GitHub Release](https://github.com/t-k/targeted-mutation-c/releases), with `SHA256SUMS.txt`. They load the system `libclang` at runtime in the same way.

### Using the Linux arm64 package in a container

From a checkout on an arm64 host, download and verify the Linux package outside the project tree before running it inside an isolated Linux container with LLVM/libclang installed:

```sh
mkdir -p .tmt-tools
gh release download v0.25.0 -R t-k/targeted-mutation-c -D .tmt-tools -p SHA256SUMS.txt -p targeted-mutation-c-linux-arm64.tar.gz
(cd .tmt-tools && grep 'targeted-mutation-c-linux-arm64.tar.gz$' SHA256SUMS.txt | shasum -a 256 -c -)
```

Inside the container, unpack the tarball into `/tmp`, add its `bin/` directory to `PATH`, point `TMT_LIBCLANG` at the installed `libclang.so` (and `TMT_REAL_CC` at your compiler), and run `tmtc`. For a development build, `make BUILD=build/linux build` stages the runtime under the build directory. `TMT_RUNTIME_DIR` overrides discovery.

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

### When a Run Finds Nothing

An instrumented build may scan a header while missing a C file included by a harness. For existing C files explicitly named by path or line range, tmtc warns when the current build has no direct scan record. JSON then includes `scan.unscanned_count` and the first 16 paths in `scan.unscanned_files`, even with `--quiet`. Force a rebuild through `CC` or use `--source-only` with `--parse-arg` as needed. This warning leaves the exit status unchanged. `--fail-on-empty` still checks the entire selection.

A zero-mutant run says why. Every report (`text`, `markdown`, `html`, and the `scan` object in `json`) lists the libclang diagnostics, the compiler arguments handed to the parser, and how many candidates were left out (outside `--lines`, needing `--full`, macro-generated, constant context, unsupported type, rule filters).

- **Parsed cleanly, nothing in scope**: exit `0` with the counts above.
- **Target did not parse and no site was found**: exit `1` with the diagnostic text. This is a parse failure, not "no applicable rule".
- **Parse errors but some sites found**: the run continues and the diagnostics are shown as a warning (results may be partial).

During `analyze`, `tmt-cc` hands libclang the compiler command's own flags, except output, dependency-file, linker and warning flags (code generation, debug and diagnostics-format flags go to the instrumented compile only). When libclang reports errors with them, for example on a flag only GCC knows, the source is scanned again with just the include, macro, `-std=` and target flags, and the scan with fewer errors is kept; the reported parser arguments are those of the kept scan.

During `analyze`, including `--source-only`, a targeted header inherits parser flags from a C or C++ translation unit that directly or indirectly includes it in the current build. If several commands include it, tmtc uses the first by source path, then by working directory, input spelling, and argument order. Relative build include paths, including those supplied through `CPATH`, `C_INCLUDE_PATH` or `CPLUS_INCLUDE_PATH`, use the compiler's working directory. tmtc prints the selected source and parser arguments on stderr unless you use `--quiet`. Use `$CXX` to compile C++ owners, including in the source-only baseline. Scans include inline C++ methods. For standalone C++ headers use `--parse-arg=-xc++ --parse-arg=-std=c++17`. On macOS, tmtc supplies the loaded libclang's resource directory so libc++ headers precede builtin headers. To override it, pass `--parse-arg=-resource-dir="$(clang -print-resource-dir)"`. A selected header or `.inc` is scanned inside the chosen translation unit, so it sees declarations and preprocessor state at the include site. Findings use its own path and line numbers. If that unit has parse errors, and the header alone has fewer and gives exactly the same mutation sites, tmtc scans the header on its own with the same flags (`inherits build arguments from` on stderr instead of `scans in translation unit`). It does the same when the unit stops before it reaches the header. A `.inc` always stays in its unit. These mutations are tested by rebuilding the source, so the build must track include dependencies.

For long link commands, use `--build-cmd-file PATH`. tmtc reads the shell command once from the invoking directory before switching to `--dir`. The file can contain up to 65,535 bytes and must be nonempty and free of NUL bytes. The last CLI build option wins. The same command runs in the baseline and replay directories, subject to the OS argument limit. Use relative paths for sources and outputs.

To recheck an unstable comparison or test several executables together, run `tmtc analyze --source-only --rule comparison-margin --build-cmd-file build.sh --test-cmd './unit && ./cli <inputs >actual && cmp actual expected' lib.c`. Rebuild every affected object in the command. Keep the original `--lines` selection and match the reported replacement. Explicitly selecting this rule enables variable margins in source-only mode. As with sanitizer checks, a guarded GNU statement expression preserves the original result at integer limits. Unsupported rewrites including multiline comparisons are non-viable. A failed test alone cannot identify which command in a pipeline failed.

With `analyze --source-only`, tmtc sets `CC=tmt-source-cc` for the baseline and replays. This wrapper forwards the original command to the real compiler without adding probes. During the baseline it records successful C compilations. Each C source inherits its own parser flags (including `-I`, `-D` and `-std=`) even with `--since HEAD --undo-changes`. If a harness includes a C file with `#include` and no command compiles that file directly, it inherits the including translation unit’s flags just like a header. The file is still parsed separately, so definitions local to the harness may require `--parse-arg`. Multiple commands for the same file use the ordering above. Builds that key objects by compiler name will use a separate directory on the first run.

If an incremental build skips an up-to-date file, a source-only run reuses the compile recorded by an earlier source-only run. The record is used only when the build command, `TMT_REAL_CC` and tmtc version are the same and nothing has written the compile's output since (same file, size and modification time). stderr then says `compiled by an earlier build, output unchanged since`. These are the flags that output was built with. Files compiled in the current build always use their new flags. If several recorded compiles with different flags still apply (of the source, or of sources that include the header), tmtc uses the first and prints a warning. If you change flags in a Makefile that does not track them, force a rebuild. Records are kept in `.tmt-c-work/compiles` in the project, which Git ignores, and hold the compiler arguments. You can delete the directory at any time.

If the build ignores `CC`, or skips a file without a usable record, tmtc has no flags for it. Force a rebuild (for example, `--build-cmd 'make -B app'`) or pass `--parse-arg`. Add `--fail-on-parse-error` to exit 1 instead of accepting a partial scan. For `list` and files without a matching wrapped compile, tmtc searches the file's own directory and the project root. Supply additional parser flags with `--parse-arg` (repeatable, or `parse_arg = "..."` in `tmt.toml`). Explicit search paths precede inherited paths of the same kind, and explicit macro and language options follow the build flags. The real compiler receives only the build's own arguments. Relative parser paths (`-I`, `-iquote`, `-isystem`, `-idirafter`, `-include`, `-imacros`) are resolved against `--dir`:

```sh
tmtc list --parse-arg -Inative/runtime --parse-arg -Inative/include native/src/pretok.c
```

### Sources Linked into Several Executables

When one source is compiled into several objects (for example a test binary and a CLI), each source mutant is evaluated and reported once, so a binary the tests never run no longer adds `unreached` duplicates or lowers the score. Findings from such sources carry `build_copies` in JSON.

A runtime probe switches one compiled copy, which equals the source mutation only while no other copy runs. tmtc therefore probes the copy the baseline reached when there is exactly one, and rebuilds the mutated source (as `--source-only` does) when the tests run several copies, when `--verify-unreached` is set, or when the baseline's reachability cannot be trusted. Expect those mutants to take one build each.

Unless you use `--quiet`, tmtc explains when the copy policy requires source replay and counts the affected mutants before checkpoint reuse. If both binaries can use the same flags, compile the shared source once and link that object into both binaries in your build command:

```sh
$CC -c lib.c -o lib.o && $CC test.c lib.o -o test && $CC driver.c lib.o -o driver
```

Keep separate objects if a test-only macro changes the required behavior of the shared source.

When the current wrapped build compiles a source separately and another C translation unit includes it directly or indirectly, the included copy has no probe of its own. tmtc checks the include graph and uses source replay for those mutations even if only one runtime copy was observed. Variable-margin mutations that require a probe are non-viable in this case. Make sure incremental builds track included C files as dependencies. The include graph is checked after the build. If a generated translation unit has disappeared or cannot be parsed, tmtc warns about incomplete coverage unless `--quiet` is set. For these cases and compiles outside the wrapper, use `--source-only` with a build command that recompiles every affected translation unit.

Mutants are ordered by source position, and `--shard` splits source mutants, not compiled copies.

Consequences and limits:

- Such projects need `--test-cmd` even when `--test-file-cmd` is used, because a rebuild is judged by the full command.
- Variable-margin mutants (`comparison-margin`) depend on the probe's run-time limit check and are reported `non-viable` for sources that run in several executables. They are excluded from the score, so even 100% can leave margins unchecked. To check all copies together use `--source-only --rule comparison-margin` with the full build and test commands. The reported cast reflects the selected scan context, while each compilation determines its own comparison type. To check them separately, build and run just one executable per analysis with `--no-test-files --rule comparison-margin` and the original `--lines` selection. Repeat for each executable. Individual runs cannot establish the result of mutating all copies together.
- Which copies run is taken from the baseline. If a test starts a second executable only when the first one's output changes, a one-copy probe can still differ from the source mutation; run with `--verify-unreached` to have every multi-copy mutant judged by a rebuild.
- Copies are matched by position and replacement text. The same source compiled with different operand types (different `-D` type selections) yields different replacement casts and is not merged.
- The same expression in `#if` / `#else` arms gets one ID per arm, numbered among the arms the run can see; narrowing `--lines` to a later arm changes which arm holds the original ID.
- An expression with a preprocessor line inside it (`a && b &&` followed by `#if`) is not a site: neither the probe nor a rewrite keeps the directives of each branch in place. The expressions inside each branch still are.

### Source Mutants Rebuilt in a Copy

When two source replays appear to compile the same file other than their mutation targets, tmtc prints a prebuild hint once unless you use `--quiet`. It compares up to 32 distinct source paths from simple `-c` commands printed on build stdout. Silent builds, complex quoting and long lines can hide repeated compiles. A changed header may legitimately require them. The hint does not change the build or share outputs between workers.

If your Makefile separates objects by compiler name, use a fresh private checkout for the exact revision. First run `make -j2 CC=clang build/test_main` there. Then set `TMT_REAL_CC=clang` and run `tmtc analyze --build-cmd 'make -j2 build/test_main' --test-cmd ./build/test_main` there with the same flags. The instrumented baseline uses `tmt-cc`. Each replay copies the ordinary objects and rebuilds the affected source. Keep the ordinary objects inside the project, outside any `--clone-exclude` paths, and separate from the instrumented objects. Use a new checkout when flags or dependencies change. Never point the copy at a shared output directory.

After an interrupted or empty run, Make may reuse stale instrumented objects. If a successful wrapped link exposes an unchanged instrumented object in the project from an earlier run, tmtc verifies the registration symbol with `nm`, removes the stale object, and retries the build once. The retry starts in a later second so Make can also relink on builds that compare timestamps at second resolution. This recovery is disabled with `--keep-instrumented-outputs` or `--allow-concurrent-runs`. If the build does not run the wrapper or the stale input is inside a static archive, try `make -W path/to/target.c app` with GNU Make, or remove just the corresponding object and relink. For an include fragment, name the translation unit that includes it.

If the build or tests need a file or directory beside the project, use `--clone-include ../tools/runner-node` or `clone_include = "../tools/runner-node"` in `tmt.toml`. Source, sanitizer and proof copies preserve the path relative to `--dir`, including deeper paths such as `../../shared/data`. Repeat the option or key for up to 16 distinct paths (255 bytes each after normalization). Use leading `../` segments followed by a specific file or directory. The target and every component after the leading `../` segments must be free of symlinks. Paths overlapping the project or inside the work directory are rejected. Use this option for external scripts, runners and fixtures. Keep compiler output directories containing instrumented objects inside the project. Editing files in included external paths does not change the checkpoint fingerprint. Start a fresh checkpoint file after such edits. Included directories use the default exclusions. Before each unmutated copy check, stderr shows the test command and copy scope unless you use `--quiet`. Keep secrets out of command text.

Mutants that cannot be probed (headers, `--source-only`, `--since --undo-changes`, sources running in several executables) are built and tested in a copy of the project, one per mutant. On APFS and reflink file systems the copy shares blocks with the original, but its cost still grows with the number of files, so large build outputs that the build does not need slow every such mutant (a 36,000-file fuzzing corpus took 3.5 s per copy, longer than the incremental build).

Leave such paths out with `--clone-exclude` (repeatable, or `clone_exclude = "..."` in `tmt.toml`). Paths are literal and relative to `--dir`, and may name nested directories or files:

```toml
clone_exclude = "build/fuzz"
clone_exclude = "tools/diff-oracle/target"
```

`.git`, `.worktree`, `.claude/worktrees` (other worktrees, each with its own build outputs) and a work directory inside the project are always left out. A mutated source inside an excluded path is reported as an error instead of being evaluated. On case-insensitive volumes (the macOS default) an exclusion matches whatever the case of its letters.

When the selected mutants all use source replay, baseline tests must still pass, but no runtime trace is required. This includes header-only runs with `--test-files` alongside `--test-cmd`. The source replays use `--test-cmd`.

The baseline runs in the project itself, so whenever a mutant is to be judged in a copy, the unmutated project is first built and tested in one. If that fails with explicit clone inclusions or exclusions, the run stops with `baseline-failed` instead of counting every mutant as killed. With neither option, mutants judged by probes still get their verdicts, the others are errors and the run exits 3.

A build in a copy may write only inside the copy's own directory and `TMPDIR`. A compile or link through `CC` / `CXX` that names an output elsewhere (an absolute path into the project, a build directory outside it) is refused before it runs, and the run exits 3: such an output would replace your own files with mutated ones, and every copy would write the same file. This holds as well for a project that itself lies below a shared `TMPDIR`. What other tools write (`ar`, a script) is found only after the unmutated build in the first copy, which then stops the replays. Name outputs relative to the project.

`--build-cmd` replaces the project's own outputs with instrumented ones, and by default they are deleted at the end. Do not share them with tests or tools outside the run. Use a separate worktree or copy for those, or a build command that writes to its own directory. When a link replaces a program that was already there, stderr names it before the tests run. `--restore-outputs` (`restore_outputs = true` in `tmt.toml`) saves such programs and puts them back at the end with their permissions and modification times, also after a failed or interrupted build or run. It covers regular files that a compiler command links over through `CC` or `CXX`. Programs the build deletes first, programs relinked without instrumented code, objects, static archives and symbolic links are not restored, so the next build still remakes the objects. A program something else wrote after the build (a different file, size or modification time) is left alone. What a link that failed or was cut short left in the program's place is kept beside it as `.tmtc-aside-*`, or with the saved copies when the disk is too full for both, with a warning (without room there either its content is lost), unless it is a whole instrumented output (a link whose later signing failed): that is deleted as the other outputs are. When what a linker wrote could not be recorded, both the file that stands there and the saved copy stay, and tmtc names the copy. Another build, or another step of this one, that writes the same program while a link to it runs, or in the moment it ends, is not told apart from that link. If its directory was moved or replaced, tmtc writes nothing there and names the saved copy on stderr. The option cannot be combined with `--keep-instrumented-outputs`. If a program or the record of it cannot be saved (a name with a tab or a line break cannot be recorded; an instrumented program of such a name is written over), the link fails instead of replacing it.

Probes and the baseline run in the project itself, so do not rebuild or change the project's build outputs while a run is in progress: a binary replaced mid-run is detected as a trace integrity failure and those mutants are reported incomplete.

Each instrumented process leaves a trace that it completes when it exits. A process that ends without completing it (stopped by a signal, `_exit`, `exec`) is tolerated when it is a fork child or was started by another instrumented process (a test program that starts the program it tests and stops it with `SIGTERM`): what it reached is written as it happens, and the baseline shortcuts are turned off, so its mutants are replayed (a note on stderr says so). A process the test command started itself must complete its trace; if it does not, the baseline is incomplete and the message names the program and its pid. Let such a program exit normally, or start it from the instrumented test program. "Started by" means its parent is an instrumented process: a launcher in between that reaches no mutation site (a forked supervisor that starts and stops the server) leaves no trace, so a server it stops counts as one the test command started.

The objects and programs the baseline build writes through `tmt-cc` are instrumented (`-o out`, `-oout`, `--output out`, `--output=out`, or `a.out` / `name.o` without `-o`; a link that leaves its output untouched records nothing). A static archive the link takes (`lib.a`, or `-lname` in a `-L` directory) that holds instrumented objects counts as one of them: the archive was put together by `ar` from them, and left in place it would be newer than its sources, so the next plain build would link it. Its members are matched to the objects `tmt-cc` compiled by their bytes (also `-flto` bitcode), so code linked from an archive is judged like code linked as objects, also in a link of archives alone (a thin archive is not read). `-lname` (also given to the linker, `-Wl,-Lbuild,-lfoo` or `-Xlinker -l -Xlinker foo`, read in order with `--push-state` / `--pop-state`) takes `libname.a` where the directory has no shared library, or after `-static` / `-Wl,-Bstatic`. A member changed after it was compiled (`strip -S`) cannot be matched: the run is incomplete rather than missing its mutants. For `--checkpoint`, loose objects and programs (ELF, Mach-O, LLVM bitcode) are build outputs, not inputs, whichever run wrote them, and so is an archive member with the same bytes as one of them. An archive's other members that the run did not build are inputs like sources: everything but its instrumented objects and the objects `tmt-cc` wrote in the run (in a universal archive, the members of each slice; for a thin archive, `ar T`, the files it names, read beside the archive's path as the linker reads them; those count as inputs even though they are loose objects, unless `tmt-cc` wrote them in the run). An archive that also holds objects the build did not compile in the run (a shipped library it adds its own object to; objects the build compiled in the run from sources outside the targets, C, assembly or C++, count as its own) is not removed at the end: the run names it as still instrumented, to be made again from its parts. The archive is removed also when the link that takes it fails. At the end of `analyze` (also when it fails or is interrupted), those in the project that nothing has rewritten since (same file, size and modification time, under the same directory: one moved away and linked back is left alone) are removed, and stderr names them: a later plain `make` would otherwise not remake them, since they are newer than their sources. `--keep-instrumented-outputs` (`keep_instrumented_outputs = true`) leaves them, with a note that they are still instrumented. A program is recorded only when it holds instrumented code (a generator built from plain sources and linked with `-lm` is left), and a dry run (`-###`) records and changes nothing. An output the build renamed afterwards (`-o app.tmp && mv app.tmp app`) cannot be followed: stderr notes that it moved, and the new name stays instrumented until the next build. Outputs outside the project are never touched.

On macOS the copy is an APFS clone, which gives each directory it creates the time of the copy (files keep theirs). A make rule with a directory as an ordinary prerequisite therefore rebuilds in the copy; the verdicts do not change. Restoring the times took 0.2 to 0.8 s per copy on a tree of 1,400 directories, so tmtc leaves them; make such a prerequisite order-only (`| dir`).

### Judging the Rest with Another Suite

Run a fast suite first, then give what it left to a slower one:

```sh
tmtc analyze --build-cmd 'make app' --test-cmd './fast' --json-out first.json --lines src/a.c:10-90 src/a.c
tmtc analyze --build-cmd 'make app' --test-cmd './slow' --candidates-from first.json --lines src/a.c:10-90 src/a.c
```

`--candidates-from <FILE>` takes a JSON or JSONL report of tmtc (or findings picked from one, as `jq '.findings[] | select(...)'` prints them), or a text file with one mutant ID (or its first characters) a line, where blank lines and lines starting with `#` are skipped. The file may be a pipe, and its path is relative to the invoking directory. There is no limit on the number of IDs.

You can pass the JSON output of `tmtc list --format json` directly. Findings marked `unknown` have yet to run and are selected. Use the same mutation profile for both commands.

From a report it selects every mutant but the `killed`, `ignored` and `non-viable` ones. That includes the `unreached` ones, which another suite may reach, the undecided ones (such as `timeout`, or `unevaluated` in an interrupted run) and survivors that `--baseline` hides. Unless `--quiet` is set, stderr says how many were selected. For survivors alone, pass a list: `--candidates-from <(jq -r '.findings[] | select(.verdict | test("-(gap|survivor|change|test)$")) | .id' first.json)`. When the report leaves nothing open, no mutant is judged. IDs given with `--candidate` are added to those of the file. A text file that names no mutant, a report that is cut short or damaged and one without findings are errors.

Give the second run the targets, `--lines`, rules and profile of the first. When a selected ID matches no mutant of the run, it was not judged: the other mutants are, stderr says how many were not (also with `--quiet`), and the run is incomplete (exit 3). The second report covers the selected mutants only, so its score is not that of both suites together.

### Checking survivors with a bounded proof

Use `--proof-cmd <CMD>` or set `proof_cmd` in `tmt.toml`. For a CBMC harness that includes the source under test, regenerate the translation unit in each copy:

```toml
proof_cmd = "cc -E -P verification/spec.c > spec.i && cbmc spec.i"
proof_failure_exit = 10
```

After tests and any sanitizer replays, tmtc checks surviving code mutants matching the sanitizer's default `oob-suspect` filter. The proof command runs on its own in the root of each fresh project copy. Include all necessary preparation and use relative paths to read the changed source. A cached result or a preprocessed file from the original tree can hide the mutation. Comparison margins use the same guarded rewrite as sanitizer replays.

For each eligible file, tmtc touches the source in an unmodified copy and requires the proof to pass (exit 0). A failed control stops the run with exit 1. A mutant counts as killed with evidence `proof` only if two separate copies return the configured counterexample code (default 10, override with `--proof-failure-exit 1..125`). Reserve this code for counterexamples. If a build wrapper returns the same status for tool errors and counterexamples, use a wrapper that distinguishes them. A timeout, signal, unexpected status or failure to reproduce leaves the survivor in the score. A successful bounded check only covers the supplied harness and bounds.

Checks run serially with `--build-timeout` per invocation. A checkpoint retains the pre-proof verdict, so resumed analyses rerun proofs. `--report-only` never runs them. JSON summary fields include `proof_replays` (mutants attempted), `proof_kills`, `proof_inconclusive`, `proof_skipped` (excluded or unsupported rewrites) and `proof_sec`.

### Survivors That Read Out of Bounds (`sanitizer_build_cmd`)

A mutant that moves a bound on an index (`i < n` to `i <= n`) often survives because the extra element it reads goes unnoticed. Set a sanitizer build to re-run surviving out-of-bounds suspects (or every survivor with `--sanitizer-scope all`) in it:

```toml
sanitizer_build_cmd = "make -B CFLAGS='-g -fsanitize=address,undefined -fno-sanitize-recover=all' test_bin"
sanitizer_test_cmd = "./test_bin"   # default: test_cmd
sanitizer_scope = "oob-suspect"     # default: "oob-suspect"; "all" re-runs every code survivor
```

(or `--sanitizer-build-cmd` / `--sanitizer-test-cmd` / `--sanitizer-scope`). Use `--sanitizer-jobs N` (1–64, defaults to `--jobs`) to match the number of available slots. Unless `--quiet` is set (or `TMT_PROGRESS_INTERVAL_SEC=0`), periodic progress lines (`sanitizer-progress`) appear on stderr at the same interval as the main phase (default 15 s, or 5 s with `--progress`), showing completed/total counts, killed, inconclusive, running, waiting, elapsed time, and ETA. The JSON finding and text report give the reason for an inconclusive replay in `sanitizer_detail`. A retry that passes is marked flaky. After the normal evaluation, each selected survivor is rebuilt with that command in a copy of the project and tested again. A test failure is retried alone after the parallel pass. Only a second failure kills it, reported with evidence `sanitizer`. The summary counts `sanitizer_candidates`, `sanitizer_oob_suspects`, `sanitizer_replays`, `sanitizer_kills`, `sanitizer_prior_kills`, `sanitizer_inconclusive`, and `sanitizer_skipped` along with `sanitizer_scope`. The JSON summary records the wall time in `phases.sanitizer_sec`. Text reports show the sanitizer scope and suspect/survivor breakdown on the `sanitizer build` line and the wall time on the `time:` line; Markdown reports include them on the sanitizer summary row; unless `--quiet` is set, stderr reports them together too.

- Before any mutant (also when resuming from a checkpoint), the unmutated project is built and tested the same way. If that fails, the run stops with exit 1, since a failure would not be the mutant's.
- Each survivor runs the full sanitizer test command, even when ordinary probe replays use `--test-files`. A sanitizer build or test command can take different paths. Set `sanitizer_test_cmd` to a dedicated sanitizer suite if that suite provides the coverage you need.
- ASan tracks the bounds of allocator-visible allocations. An access past an array carved out of an arena or pool can remain within the backing allocation and go undetected. A custom allocator can expose the logical boundaries by poisoning redzones and unpoisoning live regions for ASan.
- The copy starts from the project's own build outputs, so the command has to rebuild what the sanitizer must instrument (`make -B`, or a separate build directory).
- The unmutated sanitizer test uses `--baseline-timeout` (default 120 seconds). Override it separately with `--sanitizer-baseline-timeout <SEC>` or `sanitizer_baseline_timeout` in `tmt.toml`; zero disables the limit. Unless `--quiet` is set, stderr names the effective limit and its source before the sanitizer build. The survivor tests get 5 seconds plus 5 times the measured duration of the unmutated sanitizer test, excluding the build. An explicit positive `--timeout` keeps the existing survivor limit of three times the per-mutant timeout (minimum 15 seconds). A timeout, or a build that fails, keeps the mutant a survivor (counted in `sanitizer_inconclusive`).
- `comparison-margin` survivors (`i < n + 1`) are rebuilt in a form that does what their probe does: a GNU statement expression (under `__extension__`) that keeps the original result where `n + 1` or `n - 1` would leave the type, so the sanitizer never kills them on an overflow the probe avoids.
- By default (`--sanitizer-scope oob-suspect`), only survivors flagged as out-of-bounds suspects are re-run (use `--sanitizer-scope all` to re-run every code survivor). When no candidate mutant matches the selected scope or can be re-run, the sanitizer baseline build is skipped. Any survivor not re-run carries `"sanitizer": "skipped"` and `sanitizer_skip_reason` in JSON, and a note in the text report: outside the selected scope, its source is left out of the copy, its text or replacement is too long for the record, the rewrite is refused, or it is a margin mutant whose expression holds a comment, spans several lines or is too long for that form. The summary counts them in `sanitizer_skipped`, and the text and Markdown reports include the counts.
- Sanitizer kills are written to the checkpoint. A checkpoint is only reused with the same sanitizer commands and sanitizer scope.

Survivors that move a bound on something named like an index or a length (`i`, `idx`, `len`, `n_items`, `buf->size`, `sizeof ...`) are flagged as out-of-bounds suspects (`out_of_bounds_suspect` in JSON, a note in the text and Markdown reports). Without a sanitizer run, the note suggests one.

### Suppressing Equivalent Mutants (`tmt:ignore`)

Put `// tmt:ignore <reason>` or `/* tmt:ignore <reason> */` at the end of a line, or on a line of its own directly above the code. A directive at the end of a line covers every expression on that line, including one that continues over several lines; a directive on its own line covers the expressions on the next line. Without brackets it ignores every mutant there. When a line holds several mutants, narrow the directive by rule, by the 1-based column shown in the report, or by the replacement text:

```c
  return a < 5 && b <= 7; // tmt:ignore[integer-threshold@19] b <= 8 cannot happen here
  return i < n;           // tmt:ignore[comparison-margin:i < ((int)(n) - 1)] n is never 0 here
```

- `[rule1,rule2]` ignores only mutants of those rules (`integer-threshold`, `logical-operand`, ... as shown in the report). Names match whole.
- `rule@col` limits an entry to the expression at that column, and `*@col` ignores every rule there.
- `rule:replacement` limits an entry to the mutant with that replacement, copied from the report's `replacement` (blanks do not matter), for a site with two mutants of one rule. It combines with a column as `rule@col:replacement`. Write literal commas, closing brackets and backslashes as `\,`, `\]` and `\\`. Example: `// tmt:ignore[comparison-boundary:cmp(a[i\]\, k) <= 0] equivalent`.
- An entry with an unknown rule or a malformed column ignores nothing.
- Only the first `tmt:ignore` of a comment counts, so a reason may mention the tag. Text in string literals is no comment. A block comment over several lines counts on each of them, and one that ends on a line of its own covers the next line.

Each mutant is matched on its own: it is ignored when some entry of a directive covering its expression names its rule (and, if given, its column and replacement). A directive does not ignore a site; one expression usually has mutants of several rules (`prec <= 17` has `comparison-boundary`, `comparison-negation`, `integer-threshold` and `comparison-margin` mutants), and an entry naming one rule leaves the others. A surviving mutant that a directive covers without naming is reported with `ignore_unmatched` (text: a note with the entries that would name it).

Ignored mutants are reported as `ignored` with the reason of the directive that covers them, and are left out of the score.

### Code That Sends Signals

A mutant of code that calls `kill` can signal the wrong processes: one that negates "is this process ours?" has ended every program of a logged-in user. Process groups, sessions and separate working copies do not prevent that.

`analyze` therefore does not run the mutants of a file that sends signals. They are reported as `ignored`, with the call in `detail`, are left out of the score, and stderr names each such file, also with `--quiet`. The whole file is held back, not only the line of the call: the condition whose mutant did the damage stood in a function that calls nothing. When every mutant left to judge is in such files, nothing would be tested, so the run exits 1 instead of 0; leave the files out with `--exclude`. `list` marks the mutants the same way.

`--allow-signal-code` runs them. Pass it only in a VM, or in a container with its own PID namespace. It is an option of the command line only: a `tmt.toml` that comes with the project cannot set it.

A file sends signals when its text calls, or takes the address of, `kill`, `killpg`, `raise`, `gsignal`, `tkill`, `tgkill`, `pthread_kill`, `sigqueue`, `pthread_sigqueue`, `pidfd_send_signal`, `rt_sigqueueinfo` or `rt_tgsigqueueinfo`, or names the number of such a system call (`SYS_kill`, `__NR_tgkill`). For a `pr-revert` mutant the older text it puts back is checked too. A file that cannot be read counts as one that sends signals. The check has limits:

- It reads the text of that file alone. A file that passes a PID to a function of another file, or uses a macro or inline function of a header, is not held back. Leave such files out, or run them in a VM too.
- It does not see `system("kill ...")` or a function looked up with `dlsym`.
- It does not see a name pasted together (`ki##ll`) or given to a symbol by an `asm` label.
- When in doubt it holds the file back: a function, variable or constant of your own with one of these names (`raise(...)`, `int kill = 9; use(kill);`) counts, and so does a declaration that starts with a type of a header (`pid_t kill(int, int);`). So does a name of another scope (`other::kill(...)`), as a `using ::kill;` there makes it the function. A member (`p->kill`) and a declaration that starts with a keyword (`int kill(int, int);`, `void Foo::kill()`) do not.

The text is checked when the run begins and once more as `$CC` compiles it. For a mutant rebuilt from source it is checked in the copy of the project before the build, by the compiler wrapper just before each compile of that file, and after the build, so that a build or a test that writes the file does not get around it. A mutant refused there is `ignored` like the others.

The wrapper records every source it instruments, also those that send no signals. A mutant whose record is missing, cut short or damaged counts as one in code that sends signals. An old text that `git show` cannot deliver does too; a file that the old revision does not have (the change added it) has no old text to check.

Two gaps stay in these repeated checks. The check and the compiler each read the file, so a program that writes it between the two is not seen. Neither is a build step that compiles the file with another compiler than `$CC` and puts the old text back before it ends.

With `--shard`, every shard exits 1 when all selected mutants are in such files, also a shard that has none of them. `--report-only` runs no mutant, so it shows them as `ignored` and exits 0. A later run in a VM with `--allow-signal-code --candidates-from <REPORT>` judges the mutants a report held back; without `--allow-signal-code`, stderr tells how many stay held back.

### When tmtc Itself Is Killed

On `SIGHUP`, `SIGINT`, `SIGQUIT`, and `SIGTERM` tmtc stops the commands it runs and cleans up instrumented outputs. After `SIGKILL` (an out-of-memory kill, or a CI job cut off) it cannot, and a build or test goes on until it ends. Where that matters, run tmtc in something that ends as a whole, such as a container, or a systemd service on Linux:

```sh
systemd-run --user --wait --pipe --collect --same-dir -E PATH="$PATH" tmtc analyze ...
```

The service's default `KillMode=control-group` stops whatever is left once tmtc has ended. A scope (`systemd-run --scope`) does not: it lives on until its last process ends. A service does not inherit your environment, so pass the variables the build needs with `-E`.

### Temporary Files (`TMPDIR`)

Every build and test command tmtc runs gets `TMPDIR=<TMPDIR>/tmt.XXXXXX` (an absolute path under the inherited `TMPDIR`, or `/tmp`), removed with all it holds when the command ends. A test that a mutant makes fail or crash before its own cleanup no longer leaves files behind. Removal does not follow links or enter other file systems or mounts; when something still writes there after the command ended, the run ends with a warning naming the directory. When the inherited `TMPDIR` is the project or lies inside it, the commands' own directories go to a directory of the run's own under `<project>/.tmt-c-work/tmp` instead (removed after the run; a `.tmt-c-work` that is a link is refused), which build copies leave out; whatever the project keeps under its `TMPDIR` is copied as usual. A relative `TMPDIR` is passed on as the absolute path it names, since commands run in other directories than tmtc.

- `--shared-tmpdir` (`isolate_tmpdir = false` in `tmt.toml`) keeps the inherited `TMPDIR`, for a build and tests that share files through it, or tests that bind Unix sockets under a long `TMPDIR` (the suffix adds 11 bytes to a socket path's 104-byte limit). The mode is part of the checkpoint fingerprint. When the shared directory is inside the project, evaluation batches that rebuild sources and sanitizer replays use one worker so copies cannot race with temporary file removal. To keep parallelism, use the default private directories or set `TMPDIR` outside the project.
- A command that moves its `TMPDIR` away and puts another directory at that name keeps the new one: only the directory tmtc made is removed. The check and the removal are separate steps, so a directory swapped in by a background process at that very moment is not protected.
- A test that writes to a fixed path such as `/tmp/name-XXXXXX` is not covered. After the run, entries the user owns that appeared in `TMPDIR` or `/tmp` and are still there are named on stderr (not with `--quiet`). Any program running at the same time may have made them (tmtc cannot tell which); tmtc's own files, such as its project lock, are left out.

### Checks on Kills

A failing test counts as a kill, but the mutant need not be what made it fail. Before a run ends, tmtc checks for two other causes:

- **Something an earlier trial left behind** (a data file, a server on a port) fails every test after it. After the last mutant the unmutated test command runs once more, or each `--test-file-cmd` file that killed a mutant. If it fails, the kills since it last passed become `unstable` and the run exits 3. Make the test command clean up before it starts. A `--source-only` run with `--clone-exclude` has no such last run, since the project itself may not pass its tests.
- **Trials side by side** (`-j N`) can disturb each other through a port, a lock or a fixed path. Build copies have directories of their own but share all of these, so kills by probes and by source rebuilds are both judged again, one at a time: all of them when there are at most 8, otherwise an evenly spread sample of at least 8 of each kind. When one of the sample does not repeat, all the others are judged again too, and the serial verdicts count. When the tests write files in the project, every kill by a probe is judged again at once. A sample can miss a rare disturbance: stderr says how many kills were judged by the parallel run only (not with `--quiet`). Use `--jobs 1` to have every mutant judged alone.

With `--checkpoint`, a kill is saved only after these checks. An interrupted run therefore keeps its survivors and judges most of its kills again when it resumes, instead of taking over kills nothing confirmed.

### One Run per Project at a Time

Two `analyze` runs in one tree rebuild the same outputs and run the same programs, so each spoils the other's traces and nearly every mutant ends incomplete. A run therefore takes a lock on the project (a file `/tmp/tmt-c-lock-<uid>-<hash>` named by the project's real path, removed when the run ends), and a second run in the same project stops at once with exit 1, naming the first one's pid. Run them one after the other, or each in a worktree of its own. `--allow-concurrent-runs` takes no lock, for runs whose builds write different outputs and whose tests do not share files (`--report-only` builds and tests too, so it takes the lock like any run). Builds or tests started outside tmtc are not covered: a baseline whose trace is incomplete says to check for them. Nor is the removal of instrumented outputs: a plain build (an IDE, `make` in another terminal) that rewrites an output in the moment between tmtc checking it and removing it loses that output.

### Report, Profile and Timeout Options

- `--format text|json|jsonl|sarif|markdown|html` chooses the report on stdout. Without it, a terminal gets text and a pipe gets JSON; with `--markdown-summary` it is Markdown either way. `--out` writes the report to a file instead (`--format`, or text; Markdown with `--markdown-summary`), and `--json-out`, `--jsonl-out`, `--sarif-out`, `--markdown-out` and `--html-out` write that format to a file as well.
- `--progress` prints progress to stderr every 5 seconds instead of 15 (`TMT_PROGRESS_INTERVAL_SEC` sets the interval). `--quiet` prints none. Progress continues when redirected, including with JSON output. Set `TMT_PROGRESS_INTERVAL_SEC=0` to disable periodic messages. During setup, lines such as `[tmtc] setup test-files 3/10 completed elapsed=15.02s` show the stage, completed commands and time since that stage began. Baseline builds, test files, full tests and copy or sanitizer checks use these periodic messages without printing command text, environment values or test output. The baseline build may be incremental, so the initial source replay message shows measured baseline times without predicting an upper bound. After a source replay finishes, periodic progress shows the average elapsed, build and test seconds per replay over the last eight completions (or fewer so far). Elapsed time includes copying and cleanup. Phases skipped by a replay count as zero. The source ETA multiplies mean elapsed time by the remaining batches, rounding up for the worker count. It includes in-flight replays as full tasks and excludes probes, audits and sanitizer reruns. Different files and build costs can change the estimate. A newly evaluated source replay that times out names the affected phase and its limit in the JSON finding's `detail` field (`--build-timeout` or `--timeout`). Checkpoints retain verdicts but omit this detail.
- `--mutators targeted|logic|full|conventional|source-only` (`profile = "..."` in `tmt.toml`) chooses the mutants. `targeted` (the default) makes these mutants, usually switched at run time in one instrumented build. A switched mutant costs one test run and no compile, and one that no test reaches costs nothing (`unreached`):
  - comparisons: boundaries, negations (`p == NULL` and `p != NULL`, `rc == 0` and `rc != 0`), literal thresholds and margins on a variable bound;
  - `logical-op` and `logical-operand`: `&&` and `||` swap, or keep one operand. The right operand runs only where the source, or the mutant, would run it;
  - `unary-op`: `!x` becomes `!!x`;
  - `condition-negate`: a condition that is a plain value (`if (p)`, `while (n)`, `if (is_open(f))`); one that is a comparison, `&&`, `||` or `!` has the mutants above;
  - `guard-outcome`: `if (bad) return ...;` (also `break`, `continue` and `goto`, alone or at the end of a block, without an `else`) tests its condition and goes on;
  - `arithmetic-op`: `+` and `-` swap, `*` and `/` swap, `%` becomes `*`. The default profile skips pointer arithmetic, integer addition or subtraction of zero, multiplication or division by one or signed minus one, and integer multiplication by zero. Floating addition and subtraction of zero can change the sign of zero, and `x / 0.0` in place of `x * 0.0` is infinite. Integer probes evaluate the left operand first, which can affect code that depends on an unspecified evaluation order. A divisor that is zero at run time behaves as it does in the rebuilt source.

  For comparisons only, as before, pass `--rule comparison-boundary --rule comparison-negation --rule integer-threshold --rule comparison-margin`, or leave out single rules with `--exclude-rule`. The ids of the comparison mutants are the same either way. Both options also accept the quoted pattern `'comparison-*'` for the three names beginning with `comparison-`. Add `--rule integer-threshold` separately for literal thresholds. The compiler wrapper omits probes used only by excluded rules.

  When a probe would change the program, tmtc judges the mutant by rebuilding the source. The summary on stderr counts selected mutants by reason. Floating-point arithmetic (`floating-point`) stays in the source so the compiler can fuse operations and only the selected operation raises floating-point exceptions. Other reasons include `const-expr` (constant evaluation, a `constexpr` function, the condition of `if constexpr` or an argument of `__builtin_constant_p`), `operand-type` (wide integers, vectors, C++ classes, enums or template operands), `wide-bit-field`, `temporary-lifetime` (compound literals or temporaries, also those bound to an rvalue reference) and `signed-wrap` (signed arithmetic compiled with `-fwrapv` or `-fno-strict-overflow`). For C++ operands with custom operators, truth conversions use `?:` to preserve the contextual conversion to `bool`.

  The wrapper reserves the first 32,768 slots for all probe kinds and leaves the remaining slots up to 98,304 for comparisons and logical operators. A translation unit whose probes exceed a limit falls back to rebuilding the affected mutants (`probe-slots`). If the compiler rejects the probes (`probe-not-compiled`), the wrapper retries with comparisons and logical operators, then comparisons alone, then without probes (a comparison in a function that a macro makes `constexpr`). Margins on a variable bound that lose their probe this way, or have none because of `const-expr`, are rebuilt too; one on an expression too long to rebuild is `non-viable`. Headers always use rebuilds. With only `--test-file-cmd`, mutants that need `--test-cmd` for a rebuild are marked `non-viable` with the reason in `detail`.

  `logic` is `targeted` without the literal threshold and margin rules (`integer-threshold`, `comparison-margin`), for code full of size and overflow guards whose thresholds no test reaches. `full` (`--full`) and `conventional` (`--conventional`) add the other rules `--list-rules` shows. `--source-only` (`source_only = true` in `tmt.toml`) judges every mutant by rebuilding its source instead of probing; alone it selects the `full` rule set, and combined with `--mutators <PROFILE>` (in either order) it runs that profile's rules in source-only mode. What they add to `targeted` has no probe and is judged by rebuilding the source, one build per mutant. The rules in full:
  - `arithmetic-op`: `+` and `-` swap, `*` and `/` swap, `%` becomes `*` (not on floating values); `+` and `-` also lose their right operand (`len + 1` becomes `len`, not in `targeted` and `logic`; also `x + 0`, whose type can differ from that of `x`). A pointer on the right of `+` or `-` keeps its operator. The operator is swapped where it is written (`a + b` becomes `a - b`; comments and line breaks stay), with a blank where it would touch another operator (`a+-b` becomes `a - -b`).
  - `bitwise-op`: `&` and `|` swap, `^` becomes `|` (written grouped as the original, `((a) | (b))`, since their precedences differ), `<<` and `>>` swap (in place).
  - `unary-op`: `-x` and `~x` become `x`, `!x` becomes `!!x`.
  - `condition-const` and `condition-negate`: the condition of `if`, `while`, `do`, `?:` and a `for` with all three clauses written becomes `1`, `0` and `!(...)`; a constant condition (`while (1)`) gets no mutant that writes the value it has (a condition with an effect, `(log(), 1)`, or wider than 64 bits counts as no constant). A condition that declares a variable (C++) is left.
  - `return-value`: a returned integer, floating value or pointer becomes `0` (a returned zero, such as `0U`, `(0)` or `0.0`, becomes `1`; a returned null pointer, such as `(void *)0`, is left). Direct `<stdbool.h>` `true` and `false` return literals flip between `true` and `false`.
  - `statement-remove`: a call, assignment or increment that stands as a statement of a block, or one cast to `void`, becomes `(void)0` (not the last statement of a GNU statement expression, which is its value).
  - `compound-assign`: `+=` and `-=` swap, `*=` and `/=` swap, `%=` becomes `*=`, `&=` and `|=` swap, `^=` becomes `|=`, `<<=` and `>>=` swap.
  - `memcpy-length`: reduce a positive `memcpy` length by one byte, keeping zero at zero and evaluating the original length once. This source mutation uses a GNU statement expression supported by Clang and GCC.
  - `macro-swap`: replace a call to a function-like macro defined in the same file with another active function-like macro of the same arity defined earlier in that file (up to 8 candidates per call; `full` profile only).
  - `inc-dec`: `++` and `--` swap (written apart from a `-` or `+` next to them: `-++i` becomes `- --i`). In `a[i++]++` the outer and the inner one are two sites.
  - `loop-control`: `break` and `continue` swap; the `break` of a `switch` in no loop is left (`continue` would not compile), and so is one a macro writes.
  Direct `true` and `false` arguments can be flipped by `condition-negate` with `--full`, and direct `return true` / `return false` by `return-value`. Standalone field assignments ending in these literals can be removed. In `list`, candidates skipped because of macro expansion are also summarized per line (`scan.macro_generated_lines` in JSON, and a `macro-generated (not mutated):` line in text output). Apart from these boolean tokens and `macro-swap`, no mutant is made where the expression's text holds a macro expansion (a macro's body or argument, or a built-in one such as `__COUNTER__` or `__LINE__`), where the expression calls `__builtin_COLUMN()` or, over lines, `__builtin_LINE()`, where its text holds a character the report would not keep (a control or bidirectional character in a string), over a preprocessor line (`#`, `%:` or `??=`), or outside a run-time expression of a statement: enum values, `case` labels, `sizeof`, initializers at file scope and of `static` or `extern` variables, array sizes and other parts of a declaration's or a parameter's type, initializer lists (designators), the types of casts and compound literals, member declarations (bit-field widths) and `_Generic`'s controlling expression. The occurrences of these rules are counted apart from those of the comparison and logical rules, and alike in every profile, so a mutant has the same id in `targeted` and in `--full`. Before 0.5.0 only `loop-control` of these made mutants; the others were listed but made none.
- `--rule <RULE>` keeps only the mutants of that rule and `--exclude-rule <RULE>` leaves them out (each repeatable, up to 16; names as `--list-rules` prints them, an unknown name is an error).
- A survivor that guards against a limit near a type's maximum (an uppercase name holding `MAX`, such as `SIZE_MAX` or `ARENA_MAX_BYTES`, or an integer literal of 2^31 or more, outside comments and string literals) is flagged `limit_guard_suspect` in JSON, with a note in the text and Markdown reports: only an input at that limit tells it apart. Leave such lines out with `tmt:ignore[rule]`; `--mutators logic` leaves out the integer-threshold and comparison-margin ones (not comparison-boundary).
- `--timeout <SEC>` sets the per-mutant timeout (minimum 5 seconds, default 5 seconds plus five times the baseline test time). For selective probe replays, each selected file has its own limit of 5 seconds plus five times its baseline duration, including on rechecks. Use `--timeout` to give all commands the same fixed limit. While probes run, periodic progress shows the mutant ID and elapsed time/limit of the longest-running active probe command. Use `--progress` to see each file’s limit as it starts. When a baseline test takes more than 60 seconds, stderr prints one line showing the resulting mutant `--timeout` and `--baseline-timeout` limits and their sources (unless `--quiet`). `--timeout-as-killed` counts a mutant that timed out after its run diverged from the baseline or reached the mutated code as killed.
- `--test-killed-exit <CODES>` (`test_killed_exit` in `tmt.toml`) restricts kills to the listed non-zero test exit codes (1–125, comma-separated or repeatable); any other non-zero exit status or signal termination is recorded as `error` instead of `killed`. `--test-error-exit <CODES>` (`test_error_exit`) is the inverse: the listed exit codes (1–125) are recorded as `error` while other non-zero exits and signals remain `killed`. The two options cannot be combined. With `--source-only` and `--clone-exclude`, when mutants will be rebuilt in a build copy, the unmutated build and test run once in the build copy instead of running twice (in the project directory and again in the copy).
- `--verify-survivors` replays every survivor through its probe, also those `--deterministic` would report from the baseline's values without running them.
- `--list-rules` prints the mutation rules; `explain <ID|FILE:LINE> --from <REPORT>` prints the first matching finding in a JSON or JSONL report. Use an exact ID, a project-relative location such as `src/elig.c:5`, or a file name as recorded in the report. Omit `--from` to read standard input.
- `--parse-arg` takes up to 256 values of up to 255 bytes each. When libclang could not parse some target files cleanly, `analyze` and `list` end with a warning on stderr suggesting `--parse-arg -I<dir>` / `-D<name>`. Since `tmt.toml` comes with the project, arguments that could make libclang write a file, load code or read more arguments are refused with exit 1, in `parse_arg` as well: dependency and output options (`-MD`, `-MF`, `-MJ`, `-o`, `-save-temps`), module cache paths, plugins, `-Xclang`, `-mllvm`, `--config`, and response files (`@file`). `-Xpreprocessor` and `-Wp,` take only `-D`, `-U` and `-I` (and `-Xpreprocessor -fopenmp`).

### Other Options

- An option that takes a value accepts it in the same word after `=`, as in `--parse-arg=-Iinclude` or `--format=json`; the value runs from the first `=` to the end of the word, so it may hold another `=`; each option then checks the value as it does in the two-word form (`--include=-x` is refused like `--include -x`). An option that takes none, such as `--full=1`, is an error, as is any one-letter form with `=`.
- `--config <FILE>` reads that file instead of looking for `tmt.toml`, `.tmt.toml` or `.config/tmt.toml` in `--dir`; `--no-config` reads none. Command-line options override the file. tmtc reads the keys at the top level and in a `[c]` section, where an unknown key is an error. The sections of the other TMT tools (`[rust]`, `[go]`, `[kotlin]`, `[swift]`, `[python]`, `[ts]`, `[fstar]`, and their subsections) are skipped, so one file can serve several tools. Any other section, a subsection of `[c]` among them, is an error (exit 1), and so is a header TOML does not allow (`[rust.]`, `[go..build]`). A quoted name is the same section (`["c"]` is `[c]`).
- `--work-dir <DIR>` keeps the work directory (traces, instrumented sources, copies) there instead of a temporary one that is removed. `-j` / `--jobs <N|auto>` judges N mutants at once (`auto`: one per CPU, up to 32). The compact form `-j2` also works.
- `--network none` (`network = "none"` in `tmt.toml`) lets builds and tests reach the loopback addresses only. On Linux they run in a network namespace of their own (this needs unprivileged user namespaces; without them the run stops). On macOS (`sandbox-exec`) they may also connect to UNIX sockets below the directory the command runs in (the project or its copy), `TMPDIR`, `/tmp` (`/private/tmp`, except launchd's sockets there), `/private/var/tmp` and `/private/var/folders`, so a daemon that listens in one of these can be reached. It is no substitute for a VM or container with untrusted code.
- `--since <REV>` mutates only lines changed since that git revision. It cannot be combined with `--lines`. To run just the revert mutants, use `--since HEAD^ --undo-changes --rule pr-revert`. When `--dir` names a subdirectory of a Git repository, paths are relative to that directory. With `--undo-changes`, each changed C file also gets a mutant that reverts it, reported as `untested-change` when no test fails.
- `--test-files <GLOB>` names the test files `--test-file-cmd` runs one at a time; a mutant runs only the files whose baseline reached it.
- During mutant tests, `TMT_MUTANT_FN`, `TMT_MUTANT_FILE`, `TMT_MUTANT_LINE` and `TMT_MUTANT_ID` give the report's `fn`, `file`, decimal `line` and `id`. This applies to source replay and instrumented tests, including `--test-file-cmd`. Builds, baselines and unmutated controls run with all four unset, even if inherited. Run the full test when the function is empty or unknown, and only narrow tests when the selection covers every affected caller.
- `--candidate <ID-PREFIX>` selects IDs starting with that prefix (1–16 characters). Repeat it to select the union. Overlapping prefixes select a mutant once. `--candidates-from <FILE>` adds the IDs of a file; see [Judging the Rest with Another Suite](#judging-the-rest-with-another-suite). Both apply to `analyze` only.
- `--include-headers` also collects headers for source mutants when no `--include` or `--lines` names them.
- `--verify-unreached` rebuilds from source every mutant of a source compiled into several programs; `--audit <N>` rebuilds up to N probe-judged mutants from source and reports a disagreement (exit 3) when the verdicts differ. `--report-only` builds and runs the baseline. With `--test-files` it runs only the matching files through `--test-file-cmd`; an empty match fails. Without a file selection it runs `--test-cmd`. A successful diagnostic reports `evaluation: "baseline-only"` and `baseline_passed: true` in JSON and JSONL. Pending mutants count as unevaluated. In a regular campaign a full baseline also runs when source replay or an audit needs the full suite.
- `--baseline-timeout <SEC>` (default 120, 0 for none, `baseline_timeout` in `tmt.toml`) limits each baseline test run, `--build-timeout <SEC>` (default 300, `build_timeout`) the baseline build and each source rebuild (a rebuild that runs past it, or that a signal stops, is an `error`, which leaves the run incomplete, not a `non-viable` mutant; under `make`, the signal is read from the messages of `make` and the compiler drivers, such as `Killed` or `failed due to signal`, anywhere in the build's output or its standard output, or messages such as `Abort trap: 6`, or from an exit status of 129, 130, 134, 137, 139 or 143 (a compiler that crashed is no mutant that fails to compile either); the rebuild runs with `LC_MESSAGES=C` so that they are in English), and `--kill-grace <SEC>` (default 2, `kill_grace`) is how long a command has after `SIGTERM` before `SIGKILL`. Both go to the command's process group and to everything below it, also in other process groups. What is in another group gets `SIGTERM` once the process that put it there is gone: until then that one may stop it itself, as a nested tmtc does. The grace is one for the whole stop: what starts during it has the rest. This is best effort: a process that leaves both the group and its parent (a daemon) can escape, and a tmtc that is itself killed with `SIGKILL` stops nothing. Programs that a command leaves running after it ends by itself, or crashes, are not stopped; those of one that something else stopped (`SIGTERM`, `SIGKILL`, `SIGINT` or `SIGHUP`) are. A baseline that runs past its limit says which limit and how to raise it, with the load average at that moment; on a loaded machine the tests take longer than they do alone. When the load average is above the number of CPUs at the start, stderr says so with the baseline's limit, or that it has none (not with `--quiet`). The limits do not grow with the load: a run that takes twice as long without saying why would hide the cause. The JSON summary's `phases` gives where the time went (`setup_sec`: everything before the first mutant, which includes `baseline_build_sec` and `baseline_test_sec`, the test files and the whole suite when both run; `mutants_sec`, 0 when none ran; `sanitizer_sec`), and the text report a `time:` line. Several target files in one invocation share the copies and the baseline.
- `--fail-on-gaps` (the default) exits 2 when a complete run leaves unsuppressed gaps; `--no-fail-on-gaps` exits 0 then. The last one given counts. Neither changes the report, nor the other exit codes: an error is still 1, an incomplete run 3, and a score below `--min-score` 2.
- `baseline --out <FILE>` records the current gaps for later runs with `--baseline <FILE>`. It is `analyze --write-baseline <FILE>` with `--no-fail-on-gaps` as the default (`--fail-on-gaps` gives exit 2 back), takes the options of `analyze` and prints its report, and merges into an existing baseline unless `--replace-baseline` is given. An incomplete run writes nothing and exits 1, as with `--write-baseline`. It cannot be combined with `--baseline`, `--write-baseline`, `--report-only` or `--list`.
- Two options that would write one file (`--out`, `--json-out`, `--jsonl-out`, `--sarif-out`, `--markdown-out`, `--html-out`, `--emit-todos`, `--checkpoint`, `--write-baseline`, `baseline --out`), or write the one `--baseline` reads, are an error (exit 1) before the build, also when the paths differ but lead to one file (`./`, `..`, links, letter case on macOS). Only `--baseline f --write-baseline f` may name one file. A path that is missing, empty (`--out=`), longer than 511 bytes, or starts with `-` is an error too: `--out --format=json` and `--out -j2` do not write a file of that name. Write `./-name` for a file whose name starts with `-`.
- The outputs are compared again after the baseline build and tests, and just before the baseline and the reports are written, as a build can link one to another. If two have become one file by then, the run exits 1 and does not write them; when that shows only at the end, the report goes to stdout.
- `--min-score <PCT>` (`min_score` in `tmt.toml`) takes a finite percentage from 0 through 100, including fractions. Omit it to disable the score threshold. Invalid values stop the run with exit 1. When `PCT > 0` and all mutants are `unreached`, the run fails the threshold with exit 2.
- `--replace-baseline` makes `--write-baseline` replace the file instead of merging into it; both refuse non-baseline or unreadable existing files without modifying them (legacy BLV1 files remain replaceable with `--replace-baseline`). A run that judged no mutant does not write a baseline and exits 1, so it cannot empty the file: one with `--report-only`, or one whose mutants were held back as code that sends signals, reached by no test or non-viable. Only when `tmt:ignore` directives cover every mutant of the run is a baseline written without a judged one: it is empty with `--replace-baseline`, and keeps the existing entries without it. `--fail-on-parse-error` makes partial libclang scans exit 1 after writing the report. `--no-test-files` clears the selection inherited by `--test-cmd`. `--fail-on-empty` exits 1 when there is no mutant and skips the baseline test unless running `--report-only`, `--require-reached` when none was reached.
- `--trial-stderr` includes a short sanitized stderr tail in `detail` for failed probe trials and source test kills. It can expose sensitive data. The exit status and signal describe the test command shell. A shell may report a child signal as an ordinary nonzero exit. Unstable comparisons always report exit status, signal and observed reach. Serial recheck diagnostics distinguish spawn failures from trace errors. With `--trial-stderr`, the tail is labeled `control stderr` or `recheck stderr` and gives priority to stderr from a failed control. For a baseline with zero trace starts, check that test runners pass `TMT_C_TRACE_DIR` and `TMT_C_MUTANT` to instrumented children.
- `--show-killed`, `--show-unreached` and `--show-non-viable` list those mutants in the text report too, and `-v` / `--verbose` the survivors `--baseline` hides. `--list` is the `list` subcommand. The one-letter forms are `-h` (`--help`), `-q` (`--quiet`), `-j` (`--jobs`) and `-v` (`--verbose`).
- `--no-weakened-tests`, `--audit-ignores`, `--timeout-recheck`, `--after-abnormal-exit`, `--after-failed-trial`, `--skip-killed-from`, `--sample-prior-killed` and `--ignore-likely-equivalent` come from the other TMT tools. tmtc accepts them and changes nothing, and says so on stderr.

### Linking instrumented objects with a different runtime

Use a fresh, absolute work directory per build. Run `tmt-cc -c` for each C file and use the real compiler for the final link. Compile-only invocations do not link the bundled runtime. For an installed package:

```sh
export TMT_PROJECT_ROOT="$PWD" TMT_WORK_DIR="$(mktemp -d)"
export TMT_RUNTIME_DIR="$(dirname "$(command -v tmt-cc)")/../share/targeted-mutation-c/runtime"
export TMT_REAL_CC=clang TMT_EXPORT_MUTANTS=1
printf 'I\texample.c\n' > "$TMT_WORK_DIR/targets"
export TMT_TARGETS_FILE="$TMT_WORK_DIR/targets"
tmt-cc -c example.c -o example.o
cat "$TMT_WORK_DIR"/objs/*.sites.jsonl
```

The optional target file accepts one tab-separated record per line. Use `I` or `E` followed by an include or exclude pattern, `P` followed by one parser argument, or `L` followed by first line, last line and relative path. `TMT_PROFILE` defaults to 0 (targeted), with 1 for full. `TMT_BUILD_ID` may specify a nonzero hexadecimal build ID shared by the objects.

`TMT_EXPORT_MUTANTS=1` writes a JSON line per mutation beside the object's `.sites.tsv`. Require a successful compile, a fresh export and a non-null `site_id`. Check `probe_eligible` and skip ignored mutants. The slot belongs to this build. `list` has no compiled objects and returns `site_id: null`. The remaining encoding fields are available in JSON and JSONL. For the bundled runtime, the `TMT_C_MUTANT` fields in order are ABI version 1, `build_id` (hex), `site_id`, `rule_id`, `mut_op_or_mode`, `is_signed` (1 or 0) and `param_u64` (convert this unsigned integer to 16 hex digits without rounding), separated by colons.

The tab-separated `SITE2` record has the following columns after its tag: site ID, rule, domain, operator, four byte-offset pairs (expression, operator, left operand, right operand, each end exclusive), line, column, occurrence, probe eligibility, constant RHS flag, unsigned flag, RHS constant in hex, file, function, expression, ignore specification, two format bounds, alternative text and the reason the site has no probe (`-`: none). Incompatible layout changes require a new record tag.

Implement the ABI in `tmt_c_rt.h`, including `tmt_rt_register_build`, `tmt_rt_cmp_*`, `tmt_rt_logic_mode`, `tmt_rt_mark_reached` and `tmt_rt_fast_active_site`. A runtime without `tmt_rt_truth`, `tmt_rt_mark_diverged`, `tmt_rt_arith_differs_i64` and `tmt_rt_arith_differs_u64` runs comparisons, `&&` and `||` only: leave the other rules out with `--exclude-rule`. `tmt_rt_fast_active_site` selects one slot, `TMT_RT_FAST_OFF` for original behavior, or `TMT_RT_FAST_SLOWPATH` to dispatch all probes. Keep the state stable while instrumented code runs. The bundled runtime reads the selection at startup. Incompatible probe changes require a new `TMT_RT_ABI_VERSION`.

### Limits

- Comparisons of 128-bit integers use source rebuilds for boundary and negation mutants. Without an including compile in the current build, a standalone `.inc` scan defaults to C and reports missing declarations. Force the including source to rebuild to scan with its translation unit.
- `likely_equivalent` marks simple integer clamps whose arms appear to agree at equality, including `a < b ? upper ? b : a : upper ? a : b`. Check casts, macros and side effects before suppressing a finding. A proposed witness is a distinguishing operand value. `witness_feasibility: "unknown"` means that the tool has not established that a real input can produce it. For a local int initialized by `snprintf` immediately before a simple guard, tmtc can estimate the successful return range from a fixed ASCII format with literals, `%%` and `%s` applied to known-size, NUL-terminated character arrays. The return length excludes the terminator and includes bytes truncated by the destination. Values outside this estimate have `witness_feasibility: "outside-estimated-success-range"`. This estimate assumes successful formatting and does not rule out negative error returns. Neither hint changes the score.
- When linker tracking exceeds 262144 arguments, text reports warn and JSON reports include `link_args_limit: true`. Unused LLVM bitcode members of archives may still be treated as linked. An isolated build reporting resource exhaustion on stderr or within the first 64 MiB of build stdout (for example `Too many open files`) is incomplete.
- JSON and JSONL `timed_out` count final probe and source findings with a timeout verdict or `timeout-killed` evidence. Build timeouts remain errors. With `--timeout-as-killed`, a source test timeout counts as a kill without probe reach evidence.
- In 0.11.0, comparison IDs use the targeted profile’s numbering across profiles. Regenerate saved full, conventional and source-only IDs after logical operators or loop control statements. An old ID may now identify another occurrence. Schema 1 baselines lack profile information, so tmtc rejects their entries on read or merge. Rerun the original scope without `--baseline`, using `--write-baseline <new-file>` or `--write-baseline <old-file> --replace-baseline` to create schema 2. Start a fresh checkpoint on upgrade.
- On upgrade, regenerate baselines and exact selectors for changed logical expressions. Additional parentheses for mixed logical operators can change mutation IDs.


When you combine target paths or `--include` with `--lines`, only files matching both selections are scanned on their own. For example, `--lines src/api.h:24 src` skips standalone scans of other headers and `.inc` fragments in `src`. The preprocessor still reads files included by the selected code.

A target path names whole files: one written as a line range (`a.c:10-20`, `a.c:10`) that names no file is an error that points to `--lines a.c:10-20`, instead of a run over the whole file. `--include` and target paths take up to 256 patterns, `--exclude` 64 and `--lines` 1024 ranges; more is an error. All of them reach `tmt-cc` in an instrumented build, through a target list in the work directory (`TMT_TARGETS_FILE`) that `tmt-cc` reads for every compile. A build that changes or removes the list fails the run, since files compiled after the change may have been left out; a list the build replaced is left in place in a kept `--work-dir` (the default work directory is removed whole). `--since` stops with an error when the diff changes more than 256 C files or 1024 ranges, rather than leaving the rest out; with target paths, only changes under them count. A diff that adds no line (only deletions, or a clean tree with target paths) has nothing to mutate. `--lines` cannot be combined with `--since`. `list` honours `--since` as `analyze` does.

A mutant rebuilt from source writes its replacement where the expression starts. When the expression spans several lines, the lines after it keep their numbers, but code the replacement moves up a line reads `__LINE__` there: a written `__LINE__` or `__builtin_LINE` refuses the rebuild (the mutant is non-viable), a macro that expands to it is not seen. A mutant whose rebuild fails is `non-viable` with the build's first `error:` line in its detail. A mutant whose recorded text is not what the source holds there is refused the same way, rather than rewritten from the record. Rewrites tmtc cannot place unambiguously (a line comment continued by a backslash, two comments or literals that read the same once tabs and line breaks are spaces) are refused the same way. A signal that comes while `--write-baseline` is already writing lets the write finish (every mutant was judged by then), and the run still reports itself interrupted.

A run that stops before it can judge any mutant (a failing baseline, a failing copy check, a baseline that left no trace, a source `tmt-cc` could not instrument) says why on stderr, also with `--quiet` and a JSON report. So does a report that cannot be written (`--out` and the other report paths).

Changing the executable bits of a project input invalidates a checkpoint, even if its contents stay the same. When upgrading to 0.10.0, start a new checkpoint or use `--checkpoint-reset-on-mismatch` to discard old verdicts.

A checkpoint also depends on the environment, since a test may read any variable. Left out are those of the shell session, terminal, editor and CI job: `PWD`, `OLDPWD`, `SHLVL`, `_`, `TMPDIR`, `TERM`, `TERM_*`, `COLORTERM`, `COLUMNS`, `LINES`, `TMUX*`, `ITERM_*`, `KITTY_*`, `WEZTERM_*`, `VSCODE_*`, `SSH_*`, `DISPLAY`, `WAYLAND_DISPLAY`, `XDG_*`, `CI`, `GITHUB_*`, `RUNNER_*` and the like (`volatile_env` in `src/c/campaign.c` has the full list). If your tests behave differently depending on one of them, for example when `CI` is set, use a checkpoint of its own for each setting.

Checkpoints are written in a format whose records carry an end mark, so a record cut short by a crash is skipped. A mutant saved as `error` (a rebuild that ran out of time, a broken trace) has no verdict and is tried again when the run resumes. A checkpoint written by 0.3.0 or earlier does not match (exit 1 with a fingerprint mismatch); `--checkpoint-reset-on-mismatch` starts it again. The checkpoint must be a regular file with one name: tmtc neither writes through a link nor empties a file that has another name or does not read as a checkpoint (header lines with a fingerprint of the form tmtc writes and record lines only; that is a mismatch). A file holding nothing but the first bytes of the run's own header is taken for a header cut short by a crash and written again; do not point `--checkpoint` at a file the build or tests write. A reset empties the file in place under the lock that appends take, so two runs on one checkpoint do not lose each other's records; Ctrl-C while waiting for that lock ends the run as interrupted (130).

A compare or logical operator that a macro writes in part is not a site when the text written there is another expression (`#define EITHER b || c` makes `a || EITHER` read `(a || b) || c`). The static archives a link takes are found in the `-L` directories of the command, then those of `LIBRARY_PATH` (an empty entry is the working directory), then those given to the linker (`-Wl,-L`), as the compiler driver passes them on; `-static` and `-static-pie` take archives only. In a `-c` of several sources, each target is compiled on its own to the object the compiler would write (`foo.c` to `foo.o`), with the `-x` that applies to it and its dependency file (`-MD` or `-MMD`, `-MP`); the other sources keep the rest of the command. A dependency file of an instrumented compile names the original source (escaped as Make reads it) and leaves out the runtime header, so the next plain build does not depend on where tmtc is installed. Archives and objects named in a response file the linker reads (`-Wl,@file`) are found too, and an instrumented program a failing command still wrote (a launcher that links and then fails) is removed at the end. GNU `a ?: b` keeps one site for its condition. A universal compile (`-arch arm64 -arch x86_64`) is parsed for its first architecture; every slice is built from the same instrumented text, and an archive that holds the slices apart (`libtool -static`) is matched slice by slice. The standard output of a source rebuild goes to a file that is removed at once and emptied after it is read; a program the build leaves running that keeps writing to it uses disk space until it exits.
## Exit Codes

| Code | Meaning |
|---|---|
| `0` | Complete run with zero unsuppressed gaps, or with gaps under `--no-fail-on-gaps` or `baseline` (or `list` / `explain` / `--version` / `--help`) |
| `1` | CLI/config error, baseline build/test failure, no mutation site because a target failed to parse, every mutant to judge in [code that sends signals](#code-that-sends-signals), or `--fail-on-empty` / `--require-reached` / `--fail-on-parse-error` failure |
| `2` | Complete run (`incomplete == 0`) with unsuppressed gaps (unless `--no-fail-on-gaps`) or score below `--min-score` |
| `3` | Incomplete run (`incomplete > 0`: trace integrity error, failed instrumented compile, all mutants `non-viable`, copy check failure, a build in a copy that writes outside it, unmutated tests that fail after the mutants, `--candidates-from` IDs that match no mutant, timeout, unstable, audit disagreement) |
| `129` / `130` / `131` / `143` | Interrupted by `SIGHUP` / `SIGINT` / `SIGQUIT` / `SIGTERM` (running commands and what they started stopped, partial report flushed). Also when the signal comes during the baseline build or test, and when the command running then traps it and exits 0. Every report format marks the run as interrupted, and `--write-baseline` writes nothing |

## Formal Verification (Maintainers)

```sh
make verify-fstar   # F* + Pulse proofs (--report_assumes error) & KaRaMeL diff reproducibility
make verify-tmc     # Optional signed 64-bit rank round trip and ordering check
make verify-pal     # C-with-PAL proofs for all 51 kernels (with negative self-checks)
make verify-cbmc    # CBMC checks, up to a length, of text scans around the proved kernels, with broken copies (needs cbmc)
make verify-tla     # TLA+ TLC model checking (26 positive + 10 negative configs)
make verify-pict    # PICT combinatorial table checks (pict-check)
```

The optional [Targeted Model Checking](https://github.com/t-k/targeted-model-checking) target uses the independent engine without CBMC fallback. Install `tmc` on PATH or run `make verify-tmc TMC=../targeted-model-checking/tmc`. It checks the runtime implementation for arbitrary pairs of signed 64-bit inputs. To compare with CBMC, run `cbmc verification/tmc/rank.c --function check_rank`. It is not part of `verify-all`.

`make test` and `make verify-all` also run `scripts/check-proved-c.py`: a new C function needs a proof, or an entry in `verification/unproved-c.tsv` that says why it has none and what checks it instead. A function is known by its file and its name. `verification/unproved-c-legacy.txt` lists the functions from before that rule; it can only shrink (`scripts/check-proved-c.py --prune`), as its digest is recorded in `verification/toolchain.lock` and its length is limited in the script.

## Dynamic Analysis (Maintainers)

```sh
make sanitize       # whole test suite under ASan + UBSan (clang)
make tsan           # probe runtime under ThreadSanitizer (multi-threaded probes racing registration)
make fuzz-smoke     # libFuzzer harnesses for every file tmtc reads back; FUZZ_TIME=<sec> per target (default 20)
```

`make fuzz-smoke` covers `tmt.toml`, checkpoint, baseline, tmt-cc scan records, trace `.done` files, link manifests, and the text helpers (terminal sanitizing, glob matching). It needs a clang with the libFuzzer runtime: Homebrew LLVM on macOS (Apple clang ships none), `clang` on Linux. New inputs and crash artifacts stay under `build-fuzz/`; add a reproducer to `fuzz/corpus/<target>/` when fixing a finding. CI runs all three on every push and pull request.

## Security

See [SECURITY.md](SECURITY.md) for the threat model (including running against untrusted repositories) and vulnerability reporting.

## License

Apache-2.0 — see [LICENSE](LICENSE).
