#define _POSIX_C_SOURCE 200809L

#include "tmt_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* The witness text also survives checkpoint round trips. */
static bool outside_success_range(const tmt_mutant *m) {
  return strstr(m->witness, "outside snprintf success range") != NULL;
}

/* Why a survivor was not re-run in the sanitizer build */
/* The longest run of backticks in text */
static size_t longest_backticks(const char *text) {
  size_t run = 0, longest = 0;
  for (const char *p = text; *p; p++) {
    run = *p == '`' ? run + 1 : 0;
    if (run > longest) longest = run;
  }
  return longest;
}

/* A fenced Markdown block of text (test output, paths). Its fence is longer than any run of
   backticks inside, so no line of the text can end it (CommonMark) */
static void md_fenced(FILE *fp, const char *text) {
  size_t fence = longest_backticks(text) + 1;
  if (fence < 3) fence = 3;
  for (size_t i = 0; i < fence; i++) fputc('`', fp);
  fprintf(fp, "\n%s%s", text, *text && text[strlen(text) - 1] == '\n' ? "" : "\n");
  for (size_t i = 0; i < fence; i++) fputc('`', fp);
  fputc('\n', fp);
}

/* A Markdown code span of text (already escaped for a table cell): its fence is one backtick
   longer than the longest run inside, with a space at an end that is a backtick (CommonMark) */
static const char *md_code(const char *text, char *out, size_t cap) {
  size_t longest = longest_backticks(text);
  char fence[520]; /* a cell holds at most 2 * 256 bytes */
  if (longest > sizeof(fence) - 2) longest = sizeof(fence) - 2;
  memset(fence, '`', longest + 1);
  fence[longest + 1] = '\0';
  size_t tl = strlen(text);
  bool pad = longest > 0 && (text[0] == '`' || (tl && text[tl - 1] == '`'));
  snprintf(out, cap, "%s%s%s%s%s", fence, pad ? " " : "", text, pad ? " " : "", fence);
  return out;
}

/* Text on one line: a line break (a source-only original over two lines, a file name) would end the
   list item or the table row it stands in */
static const char *md_line(const char *s, char *buf, size_t cap) {
  size_t o = 0;
  for (const char *p = s; *p && o + 1 < cap; p++) buf[o++] = *p == '\n' || *p == '\r' || *p == '\t' ? ' ' : *p;
  buf[o] = '\0';
  return buf;
}

/* A Markdown table cell: also "|" (as in a || b) would end the cell, even in a code span */
static const char *md_cell(const char *s, char *buf, size_t cap) {
  size_t o = 0;
  for (const char *p = s; *p && o + 4 < cap; p++) {
    if (*p == '|') {
      /* "\|" in the text: the two backslashes would make a pair and leave the "|" bare */
      if (p > s && p[-1] == '\\') buf[o++] = ' ';
      buf[o++] = '\\';
    }
    buf[o++] = *p == '\n' || *p == '\r' || *p == '\t' ? ' ' : *p;
  }
  buf[o] = '\0';
  return buf;
}

static const char *sanitizer_skip_reason(const tmt_mutant *m) {
  switch (m->sanitizer_skip) {
    case TMT_SAN_SKIP_EXCLUDED: return "its source is left out of the copy (--clone-exclude)";
    case TMT_SAN_SKIP_REWRITE:
      return "the source cannot be rewritten to it as the probe runs it (a line it would move, or a "
             "comment it would break)";
    case TMT_SAN_SKIP_LONG:
      return "its expression or replacement is too long for the source to be rewritten from the record";
    case TMT_SAN_SKIP_MULTILINE:
      return "a comparison-margin mutant on an expression over several lines: rebuilt on one line, what it "
             "reads of __LINE__ would change";
    case TMT_SAN_SKIP_SCOPE:
      return "not an out-of-bounds suspect (--sanitizer-scope oob-suspect; use --sanitizer-scope all to re-run all survivors)";
    default:
      return "a comparison-margin mutant whose expression holds a comment or is too long to rebuild without "
             "the overflow its probe avoids";
  }
}

static bool is_gap_verdict(uint32_t v) {
  return v == TMT_V_INPUT_GAP || v == TMT_V_ASSERTION_GAP ||
         v == TMT_V_SOURCE_SURVIVOR || v == TMT_V_PROBED_SURVIVOR ||
         v == TMT_V_UNTESTED_CHANGE || v == TMT_V_WEAKENED_TEST;
}

/* Explain zero-mutant and parse-error runs (compiler arguments, diagnostics, exclusion counts) */
static void emit_scan_text(const tmt_stats *stats, FILE *fp) {
  tmt_strbuf sb;
  sb_init(&sb);
  tmt_scan_summary_text(&stats->scan, stats->total_mutants, &sb);
  if (sb.data) fwrite(sb.data, 1, sb.len, fp);
  sb_free(&sb);
}

/* What a human report says of a stopped run: "Interrupted by signal 15 (exit 143)", or "" when the
   run was not interrupted */
static void interrupted_line(const tmt_stats *stats, char *out, size_t cap) {
  out[0] = '\0';
  if (!stats->interrupted) return;
  if (stats->interrupted_code > 128) {
    snprintf(out, cap, "Interrupted by signal %u (exit %u)", stats->interrupted_code - 128u, stats->interrupted_code);
  } else {
    snprintf(out, cap, "Interrupted");
  }
}

#define TMT_INTERRUPTED_NOTE "mutants not judged are counted incomplete"

static void emit_text(const tmt_config *cfg, const tmt_mutant_list *mutants,
                      const tmt_stats *stats, FILE *fp) {
  if (stats->link_args_limit) fprintf(fp, "warning: linker input tracking exceeded 262144 arguments\n");
  if (stats->baseline_failed) {
    char clean[sizeof(stats->baseline_error)];
    tmt_sanitize_terminal(stats->baseline_error, clean, sizeof(clean));
    fprintf(fp, "BASELINE FAILED: %s\n", clean);
    if (stats->sanitizer_baseline_log[0]) {
      tmt_sanitize_terminal(stats->sanitizer_baseline_log, clean, sizeof(clean));
      fprintf(fp, "Sanitizer baseline log: %s\n", clean);
    }
    emit_scan_text(stats, fp);
    return;
  }

  if (stats->diagnostic_complete) fprintf(fp, "Baseline passed (report only).\n");
  for (size_t i = 0; i < mutants->count; i++) {
    const tmt_mutant *m = &mutants->items[i];
    bool show = is_gap_verdict(m->verdict) && !m->suppressed;
    if (m->verdict == TMT_V_UNREACHED && cfg->show_unreached) show = true;
    if (m->verdict == TMT_V_KILLED && cfg->show_killed) show = true;
    if (m->verdict == TMT_V_NON_VIABLE && cfg->show_non_viable) show = true;
    if (m->verdict == TMT_V_TIMEOUT || m->verdict == TMT_V_UNSTABLE ||
        m->verdict == TMT_V_ERROR || m->verdict == TMT_V_AUDIT_DISAGREEMENT) show = true;
    if (cfg->verbose && m->suppressed) show = true;
    if (m->sanitizer_result == TMT_SAN_INCONCLUSIVE ||
        (m->sanitizer_result == TMT_SAN_SKIPPED && m->sanitizer_skip != TMT_SAN_SKIP_SCOPE)) show = true;
    if (!show) continue;

    char f_c[512], o_c[256], r_c[256], d_c[256], w_c[128], iv_c[128];
    tmt_sanitize_terminal(m->file, f_c, sizeof(f_c));
    tmt_sanitize_terminal(m->original, o_c, sizeof(o_c));
    tmt_sanitize_terminal(m->replacement, r_c, sizeof(r_c));
    tmt_sanitize_terminal(m->detail, d_c, sizeof(d_c));
    tmt_sanitize_terminal(m->witness, w_c, sizeof(w_c));
    tmt_sanitize_terminal(m->interval_str, iv_c, sizeof(iv_c));

    fprintf(fp, "%s  %s:%u:%u  [%s] (%s)\n",
            tmt_verdict_name(m->verdict), f_c, m->line, m->col, m->id, tmt_rule_name(m->rule));
    fprintf(fp, "    %s  ->  %s  [%s]\n", o_c, r_c, m->evidence[0] ? m->evidence : "replayed");
    if (iv_c[0]) fprintf(fp, "  undistinguished threshold interval: %s\n", iv_c);
    if (w_c[0]) fprintf(fp, "  %s (%s)\n", w_c,
                        outside_success_range(m) ? "estimated, assumes terminated strings" : "suggested value, feasibility unknown");
    if (m->likely_equivalent) fprintf(fp, "  note: possibly equivalent clamp at equality, check conversions and side effects\n");
    if (d_c[0]) fprintf(fp, "  note: %s\n", d_c);
    if (m->sanitizer_detail[0]) {
      char reason[256];
      tmt_sanitize_terminal(m->sanitizer_detail, reason, sizeof(reason));
      fprintf(fp, "  sanitizer: %s\n", reason);
    }
    if (m->build_copies > 1) {
      fprintf(fp, "  note: source compiled into %u objects; reported once\n", m->build_copies);
    }
    if (m->ignore_unmatched && is_gap_verdict(m->verdict)) {
      /* A directive is matched per mutant: say what this one would need */
      char exact[2 * sizeof(r_c)];
      size_t used = 0;
      for (const char *p = r_c; *p; p++) {
        if (*p == ',' || *p == ']' || *p == '\\') exact[used++] = '\\';
        exact[used++] = *p;
      }
      exact[used] = '\0';
      fprintf(fp, "  note: the tmt:ignore here does not cover this mutant; it would need tmt:ignore[%s], [%s@%u] or [%s:%s]\n",
              tmt_rule_name(m->rule), tmt_rule_name(m->rule), m->col, tmt_rule_name(m->rule), exact);
    }
    if (m->limit_suspect) {
      /* --mutators logic leaves out the threshold and margin mutants, not the boundary ones */
      bool logic_drops = m->rule == TMT_RULE_INT_THRESHOLD || m->rule == TMT_RULE_CMP_MARGIN;
      fprintf(fp, "  note: limit guard suspect: a check against a limit near a type's maximum; only an input at "
                  "that limit tells it apart. tmt:ignore[%s]%s leaves such mutants out\n",
              tmt_rule_name(m->rule), logic_drops ? " or --mutators logic" : "");
    }
    if (m->oob_suspect) {
      fprintf(fp, "  note: out-of-bounds suspect: a bound on an index or length; %s\n",
              m->sanitizer_result == TMT_SAN_SURVIVED     ? "the sanitizer build did not catch it either"
              : m->sanitizer_result == TMT_SAN_INCONCLUSIVE ? "the sanitizer build could not judge it"
              : m->sanitizer_result == TMT_SAN_SKIPPED      ? "not re-run in the sanitizer build (see below)"
              : cfg->sanitizer_build_cmd[0]                 ? "not re-run in the sanitizer build"
                                                            : "set sanitizer_build_cmd to re-run survivors under ASan/UBSan");
    }
    if (m->sanitizer_result == TMT_SAN_SKIPPED) {
      fprintf(fp, "  note: not re-run in the sanitizer build: %s\n", sanitizer_skip_reason(m));
    }
    fprintf(fp, "\n");
  }

  uint32_t denom = stats->incomplete_selection ? 0 : stats->killed + stats->survived;
  if (denom > 0) {
    double score = 100.0 * (double)stats->killed / (double)denom;
    fprintf(fp,
      "%u sites, %u mutants (%.1f%% score): %u killed, %u survived (%u reported, %u suppressed), "
      "%u unreached, %u non-viable, %u ignored, %u incomplete (%u probe replays, %u avoided, %.2fs)\n",
      stats->total_sites, stats->total_mutants, score,
      stats->killed, stats->survived, stats->reported_gaps, stats->suppressed_gaps,
      stats->unreached, stats->non_viable, stats->ignored, stats->incomplete,
      stats->probe_replays, stats->avoided_replays, stats->total_sec);
  } else {
    fprintf(fp,
      "%u sites, %u mutants (score N/A): %u killed, %u survived, %u unreached, %u non-viable, %u ignored, %u incomplete (%.2fs)\n",
      stats->total_sites, stats->total_mutants,
      stats->killed, stats->survived, stats->unreached, stats->non_viable, stats->ignored, stats->incomplete,
      stats->total_sec);
  }
  char stopped[128];
  interrupted_line(stats, stopped, sizeof(stopped));
  if (stopped[0]) fprintf(fp, "%s: " TMT_INTERRUPTED_NOTE "\n", stopped);
  if (cfg->proof_cmd[0]) {
    fprintf(fp, "proof: %u re-run, %u killed, %u inconclusive, %u skipped (%.1fs)\n",
            stats->proof_replays, stats->proof_kills, stats->proof_inconclusive, stats->proof_skipped, stats->proof_sec);
  }
  if (cfg->sanitizer_build_cmd[0]) {
    const char *scope = cfg->sanitizer_scope == TMT_SAN_SCOPE_ALL ? "all" : "oob-suspect";
    if (cfg->report_only) {
      fprintf(fp, "sanitizer build (scope=%s): not run (--report-only; %u prior sanitizer kills from checkpoint)\n",
              scope, stats->sanitizer_prior_kills);
    } else {
      fprintf(fp,
              "sanitizer build (scope=%s): %u survivors (%u out-of-bounds suspect), %u re-run, %u killed there, %u not judged, %u not re-run",
              scope, stats->sanitizer_candidates, stats->sanitizer_oob_suspects,
              stats->sanitizer_replays, stats->sanitizer_kills, stats->sanitizer_inconclusive, stats->sanitizer_skipped);
      if (stats->sanitizer_prior_kills > 0) {
        fprintf(fp, ", %u prior sanitizer kills from checkpoint", stats->sanitizer_prior_kills);
      }
      fprintf(fp, "\n");
    }
  }
  if (stats->setup_sec > 0) {
    fprintf(fp, "time: %.1fs before the mutants (baseline build %.1fs, tests %.1fs), %.1fs on the mutants", stats->setup_sec,
            stats->baseline_build_sec, stats->baseline_sec, stats->mutants_sec);
    if (cfg->sanitizer_build_cmd[0]) fprintf(fp, ", %.1fs re-running survivors in the sanitizer build", stats->sanitizer_sec);
    fprintf(fp, "\n");
  }
  emit_scan_text(stats, fp);
  if (cfg && strcmp(cfg->subcommand, "list") == 0 && stats->scan.macro_line_count > 0) {
    fprintf(fp, "macro-generated (not mutated):");
    for (uint32_t i = 0; i < stats->scan.macro_line_count; i++) {
      char clean[300];
      tmt_sanitize_terminal(stats->scan.macro_lines[i].file, clean, sizeof(clean));
      fprintf(fp, "%s %s:%u (%u)", i ? "," : "", clean, stats->scan.macro_lines[i].line,
              stats->scan.macro_lines[i].count);
    }
    if (stats->scan.macro_line_overflow > 0) {
      fprintf(fp, ", ... (+%u more lines)", stats->scan.macro_line_overflow);
    }
    fprintf(fp, "\n");
  }
}

void tmt_append_mutant_json(tmt_strbuf *sb, const tmt_mutant *m) {
  sb_append_str(sb, "{\"id\":");
  sb_append_json_escaped(sb, m->id);
  if (m->source_sha256[0]) sb_appendf(sb, ",\"source_sha256\":\"%s\"", m->source_sha256);
  sb_append_str(sb, ",\"file\":");
  sb_append_json_escaped(sb, m->file);
  sb_appendf(sb, ",\"line\":%u,\"col\":%u,\"fn\":", m->line, m->col);
  sb_append_json_escaped(sb, m->enclosing_fn);
  if (m->build_id && m->probe_eligible && m->site_id < TMT_RT_MAX_SITES)
    sb_appendf(sb, ",\"site_id\":%u,\"build_id\":\"%016" PRIx64 "\"", m->site_id, m->build_id);
  else
    sb_append_str(sb, ",\"site_id\":null");
  sb_appendf(sb, ",\"rule_id\":%u,\"is_signed\":%s,\"mut_op_or_mode\":%u,\"param_u64\":%" PRIu64 ",\"probe_eligible\":%s",
             m->rule, m->is_unsigned ? "false" : "true", m->mut_op_or_mode, m->param_u64, m->probe_eligible ? "true" : "false");
  if (m->sanitizer_detail[0]) {
    sb_append_str(sb, ",\"sanitizer_detail\":");
    sb_append_json_escaped(sb, m->sanitizer_detail);
  }
  sb_append_str(sb, ",\"rule\":");
  sb_append_json_escaped(sb, tmt_rule_name(m->rule));
  sb_append_str(sb, ",\"domain\":");
  sb_append_json_escaped(sb, tmt_dom_name(m->dom));
  sb_append_str(sb, ",\"original\":");
  sb_append_json_escaped(sb, m->original);
  sb_append_str(sb, ",\"replacement\":");
  sb_append_json_escaped(sb, m->replacement);
  sb_append_str(sb, ",\"verdict\":");
  sb_append_json_escaped(sb, tmt_verdict_name(m->verdict));
  sb_append_str(sb, ",\"evidence\":");
  sb_append_json_escaped(sb, m->evidence);
  sb_appendf(sb, ",\"suppressed\":%s", m->suppressed ? "true" : "false");
  if (m->witness[0]) {
    sb_append_str(sb, ",\"witness\":");
    sb_append_json_escaped(sb, m->witness);
    sb_append_str(sb, outside_success_range(m) ? ",\"witness_feasibility\":\"outside-estimated-success-range\""
                                               : ",\"witness_feasibility\":\"unknown\"");
  } else {
    sb_append_str(sb, ",\"witness\":null");
  }
  if (m->interval_str[0]) {
    sb_append_str(sb, ",\"interval\":");
    sb_append_json_escaped(sb, m->interval_str);
  }
  if (m->timeout_evidence[0]) {
    sb_append_str(sb, ",\"timeout_evidence\":");
    sb_append_json_escaped(sb, m->timeout_evidence);
  }
  if (m->detail[0]) {
    sb_append_str(sb, ",\"detail\":");
    sb_append_json_escaped(sb, m->detail);
  }
  if (m->build_copies > 1) sb_appendf(sb, ",\"build_copies\":%u", m->build_copies);
  if (m->oob_suspect) sb_append_str(sb, ",\"out_of_bounds_suspect\":true");
  if (m->likely_equivalent) sb_append_str(sb, ",\"likely_equivalent\":true");
  if (m->limit_suspect) sb_append_str(sb, ",\"limit_guard_suspect\":true");
  if (m->ignore_unmatched && is_gap_verdict(m->verdict)) sb_append_str(sb, ",\"ignore_unmatched\":true");
  if (m->sanitizer_result) {
    sb_appendf(sb, ",\"sanitizer\":\"%s\"",
               m->sanitizer_result == TMT_SAN_SURVIVED ? "survived" :
               m->sanitizer_result == TMT_SAN_SKIPPED ? "skipped" : "inconclusive");
    if (m->sanitizer_result == TMT_SAN_SKIPPED) {
      sb_append_str(sb, ",\"sanitizer_skip_reason\":");
      sb_append_json_escaped(sb, sanitizer_skip_reason(m));
    }
  }
  sb_appendf(sb, ",\"duration_sec\":%.4f}", m->duration_sec);
}

static const char *evaluation(const tmt_stats *stats) {
  if (stats->interrupted) return "interrupted";
  if (stats->baseline_failed) return "baseline-failed";
  if (stats->incomplete > 0) return "incomplete";
  return stats->diagnostic_complete ? "baseline-only" : "complete";
}

static void append_evaluation(tmt_strbuf *sb, const tmt_config *cfg, const tmt_stats *stats) {
  sb_appendf(sb, "\"evaluation\":\"%s\",", evaluation(stats));
  if (stats->baseline_failed && stats->sanitizer_baseline_log[0]) {
    sb_append_str(sb, "\"sanitizer_baseline_log\":");
    sb_append_json_escaped(sb, stats->sanitizer_baseline_log);
    sb_append_str(sb, ",");
  }
  if (cfg && cfg->report_only) sb_appendf(sb, "\"baseline_passed\":%s,", stats->diagnostic_complete ? "true" : "false");
}

static void emit_json(const tmt_config *cfg, const tmt_mutant_list *mutants, const tmt_stats *stats, FILE *fp) {
  tmt_strbuf sb;
  sb_init(&sb);
  uint32_t denom = stats->incomplete_selection ? 0 : stats->killed + stats->survived;
  sb_appendf(&sb, "{\"schema\":1,\"tool\":\"targeted-mutation-c\",\"version\":\"%s\",", TMT_VERSION);
  append_evaluation(&sb, cfg, stats);
  if (stats->link_args_limit) sb_append_str(&sb, "\"link_args_limit\":true,");
  if (stats->baseline_failed) {
    sb_append_str(&sb, "\"error\":");
    sb_append_json_escaped(&sb, stats->baseline_error);
    sb_append_str(&sb, ",");
  }
  sb_appendf(&sb,
    "\"summary\":{\"sites\":%u,\"mutants_total\":%u,\"mutants_run\":%u,"
    "\"killed\":%u,\"survived\":%u,\"survivor_breakdown\":{\"reported\":%u,\"suppressed\":%u},"
    "\"unreached\":%u,\"non_viable\":%u,\"ignored\":%u,\"incomplete\":%u,"
    "\"timed_out\":%u,\"kill_grace_exited\":%u,\"forced_kills\":%u,\"unevaluated\":%u,"
    "\"probe_replays\":%u,\"source_replays\":%u,\"avoided_replays\":%u,"
    "\"sanitizer_scope\":\"%s\",\"sanitizer_candidates\":%u,\"sanitizer_oob_suspects\":%u,"
    "\"sanitizer_replays\":%u,\"sanitizer_kills\":%u,\"sanitizer_prior_kills\":%u,\"sanitizer_inconclusive\":%u,\"sanitizer_skipped\":%u,"
    "\"merged_build_copies\":%u,\"interrupted\":%s,\"score\":",
    stats->total_sites, stats->total_mutants, stats->killed + stats->survived,
    stats->killed, stats->survived, stats->reported_gaps, stats->suppressed_gaps,
    stats->unreached, stats->non_viable, stats->ignored, stats->incomplete,
    stats->timed_out, stats->grace_exited, stats->forced_kills, stats->unevaluated,
    stats->probe_replays, stats->source_replays, stats->avoided_replays,
    cfg->sanitizer_scope == TMT_SAN_SCOPE_ALL ? "all" : "oob-suspect",
    stats->sanitizer_candidates, stats->sanitizer_oob_suspects,
    stats->sanitizer_replays, stats->sanitizer_kills, stats->sanitizer_prior_kills, stats->sanitizer_inconclusive, stats->sanitizer_skipped,
    stats->merged_build_copies, stats->interrupted ? "true" : "false");
  if (denom > 0) sb_appendf(&sb, "%.2f", 100.0 * (double)stats->killed / (double)denom);
  else sb_append_str(&sb, "null");
  if (cfg->proof_cmd[0]) {
    sb_appendf(&sb, ",\"proof_replays\":%u,\"proof_kills\":%u,\"proof_inconclusive\":%u,\"proof_skipped\":%u,\"proof_sec\":%.3f",
               stats->proof_replays, stats->proof_kills, stats->proof_inconclusive, stats->proof_skipped, stats->proof_sec);
  }
  sb_appendf(&sb,
             ",\"duration_sec\":%.3f,\"phases\":{\"setup_sec\":%.3f,\"baseline_build_sec\":%.3f,"
             "\"baseline_test_sec\":%.3f,\"mutants_sec\":%.3f,\"sanitizer_sec\":%.3f}},\"scan\":",
             stats->total_sec, stats->setup_sec, stats->baseline_build_sec, stats->baseline_sec, stats->mutants_sec,
             stats->sanitizer_sec);
  tmt_scan_summary_json(&stats->scan, &sb);
  sb_append_str(&sb, ",\"findings\":[");

  for (size_t i = 0; i < mutants->count; i++) {
    if (i > 0) sb_append(&sb, ",", 1);
    tmt_append_mutant_json(&sb, &mutants->items[i]);
  }
  sb_append_str(&sb, "]}\n");
  fwrite(sb.data, 1, sb.len, fp);
  sb_free(&sb);
}

static void emit_jsonl(const tmt_config *cfg, const tmt_mutant_list *mutants, const tmt_stats *stats, FILE *fp) {
  tmt_strbuf sb;
  sb_init(&sb);
  sb_append_str(&sb, "{\"type\":\"summary\",\"schema\":1,");
  append_evaluation(&sb, cfg, stats);
  if (stats->link_args_limit) sb_append_str(&sb, "\"link_args_limit\":true,");
  /* The number of lines that follow: --candidates-from tells a report cut between two lines by it */
  sb_appendf(&sb, "\"mutants_total\":%zu,\"killed\":%u,\"survived\":%u,\"incomplete\":%u,\"timed_out\":%u,\"kill_grace_exited\":%u,\"forced_kills\":%u}\n",
             mutants->count, stats->killed, stats->survived, stats->incomplete,
             stats->timed_out, stats->grace_exited, stats->forced_kills);
  for (size_t i = 0; i < mutants->count; i++) {
    tmt_append_mutant_json(&sb, &mutants->items[i]);
    sb_append(&sb, "\n", 1);
  }
  fwrite(sb.data, 1, sb.len, fp);
  sb_free(&sb);
}

static void emit_sarif(const tmt_mutant_list *mutants, const tmt_stats *stats, FILE *fp) {
  tmt_strbuf sb;
  sb_init(&sb);
  sb_appendf(&sb,
    "{\"$schema\":\"https://json.schemastore.org/sarif-2.1.0.json\",\"version\":\"2.1.0\","
    "\"runs\":[{\"tool\":{\"driver\":{\"name\":\"targeted-mutation-c\",\"version\":\"%s\"}},"
    "\"invocations\":[{\"executionSuccessful\":%s",
    TMT_VERSION, (!stats->baseline_failed && !stats->interrupted && stats->incomplete == 0) ? "true" : "false");
  if (stats->interrupted && stats->interrupted_code > 128) {
    /* Stopped by a signal: interrupted_code is the exit code, 128+N */
    unsigned signo = stats->interrupted_code - 128u;
    const char *sig_name = signo == 1 ? "SIGHUP"
                         : signo == 2 ? "SIGINT"
                         : signo == 3 ? "SIGQUIT"
                         : signo == 15 ? "SIGTERM"
                         : NULL;
    sb_appendf(&sb, ",\"exitCode\":%u,\"exitSignalNumber\":%u", stats->interrupted_code, signo);
    if (sig_name) sb_appendf(&sb, ",\"exitSignalName\":\"%s\"", sig_name);
  }
  sb_append_str(&sb, "}],\"results\":[");
  bool first = true;
  for (size_t i = 0; i < mutants->count; i++) {
    const tmt_mutant *m = &mutants->items[i];
    if (!is_gap_verdict(m->verdict) || m->suppressed) continue;
    if (!first) sb_append(&sb, ",", 1);
    first = false;
    sb_append_str(&sb, "{\"ruleId\":");
    sb_append_json_escaped(&sb, tmt_rule_name(m->rule));
    sb_append_str(&sb, ",\"level\":\"warning\",\"message\":{\"text\":");
    char msg[512];
    snprintf(msg, sizeof(msg), "%s: %s -> %s%s%s",
             tmt_verdict_name(m->verdict), m->original, m->replacement,
             m->witness[0] ? " | " : "", m->witness);
    sb_append_json_escaped(&sb, msg);
    sb_append_str(&sb, "},\"partialFingerprints\":{\"targetedMutationId/v1\":");
    sb_append_json_escaped(&sb, m->id);
    sb_append_str(&sb, "},\"locations\":[{\"physicalLocation\":{\"artifactLocation\":{\"uri\":");
    sb_append_json_escaped(&sb, m->file);
    sb_appendf(&sb, "},\"region\":{\"startLine\":%u,\"startColumn\":%u}}}]}", m->line, m->col);
  }
  sb_append_str(&sb, "]}]}\n");
  fwrite(sb.data, 1, sb.len, fp);
  sb_free(&sb);
}

static void emit_scan_markdown(const tmt_stats *stats, FILE *fp) {
  if (!tmt_scan_summary_notable(&stats->scan, stats->total_mutants)) return;
  tmt_strbuf sb;
  sb_init(&sb);
  tmt_scan_summary_text(&stats->scan, stats->total_mutants, &sb);
  fprintf(fp, "\n### Scan diagnostics\n\n");
  md_fenced(fp, sb.data ? sb.data : "");
  sb_free(&sb);
}

static void emit_markdown(const tmt_config *cfg, const tmt_mutant_list *mutants,
                          const tmt_stats *stats, FILE *fp) {
  if (stats->baseline_failed) {
    fprintf(fp, "## targeted-mutation-c: Baseline Failed\n\n");
    md_fenced(fp, stats->baseline_error);
    if (stats->sanitizer_baseline_log[0]) {
      char line[512], code[1600];
      char clean[512];
      tmt_sanitize_terminal(stats->sanitizer_baseline_log, clean, sizeof(clean));
      md_line(clean, line, sizeof(line));
      fprintf(fp, "Sanitizer baseline log: %s\n", md_code(line, code, sizeof(code)));
    }
    emit_scan_markdown(stats, fp);
    return;
  }
  uint32_t denom = stats->incomplete_selection ? 0 : stats->killed + stats->survived;
  fprintf(fp, "## targeted-mutation-c Report\n\n");
  char stopped[128];
  interrupted_line(stats, stopped, sizeof(stopped));
  if (stopped[0]) fprintf(fp, "**%s**: " TMT_INTERRUPTED_NOTE "\n\n", stopped);
  if (stats->diagnostic_complete) fprintf(fp, "Baseline passed (report only).\n\n");
  fprintf(fp, "| Metric | Count |\n|---|---|\n");
  fprintf(fp, "| Sites | %u |\n| Killed | %u |\n| Survived (reported / suppressed) | %u (%u / %u) |\n",
          stats->total_sites, stats->killed, stats->survived, stats->reported_gaps, stats->suppressed_gaps);
  fprintf(fp, "| Unreached | %u |\n| Incomplete | %u |\n", stats->unreached, stats->incomplete);
  if (denom > 0) fprintf(fp, "| Score | %.1f%% |\n", 100.0 * (double)stats->killed / (double)denom);
  else fprintf(fp, "| Score | N/A |\n");
  if (cfg->proof_cmd[0]) {
    fprintf(fp, "| Proof replays | %u re-run, %u killed, %u inconclusive, %u skipped |\n",
            stats->proof_replays, stats->proof_kills, stats->proof_inconclusive, stats->proof_skipped);
  }
  if (cfg->sanitizer_build_cmd[0]) {
    const char *scope = cfg->sanitizer_scope == TMT_SAN_SCOPE_ALL ? "all" : "oob-suspect";
    if (cfg->report_only) {
      fprintf(fp, "| Sanitizer replays (scope=%s) | not run (--report-only; %u prior sanitizer kills) |\n",
              scope, stats->sanitizer_prior_kills);
    } else if (stats->sanitizer_prior_kills > 0) {
      fprintf(fp, "| Sanitizer replays (scope=%s) | %u re-run, %u killed (+%u prior), %u not judged, %u skipped (%u out-of-bounds suspect / %u survivors, %.1fs) |\n",
              scope, stats->sanitizer_replays, stats->sanitizer_kills, stats->sanitizer_prior_kills,
              stats->sanitizer_inconclusive, stats->sanitizer_skipped,
              stats->sanitizer_oob_suspects, stats->sanitizer_candidates, stats->sanitizer_sec);
    } else {
      fprintf(fp, "| Sanitizer replays (scope=%s) | %u re-run, %u killed, %u not judged, %u skipped (%u out-of-bounds suspect / %u survivors, %.1fs) |\n",
              scope, stats->sanitizer_replays, stats->sanitizer_kills, stats->sanitizer_inconclusive, stats->sanitizer_skipped,
              stats->sanitizer_oob_suspects, stats->sanitizer_candidates, stats->sanitizer_sec);
    }
  }
  fprintf(fp, "\n");

  if (cfg->markdown_summary) fprintf(fp, "<details>\n<summary>Surviving Gaps (%u)</summary>\n\n", stats->reported_gaps);
  fprintf(fp, "| Verdict | Location | Rule | Mutation | Witness |\n|---|---|---|---|---|\n");
  for (size_t i = 0; i < mutants->count; i++) {
    const tmt_mutant *m = &mutants->items[i];
    if (!is_gap_verdict(m->verdict) || m->suppressed) continue;
    char orig_cell[2 * sizeof(m->original)], repl_cell[2 * sizeof(m->replacement)], wit_cell[2 * sizeof(m->witness)];
    char orig_code[3 * sizeof(orig_cell) + 8], repl_code[3 * sizeof(repl_cell) + 8];
    char place[sizeof(m->file) + 16], place_cell[2 * sizeof(place)], place_code[3 * sizeof(place_cell) + 8];
    snprintf(place, sizeof(place), "%s:%u", m->file, m->line);
    fprintf(fp, "| `%s`%s%s%s | %s | `%s` | %s -> %s | %s |\n",
            tmt_verdict_name(m->verdict), m->oob_suspect ? " (out-of-bounds suspect)" : "",
            m->limit_suspect ? " (limit guard suspect)" : "",
            m->ignore_unmatched ? " (not covered by the tmt:ignore here)" : "",
            md_code(md_cell(place, place_cell, sizeof(place_cell)), place_code, sizeof(place_code)),
            tmt_rule_name(m->rule), md_code(md_cell(m->original, orig_cell, sizeof(orig_cell)), orig_code, sizeof(orig_code)),
            md_code(md_cell(m->replacement, repl_cell, sizeof(repl_cell)), repl_code, sizeof(repl_code)),
            m->witness[0] ? md_cell(m->witness, wit_cell, sizeof(wit_cell)) : "-");
  }
  if (cfg->markdown_summary) fprintf(fp, "\n</details>\n");
  emit_scan_markdown(stats, fp);
}

static void fputs_html_escaped(FILE *fp, const char *s) {
  if (!s) return;
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    if (*p == '&') fputs("&amp;", fp);
    else if (*p == '<') fputs("&lt;", fp);
    else if (*p == '>') fputs("&gt;", fp);
    else if (*p == '"') fputs("&quot;", fp);
    else if (*p == '\'') fputs("&#39;", fp);
    else fputc(*p, fp);
  }
}

static void emit_scan_html(const tmt_stats *stats, FILE *fp) {
  if (tmt_scan_summary_notable(&stats->scan, stats->total_mutants)) {
    tmt_strbuf sb;
    sb_init(&sb);
    tmt_scan_summary_text(&stats->scan, stats->total_mutants, &sb);
    fputs("<h2>Scan diagnostics</h2><pre>", fp);
    fputs_html_escaped(fp, sb.data);
    fputs("</pre>", fp);
    sb_free(&sb);
  }
}

static void emit_html(const tmt_mutant_list *mutants, const tmt_stats *stats, FILE *fp) {
  if (stats->baseline_failed) {
    fputs("<!doctype html><html><head><meta charset=\"utf-8\"><title>targeted-mutation-c: Baseline Failed</title>"
          "</head><body><h1>targeted-mutation-c: Baseline Failed</h1><pre>", fp);
    fputs_html_escaped(fp, stats->baseline_error);
    fputs("</pre>", fp);
    if (stats->sanitizer_baseline_log[0]) {
      fputs("<p>Sanitizer baseline log: <code>", fp);
      char clean[512];
      tmt_sanitize_terminal(stats->sanitizer_baseline_log, clean, sizeof(clean));
      fputs_html_escaped(fp, clean);
      fputs("</code></p>", fp);
    }
    emit_scan_html(stats, fp);
    fputs("</body></html>\n", fp);
    return;
  }
  uint32_t denom = stats->incomplete_selection ? 0 : stats->killed + stats->survived;
  fprintf(fp, "<!doctype html><html><head><meta charset=\"utf-8\"><title>targeted-mutation-c</title>"
              "<style>body{font-family:system-ui,sans-serif;margin:2rem}table{border-collapse:collapse;width:100%%}"
              "th,td{border:1px solid #ddd;padding:6px 10px;text-align:left}th{background:#f5f5f5}</style></head><body>"
              "<h1>targeted-mutation-c Report</h1><p>Sites: %u | Killed: %u | Survived: %u | Incomplete: %u | Score: ",
          stats->total_sites, stats->killed, stats->survived, stats->incomplete);
  if (denom > 0) fprintf(fp, "%.1f%%", 100.0 * (double)stats->killed / (double)denom);
  else fprintf(fp, "N/A");
  char stopped[128];
  interrupted_line(stats, stopped, sizeof(stopped));
  if (stopped[0]) fprintf(fp, "</p><p><strong>%s</strong>: " TMT_INTERRUPTED_NOTE, stopped);
  if (stats->diagnostic_complete) fprintf(fp, "</p><p>Baseline passed (report only).");
  fprintf(fp, "</p><table><tr><th>Verdict</th><th>Location</th><th>Rule</th><th>Original</th><th>Replacement</th><th>Witness</th></tr>");
  for (size_t i = 0; i < mutants->count; i++) {
    const tmt_mutant *m = &mutants->items[i];
    if (!is_gap_verdict(m->verdict) || m->suppressed) continue;
    fputs("<tr><td>", fp); fputs_html_escaped(fp, tmt_verdict_name(m->verdict));
    fputs("</td><td>", fp); fputs_html_escaped(fp, m->file); fprintf(fp, ":%u", m->line);
    fputs("</td><td>", fp); fputs_html_escaped(fp, tmt_rule_name(m->rule));
    fputs("</td><td><code>", fp); fputs_html_escaped(fp, m->original);
    fputs("</code></td><td><code>", fp); fputs_html_escaped(fp, m->replacement);
    fputs("</code></td><td>", fp); fputs_html_escaped(fp, m->witness);
    fputs("</td></tr>", fp);
  }
  fprintf(fp, "</table>");
  emit_scan_html(stats, fp);
  fprintf(fp, "</body></html>\n");
}

int tmt_report_emit(const tmt_config *cfg, const tmt_mutant_list *mutants,
                    const tmt_stats *stats, FILE *stream, int fmt) {
  int eff = fmt;
  if (eff == TMT_FMT_AUTO) {
    /* --markdown-summary asks for Markdown, also when the output goes to a pipe */
    eff = cfg && cfg->markdown_summary ? TMT_FMT_MARKDOWN : isatty(fileno(stream)) ? TMT_FMT_TEXT : TMT_FMT_JSON;
  }
  switch (eff) {
    case TMT_FMT_JSON:     emit_json(cfg, mutants, stats, stream); break;
    case TMT_FMT_JSONL:    emit_jsonl(cfg, mutants, stats, stream); break;
    case TMT_FMT_SARIF:    emit_sarif(mutants, stats, stream); break;
    case TMT_FMT_MARKDOWN: emit_markdown(cfg, mutants, stats, stream); break;
    case TMT_FMT_HTML:     emit_html(mutants, stats, stream); break;
    default:               emit_text(cfg, mutants, stats, stream); break;
  }
  return 0;
}

static int write_format_file(const tmt_config *cfg, const tmt_mutant_list *mutants,
                             const tmt_stats *stats, const char *path, int fmt) {
  if (!path || !path[0]) return 0;
  FILE *fp = fopen(path, "w");
  int saved = errno;
  bool ok = fp != NULL;
  if (ok) {
    tmt_report_emit(cfg, mutants, stats, fp, fmt);
    ok = !ferror(fp);
    saved = errno;
    if (fclose(fp) != 0 && ok) {
      ok = false;
      saved = errno;
    }
  }
  if (!ok) {
    char clean[600];
    tmt_sanitize_terminal(path, clean, sizeof(clean));
    fprintf(stderr, "targeted-mutation-c: error: cannot write the report to %s: %s\n", clean, strerror(saved));
    return -1;
  }
  return 0;
}

int tmt_report_write_all(const tmt_config *cfg, const tmt_mutant_list *mutants,
                         const tmt_stats *stats) {
  int rc = 0;
  if (cfg->out_path[0]) {
    /* a file gets text unless a format is named (--markdown-summary names Markdown) */
    int file_fmt = cfg->format != TMT_FMT_AUTO ? cfg->format : cfg->markdown_summary ? TMT_FMT_MARKDOWN : TMT_FMT_TEXT;
    if (write_format_file(cfg, mutants, stats, cfg->out_path, file_fmt) != 0) rc = -1;
  } else {
    tmt_report_emit(cfg, mutants, stats, stdout, cfg->format);
    if (fflush(stdout) != 0 || ferror(stdout)) {
      fprintf(stderr, "targeted-mutation-c: error: cannot write the report to standard output: %s\n", strerror(errno));
      rc = -1;
    }
  }
  if (write_format_file(cfg, mutants, stats, cfg->json_out, TMT_FMT_JSON) != 0) rc = -1;
  if (write_format_file(cfg, mutants, stats, cfg->jsonl_out, TMT_FMT_JSONL) != 0) rc = -1;
  if (write_format_file(cfg, mutants, stats, cfg->sarif_out, TMT_FMT_SARIF) != 0) rc = -1;
  if (write_format_file(cfg, mutants, stats, cfg->markdown_out, TMT_FMT_MARKDOWN) != 0) rc = -1;
  if (write_format_file(cfg, mutants, stats, cfg->html_out, TMT_FMT_HTML) != 0) rc = -1;
  if (cfg->emit_todos_path[0]) {
    char err[256];
    if (tmt_report_emit_todos(cfg->emit_todos_path, mutants, err, sizeof(err)) != 0) {
      fprintf(stderr, "targeted-mutation-c: %s\n", err);
      rc = -1;
    }
  }
  return rc;
}

/* Refuse to overwrite existing file (O_CREAT | O_EXCL) */
int tmt_report_emit_todos(const char *path, const tmt_mutant_list *mutants,
                          char *err, size_t err_cap) {
  int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
  if (fd < 0) {
    snprintf(err, err_cap, "--emit-todos refuses to overwrite existing file '%s'", path);
    return -1;
  }
  FILE *fp = fdopen(fd, "w");
  if (!fp) { close(fd); return -1; }
  fprintf(fp, "# Targeted Mutation Testing TODOs\n\n");
  for (size_t i = 0; i < mutants->count; i++) {
    const tmt_mutant *m = &mutants->items[i];
    if (!is_gap_verdict(m->verdict) || m->suppressed) continue;
    char place[sizeof(m->file) + 16], place_code[3 * sizeof(place) + 8];
    char orig[sizeof(m->original)], orig_code[3 * sizeof(orig) + 8];
    char repl[sizeof(m->replacement)], repl_code[3 * sizeof(repl) + 8], wit[sizeof(m->witness)];
    snprintf(place, sizeof(place), "%s:%u", m->file, m->line);
    md_line(place, place, sizeof(place));
    fprintf(fp, "- [ ] `[%s]` %s (%s): %s -> %s %s\n", m->id, md_code(place, place_code, sizeof(place_code)),
            tmt_rule_name(m->rule), md_code(md_line(m->original, orig, sizeof(orig)), orig_code, sizeof(orig_code)),
            md_code(md_line(m->replacement, repl, sizeof(repl)), repl_code, sizeof(repl_code)),
            md_line(m->witness, wit, sizeof(wit)));
  }
  fclose(fp);
  return 0;
}

/* Follow the report writer's JSON strings, including escaped quotes in C fragments. */
static const char *after_string(const char *p) {
  for (p++; *p; p++) {
    if (*p == '"') return p + 1;
    if (*p == '\\' && p[1]) p++;
  }
  return p;
}

static const char *skip_space(const char *p) {
  return p + strspn(p, " \t\r\n");
}

/* JSONL has one finding per top-level object after the summary. JSON puts the
   same objects in findings. Ignore scan diagnostics and fields of nested objects. */
static bool print_finding(const char *buf, const char *target) {
  char path[sizeof(((tmt_config *)0)->explain_target)];
  snprintf(path, sizeof(path), "%s", target);
  char *colon = strrchr(path, ':');
  const char *line = NULL;
  if (colon && colon[1] && !colon[1 + strspn(colon + 1, "0123456789")]) {
    *colon = '\0';
    line = colon + 1;
  }
  tmt_strbuf quoted;
  sb_init(&quoted);
  sb_append_json_escaped(&quoted, path);
  size_t depth = 0;
  bool findings = false, id = false, file = false, number = false, found = false;
  const char *start = NULL;
  for (const char *p = buf; *p;) {
    size_t object_depth = findings ? 3 : 1;
    if (*p == '{' || *p == '[') {
      depth++;
      if (*p == '{' && depth == object_depth) {
        start = p;
        id = file = number = false;
      }
    } else if (*p == '}' || *p == ']') {
      if (!depth) break;
      if (*p == '}' && depth == object_depth && start) {
        if (id || (file && (!line || number))) {
          fwrite(start, 1, (size_t)(p + 1 - start), stdout);
          fputc('\n', stdout);
          found = true;
          break;
        }
        start = NULL;
      }
      if (depth == 2 && findings) findings = false;
      depth--;
    } else if (*p == '"') {
      const char *key = p;
      p = skip_space(after_string(p));
      if (*p != ':' || depth != object_depth) continue;
      p = skip_space(p + 1);
      if (depth == 1 && strncmp(key, "\"findings\"", 10) == 0 && *p == '[') {
        findings = true;
        start = NULL;
      } else if (start && *p == '"') {
        const char *end = after_string(p);
        if (quoted.len == (size_t)(end - p) && memcmp(p, quoted.data, quoted.len) == 0) {
          if (!line && strncmp(key, "\"id\"", 4) == 0) id = true;
          if (strncmp(key, "\"file\"", 6) == 0) file = true;
        }
        p = end;
      } else if (line && strncmp(key, "\"line\"", 6) == 0) {
        size_t n = strspn(p, "0123456789");
        number = n == strlen(line) && memcmp(line, p, n) == 0;
      }
      continue;
    }
    p++;
  }
  sb_free(&quoted);
  return found;
}

int tmt_run_explain(const tmt_config *cfg) {
  if (!cfg->explain_target[0]) {
    fprintf(stderr, "targeted-mutation-c explain: missing <id|file:line> argument\n");
    return 1;
  }
  size_t len = 0;
  char *buf = NULL;
  if (cfg->explain_from[0]) {
    buf = tmt_read_file(cfg->explain_from, &len);
  } else {
    /* Read JSON/JSONL from stdin */
    tmt_strbuf sb;
    sb_init(&sb);
    char chunk[4096];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), stdin)) > 0) sb_append(&sb, chunk, n);
    buf = sb.data;
    len = sb.len;
  }
  if (!buf || len == 0) {
    fprintf(stderr, "targeted-mutation-c explain: no report input (use --from <report.json> or pipe stdin)\n");
    free(buf);
    return 1;
  }
  bool found = print_finding(buf, cfg->explain_target);
  free(buf);
  if (!found) fprintf(stderr, "targeted-mutation-c explain: no finding matching '%s'\n", cfg->explain_target);
  return found ? 0 : 1;
}
