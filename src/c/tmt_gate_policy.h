#ifndef TMT_GATE_POLICY_H
#define TMT_GATE_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#include "pal.h"

/* Pure decisions behind the gates of a run: which mutants may run (code that sends signals), what may be
 * written, and which sections of tmt.toml are read. Every function here is proved against its contract by
 * scripts/verify-pal.sh (PAL_POLICY_KERNELS in verification/toolchain.lock); the callers in
 * baseline.c, candidates.c and config.c only gather the arguments. */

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

#endif
