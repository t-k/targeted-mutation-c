# Security Policy

## Threat Model

- **`tmtc analyze`** executes the project's `--build-cmd` and `--test-cmd` (and any `--sanitizer-build-cmd`, `--proof-cmd`, or `tmt.toml` commands). Never run `tmtc analyze` directly on an untrusted repository on a host machine; run it inside an isolated VM or container.
- **Code that sends signals** (`kill`, `raise`, `pthread_kill`, ...): a mutant of it can end every process of the user, so `tmtc analyze` ignores the mutants of a file that does unless `--allow-signal-code` is given. The check reads the text of each file alone, again as it is compiled and around each rebuild, and holds a file back when in doubt or when the record of a compile is missing or damaged. It does not see a call made through another file, a name pasted together by the preprocessor, one looked up at run time, or a text that is there only while a compiler other than `$CC` reads it: it is a guard against accidents, not isolation.
- **`tmtc list`** parses C/C++ files via `libclang` without running build or test commands. `parse_arg` / `--parse-arg` rejects flags that instruct the compiler frontend to write files or load arbitrary plugins/configs (such as `-MD`, `-MF`, `-MJ`, `-o`, `--config`, `-Xclang=`, etc.) and response files (`@file`). Nevertheless, prefer `--no-config` or an isolated environment when inspecting untrusted repositories.
- **Reports (`markdown`, `html`, `sarif`)** escape test output and filenames so untrusted test output cannot break out of Markdown code fences or inject HTML.
- **`--network none`** blocks outbound network traffic during builds and tests (using `sandbox-exec` on macOS and user+network namespaces with loopback enabled on Linux), but is a defense-in-depth helper rather than a substitute for VM/container isolation.

## Reporting a Vulnerability

Please report security issues privately via GitHub Security Advisories on the repository rather than opening a public issue. Include reproduction steps, affected version, and platform details.
