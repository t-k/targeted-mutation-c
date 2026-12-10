#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "tmt_internal.h"

/* libclang 21 marks parts of its header deprecated (CXRemapping), which GCC reports from the
   header itself under -Werror; none of them is used here */
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
#include <clang-c/Index.h>
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Dynamic libclang function table so the binary works across Homebrew LLVM / CLT / Linux */
typedef struct libclang_api_s {
  void *handle;
  CXIndex (*createIndex)(int, int);
  void (*disposeIndex)(CXIndex);
  enum CXErrorCode (*parseTranslationUnit2)(
    CXIndex, const char *, const char *const *, int,
    struct CXUnsavedFile *, unsigned, unsigned, CXTranslationUnit *);
  void (*disposeTranslationUnit)(CXTranslationUnit);
  unsigned (*getNumDiagnostics)(CXTranslationUnit);
  CXDiagnostic (*getDiagnostic)(CXTranslationUnit, unsigned);
  enum CXDiagnosticSeverity (*getDiagnosticSeverity)(CXDiagnostic);
  void (*disposeDiagnostic)(CXDiagnostic);
  CXString (*formatDiagnostic)(CXDiagnostic, unsigned);
  unsigned (*defaultDiagnosticDisplayOptions)(void);
  CXCursor (*getTranslationUnitCursor)(CXTranslationUnit);
  unsigned (*visitChildren)(CXCursor, CXCursorVisitor, CXClientData);
  enum CXCursorKind (*getCursorKind)(CXCursor);
  CXString (*getCursorSpelling)(CXCursor);
  const char *(*getCString)(CXString);
  void (*disposeString)(CXString);
  CXSourceRange (*getCursorExtent)(CXCursor);
  CXSourceLocation (*getRangeStart)(CXSourceRange);
  CXSourceLocation (*getRangeEnd)(CXSourceRange);
  void (*getSpellingLocation)(CXSourceLocation, CXFile *, unsigned *, unsigned *, unsigned *);
  void (*getExpansionLocation)(CXSourceLocation, CXFile *, unsigned *, unsigned *, unsigned *);
  int (*Location_isFromMainFile)(CXSourceLocation);
  int (*Location_isInSystemHeader)(CXSourceLocation);
  CXString (*getFileName)(CXFile);
  CXFile (*getFile)(CXTranslationUnit, const char *);
  int (*File_isEqual)(CXFile, CXFile);
  CXType (*getCursorType)(CXCursor);
  CXType (*getCanonicalType)(CXType);
  long long (*Type_getSizeOf)(CXType);
  unsigned (*isVolatileQualifiedType)(CXType);
  enum CXBinaryOperatorKind (*getCursorBinaryOperatorKind)(CXCursor);
  enum CXUnaryOperatorKind (*getCursorUnaryOperatorKind)(CXCursor);
  CXEvalResult (*Cursor_Evaluate)(CXCursor);
  CXEvalResultKind (*EvalResult_getKind)(CXEvalResult);
  unsigned (*EvalResult_isUnsignedInt)(CXEvalResult);
  unsigned long long (*EvalResult_getAsUnsigned)(CXEvalResult);
  long long (*EvalResult_getAsLongLong)(CXEvalResult);
  void (*EvalResult_dispose)(CXEvalResult);
  void (*tokenize)(CXTranslationUnit, CXSourceRange, CXToken **, unsigned *);
  void (*disposeTokens)(CXTranslationUnit, CXToken *, unsigned);
  CXSourceLocation (*getTokenLocation)(CXTranslationUnit, CXToken);
  CXSourceRange (*getTokenExtent)(CXTranslationUnit, CXToken);
  CXString (*getTokenSpelling)(CXTranslationUnit, CXToken);
} libclang_api;

static libclang_api g_lc;
static int g_lc_loaded = 0;
#ifdef __APPLE__
/* Compiler builtin headers (stdbool.h, stddef.h, ...) shipped next to the loaded libclang, and
   the macOS SDK; both empty when not found */
static char g_builtin_include[PATH_MAX];
static char g_macos_sdk[PATH_MAX];

/* <libdir>/clang/<version>/include of the libclang that was loaded. A dlopen()ed libclang does
   not always find its own resource directory (Homebrew LLVM), and then every #include of a
   compiler-provided header is a fatal parse error. */
static void locate_builtin_include(const char *lib_path) {
  char resolved[PATH_MAX];
  if (!realpath(lib_path, resolved)) return;
  char *slash = strrchr(resolved, '/');
  if (!slash) return;
  *slash = '\0';
  char clang_dir[PATH_MAX];
  if (snprintf(clang_dir, sizeof(clang_dir), "%s/clang", resolved) >= (int)sizeof(clang_dir)) return;
  DIR *d = opendir(clang_dir);
  if (!d) return;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (de->d_name[0] == '.') continue;
    char probe[PATH_MAX], inc[PATH_MAX];
    if (snprintf(inc, sizeof(inc), "%s/%s/include", clang_dir, de->d_name) >= (int)sizeof(inc)) continue;
    if (snprintf(probe, sizeof(probe), "%s/stddef.h", inc) >= (int)sizeof(probe)) continue;
    /* Several versions side by side: take the highest name */
    if (access(probe, R_OK) == 0 && strcmp(inc, g_builtin_include) > 0) {
      snprintf(g_builtin_include, sizeof(g_builtin_include), "%s", inc);
    }
  }
  closedir(d);
}

static void locate_macos_sdk(void) {
  const char *env_sdk = getenv("SDKROOT");
  const char *candidates[] = {
    env_sdk,
    "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk",
    "/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk",
  };
  for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
    if (!candidates[i] || !candidates[i][0] || strlen(candidates[i]) >= sizeof(g_macos_sdk)) continue;
    if (access(candidates[i], R_OK) == 0) {
      snprintf(g_macos_sdk, sizeof(g_macos_sdk), "%s", candidates[i]);
      return;
    }
  }
}
#endif

static int load_libclang(void) {
  if (g_lc_loaded) return g_lc.handle ? 0 : -1;
  g_lc_loaded = 1;

  const char *env_path = getenv("TMT_LIBCLANG");
  const char *candidates[] = {
    env_path,
    "/opt/homebrew/opt/llvm@22/lib/libclang.dylib",
    "/opt/homebrew/opt/llvm/lib/libclang.dylib",
    "/usr/local/opt/llvm/lib/libclang.dylib",
    "/Library/Developer/CommandLineTools/usr/lib/libclang.dylib",
    "/Applications/Xcode.app/Contents/Frameworks/libclang.dylib",
    "libclang.so",
    "libclang.so.1",
    "libclang-22.so.1",
    "libclang-21.so.1",
    "libclang-20.so.1",
    "libclang-19.so.1",
    "libclang-18.so.1",
    "libclang-17.so.1",
    "/usr/lib/llvm-18/lib/libclang.so.1",
    "/usr/lib/x86_64-linux-gnu/libclang-18.so.1",
    "/usr/lib/aarch64-linux-gnu/libclang-18.so.1"
  };

  for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
    if (!candidates[i] || !candidates[i][0]) continue;
    void *h = dlopen(candidates[i], RTLD_LAZY | RTLD_LOCAL);
    if (h) {
      /* Verify modern libclang with clang_getCursorBinaryOperatorKind */
      if (dlsym(h, "clang_getCursorBinaryOperatorKind") != NULL) {
        g_lc.handle = h;
#ifdef __APPLE__
        locate_builtin_include(candidates[i]);
        locate_macos_sdk();
#endif
        break;
      }
      dlclose(h);
    }
  }
  if (!g_lc.handle) return -1;

#define LOAD_SYM(field, sym) \
  do { \
    *(void **)(&g_lc.field) = dlsym(g_lc.handle, #sym); \
    if (!g_lc.field) { dlclose(g_lc.handle); g_lc.handle = NULL; return -1; } \
  } while (0)

  LOAD_SYM(createIndex, clang_createIndex);
  LOAD_SYM(disposeIndex, clang_disposeIndex);
  LOAD_SYM(parseTranslationUnit2, clang_parseTranslationUnit2);
  LOAD_SYM(disposeTranslationUnit, clang_disposeTranslationUnit);
  LOAD_SYM(getNumDiagnostics, clang_getNumDiagnostics);
  LOAD_SYM(getDiagnostic, clang_getDiagnostic);
  LOAD_SYM(getDiagnosticSeverity, clang_getDiagnosticSeverity);
  LOAD_SYM(disposeDiagnostic, clang_disposeDiagnostic);
  LOAD_SYM(formatDiagnostic, clang_formatDiagnostic);
  LOAD_SYM(defaultDiagnosticDisplayOptions, clang_defaultDiagnosticDisplayOptions);
  LOAD_SYM(getTranslationUnitCursor, clang_getTranslationUnitCursor);
  LOAD_SYM(visitChildren, clang_visitChildren);
  LOAD_SYM(getCursorKind, clang_getCursorKind);
  LOAD_SYM(getCursorSpelling, clang_getCursorSpelling);
  LOAD_SYM(getCString, clang_getCString);
  LOAD_SYM(disposeString, clang_disposeString);
  LOAD_SYM(getCursorExtent, clang_getCursorExtent);
  LOAD_SYM(getRangeStart, clang_getRangeStart);
  LOAD_SYM(getRangeEnd, clang_getRangeEnd);
  LOAD_SYM(getSpellingLocation, clang_getSpellingLocation);
  LOAD_SYM(getExpansionLocation, clang_getExpansionLocation);
  LOAD_SYM(Location_isFromMainFile, clang_Location_isFromMainFile);
  LOAD_SYM(Location_isInSystemHeader, clang_Location_isInSystemHeader);
  LOAD_SYM(getFileName, clang_getFileName);
  LOAD_SYM(getFile, clang_getFile);
  LOAD_SYM(File_isEqual, clang_File_isEqual);
  LOAD_SYM(getCursorType, clang_getCursorType);
  LOAD_SYM(getCanonicalType, clang_getCanonicalType);
  LOAD_SYM(Type_getSizeOf, clang_Type_getSizeOf);
  LOAD_SYM(isVolatileQualifiedType, clang_isVolatileQualifiedType);
  LOAD_SYM(getCursorBinaryOperatorKind, clang_getCursorBinaryOperatorKind);
  LOAD_SYM(getCursorUnaryOperatorKind, clang_getCursorUnaryOperatorKind);
  LOAD_SYM(Cursor_Evaluate, clang_Cursor_Evaluate);
  LOAD_SYM(EvalResult_getKind, clang_EvalResult_getKind);
  LOAD_SYM(EvalResult_isUnsignedInt, clang_EvalResult_isUnsignedInt);
  LOAD_SYM(EvalResult_getAsUnsigned, clang_EvalResult_getAsUnsigned);
  LOAD_SYM(EvalResult_getAsLongLong, clang_EvalResult_getAsLongLong);
  LOAD_SYM(EvalResult_dispose, clang_EvalResult_dispose);
  LOAD_SYM(tokenize, clang_tokenize);
  LOAD_SYM(disposeTokens, clang_disposeTokens);
  LOAD_SYM(getTokenLocation, clang_getTokenLocation);
  LOAD_SYM(getTokenExtent, clang_getTokenExtent);
  LOAD_SYM(getTokenSpelling, clang_getTokenSpelling);
#undef LOAD_SYM
  return 0;
}

typedef struct scan_ctx_s {
  CXTranslationUnit tu;
  CXFile main_file;
  const char *src;
  size_t src_len;
  tmt_ignore_map ignores;
  const char *rel_path;
  const tmt_scan_opts *opts;
  tmt_site_list *out;
  char current_fn[128];
  int in_const_ctx;
  uint32_t fn_occ_counter;
  /* Occurrences of the rules judged by rebuilding the source (arithmetic, bitwise, unary, conditions,
     return values, statements, compound assignments, increments): counted apart, so that the
     occurrences, and the ids, of the comparison and logical mutants stay what they were */
  uint32_t fn_occ_src;
  /* The written spans (expansion offsets) of the operators around the cursor being visited */
  unsigned enclosing_s[256], enclosing_e[256];
  int n_enclosing;
  /* The operators already taken (start and operator offsets): GNU a ?: b holds its condition more
     than once in the tree */
  unsigned *seen_s, *seen_op;
  size_t n_seen, cap_seen;
} scan_ctx;

typedef struct child_pair_s {
  CXCursor c[2];
  int count;
} child_pair;

static enum CXChildVisitResult collect_two_children(CXCursor c, CXCursor parent, CXClientData data) {
  (void)parent;
  child_pair *cp = (child_pair *)data;
  if (cp->count < 2) cp->c[cp->count++] = c;
  return CXChildVisit_Continue;
}

typedef struct side_effect_check_s {
  bool unsafe;
} side_effect_check;

static enum CXChildVisitResult check_side_effect_visitor(CXCursor c, CXCursor parent, CXClientData data) {
  (void)parent;
  side_effect_check *st = (side_effect_check *)data;
  enum CXCursorKind k = g_lc.getCursorKind(c);
  CXType ty = g_lc.getCursorType(c);
  CXType canon = g_lc.getCanonicalType(ty);
  if (g_lc.isVolatileQualifiedType(ty) || g_lc.isVolatileQualifiedType(canon) || canon.kind == CXType_Atomic) {
    st->unsafe = true;
    return CXChildVisit_Break;
  }
  if (k == CXCursor_CallExpr || k == CXCursor_CompoundAssignOperator || k == CXCursor_AsmStmt) {
    st->unsafe = true;
    return CXChildVisit_Break;
  }
  if (k == CXCursor_BinaryOperator) {
    enum CXBinaryOperatorKind bk = g_lc.getCursorBinaryOperatorKind(c);
    if (bk >= CXBinaryOperator_Assign && bk <= CXBinaryOperator_OrAssign) {
      st->unsafe = true;
      return CXChildVisit_Break;
    }
  }
  if (k == CXCursor_UnaryOperator) {
    enum CXUnaryOperatorKind uk = g_lc.getCursorUnaryOperatorKind(c);
    if (uk == CXUnaryOperator_PostInc || uk == CXUnaryOperator_PostDec ||
        uk == CXUnaryOperator_PreInc || uk == CXUnaryOperator_PreDec) {
      st->unsafe = true;
      return CXChildVisit_Break;
    }
  }
  return CXChildVisit_Recurse;
}

static bool subtree_has_side_effect(CXCursor c) {
  side_effect_check st = { false };
  check_side_effect_visitor(c, c, &st);
  if (st.unsafe) return true;
  g_lc.visitChildren(c, check_side_effect_visitor, &st);
  return st.unsafe;
}

/* Classify canonical C type into TMT domain after usual arithmetic conversions */
static bool is_unsigned_kind(enum CXTypeKind k) {
  return k == CXType_Bool || k == CXType_Char_U || k == CXType_UChar ||
         k == CXType_UShort || k == CXType_UInt || k == CXType_ULong || k == CXType_ULongLong;
}

static bool is_signed_kind(enum CXTypeKind k) {
  return k == CXType_Char_S || k == CXType_SChar || k == CXType_Short ||
         k == CXType_Int || k == CXType_Long || k == CXType_LongLong || k == CXType_Enum;
}

static uint32_t classify_common_domain(CXCursor lhs, CXCursor rhs, bool *is_unsigned) {
  CXType lt = g_lc.getCanonicalType(g_lc.getCursorType(lhs));
  CXType rt = g_lc.getCanonicalType(g_lc.getCursorType(rhs));
  *is_unsigned = false;

  if (lt.kind == CXType_Pointer || rt.kind == CXType_Pointer) {
    return TMT_DOM_PTR;
  }
  if (lt.kind == CXType_Double || rt.kind == CXType_Double) {
    return TMT_DOM_F64;
  }
  if (lt.kind == CXType_Float || rt.kind == CXType_Float) {
    return TMT_DOM_F32;
  }
  if (lt.kind == CXType_LongDouble || rt.kind == CXType_LongDouble ||
      lt.kind == CXType_Int128 || rt.kind == CXType_Int128 ||
      lt.kind == CXType_UInt128 || rt.kind == CXType_UInt128 ||
      lt.kind == CXType_Complex || rt.kind == CXType_Complex) {
    return 0; /* unsupported */
  }

  /* Clang's implicit casts already normalize lhs/rhs to the common type (C11 §6.3.1.8). */
  CXType common = lt;
  long long sz_l = g_lc.Type_getSizeOf(lt);
  long long sz_r = g_lc.Type_getSizeOf(rt);
  if (sz_r > sz_l) common = rt;
  else if (sz_r == sz_l && is_unsigned_kind(rt.kind)) common = rt;

  long long sz = g_lc.Type_getSizeOf(common);
  bool uns = is_unsigned_kind(common.kind);
  bool sgn = is_signed_kind(common.kind);
  if (!uns && !sgn) return 0;

  /* Integer promotions: anything narrower than 4 bytes promotes to signed int (I32). */
  if (sz < 4) {
    *is_unsigned = false;
    return TMT_DOM_I32;
  }
  if (sz == 4) {
    *is_unsigned = uns;
    return uns ? TMT_DOM_U32 : TMT_DOM_I32;
  }
  if (sz == 8) {
    *is_unsigned = uns;
    return uns ? TMT_DOM_U64 : TMT_DOM_I64;
  }
  return 0;
}

static const char *strip_dot_slash(const char *p) {
  while (p[0] == '.' && p[1] == '/') p += 2;
  return p;
}

static bool line_in_ranges(const scan_ctx *ctx, uint32_t line) {
  if (ctx->opts->line_range_count <= 0) return true;
  const char *rel = strip_dot_slash(ctx->rel_path);
  for (int i = 0; i < ctx->opts->line_range_count; i++) {
    const tmt_line_range *r = &ctx->opts->line_ranges[i];
    if (tmt_path_matches_pattern(ctx->opts->project_root, r->path, rel)) {
      if (line >= r->first && line <= r->last) return true;
    }
  }
  return false;
}

/* Set the site's tmt:ignore directives (see tmt_ignore_map) and mark it ignored when they cover
   every mutant of it. Directives are matched per mutant (tmt_ignore_spec_match). */
static void apply_inline_ignore(const tmt_ignore_map *map, uint32_t s_off, tmt_site *site) {
  size_t e_off = site->end_off > s_off ? site->end_off : s_off;
  tmt_ignore_map_apply(map, s_off, e_off, site->ignore_spec, sizeof(site->ignore_spec));
  char reason[128];
  if (tmt_ignore_spec_covers_all(site->ignore_spec, site->col, reason)) {
    site->ignored = 1;
    snprintf(site->ignore_reason, sizeof(site->ignore_reason), "%s", reason);
  }
}

static bool loc_in_file_offset(CXSourceLocation loc, CXFile expect_file, unsigned *out_off, unsigned *out_line, unsigned *out_col) {
  CXFile ef = NULL;
  unsigned line = 0, col = 0, off = 0;
  g_lc.getExpansionLocation(loc, &ef, &line, &col, &off);
  if (!ef || !g_lc.File_isEqual(ef, expect_file)) return false;
  if (out_off) *out_off = off;
  if (out_line) *out_line = line;
  if (out_col) *out_col = col;
  return true;
}

/* Verify operator token exists literally in source at expansion range and range does not straddle macro boundary.
   The operator is the first top-level expected_op token that starts at or after op_min_off: the end of the
   left operand, so that in a && b && c the outer node finds its own && and not the one inside a && b */
/* Whether src[a, b) holds a line that starts with '#' after blanks and block comments (a comment
   counts as a blank there: "/" "* why *" "/ #if X" is a directive) */
static bool span_has_directive(const char *src, unsigned a, unsigned b) {
  for (unsigned i = a; i < b; i++) {
    if (src[i] != '\n') continue;
    unsigned j = i + 1;
    for (;;) {
      while (j < b && (src[j] == ' ' || src[j] == '\t' || src[j] == '\f' || src[j] == '\v')) j++;
      if (j + 1 < b && src[j] == '/' && src[j + 1] == '*') {
        unsigned k = j + 2;
        while (k + 1 < b && !(src[k] == '*' && src[k + 1] == '/')) k++;
        if (k + 1 >= b) break;
        j = k + 2;
        continue;
      }
      if (j + 1 < b && src[j] == '\\' && src[j + 1] == '\n') {
        j += 2; /* a line splice */
        continue;
      }
      break;
    }
    if (j < b && src[j] == '#') return true;
  }
  return false;
}

static bool verify_tokens_non_macro(scan_ctx *ctx, CXSourceRange range, const char *expected_op, uint32_t op_min_off,
                                    uint32_t *op_start, uint32_t *op_end) {
  CXSourceLocation rstart = g_lc.getRangeStart(range);
  CXSourceLocation rend = g_lc.getRangeEnd(range);
  CXFile base_file = NULL, end_file = NULL;
  unsigned e_s = 0, e_e = 0;
  g_lc.getExpansionLocation(rstart, &base_file, NULL, NULL, &e_s);
  g_lc.getExpansionLocation(rend, &end_file, NULL, NULL, &e_e);
  if (!base_file || !end_file || !g_lc.File_isEqual(base_file, end_file) || e_s >= e_e) {
    return false;
  }

  /* Reject if the expression itself was generated from inside a function-like macro invocation
     where start and end collapse to the same expansion token or spelling != expansion for the op */
  CXToken *tokens = NULL;
  unsigned ntok = 0;
  g_lc.tokenize(ctx->tu, range, &tokens, &ntok);
  if (!tokens || ntok == 0) return false;

  bool found_op = (expected_op == NULL);
  int paren_depth = 0;
  for (unsigned i = 0; i < ntok; i++) {
    CXSourceLocation tloc = g_lc.getTokenLocation(ctx->tu, tokens[i]);
    if (g_lc.Location_isInSystemHeader(tloc)) { g_lc.disposeTokens(ctx->tu, tokens, ntok); return false; }
    CXFile ef = NULL;
    unsigned eo = 0;
    g_lc.getExpansionLocation(tloc, &ef, NULL, NULL, &eo);
    if (!ef || !g_lc.File_isEqual(ef, base_file)) { g_lc.disposeTokens(ctx->tu, tokens, ntok); return false; }

    CXString sp = g_lc.getTokenSpelling(ctx->tu, tokens[i]);
    const char *ts = g_lc.getCString(sp);
    if (ts) {
      if (strcmp(ts, "(") == 0) paren_depth++;
      else if (strcmp(ts, ")") == 0 && paren_depth > 0) paren_depth--;
      else if (expected_op && paren_depth == 0 && !found_op && strcmp(ts, expected_op) == 0) {
        CXSourceRange tr = g_lc.getTokenExtent(ctx->tu, tokens[i]);
        unsigned os = 0, oe = 0, so = 0;
        CXFile sf = NULL;
        g_lc.getSpellingLocation(g_lc.getRangeStart(tr), &sf, NULL, NULL, &so);
        g_lc.getExpansionLocation(g_lc.getRangeStart(tr), NULL, NULL, NULL, &os);
        g_lc.getExpansionLocation(g_lc.getRangeEnd(tr), NULL, NULL, NULL, &oe);
        /* Operator token itself must not come from a macro expansion */
        if (os < op_min_off) {
          /* inside the left operand: not this node's operator */
        } else if (sf && g_lc.File_isEqual(sf, base_file) && so == os && os < oe) {
          if (op_start) *op_start = os;
          if (op_end) *op_end = oe;
          found_op = true;
        }
      }
    }
    g_lc.disposeString(sp);
  }
  g_lc.disposeTokens(ctx->tu, tokens, ntok);
  return found_op;
}

static uint32_t binop_to_cmp_op(enum CXBinaryOperatorKind k) {
  switch (k) {
    case CXBinaryOperator_LT: return TMT_OP_LT;
    case CXBinaryOperator_LE: return TMT_OP_LE;
    case CXBinaryOperator_GT: return TMT_OP_GT;
    case CXBinaryOperator_GE: return TMT_OP_GE;
    case CXBinaryOperator_EQ: return TMT_OP_EQ;
    case CXBinaryOperator_NE: return TMT_OP_NE;
    default: return 0;
  }
}

static bool cursor_expands_in_main_file(const scan_ctx *ctx, CXSourceLocation loc) {
  if (!ctx->main_file) return g_lc.Location_isFromMainFile(loc) != 0;
  CXFile expansion_file = NULL;
  g_lc.getExpansionLocation(loc, &expansion_file, NULL, NULL, NULL);
  return expansion_file && g_lc.File_isEqual(expansion_file, ctx->main_file);
}

/* The spelling of an arithmetic or bitwise operator, or of a compound assignment (NULL: another) */
static const char *binop_spelling(enum CXBinaryOperatorKind bk) {
  switch (bk) {
    case CXBinaryOperator_LAnd: return "&&";
    case CXBinaryOperator_LOr: return "||";
    case CXBinaryOperator_Add: return "+";
    case CXBinaryOperator_Sub: return "-";
    case CXBinaryOperator_Mul: return "*";
    case CXBinaryOperator_Div: return "/";
    case CXBinaryOperator_Rem: return "%";
    case CXBinaryOperator_And: return "&";
    case CXBinaryOperator_Or: return "|";
    case CXBinaryOperator_Xor: return "^";
    case CXBinaryOperator_Shl: return "<<";
    case CXBinaryOperator_Shr: return ">>";
    case CXBinaryOperator_MulAssign: return "*=";
    case CXBinaryOperator_DivAssign: return "/=";
    case CXBinaryOperator_RemAssign: return "%=";
    case CXBinaryOperator_AddAssign: return "+=";
    case CXBinaryOperator_SubAssign: return "-=";
    case CXBinaryOperator_ShlAssign: return "<<=";
    case CXBinaryOperator_ShrAssign: return ">>=";
    case CXBinaryOperator_AndAssign: return "&=";
    case CXBinaryOperator_XorAssign: return "^=";
    case CXBinaryOperator_OrAssign: return "|=";
    default: return NULL;
  }
}

static bool type_is_pointer(CXCursor c) {
  CXType t = g_lc.getCanonicalType(g_lc.getCursorType(c));
  return t.kind == CXType_Pointer || t.kind == CXType_BlockPointer || t.kind == CXType_ConstantArray ||
         t.kind == CXType_IncompleteArray || t.kind == CXType_VariableArray;
}

static bool type_is_floating(CXCursor c) {
  CXType t = g_lc.getCanonicalType(g_lc.getCursorType(c));
  return t.kind == CXType_Float || t.kind == CXType_Double || t.kind == CXType_LongDouble || t.kind == CXType_Half ||
         t.kind == CXType_Float16 || t.kind == CXType_Float128 || t.kind == CXType_Complex;
}

/* A scalar that 0 can stand for (an integer, an enum, a pointer, a floating value) */
static bool type_is_scalar(CXCursor c) {
  CXType t = g_lc.getCanonicalType(g_lc.getCursorType(c));
  return (t.kind >= CXType_Bool && t.kind <= CXType_LongDouble) || t.kind == CXType_Enum || type_is_pointer(c) ||
         type_is_floating(c);
}

/* tmtc's code of an arithmetic or bitwise operator, or of a compound assignment's operator (0: none) */
static uint32_t src_op_code(enum CXBinaryOperatorKind bk) {
  switch (bk) {
    case CXBinaryOperator_Add: case CXBinaryOperator_AddAssign: return TMT_SRC_ADD;
    case CXBinaryOperator_Sub: case CXBinaryOperator_SubAssign: return TMT_SRC_SUB;
    case CXBinaryOperator_Mul: case CXBinaryOperator_MulAssign: return TMT_SRC_MUL;
    case CXBinaryOperator_Div: case CXBinaryOperator_DivAssign: return TMT_SRC_DIV;
    case CXBinaryOperator_Rem: case CXBinaryOperator_RemAssign: return TMT_SRC_REM;
    case CXBinaryOperator_And: case CXBinaryOperator_AndAssign: return TMT_SRC_AND;
    case CXBinaryOperator_Or: case CXBinaryOperator_OrAssign: return TMT_SRC_OR;
    case CXBinaryOperator_Xor: case CXBinaryOperator_XorAssign: return TMT_SRC_XOR;
    case CXBinaryOperator_Shl: case CXBinaryOperator_ShlAssign: return TMT_SRC_SHL;
    case CXBinaryOperator_Shr: case CXBinaryOperator_ShrAssign: return TMT_SRC_SHR;
    default: return 0;
  }
}

/* The operand flags kept above the operator kind in site.op (TMT_SRC_* in tmt_internal.h) */
static uint32_t operand_flags(CXCursor lhs, CXCursor rhs) {
  uint32_t f = 0;
  if (type_is_pointer(lhs)) f |= TMT_SRC_LHS_PTR;
  if (type_is_pointer(rhs)) f |= TMT_SRC_RHS_PTR;
  if (type_is_floating(lhs) || type_is_floating(rhs)) f |= TMT_SRC_FLOAT;
  return f;
}

/* Every token of the span written where it stands in the main file: none from a macro's body or a
   macro argument (what a rewrite of the span would change is then this text) */
static bool span_is_written(scan_ctx *ctx, CXSourceRange range) {
  CXToken *tokens = NULL;
  unsigned ntok = 0;
  g_lc.tokenize(ctx->tu, range, &tokens, &ntok);
  if (!tokens || ntok == 0) return false;
  bool ok = true;
  for (unsigned i = 0; i < ntok && ok; i++) {
    CXSourceLocation tloc = g_lc.getTokenLocation(ctx->tu, tokens[i]);
    CXFile sf = NULL, ef = NULL;
    unsigned so = 0, eo = 0;
    g_lc.getSpellingLocation(tloc, &sf, NULL, NULL, &so);
    g_lc.getExpansionLocation(tloc, &ef, NULL, NULL, &eo);
    ok = sf && ef && g_lc.File_isEqual(sf, ef) && so == eo &&
         (!ctx->main_file || g_lc.File_isEqual(ef, ctx->main_file));
  }
  g_lc.disposeTokens(ctx->tu, tokens, ntok);
  return ok;
}

typedef struct child_list_s {
  CXCursor c[8];
  int count;
} child_list;

static enum CXChildVisitResult collect_children(CXCursor c, CXCursor parent, CXClientData data) {
  (void)parent;
  child_list *cl = (child_list *)data;
  if (cl->count < 8) cl->c[cl->count] = c;
  cl->count++;
  return CXChildVisit_Continue;
}

static bool cursor_span(scan_ctx *ctx, CXCursor c, unsigned *s_off, unsigned *e_off) {
  CXSourceRange r = g_lc.getCursorExtent(c);
  CXFile f = NULL;
  g_lc.getExpansionLocation(g_lc.getRangeStart(r), &f, NULL, NULL, s_off);
  g_lc.getExpansionLocation(g_lc.getRangeEnd(r), NULL, NULL, NULL, e_off);
  return f && *s_off < *e_off && *e_off <= ctx->src_len;
}

/* A site of a rule judged by rebuilding the source: node's written span (operand, op_str's token
   within it when given), when it lies in the range, holds no preprocessor line and fits the
   record whole */
static void push_source_site(scan_ctx *ctx, CXCursor node, uint32_t rule, uint32_t op, const char *op_str,
                             const CXCursor *operand) {
  CXSourceRange range = g_lc.getCursorExtent(node);
  unsigned s_off = 0, e_off = 0, line = 0, col = 0;
  CXFile f = NULL;
  g_lc.getExpansionLocation(g_lc.getRangeStart(range), &f, &line, &col, &s_off);
  g_lc.getExpansionLocation(g_lc.getRangeEnd(range), NULL, NULL, NULL, &e_off);
  if (!f || (ctx->main_file && !g_lc.File_isEqual(f, ctx->main_file)) || s_off >= e_off || e_off > ctx->src_len) return;
  uint32_t op_s = 0, op_e = 0;
  if (!span_is_written(ctx, range) || !verify_tokens_non_macro(ctx, range, op_str, 0, &op_s, &op_e) ||
      span_has_directive(ctx->src, s_off, e_off)) {
    if (line_in_ranges(ctx, line)) ctx->out->skipped_macro++;
    return;
  }
  uint32_t occ = ++ctx->fn_occ_src;
  if (!line_in_ranges(ctx, line)) {
    ctx->out->skipped_out_of_range++;
    return;
  }
  tmt_site site;
  memset(&site, 0, sizeof(site));
  if (e_off - s_off >= sizeof(site.expr_text)) return; /* a rewrite of a cut text would be refused */
  site.rule = rule;
  site.op = op;
  site.start_off = s_off;
  site.end_off = e_off;
  site.op_start_off = op_str ? op_s : s_off;
  site.op_end_off = op_str ? op_e : s_off;
  unsigned ls = s_off, le = e_off;
  if (operand && !cursor_span(ctx, *operand, &ls, &le)) return;
  if (ls < s_off || le > e_off) return;
  site.lhs_start_off = ls;
  site.lhs_end_off = le;
  site.line = line;
  site.col = col;
  site.occurrence = occ;
  site.probe_eligible = 0; /* evaluated via isolated source replay */
  snprintf(site.file, sizeof(site.file), "%s", ctx->rel_path);
  snprintf(site.enclosing_fn, sizeof(site.enclosing_fn), "%s", ctx->current_fn);
  memcpy(site.expr_text, ctx->src + s_off, e_off - s_off);
  site.expr_text[e_off - s_off] = '\0';
  apply_inline_ignore(&ctx->ignores, s_off, &site);
  tmt_site_list_push(ctx->out, &site);
}

/* The source-rebuilt rules on statements and expressions other than binary operators */
static void scan_source_rules(scan_ctx *ctx, CXCursor cursor, enum CXCursorKind kind) {
  child_list cl = { .count = 0 };
  if (kind == CXCursor_UnaryOperator) {
    enum CXUnaryOperatorKind uk = g_lc.getCursorUnaryOperatorKind(cursor);
    g_lc.visitChildren(cursor, collect_children, &cl);
    if (cl.count != 1) return;
    if (uk == CXUnaryOperator_Minus) push_source_site(ctx, cursor, TMT_RULE_UNARY_OP, 1u, "-", &cl.c[0]);
    else if (uk == CXUnaryOperator_Not) push_source_site(ctx, cursor, TMT_RULE_UNARY_OP, 2u, "~", &cl.c[0]);
    else if (uk == CXUnaryOperator_LNot) push_source_site(ctx, cursor, TMT_RULE_UNARY_OP, 3u, "!", &cl.c[0]);
    else if (uk == CXUnaryOperator_PostInc || uk == CXUnaryOperator_PreInc) {
      push_source_site(ctx, cursor, TMT_RULE_INC_DEC, 1u, "++", &cl.c[0]);
    } else if (uk == CXUnaryOperator_PostDec || uk == CXUnaryOperator_PreDec) {
      push_source_site(ctx, cursor, TMT_RULE_INC_DEC, 2u, "--", &cl.c[0]);
    }
  } else if (kind == CXCursor_CompoundAssignOperator) {
    enum CXBinaryOperatorKind bk = g_lc.getCursorBinaryOperatorKind(cursor);
    g_lc.visitChildren(cursor, collect_children, &cl);
    const char *sp = binop_spelling(bk);
    if (cl.count == 2 && sp) {
      push_source_site(ctx, cursor, TMT_RULE_COMPOUND_ASSIGN, src_op_code(bk) | operand_flags(cl.c[0], cl.c[1]), sp, NULL);
    }
  } else if (kind == CXCursor_IfStmt || kind == CXCursor_WhileStmt || kind == CXCursor_DoStmt ||
             kind == CXCursor_ForStmt || kind == CXCursor_ConditionalOperator) {
    g_lc.visitChildren(cursor, collect_children, &cl);
    /* the condition: if (c) s [else s], while (c) s, do s while (c), c ? a : b, and the for statement
       whose three clauses are all written (with one left out, which one it was does not show) */
    int at = kind == CXCursor_DoStmt ? 1 : kind == CXCursor_ForStmt ? 1 : 0;
    bool known = kind == CXCursor_ForStmt ? cl.count == 4 : kind == CXCursor_ConditionalOperator ? cl.count == 3 :
                 kind == CXCursor_IfStmt ? cl.count >= 2 && cl.count <= 3 : cl.count == 2;
    if (known && at < cl.count && cl.count <= 8) {
      push_source_site(ctx, cl.c[at], TMT_RULE_COND_CONST, 0u, NULL, NULL);
    }
  } else if (kind == CXCursor_ReturnStmt) {
    g_lc.visitChildren(cursor, collect_children, &cl);
    if (cl.count == 1 && type_is_scalar(cl.c[0])) {
      push_source_site(ctx, cl.c[0], TMT_RULE_RETURN_VALUE, type_is_pointer(cl.c[0]) ? 1u : 0u, NULL, NULL);
    }
  } else if (kind == CXCursor_CompoundStmt) {
    /* an expression statement of the block that does something: a call, an assignment, an
       increment */
    g_lc.visitChildren(cursor, collect_children, &cl);
    for (int i = 0; i < cl.count && i < 8; i++) {
      enum CXCursorKind ck = g_lc.getCursorKind(cl.c[i]);
      bool acts = ck == CXCursor_CallExpr || ck == CXCursor_CompoundAssignOperator;
      if (ck == CXCursor_BinaryOperator) acts = g_lc.getCursorBinaryOperatorKind(cl.c[i]) == CXBinaryOperator_Assign;
      if (ck == CXCursor_UnaryOperator) {
        enum CXUnaryOperatorKind uk = g_lc.getCursorUnaryOperatorKind(cl.c[i]);
        acts = uk == CXUnaryOperator_PostInc || uk == CXUnaryOperator_PreInc || uk == CXUnaryOperator_PostDec ||
               uk == CXUnaryOperator_PreDec;
      }
      if (acts) push_source_site(ctx, cl.c[i], TMT_RULE_STMT_REMOVE, 0u, NULL, NULL);
    }
  }
}

static enum CXChildVisitResult ast_visit_node(CXCursor cursor, CXClientData data);

/* Visits a cursor; an operator's children are visited with its written span on the stack of
   enclosing operators */
static enum CXChildVisitResult ast_visit(CXCursor cursor, CXCursor parent, CXClientData data) {
  (void)parent;
  scan_ctx *ctx = (scan_ctx *)data;
  enum CXChildVisitResult r = ast_visit_node(cursor, data);
  enum CXCursorKind k = g_lc.getCursorKind(cursor);
  bool op = k == CXCursor_BinaryOperator || k == CXCursor_ConditionalOperator || k == CXCursor_CompoundAssignOperator;
  if (r == CXChildVisit_Recurse && k == CXCursor_UnexposedExpr) {
    /* GNU a ?: b (BinaryConditionalOperator) is unexposed; an implicit cast has one child */
    child_pair cp = { .count = 0 };
    g_lc.visitChildren(cursor, collect_two_children, &cp);
    op = cp.count >= 2;
  }
  if (r != CXChildVisit_Recurse || !op) return r;
  unsigned s_off = 0, e_off = 0;
  CXSourceRange range = g_lc.getCursorExtent(cursor);
  g_lc.getExpansionLocation(g_lc.getRangeStart(range), NULL, NULL, NULL, &s_off);
  g_lc.getExpansionLocation(g_lc.getRangeEnd(range), NULL, NULL, NULL, &e_off);
  bool pushed = ctx->n_enclosing < 256;
  if (pushed) {
    ctx->enclosing_s[ctx->n_enclosing] = s_off;
    ctx->enclosing_e[ctx->n_enclosing] = e_off;
    ctx->n_enclosing++;
  }
  g_lc.visitChildren(cursor, ast_visit, ctx);
  if (pushed) ctx->n_enclosing--;
  return CXChildVisit_Continue;
}

static enum CXChildVisitResult ast_visit_node(CXCursor cursor, CXClientData data) {
  scan_ctx *ctx = (scan_ctx *)data;
  enum CXCursorKind kind = g_lc.getCursorKind(cursor);
  CXSourceRange range = g_lc.getCursorExtent(cursor);
  CXSourceLocation start_loc = g_lc.getRangeStart(range);

  /* Decide by expansion location: a declaration that merely starts with a header-defined macro
     (C11 `bool`, an export/attribute macro) is still written in the main file. Spelling-based
     checks (clang_Location_isFromMainFile) would silently drop the whole function. */
  bool from_main = cursor_expands_in_main_file(ctx, start_loc);
  if (!from_main && g_lc.Location_isInSystemHeader(start_loc)) {
    return CXChildVisit_Continue;
  }
  if (!from_main && !ctx->opts->include_headers) {
    if (kind == CXCursor_BinaryOperator) ctx->out->skipped_header++;
    return CXChildVisit_Continue;
  }

  /* Track enclosing function name */
  if (kind == CXCursor_FunctionDecl) {
    CXString name = g_lc.getCursorSpelling(cursor);
    const char *s = g_lc.getCString(name);
    snprintf(ctx->current_fn, sizeof(ctx->current_fn), "%s", s ? s : "");
    ctx->fn_occ_counter = 0;
    ctx->fn_occ_src = 0;
    g_lc.disposeString(name);
    g_lc.visitChildren(cursor, ast_visit, ctx);
    ctx->current_fn[0] = '\0';
    return CXChildVisit_Continue;
  }

  /* Skip constant expression contexts (enum values, static_assert, sizeof/alignof) */
  if (kind == CXCursor_EnumConstantDecl || kind == CXCursor_StaticAssert ||
      kind == CXCursor_UnaryExpr) {
    ctx->in_const_ctx++;
    g_lc.visitChildren(cursor, ast_visit, ctx);
    ctx->in_const_ctx--;
    return CXChildVisit_Continue;
  }

  /* CaseStmt: skip case constant expr (child 0), visit body (child 1) normally */
  if (kind == CXCursor_CaseStmt) {
    child_pair cp = { .count = 0 };
    g_lc.visitChildren(cursor, collect_two_children, &cp);
    if (cp.count >= 2) {
      g_lc.visitChildren(cp.c[1], ast_visit, ctx);
    }
    return CXChildVisit_Continue;
  }

  /* File-scope VarDecl initializers are constant contexts */
  if (kind == CXCursor_VarDecl && ctx->current_fn[0] == '\0') {
    return CXChildVisit_Continue;
  }

  if (ctx->in_const_ctx > 0) {
    if (kind == CXCursor_BinaryOperator) ctx->out->skipped_const_ctx++;
    return CXChildVisit_Continue;
  }

  if (ctx->current_fn[0] != '\0' && ctx->opts->profile != TMT_PROFILE_TARGETED &&
      ctx->opts->profile != TMT_PROFILE_LOGIC) {
    scan_source_rules(ctx, cursor, kind);
  }

  if (kind == CXCursor_BinaryOperator && ctx->current_fn[0] != '\0') {
    enum CXBinaryOperatorKind bk = g_lc.getCursorBinaryOperatorKind(cursor);
    uint32_t cmp_op = binop_to_cmp_op(bk);
    bool is_logic = (bk == CXBinaryOperator_LAnd || bk == CXBinaryOperator_LOr);
    bool is_arith = (bk == CXBinaryOperator_Add || bk == CXBinaryOperator_Sub ||
                     bk == CXBinaryOperator_Mul || bk == CXBinaryOperator_Div || bk == CXBinaryOperator_Rem);
    bool is_bit = (bk == CXBinaryOperator_And || bk == CXBinaryOperator_Or ||
                   bk == CXBinaryOperator_Xor || bk == CXBinaryOperator_Shl || bk == CXBinaryOperator_Shr);

    bool narrow = ctx->opts->profile == TMT_PROFILE_TARGETED || ctx->opts->profile == TMT_PROFILE_LOGIC;
    bool want = (cmp_op != 0) || (!narrow && (is_logic || is_arith || is_bit));
    if (!want && (is_logic || is_arith || is_bit)) {
      unsigned pline = 0;
      g_lc.getExpansionLocation(start_loc, NULL, &pline, NULL, NULL);
      if (line_in_ranges(ctx, pline)) ctx->out->skipped_profile++;
    }
    if (want) {
      unsigned line = 0, col = 0, s_off = 0, e_off = 0;
      CXFile exp_file = NULL;
      g_lc.getExpansionLocation(start_loc, &exp_file, &line, &col, &s_off);
      g_lc.getExpansionLocation(g_lc.getRangeEnd(range), NULL, NULL, NULL, &e_off);

      if (exp_file && s_off < e_off && e_off <= ctx->src_len) {
        bool in_scope = line_in_ranges(ctx, line);
        /* the operator's spelling, to find it between the operands */
        const char *op_str = cmp_op ? tmt_op_symbol(cmp_op) : binop_spelling(bk);
        uint32_t op_s = 0, op_e = 0;
        child_pair cp = { .count = 0 };
        g_lc.visitChildren(cursor, collect_two_children, &cp);
        unsigned lhs_end = 0;
        if (cp.count == 2 &&
            !loc_in_file_offset(g_lc.getRangeEnd(g_lc.getCursorExtent(cp.c[0])), exp_file, &lhs_end, NULL, NULL)) {
          lhs_end = 0;
        }
        if (!verify_tokens_non_macro(ctx, range, op_str, lhs_end, &op_s, &op_e)) {
          if (in_scope) ctx->out->skipped_macro++;
        } else {
          if (cp.count == 2) {
            unsigned ls = 0, le = 0, rs = 0, re = 0;
            CXSourceRange lr = g_lc.getCursorExtent(cp.c[0]);
            CXSourceRange rr = g_lc.getCursorExtent(cp.c[1]);
            bool bounds_ok =
              loc_in_file_offset(g_lc.getRangeStart(lr), exp_file, &ls, NULL, NULL) &&
              loc_in_file_offset(g_lc.getRangeEnd(lr), exp_file, &le, NULL, NULL) &&
              loc_in_file_offset(g_lc.getRangeStart(rr), exp_file, &rs, NULL, NULL) &&
              loc_in_file_offset(g_lc.getRangeEnd(rr), exp_file, &re, NULL, NULL) &&
              s_off <= ls && ls < le && le <= op_s && op_s < op_e && op_e <= rs && rs < re && re <= e_off;
            /* An operator around this one (through casts and parentheses too) that covers the same
               text: a macro holds part of the expression (#define EITHER b || c; a || EITHER is
               (a || b) || c), and the text written there is not this expression */
            bool shares_text = false;
            for (int k = 0; k < ctx->n_enclosing && !shares_text; k++) {
              shares_text = ctx->enclosing_s[k] == s_off && ctx->enclosing_e[k] == e_off;
            }
            if (!bounds_ok || shares_text || span_has_directive(ctx->src, s_off, e_off)) {
              /* A preprocessor line inside the expression (a && b &&\n#if X ...): neither the probe
                 nor a rewrite keeps the directives of both branches in their places */
              if (in_scope) ctx->out->skipped_macro++;
              return CXChildVisit_Recurse;
            }

            /* The same operator reached again (the condition of GNU a ?: b): taken once */
            for (size_t k = 0; k < ctx->n_seen; k++) {
              if (ctx->seen_s[k] == s_off && ctx->seen_op[k] == op_s) return CXChildVisit_Continue;
            }
            if (ctx->n_seen == ctx->cap_seen) {
              size_t ncap = ctx->cap_seen ? ctx->cap_seen * 2 : 64;
              unsigned *ns = (unsigned *)realloc(ctx->seen_s, ncap * sizeof(unsigned));
              if (ns) ctx->seen_s = ns;
              unsigned *no = ns ? (unsigned *)realloc(ctx->seen_op, ncap * sizeof(unsigned)) : NULL;
              if (no) {
                ctx->seen_op = no;
                ctx->cap_seen = ncap;
              }
            }
            if (ctx->n_seen < ctx->cap_seen) {
              ctx->seen_s[ctx->n_seen] = s_off;
              ctx->seen_op[ctx->n_seen] = op_s;
              ctx->n_seen++;
            }

            uint32_t occ = (is_arith || is_bit) ? ++ctx->fn_occ_src : ++ctx->fn_occ_counter;
            if (!in_scope) {
              ctx->out->skipped_out_of_range++;
              return CXChildVisit_Recurse;
            }

            tmt_site site;
            memset(&site, 0, sizeof(site));
            site.start_off = s_off;
            site.end_off = e_off;
            site.op_start_off = op_s;
            site.op_end_off = op_e;
            site.lhs_start_off = ls;
            site.lhs_end_off = le;
            site.rhs_start_off = rs;
            site.rhs_end_off = re;
            site.line = line;
            site.col = col;
            site.occurrence = occ;
            snprintf(site.file, sizeof(site.file), "%s", ctx->rel_path);
            snprintf(site.enclosing_fn, sizeof(site.enclosing_fn), "%s", ctx->current_fn);
            size_t elen = e_off - s_off;
            if (elen >= sizeof(site.expr_text)) elen = sizeof(site.expr_text) - 1;
            memcpy(site.expr_text, ctx->src + s_off, elen);
            site.expr_text[elen] = '\0';

            if (cmp_op != 0) {
              bool is_uns = false;
              uint32_t dom = classify_common_domain(cp.c[0], cp.c[1], &is_uns);
              if (dom == 0 || (dom == TMT_DOM_PTR && cmp_op != TMT_OP_EQ && cmp_op != TMT_OP_NE)) {
                ctx->out->skipped_unsupported_type++;
              } else {
                site.rule = (cmp_op <= TMT_OP_GE) ? TMT_RULE_CMP_BOUNDARY : TMT_RULE_CMP_NEGATION;
                site.dom = dom;
                site.op = cmp_op;
                site.is_unsigned = is_uns ? 1 : 0;
                if (subtree_has_side_effect(cp.c[0]) || subtree_has_side_effect(cp.c[1])) {
                  site.probe_eligible = 0;
                  snprintf(site.skip_reason, sizeof(site.skip_reason), "side-effect-or-volatile");
                  ctx->out->skipped_side_effect++;
                } else {
                  site.probe_eligible = (ctx->opts->profile == TMT_PROFILE_SOURCE_ONLY) ? 0 : 1;
                }
                /* Evaluate constant RHS if integer domain */
                if (dom >= TMT_DOM_I32 && dom <= TMT_DOM_U64) {
                  CXEvalResult ev = g_lc.Cursor_Evaluate(cp.c[1]);
                  if (ev && g_lc.EvalResult_getKind(ev) == CXEval_Int) {
                    site.rhs_is_const = 1;
                    if (is_uns) {
                      uint64_t uv = g_lc.EvalResult_isUnsignedInt(ev)
                                    ? (uint64_t)g_lc.EvalResult_getAsUnsigned(ev)
                                    : (uint64_t)g_lc.EvalResult_getAsLongLong(ev);
                      site.rhs_const_u64 = (dom == TMT_DOM_U32) ? (uint32_t)uv : uv;
                    } else {
                      int64_t sv = g_lc.EvalResult_getAsLongLong(ev);
                      site.rhs_const_u64 = (dom == TMT_DOM_I32) ? (uint64_t)(int64_t)(int32_t)sv : (uint64_t)sv;
                    }
                  }
                  if (ev) g_lc.EvalResult_dispose(ev);
                }
                apply_inline_ignore(&ctx->ignores, s_off, &site);
                tmt_site_list_push(ctx->out, &site);
              }
            } else if (is_logic) {
              site.rule = TMT_RULE_LOGICAL_OP;
              site.op = (bk == CXBinaryOperator_LAnd) ? 1u : 2u;
              site.probe_eligible = (ctx->opts->profile == TMT_PROFILE_SOURCE_ONLY) ? 0 : 1;
              apply_inline_ignore(&ctx->ignores, s_off, &site);
              tmt_site_list_push(ctx->out, &site);
            } else if (is_arith || is_bit) {
              if (!span_is_written(ctx, range)) {
                /* an operand from a macro argument: the text there is not this expression */
                ctx->out->skipped_macro++;
                return CXChildVisit_Recurse;
              }
              site.rule = is_arith ? TMT_RULE_ARITH_OP : TMT_RULE_BITWISE_OP;
              /* the operator, and what C allows in its place: pointer and floating operands */
              site.op = src_op_code(bk) | operand_flags(cp.c[0], cp.c[1]);
              site.probe_eligible = 0; /* evaluated via isolated source replay */
              apply_inline_ignore(&ctx->ignores, s_off, &site);
              tmt_site_list_push(ctx->out, &site);
            }
          }
        }
      }
    }
  } else if (ctx->opts->profile != TMT_PROFILE_TARGETED && ctx->opts->profile != TMT_PROFILE_LOGIC &&
             ctx->current_fn[0] != '\0' &&
             (kind == CXCursor_BreakStmt || kind == CXCursor_ContinueStmt)) {
    unsigned line = 0, col = 0, s_off = 0, e_off = 0;
    g_lc.getSpellingLocation(start_loc, NULL, &line, &col, &s_off);
    g_lc.getSpellingLocation(g_lc.getRangeEnd(range), NULL, NULL, NULL, &e_off);
    if (s_off < e_off && e_off <= ctx->src_len &&
        verify_tokens_non_macro(ctx, range, NULL, 0, NULL, NULL)) {
      uint32_t occ = ++ctx->fn_occ_counter;
      if (!line_in_ranges(ctx, line)) {
        ctx->out->skipped_out_of_range++;
      } else {
        tmt_site site;
        memset(&site, 0, sizeof(site));
        site.rule = TMT_RULE_LOOP_CONTROL;
        site.op = (kind == CXCursor_BreakStmt) ? 1u : 2u;
        site.start_off = s_off;
        site.end_off = e_off;
        site.line = line;
        site.col = col;
        site.occurrence = occ;
        site.probe_eligible = 0;
        snprintf(site.file, sizeof(site.file), "%s", ctx->rel_path);
        snprintf(site.enclosing_fn, sizeof(site.enclosing_fn), "%s", ctx->current_fn);
        snprintf(site.expr_text, sizeof(site.expr_text), "%s", kind == CXCursor_BreakStmt ? "break" : "continue");
        apply_inline_ignore(&ctx->ignores, s_off, &site);
        tmt_site_list_push(ctx->out, &site);
      }
    }
  }

  return CXChildVisit_Recurse;
}

/* Keep the formatted text of an error diagnostic as one sanitized line */
static void capture_diagnostic(CXDiagnostic d, tmt_site_list *out) {
  CXString text = g_lc.formatDiagnostic(d, g_lc.defaultDiagnosticDisplayOptions());
  const char *raw = g_lc.getCString(text);
  char *dst = out->parse_diags[out->parse_diag_count];
  tmt_sanitize_terminal(raw ? raw : "", dst, TMT_SCAN_DIAG_LEN);
  for (char *p = dst; *p; p++) {
    if ((unsigned char)*p < 0x20 || *p == 0x7f) *p = ' ';
  }
  if (dst[0]) out->parse_diag_count++;
  g_lc.disposeString(text);
}

int tmt_ast_scan_file(const char *abs_path, const char *rel_path,
                      const char *const *cc_args, int cc_argc,
                      const tmt_scan_opts *opts, tmt_site_list *out) {
  memset(out, 0, sizeof(*out));
  if (load_libclang() != 0) {
    fprintf(stderr, "targeted-mutation-c: failed to load libclang (set TMT_LIBCLANG)\n");
    return -1;
  }

  size_t src_len = 0;
  char *src = tmt_read_file(abs_path, &src_len);
  if (!src) return -1;

  CXIndex idx = g_lc.createIndex(0, 0);
  CXTranslationUnit tu = NULL;

  /* Augment libclang args with system SDK & resource headers when not explicitly provided */
  const char **eff_args = (const char **)calloc((size_t)cc_argc + 8, sizeof(const char *));
  if (!eff_args) {
    g_lc.disposeIndex(idx);
    free(src);
    return -1;
  }
  int eff_argc = 0;
  bool has_sysroot = false, has_resource_dir = false;
  for (int i = 0; i < cc_argc; i++) {
    if (strcmp(cc_args[i], "-isysroot") == 0) has_sysroot = true;
    if (strcmp(cc_args[i], "-resource-dir") == 0 || strncmp(cc_args[i], "-resource-dir=", 14) == 0) {
      has_resource_dir = true;
    }
    eff_args[eff_argc++] = cc_args[i];
  }
  (void)has_sysroot;
  (void)has_resource_dir;
#ifdef __APPLE__
  if (!has_sysroot && g_macos_sdk[0]) {
    eff_args[eff_argc++] = "-isysroot";
    eff_args[eff_argc++] = g_macos_sdk;
  }
  /* The build's own -resource-dir names the builtin headers (stdbool.h, ...) to use instead */
  if (g_builtin_include[0] && !has_resource_dir) {
    eff_args[eff_argc++] = "-isystem";
    eff_args[eff_argc++] = g_builtin_include;
  }
#endif

  enum CXErrorCode ec = g_lc.parseTranslationUnit2(
    idx, abs_path, eff_args, eff_argc, NULL, 0,
    CXTranslationUnit_DetailedPreprocessingRecord, &tu);
  free(eff_args);

  if (ec != CXError_Success || !tu) {
    out->parse_errors++;
    g_lc.disposeIndex(idx);
    free(src);
    return -1;
  }

  unsigned ndiag = g_lc.getNumDiagnostics(tu);
  for (unsigned i = 0; i < ndiag; i++) {
    CXDiagnostic d = g_lc.getDiagnostic(tu, i);
    enum CXDiagnosticSeverity sev = g_lc.getDiagnosticSeverity(d);
    if (sev >= CXDiagnostic_Error) {
      out->parse_errors++;
      if (out->parse_diag_count < TMT_SCAN_DIAG_MAX) capture_diagnostic(d, out);
    }
    g_lc.disposeDiagnostic(d);
  }

  scan_ctx ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.tu = tu;
  ctx.main_file = g_lc.getFile(tu, abs_path);
  ctx.src = src;
  ctx.src_len = src_len;
  if (tmt_ignore_map_build(src, src_len, &ctx.ignores) != 0) {
    g_lc.disposeTranslationUnit(tu);
    g_lc.disposeIndex(idx);
    free(src);
    return -1;
  }
  ctx.rel_path = rel_path;
  ctx.opts = opts;
  ctx.out = out;

  CXCursor root = g_lc.getTranslationUnitCursor(tu);
  g_lc.visitChildren(root, ast_visit, &ctx);
  tmt_ignore_map_free(&ctx.ignores);
  free(ctx.seen_s);
  free(ctx.seen_op);

  g_lc.disposeTranslationUnit(tu);
  g_lc.disposeIndex(idx);
  free(src);
  return 0;
}
