#define _POSIX_C_SOURCE 200809L

#include "tmt_internal.h"
#include "tmt_gate_policy.h"

#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>

static void print_help(void) {
  printf(
    "targeted-mutation-c %s (tmtc / tmt-cc)\n"
    "Targeted mutation testing for C with an F*/Pulse + C-with-PAL verified core.\n\n"
    "Usage:\n"
    "  targeted-mutation-c [analyze] --build-cmd <CMD> --test-cmd <CMD> [options] [paths...]\n"
    "  targeted-mutation-c baseline --out <FILE> --build-cmd <CMD> --test-cmd <CMD> [options] [paths...]\n"
    "  targeted-mutation-c list [options] [files...]\n"
    "  targeted-mutation-c explain <ID|FILE:LINE|FILE> [--from <REPORT>]\n"
    "  targeted-mutation-c --list-rules | --version | --help (-h)\n\n"
    "Key options (an option that takes a value also accepts it after =, as in --format=json):\n"
    "  --dir <DIR>                   Project root directory (default: .)\n"
    "  --build-cmd <CMD>             Build command (instrumented CC=tmt-cc, CXX=tmt-cxx; max 8191 bytes). Runs in\n"
    "                                the project: its outputs are replaced by instrumented ones, deleted at the\n"
    "                                end. Use a separate copy if anything else needs them (or --restore-outputs)\n"
    "  --build-cmd-file <PATH>       Read the build command from a file (max 65535 bytes, relative to invocation)\n"
    "  --test-cmd <CMD>              Test command (max 8191 bytes). Keeps configured test_files unless --no-test-files is set\n"
    "  --test-file-cmd <CMD>         Per-file test command template (max 8191 bytes)\n"
    "  --include <GLOB>              Include C source glob (repeatable, max 256; overrides tmt.toml include)\n"
    "  [paths...]                    Target files/globs (max 256; overrides tmt.toml include)\n"
    "  --exclude <GLOB>              Exclude C source glob (repeatable, max 64)\n"
    "  --lines <PATH:FIRST[-LAST]>   Restrict to line range (repeatable, max 1024, incompatible with --since)\n"
    "  --parse-arg <ARG>             Extra argument for the libclang parser only, e.g. -Iinclude (repeatable, max 256;\n"
    "                                tmt.toml: parse_arg). list and header scans otherwise know only the file's\n"
    "                                directory and the project root\n"
    "  --clone-preflight             Build and run --test-cmd in a copy before project tests (clone_preflight)\n"
    "  --clone-include <PATH>        Bundle an external file or directory, e.g. ../tools/runner-node\n"
    "                                (repeatable, max 16; tmt.toml: clone_include).\n"
    "  --clone-exclude <PATH>        Leave a project path out of the copy a source mutant is rebuilt in, e.g.\n"
    "                                build/fuzz (repeatable, max 16; tmt.toml: clone_exclude). .git, .worktree,\n"
    "                                .claude/worktrees and the work directory are always left out\n"
    "  --proof-cmd <CMD>             Check surviving bound mutants in fresh copies after sanitizer checks\n"
    "  --proof-failure-exit <N>      Counterexample exit code (1-125, default 10). Confirmed twice\n"
    "  --sanitizer-build-cmd <CMD>   Rebuild selected survivors with this command (e.g. an ASan+UBSan build) and test\n"
    "                                them again; a failure kills them (evidence: sanitizer). tmt.toml: sanitizer_build_cmd\n"
    "  --sanitizer-baseline-log <FILE> Save failed sanitizer precheck output (tmt.toml: sanitizer_baseline_log)\n"
    "  --sanitizer-test-cmd <CMD>    Test command for that build (default: --test-cmd; tmt.toml: sanitizer_test_cmd)\n"
    "  --sanitizer-scope <SCOPE>     Which survivors to re-run: oob-suspect (default) or all (tmt.toml: sanitizer_scope)\n"
    "  --source-only --rule comparison-margin  Rebuild guarded margins across all executables\n"
    "  --mutators <PROFILE>          targeted | logic | full | conventional | source-only. targeted (default):\n"
    "                                comparisons, &&, ||, !, plain conditions, guards and arithmetic operators,\n"
    "                                switched at run time where safe. Floating arithmetic is rebuilt\n"
    "  --rule <RULE>                 Only mutants of this rule (repeatable, max 16; --list-rules shows the names\n"
    "                                and the rules to give for comparisons only). Both rule options accept\n"
    "                                'comparison-*' for the three names starting with comparison-\n"
    "  --exclude-rule <RULE>         Leave out mutants of this rule (repeatable, max 16)\n"
    "  --full / --source-only        Profile shorthands. --source-only skips probes and combines with --mutators\n"
    "                                (CC=tmt-source-cc). A skipped compile uses the one an earlier\n"
    "                                run recorded while its output is unchanged, else pass --parse-arg\n"
    "  --deterministic               Skip provable survivors via F* interval algebra\n"
    "  --verify-survivors            Force probe replay of all survivors\n"
    "  --timeout <SEC>               Probe/test timeout (default: 5s+5*baseline, per file for selected probes)\n"
    "  --timeout-as-killed           Count diverged/reached timeouts as killed\n"
    "  --network <inherit|none>      none: commands reach the loopback addresses only, as the same user. macOS:\n"
    "                                UNIX sockets in the directory they run in, TMPDIR, /tmp and /var/tmp too.\n"
    "                                Linux: needs unprivileged user namespaces; without them the run stops\n"
    "  --shared-tmpdir               Run builds and tests with the inherited TMPDIR instead of one\n"
    "                                of their own per run, removed when it ends\n"
    "  --restore-outputs             Put back, at the end, the programs the instrumented build linked over\n"
    "  --keep-instrumented-outputs   Leave the instrumented objects and programs the baseline build\n"
    "                                wrote in the project (removed at the end by default)\n"
    "  --allow-concurrent-runs       Run while another analyze runs in the same project (only when their\n"
    "                                builds write different outputs; a second run stops by default)\n"
    "  --baseline <FILE>             Suppress known gaps from baseline\n"
    "  --write-baseline <FILE>       Write/merge baseline (refused on incomplete runs). baseline --out <FILE> does\n"
    "                                the same and exits 0 with gaps\n"
    "  --checkpoint <FILE>           Crash-recoverable JSONL checkpoint\n"
    "  --shard <K/N>                 Deterministic shard K of N\n"
    "  --format <FMT>                text | json | jsonl | sarif | markdown | html\n"
    "  --out <FILE> / --json-out <F> Write report to file\n"
    "  --emit-todos <FILE>           Emit markdown TODO checklist (no overwrite)\n"
    "  --fail-on-gaps / --no-fail-on-gaps  Exit 2 when gaps are left (default) / 0 (errors still exit 1, an\n"
    "                                incomplete run 3, a score below --min-score 2) (tmt.toml: fail_on_gaps)\n"
    "  --allow-signal-code           Also run mutants of files that send signals (kill, raise, ...), ignored by\n"
    "                                default: one may end every process of this user. Only in a VM or container\n"
    "  --min-score <PCT>             Fail with exit 2 if score < PCT (0 to 100)\n"
    "  --progress / -q, --quiet      Periodic stderr progress including setup, even when redirected\n"
    "                                (5s vs default 15s; TMT_PROGRESS_INTERVAL_SEC=0 disables it) / quiet\n\n"
    "More options:\n"
    "  --config <FILE> / --no-config Read this tmt.toml / none (default: tmt.toml, .tmt.toml or .config/tmt.toml in --dir)\n"
    "  --work-dir <DIR>              Keep the work directory here (default: a temporary one, removed)\n"
    "  -j, -jN, --jobs <N|auto>      Mutants judged at once (auto: one per CPU, up to 32)\n"
    "  --since <REV>                 Only changed lines (incompatible with --lines)\n"
    "  --undo-changes                With --since, add a revert mutant per changed C file to regular mutants\n"
    "                                Reverts only: --since HEAD~1 --undo-changes --rule pr-revert\n"
    "  --no-test-files               Clear the test file selection, keeping other configuration\n"
    "  --sanitizer-jobs <N>          Parallel sanitizer replays (1-64, defaults to --jobs)\n"
    "  --fail-on-parse-error         Exit 1 on partial libclang scans, keeping the report\n"
    "  --test-files <GLOB>           Test files for --test-file-cmd (repeatable)\n"
    "                                 Regular campaigns also baseline --test-cmd for source replay or audit.\n"
    "  --candidate <ID-PREFIX>       Only mutants whose ID starts so (repeatable, analyze)\n"
    "  --candidates-from <FILE>      Only the IDs this file lists, one a line, or all that a JSON or JSONL report\n"
    "                                has but the killed, ignored and non-viable ones (analyze)\n"
    "                                Accepts list JSON, including findings marked unknown.\n"
    "  --trial-stderr                Include the end of stderr for failed mutant tests (may be sensitive)\n"
    "  --include-headers             Also scan headers for source mutants without --include / --lines\n"
    "  --conventional                Profile shorthand (--mutators conventional)\n"
    "  --verify-unreached            Rebuild from source every mutant of a source in several programs\n"
    "  --audit <N>                   Rebuild up to N probe-judged mutants from source and check the verdict\n"
    "  --report-only                 Run selected --test-files with --test-file-cmd, or --test-cmd without a selection; skip mutant evaluation\n"
    "  --test-killed-exit <CODES>    Only these non-zero test exit codes (1-125, comma-separated/repeatable)\n"
    "                                count as killed; other non-zero exits and signals are error\n"
    "  --test-error-exit <CODES>     These test exit codes (1-125, comma-separated/repeatable) count as\n"
    "                                error instead of killed (incompatible with --test-killed-exit)\n"
    "  --baseline-timeout <SEC>      Time limit of each baseline test run (default 120; 0: none; tmt.toml:\n"
    "                                baseline_timeout)\n"
    "  --sanitizer-baseline-timeout <SEC>  Limit for the unmutated sanitizer test (defaults to\n"
    "                                --baseline-timeout; 0: none; tmt.toml: sanitizer_baseline_timeout)\n"
    "  --build-timeout <SEC>         Time limit of the baseline build and each source rebuild (default 300;\n"
    "                                tmt.toml: build_timeout)\n"
    "  --kill-grace <SEC>            Wait after SIGTERM before SIGKILL (default 2; tmt.toml: kill_grace)\n"
    "  --checkpoint-reset-on-mismatch  Start a checkpoint of another run again instead of failing\n"
    "  --replace-baseline            With --write-baseline: replace the file instead of merging into it\n"
    "  --fail-on-empty               Exit 1 when there is no mutant\n"
    "  --require-reached             Exit 1 when no mutant was reached\n"
    "  --show-killed / --show-unreached / --show-non-viable  List those in the text report too\n"
    "  -v, --verbose                 List survivors --baseline hides in the text report too\n"
    "  --markdown-summary            Markdown with the gaps folded in <details> (stdout default: markdown)\n"
    "  --jsonl-out / --sarif-out / --markdown-out / --html-out <FILE>  Write that report to a file too\n"
    "  --skip-killed-from <FILE>     Trust prior JSON kills for identical source and mutation (tests and dependencies unchecked)\n"
    "  --list                        Same as the list subcommand\n\n"
    "Accepted for parity with the other TMT tools; they change nothing in tmtc (a note on stderr says so):\n"
    "  --no-weakened-tests, --audit-ignores, --ignore-likely-equivalent, --timeout-recheck <serial|none>,\n"
    "  --after-abnormal-exit <CMD>, --after-failed-trial <CMD>, --sample-prior-killed <N>\n",
    TMT_VERSION);
}

static void print_rules(void) {
  for (uint32_t r = 1; r <= TMT_RULE_LAST; r++) {
    bool whole = tmt_profile_has_rule(true, false, r, false), part = tmt_profile_has_rule(true, false, r, true);
    const char *note = r == TMT_RULE_ARITH_OP ? " (operator exchanged, no pointer operand; the rest: full)" :
                       r == TMT_RULE_UNARY_OP ? " (! only; - and ~: full)" :
                       r == TMT_RULE_COND_NEGATE ? " (conditions without a comparison, &&, || or !; the rest: full)" : "";
    printf("%2u  %-22s  %s%s\n", r, tmt_rule_name(r), part ? "targeted" : "full", part && !whole ? note : "");
  }
  printf("\nComparisons only: --rule comparison-boundary --rule comparison-negation --rule integer-threshold "
         "--rule comparison-margin\n");
}

/* The build and the tests may have linked two of the files to write into one since the run began: a report
   would then replace the checkpoint, the baseline or another report. Writes none of them, and the report to
   standard output. False when that happened */
static bool outputs_still_apart(tmt_config *cfg) {
  char err[512];
  if (tmt_config_check_outputs(cfg, err, sizeof(err)) == 0) return true;
  char clean[600];
  tmt_sanitize_terminal(err, clean, sizeof(clean));
  fprintf(stderr, "targeted-mutation-c: error: since the run began, %s: no report is written to a file\n", clean);
  cfg->out_path[0] = cfg->json_out[0] = cfg->jsonl_out[0] = cfg->sarif_out[0] = '\0';
  cfg->markdown_out[0] = cfg->html_out[0] = cfg->emit_todos_path[0] = '\0';
  return false;
}

int main(int argc, char **argv) {
  /* Dispatch compiler wrappers by executable name. */
  char argv0_copy[512];
  snprintf(argv0_copy, sizeof(argv0_copy), "%s", argc > 0 ? argv[0] : "targeted-mutation-c");
  const char *prog = basename(argv0_copy);
  if (strcmp(prog, "tmt-source-cc") == 0) {
    return tmt_cc_main(argc, argv, false, true);
  }
  if (strcmp(prog, "tmt-cc") == 0) {
    return tmt_cc_main(argc, argv, false, false);
  }
  if (strcmp(prog, "tmt-cxx") == 0) {
    return tmt_cc_main(argc, argv, true, false);
  }
  if (argc >= 2 && strcmp(argv[1], "cc") == 0) {
    return tmt_cc_main(argc - 1, argv + 1, false, false);
  }
  if (argc >= 2 && strcmp(argv[1], "cxx") == 0) {
    return tmt_cc_main(argc - 1, argv + 1, true, false);
  }

  /* Large (the target lists): kept off the stack */
  static tmt_config cfg;
  tmt_config_init_defaults(&cfg);
  char err[512] = {0};
  /* First pass: parse CLI to get --dir, --config, --no-config, subcommand */
  if (tmt_cli_parse(argc, argv, &cfg, err, sizeof(err)) != 0) {
    char clean[600];
    tmt_sanitize_terminal(err, clean, sizeof(clean));
    fprintf(stderr, "targeted-mutation-c: %s\n", clean);
    return 1;
  }

  if (strcmp(cfg.subcommand, "help") == 0) {
    print_help();
    return 0;
  }
  if (strcmp(cfg.subcommand, "version") == 0) {
    printf("targeted-mutation-c %s (abi=%u)\n", TMT_VERSION, TMT_RT_ABI_VERSION);
    return 0;
  }
  if (strcmp(cfg.subcommand, "list-rules") == 0) {
    print_rules();
    return 0;
  }
  if (strcmp(cfg.subcommand, "explain") == 0) {
    return tmt_run_explain(&cfg);
  }

  /* Load project config first, then re-apply CLI flags so explicit CLI args always win */
  static tmt_config base_cfg;
  tmt_config_init_defaults(&base_cfg);
  snprintf(base_cfg.project_dir, sizeof(base_cfg.project_dir), "%s", cfg.project_dir);
  snprintf(base_cfg.config_path, sizeof(base_cfg.config_path), "%s", cfg.config_path);
  base_cfg.no_config = cfg.no_config;
  if (tmt_config_autodiscover(&base_cfg, err, sizeof(err)) != 0) {
    char clean[600];
    tmt_sanitize_terminal(err, clean, sizeof(clean));
    fprintf(stderr, "targeted-mutation-c: %s\n", clean);
    return 1;
  }
  /* Overlay CLI arguments onto config-loaded defaults */
  if (tmt_cli_parse(argc, argv, &base_cfg, err, sizeof(err)) != 0) {
    char clean[600];
    tmt_sanitize_terminal(err, clean, sizeof(clean));
    fprintf(stderr, "targeted-mutation-c: %s\n", clean);
    return 1;
  }
  if (tmt_config_check_outputs(&base_cfg, err, sizeof(err)) != 0) {
    /* Nothing is run or written, a report of the error neither */
    char clean[600];
    tmt_sanitize_terminal(err, clean, sizeof(clean));
    fprintf(stderr, "targeted-mutation-c: %s\n", clean);
    return 1;
  }
  tmt_candidates_free(&cfg); /* of the first pass */
  cfg = base_cfg;
  /* --candidate and --candidates-from choose for analyze alone */
  if (cfg.candidates_from && strcmp(cfg.subcommand, "list") != 0 &&
      tmt_candidates_load(&cfg, cfg.candidates_from, err, sizeof(err)) != 0) {
    char clean[600];
    tmt_sanitize_terminal(err, clean, sizeof(clean));
    fprintf(stderr, "targeted-mutation-c: %s\n", clean);
    return 1;
  }
  if (cfg.build_cmd_file) {
    FILE *fp = fopen(cfg.build_cmd_file, "rb");
    size_t n = fp ? fread(cfg.build_cmd, 1, sizeof(cfg.build_cmd), fp) : 0;
    bool valid = n && n < sizeof(cfg.build_cmd) && !ferror(fp) && !memchr(cfg.build_cmd, 0, n);
    if (fp) fclose(fp);
    if (!valid) {
      fprintf(stderr, "targeted-mutation-c: --build-cmd-file: expected 1 to 65535 readable bytes without NUL: %s\n",
              cfg.build_cmd_file);
      return 1;
    }
    cfg.build_cmd[n] = 0;
  }
  if (cfg.noop_options[0]) {
    /* also with --quiet: a CI job that passes one of them should learn it has no effect */
    fprintf(stderr, "targeted-mutation-c: note: %s %s accepted for parity with the other TMT tools and %s nothing "
                    "in tmtc\n", cfg.noop_options, strchr(cfg.noop_options, ',') ? "are" : "is",
            strchr(cfg.noop_options, ',') ? "change" : "changes");
  }

  tmt_mutant_list mutants = {0};
  tmt_stats stats;
  int rc = 0;

  if (strcmp(cfg.subcommand, "list") == 0) {
    /* A reader that went away is a write error to report, not a silent end (analyze sets this in
       its signal setup) */
    signal(SIGPIPE, SIG_IGN);
    rc = tmt_run_list(&cfg, &mutants, &stats);
    if (tmt_report_write_all(&cfg, &mutants, &stats) != 0 && rc == 0) rc = 1;
  } else {
    tmt_tmp_snapshot tmp_before[2];
    memset(tmp_before, 0, sizeof(tmp_before));
    if (!cfg.quiet) tmt_tmp_snapshot_take(tmp_before);
    rc = tmt_run_analyze(&cfg, &mutants, &stats);
    /* 128 + the signal, for SIGHUP and SIGQUIT too: the verified exit code kernel knows 130 and 143 */
    if (stats.interrupted && stats.interrupted_code > 128u) rc = (int)stats.interrupted_code;
    tmt_runner_unplace_private_tmpdirs();
    if (!outputs_still_apart(&cfg) && !stats.interrupted) rc = 1;
    if (tmt_report_write_all(&cfg, &mutants, &stats) != 0 && rc == 0) rc = 1;
    tmt_tmp_snapshot_report(tmp_before, cfg.quiet ? NULL : stderr);
    char left[1100] = "";
    unsigned nleft = tmt_runner_tmp_leftovers(left, sizeof(left));
    if (nleft > 0) {
      char clean[1100];
      tmt_sanitize_terminal(left, clean, sizeof(clean));
      fprintf(stderr,
              "targeted-mutation-c: warning: %u command%s left a TMPDIR that could not be removed whole (first: %s); "
              "a process the command started may still be writing there\n",
              nleft, nleft == 1 ? "" : "s", clean);
    }
    if (!stats.baseline_failed && !stats.interrupted && stats.killed + stats.survived == 0 && stats.incomplete > 0) {
      /* An early stop that leaves every mutant undecided (no trace from the baseline, an
         instrumented build that failed): the reason is the run's, or that of an undecided mutant
         (not the reason a mutant was ignored) */
      const char *why = stats.incomplete_reason;
      for (size_t i = 0; i < mutants.count && !why[0]; i++) {
        /* a verdict counted as incomplete (error, unstable, timeout, build error, unevaluated), not an
           ignored, unreached or non-viable one */
        uint32_t v = mutants.items[i].verdict;
        if (v != TMT_V_IGNORED && v != TMT_V_UNREACHED && v != TMT_V_NON_VIABLE) why = mutants.items[i].detail;
      }
      char clean[sizeof(stats.incomplete_reason)];
      tmt_sanitize_terminal(why, clean, sizeof(clean));
      fprintf(stderr, "targeted-mutation-c: error: no mutant could be judged (%u incomplete)%s%s\n", stats.incomplete,
              clean[0] ? ": " : "", clean);
    }
  }
  if (cfg.fail_on_parse_error && stats.scan.parse_errors && !stats.interrupted) {
    fprintf(stderr, "targeted-mutation-c: --fail-on-parse-error: %u libclang errors\n", stats.scan.parse_errors);
    rc = 1;
  }
  if (!cfg.quiet && stats.scan.parse_error_files > 0) {
    /* Said again last: the scan's own warning scrolls away in a long run */
    fprintf(stderr,
            "targeted-mutation-c: warning: libclang could not parse %u target file%s cleanly; mutants in %s may be "
            "missing. Pass the include paths and defines the build uses with --parse-arg -I<dir> / -D<name> "
            "(parse_arg in tmt.toml)\n",
            stats.scan.parse_error_files, stats.scan.parse_error_files == 1 ? "" : "s",
            stats.scan.parse_error_files == 1 ? "it" : "them");
  }
  if (stats.baseline_failed) {
    /* Say why on stderr too, even with --quiet: a JSON report or one written to a file is easily
       read as a run whose mutants all came out unknown */
    char clean[sizeof(stats.baseline_error)];
    tmt_sanitize_terminal(stats.baseline_error, clean, sizeof(clean));
    fprintf(stderr, "targeted-mutation-c: error: the run stopped before judging mutants: %s\n", clean);
    if (stats.sanitizer_baseline_log[0]) {
      tmt_sanitize_terminal(stats.sanitizer_baseline_log, clean, sizeof(clean));
      fprintf(stderr, "targeted-mutation-c: sanitizer baseline log: %s\n", clean);
    }
  }

  sb_free(&stats.scan.selection_diags);
  tmt_mutant_list_free(&mutants);
  return rc;
}
