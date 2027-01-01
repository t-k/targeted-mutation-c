#ifndef TMT_GATE_POLICY_H
#define TMT_GATE_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#include "pal.h"
#include "tmt_verdict.h"
#include "tmt_c_rt.h" /* rule numbers */

/* Pure decisions behind the gates of a run: which mutants may run (code that sends signals), what may be
 * written, and which sections of tmt.toml are read. Every function here is proved against its contract by
 * scripts/verify-pal.sh (PAL_POLICY_KERNELS in verification/toolchain.lock); the callers in
 * baseline.c, candidates.c and config.c only gather the arguments. */

/* A copy always has a project directory, even without external dependencies. */
static inline uint32_t tmt_clone_include_layout_depth(uint32_t max_up_depth)
  _ensures((max_up_depth <= 1u && return == 1u) || (max_up_depth > 1u && return == max_up_depth))
{
  if (max_up_depth > 1u) return max_up_depth;
  return 1u;
}

static inline bool tmt_clone_include_segment_ok(bool parent, bool body_seen)
  _ensures(return == (!parent || !body_seen))
{
  return !parent || !body_seen;
}

static inline bool tmt_reuse_kill(uint32_t previous, uint32_t current, bool same_source, bool same_mutation)
  _ensures(return == (previous == TMT_V_KILLED && current == 0u && same_source && same_mutation))
{
  return previous == TMT_V_KILLED && current == 0u && same_source && same_mutation;
}

/* ---- Code that sends signals ---- */

/* Whether one occurrence of a name such as `kill` in C text can send a signal. It can, unless it is a
 * member (p->kill) or a name that a declaration gives (int kill(...), void Foo::kill()), or is not called and
 * stands where its value is not used (idle: uint8_t kill, a label, (void)kill). A name of another scope can:
 * `using ::kill` makes other::kill the function itself. In the body of a macro nothing is idle: what comes
 * after it is seen only where the macro is used */
static inline bool tmt_signal_use(bool member, bool declared, bool in_macro, bool called, bool idle)
  _ensures(return == (!member && !declared && (in_macro || called || !idle)))
{
  if (member) return false;
  if (declared) return false;
  if (in_macro) return true;
  if (called) return true;
  return !idle;
}

#define TMT_SIGNAL_RUN_ALL    0u /* nothing is refused */
#define TMT_SIGNAL_SKIP_SOME  1u /* the refused mutants are ignored, the others run */
#define TMT_SIGNAL_REFUSE_RUN 2u /* nothing would be left to judge: an error, not a clean run */

/* What becomes of a run in which `refused` of the `open` mutants stand in code that sends signals */
static inline uint32_t tmt_signal_plan(bool allowed, uint32_t open, uint32_t refused)
  _ensures(return == ((allowed || refused == 0u) ? TMT_SIGNAL_RUN_ALL
                      : (refused < open ? TMT_SIGNAL_SKIP_SOME : TMT_SIGNAL_REFUSE_RUN)))
{
  if (allowed) return TMT_SIGNAL_RUN_ALL;
  if (refused == 0u) return TMT_SIGNAL_RUN_ALL;
  if (refused < open) return TMT_SIGNAL_SKIP_SOME;
  return TMT_SIGNAL_REFUSE_RUN;
}

/* Whether a record that tmt-cc checked the source of the sites first, first + 1, ... (count of them) speaks
 * of this one */
static inline bool tmt_site_recorded(uint32_t first, uint32_t count, uint32_t site)
  _ensures(return == (site >= first && (_specint)site < (_specint)first + (_specint)count))
{
  if (site < first) return false;
  return site - first < count;
}

/* ---- What a run writes ---- */

/* Reserve UINT32_MAX (itself an unknown verdict) for malformed and overflowing fields.
 * Once rejected, no further digit can turn the field back into a verdict. */
static inline uint32_t tmt_checkpoint_digit(uint32_t v, uint32_t c)
  _ensures(return == ((c >= 48u && c <= 57u && (_specint)v * 10 + ((_specint)c - 48) <= 4294967295)
                      ? (_specint)v * 10 + ((_specint)c - 48) : 4294967295u))
{
  if (c < 48u || c > 57u || v > 429496729u) return 4294967295u;
  if (v == 429496729u && c > 53u) return 4294967295u;
  return v * 10u + (c - 48u);
}

/* Timeouts are handled before test exit classification. */
static inline bool tmt_test_execution_error(bool resource, bool sigkill, bool exited, uint32_t code)
  _ensures(return == (resource || sigkill || (exited && (code == 126u || code == 127u || code == 137u))))
{
  if (resource || sigkill) return true;
  return exited && (code == 126u || code == 127u || code == 137u);
}

/* An ar body occupies an even number of bytes, including its padding. */
static inline bool tmt_ar_body_fits(uint64_t remaining, uint64_t size)
  _ensures(return == ((_specint)size + (_specint)(size % 2u) <= (_specint)remaining))
{
  if (size > remaining) return false;
  return size % 2u <= remaining - size;
}

/* These verdicts normally stay outside the score. An explicit --candidate asks for a judgment. */
static inline bool tmt_unscored_candidate(uint32_t v)
  _ensures(return == ((v >= TMT_V_UNREACHED && v <= TMT_V_NON_VIABLE) || v == TMT_V_IGNORED))
{
  return v == TMT_V_UNREACHED || v == TMT_V_NON_VIABLE || v == TMT_V_IGNORED;
}

/* CMake creates a cache in the build root, and a private directory beside generated scripts in subprojects. */
static inline bool tmt_cmake_metadata(bool cache, bool private_dir, bool script, bool internal, bool control)
  _ensures(return == ((cache || (private_dir && script)) && (internal || control)))
{
  if (!cache && !(private_dir && script)) return false;
  return internal || control;
}

/* Compiler identification needs matching directory and source languages. */
static inline bool tmt_cmake_probe(bool scratch, bool tmp, bool private_dir, bool c_dir, bool c_src, bool cpp_dir, bool cpp_src)
  _ensures(return == (scratch || tmp || (private_dir && ((c_dir && c_src) || (cpp_dir && cpp_src)))))
{
  if (scratch || tmp) return true;
  if (!private_dir) return false;
  return (c_dir && c_src) || (cpp_dir && cpp_src);
}

/* Operational failures and unknown verdicts need a fresh trial on resume. */
static inline bool tmt_checkpoint_reusable(uint32_t v)
  _ensures(return == ((v >= TMT_V_KILLED && v <= TMT_V_NON_VIABLE) ||
                       v == TMT_V_IGNORED || v == TMT_V_PROBED_SURVIVOR))
{
  return v == TMT_V_KILLED || v == TMT_V_INPUT_GAP || v == TMT_V_ASSERTION_GAP ||
         v == TMT_V_SOURCE_SURVIVOR || v == TMT_V_UNTESTED_CHANGE || v == TMT_V_WEAKENED_TEST ||
         v == TMT_V_UNREACHED || v == TMT_V_NON_VIABLE || v == TMT_V_IGNORED || v == TMT_V_PROBED_SURVIVOR;
}

/* Whether a run of `total` mutants may write its baseline. One that judged none (neither killed nor survived)
 * would empty the file: it may only when there are mutants and a tmt:ignore covers every one, not when one is
 * unreached, non-viable or undecided, when some are held back as code that sends signals (they count as
 * ignored too), nor when the run judges none at all (--report-only) */
static inline bool tmt_baseline_may_write(uint32_t total, uint32_t killed, uint32_t survived, uint32_t ignored,
                                          bool held, bool diagnostic)
  _ensures(return == (killed > 0u || survived > 0u || (total > 0u && ignored == total && !held && !diagnostic)))
{
  if (killed > 0u) return true;
  if (survived > 0u) return true;
  if (held) return false;
  if (diagnostic) return false;
  if (total == 0u) return false;
  return ignored == total;
}

#define TMT_PATH_OK      0u
#define TMT_PATH_MISSING 1u /* nothing there: taken as it is, it would switch the option off in silence */
#define TMT_PATH_OPTION  2u /* --quiet, --format=json, -j2: the option would be lost, and a file named like it */
#define TMT_PATH_LONG    3u /* cut short it would name another file */

/* What the value of an option that names a file is: `first` its first byte, `cap` the size of its buffer */
static inline uint32_t tmt_path_value(uint8_t first, uint64_t len, uint64_t cap)
  _ensures(return == (len == 0 ? TMT_PATH_MISSING
                      : (first == '-' ? TMT_PATH_OPTION : (len >= cap ? TMT_PATH_LONG : TMT_PATH_OK))))
{
  if (len == 0u) return TMT_PATH_MISSING;
  if (first == '-') return TMT_PATH_OPTION;
  if (len >= cap) return TMT_PATH_LONG;
  return TMT_PATH_OK;
}

/* ---- Sections of tmt.toml ---- */

#define TMT_SECTION_UNKNOWN 0u /* an error: its keys would be dropped, or taken for tmtc's, in silence */
#define TMT_SECTION_OWN     1u /* [c]: read like the top level */
#define TMT_SECTION_FOREIGN 2u /* another TMT tool's: skipped */

#define TMT_SECTION_NAME_MAX 6u /* the longest name below */

#define TMT_NAME_IS_C(n, len) ((len) == 1u && (n)[0] == 'c')
#define TMT_NAME_IS_TS(n, len) ((len) == 2u && (n)[0] == 't' && (n)[1] == 's')
#define TMT_NAME_IS_GO(n, len) ((len) == 2u && (n)[0] == 'g' && (n)[1] == 'o')
#define TMT_NAME_IS_RUST(n, len) \
  ((len) == 4u && (n)[0] == 'r' && (n)[1] == 'u' && (n)[2] == 's' && (n)[3] == 't')
#define TMT_NAME_IS_SWIFT(n, len) \
  ((len) == 5u && (n)[0] == 's' && (n)[1] == 'w' && (n)[2] == 'i' && (n)[3] == 'f' && (n)[4] == 't')
#define TMT_NAME_IS_FSTAR(n, len) \
  ((len) == 5u && (n)[0] == 'f' && (n)[1] == 's' && (n)[2] == 't' && (n)[3] == 'a' && (n)[4] == 'r')
#define TMT_NAME_IS_KOTLIN(n, len) \
  ((len) == 6u && (n)[0] == 'k' && (n)[1] == 'o' && (n)[2] == 't' && (n)[3] == 'l' && (n)[4] == 'i' && (n)[5] == 'n')
#define TMT_NAME_IS_PYTHON(n, len) \
  ((len) == 6u && (n)[0] == 'p' && (n)[1] == 'y' && (n)[2] == 't' && (n)[3] == 'h' && (n)[4] == 'o' && (n)[5] == 'n')

static inline bool tmt_name_is_c(_array const uint8_t *n, uint32_t len)
  _requires(n._length == len)
  _ensures(return == TMT_NAME_IS_C(n, len))
{
  if (len != 1u) return false;
  return n[0] == 'c';
}

static inline bool tmt_name_is_ts(_array const uint8_t *n, uint32_t len)
  _requires(n._length == len)
  _ensures(return == TMT_NAME_IS_TS(n, len))
{
  if (len != 2u) return false;
  return n[0] == 't' && n[1] == 's';
}

static inline bool tmt_name_is_go(_array const uint8_t *n, uint32_t len)
  _requires(n._length == len)
  _ensures(return == TMT_NAME_IS_GO(n, len))
{
  if (len != 2u) return false;
  return n[0] == 'g' && n[1] == 'o';
}

static inline bool tmt_name_is_rust(_array const uint8_t *n, uint32_t len)
  _requires(n._length == len)
  _ensures(return == TMT_NAME_IS_RUST(n, len))
{
  if (len != 4u) return false;
  return n[0] == 'r' && n[1] == 'u' && n[2] == 's' && n[3] == 't';
}

static inline bool tmt_name_is_swift(_array const uint8_t *n, uint32_t len)
  _requires(n._length == len)
  _ensures(return == TMT_NAME_IS_SWIFT(n, len))
{
  if (len != 5u) return false;
  return n[0] == 's' && n[1] == 'w' && n[2] == 'i' && n[3] == 'f' && n[4] == 't';
}

static inline bool tmt_name_is_fstar(_array const uint8_t *n, uint32_t len)
  _requires(n._length == len)
  _ensures(return == TMT_NAME_IS_FSTAR(n, len))
{
  if (len != 5u) return false;
  return n[0] == 'f' && n[1] == 's' && n[2] == 't' && n[3] == 'a' && n[4] == 'r';
}

static inline bool tmt_name_is_kotlin(_array const uint8_t *n, uint32_t len)
  _requires(n._length == len)
  _ensures(return == TMT_NAME_IS_KOTLIN(n, len))
{
  if (len != 6u) return false;
  return n[0] == 'k' && n[1] == 'o' && n[2] == 't' && n[3] == 'l' && n[4] == 'i' && n[5] == 'n';
}

static inline bool tmt_name_is_python(_array const uint8_t *n, uint32_t len)
  _requires(n._length == len)
  _ensures(return == TMT_NAME_IS_PYTHON(n, len))
{
  if (len != 6u) return false;
  return n[0] == 'p' && n[1] == 'y' && n[2] == 't' && n[3] == 'h' && n[4] == 'o' && n[5] == 'n';
}

/* The class of a section by the first part of its name; `nested` for [name.more] and [[name]], which
 * other tools may have and tmtc does not */
static inline uint32_t tmt_section_class(_array const uint8_t *n, uint32_t len, bool nested)
  _requires(n._length == len)
  _ensures(return == (TMT_NAME_IS_C(n, len) ? (nested ? TMT_SECTION_UNKNOWN : TMT_SECTION_OWN)
                      : ((TMT_NAME_IS_TS(n, len) || TMT_NAME_IS_GO(n, len) || TMT_NAME_IS_RUST(n, len) ||
                          TMT_NAME_IS_SWIFT(n, len) || TMT_NAME_IS_FSTAR(n, len) || TMT_NAME_IS_KOTLIN(n, len) ||
                          TMT_NAME_IS_PYTHON(n, len)) ? TMT_SECTION_FOREIGN : TMT_SECTION_UNKNOWN)))
{
  if (tmt_name_is_c(n, len)) {
    if (nested) return TMT_SECTION_UNKNOWN;
    return TMT_SECTION_OWN;
  }
  if (tmt_name_is_ts(n, len)) return TMT_SECTION_FOREIGN;
  if (tmt_name_is_go(n, len)) return TMT_SECTION_FOREIGN;
  if (tmt_name_is_rust(n, len)) return TMT_SECTION_FOREIGN;
  if (tmt_name_is_swift(n, len)) return TMT_SECTION_FOREIGN;
  if (tmt_name_is_fstar(n, len)) return TMT_SECTION_FOREIGN;
  if (tmt_name_is_kotlin(n, len)) return TMT_SECTION_FOREIGN;
  if (tmt_name_is_python(n, len)) return TMT_SECTION_FOREIGN;
  return TMT_SECTION_UNKNOWN;
}

/* Where the name of a section stands between its brackets: parts joined by dots, each a bare word or a
 * quoted string, with blanks around them */
#define TMT_KEY_START   0u /* a part has to start */
#define TMT_KEY_BARE    1u
#define TMT_KEY_AFTER   2u /* past a part */
#define TMT_KEY_BASIC   3u /* "..." */
#define TMT_KEY_LITERAL 4u /* '...' */
#define TMT_KEY_ESCAPE  5u /* past a backslash */
#define TMT_KEY_BAD     6u
#define TMT_KEY_HEX     8u /* + n: n digits of \x, \u or \U are still to come */

#define TMT_CHAR_IS_BLANK(c) ((c) == ' ' || (c) == '\t')
#define TMT_CHAR_IS_BARE(c) \
  (((c) >= 'a' && (c) <= 'z') || ((c) >= 'A' && (c) <= 'Z') || ((c) >= '0' && (c) <= '9') || (c) == '_' || (c) == '-')
#define TMT_CHAR_IS_HEX(c) \
  (((c) >= '0' && (c) <= '9') || ((c) >= 'a' && (c) <= 'f') || ((c) >= 'A' && (c) <= 'F'))
#define TMT_CHAR_IS_ESCAPE(c) \
  ((c) == 'b' || (c) == 't' || (c) == 'n' || (c) == 'f' || (c) == 'r' || (c) == 'e' || (c) == '"' || (c) == '\\')

/* The state after a character, by where it stands: past a backslash, outside of a part or in a bare one,
 * in a quoted one. `state` is a plain name: PAL takes (state) - 1u for a cast */
#define TMT_KEY_ESCAPED(c) \
  (TMT_CHAR_IS_ESCAPE(c) ? TMT_KEY_BASIC \
   : ((c) == 'x' ? 10u : ((c) == 'u' ? 12u : ((c) == 'U' ? 16u : TMT_KEY_BAD))))
#define TMT_KEY_PLAIN(state, c) \
  ((TMT_CHAR_IS_BARE(c) && (state) != TMT_KEY_AFTER) ? TMT_KEY_BARE \
   : (TMT_CHAR_IS_BLANK(c) ? ((state) == TMT_KEY_START ? TMT_KEY_START : TMT_KEY_AFTER) \
      : (((c) == '.' && (state) != TMT_KEY_START) ? TMT_KEY_START \
         : (((c) == '"' && (state) == TMT_KEY_START) ? TMT_KEY_BASIC \
            : (((c) == '\'' && (state) == TMT_KEY_START) ? TMT_KEY_LITERAL : TMT_KEY_BAD)))))
#define TMT_KEY_QUOTED(state, c) \
  ((state) == TMT_KEY_BASIC ? ((c) == '"' ? TMT_KEY_AFTER : ((c) == '\\' ? TMT_KEY_ESCAPE : TMT_KEY_BASIC)) \
   : ((state) == TMT_KEY_LITERAL ? ((c) == '\'' ? TMT_KEY_AFTER : TMT_KEY_LITERAL) \
      : (((state) > TMT_KEY_HEX && TMT_CHAR_IS_HEX(c)) ? ((state) == 9u ? TMT_KEY_BASIC : state - 1u) : TMT_KEY_BAD)))

static inline uint32_t tmt_key_escape(uint8_t c)
  _ensures(return == TMT_KEY_ESCAPED(c))
{
  if (TMT_CHAR_IS_ESCAPE(c)) return TMT_KEY_BASIC;
  if (c == 'x') return 10u;
  if (c == 'u') return 12u;
  if (c == 'U') return 16u;
  return TMT_KEY_BAD;
}

static inline uint32_t tmt_key_plain(uint32_t state, uint8_t c)
  _ensures(return == TMT_KEY_PLAIN(state, c))
{
  if (TMT_CHAR_IS_BARE(c) && state != TMT_KEY_AFTER) return TMT_KEY_BARE;
  if (TMT_CHAR_IS_BLANK(c)) {
    if (state == TMT_KEY_START) return TMT_KEY_START;
    return TMT_KEY_AFTER;
  }
  if (c == '.' && state != TMT_KEY_START) return TMT_KEY_START;
  if (c == '"' && state == TMT_KEY_START) return TMT_KEY_BASIC;
  if (c == '\'' && state == TMT_KEY_START) return TMT_KEY_LITERAL;
  return TMT_KEY_BAD;
}

static inline uint32_t tmt_key_quoted(uint32_t state, uint8_t c)
  _ensures(return == TMT_KEY_QUOTED(state, c))
{
  if (state == TMT_KEY_BASIC) {
    if (c == '"') return TMT_KEY_AFTER;
    if (c == '\\') return TMT_KEY_ESCAPE;
    return TMT_KEY_BASIC;
  }
  if (state == TMT_KEY_LITERAL) {
    if (c == '\'') return TMT_KEY_AFTER;
    return TMT_KEY_LITERAL;
  }
  if (state > TMT_KEY_HEX && TMT_CHAR_IS_HEX(c)) {
    if (state == 9u) return TMT_KEY_BASIC;
    return state - 1u;
  }
  return TMT_KEY_BAD;
}

/* The state after one more character of the name; a name ends in TMT_KEY_BARE or TMT_KEY_AFTER */
static inline uint32_t tmt_key_next(uint32_t state, uint8_t c)
  _ensures(return == (state == TMT_KEY_ESCAPE ? TMT_KEY_ESCAPED(c)
                      : (state <= TMT_KEY_AFTER ? TMT_KEY_PLAIN(state, c) : TMT_KEY_QUOTED(state, c))))
{
  if (state == TMT_KEY_ESCAPE) return tmt_key_escape(c);
  if (state <= TMT_KEY_AFTER) return tmt_key_plain(state, c);
  return tmt_key_quoted(state, c);
}

/* `c` is a plain name: PAL takes (_specint)(c) for a type */
#define TMT_HEX_VALUE(c) \
  ((c >= '0' && c <= '9') ? (_specint)c - 48 : ((c >= 'a' && c <= 'f') ? (_specint)c - 87 : (_specint)c - 55))

/* The number that the digits of an escape write, after one more of them (up to 8 fit) */
static inline uint32_t tmt_hex_next(uint32_t code, uint8_t c)
  _requires(code < 268435456 && TMT_CHAR_IS_HEX(c))
  _ensures((_specint)return == (_specint)code * 16 + TMT_HEX_VALUE(c))
{
  if (c >= '0' && c <= '9') return code * 16u + ((uint32_t)c - 48u);
  if (c >= 'a' && c <= 'f') return code * 16u + ((uint32_t)c - 87u);
  return code * 16u + ((uint32_t)c - 55u);
}

/* Whether a number is a character of Unicode, as TOML wants of an escape: no surrogate, none past the last */
static inline bool tmt_is_scalar_value(uint32_t code)
  _ensures(return == (code <= 1114111 && !(code >= 55296 && code <= 57343)))
{
  if (code > 1114111u) return false;
  if (code < 55296u) return true;
  return code > 57343u;
}

/* Where a skipped section's text stands: a line that starts with [ inside a value of several lines is
 * no section header */
#define TMT_TOML_PLAIN       0u
#define TMT_TOML_BASIC       1u /* "..." */
#define TMT_TOML_LITERAL     2u /* '...' */
#define TMT_TOML_ML_BASIC    3u /* """...""" */
#define TMT_TOML_ML_LITERAL  4u /* '''...''' */

/* The state after a character that no backslash escapes; `run`: how many of it stand here, this one
 * included (up to 5 are told apart) */
static inline uint32_t tmt_toml_state_next(uint32_t state, uint8_t c, uint32_t run)
  _ensures(return == (state == TMT_TOML_PLAIN
                        ? (c == '"' ? (run >= 3 ? TMT_TOML_ML_BASIC : TMT_TOML_BASIC)
                           : (c == '\'' ? (run >= 3 ? TMT_TOML_ML_LITERAL : TMT_TOML_LITERAL) : TMT_TOML_PLAIN))
                      : (((state == TMT_TOML_BASIC && c == '"') || (state == TMT_TOML_LITERAL && c == '\'') ||
                          (state == TMT_TOML_ML_BASIC && c == '"' && run >= 3) ||
                          (state == TMT_TOML_ML_LITERAL && c == '\'' && run >= 3)) ? TMT_TOML_PLAIN : state)))
{
  if (state == TMT_TOML_PLAIN) {
    if (c == '"') {
      if (run >= 3u) return TMT_TOML_ML_BASIC;
      return TMT_TOML_BASIC;
    }
    if (c == '\'') {
      if (run >= 3u) return TMT_TOML_ML_LITERAL;
      return TMT_TOML_LITERAL;
    }
    return TMT_TOML_PLAIN;
  }
  if (state == TMT_TOML_BASIC && c == '"') return TMT_TOML_PLAIN;
  if (state == TMT_TOML_LITERAL && c == '\'') return TMT_TOML_PLAIN;
  if (state == TMT_TOML_ML_BASIC && c == '"' && run >= 3u) return TMT_TOML_PLAIN;
  if (state == TMT_TOML_ML_LITERAL && c == '\'' && run >= 3u) return TMT_TOML_PLAIN;
  return state;
}

/* How many characters the step from `state` to `next` takes. Three quotes open a string of several lines;
 * the three that close it may follow one or two that belong to its text, so 3 to 5 in a row close it */
static inline uint32_t tmt_toml_step(uint32_t state, uint32_t next, uint32_t run)
  _ensures(return == ((state == TMT_TOML_PLAIN && (next == TMT_TOML_ML_BASIC || next == TMT_TOML_ML_LITERAL)) ? 3
                      : (((state == TMT_TOML_ML_BASIC || state == TMT_TOML_ML_LITERAL) && next == TMT_TOML_PLAIN)
                           ? (run < 5 ? run : 5) : 1)))
{
  if (state == TMT_TOML_PLAIN && (next == TMT_TOML_ML_BASIC || next == TMT_TOML_ML_LITERAL)) return 3u;
  if ((state == TMT_TOML_ML_BASIC || state == TMT_TOML_ML_LITERAL) && next == TMT_TOML_PLAIN) {
    if (run < 5u) return run;
    return 5u;
  }
  return 1u;
}

/* How many arrays and inline tables are open after a character */
static inline uint32_t tmt_toml_depth_next(uint32_t state, uint8_t c, uint32_t depth)
  _ensures(return == (state != TMT_TOML_PLAIN ? depth
                      : ((c == '[' || c == '{') ? (depth < 4294967295 ? depth + 1 : depth)
                         : (((c == ']' || c == '}') && depth > 0) ? depth - 1 : depth))))
{
  if (state != TMT_TOML_PLAIN) return depth;
  if (c == '[' || c == '{') {
    if (depth < 4294967295u) return depth + 1u;
    return depth;
  }
  if ((c == ']' || c == '}') && depth > 0u) return depth - 1u;
  return depth;
}

/* ---- Which mutants a profile makes, and which run in the one instrumented build ---- */

/* Whether a rule belongs to a profile. `narrow` is targeted and logic; the others take every rule.
 * `no_bounds` is logic, which leaves out literal thresholds and margins. `strong` tells, for the three rules
 * of which a narrow profile takes a part, whether this mutant is of that part (tmt_strong_mutant) */
static inline bool tmt_profile_has_rule(bool narrow, bool no_bounds, uint32_t rule, bool strong)
  _ensures(return == (!narrow || rule == TMT_RULE_CMP_BOUNDARY || rule == TMT_RULE_CMP_NEGATION ||
                      rule == TMT_RULE_LOGICAL_OP || rule == TMT_RULE_LOGICAL_OPERAND || rule == TMT_RULE_GUARD_OUTCOME ||
                      ((rule == TMT_RULE_INT_THRESHOLD || rule == TMT_RULE_CMP_MARGIN) && !no_bounds) ||
                      ((rule == TMT_RULE_COND_NEGATE || rule == TMT_RULE_ARITH_OP || rule == TMT_RULE_UNARY_OP) && strong)))
{
  if (!narrow) return true;
  if (rule == TMT_RULE_CMP_BOUNDARY) return true;
  if (rule == TMT_RULE_CMP_NEGATION) return true;
  if (rule == TMT_RULE_LOGICAL_OP) return true;
  if (rule == TMT_RULE_LOGICAL_OPERAND) return true;
  if (rule == TMT_RULE_GUARD_OUTCOME) return true;
  if (rule == TMT_RULE_INT_THRESHOLD) return !no_bounds;
  if (rule == TMT_RULE_CMP_MARGIN) return !no_bounds;
  if (rule == TMT_RULE_COND_NEGATE) return strong;
  if (rule == TMT_RULE_ARITH_OP) return strong;
  if (rule == TMT_RULE_UNARY_OP) return strong;
  return false;
}

/* The part of a rule that narrow profiles take: an arithmetic operator exchanged (mode 1; mode 2 drops the
 * right operand) where no operand is a pointer, `!` dropped (mode 3; 1 and 2 are - and ~), and a condition
 * negated that is a plain value (a comparison, && or ! in it has mutants of its own) */
static inline bool tmt_strong_mutant(uint32_t rule, uint32_t mode, bool pointer, bool plain)
  _ensures(return == ((rule == TMT_RULE_ARITH_OP && mode == 1u && !pointer) ||
                      (rule == TMT_RULE_UNARY_OP && mode == 3u) || (rule == TMT_RULE_COND_NEGATE && plain)))
{
  if (rule == TMT_RULE_ARITH_OP) {
    if (pointer) return false;
    return mode == 1u;
  }
  if (rule == TMT_RULE_UNARY_OP) return mode == 3u;
  if (rule == TMT_RULE_COND_NEGATE) return plain;
  return false;
}

/* Codes of the arithmetic operators (TMT_SRC_ADD ... in tmt_internal.h have these values) */
#define TMT_ARITH_NONE 0u
#define TMT_ARITH_ADD  1u
#define TMT_ARITH_SUB  2u
#define TMT_ARITH_MUL  3u
#define TMT_ARITH_DIV  4u
#define TMT_ARITH_REM  5u

/* The operator that takes the place of an arithmetic one. None where C has no such expression (a pointer on
 * the right of + or -, % of floating values), where the result is the same for every left operand (integers
 * x + 0 and x - 0; x * 1 and x / 1, also by -1), and where it always divides an integer by zero (x * 0). A floating
 * x + 0.0 and x - 0.0 differ for x = -0.0, and x * 0.0 and x / 0.0 (an infinity) for nearly every x */
static inline uint32_t tmt_arith_swap(uint32_t kind, bool right_pointer, bool floating, bool right_zero, bool right_unit)
  _ensures(return == ((kind == TMT_ARITH_ADD && !right_pointer && (floating || !right_zero)) ? TMT_ARITH_SUB
                      : (kind == TMT_ARITH_SUB && !right_pointer && (floating || !right_zero)) ? TMT_ARITH_ADD
                      : (kind == TMT_ARITH_MUL && (floating || !right_zero) && !right_unit) ? TMT_ARITH_DIV
                      : (kind == TMT_ARITH_DIV && !right_unit) ? TMT_ARITH_MUL
                      : (kind == TMT_ARITH_REM && !floating) ? TMT_ARITH_MUL : TMT_ARITH_NONE))
{
  if (kind == TMT_ARITH_ADD) {
    if (right_pointer) return TMT_ARITH_NONE;
    if (floating) return TMT_ARITH_SUB;
    if (right_zero) return TMT_ARITH_NONE;
    return TMT_ARITH_SUB;
  }
  if (kind == TMT_ARITH_SUB) {
    if (right_pointer) return TMT_ARITH_NONE;
    if (floating) return TMT_ARITH_ADD;
    if (right_zero) return TMT_ARITH_NONE;
    return TMT_ARITH_ADD;
  }
  if (kind == TMT_ARITH_MUL) {
    if (right_unit) return TMT_ARITH_NONE;
    if (floating) return TMT_ARITH_DIV;
    if (right_zero) return TMT_ARITH_NONE;
    return TMT_ARITH_DIV;
  }
  if (kind == TMT_ARITH_DIV) {
    if (right_unit) return TMT_ARITH_NONE;
    return TMT_ARITH_MUL;
  }
  if (kind == TMT_ARITH_REM) {
    if (floating) return TMT_ARITH_NONE;
    return TMT_ARITH_MUL;
  }
  return TMT_ARITH_NONE;
}

/* Why a mutant cannot be switched at run time and is judged by rebuilding its source */
#define TMT_SWITCH_OK          0u
#define TMT_SWITCH_CONST       1u /* a call would stand where the compiler needs a constant */
#define TMT_SWITCH_TYPE        2u /* pointers, 128 bits, vectors; C++ classes, enumerations and template types */
#define TMT_SWITCH_BIT_FIELD   3u /* a bit-field wider than int: compilers differ on its type */
#define TMT_SWITCH_FLOATING    4u /* a probe would change how the program rounds, or which exceptions it raises */
#define TMT_SWITCH_LIFETIME    5u /* a compound literal or a temporary would end with the statement expression */
#define TMT_SWITCH_WRAPS       6u /* signed arithmetic that wraps (-fwrapv): the probe compares the exact results */

/* The first reason that holds, in the order above */
static inline uint32_t tmt_switch_refusal(bool constant, bool type_ok, bool wide_field, bool floating, bool temporary, bool wraps)
  _ensures(return == (constant ? TMT_SWITCH_CONST : !type_ok ? TMT_SWITCH_TYPE : wide_field ? TMT_SWITCH_BIT_FIELD
                      : floating ? TMT_SWITCH_FLOATING : temporary ? TMT_SWITCH_LIFETIME
                      : wraps ? TMT_SWITCH_WRAPS : TMT_SWITCH_OK))
{
  if (constant) return TMT_SWITCH_CONST;
  if (!type_ok) return TMT_SWITCH_TYPE;
  if (wide_field) return TMT_SWITCH_BIT_FIELD;
  if (floating) return TMT_SWITCH_FLOATING;
  if (temporary) return TMT_SWITCH_LIFETIME;
  if (wraps) return TMT_SWITCH_WRAPS;
  return TMT_SWITCH_OK;
}

/* Whether the sites of a source that are switched (not comparisons or && and ||) may take runtime slots:
 * only while all of its probes stay below `limit`, which leaves the rest of the table to the others */
static inline bool tmt_switches_fit(uint32_t used, uint32_t probes, uint32_t limit)
  _ensures(return == ((_specint)used + (_specint)probes <= (_specint)limit))
{
  if (used > limit) return false;
  return probes <= limit - used;
}

/* Whether a probe of this rule tells that the mutant changed a value: a survivor that was reached and never
 * did is an input gap. The probes of && and || tell only that they were reached */
static inline bool tmt_probe_shows_change(uint32_t rule)
  _ensures(return == ((rule >= TMT_RULE_CMP_BOUNDARY && rule <= TMT_RULE_CMP_MARGIN) || rule == TMT_RULE_COND_NEGATE ||
                      rule == TMT_RULE_ARITH_OP || rule == TMT_RULE_UNARY_OP || rule == TMT_RULE_GUARD_OUTCOME))
{
  if (rule >= TMT_RULE_CMP_BOUNDARY && rule <= TMT_RULE_CMP_MARGIN) return true;
  if (rule == TMT_RULE_COND_NEGATE) return true;
  if (rule == TMT_RULE_ARITH_OP) return true;
  if (rule == TMT_RULE_UNARY_OP) return true;
  return rule == TMT_RULE_GUARD_OUTCOME;
}

/* The rules whose probe switches an operator, a condition or a guard (not a comparison, && or ||) */
static inline bool tmt_rule_is_switched(uint32_t rule)
  _ensures(return == (rule == TMT_RULE_COND_CONST || rule == TMT_RULE_ARITH_OP || rule == TMT_RULE_UNARY_OP ||
                      rule == TMT_RULE_GUARD_OUTCOME))
{
  if (rule == TMT_RULE_COND_CONST) return true;
  if (rule == TMT_RULE_ARITH_OP) return true;
  if (rule == TMT_RULE_UNARY_OP) return true;
  return rule == TMT_RULE_GUARD_OUTCOME;
}

/* Which of the probes on one span encloses the others: the guard (0), then the condition (1), then the
 * operator the condition consists of */
static inline uint32_t tmt_same_span_depth(uint32_t rule)
  _ensures(return == (rule == TMT_RULE_GUARD_OUTCOME ? 0u : rule == TMT_RULE_COND_CONST ? 1u : 2u))
{
  if (rule == TMT_RULE_GUARD_OUTCOME) return 0u;
  if (rule == TMT_RULE_COND_CONST) return 1u;
  return 2u;
}

/* Whether [s, e) lies in one of the spans [from[i], to[i]) and is not that span itself */
static inline bool tmt_inside_larger_span(_array const uint32_t *from, _array const uint32_t *to, uint32_t n, uint32_t s, uint32_t e)
  _requires(from._length == n && to._length == n)
  _ensures(return == _exists(uint32_t k, k < n && from[k] <= s && to[k] >= e && (from[k] < s || to[k] > e)))
{
  for (uint32_t i = 0u; i < n; i++)
    _invariant(i <= n && from._length == n && to._length == n)
    _invariant(_forall(uint32_t k, k < i ==> !(from[k] <= s && to[k] >= e && (from[k] < s || to[k] > e))))
  {
    uint32_t a = from[i];
    uint32_t b = to[i];
    if (a <= s && b >= e && (a < s || b > e)) return true;
  }
  return false;
}

_include_pulse(TmtRuns,
  (* How many bytes before n are an underscore without a break *)
  let rec run (s: Seq.seq FStar.UInt8.t) (n: nat) : Tot nat (decreases n) =
    if n = 0 || n > Seq.length s then 0 else if FStar.UInt8.v (Seq.index s (n - 1)) = 95 then 1 + run s (n - 1) else 0
  (* The longest such run that ends at n or before *)
  let rec longest (s: Seq.seq FStar.UInt8.t) (n: nat) : Tot nat (decreases n) =
    if n = 0 then 0 else (let l = longest s (n - 1) in if run s n > l then run s n else l)
  let rec run_fits (s: Seq.seq FStar.UInt8.t) (n: nat) : Lemma (ensures run s n <= n) (decreases n) =
    if n > 0 then run_fits s (n - 1)
  let rec longest_fits (s: Seq.seq FStar.UInt8.t) (n: nat) : Lemma (ensures longest s n <= n) (decreases n) =
    run_fits s n;
    if n > 0 then longest_fits s (n - 1)
  (* What the name says: underscores from a up to b are no more than the longest run *)
  let rec covers_run (s: Seq.seq FStar.UInt8.t) (a: nat) (b: nat) : Lemma
    (requires a <= b /\ b <= Seq.length s /\ (forall (k: nat). (a <= k /\ k < b) ==> FStar.UInt8.v (Seq.index s k) = 95))
    (ensures b - a <= run s b) (decreases b) =
    if a < b then covers_run s a (b - 1)
  let rec run_below (s: Seq.seq FStar.UInt8.t) (b: nat) (n: nat) : Lemma
    (requires b <= n) (ensures run s b <= longest s n) (decreases n) =
    if b < n then run_below s b (n - 1)
  let covers (s: Seq.seq FStar.UInt8.t) (a: nat) (b: nat) : Lemma
    (requires a <= b /\ b <= Seq.length s /\ (forall (k: nat). (a <= k /\ k < b) ==> FStar.UInt8.v (Seq.index s k) = 95))
    (ensures b - a <= longest s (Seq.length s)) =
    covers_run s a b;
    run_below s b (Seq.length s)
);

/* The length of the longest run of '_' in the text: no name in it has one more of them in a row (TmtRuns.covers) */
static inline uint32_t tmt_longest_underscores(_array const uint8_t *text, uint32_t len)
  _requires(text._length == len)
  _ensures(return <= len && (_specint)return == (_specint)_inline_pulse(TmtRuns.longest (reveal val_text) (UInt32.v $(len))))
{
  uint32_t best = 0u, run = 0u;
  for (uint32_t i = 0u; i < len; i++)
    _invariant(i <= len && text._length == len && run <= i && best <= i)
    _invariant((_specint)run == (_specint)_inline_pulse(TmtRuns.run (reveal val_text) (UInt32.v $(i))))
    _invariant((_specint)best == (_specint)_inline_pulse(TmtRuns.longest (reveal val_text) (UInt32.v $(i))))
  {
    uint8_t c = text[i];
    if (c == '_') run = run + 1u;
    else run = 0u;
    if (run > best) best = run;
  }
  return best;
}

/* Whether the probe of a site of rule `site` switches mutants of the rule `made`: a run that wants none of the
 * rules a probe serves (--rule, --exclude-rule) does without it */
static inline bool tmt_probe_serves(uint32_t site, uint32_t made)
  _ensures(return == (((site == TMT_RULE_CMP_BOUNDARY || site == TMT_RULE_CMP_NEGATION) &&
                       made >= TMT_RULE_CMP_BOUNDARY && made <= TMT_RULE_CMP_MARGIN) ||
                      (site == TMT_RULE_LOGICAL_OP && (made == TMT_RULE_LOGICAL_OP || made == TMT_RULE_LOGICAL_OPERAND)) ||
                      (site == TMT_RULE_COND_CONST && made == TMT_RULE_COND_NEGATE) ||
                      (site == made && (site == TMT_RULE_ARITH_OP || site == TMT_RULE_UNARY_OP || site == TMT_RULE_GUARD_OUTCOME))))
{
  if (site == TMT_RULE_CMP_BOUNDARY || site == TMT_RULE_CMP_NEGATION) {
    return made >= TMT_RULE_CMP_BOUNDARY && made <= TMT_RULE_CMP_MARGIN;
  }
  if (site == TMT_RULE_LOGICAL_OP) return made == TMT_RULE_LOGICAL_OP || made == TMT_RULE_LOGICAL_OPERAND;
  if (site == TMT_RULE_COND_CONST) return made == TMT_RULE_COND_NEGATE;
  if (site == TMT_RULE_ARITH_OP) return made == TMT_RULE_ARITH_OP;
  if (site == TMT_RULE_UNARY_OP) return made == TMT_RULE_UNARY_OP;
  if (site == TMT_RULE_GUARD_OUTCOME) return made == TMT_RULE_GUARD_OUTCOME;
  return false;
}

static inline uint64_t tmt_log_append_chunk(uint64_t written, uint64_t chunk, uint64_t limit)
  _ensures(written < limit || return == 0)
  _ensures(written >= limit || (return <= limit - written && return <= chunk &&
                                (return == chunk || return == limit - written)))
{
  if (written >= limit) return 0;
  if (chunk > limit - written) return limit - written;
  return chunk;
}

static inline bool tmt_sanitizer_baseline_log_should_write(bool requested, bool passed, bool interrupted)
  _ensures(return == (requested && !passed && !interrupted))
{
  return requested && !passed && !interrupted;
}

#endif
