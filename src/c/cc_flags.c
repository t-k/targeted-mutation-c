#include "tmt_internal.h"

#include <string.h>

/* How tmt-cc hands each flag of the wrapped compiler command on (see tmt_internal.h).
 *
 * Everything that can change how the source parses (language mode, extensions, target, macros,
 * include paths, preprocessor options) goes to libclang, so the scan sees the program the real
 * compiler sees. Only flags that cannot matter for parsing, or that libclang must not act on,
 * are held back:
 *   - output, dependency-file, linker and warning flags (dropped everywhere: the instrumented
 *     compile of a link command has its own output and dependency handling, and warnings would
 *     turn into parse errors under -Werror). -w and -Wno-* are kept: they only silence, and clang
 *     needs some of them for sources to compile at all (-Wno-implicit-function-declaration);
 *   - code generation, debug info, diagnostics formatting, plugins and driver internals (passed
 *     to the instrumented compile only: libclang could load plugins into tmtc or reject a
 *     precompiled header built by another compiler version). */

typedef struct {
  const char *name;
  int cls;
} flag_rule;

/* Exact spellings whose value is the next argument */
static const flag_rule k_value_flags[] = {
  { "-I", TMT_CCF_PARSE }, { "-D", TMT_CCF_PARSE }, { "-U", TMT_CCF_PARSE },
  { "-isysroot", TMT_CCF_PARSE }, { "-isystem", TMT_CCF_PARSE }, { "-iquote", TMT_CCF_PARSE },
  { "-include", TMT_CCF_PARSE }, { "-imacros", TMT_CCF_PARSE }, { "-idirafter", TMT_CCF_PARSE },
  { "-iprefix", TMT_CCF_PARSE }, { "-iwithprefix", TMT_CCF_PARSE },
  { "-iwithprefixbefore", TMT_CCF_PARSE }, { "-isystem-after", TMT_CCF_PARSE },
  { "-iframework", TMT_CCF_PARSE }, { "-iframeworkwithsysroot", TMT_CCF_PARSE },
  { "-iwithsysroot", TMT_CCF_PARSE }, { "-ivfsoverlay", TMT_CCF_PARSE }, { "-F", TMT_CCF_PARSE },
  { "--sysroot", TMT_CCF_PARSE }, { "-x", TMT_CCF_PARSE }, { "-Xpreprocessor", TMT_CCF_PARSE },
  { "-A", TMT_CCF_PARSE }, { "-gcc-toolchain", TMT_CCF_PARSE }, { "-target", TMT_CCF_PARSE },
  { "-arch", TMT_CCF_PARSE }, { "-resource-dir", TMT_CCF_PARSE }, { "-working-directory", TMT_CCF_PARSE },
  { "-cxx-isystem", TMT_CCF_PARSE },
  { "-Xclang", TMT_CCF_COMPILE }, { "-mllvm", TMT_CCF_COMPILE }, { "-Xassembler", TMT_CCF_COMPILE },
  { "-include-pch", TMT_CCF_COMPILE }, { "--param", TMT_CCF_COMPILE }, { "-B", TMT_CCF_COMPILE },
  { "--serialize-diagnostics", TMT_CCF_COMPILE }, { "-aux-info", TMT_CCF_COMPILE },
  { "-Xanalyzer", TMT_CCF_COMPILE }, { "-wrapper", TMT_CCF_COMPILE }, { "-dumpbase", TMT_CCF_DROP },
  { "-dumpdir", TMT_CCF_DROP },
  { "-o", TMT_CCF_DROP }, { "-MF", TMT_CCF_DROP }, { "-MT", TMT_CCF_DROP }, { "-MQ", TMT_CCF_DROP },
  { "-MJ", TMT_CCF_DROP }, { "-dependency-file", TMT_CCF_DROP }, { "-Xlinker", TMT_CCF_DROP },
  { "-framework", TMT_CCF_DROP }, { "-weak_framework", TMT_CCF_DROP }, { "-L", TMT_CCF_DROP },
  { "-l", TMT_CCF_DROP }, { "-T", TMT_CCF_DROP }, { "-u", TMT_CCF_DROP }, { "-e", TMT_CCF_DROP },
  { "-z", TMT_CCF_DROP }, { "-rpath", TMT_CCF_DROP }, { "-install_name", TMT_CCF_DROP },
  { "-current_version", TMT_CCF_DROP }, { "-compatibility_version", TMT_CCF_DROP },
  { "-undefined", TMT_CCF_DROP }, { "-exported_symbols_list", TMT_CCF_DROP },
  { "-unexported_symbols_list", TMT_CCF_DROP }, { "-bundle_loader", TMT_CCF_DROP },
};

/* Exact spellings without a value that a prefix rule below would misfile */
static const flag_rule k_exact_flags[] = {
  { "-nobuiltininc", TMT_CCF_PARSE }, { "-nostdlibinc", TMT_CCF_PARSE }, { "-nostdinc", TMT_CCF_PARSE }, { "-nostdinc++", TMT_CCF_PARSE },
  { "-c", TMT_CCF_DROP }, { "-w", TMT_CCF_PARSE }, { "-v", TMT_CCF_DROP }, { "-###", TMT_CCF_DROP },
  { "-s", TMT_CCF_DROP }, { "-r", TMT_CCF_DROP }, { "-rdynamic", TMT_CCF_DROP }, { "-pie", TMT_CCF_DROP },
  { "-no-pie", TMT_CCF_DROP }, { "-nodefaultlibs", TMT_CCF_DROP }, { "-nostartfiles", TMT_CCF_DROP },
  { "-dynamiclib", TMT_CCF_DROP }, { "-bundle", TMT_CCF_DROP }, { "-dead_strip", TMT_CCF_DROP },
  { "-headerpad_max_install_names", TMT_CCF_DROP },
  /* the long forms of -M, -MM, -MD, -MMD and -MG: libclang writes the dependency file too */
  { "--dependencies", TMT_CCF_DROP }, { "--user-dependencies", TMT_CCF_DROP },
  { "--write-dependencies", TMT_CCF_DROP }, { "--write-user-dependencies", TMT_CCF_DROP },
  { "--print-missing-file-dependencies", TMT_CCF_DROP },
  { "-pipe", TMT_CCF_COMPILE }, { "-time", TMT_CCF_COMPILE }, { "-H", TMT_CCF_COMPILE },
  { "-fcolor-diagnostics", TMT_CCF_COMPILE }, { "-fno-color-diagnostics", TMT_CCF_COMPILE },
  { "-fansi-escape-codes", TMT_CCF_COMPILE },
};

/* Joined spellings, matched by prefix in order (first match wins) */
static const flag_rule k_prefix_flags[] = {
  { "-Wp,", TMT_CCF_PARSE }, { "-Wa,", TMT_CCF_COMPILE }, { "-Wl,", TMT_CCF_DROP },
  { "-Wno-", TMT_CCF_PARSE }, { "-W", TMT_CCF_DROP }, { "-pedantic", TMT_CCF_DROP }, { "--pedantic", TMT_CCF_DROP },
  { "-M", TMT_CCF_DROP }, { "-l", TMT_CCF_DROP }, { "-L", TMT_CCF_DROP },
  { "-shared", TMT_CCF_DROP }, { "-static", TMT_CCF_DROP }, { "-nostdlib", TMT_CCF_DROP },
  { "-fuse-ld=", TMT_CCF_DROP }, { "--ld-path=", TMT_CCF_DROP }, { "-rtlib=", TMT_CCF_DROP },
  { "--rtlib=", TMT_CCF_DROP }, { "-unwindlib=", TMT_CCF_DROP }, { "--unwindlib=", TMT_CCF_DROP },
  { "-g", TMT_CCF_COMPILE }, { "-flto", TMT_CCF_COMPILE }, { "-fno-lto", TMT_CCF_COMPILE },
  { "-fprofile", TMT_CCF_COMPILE }, { "-fno-profile", TMT_CCF_COMPILE },
  { "-fcoverage", TMT_CCF_COMPILE }, { "-fno-coverage", TMT_CCF_COMPILE },
  { "-fplugin", TMT_CCF_COMPILE }, { "-fpass-plugin", TMT_CCF_COMPILE },
  { "-fdiagnostics", TMT_CCF_COMPILE }, { "-fno-diagnostics", TMT_CCF_COMPILE },
  { "-fmessage-length", TMT_CCF_COMPILE }, { "-fmax-errors", TMT_CCF_COMPILE },
  { "-ftime-", TMT_CCF_COMPILE }, { "-fcrash-", TMT_CCF_COMPILE },
  { "-fsave-optimization-record", TMT_CCF_COMPILE }, { "-save-temps", TMT_CCF_COMPILE },
  { "-specs=", TMT_CCF_COMPILE }, { "--param=", TMT_CCF_COMPILE }, { "-B", TMT_CCF_COMPILE },
  { "--driver-mode=", TMT_CCF_COMPILE },
  /* -Xarch_<arch> <flag> applies <flag> when compiling for <arch>; libclang honours it too */
  { "-Xarch_", TMT_CCF_PARSE },
};

#define COUNT_OF(a) (sizeof(a) / sizeof((a)[0]))

/* What an option of the preprocessor or the driver has to do with dependency files:
     'G' writes one beside the compile (-MD, -MMD)    'L' lists them instead of compiling (-M, -MM)
     'F' names the file (-MF)                         'T' names a target (-MT, -MQ)
     'P' changes what is written (-MP, -MG, -MV)       0  nothing
   *joined: the value of F and T when it is in the same argument (-MFfoo.d), NULL when it is the
   next one. tmt_cc.c declares this one itself */
char tmt_cc_dep_option(const char *opt, const char **joined);

char tmt_cc_dep_option(const char *opt, const char **joined) {
  static const struct { const char *name; char kind; } k_opts[] = {
    { "-MD", 'G' }, { "-MMD", 'G' }, { "--write-dependencies", 'G' }, { "--write-user-dependencies", 'G' },
    { "-M", 'L' }, { "-MM", 'L' }, { "--dependencies", 'L' }, { "--user-dependencies", 'L' },
    { "-MP", 'P' }, { "-MG", 'P' }, { "-MV", 'P' }, { "--print-missing-file-dependencies", 'P' },
  };
  *joined = NULL;
  for (size_t i = 0; i < COUNT_OF(k_opts); i++) {
    if (strcmp(opt, k_opts[i].name) == 0) return k_opts[i].kind;
  }
  if (strncmp(opt, "-MF", 3) != 0 && strncmp(opt, "-MT", 3) != 0 && strncmp(opt, "-MQ", 3) != 0) return 0;
  if (opt[3]) *joined = opt + 3;
  return opt[2] == 'F' ? 'F' : 'T';
}

/* Whether a -Wp, argument holds dependency options (and their values) and nothing else */
static bool only_dependency_options(const char *wp) {
  const char *p = wp + 4;
  char before = 0; /* the option whose value may come next */
  while (*p) {
    char tok[48]; /* longer than any option without a joined value */
    size_t len = strcspn(p, ",");
    size_t n = len < sizeof(tok) - 1 ? len : sizeof(tok) - 1;
    memcpy(tok, p, n);
    tok[n] = '\0';
    bool value = before == 'F' || before == 'T' || (before == 'G' && (tok[0] != '-' || !tok[1]));
    before = 0;
    if (!value) {
      const char *joined;
      char kind = tmt_cc_dep_option(tok, &joined);
      if (!kind) return false;
      if (!joined) before = kind;
    }
    p += len;
    if (*p == ',') p++;
  }
  return wp[4] != '\0';
}

int tmt_cc_flag_class(const char *flag, int *value_args) {
  *value_args = 0;
  if (strncmp(flag, "-Wp,", 4) == 0 && only_dependency_options(flag)) return TMT_CCF_DROP;
  for (size_t i = 0; i < COUNT_OF(k_value_flags); i++) {
    if (strcmp(flag, k_value_flags[i].name) == 0) {
      *value_args = 1;
      return k_value_flags[i].cls;
    }
  }
  for (size_t i = 0; i < COUNT_OF(k_exact_flags); i++) {
    if (strcmp(flag, k_exact_flags[i].name) == 0) return k_exact_flags[i].cls;
  }
  for (size_t i = 0; i < COUNT_OF(k_prefix_flags); i++) {
    const char *p = k_prefix_flags[i].name;
    if (strncmp(flag, p, strlen(p)) == 0) {
      /* -Xarch_<arch> takes the flag it applies to as its value */
      if (strcmp(p, "-Xarch_") == 0) *value_args = 1;
      return k_prefix_flags[i].cls;
    }
  }
  return TMT_CCF_PARSE;
}

bool tmt_cc_flag_conservative(const char *flag) {
  /* -O too: it selects code through __OPTIMIZE__, and libclang accepts every level */
  return strncmp(flag, "-I", 2) == 0 || strncmp(flag, "-D", 2) == 0 || strncmp(flag, "-U", 2) == 0 ||
         strncmp(flag, "-O", 2) == 0 ||
         strncmp(flag, "-std=", 5) == 0 || strcmp(flag, "-isysroot") == 0 ||
         strcmp(flag, "-isystem") == 0 || strcmp(flag, "-iquote") == 0 ||
         strcmp(flag, "-include") == 0 || strcmp(flag, "-imacros") == 0 ||
         strcmp(flag, "-idirafter") == 0 || strcmp(flag, "-pthread") == 0;
}
