# Security Policy

## Threat Model

- **`tmtc analyze`** executes the project's `--build-cmd` and `--test-cmd` (and any `--sanitizer-build-cmd`, `--proof-cmd`, or `tmt.toml` commands). Never run `tmtc analyze` directly on an untrusted repository on a host machine; run it inside an isolated VM or container.
- **`tmtc list`** parses C/C++ files via `libclang` without running build or test commands. `parse_arg` / `--parse-arg` rejects flags that instruct the compiler frontend to write files or load arbitrary plugins/configs (such as `-MD`, `-MF`, `-MJ`, `-o`, `--config`, `-Xclang=`, etc.) and response files (`@file`). Nevertheless, prefer `--no-config` or an isolated environment when inspecting untrusted repositories.
- **Reports (`markdown`, `html`, `sarif`)** escape test output and filenames so untrusted test output cannot break out of Markdown code fences or inject HTML.
- **`--network none`** blocks outbound network traffic during builds and tests (using `sandbox-exec` on macOS and user+network namespaces with loopback enabled on Linux), but is a defense-in-depth helper rather than a substitute for VM/container isolation.

## Reporting a Vulnerability

Please report security issues privately via GitHub Security Advisories on the repository rather than opening a public issue. Include reproduction steps, affected version, and platform details.
