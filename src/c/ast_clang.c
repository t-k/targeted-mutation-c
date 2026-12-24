#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "tmt_internal.h"
#include "tmt_gate_policy.h"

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
#include <sys/stat.h>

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
  unsigned (*isCursorDefinition)(CXCursor);
  unsigned (*visitChildren)(CXCursor, CXCursorVisitor, CXClientData);
  enum CXCursorKind (*getCursorKind)(CXCursor);
  CXCursor (*getCursorReferenced)(CXCursor);
  CXCursor (*getCursor)(CXTranslationUnit, CXSourceLocation);
  CXSourceLocation (*getLocationForOffset)(CXTranslationUnit, CXFile, unsigned);
  CXCursor (*Cursor_getVarDeclInitializer)(CXCursor);
  CXType (*getArrayElementType)(CXType);
  CXString (*getCursorSpelling)(CXCursor);
  const char *(*getCString)(CXString);
  void (*disposeString)(CXString);
  CXSourceRange (*getCursorExtent)(CXCursor);
  CXSourceRange (*getRange)(CXSourceLocation, CXSourceLocation);
  CXSourceLocation (*getRangeStart)(CXSourceRange);
  CXSourceLocation (*getRangeEnd)(CXSourceRange);
  void (*getSpellingLocation)(CXSourceLocation, CXFile *, unsigned *, unsigned *, unsigned *);
  void (*getExpansionLocation)(CXSourceLocation, CXFile *, unsigned *, unsigned *, unsigned *);
  int (*Location_isFromMainFile)(CXSourceLocation);
  int (*Location_isInSystemHeader)(CXSourceLocation);
  void (*getInclusions)(CXTranslationUnit, CXInclusionVisitor, CXClientData);
  CXString (*getFileName)(CXFile);
  CXFile (*getFile)(CXTranslationUnit, const char *);
  int (*File_isEqual)(CXFile, CXFile);
  CXType (*getCursorType)(CXCursor);
  CXType (*getCanonicalType)(CXType);
  long long (*Type_getSizeOf)(CXType);
  unsigned (*isVolatileQualifiedType)(CXType);
  unsigned (*isConstQualifiedType)(CXType);
  CXType (*getPointeeType)(CXType);
  int (*getNumArgTypes)(CXType);
  CXType (*getArgType)(CXType, unsigned);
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
  CXTokenKind (*getTokenKind)(CXToken);
  int (*Cursor_getNumArguments)(CXCursor);
  CXCursor (*Cursor_getArgument)(CXCursor, unsigned);
  enum CX_StorageClass (*Cursor_getStorageClass)(CXCursor);
  unsigned (*isExpression)(enum CXCursorKind);
  CXSourceLocation (*getCursorLocation)(CXCursor);
  double (*EvalResult_getAsDouble)(CXEvalResult);
  CXCursor (*getCursorSemanticParent)(CXCursor);
  CXString (*getCursorKindSpelling)(enum CXCursorKind);
  int (*getFieldDeclBitWidth)(CXCursor);
} libclang_api;

static libclang_api g_lc;
static int g_lc_loaded = 0;
#ifdef __linux__
static char g_builtin_include[PATH_MAX];
#endif
#ifdef __APPLE__
/* Compiler builtin headers (stdbool.h, stddef.h, ...) shipped next to the loaded libclang, and
   the macOS SDK; both empty when not found */
static char g_resource_dir[PATH_MAX];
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
    if (access(probe, R_OK) == 0 && strcmp(inc, g_resource_dir) > 0) {
      *strrchr(inc, '/') = '\0';
      snprintf(g_resource_dir, sizeof(g_resource_dir), "%s", inc);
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
  LOAD_SYM(isCursorDefinition, clang_isCursorDefinition);
  LOAD_SYM(visitChildren, clang_visitChildren);
  LOAD_SYM(getCursorKind, clang_getCursorKind);
  LOAD_SYM(getCursorReferenced, clang_getCursorReferenced);
  LOAD_SYM(getCursor, clang_getCursor);
  LOAD_SYM(getLocationForOffset, clang_getLocationForOffset);
  LOAD_SYM(Cursor_getVarDeclInitializer, clang_Cursor_getVarDeclInitializer);
  LOAD_SYM(getArrayElementType, clang_getArrayElementType);
  LOAD_SYM(getCursorSpelling, clang_getCursorSpelling);
  LOAD_SYM(getCString, clang_getCString);
  LOAD_SYM(disposeString, clang_disposeString);
  LOAD_SYM(getCursorExtent, clang_getCursorExtent);
  LOAD_SYM(getRange, clang_getRange);
  LOAD_SYM(getRangeStart, clang_getRangeStart);
  LOAD_SYM(getRangeEnd, clang_getRangeEnd);
  LOAD_SYM(getSpellingLocation, clang_getSpellingLocation);
  LOAD_SYM(getExpansionLocation, clang_getExpansionLocation);
  LOAD_SYM(Location_isFromMainFile, clang_Location_isFromMainFile);
  LOAD_SYM(Location_isInSystemHeader, clang_Location_isInSystemHeader);
  LOAD_SYM(getInclusions, clang_getInclusions);
  LOAD_SYM(getFileName, clang_getFileName);
  LOAD_SYM(getFile, clang_getFile);
  LOAD_SYM(File_isEqual, clang_File_isEqual);
  LOAD_SYM(getCursorType, clang_getCursorType);
  LOAD_SYM(getCanonicalType, clang_getCanonicalType);
  LOAD_SYM(Type_getSizeOf, clang_Type_getSizeOf);
  LOAD_SYM(isVolatileQualifiedType, clang_isVolatileQualifiedType);
  LOAD_SYM(getPointeeType, clang_getPointeeType);
  LOAD_SYM(getNumArgTypes, clang_getNumArgTypes);
  LOAD_SYM(getArgType, clang_getArgType);
  LOAD_SYM(isConstQualifiedType, clang_isConstQualifiedType);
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
  LOAD_SYM(getTokenKind, clang_getTokenKind);
  LOAD_SYM(Cursor_getNumArguments, clang_Cursor_getNumArguments);
  LOAD_SYM(Cursor_getArgument, clang_Cursor_getArgument);
  LOAD_SYM(Cursor_getStorageClass, clang_Cursor_getStorageClass);
  LOAD_SYM(isExpression, clang_isExpression);
  LOAD_SYM(getCursorLocation, clang_getCursorLocation);
  LOAD_SYM(EvalResult_getAsDouble, clang_EvalResult_getAsDouble);
  LOAD_SYM(getCursorSemanticParent, clang_getCursorSemanticParent);
  LOAD_SYM(getCursorKindSpelling, clang_getCursorKindSpelling);
  LOAD_SYM(getFieldDeclBitWidth, clang_getFieldDeclBitWidth);
#ifdef __linux__
  /* Use the loaded library's version, even when the build headers or PATH
     point to a different LLVM. Check both the loader path and its symlink target. */
  CXString (*version)(void);
  void *version_sym = dlsym(g_lc.handle, "clang_getClangVersion");
  *(void **)(&version) = version_sym;
  Dl_info info;
  if (version && dladdr(version_sym, &info) && info.dli_fname) {
    CXString value = version();
    const char *text = g_lc.getCString(value);
    const char *tag = text ? strstr(text, "clang version ") : NULL;
    char major[4];
    if (tag && sscanf(tag, "clang version %3[0-9]", major) == 1) {
      char resolved[PATH_MAX];
      const char *paths[] = { info.dli_fname, realpath(info.dli_fname, resolved) };
      for (size_t i = 0; i < 2; i++) {
        const char *path = paths[i];
        if (!path || path[0] != '/') continue;
        const char *slash = strrchr(path, '/');
        char probe[PATH_MAX];
        int n = snprintf(probe, sizeof(probe), "%.*s/clang/%s/include/stddef.h",
                         (int)(slash - path), path, major);
        if (n > 0 && n < (int)sizeof(probe) && access(probe, R_OK) == 0) {
          *strrchr(probe, '/') = '\0';
          snprintf(g_builtin_include, sizeof(g_builtin_include), "%s", probe);
          break;
        }
      }
    }
    g_lc.disposeString(value);
  }
#endif
#undef LOAD_SYM
  return 0;
}

typedef struct {
  char name[128];
  int in_const_ctx;
  uint32_t occ_cmp; /* Keep the targeted numbering in every profile. */
  uint32_t occ_counter;
  /* Occurrences of the rules judged by rebuilding the source (arithmetic, bitwise, unary, conditions,
     return values, statements, compound assignments, increments): counted apart, so that the
     occurrences, and the ids, of the comparison and logical mutants stay what they were */
  uint32_t occ_src;
  uint32_t occ_memcpy;
  uint32_t occ_macro;
  uint32_t occ_guard;
  /* The operators written directly after "case K:": numbered apart from OCC_CASE_BASE on, so that the
     occurrences, and the ids, of the sites after them stay what they were before these were scanned */
  uint32_t occ_case;
  bool case_body; /* the next cursor visited is such a statement */
  /* The written spans (expansion offsets) of the operators around the cursor being visited */
  unsigned enclosing_s[256], enclosing_e[256];
  int n_enclosing;
  /* Above 0 inside what is no run-time expression of a statement for those rules: declarations
     but for an automatic variable's initializer, initializer lists, casts' types, _Generic's
     controlling expression */
  int no_src_rules;
  /* The loops (for, while, do) around the cursor in this function */
  int loop_depth;
  int no_probe_ctx;
  bool is_constexpr; /* the compiler may run the function: a call to the runtime would stop it */
  size_t src_seen_base;
} function_state;

#define OCC_CASE_BASE 0x10000u

/* The occurrence counters a function ended with. Another function of the same name (a C++ overload)
   counts on from them: the ids hash the name and the occurrence, and would be the same otherwise */
typedef struct fn_occurrences_s {
  char name[128];
  uint32_t cmp, counter, src, memcpy_len, macro, case_body, guard;
} fn_occurrences;

/* A cursor of the current function that starts at a macro expansion (its index in mx_s) */
typedef struct macro_node_s {
  size_t mx;
  enum CXCursorKind kind;
  CXFile file, token_file;
  unsigned start, end, token;
} macro_node;

typedef struct scan_ctx_s {
  function_state fn;
  CXTranslationUnit tu;
  CXFile main_file;
  const char *src;
  size_t src_len;
  tmt_ignore_map ignores;
  const char *rel_path;
  const tmt_scan_opts *opts;
  tmt_site_list *out;
  /* Function-like macro definitions and calls in the main file (for macro-swap) */
  struct macro_def_s {
    char name[64];
    unsigned def_off;
    int arity;
  } *mdefs;
  size_t n_mdefs, cap_mdefs;
  struct macro_call_s {
    char name[64];
    unsigned s, e;
    unsigned name_s, name_e;
    unsigned line, col;
    int arity;
    bool claimed;
  } *mcalls;
  size_t n_mcalls, cap_mcalls;
  /* The operators already taken (start and operator offsets): GNU a ?: b holds its condition more
     than once in the tree */
  unsigned *seen_s, *seen_op;
  size_t n_seen, cap_seen;
  /* The main file's macro expansions ([start, end) expansion offsets, in order): a site of a rule
     judged by rebuilding the source overlaps none (built-in ones such as __COUNTER__ and __LINE__
     included: dropping or moving one changes what others expand to) */
  unsigned *mx_s, *mx_e;
  CXCursor *mx_c;
  size_t n_mx, cap_mx;
  macro_node *mnodes; /* of the outermost function being visited, by expansion */
  size_t n_mnodes, cap_mnodes;
  fn_occurrences *fns;
  size_t n_fns, cap_fns;
  uint32_t omp_regions, omp_first_line; /* OpenMP regions whose body libclang does not show */
  /* The source sites taken in this function (start, end, rule): a node GNU a ?: b holds twice is
     taken once */
  struct src_seen_s { unsigned s, e, rule; } *src_seen;
  size_t n_src_seen, cap_src_seen;
  bool cxx; /* the unit is C++: operators can be overloaded, and temporaries have destructors */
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

/* Whether an operand's type comes from a bit-field wider than int: the member itself, through
   conversions, parentheses and arithmetic (an explicit cast or a call gives it another type) */
static bool has_wide_bitfield(CXCursor c) {
  enum CXCursorKind k = g_lc.getCursorKind(c);
  if (k == CXCursor_MemberRefExpr) return g_lc.getFieldDeclBitWidth(g_lc.getCursorReferenced(c)) > 32;
  if (k != CXCursor_UnexposedExpr && k != CXCursor_ParenExpr && k != CXCursor_UnaryOperator &&
      k != CXCursor_BinaryOperator && k != CXCursor_ConditionalOperator) return false;
  if (k == CXCursor_BinaryOperator) {
    enum CXBinaryOperatorKind bk = g_lc.getCursorBinaryOperatorKind(c);
    if ((bk >= CXBinaryOperator_Cmp && bk <= CXBinaryOperator_NE) || bk == CXBinaryOperator_LAnd ||
        bk == CXBinaryOperator_LOr) return false; /* an int */
  }
  child_pair cp = { .count = 0 };
  g_lc.visitChildren(c, collect_two_children, &cp);
  for (int i = k == CXCursor_ConditionalOperator ? 1 : 0; i < cp.count; i++) {
    if (has_wide_bitfield(cp.c[i])) return true;
  }
  return false;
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

static uint32_t classify_common_domain(CXCursor lhs, CXCursor rhs, bool *is_unsigned, bool *wide) {
  CXType lt = g_lc.getCanonicalType(g_lc.getCursorType(lhs));
  CXType rt = g_lc.getCanonicalType(g_lc.getCursorType(rhs));
  *is_unsigned = false;
  /* No probe domain can hold 128 bits. Rewrite only the operator, leaving the
     comparison at the width selected by the compiler. */
  *wide = lt.kind == rt.kind && (lt.kind == CXType_Int128 || lt.kind == CXType_UInt128);
  /* A complex value compared with a real one: a probe's cast to double would drop the imaginary
     part. Only the operator is rewritten, as for 128 bits. */
  if ((lt.kind == CXType_Complex) != (rt.kind == CXType_Complex)) {
    *wide = true;
    return 0;
  }
  /* GCC compares a bit-field wider than int in a type of its own width, where clang takes the
     declared type: a probe's cast to a 64-bit type changes what -1 is equal to */
  if (has_wide_bitfield(lhs) || has_wide_bitfield(rhs)) {
    *wide = true;
    return 0;
  }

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

/* Whether --lines / --since takes a line of the text src[s, e) that starts on line: a condition
   over several lines changes when any of them does */
static bool span_in_ranges(const scan_ctx *ctx, unsigned line, unsigned s, unsigned e) {
  if (ctx->opts->line_range_count <= 0) return true;
  unsigned last = line;
  for (unsigned i = s; i < e && i < ctx->src_len; i++) last += ctx->src[i] == '\n';
  const char *rel = strip_dot_slash(ctx->rel_path);
  for (int i = 0; i < ctx->opts->line_range_count; i++) {
    const tmt_line_range *r = &ctx->opts->line_ranges[i];
    if (tmt_path_matches_pattern(ctx->opts->project_root, r->path, rel)) {
      if (last >= r->first && line <= r->last) return true;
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
    /* the digraph %: (a line splice may stand between its characters) and the trigraph ??= */
    if (j < b && src[j] == '%') {
      unsigned k = j + 1;
      while (k + 1 < b && src[k] == '\\' && src[k + 1] == '\n') k += 2;
      if (k < b && src[k] == ':') return true;
    }
    if (j + 2 < b && src[j] == '?' && src[j + 1] == '?' && src[j + 2] == '=') return true;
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

/* Whether [s, e) reads where it is written: __builtin_COLUMN() (a rewrite moves the text in its
   line), __builtin_LINE() over lines (a rewrite is written on the span's first line) */
static bool span_reads_its_line(const scan_ctx *ctx, unsigned s, unsigned e) {
  bool lines = memchr(ctx->src + s, '\n', e - s) != NULL;
  for (unsigned i = s; i + 14 <= e; i++) {
    if (i + 16 <= e && memcmp(ctx->src + i, "__builtin_COLUMN", 16) == 0) return true;
    if (lines && memcmp(ctx->src + i, "__builtin_LINE", 14) == 0) return true;
  }
  return false;
}

/* Whether the text of [s, e) is recorded as it is (tmt_sanitize_terminal in the compiler's sidecar
   keeps it, line breaks and tabs as spaces aside): a rewrite from a text that lost a character
   would change that text too */
static bool span_records_whole(const scan_ctx *ctx, unsigned s, unsigned e) {
  char raw[sizeof(((tmt_site *)0)->expr_text)], clean[sizeof(raw) * 4];
  if (e - s >= sizeof(raw)) {
    /* recorded up to its cut, the rest rewritten from the source: what is recorded has to agree */
    e = s + (unsigned)sizeof(raw) - 4;
    while (e > s && ((unsigned char)ctx->src[e] & 0xc0) == 0x80) e--;
  }
  memcpy(raw, ctx->src + s, e - s);
  raw[e - s] = '\0';
  if (strlen(raw) != e - s) return false; /* a NUL in it */
  tmt_sanitize_terminal(raw, clean, sizeof(clean));
  if (strlen(clean) != e - s) return false;
  for (unsigned i = 0; i < e - s; i++) {
    char a = raw[i] == '\n' || raw[i] == '\t' || raw[i] == '\r' ? ' ' : raw[i];
    char b = clean[i] == '\n' || clean[i] == '\t' || clean[i] == '\r' ? ' ' : clean[i];
    if (a != b) return false;
  }
  return true;
}

/* Whether [s, e) overlaps a macro expansion of the main file (or reads its own line, or would not
   be recorded as it is) */
static bool span_has_macro(const scan_ctx *ctx, unsigned s, unsigned e) {
  if (span_reads_its_line(ctx, s, e) || !span_records_whole(ctx, s, e)) return true;
  size_t lo = 0, hi = ctx->n_mx;
  while (lo < hi) { /* the first expansion that ends after s */
    size_t mid = lo + (hi - lo) / 2;
    if (ctx->mx_e[mid] <= s) lo = mid + 1;
    else hi = mid;
  }
  return lo < ctx->n_mx && ctx->mx_s[lo] < e;
}

static void record_skipped_macro(scan_ctx *ctx, unsigned line) {
  ctx->out->skipped_macro++;
  if (!line || !ctx->rel_path || !ctx->rel_path[0]) return;
  for (size_t i = 0; i < ctx->out->macro_line_count; i++) {
    if (ctx->out->macro_lines[i].line == line &&
        strcmp(ctx->out->macro_lines[i].file, ctx->rel_path) == 0) {
      ctx->out->macro_lines[i].count++;
      return;
    }
  }
  if (ctx->out->macro_line_count >= ctx->out->macro_line_cap) {
    size_t ncap = ctx->out->macro_line_cap ? ctx->out->macro_line_cap * 2 : 32;
    tmt_macro_line *np = (tmt_macro_line *)realloc(ctx->out->macro_lines, ncap * sizeof(*np));
    if (!np) return;
    ctx->out->macro_lines = np;
    ctx->out->macro_line_cap = ncap;
  }
  tmt_macro_line *dst = &ctx->out->macro_lines[ctx->out->macro_line_count++];
  snprintf(dst->file, sizeof(dst->file), "%s", ctx->rel_path);
  dst->line = line;
  dst->count = 1;
}

static bool is_ident_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

/* Count comma-separated items inside balanced '(' ... ')' starting at open_off (the '(').
   Sets *close_off to the byte after the matching ')'. Returns -1 on malformed or variadic '...'. */
static int parse_paren_arity(const char *src, size_t len, unsigned open_off, bool is_def, unsigned *close_off) {
  if (open_off >= len || src[open_off] != '(') return -1;
  int depth = 1;
  int commas = 0;
  bool any_token = false;
  for (unsigned i = open_off + 1; i < len; i++) {
    char c = src[i];
    if (c == '/' && i + 1 < len && src[i + 1] == '*') {
      for (i += 2; i + 1 < len && !(src[i] == '*' && src[i + 1] == '/'); i++) {}
      i++;
      continue;
    }
    if (c == '/' && i + 1 < len && src[i + 1] == '/') {
      while (i < len && src[i] != '\n') i++;
      continue;
    }
    if (c == '"' || c == '\'') {
      char q = c;
      any_token = true;
      for (i++; i < len && src[i] != q; i++) {
        if (src[i] == '\\' && i + 1 < len) i++;
      }
      continue;
    }
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\\') continue;
    if (c == '(') { depth++; any_token = true; continue; }
    if (c == ')') {
      depth--;
      if (depth == 0) {
        if (close_off) *close_off = i + 1;
        return any_token ? commas + 1 : 0;
      }
      continue;
    }
    if (is_def && depth == 1 && c == '.' && i + 2 < len && src[i + 1] == '.' && src[i + 2] == '.') {
      return -1; /* variadic macro */
    }
    if (depth == 1 && c == ',') {
      commas++;
      any_token = true;
      continue;
    }
    any_token = true;
  }
  return -1;
}

static void record_macro_def(scan_ctx *ctx, unsigned s, unsigned e) {
  if (s >= ctx->src_len || e > ctx->src_len || s >= e) return;
  /* MacroDefinition extent starts at the macro name (after "#define ") */
  unsigned ns = s;
  while (ns < e && !is_ident_char(ctx->src[ns])) ns++;
  unsigned ne = ns;
  while (ne < e && is_ident_char(ctx->src[ne])) ne++;
  if (ne == ns || ne - ns >= 64) return;
  if (ctx->src[ns] == '_') return; /* skip reserved/annotation macros */
  int arity = -1;
  if (ne < ctx->src_len && ctx->src[ne] == '(') {
    unsigned close_off = 0;
    arity = parse_paren_arity(ctx->src, ctx->src_len, ne, true, &close_off);
  }
  if (ctx->n_mdefs == ctx->cap_mdefs) {
    size_t ncap = ctx->cap_mdefs ? ctx->cap_mdefs * 2 : 32;
    struct macro_def_s *nd = (struct macro_def_s *)realloc(ctx->mdefs, ncap * sizeof(*nd));
    if (!nd) return;
    ctx->mdefs = nd;
    ctx->cap_mdefs = ncap;
  }
  struct macro_def_s *d = &ctx->mdefs[ctx->n_mdefs++];
  memcpy(d->name, ctx->src + ns, ne - ns);
  d->name[ne - ns] = '\0';
  d->def_off = s;
  d->arity = arity;
}

static void record_macro_call(scan_ctx *ctx, unsigned s, unsigned e, unsigned line, unsigned col) {
  if (s >= ctx->src_len || e > ctx->src_len || s >= e) return;
  unsigned ne = s;
  while (ne < e && is_ident_char(ctx->src[ne])) ne++;
  if (ne == s || ne - s >= 64) return;
  if (ctx->src[s] == '_') return;
  unsigned open = ne;
  while (open < ctx->src_len && (ctx->src[open] == ' ' || ctx->src[open] == '\t' || ctx->src[open] == '\r' || ctx->src[open] == '\n')) open++;
  if (open >= ctx->src_len || ctx->src[open] != '(') return;
  unsigned close_off = 0;
  int arity = parse_paren_arity(ctx->src, ctx->src_len, open, false, &close_off);
  if (arity < 0 || close_off > ctx->src_len) return;
  if (ctx->n_mcalls == ctx->cap_mcalls) {
    size_t ncap = ctx->cap_mcalls ? ctx->cap_mcalls * 2 : 64;
    struct macro_call_s *nc = (struct macro_call_s *)realloc(ctx->mcalls, ncap * sizeof(*nc));
    if (!nc) return;
    ctx->mcalls = nc;
    ctx->cap_mcalls = ncap;
  }
  struct macro_call_s *mc = &ctx->mcalls[ctx->n_mcalls++];
  memcpy(mc->name, ctx->src + s, ne - s);
  mc->name[ne - s] = '\0';
  mc->s = s;
  mc->e = close_off;
  mc->name_s = s;
  mc->name_e = ne;
  mc->line = line;
  mc->col = col;
  mc->arity = arity;
  mc->claimed = false;
}

/* Notes a name like those of a probe's temporaries (instrument.c takes longer ones). Asked of the compiler's own
   names, after macros and continued lines, which the text of the source does not show */
static void note_name(scan_ctx *ctx, CXCursor c) {
  CXString spelling = g_lc.getCursorSpelling(c);
  const char *name = g_lc.getCString(spelling);
  if (name && strstr(name, "tmt_rt_")) {
    uint32_t run = tmt_longest_underscores((const uint8_t *)name, (uint32_t)strlen(name));
    if (run > ctx->out->name_run) ctx->out->name_run = run;
  }
  g_lc.disposeString(spelling);
}

/* What a probe's operand can name is declared or referred to in the file itself, wherever its text comes from */
static enum CXChildVisitResult collect_names(CXCursor c, CXCursor parent, CXClientData data) {
  (void)parent;
  note_name((scan_ctx *)data, c);
  return CXChildVisit_Recurse;
}

static enum CXChildVisitResult collect_file_names(CXCursor c, CXCursor parent, CXClientData data) {
  scan_ctx *ctx = (scan_ctx *)data;
  if (!cursor_expands_in_main_file(ctx, g_lc.getRangeEnd(g_lc.getCursorExtent(c)))) return CXChildVisit_Continue;
  collect_names(c, parent, data);
  g_lc.visitChildren(c, collect_names, data);
  return CXChildVisit_Continue;
}

static enum CXChildVisitResult collect_macro_expansions(CXCursor c, CXCursor parent, CXClientData data) {
  (void)parent;
  scan_ctx *ctx = (scan_ctx *)data;
  enum CXCursorKind ck = g_lc.getCursorKind(c);
  if (ck == CXCursor_MacroDefinition) note_name(ctx, c); /* also one of a header: it would replace a temporary's name */
  if (ck != CXCursor_MacroExpansion && ck != CXCursor_MacroDefinition) return CXChildVisit_Continue;
  CXSourceRange r = g_lc.getCursorExtent(c);
  CXFile f = NULL;
  unsigned s = 0, e = 0, line = 0, col = 0;
  g_lc.getExpansionLocation(g_lc.getRangeStart(r), &f, &line, &col, &s);
  g_lc.getExpansionLocation(g_lc.getRangeEnd(r), NULL, NULL, NULL, &e);
  if (!f && ck == CXCursor_MacroDefinition && !ctx->cxx) { /* the compiler's own */
    CXString name = g_lc.getCursorSpelling(c);
    const char *text = g_lc.getCString(name);
    ctx->cxx = text && strcmp(text, "__cplusplus") == 0;
    g_lc.disposeString(name);
  }
  if (!f || (ctx->main_file && !g_lc.File_isEqual(f, ctx->main_file))) return CXChildVisit_Continue;
  if (ck == CXCursor_MacroDefinition) {
    record_macro_def(ctx, s, e);
    return CXChildVisit_Continue;
  }
  if (e <= s) e = s + 1;
  record_macro_call(ctx, s, e, line, col);
  if (ctx->n_mx == ctx->cap_mx) {
    size_t ncap = ctx->cap_mx ? ctx->cap_mx * 2 : 256;
    unsigned *ns = (unsigned *)realloc(ctx->mx_s, ncap * sizeof(unsigned));
    if (!ns) return CXChildVisit_Break;
    ctx->mx_s = ns;
    unsigned *ne = (unsigned *)realloc(ctx->mx_e, ncap * sizeof(unsigned));
    if (!ne) return CXChildVisit_Break;
    ctx->mx_e = ne;
    CXCursor *nc = (CXCursor *)realloc(ctx->mx_c, ncap * sizeof(CXCursor));
    if (!nc) return CXChildVisit_Break;
    ctx->mx_c = nc;
    ctx->cap_mx = ncap;
  }
  /* in source order; one inside another's arguments is within it */
  if (ctx->n_mx > 0 && s < ctx->mx_e[ctx->n_mx - 1]) {
    if (e > ctx->mx_e[ctx->n_mx - 1]) ctx->mx_e[ctx->n_mx - 1] = e;
    return CXChildVisit_Continue;
  }
  ctx->mx_s[ctx->n_mx] = s;
  ctx->mx_e[ctx->n_mx] = e;
  ctx->mx_c[ctx->n_mx] = c;
  ctx->n_mx++;
  return CXChildVisit_Continue;
}

typedef struct child_list_s {
  CXCursor *c;
  int count, cap;
} child_list;

static enum CXChildVisitResult collect_children(CXCursor c, CXCursor parent, CXClientData data) {
  (void)parent;
  child_list *cl = (child_list *)data;
  if (cl->count == cl->cap) {
    int ncap = cl->cap ? cl->cap * 2 : 8;
    CXCursor *n = (CXCursor *)realloc(cl->c, (size_t)ncap * sizeof(CXCursor));
    if (!n) return CXChildVisit_Break;
    cl->c = n;
    cl->cap = ncap;
  }
  cl->c[cl->count++] = c;
  return CXChildVisit_Continue;
}

static bool cursor_span(const scan_ctx *ctx, CXCursor c, unsigned *s_off, unsigned *e_off) {
  CXSourceRange r = g_lc.getCursorExtent(c);
  CXFile f = NULL;
  g_lc.getExpansionLocation(g_lc.getRangeStart(r), &f, NULL, NULL, s_off);
  g_lc.getExpansionLocation(g_lc.getRangeEnd(r), NULL, NULL, NULL, e_off);
  return f && *s_off < *e_off && *e_off <= ctx->src_len;
}

/* Whether a range ends inside a macro's argument. Its expansion offset is then the start of the
   invocation, and the text up to there lacks the end of the expression (1 + ID(b) read as "1 + ") */
static bool ends_in_macro_arg(CXSourceRange range) {
  CXSourceLocation end = g_lc.getRangeEnd(range);
  CXFile ef = NULL, sf = NULL;
  unsigned eo = 0, so = 0;
  g_lc.getExpansionLocation(end, &ef, NULL, NULL, &eo);
  g_lc.getSpellingLocation(end, &sf, NULL, NULL, &so);
  return eo != so || !ef || !sf || !g_lc.File_isEqual(ef, sf);
}

/* The first macro expansion that starts at or after off */
static size_t expansion_from(const scan_ctx *ctx, unsigned off) {
  size_t lo = 0, hi = ctx->n_mx;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (ctx->mx_s[mid] < off) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}

/* Where a node is written: its kind, its place in the source and the place of its first token, in the
   macro's body for one that a macro wrote. clang_equalCursors cannot compare a node met from the
   function with the same one met from an expression: only the first knows the declaration it is in. */
static macro_node node_place(CXCursor c) {
  macro_node m = { .kind = g_lc.getCursorKind(c) };
  CXSourceRange r = g_lc.getCursorExtent(c);
  g_lc.getExpansionLocation(g_lc.getRangeStart(r), &m.file, NULL, NULL, &m.start);
  g_lc.getExpansionLocation(g_lc.getRangeEnd(r), NULL, NULL, NULL, &m.end);
  g_lc.getSpellingLocation(g_lc.getRangeStart(r), &m.token_file, NULL, NULL, &m.token);
  return m;
}

static bool same_place(const macro_node *a, const macro_node *b) {
  if (a->kind != b->kind || a->start != b->start || a->token != b->token) return false;
  /* The body of a predefined macro (__ATOMIC_SEQ_CST) is in no file */
  if (!a->token_file || !b->token_file) return a->token_file == b->token_file;
  return g_lc.File_isEqual(a->token_file, b->token_file) != 0;
}

static enum CXChildVisitResult collect_macro_nodes(CXCursor c, CXCursor parent, CXClientData data) {
  (void)parent;
  scan_ctx *ctx = (scan_ctx *)data;
  macro_node m = node_place(c);
  if (!m.file || !ctx->main_file || !g_lc.File_isEqual(m.file, ctx->main_file)) return CXChildVisit_Recurse;
  m.mx = expansion_from(ctx, m.start);
  if (m.mx == ctx->n_mx || ctx->mx_s[m.mx] != m.start) return CXChildVisit_Recurse;
  if (ctx->n_mnodes == ctx->cap_mnodes) {
    size_t ncap = ctx->cap_mnodes ? ctx->cap_mnodes * 2 : 64;
    macro_node *n = (macro_node *)realloc(ctx->mnodes, ncap * sizeof(*n));
    if (!n) return CXChildVisit_Break;
    ctx->mnodes = n;
    ctx->cap_mnodes = ncap;
  }
  ctx->mnodes[ctx->n_mnodes++] = m;
  return CXChildVisit_Recurse;
}

static int cmp_macro_node(const void *a, const void *b) {
  size_t x = ((const macro_node *)a)->mx, y = ((const macro_node *)b)->mx;
  return x < y ? -1 : x > y ? 1 : 0;
}

typedef struct node_search_s {
  const macro_node *nodes;
  bool *found;
  size_t n;
} node_search;

static enum CXChildVisitResult mark_macro_nodes(CXCursor c, CXCursor parent, CXClientData data) {
  (void)parent;
  node_search *st = (node_search *)data;
  macro_node m = node_place(c);
  /* One for each: M(x) with the body x || x writes the same token twice */
  for (size_t i = 0; i < st->n; i++) {
    if (st->found[i] || !same_place(&st->nodes[i], &m)) continue;
    st->found[i] = true;
    break;
  }
  return CXChildVisit_Recurse;
}

/* Whether expansion mx holds a part of the tree that is not in expr's and ends before `before` */
static bool expansion_holds_more(const scan_ctx *ctx, size_t mx, CXCursor expr, unsigned before) {
  size_t lo = 0, hi = ctx->n_mnodes;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (ctx->mnodes[mid].mx < mx) lo = mid + 1;
    else hi = mid;
  }
  size_t n = 0;
  while (lo + n < ctx->n_mnodes && ctx->mnodes[lo + n].mx == mx) n++;
  if (n == 0) return false;
  node_search st = { ctx->mnodes + lo, (bool *)calloc(n, sizeof(bool)), n };
  if (!st.found) return true;
  mark_macro_nodes(expr, expr, &st);
  g_lc.visitChildren(expr, mark_macro_nodes, &st);
  bool more = false;
  for (size_t i = 0; i < n && !more; i++) more = !st.found[i] && st.nodes[i].end < before;
  free(st.found);
  return more;
}

/* Whether the body of the macro expansion mx refers to could start (first) or end an expression as
   it is written: brackets that match, and no operator, comma or semicolon at that edge. The names in
   it are not expanded in their turn. */
static bool macro_body_edge_ok(const scan_ctx *ctx, size_t mx, bool first) {
  static const char *const no_start[] = { "||", "&&", "|", "^", "==", "!=", "<", ">", "<=", ">=", "<<", ">>", "/", "%",
                                          "?", ":", "=", ",", ";", ".", "->", ")", "]", "}" };
  static const char *const may_end[] = { ")", "]", "}", "++", "--" };
  CXCursor def = g_lc.getCursorReferenced(ctx->mx_c[mx]);
  if (g_lc.getCursorKind(def) != CXCursor_MacroDefinition) return true; /* a built-in one */
  CXToken *tokens = NULL;
  unsigned n = 0;
  g_lc.tokenize(ctx->tu, g_lc.getCursorExtent(def), &tokens, &n);
  int depth = 0;
  bool ok = true, seen = false, in_params = false;
  unsigned name_end = 0;
  for (unsigned i = 0; i < n; i++) {
    CXTokenKind kind = g_lc.getTokenKind(tokens[i]);
    if (kind == CXToken_Comment) continue;
    CXSourceRange r = g_lc.getTokenExtent(ctx->tu, tokens[i]);
    unsigned s = 0;
    g_lc.getSpellingLocation(g_lc.getRangeStart(r), NULL, NULL, NULL, &s);
    if (i == 0) {
      g_lc.getSpellingLocation(g_lc.getRangeEnd(r), NULL, NULL, NULL, &name_end);
      continue;
    }
    CXString spelling = g_lc.getTokenSpelling(ctx->tu, tokens[i]);
    const char *text = g_lc.getCString(spelling);
    if (!text) text = "";
    if (i == 1 && s == name_end && strcmp(text, "(") == 0) in_params = true; /* NAME(x): the parameters */
    if (in_params) {
      if (strcmp(text, ")") == 0) in_params = false;
      g_lc.disposeString(spelling);
      continue;
    }
    if (strcmp(text, "(") == 0 || strcmp(text, "[") == 0 || strcmp(text, "{") == 0) depth++;
    if (strcmp(text, ")") == 0 || strcmp(text, "]") == 0 || strcmp(text, "}") == 0) depth--;
    if (depth < 0) ok = false;
    if (first && !seen) {
      for (size_t k = 0; k < sizeof(no_start) / sizeof(no_start[0]); k++) ok = ok && strcmp(text, no_start[k]) != 0;
    }
    seen = true;
    if (!first && i + 1 == n && kind == CXToken_Punctuation) {
      bool ends = false;
      for (size_t k = 0; k < sizeof(may_end) / sizeof(may_end[0]); k++) ends = ends || strcmp(text, may_end[k]) == 0;
      ok = ok && ends;
    }
    g_lc.disposeString(spelling);
  }
  if (tokens) g_lc.disposeTokens(ctx->tu, tokens, n);
  return ok && depth == 0;
}

/* Whether the text src[s, e) of an expression is not that expression, because a macro at its start or
   end also writes something else: size <= LIMIT with #define LIMIT limit || forced is
   (size <= limit) || forced */
static bool macro_cuts_expression(const scan_ctx *ctx, CXCursor expr, unsigned s, unsigned e) {
  if (ends_in_macro_arg(g_lc.getCursorExtent(expr))) return true;
  size_t at = expansion_from(ctx, s);
  if (at < ctx->n_mx && ctx->mx_s[at] == s && ctx->mx_e[at] < e &&
      (!macro_body_edge_ok(ctx, at, true) || expansion_holds_more(ctx, at, expr, e))) return true;
  size_t last = expansion_from(ctx, e);
  return last > 0 && ctx->mx_e[last - 1] == e && ctx->mx_s[last - 1] > s &&
         (!macro_body_edge_ok(ctx, last - 1, false) || expansion_holds_more(ctx, last - 1, expr, UINT_MAX));
}

/* Peel array decay and parentheses. On the result side accept only integer
   conversions that preserve every successful snprintf result. */
static CXCursor format_operand(CXCursor c, bool result) {
  for (int depth = 0; depth < 16; depth++) {
    enum CXCursorKind k = g_lc.getCursorKind(c);
    if (k != CXCursor_UnexposedExpr && k != CXCursor_ParenExpr &&
        !(result && k == CXCursor_CStyleCastExpr)) break;
    if (result) {
      CXType t = g_lc.getCanonicalType(g_lc.getCursorType(c));
      if ((!is_signed_kind(t.kind) && !is_unsigned_kind(t.kind)) ||
          t.kind == CXType_Enum || g_lc.Type_getSizeOf(t) < 4) break;
    }
    child_pair cp = { 0 };
    g_lc.visitChildren(c, collect_two_children, &cp);
    if (cp.count == 0 || (cp.count == 2 && g_lc.getCursorKind(cp.c[0]) != CXCursor_TypeRef)) break;
    c = cp.c[cp.count - 1];
  }
  return c;
}

/* Restrict the use to the immediately following guard. In particular a later
   assignment or a call with &length must invalidate the initializer estimate. */
static bool immediate_guard(scan_ctx *ctx, CXCursor var, unsigned lhs) {
  unsigned start, end;
  if (!cursor_span(ctx, var, &start, &end) || end >= lhs || span_has_macro(ctx, end, lhs)) return false;
  char prefix[128];
  size_t n = 0;
  for (unsigned i = end; i < lhs; i++) {
    if (isspace((unsigned char)ctx->src[i])) continue;
    if (n == sizeof(prefix) - 1) return false;
    prefix[n++] = ctx->src[i];
  }
  prefix[n] = 0;
  const char *guard;
  if (strncmp(prefix, ";if(", 4) == 0) guard = prefix + 4;
  else if (strncmp(prefix, ";return", 7) == 0) guard = prefix + 7;
  else return false;
  if (!*guard) return true;
  CXString name = g_lc.getCursorSpelling(var);
  const char *id = g_lc.getCString(name);
  bool ok = id && strncmp(guard, id, strlen(id)) == 0 && strcmp(guard + strlen(id), ">0&&") == 0;
  g_lc.disposeString(name);
  return ok;
}

/* Estimate successful output bytes only. Each %s must be a NUL-terminated
   char array of known extent. An unsupported conversion invalidates the range. */
static void snprintf_bounds(scan_ctx *ctx, CXCursor lhs, tmt_site *site) {
  CXCursor ref = format_operand(lhs, true);
  if (g_lc.getCursorKind(ref) != CXCursor_DeclRefExpr) return;
  CXCursor var = g_lc.getCursorReferenced(ref);
  if (g_lc.getCursorKind(var) != CXCursor_VarDecl ||
      g_lc.getCanonicalType(g_lc.getCursorType(var)).kind != CXType_Int) return;
  CXCursor call = g_lc.Cursor_getVarDeclInitializer(var);
  if (g_lc.getCursorKind(call) != CXCursor_CallExpr ||
      !immediate_guard(ctx, var, site->lhs_start_off)) return;
  CXCursor fn = g_lc.getCursorReferenced(call);
  if (g_lc.getCursorKind(fn) != CXCursor_FunctionDecl) return;
  CXString name = g_lc.getCursorSpelling(fn);
  const char *id = g_lc.getCString(name);
  int index = id && strcmp(id, "snprintf") == 0 ? 2 :
              id && strcmp(id, "__builtin___snprintf_chk") == 0 ? 4 : -1;
  g_lc.disposeString(name);
  int argc = g_lc.Cursor_getNumArguments(call);
  if (index < 0 || index >= argc) return;
  CXCursor fmt = format_operand(g_lc.Cursor_getArgument(call, index++), false);
  if (g_lc.getCursorKind(fmt) != CXCursor_StringLiteral) return;
  CXString spelling = g_lc.getCursorSpelling(fmt);
  const char *p = g_lc.getCString(spelling);
  uint32_t min = 0, max = 0;
  if (!p || *p++ != '"') goto done;
  while (*p && *p != '"') {
    if (*p == '\\' || (unsigned char)*p >= 128 || max == INT_MAX) goto done;
    if (*p++ == '%') {
      if (*p == 's' && index < argc) {
        p++;
        CXCursor arg = format_operand(g_lc.Cursor_getArgument(call, index++), false);
        CXType type = g_lc.getCanonicalType(g_lc.getCursorType(arg));
        if (type.kind != CXType_ConstantArray) goto done;
        enum CXTypeKind elem = g_lc.getArrayElementType(type).kind;
        long long size = g_lc.Type_getSizeOf(type);
        if ((elem != CXType_Char_S && elem != CXType_Char_U) || size < 1 || size - 1 > INT_MAX - max) goto done;
        max += (uint32_t)(size - 1);
        continue;
      }
      if (*p++ != '%') goto done;
    }
    min++;
    max++;
  }
  if (*p == '"' && !p[1] && index == argc && max) {
    site->format_min = min;
    site->format_max = max;
  }
done:
  g_lc.disposeString(spelling);
}

/* Whether the site (s, e, rule) was taken already in this function (and takes it when not) */
static bool src_site_seen(scan_ctx *ctx, unsigned s, unsigned e, uint32_t rule) {
  for (size_t k = ctx->n_src_seen; k > ctx->fn.src_seen_base; k--) {
    const struct src_seen_s *t = &ctx->src_seen[k - 1];
    if (t->s == s && t->e == e && t->rule == rule) return true;
  }
  if (ctx->n_src_seen == ctx->cap_src_seen) {
    size_t ncap = ctx->cap_src_seen ? ctx->cap_src_seen * 2 : 64;
    struct src_seen_s *n = (struct src_seen_s *)realloc(ctx->src_seen, ncap * sizeof(*n));
    if (!n) return false;
    ctx->src_seen = n;
    ctx->cap_src_seen = ncap;
  }
  ctx->src_seen[ctx->n_src_seen++] = (struct src_seen_s){ s, e, rule };
  return false;
}

/* The value of a constant expression: 1 nonzero, 0 zero, -1 not a constant (or one with effects,
   (log(), 1), or wider than 64 bits, which the accessors cut) */
static int const_truth(CXCursor c) {
  long long size = g_lc.Type_getSizeOf(g_lc.getCanonicalType(g_lc.getCursorType(c)));
  if (size > 8 || subtree_has_side_effect(c)) return -1;
  CXEvalResult ev = g_lc.Cursor_Evaluate(c);
  if (!ev) return -1;
  int r = -1;
  CXEvalResultKind k = g_lc.EvalResult_getKind(ev);
  if (k == CXEval_Int) r = g_lc.EvalResult_getAsLongLong(ev) != 0;
  else if (k == CXEval_Float) r = g_lc.EvalResult_getAsDouble(ev) != 0.0;
  g_lc.EvalResult_dispose(ev);
  return r;
}

/* C11 stdbool.h defines these as macros. Only accept the complete, directly written
   argument or assignment RHS, with its expected value and no side effects. */
static uint32_t boolean_literal(scan_ctx *ctx, CXCursor c, unsigned *start, unsigned *end) {
  if (!cursor_span(ctx, c, start, end)) return 0;
  const char *text = ctx->src + *start;
  if (*end - *start == 4 && !memcmp(text, "true", 4) && const_truth(c) == 1) return 3u;
  if (*end - *start == 5 && !memcmp(text, "false", 5) && const_truth(c) == 0) return 4u;
  return 0;
}

static bool ends_in_boolean_assignment(scan_ctx *ctx, CXCursor node, unsigned start, unsigned end) {
  if (g_lc.getCursorKind(node) != CXCursor_BinaryOperator ||
      g_lc.getCursorBinaryOperatorKind(node) != CXBinaryOperator_Assign) return false;
  child_pair cp = { .count = 0 };
  g_lc.visitChildren(node, collect_two_children, &cp);
  unsigned rs = 0, re = 0;
  return cp.count == 2 && boolean_literal(ctx, cp.c[1], &rs, &re) && start < rs && re == end &&
         !span_has_macro(ctx, start, rs);
}

/* The expression's text as far as the record holds it. A longer one is rewritten from the source by
   its offsets (tmt_apply_single_source_mutant) */
static void copy_expr_text(const scan_ctx *ctx, unsigned s, unsigned e, tmt_site *site) {
  size_t len = e - s;
  if (len >= sizeof(site->expr_text)) len = sizeof(site->expr_text) - 1;
  memcpy(site->expr_text, ctx->src + s, len);
  site->expr_text[len] = '\0';
}

/* Where the operator goes in a site's span */
enum { SRC_OP_NONE, SRC_OP_PREFIX, SRC_OP_AFTER };

/* A site of a rule judged by rebuilding the source: node's written span, when it lies in the range,
   holds no macro expansion and no preprocessor line, and fits the record whole. op_str is the
   operator's token: the span's first one (SRC_OP_PREFIX) or the first after `after` (SRC_OP_AFTER),
   never one inside an operand (a[i++]++ is the outer ++). operand: the part a mutant keeps */
static bool is_compile_time_size_test(CXCursor c);

/* Whether the profile makes a mutant of the rule at a site with this op */
static bool profile_takes(const scan_ctx *ctx, uint32_t rule, uint32_t op) {
  bool pointer = (op & (TMT_SRC_LHS_PTR | TMT_SRC_RHS_PTR)) != 0, plain = (op & TMT_SRC_COND_PLAIN) != 0;
  /* A condition's site makes the condition-negate mutants as well, an arithmetic one the exchange (mode 1) */
  uint32_t made = rule == TMT_RULE_COND_CONST ? TMT_RULE_COND_NEGATE : rule;
  uint32_t mode = rule == TMT_RULE_ARITH_OP ? 1u : op;
  bool logic = ctx->opts->profile == TMT_PROFILE_LOGIC, narrow = logic || ctx->opts->profile == TMT_PROFILE_TARGETED;
  return tmt_profile_has_rule(narrow, logic, made,
                              tmt_strong_mutant(made, mode, pointer, plain));
}

static const char *switch_refusal_text(uint32_t why) {
  static const char *const names[] = { "", "const-expr", "operand-type", "wide-bit-field", "floating-point", "temporary-lifetime",
                                       "signed-wrap" };
  return why < sizeof(names) / sizeof(names[0]) ? names[why] : "";
}

/* Lets a site be switched at run time, or notes why it cannot */
static void set_switch(const scan_ctx *ctx, tmt_site *site, uint32_t why) {
  site->probe_eligible = why == TMT_SWITCH_OK && !ctx->opts->source_only && ctx->opts->profile != TMT_PROFILE_SOURCE_ONLY;
  snprintf(site->skip_reason, sizeof(site->skip_reason), "%s", switch_refusal_text(why));
}

/* A place where the compiler needs a constant, or may want one */
static bool wants_constant(const scan_ctx *ctx, CXCursor expr) {
  if (ctx->fn.no_probe_ctx > 0 || ctx->fn.is_constexpr) return true;
  /* An unevaluated call in 0 && f() is harmless. Only ask whether clang can fold the
     expression, without using the value to justify dropping any side effects. */
  CXEvalResult ev = g_lc.Cursor_Evaluate(expr);
  if (!ev) return false;
  CXEvalResultKind kind = g_lc.EvalResult_getKind(ev);
  g_lc.EvalResult_dispose(ev);
  return kind == CXEval_Int || kind == CXEval_Float;
}

static bool may_overload(const scan_ctx *ctx, CXCursor c);

static void push_source_site_range(scan_ctx *ctx, CXCursor node, CXSourceRange range, bool system_macro_arg,
                                  uint32_t rule, uint32_t op, const char *op_str,
                                  int where, const CXCursor *after, const CXCursor *operand) {
  unsigned s_off = 0, e_off = 0, line = 0, col = 0;
  CXFile f = NULL;
  CXSourceLocation start = g_lc.getRangeStart(range), end = g_lc.getRangeEnd(range);
  if (system_macro_arg) {
    g_lc.getSpellingLocation(start, &f, &line, &col, &s_off);
    g_lc.getSpellingLocation(end, NULL, NULL, NULL, &e_off);
  } else {
    g_lc.getExpansionLocation(start, &f, &line, &col, &s_off);
    if (ctx->opts->translation_unit && !cursor_expands_in_main_file(ctx, end)) return;
    g_lc.getExpansionLocation(end, NULL, NULL, NULL, &e_off);
  }
  if (!f || (ctx->main_file && !g_lc.File_isEqual(f, ctx->main_file)) || s_off >= e_off || e_off > ctx->src_len) return;
  unsigned min_off = s_off;
  if (where == SRC_OP_AFTER) {
    unsigned as = 0, ae = 0;
    if (!after || !cursor_span(ctx, *after, &as, &ae) || ae <= s_off || ae > e_off) return;
    min_off = ae;
  }
  uint32_t op_s = 0, op_e = 0;
  bool boolean_ok = (rule == TMT_RULE_COND_CONST && (op == 3u || op == 4u)) ||
                    (rule == TMT_RULE_RETURN_VALUE && (op & 4u) != 0);
  bool blocked = system_macro_arg ? span_reads_its_line(ctx, s_off, e_off) || !span_records_whole(ctx, s_off, e_off) :
                 span_has_macro(ctx, s_off, e_off) &&
                 !(rule == TMT_RULE_STMT_REMOVE && ends_in_boolean_assignment(ctx, node, s_off, e_off));
  bool in_scope = span_in_ranges(ctx, line, s_off, e_off);
  bool taken = profile_takes(ctx, rule, op);
  if ((!boolean_ok && (blocked || (!system_macro_arg &&
                                    (ends_in_macro_arg(range) ||
                                     !verify_tokens_non_macro(ctx, range, op_str, min_off, &op_s, &op_e))))) ||
      (where == SRC_OP_PREFIX && op_s != s_off) || span_has_directive(ctx->src, s_off, e_off)) {
    if (in_scope && taken) record_skipped_macro(ctx, line);
    return;
  }
  if (src_site_seen(ctx, s_off, e_off, rule)) return;
  uint32_t occ = rule == TMT_RULE_MEMCPY_LENGTH ? ++ctx->fn.occ_memcpy : ++ctx->fn.occ_src;
  if (!taken) return; /* counted all the same: the ids do not depend on the profile */
  if (!in_scope) {
    ctx->out->skipped_out_of_range++;
    return;
  }
  tmt_site site;
  memset(&site, 0, sizeof(site));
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
  /* ! and a plain condition are switched at run time; the others are evaluated by source replay */
  if ((rule == TMT_RULE_UNARY_OP && op == 3u) || (rule == TMT_RULE_COND_CONST && (op & TMT_SRC_COND_PLAIN) != 0)) {
    bool overloads = may_overload(ctx, operand ? *operand : node);
    if (overloads) site.op |= TMT_SRC_OVERLOADS;
    set_switch(ctx, &site, tmt_switch_refusal(wants_constant(ctx, node), !overloads, false, false, false, false));
  }
  snprintf(site.file, sizeof(site.file), "%s", ctx->rel_path);
  snprintf(site.enclosing_fn, sizeof(site.enclosing_fn), "%s", ctx->fn.name);
  copy_expr_text(ctx, s_off, e_off, &site);
  apply_inline_ignore(&ctx->ignores, s_off, &site);
  tmt_site_list_push(ctx->out, &site);
}

static void push_source_site(scan_ctx *ctx, CXCursor node, uint32_t rule, uint32_t op, const char *op_str,
                             int where, const CXCursor *after, const CXCursor *operand) {
  push_source_site_range(ctx, node, g_lc.getCursorExtent(node), false, rule, op, op_str, where, after, operand);
}

/* A null pointer constant: 0 through parentheses and casts ((void *)0, (char *)(0)) */
static bool is_null_constant(CXCursor c) {
  for (int depth = 0; depth < 16; depth++) {
    enum CXCursorKind k = g_lc.getCursorKind(c);
    if (k == CXCursor_IntegerLiteral) return const_truth(c) == 0;
    if (k == CXCursor_GNUNullExpr || k == CXCursor_CXXNullPtrLiteralExpr) return true; /* nullptr (C23) */
    if (k != CXCursor_ParenExpr && k != CXCursor_CStyleCastExpr && k != CXCursor_UnexposedExpr) return false;
    child_list cl = { 0 };
    g_lc.visitChildren(c, collect_children, &cl);
    CXCursor last = cl.count > 0 ? cl.c[cl.count - 1] : c;
    bool expr = cl.count > 0 && g_lc.isExpression(g_lc.getCursorKind(last));
    free(cl.c);
    if (!expr) return false;
    c = last;
  }
  return false;
}

/* An expression statement that does something on its own: a call, an assignment, an increment,
   or one of them cast to void */
static bool statement_acts(CXCursor c) {
  enum CXCursorKind ck = g_lc.getCursorKind(c);
  if (ck == CXCursor_CallExpr || ck == CXCursor_CompoundAssignOperator) return true;
  if (ck == CXCursor_BinaryOperator) return g_lc.getCursorBinaryOperatorKind(c) == CXBinaryOperator_Assign;
  if (ck == CXCursor_UnaryOperator) {
    enum CXUnaryOperatorKind uk = g_lc.getCursorUnaryOperatorKind(c);
    return uk == CXUnaryOperator_PostInc || uk == CXUnaryOperator_PreInc || uk == CXUnaryOperator_PostDec ||
           uk == CXUnaryOperator_PreDec;
  }
  if (ck == CXCursor_ParenExpr ||
      (ck == CXCursor_CStyleCastExpr && g_lc.getCanonicalType(g_lc.getCursorType(c)).kind == CXType_Void)) {
    child_list cl = { 0 };
    g_lc.visitChildren(c, collect_children, &cl);
    bool acts = cl.count > 0 && statement_acts(cl.c[cl.count - 1]);
    free(cl.c);
    return acts;
  }
  return false;
}

/* The character before offset s, blanks, line splices and block comments skipped ('\0': none) */
static char char_before(const scan_ctx *ctx, unsigned s) {
  while (s > 0) {
    char ch = ctx->src[--s];
    if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f' || ch == '\v' || ch == '\\') continue;
    if (ch == '/' && s > 0 && ctx->src[s - 1] == '*') {
      /* back to the comment's start */
      s--;
      while (s >= 2 && !(ctx->src[s - 2] == '/' && ctx->src[s - 1] == '*')) s--;
      if (s < 2) return '\0';
      s -= 2;
      continue;
    }
    return ch;
  }
  return '\0';
}

/* Whether the block at offset s is the body of a GNU statement expression: "({" */
static bool block_is_statement_expression(const scan_ctx *ctx, unsigned s) {
  return char_before(ctx, s) == '(';
}

/* Where a declaration's initializer starts: after the first "=" at bracket depth 0 from its name
   (at offset name) to its end (UINT_MAX: none), comments skipped */
static unsigned decl_init_offset(const scan_ctx *ctx, unsigned name, unsigned end) {
  int depth = 0;
  for (unsigned i = name; i < end && i < ctx->src_len; i++) {
    char ch = ctx->src[i];
    if (ch == '/' && i + 1 < end && ctx->src[i + 1] == '*') {
      for (i += 2; i + 1 < end && !(ctx->src[i] == '*' && ctx->src[i + 1] == '/'); i++) {}
      i++;
    } else if (ch == '/' && i + 1 < end && ctx->src[i + 1] == '/') {
      while (i < end && ctx->src[i] != '\n') i++;
    } else if (ch == '(' || ch == '[' || ch == '{') {
      depth++;
    } else if (ch == ')' || ch == ']' || ch == '}') {
      if (depth > 0) depth--; /* one opened before the name: int (*fn)(int) = ... */
    } else if (depth == 0 && ch == '=') {
      return i + 1;
    } else if (depth == 0 && (ch == ',' || ch == ';')) {
      return UINT_MAX;
    }
  }
  return UINT_MAX;
}

/* Whether src[s, e) holds word as a whole identifier */
static bool span_has_word(const scan_ctx *ctx, unsigned s, unsigned e, const char *word) {
  size_t n = strlen(word);
  for (size_t i = s; i + n <= e && e <= ctx->src_len; i++) {
    if (memcmp(ctx->src + i, word, n) == 0 && (i == 0 || !is_ident_char(ctx->src[i - 1])) &&
        (i + n == ctx->src_len || !is_ident_char(ctx->src[i + n]))) return true;
  }
  return false;
}

/* A fortified system memcpy may forward its third argument through a macro to the builtin.
   Recover only an argument with a nonempty spelling range inside that system macro invocation. */
static bool fortified_memcpy_arg(scan_ctx *ctx, CXSourceLocation call_start, CXSourceRange arg_range) {
  CXFile file = NULL, start_file = NULL, end_file = NULL;
  unsigned offset = 0, start = 0, end = 0;
  g_lc.getExpansionLocation(call_start, &file, NULL, NULL, &offset);
  g_lc.getSpellingLocation(g_lc.getRangeStart(arg_range), &start_file, NULL, NULL, &start);
  g_lc.getSpellingLocation(g_lc.getRangeEnd(arg_range), &end_file, NULL, NULL, &end);
  if (!file || !start_file || !end_file || (!ctx->main_file || !g_lc.File_isEqual(file, ctx->main_file)) ||
      !g_lc.File_isEqual(file, start_file) || !g_lc.File_isEqual(file, end_file) || start <= offset || start >= end) {
    return false;
  }
  CXCursor macro = g_lc.getCursor(ctx->tu, g_lc.getLocationForOffset(ctx->tu, file, offset));
  if (g_lc.getCursorKind(macro) != CXCursor_MacroExpansion) return false;
  CXString name = g_lc.getCursorSpelling(macro);
  const char *id = g_lc.getCString(name);
  bool memcpy_macro = id && strcmp(id, "memcpy") == 0;
  g_lc.disposeString(name);
  if (!memcpy_macro ||
      !g_lc.Location_isInSystemHeader(g_lc.getCursorLocation(g_lc.getCursorReferenced(macro)))) return false;

  CXToken *tokens = NULL;
  unsigned count = 0;
  g_lc.tokenize(ctx->tu, g_lc.getCursorExtent(macro), &tokens, &count);
  unsigned first = 0, last = 0;
  int depth = 0, arg = 0;
  for (unsigned i = 1; i < count; i++) {
    if (g_lc.getTokenKind(tokens[i]) == CXToken_Comment) continue;
    CXString token = g_lc.getTokenSpelling(ctx->tu, tokens[i]);
    const char *text = g_lc.getCString(token);
    char punct = text && text[0] && !text[1] ? text[0] : 0;
    g_lc.disposeString(token);
    if (depth == 1 && (punct == ',' || punct == ')')) {
      if (arg == 2 || punct == ')') break;
      arg++;
      continue;
    }
    if (arg == 2) {
      CXSourceRange token_range = g_lc.getTokenExtent(ctx->tu, tokens[i]);
      if (!first) g_lc.getSpellingLocation(g_lc.getRangeStart(token_range), NULL, NULL, NULL, &first);
      g_lc.getSpellingLocation(g_lc.getRangeEnd(token_range), NULL, NULL, NULL, &last);
    }
    if (punct == '(' || punct == '[' || punct == '{') depth++;
    else if (punct == ')' || punct == ']' || punct == '}') depth--;
  }
  if (tokens) g_lc.disposeTokens(ctx->tu, tokens, count);
  return first == start && last == end;
}

/* Only direct calls to memcpy and its compiler builtins have the standard size argument. */
static void scan_memcpy_length(scan_ctx *ctx, CXCursor call, int argc) {
  if (argc != 3 && argc != 4) return;
  CXCursor fn = g_lc.getCursorReferenced(call);
  if (g_lc.getCursorKind(fn) != CXCursor_FunctionDecl) {
    child_pair children = {0};
    g_lc.visitChildren(call, collect_two_children, &children);
    if (!children.count) return;
    fn = g_lc.getCursorReferenced(format_operand(children.c[0], false));
  }
  if (g_lc.getCursorKind(fn) != CXCursor_FunctionDecl || !type_is_pointer(call) ||
      !type_is_pointer(g_lc.Cursor_getArgument(fn, 0)) || !type_is_pointer(g_lc.Cursor_getArgument(fn, 1))) return;
  CXType size_type = g_lc.getCanonicalType(g_lc.getCursorType(g_lc.Cursor_getArgument(fn, 2)));
  if (!is_unsigned_kind(size_type.kind)) return;
  CXString name = g_lc.getCursorSpelling(fn);
  const char *id = g_lc.getCString(name);
  bool checked = id && argc == 4 && strcmp(id, "__builtin___memcpy_chk") == 0;
  bool match = checked || (id && argc == 3 && (strcmp(id, "memcpy") == 0 || strcmp(id, "__builtin_memcpy") == 0));
  g_lc.disposeString(name);
  if (!match) return;
  CXCursor length = g_lc.Cursor_getArgument(call, 2);
  if (const_truth(length) == 0) return;
  CXSourceRange range = g_lc.getCursorExtent(length);
  CXSourceLocation call_start = g_lc.getRangeStart(g_lc.getCursorExtent(call));
  bool fortified = checked && fortified_memcpy_arg(ctx, call_start, range);
  if (!fortified) {
    CXFile spelled = NULL, expanded = NULL;
    unsigned so = 0, eo = 0;
    g_lc.getSpellingLocation(call_start, &spelled, NULL, NULL, &so);
    g_lc.getExpansionLocation(call_start, &expanded, NULL, NULL, &eo);
    if (!spelled || !expanded || !g_lc.File_isEqual(spelled, expanded) || so != eo) return;
  }
  push_source_site_range(ctx, length, range, fortified, TMT_RULE_MEMCPY_LENGTH, 1u, NULL, SRC_OP_NONE, NULL, NULL);
}

static void scan_statement_removals(scan_ctx *ctx, CXCursor cursor, bool value_last) {
  child_list children = {0};
  g_lc.visitChildren(cursor, collect_children, &children);
  int end = children.count - (value_last ? 1 : 0);
  for (int i = 0; i < end; i++) {
    if (statement_acts(children.c[i])) {
      push_source_site(ctx, children.c[i], TMT_RULE_STMT_REMOVE, 0u, NULL, SRC_OP_NONE, NULL, NULL);
    }
  }
  free(children.c);
}

/* The source-rebuilt rules on statements and expressions other than binary operators */
/* The expression inside parentheses and implicit conversions */
static CXCursor strip_parens(CXCursor c) {
  for (int depth = 0; depth < 32; depth++) {
    enum CXCursorKind k = g_lc.getCursorKind(c);
    if (k != CXCursor_ParenExpr && k != CXCursor_UnexposedExpr) return c;
    child_pair cp = { .count = 0 };
    g_lc.visitChildren(c, collect_two_children, &cp);
    if (cp.count != 1) return c;
    c = cp.c[0];
  }
  return c;
}

/* A condition tested for its own value: no comparison, &&, || or ! at its top, which have mutants of
   their own, and no constant */
static bool is_plain_condition(CXCursor cond) {
  if (const_truth(cond) >= 0) return false;
  CXCursor c = strip_parens(cond);
  enum CXCursorKind k = g_lc.getCursorKind(c);
  if (k == CXCursor_UnaryOperator) return g_lc.getCursorUnaryOperatorKind(c) != CXUnaryOperator_LNot;
  if (k != CXCursor_BinaryOperator) return true;
  enum CXBinaryOperatorKind bk = g_lc.getCursorBinaryOperatorKind(c);
  return binop_to_cmp_op(bk) == 0 && bk != CXBinaryOperator_LAnd && bk != CXBinaryOperator_LOr;
}

static bool leaves(CXCursor stmt) {
  enum CXCursorKind k = g_lc.getCursorKind(stmt);
  if (k == CXCursor_ReturnStmt || k == CXCursor_BreakStmt || k == CXCursor_ContinueStmt || k == CXCursor_GotoStmt ||
      k == CXCursor_IndirectGotoStmt) return true;
  if (k != CXCursor_CompoundStmt) return false;
  child_list cl = { 0 };
  g_lc.visitChildren(stmt, collect_children, &cl);
  bool r = cl.count > 0 && leaves(cl.c[cl.count - 1]);
  free(cl.c);
  return r;
}

/* if (bad) return ...; without an else: the mutant tests the condition and goes on. The condition is
   kept as it is written, so whole macro calls in it (NULL, IS_ERR(p)) do no harm */
static void scan_guard(scan_ctx *ctx, CXCursor cond, CXCursor body) {
  unsigned s = 0, e = 0, line = 0, col = 0;
  if (!leaves(body) || !cursor_span(ctx, cond, &s, &e) || const_truth(cond) >= 0 || is_compile_time_size_test(cond)) return;
  CXSourceRange range = g_lc.getCursorExtent(cond);
  g_lc.getExpansionLocation(g_lc.getRangeStart(range), NULL, &line, &col, NULL);
  bool in_scope = span_in_ranges(ctx, line, s, e);
  if (ends_in_macro_arg(range) || macro_cuts_expression(ctx, cond, s, e) || tmt_inside_larger_span(ctx->mx_s, ctx->mx_e, (uint32_t)ctx->n_mx, s, e) ||
      span_has_directive(ctx->src, s, e) || span_reads_its_line(ctx, s, e) || !span_records_whole(ctx, s, e)) {
    if (in_scope) record_skipped_macro(ctx, line);
    return;
  }
  uint32_t occ = ++ctx->fn.occ_guard;
  if (!in_scope) {
    ctx->out->skipped_out_of_range++;
    return;
  }
  tmt_site site;
  memset(&site, 0, sizeof(site));
  site.rule = TMT_RULE_GUARD_OUTCOME;
  site.start_off = site.lhs_start_off = site.op_start_off = site.op_end_off = s;
  site.end_off = site.lhs_end_off = e;
  site.line = line;
  site.col = col;
  site.occurrence = occ;
  if (may_overload(ctx, cond)) site.op = TMT_SRC_OVERLOADS;
  set_switch(ctx, &site, tmt_switch_refusal(wants_constant(ctx, cond), !site.op, false, false, false, false));
  snprintf(site.file, sizeof(site.file), "%s", ctx->rel_path);
  snprintf(site.enclosing_fn, sizeof(site.enclosing_fn), "%s", ctx->fn.name);
  copy_expr_text(ctx, s, e, &site);
  apply_inline_ignore(&ctx->ignores, s, &site);
  tmt_site_list_push(ctx->out, &site);
}

typedef struct {
  const scan_ctx *ctx;
  bool found;
} temporary_search;

/* C++: whether the call, or the cast, binds an rvalue reference that is not const (int &&). A number bound to it is
   an object made for the statement, which libclang shows as a conversion like any other; a name moved there
   (std::move(x)) is taken for one too */
static bool binds_rvalue_reference(const scan_ctx *ctx, CXCursor c, enum CXCursorKind k) {
  if (k == CXCursor_CallExpr) {
    CXType fn = g_lc.getCanonicalType(g_lc.getCursorType(g_lc.getCursorReferenced(c)));
    for (int depth = 0; depth < 4 && (fn.kind == CXType_Pointer || fn.kind == CXType_LValueReference || fn.kind == CXType_RValueReference ||
                                      fn.kind == CXType_MemberPointer); depth++) {
      fn = g_lc.getCanonicalType(g_lc.getPointeeType(fn));
    }
    if (fn.kind != CXType_FunctionProto) { /* what is called has no name: a table's entry, a call's result */
      child_pair cp = { .count = 0 };
      g_lc.visitChildren(c, collect_two_children, &cp);
      if (cp.count) fn = g_lc.getCanonicalType(g_lc.getPointeeType(g_lc.getCanonicalType(g_lc.getCursorType(cp.c[0]))));
    }
    const int n = g_lc.getNumArgTypes(fn);
    for (int i = 0; i < n; i++) {
      if (g_lc.getCanonicalType(g_lc.getArgType(fn, (unsigned)i)).kind == CXType_RValueReference) return true;
    }
    return false;
  }
  if (k != CXCursor_CXXStaticCastExpr && k != CXCursor_CStyleCastExpr && k != CXCursor_CXXFunctionalCastExpr) return false;
  /* The type a cast names is not the type of its value: "&&" between its start and its operand, or a name for one */
  child_list cl = { 0 };
  g_lc.visitChildren(c, collect_children, &cl);
  bool found = false;
  for (int i = 0; i < cl.count && !found; i++) {
    found = g_lc.getCursorKind(cl.c[i]) == CXCursor_TypeRef &&
            g_lc.getCanonicalType(g_lc.getCursorType(cl.c[i])).kind == CXType_RValueReference;
  }
  unsigned s = 0, e = 0, os = 0, oe = 0;
  if (cl.count && cursor_span(ctx, c, &s, &e) && cursor_span(ctx, cl.c[cl.count - 1], &os, &oe)) {
    for (unsigned i = s; i + 1 < os && !found; i++) found = ctx->src[i] == '&' && ctx->src[i + 1] == '&';
  }
  free(cl.c);
  return found;
}

/* Finds an object that lives to the end of the full expression: a compound literal, or a value of class type
   that is no name for an object already there (a call's result, T(x), a lambda). C++ also makes them where
   nothing is written: a default argument (an expression without a child) and a number that a reference is
   bound to (a const value that stands for no declaration, or binds_rvalue_reference) */
static enum CXChildVisitResult find_temporary(CXCursor c, CXCursor parent, CXClientData data) {
  (void)parent;
  temporary_search *t = (temporary_search *)data;
  enum CXCursorKind k = g_lc.getCursorKind(c);
  if (!g_lc.isExpression(k)) return CXChildVisit_Recurse;
  CXType type = g_lc.getCanonicalType(g_lc.getCursorType(c));
  /* a class, or a template's type that may be one */
  bool object = type.kind == CXType_Record || type.kind == CXType_Unexposed || type.kind == CXType_Dependent;
  if (k == CXCursor_CompoundLiteralExpr || (t->ctx->cxx && binds_rvalue_reference(t->ctx, c, k))) {
    t->found = true;
  } else if (k == CXCursor_UnexposedExpr) {
    child_pair cp = { .count = 0 };
    g_lc.visitChildren(c, collect_two_children, &cp);
    t->found = t->ctx->cxx && ((object && cp.count == 0) ||
                               (type.kind != CXType_Record && g_lc.isConstQualifiedType(type) &&
                                g_lc.getCursorKind(g_lc.getCursorReferenced(c)) == CXCursor_InvalidFile));
  } else {
    t->found = object && type.kind != CXType_Unexposed && k != CXCursor_DeclRefExpr && k != CXCursor_MemberRefExpr &&
               k != CXCursor_ArraySubscriptExpr && k != CXCursor_ParenExpr && k != CXCursor_UnaryOperator &&
               k != CXCursor_CXXThisExpr;
  }
  return t->found ? CXChildVisit_Break : CXChildVisit_Recurse;
}

/* Whether a statement expression around expr would end an object of its operands too early */
static bool makes_temporary(const scan_ctx *ctx, CXCursor expr) {
  temporary_search t = { .ctx = ctx };
  g_lc.visitChildren(expr, find_temporary, &t);
  return t.found;
}

/* Whether an operator written on this operand may call a function of the program: in C++ a class, an
   enumeration or a template's type, itself or under an implicit conversion (x + 1 with X's operator int) */
static bool may_overload(const scan_ctx *ctx, CXCursor c) {
  if (!ctx->cxx) return false;
  for (int depth = 0; depth < 64; depth++) {
    enum CXTypeKind t = g_lc.getCanonicalType(g_lc.getCursorType(c)).kind;
    if (t == CXType_Record || t == CXType_Enum || t == CXType_Unexposed || t == CXType_Dependent) return true;
    enum CXCursorKind k = g_lc.getCursorKind(c);
    if (k == CXCursor_CallExpr) return g_lc.getCursorKind(g_lc.getCursorReferenced(c)) == CXCursor_ConversionFunction;
    if (k != CXCursor_ParenExpr && k != CXCursor_UnexposedExpr) return false;
    child_pair cp = { .count = 0 };
    g_lc.visitChildren(c, collect_two_children, &cp);
    if (cp.count != 1) return false;
    c = cp.c[0];
  }
  return true;
}

/* An integer up to 64 bits: what an arithmetic probe computes with */
static bool type_is_switchable(CXCursor c) {
  CXType t = g_lc.getCanonicalType(g_lc.getCursorType(c));
  return is_unsigned_kind(t.kind) || is_signed_kind(t.kind) || t.kind == CXType_WChar;
}

/* Why the operator expr with the operands l and r cannot be switched (TMT_SWITCH_OK: it can). Floating
   operators never are: a compiler may round a * b and a sum of it once, also across statements (GCC), and a
   branch between two operators may run both, whose exceptions the program can read. Nor are signed ones that wrap:
   0 + INT_MIN and 0 - INT_MIN are the same then, and the probe would note a change */
static uint32_t arith_refusal(const scan_ctx *ctx, CXCursor expr, CXCursor l, CXCursor r) {
  bool floating = type_is_floating(expr) || type_is_floating(l) || type_is_floating(r);
  bool type_ok = floating || (type_is_switchable(l) && type_is_switchable(r) && type_is_switchable(expr) &&
                              !may_overload(ctx, l) && !may_overload(ctx, r));
  return tmt_switch_refusal(wants_constant(ctx, expr), type_ok, has_wide_bitfield(l) || has_wide_bitfield(r), floating,
                            makes_temporary(ctx, expr),
                            ctx->opts->signed_wraps && !is_unsigned_kind(g_lc.getCanonicalType(g_lc.getCursorType(expr)).kind));
}

/* The same for && and ||. With a constant on one side the compiler may leave out the branch, and a call in it
   that nothing defines (if (FEATURE && x) missing(x);) */
static uint32_t logic_refusal(const scan_ctx *ctx, CXCursor expr, CXCursor l, CXCursor r) {
  /* A constant RHS only decides the result for && false and || true. */
  int decisive = g_lc.getCursorBinaryOperatorKind(expr) == CXBinaryOperator_LOr;
  return tmt_switch_refusal(wants_constant(ctx, expr) || const_truth(l) >= 0 || const_truth(r) == decisive,
                            !may_overload(ctx, l) && !may_overload(ctx, r), false, false, makes_temporary(ctx, expr), false);
}

/* What the right operand's value rules out (TMT_SRC_RHS_ZERO, TMT_SRC_RHS_UNIT). Nothing where the operator, or
   the one in its place, may be a function of the program, whatever the value; nor for a type wider than 64 bits
   (x86-64's long double), whose value a double would round (const_truth) */
static uint32_t right_value_flags(const scan_ctx *ctx, CXCursor l, CXCursor r) {
  if (may_overload(ctx, l) || may_overload(ctx, r)) return 0;
  int truth = const_truth(r);
  if (truth <= 0) return truth == 0 ? TMT_SRC_RHS_ZERO : 0u;
  CXEvalResult ev = g_lc.Cursor_Evaluate(r);
  if (!ev) return 0;
  CXEvalResultKind k = g_lc.EvalResult_getKind(ev);
  long long i = k == CXEval_Int ? g_lc.EvalResult_getAsLongLong(ev) : 0;
  double d = k == CXEval_Float ? g_lc.EvalResult_getAsDouble(ev) : 0.0;
  g_lc.EvalResult_dispose(ev);
  /* -1 of an unsigned type is its largest value */
  bool minus = i == -1 && is_signed_kind(g_lc.getCanonicalType(g_lc.getCursorType(r)).kind);
  return i == 1 || minus || d == 1.0 || d == -1.0 ? TMT_SRC_RHS_UNIT : 0u;
}

/* Whether the first child of an if statement is an initializer, if (init; condition): a ";" ends it, or stands
   between it and the next child, outside of any brackets. Tokens, as comments may hold any character */
static bool starts_with_init(const scan_ctx *ctx, CXCursor first, CXCursor next) {
  unsigned s = 0, e = 0, ns = 0, ne = 0;
  if (!cursor_span(ctx, first, &s, &e) || !cursor_span(ctx, next, &ns, &ne) || e > ns) return false;
  if (ctx->src[e - 1] == ';') return true; /* a declaration, or nothing */
  CXToken *tokens = NULL;
  unsigned count = 0;
  g_lc.tokenize(ctx->tu, g_lc.getRange(g_lc.getLocationForOffset(ctx->tu, ctx->main_file, e),
                                       g_lc.getLocationForOffset(ctx->tu, ctx->main_file, ns)), &tokens, &count);
  int depth = 0;
  bool found = false;
  for (unsigned i = 0; i < count && depth >= 0 && !found; i++) {
    unsigned at = 0;
    g_lc.getExpansionLocation(g_lc.getTokenLocation(ctx->tu, tokens[i]), NULL, NULL, NULL, &at);
    if (at >= ns) break;
    if (g_lc.getTokenKind(tokens[i]) != CXToken_Punctuation) continue;
    CXString token = g_lc.getTokenSpelling(ctx->tu, tokens[i]);
    const char *text = g_lc.getCString(token);
    const char punct = text && text[0] && !text[1] ? text[0] : '\0';
    g_lc.disposeString(token);
    found = depth == 0 && punct == ';';
    depth += (punct == '(' || punct == '[' || punct == '{') - (punct == ')' || punct == ']' || punct == '}');
  }
  if (tokens) g_lc.disposeTokens(ctx->tu, tokens, count);
  return found;
}

static void scan_source_rules(scan_ctx *ctx, CXCursor cursor, enum CXCursorKind kind) {
  child_list cl = { 0 };
  if (kind == CXCursor_CallExpr) {
    int n = g_lc.Cursor_getNumArguments(cursor);
    scan_memcpy_length(ctx, cursor, n);
    for (int i = 0; i < n; i++) {
      CXCursor arg = g_lc.Cursor_getArgument(cursor, (unsigned)i);
      unsigned start = 0, end = 0;
      uint32_t op = boolean_literal(ctx, arg, &start, &end);
      if (op) push_source_site(ctx, arg, TMT_RULE_COND_CONST, op, NULL, SRC_OP_NONE, NULL, NULL);
    }
  } else if (kind == CXCursor_UnaryOperator) {
    enum CXUnaryOperatorKind uk = g_lc.getCursorUnaryOperatorKind(cursor);
    g_lc.visitChildren(cursor, collect_children, &cl);
    if (cl.count == 1) {
      if (uk == CXUnaryOperator_Minus) {
        push_source_site(ctx, cursor, TMT_RULE_UNARY_OP, 1u, "-", SRC_OP_PREFIX, NULL, &cl.c[0]);
      } else if (uk == CXUnaryOperator_Not) {
        push_source_site(ctx, cursor, TMT_RULE_UNARY_OP, 2u, "~", SRC_OP_PREFIX, NULL, &cl.c[0]);
      } else if (uk == CXUnaryOperator_LNot) {
        push_source_site(ctx, cursor, TMT_RULE_UNARY_OP, 3u, "!", SRC_OP_PREFIX, NULL, &cl.c[0]);
      } else if (uk == CXUnaryOperator_PreInc) {
        push_source_site(ctx, cursor, TMT_RULE_INC_DEC, 1u, "++", SRC_OP_PREFIX, NULL, &cl.c[0]);
      } else if (uk == CXUnaryOperator_PostInc) {
        push_source_site(ctx, cursor, TMT_RULE_INC_DEC, 1u, "++", SRC_OP_AFTER, &cl.c[0], &cl.c[0]);
      } else if (uk == CXUnaryOperator_PreDec) {
        push_source_site(ctx, cursor, TMT_RULE_INC_DEC, 2u, "--", SRC_OP_PREFIX, NULL, &cl.c[0]);
      } else if (uk == CXUnaryOperator_PostDec) {
        push_source_site(ctx, cursor, TMT_RULE_INC_DEC, 2u, "--", SRC_OP_AFTER, &cl.c[0], &cl.c[0]);
      }
    }
  } else if (kind == CXCursor_CompoundAssignOperator) {
    enum CXBinaryOperatorKind bk = g_lc.getCursorBinaryOperatorKind(cursor);
    g_lc.visitChildren(cursor, collect_children, &cl);
    const char *sp = binop_spelling(bk);
    if (cl.count == 2 && sp) {
      push_source_site(ctx, cursor, TMT_RULE_COMPOUND_ASSIGN, src_op_code(bk) | operand_flags(cl.c[0], cl.c[1]), sp,
                       SRC_OP_AFTER, &cl.c[0], NULL);
    }
  } else if (kind == CXCursor_IfStmt || kind == CXCursor_WhileStmt || kind == CXCursor_DoStmt ||
             kind == CXCursor_ForStmt || kind == CXCursor_ConditionalOperator) {
    g_lc.visitChildren(cursor, collect_children, &cl);
    /* the condition: if (c) s [else s], while (c) s, do s while (c), c ? a : b, and the for statement
       whose three clauses are all written (with one left out, which one it was does not show); an
       expression (C++'s if (int y = x) declares one). if (init; c) has one child more, before c */
    const bool init = kind == CXCursor_IfStmt && cl.count >= 3 && starts_with_init(ctx, cl.c[0], cl.c[1]);
    int at = kind == CXCursor_DoStmt || kind == CXCursor_ForStmt || init ? 1 : 0;
    bool known = kind == CXCursor_ForStmt ? cl.count == 4 : kind == CXCursor_ConditionalOperator ? cl.count == 3 :
                 kind == CXCursor_IfStmt ? cl.count - at >= 2 && cl.count - at <= 3 : cl.count == 2;
    /* and written where a condition stands: after "(" (if, while, do), after ";" (for); C++'s
       for (; int x = n; ) points its condition at the declarator */
    unsigned cs = 0, ce = 0;
    char before = known && at < cl.count && cursor_span(ctx, cl.c[at], &cs, &ce) ? char_before(ctx, cs) : '\0';
    bool placed = kind == CXCursor_ConditionalOperator || init || (kind == CXCursor_ForStmt ? before == ';' : before == '(');
    if (known && placed && at < cl.count && g_lc.isExpression(g_lc.getCursorKind(cl.c[at]))) {
      /* a constant condition (while (1)) gets no mutant that writes the same value */
      int t = const_truth(cl.c[at]);
      uint32_t op = t == 1 ? 1u : t == 0 ? 2u : is_plain_condition(cl.c[at]) ? TMT_SRC_COND_PLAIN : 0u;
      if (may_overload(ctx, cl.c[at])) op |= TMT_SRC_OVERLOADS;
      push_source_site(ctx, cl.c[at], TMT_RULE_COND_CONST, op, NULL, SRC_OP_NONE, NULL, NULL);
      if (kind == CXCursor_IfStmt && cl.count - at == 2) scan_guard(ctx, cl.c[at], cl.c[at + 1]);
    }
  } else if (kind == CXCursor_ReturnStmt) {
    g_lc.visitChildren(cursor, collect_children, &cl);
    if (cl.count == 1 && type_is_scalar(cl.c[0])) {
      unsigned bs = 0, be = 0;
      uint32_t bl = boolean_literal(ctx, cl.c[0], &bs, &be);
      if (bl == 3u || bl == 4u) {
        push_source_site(ctx, cl.c[0], TMT_RULE_RETURN_VALUE, 4u | (bl == 4u ? 2u : 0u), NULL, SRC_OP_NONE,
                         NULL, NULL);
      } else {
        /* op: 1 for a pointer, 2 when the value is 0 (0U, (0), 0.0, a null pointer) */
        bool ptr = type_is_pointer(cl.c[0]);
        bool zero = ptr ? is_null_constant(cl.c[0]) : const_truth(cl.c[0]) == 0;
        push_source_site(ctx, cl.c[0], TMT_RULE_RETURN_VALUE, (ptr ? 1u : 0u) | (zero ? 2u : 0u), NULL, SRC_OP_NONE,
                         NULL, NULL);
      }
    }
  } else if (kind == CXCursor_CompoundStmt) {
    /* an expression statement of the block that does something; not the last one of a statement
       expression, which is its value */
    unsigned bs = 0, be = 0;
    scan_statement_removals(ctx, cursor, cursor_span(ctx, cursor, &bs, &be) && block_is_statement_expression(ctx, bs));
  }
  free(cl.c);
}

static enum CXChildVisitResult ast_visit_node(CXCursor cursor, CXCursor parent, CXClientData data);
static enum CXChildVisitResult ast_visit(CXCursor cursor, CXCursor parent, CXClientData data);

/* Visits one cursor and, when the visit asks for it, its children (what libclang does with
   CXChildVisit_Recurse when it calls ast_visit) */
static void ast_visit_one(CXCursor cursor, CXCursor parent, scan_ctx *ctx) {
  if (ast_visit(cursor, parent, ctx) == CXChildVisit_Recurse) g_lc.visitChildren(cursor, ast_visit, ctx);
}

/* Visits a cursor; an operator's children are visited with its written span on the stack of
   enclosing operators */
static enum CXChildVisitResult ast_visit(CXCursor cursor, CXCursor parent, CXClientData data) {
  scan_ctx *ctx = (scan_ctx *)data;
  enum CXChildVisitResult r = ast_visit_node(cursor, parent, data);
  enum CXCursorKind k = g_lc.getCursorKind(cursor);
  bool op = k == CXCursor_BinaryOperator || k == CXCursor_ConditionalOperator || k == CXCursor_CompoundAssignOperator;
  if (r == CXChildVisit_Recurse && k == CXCursor_UnexposedExpr) {
    /* GNU a ?: b (BinaryConditionalOperator) is unexposed; an implicit cast has one child */
    child_pair cp = { .count = 0 };
    g_lc.visitChildren(cursor, collect_two_children, &cp);
    op = cp.count >= 2;
  }
  if (r == CXChildVisit_Recurse && (k == CXCursor_ForStmt || k == CXCursor_WhileStmt || k == CXCursor_DoStmt)) {
    ctx->fn.loop_depth++;
    g_lc.visitChildren(cursor, ast_visit, ctx);
    ctx->fn.loop_depth--;
    return CXChildVisit_Continue;
  }
  if (r != CXChildVisit_Recurse || !op) return r;
  CXSourceRange range = g_lc.getCursorExtent(cursor);
  if (ctx->opts->translation_unit &&
      (!cursor_expands_in_main_file(ctx, g_lc.getRangeStart(range)) ||
       !cursor_expands_in_main_file(ctx, g_lc.getRangeEnd(range)))) return r;
  unsigned s_off = 0, e_off = 0;
  g_lc.getExpansionLocation(g_lc.getRangeStart(range), NULL, NULL, NULL, &s_off);
  g_lc.getExpansionLocation(g_lc.getRangeEnd(range), NULL, NULL, NULL, &e_off);
  bool pushed = ctx->fn.n_enclosing < 256;
  if (pushed) {
    ctx->fn.enclosing_s[ctx->fn.n_enclosing] = s_off;
    ctx->fn.enclosing_e[ctx->fn.n_enclosing] = e_off;
    ctx->fn.n_enclosing++;
  }
  g_lc.visitChildren(cursor, ast_visit, ctx);
  if (pushed) ctx->fn.n_enclosing--;
  return CXChildVisit_Continue;
}

static unsigned skip_pp_ws_and_comments(const char *src, unsigned p, unsigned to) {
  while (p < to) {
    if (src[p] == ' ' || src[p] == '\t') { p++; continue; }
    if (src[p] == '/' && p + 1 < to && src[p + 1] == '*') {
      p += 2;
      while (p + 1 < to && !(src[p] == '*' && src[p + 1] == '/')) p++;
      if (p + 1 < to) p += 2;
      continue;
    }
    break;
  }
  return p;
}

/* Whether `#undef <name>` appears as a preprocessor directive in src[from..to). */
static bool has_undef_between(const char *src, unsigned from, unsigned to, const char *name) {
  size_t nlen = strlen(name);
  unsigned i = from;
  while (i < to) {
    bool at_sol = (i == 0 || src[i - 1] == '\n');
    if (at_sol) {
      unsigned p = skip_pp_ws_and_comments(src, i, to);
      if (p < to && src[p] == '#') {
        p = skip_pp_ws_and_comments(src, p + 1, to);
        if (p + 5 <= to && memcmp(src + p, "undef", 5) == 0 &&
            (p + 5 == to || !is_ident_char(src[p + 5]))) {
          p = skip_pp_ws_and_comments(src, p + 5, to);
          if (p + nlen <= to && memcmp(src + p, name, nlen) == 0 &&
              (p + nlen == to || !is_ident_char(src[p + nlen]))) {
            return true;
          }
        }
      }
    }
    while (i < to && src[i] != '\n') i++;
    if (i < to) i++;
  }
  return false;
}

/* Return the active function-like arity of `name` at byte offset `at_off` in the main file,
   or -1 if undefined (never defined, #undef'd after its last definition, or redefined differently). */
static int macro_active_arity_at(const scan_ctx *ctx, const char *name, unsigned at_off) {
  int best_arity = -1;
  unsigned best_off = 0;
  bool found = false;
  for (size_t di = 0; di < ctx->n_mdefs; di++) {
    const struct macro_def_s *md = &ctx->mdefs[di];
    if (md->def_off >= at_off) continue;
    if (strcmp(md->name, name) != 0) continue;
    if (!found || md->def_off > best_off) {
      found = true;
      best_off = md->def_off;
      best_arity = md->arity;
    }
  }
  if (!found || best_arity < 0) return -1;
  if (has_undef_between(ctx->src, best_off, at_off, name)) return -1;
  return best_arity;
}

static void scan_macro_swaps(scan_ctx *ctx, unsigned fn_s, unsigned fn_e, bool definition) {
  if (ctx->n_mdefs < 2 || ctx->n_mcalls == 0) return;
  if (ctx->opts->profile == TMT_PROFILE_TARGETED || ctx->opts->profile == TMT_PROFILE_LOGIC) return;
  for (size_t ci = 0; ci < ctx->n_mcalls; ci++) {
    /* Postorder gives each invocation to the innermost declaration. */
    struct macro_call_s *mc = &ctx->mcalls[ci];
    if (mc->claimed || mc->s < fn_s || mc->e > fn_e) continue;
    mc->claimed = true;
    if (!definition) continue;
    if (span_has_directive(ctx->src, mc->s, mc->e)) continue;
    if (macro_active_arity_at(ctx, mc->name, mc->s) != mc->arity) continue;
    unsigned s_off = mc->s, e_off = mc->e;
    if (e_off - s_off >= sizeof(((tmt_site *)0)->expr_text) || !span_records_whole(ctx, s_off, e_off)) {
      s_off = mc->name_s;
      e_off = mc->name_e;
    }
    if (e_off - s_off >= sizeof(((tmt_site *)0)->expr_text) || e_off <= s_off) continue;
    uint32_t occ = ++ctx->fn.occ_macro;
    if (!span_in_ranges(ctx, mc->line, mc->s, mc->e)) {
      ctx->out->skipped_out_of_range++;
      continue;
    }
    uint32_t added = 0;
    for (size_t di = 0; di < ctx->n_mdefs && added < 8; di++) {
      const struct macro_def_s *md = &ctx->mdefs[di];
      if (md->def_off >= mc->s) continue;
      if (strcmp(md->name, mc->name) == 0) continue;
      /* Check each candidate name once */
      bool dup = false;
      for (size_t pj = 0; pj < di; pj++) {
        if (ctx->mdefs[pj].def_off < mc->s && strcmp(ctx->mdefs[pj].name, md->name) == 0) {
          dup = true;
          break;
        }
      }
      if (dup) continue;
      if (macro_active_arity_at(ctx, md->name, mc->s) != mc->arity) continue;
      tmt_site site;
      memset(&site, 0, sizeof(site));
      site.rule = TMT_RULE_MACRO_SWAP;
      site.op = ++added;
      site.start_off = s_off;
      site.end_off = e_off;
      site.op_start_off = mc->name_s;
      site.op_end_off = mc->name_e;
      site.lhs_start_off = s_off;
      site.lhs_end_off = e_off;
      site.line = mc->line;
      site.col = mc->col;
      site.occurrence = occ;
      site.probe_eligible = 0;
      snprintf(site.file, sizeof(site.file), "%s", ctx->rel_path);
      snprintf(site.enclosing_fn, sizeof(site.enclosing_fn), "%s", ctx->fn.name);
      memcpy(site.expr_text, ctx->src + s_off, e_off - s_off);
      site.expr_text[e_off - s_off] = '\0';
      snprintf(site.alt_text, sizeof(site.alt_text), "%s", md->name);
      apply_inline_ignore(&ctx->ignores, s_off, &site);
      tmt_site_list_push(ctx->out, &site);
    }
  }
}

/* A function's name with the C++ classes and namespaces around it (Upload::fits), as far as it fits */
static void qualified_name(CXCursor cursor, char *out, size_t cap) {
  CXString spelling = g_lc.getCursorSpelling(cursor);
  const char *s = g_lc.getCString(spelling);
  snprintf(out, cap, "%s", s ? s : "");
  g_lc.disposeString(spelling);
  for (CXCursor p = g_lc.getCursorSemanticParent(cursor);; p = g_lc.getCursorSemanticParent(p)) {
    enum CXCursorKind k = g_lc.getCursorKind(p);
    if (k == CXCursor_LinkageSpec) continue; /* extern "C++" { } */
    if (k != CXCursor_Namespace && k != CXCursor_ClassDecl && k != CXCursor_StructDecl && k != CXCursor_UnionDecl &&
        k != CXCursor_ClassTemplate && k != CXCursor_ClassTemplatePartialSpecialization) break;
    spelling = g_lc.getCursorSpelling(p);
    s = g_lc.getCString(spelling);
    size_t len = strlen(out), add = s && s[0] ? strlen(s) + 2 : 0;
    bool fits = len + add < cap;
    if (fits && add) {
      memmove(out + add, out, len + 1);
      memcpy(out, s, add - 2);
      memcpy(out + add - 2, "::", 2);
    }
    g_lc.disposeString(spelling);
    if (!fits) break;
  }
}

static fn_occurrences *find_occurrences(scan_ctx *ctx) {
  for (size_t i = 0; i < ctx->n_fns; i++) {
    if (strcmp(ctx->fns[i].name, ctx->fn.name) == 0) return &ctx->fns[i];
  }
  return NULL;
}

static void resume_occurrences(scan_ctx *ctx) {
  const fn_occurrences *f = find_occurrences(ctx);
  if (!f) return;
  ctx->fn.occ_cmp = f->cmp;
  ctx->fn.occ_counter = f->counter;
  ctx->fn.occ_src = f->src;
  ctx->fn.occ_memcpy = f->memcpy_len;
  ctx->fn.occ_macro = f->macro;
  ctx->fn.occ_case = f->case_body;
  ctx->fn.occ_guard = f->guard;
}

static void save_occurrences(scan_ctx *ctx) {
  fn_occurrences *f = find_occurrences(ctx);
  if (!f) {
    if (ctx->n_fns == ctx->cap_fns) {
      size_t ncap = ctx->cap_fns ? ctx->cap_fns * 2 : 32;
      fn_occurrences *n = (fn_occurrences *)realloc(ctx->fns, ncap * sizeof(*n));
      if (!n) return;
      ctx->fns = n;
      ctx->cap_fns = ncap;
    }
    f = &ctx->fns[ctx->n_fns++];
    memcpy(f->name, ctx->fn.name, sizeof(f->name));
  }
  f->cmp = ctx->fn.occ_cmp;
  f->counter = ctx->fn.occ_counter;
  f->src = ctx->fn.occ_src;
  f->memcpy_len = ctx->fn.occ_memcpy;
  f->macro = ctx->fn.occ_macro;
  f->case_body = ctx->fn.occ_case;
  f->guard = ctx->fn.occ_guard;
}

static enum CXChildVisitResult find_sizeof(CXCursor c, CXCursor parent, CXClientData data) {
  (void)parent;
  if (g_lc.getCursorKind(c) != CXCursor_UnaryExpr) return CXChildVisit_Recurse;
  *(bool *)data = true;
  return CXChildVisit_Break;
}

/* A test of a sizeof or _Alignof the compiler decides: if (sizeof(long) < 4) f(); calls no f() at run
   time, and one hidden behind a probe would have to be linked */
static bool is_compile_time_size_test(CXCursor c) {
  bool has = false;
  g_lc.visitChildren(c, find_sizeof, &has);
  return has && const_truth(c) >= 0;
}

/* An OpenMP directive. libclang shows most regions as one statement without children: nothing in
   those is mutated, and the scan says so */
static bool scan_openmp_directive(scan_ctx *ctx, CXCursor cursor, enum CXCursorKind kind) {
  if (kind < CXCursor_OMPParallelDirective || kind > CXCursor_LastStmt) return false;
  CXString spelling = g_lc.getCursorKindSpelling(kind);
  const char *name = g_lc.getCString(spelling);
  bool omp = name && strncmp(name, "OMP", 3) == 0;
  g_lc.disposeString(spelling);
  if (!omp) return false;
  child_list cl = { 0 };
  g_lc.visitChildren(cursor, collect_children, &cl);
  for (int i = 0; i < cl.count; i++) {
    unsigned s = 0, e = 0, line = 0;
    bool span = cursor_span(ctx, cl.c[i], &s, &e);
    if (g_lc.getCursorKind(cl.c[i]) == CXCursor_UnexposedStmt) {
      g_lc.getExpansionLocation(g_lc.getRangeStart(g_lc.getCursorExtent(cl.c[i])), NULL, &line, NULL, NULL);
      if (span && !span_in_ranges(ctx, line, s, e)) continue;
      if (ctx->omp_regions++ == 0) ctx->omp_first_line = line;
      continue;
    }
    /* reduction(+ : c) holds a c + c that is nowhere in the source: both operands are the one name */
    child_pair cp = { .count = 0 };
    unsigned ls = 0, le = 0, rs = 0, re = 0;
    g_lc.visitChildren(cl.c[i], collect_two_children, &cp);
    if (cp.count == 2 && cursor_span(ctx, cp.c[0], &ls, &le) && cursor_span(ctx, cp.c[1], &rs, &re) && ls == rs) continue;
    ast_visit_one(cl.c[i], cursor, ctx);
  }
  free(cl.c);
  return true;
}

/* C++: where the condition of an if statement that the compiler decides ends (the offset of its ")"), 0 for any
   other. That is if constexpr, and one with a macro where "if" or "constexpr" stands, which may be one */
static unsigned constant_condition_end(const scan_ctx *ctx, CXCursor stmt) {
  if (!ctx->cxx) return 0;
  /* Most say "if (": told without the tokens of the whole statement, which a chain of else if would read over and over */
  unsigned s = 0, e = 0;
  if (cursor_span(ctx, stmt, &s, &e) && e - s > 2 && memcmp(ctx->src + s, "if", 2) == 0 &&
      ctx->src[skip_pp_ws_and_comments(ctx->src, s + 2, e)] == '(') return 0;
  CXToken *tokens = NULL;
  unsigned count = 0, end = 0;
  g_lc.tokenize(ctx->tu, g_lc.getCursorExtent(stmt), &tokens, &count);
  int depth = 0, seen = 0;
  bool plain = true;
  for (unsigned i = 0; i < count && !end; i++) {
    if (g_lc.getTokenKind(tokens[i]) == CXToken_Comment) continue;
    CXString token = g_lc.getTokenSpelling(ctx->tu, tokens[i]);
    const char *text = g_lc.getCString(token);
    const char punct = text && text[0] && !text[1] ? text[0] : '\0';
    if (depth == 0 && punct != '(') plain = plain && seen == 0 && text && strcmp(text, "if") == 0;
    seen++;
    g_lc.disposeString(token);
    if (punct == '(') {
      if (depth++ == 0 && plain && seen == 2) break; /* if ( */
    } else if (punct == ')' && depth > 0 && --depth == 0) {
      g_lc.getExpansionLocation(g_lc.getTokenLocation(ctx->tu, tokens[i]), NULL, NULL, NULL, &end);
    }
  }
  if (tokens) g_lc.disposeTokens(ctx->tu, tokens, count);
  return end;
}

/* A call of __builtin_constant_p, also from a macro: the answer depends on how its argument is written, and a probe
   in it makes that no constant */
static bool asks_for_constant(CXCursor c, enum CXCursorKind kind) {
  if (kind != CXCursor_CallExpr) return false;
  CXString spelling = g_lc.getCursorSpelling(c);
  const char *name = g_lc.getCString(spelling);
  const bool asks = name && strcmp(name, "__builtin_constant_p") == 0;
  g_lc.disposeString(spelling);
  return asks;
}

/* Such a statement: what its parentheses hold gets no probe (a template's N > 2 has no value here to tell by) */
static void visit_constant_if(scan_ctx *ctx, CXCursor cursor, unsigned end) {
  ctx->fn.no_probe_ctx++;
  if (ctx->fn.no_src_rules == 0) scan_source_rules(ctx, cursor, CXCursor_IfStmt);
  ctx->fn.no_probe_ctx--;
  child_list cl = { 0 };
  g_lc.visitChildren(cursor, collect_children, &cl);
  for (int i = 0; i < cl.count; i++) {
    unsigned s = 0, e = 0;
    const int gated = !cursor_span(ctx, cl.c[i], &s, &e) || s < end;
    ctx->fn.no_probe_ctx += gated;
    ast_visit_one(cl.c[i], cursor, ctx);
    ctx->fn.no_probe_ctx -= gated;
  }
  free(cl.c);
}

static enum CXChildVisitResult ast_visit_node(CXCursor cursor, CXCursor parent, CXClientData data) {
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
  if (!from_main && !ctx->opts->include_headers && !ctx->opts->translation_unit) {
    if (kind == CXCursor_BinaryOperator) ctx->out->skipped_header++;
    return CXChildVisit_Continue;
  }

  bool case_body = ctx->fn.case_body;
  ctx->fn.case_body = false;

  if (kind == CXCursor_FunctionDecl || kind == CXCursor_CXXMethod || kind == CXCursor_Constructor ||
      kind == CXCursor_Destructor || kind == CXCursor_ConversionFunction || kind == CXCursor_FunctionTemplate) {
    bool definition = g_lc.isCursorDefinition(cursor) != 0;
    unsigned fn_s = 0, fn_e = 0;
    bool local_span = from_main && ctx->n_mcalls && cursor_span(ctx, cursor, &fn_s, &fn_e);
    if (!definition) {
      if (local_span && ctx->fn.name[0]) scan_macro_swaps(ctx, fn_s, fn_e, false);
      return CXChildVisit_Continue;
    }
    function_state outer = ctx->fn;
    ctx->fn = (function_state){ .src_seen_base = ctx->n_src_seen };
    qualified_name(cursor, ctx->fn.name, sizeof(ctx->fn.name));
    unsigned decl_s = 0, decl_e = 0, name_off = 0;
    g_lc.getExpansionLocation(g_lc.getCursorLocation(cursor), NULL, NULL, NULL, &name_off);
    if (from_main && cursor_span(ctx, cursor, &decl_s, &decl_e) && decl_s < name_off && name_off < decl_e) {
      ctx->fn.is_constexpr = span_has_word(ctx, decl_s, name_off, "constexpr") ||
                             span_has_word(ctx, decl_s, name_off, "consteval");
    }
    resume_occurrences(ctx);
    if (!outer.name[0] && ctx->n_mx > 0) {
      ctx->n_mnodes = 0;
      g_lc.visitChildren(cursor, collect_macro_nodes, ctx);
      if (ctx->n_mnodes > 1) qsort(ctx->mnodes, ctx->n_mnodes, sizeof(macro_node), cmp_macro_node);
    }
    g_lc.visitChildren(cursor, ast_visit, ctx);
    if (local_span) scan_macro_swaps(ctx, fn_s, fn_e, true);
    save_occurrences(ctx);
    ctx->n_src_seen = ctx->fn.src_seen_base;
    ctx->fn = outer;
    return CXChildVisit_Continue;
  }

  /* Skip constant expression contexts (enum values, static_assert, sizeof/alignof) */
  if (kind == CXCursor_EnumConstantDecl || kind == CXCursor_StaticAssert ||
      kind == CXCursor_UnaryExpr) {
    ctx->fn.in_const_ctx++;
    g_lc.visitChildren(cursor, ast_visit, ctx);
    ctx->fn.in_const_ctx--;
    return CXChildVisit_Continue;
  }

  /* CaseStmt: the labels (case K: and GNU case K ... L:) are constant, the statement (the last
     child) is visited as any other */
  if (kind == CXCursor_CaseStmt) {
    child_list cl = { 0 };
    g_lc.visitChildren(cursor, collect_children, &cl);
    if (cl.count >= 2) {
      ctx->fn.case_body = true;
      ast_visit_one(cl.c[cl.count - 1], cursor, ctx);
      ctx->fn.case_body = false;
    }
    free(cl.c);
    return CXChildVisit_Continue;
  }

  /* A fragment can contain statements inside a function declared by its owner.
     Descend through that function, but use offsets only for ranges within the fragment. */
  if (ctx->opts->translation_unit &&
      (!from_main || !cursor_expands_in_main_file(ctx, g_lc.getRangeEnd(range)))) {
    if (kind == CXCursor_CompoundStmt && ctx->fn.name[0] && !ctx->fn.in_const_ctx && !ctx->fn.no_src_rules) {
      scan_statement_removals(ctx, cursor, g_lc.getCursorKind(parent) == CXCursor_StmtExpr);
    }
    return CXChildVisit_Recurse;
  }

  if (ctx->fn.name[0] != '\0' && scan_openmp_directive(ctx, cursor, kind)) return CXChildVisit_Continue;

  /* __builtin_choose_expr(c, a, b): c has to stay a constant */
  if (kind == CXCursor_UnexposedExpr && ctx->fn.name[0] != '\0') {
    static const char choose[] = "__builtin_choose_expr";
    unsigned s = 0, e = 0;
    if (cursor_span(ctx, cursor, &s, &e) && e - s >= sizeof(choose) && memcmp(ctx->src + s, choose, sizeof(choose) - 1) == 0) {
      child_list cl = { 0 };
      g_lc.visitChildren(cursor, collect_children, &cl);
      for (int i = 0; cl.count == 3 && i < cl.count; i++) {
        ctx->fn.no_probe_ctx += i == 0;
        ast_visit_one(cl.c[i], cursor, ctx);
        ctx->fn.no_probe_ctx -= i == 0;
      }
      bool taken = cl.count == 3;
      free(cl.c);
      if (taken) return CXChildVisit_Continue;
    }
  }

  /* Inside a function, what is no run-time expression of a statement gets none of the rules
     judged by rebuilding the source: array sizes and other parts of a declaration's type, the
     initializers of static and extern variables, initializer lists (designators), the types of
     casts and compound literals, type and member declarations (bit-field widths), _Generic's
     controlling expression. Keep comparison and logical sites for stable numbering, but
     never insert a runtime call where a constant expression may be required. */
  bool designated = false;
  if (kind == CXCursor_UnexposedExpr && g_lc.getCursorKind(parent) == CXCursor_InitListExpr) {
    unsigned s = 0, e = 0;
    designated = cursor_span(ctx, cursor, &s, &e) && (ctx->src[s] == '[' || ctx->src[s] == '.');
  }
  if (ctx->fn.name[0] != '\0' &&
      (designated || kind == CXCursor_VarDecl || kind == CXCursor_InitListExpr || kind == CXCursor_CompoundLiteralExpr ||
       kind == CXCursor_CStyleCastExpr || kind == CXCursor_GenericSelectionExpr || kind == CXCursor_StructDecl ||
       kind == CXCursor_UnionDecl || kind == CXCursor_EnumDecl || kind == CXCursor_TypedefDecl ||
       kind == CXCursor_FieldDecl || kind == CXCursor_ParmDecl || kind == CXCursor_AlignedAttr) &&
      ctx->fn.in_const_ctx == 0) {
    if (!designated && kind != CXCursor_VarDecl && kind != CXCursor_InitListExpr && kind != CXCursor_CompoundLiteralExpr &&
        kind != CXCursor_CStyleCastExpr && kind != CXCursor_GenericSelectionExpr) {
      ctx->fn.no_src_rules++;
      ctx->fn.no_probe_ctx++;
      g_lc.visitChildren(cursor, ast_visit, ctx);
      ctx->fn.no_probe_ctx--;
      ctx->fn.no_src_rules--;
      return CXChildVisit_Continue;
    }
    unsigned init_off = UINT_MAX;
    bool all = kind == CXCursor_InitListExpr || kind == CXCursor_CompoundLiteralExpr;
    bool is_constexpr = false;
    if (kind == CXCursor_VarDecl) {
      enum CX_StorageClass sc = g_lc.Cursor_getStorageClass(cursor);
      all = sc == CX_SC_Static || sc == CX_SC_Extern;
      unsigned ds = 0, de = 0, name = 0;
      CXFile nf = NULL;
      g_lc.getExpansionLocation(g_lc.getCursorLocation(cursor), &nf, NULL, NULL, &name);
      if (nf && cursor_span(ctx, cursor, &ds, &de)) {
        if (!all) init_off = decl_init_offset(ctx, name, de);
        is_constexpr = span_has_word(ctx, ds, name, "constexpr");
      }
    }
    child_list cl = { 0 };
    g_lc.visitChildren(cursor, collect_children, &cl);
    for (int i = 0; i < cl.count; i++) {
      bool gated = all;
      if (kind == CXCursor_VarDecl && !gated) {
        unsigned cs = 0, ce = 0;
        gated = init_off == UINT_MAX || !cursor_span(ctx, cl.c[i], &cs, &ce) || cs < init_off;
      }
      if (kind == CXCursor_CStyleCastExpr || designated) gated = i < cl.count - 1; /* the value is last */
      if (kind == CXCursor_GenericSelectionExpr) gated = i == 0;        /* the controlling expression */
      /* Automatic aggregate values can be probed. Only the designators need constants. */
      bool no_probe = gated && kind != CXCursor_InitListExpr &&
                      !(kind == CXCursor_CompoundLiteralExpr && g_lc.getCursorKind(cl.c[i]) == CXCursor_InitListExpr);
      if (is_constexpr) no_probe = true; /* a rewritten constant is one still, a run-time call is not */
      if (gated) ctx->fn.no_src_rules++;
      if (no_probe) ctx->fn.no_probe_ctx++;
      ast_visit_one(cl.c[i], cursor, ctx);
      if (no_probe) ctx->fn.no_probe_ctx--;
      if (gated) ctx->fn.no_src_rules--;
    }
    free(cl.c);
    return CXChildVisit_Continue;
  }

  /* File-scope VarDecl initializers are constant contexts */
  if (kind == CXCursor_VarDecl && ctx->fn.name[0] == '\0') {
    return CXChildVisit_Continue;
  }

  if (ctx->fn.in_const_ctx > 0) {
    if (kind == CXCursor_BinaryOperator) ctx->out->skipped_const_ctx++;
    return CXChildVisit_Continue;
  }

  const unsigned decided = kind == CXCursor_IfStmt && ctx->fn.name[0] != '\0' ? constant_condition_end(ctx, cursor) : 0;
  if (decided) {
    visit_constant_if(ctx, cursor, decided);
    return CXChildVisit_Continue;
  }

  if (ctx->fn.name[0] != '\0' && ctx->fn.no_src_rules == 0) scan_source_rules(ctx, cursor, kind);

  if (ctx->fn.name[0] != '\0' && (asks_for_constant(cursor, kind) || (ctx->cxx && kind == CXCursor_DeclRefExpr))) {
    ctx->fn.no_probe_ctx++;
    g_lc.visitChildren(cursor, ast_visit, ctx);
    ctx->fn.no_probe_ctx--;
    return CXChildVisit_Continue;
  }

  if (kind == CXCursor_BinaryOperator && ctx->fn.name[0] != '\0') {
    enum CXBinaryOperatorKind bk = g_lc.getCursorBinaryOperatorKind(cursor);
    uint32_t cmp_op = binop_to_cmp_op(bk);
    bool is_logic = (bk == CXBinaryOperator_LAnd || bk == CXBinaryOperator_LOr);
    bool is_arith = (bk == CXBinaryOperator_Add || bk == CXBinaryOperator_Sub ||
                     bk == CXBinaryOperator_Mul || bk == CXBinaryOperator_Div || bk == CXBinaryOperator_Rem);
    bool is_bit = (bk == CXBinaryOperator_And || bk == CXBinaryOperator_Or ||
                   bk == CXBinaryOperator_Xor || bk == CXBinaryOperator_Shl || bk == CXBinaryOperator_Shr);

    child_pair ops = { .count = 0 };
    if (is_arith || is_bit) g_lc.visitChildren(cursor, collect_two_children, &ops);
    /* the operator, and what C allows in its place: pointer and floating operands, 0 or 1 on the right */
    uint32_t src_op = ops.count == 2 ? src_op_code(bk) | operand_flags(ops.c[0], ops.c[1]) |
                                       (is_arith ? right_value_flags(ctx, ops.c[0], ops.c[1]) : 0u) : 0u;
    /* arithmetic and bitwise operators only in run-time expressions of statements; one that the profile
       leaves out is counted all the same, so that the ids do not depend on the profile */
    bool taken = !(is_arith || is_bit) || profile_takes(ctx, is_arith ? TMT_RULE_ARITH_OP : TMT_RULE_BITWISE_OP, src_op);
    bool want = cmp_op != 0 || is_logic || ((is_arith || is_bit) && ctx->fn.no_src_rules == 0);
    if ((!want || !taken) && (is_arith || is_bit)) {
      unsigned pline = 0, ps = 0, pe = 0;
      g_lc.getExpansionLocation(start_loc, NULL, &pline, NULL, &ps);
      g_lc.getExpansionLocation(g_lc.getRangeEnd(range), NULL, NULL, NULL, &pe);
      if (span_in_ranges(ctx, pline, ps, pe)) {
        if (want) ctx->out->skipped_profile++;
        else ctx->out->skipped_const_ctx++;
      }
    }
    if (want) {
      unsigned line = 0, col = 0, s_off = 0, e_off = 0;
      CXFile exp_file = NULL;
      g_lc.getExpansionLocation(start_loc, &exp_file, &line, &col, &s_off);
      g_lc.getExpansionLocation(g_lc.getRangeEnd(range), NULL, NULL, NULL, &e_off);

      if (exp_file && s_off < e_off && e_off <= ctx->src_len) {
        bool in_scope = span_in_ranges(ctx, line, s_off, e_off);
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
          if (in_scope && taken) record_skipped_macro(ctx, line);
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
              s_off <= ls && ls < le && le <= op_s && op_s < op_e && op_e <= rs && rs < re && re <= e_off &&
              !ends_in_macro_arg(lr) && !macro_cuts_expression(ctx, cursor, s_off, e_off);
            /* An operator around this one (through casts and parentheses too) that covers the same
               text: a macro holds part of the expression (#define EITHER b || c; a || EITHER is
               (a || b) || c), and the text written there is not this expression */
            bool shares_text = false;
            for (int k = 0; k < ctx->fn.n_enclosing && !shares_text; k++) {
              shares_text = ctx->fn.enclosing_s[k] == s_off && ctx->fn.enclosing_e[k] == e_off;
            }
            if (!bounds_ok || shares_text || span_has_directive(ctx->src, s_off, e_off)) {
              /* A preprocessor line inside the expression (a && b &&\n#if X ...): neither the probe
                 nor a rewrite keeps the directives of both branches in their places */
              if (in_scope && taken) record_skipped_macro(ctx, line);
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

            if ((is_arith || is_bit) && span_has_macro(ctx, s_off, e_off)) {
              /* rebuilt from the text: a macro in it (an argument, __COUNTER__) is not this expression */
              if (in_scope && taken) record_skipped_macro(ctx, line);
              return CXChildVisit_Recurse;
            }
            uint32_t occ = 0;
            if (case_body) occ = OCC_CASE_BASE + ++ctx->fn.occ_case;
            else {
              occ = (is_arith || is_bit) ? ++ctx->fn.occ_src : ++ctx->fn.occ_counter;
              if (cmp_op) occ = ++ctx->fn.occ_cmp;
            }
            if (!taken) return CXChildVisit_Recurse;
            if (!in_scope) {
              ctx->out->skipped_out_of_range++;
              return CXChildVisit_Recurse;
            }
            if ((cmp_op || is_logic) &&
                (is_compile_time_size_test(cursor) ||
                 (is_logic && (is_compile_time_size_test(cp.c[0]) || is_compile_time_size_test(cp.c[1]))))) {
              ctx->out->skipped_const_ctx++;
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
            snprintf(site.enclosing_fn, sizeof(site.enclosing_fn), "%s", ctx->fn.name);
            copy_expr_text(ctx, s_off, e_off, &site);

            /* what the compiler evaluates (#define FEATURE 0 ... if (FEATURE == 1) missing();) stays constant */
            set_switch(ctx, &site, cmp_op && wants_constant(ctx, cursor) ? TMT_SWITCH_CONST : TMT_SWITCH_OK);
            if (cmp_op != 0) {
              bool is_uns = false, wide = false;
              uint32_t dom = classify_common_domain(cp.c[0], cp.c[1], &is_uns, &wide);
              if ((dom == 0 && !wide) || (dom == TMT_DOM_PTR && cmp_op != TMT_OP_EQ && cmp_op != TMT_OP_NE)) {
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
                } else if (wide) site.probe_eligible = 0;
                /* Evaluate constant RHS if integer domain */
                if (dom >= TMT_DOM_I32 && dom <= TMT_DOM_U64) {
                  CXEvalResult ev = g_lc.Cursor_Evaluate(cp.c[1]);
                  if (ev && g_lc.EvalResult_getKind(ev) == CXEval_Int) {
                    site.rhs_is_const = 1;
                    if (site.probe_eligible) snprintf_bounds(ctx, cp.c[0], &site);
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
              if (may_overload(ctx, cp.c[0]) || may_overload(ctx, cp.c[1])) site.op |= TMT_SRC_OVERLOADS;
              set_switch(ctx, &site, logic_refusal(ctx, cursor, cp.c[0], cp.c[1]));
              apply_inline_ignore(&ctx->ignores, s_off, &site);
              tmt_site_list_push(ctx->out, &site);
            } else if (is_arith || is_bit) {
              site.rule = is_arith ? TMT_RULE_ARITH_OP : TMT_RULE_BITWISE_OP;
              site.op = src_op;
              /* bitwise operators, and one without a mutant (x + 0), take no probe */
              site.probe_eligible = 0;
              if (is_arith && tmt_site_arith_swap(src_op) != TMT_ARITH_NONE) {
                set_switch(ctx, &site, arith_refusal(ctx, cursor, cp.c[0], cp.c[1]));
              }
              apply_inline_ignore(&ctx->ignores, s_off, &site);
              tmt_site_list_push(ctx->out, &site);
            }
          }
        }
      }
    }
  } else if (ctx->fn.name[0] != '\0' &&
             (kind == CXCursor_BreakStmt || kind == CXCursor_ContinueStmt)) {
    unsigned line = 0, col = 0, s_off = 0, e_off = 0, exp_s = 0, exp_e = 0;
    g_lc.getSpellingLocation(start_loc, NULL, &line, &col, &s_off);
    g_lc.getSpellingLocation(g_lc.getRangeEnd(range), NULL, NULL, NULL, &e_off);
    g_lc.getExpansionLocation(start_loc, NULL, NULL, NULL, &exp_s);
    g_lc.getExpansionLocation(g_lc.getRangeEnd(range), NULL, NULL, NULL, &exp_e);
    if (s_off < e_off && e_off <= ctx->src_len &&
        verify_tokens_non_macro(ctx, range, NULL, 0, NULL, NULL)) {
      uint32_t occ = case_body ? OCC_CASE_BASE + ++ctx->fn.occ_case : ++ctx->fn.occ_counter;
      if (!span_in_ranges(ctx, line, s_off, e_off)) {
        ctx->out->skipped_out_of_range++;
      } else if (kind == CXCursor_BreakStmt && ctx->fn.loop_depth == 0) {
        /* the break of a switch in no loop: continue would not compile (counted above all the
           same, so that the occurrences after it stay what they were) */
      } else if (exp_s >= exp_e || span_has_macro(ctx, exp_s, exp_e)) {
        /* from a macro (#define STOP break): the text there is the invocation; counted above too */
      } else if (profile_takes(ctx, TMT_RULE_LOOP_CONTROL, 0u)) {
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
        snprintf(site.enclosing_fn, sizeof(site.enclosing_fn), "%s", ctx->fn.name);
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

static void visit_inclusion(CXFile file, CXSourceLocation *stack, unsigned depth, CXClientData data) {
  (void)stack;
  if (depth == 0) return;
  const tmt_scan_opts *opts = data;
  CXString name = g_lc.getFileName(file);
  const char *path = g_lc.getCString(name);
  if (path) opts->visit_include(path, opts->include_data);
  g_lc.disposeString(name);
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
  char *src = opts->visit_include ? NULL : tmt_read_file(abs_path, &src_len);
  if (!src && !opts->visit_include) return -1;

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
  /* Without a language, libclang treats .inc as a linker input and returns no
     diagnostics. An explicit -x later in the argument list still wins. */
  const char *translation_unit = opts->translation_unit ? opts->translation_unit : abs_path;
  const char *ext = strrchr(translation_unit, '.');
  if (ext && strcmp(ext, ".inc") == 0) {
    eff_args[eff_argc++] = "-x";
    eff_args[eff_argc++] = "c";
  }
  bool has_sysroot = false, has_resource_dir = false;
#ifdef __linux__
  const char *working_dir = ".";
  bool skip_builtin = false;
#endif
  for (int i = 0; i < cc_argc; i++) {
    if (strcmp(cc_args[i], "-isysroot") == 0) has_sysroot = true;
    if (strcmp(cc_args[i], "-resource-dir") == 0 || strncmp(cc_args[i], "-resource-dir=", 14) == 0) {
      has_resource_dir = true;
    }
#ifdef __linux__
    if (strcmp(cc_args[i], "-nostdinc") == 0 || strcmp(cc_args[i], "-nobuiltininc") == 0)
      skip_builtin = true;
    if (strcmp(cc_args[i], "-working-directory") == 0 && i + 1 < cc_argc)
      working_dir = cc_args[i + 1];
    if (strncmp(cc_args[i], "-working-directory=", 19) == 0)
      working_dir = cc_args[i] + 19;
#endif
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
  if (g_resource_dir[0] && !has_resource_dir) {
    eff_args[eff_argc++] = "-resource-dir";
    eff_args[eff_argc++] = g_resource_dir;
  }
#elif defined(__linux__)
  /* Preserve the target's entire search order, including its -idirafter entries. */
  struct stat builtin;
  if (!has_resource_dir && !skip_builtin && g_builtin_include[0] && stat(g_builtin_include, &builtin) == 0) {
    /* Clang demotes an -I directory repeated as a system path, even via a symlink. */
    for (int i = 0; i < cc_argc; i++) {
      if (strncmp(cc_args[i], "-I", 2) != 0) continue;
      const char *dir = cc_args[i] + 2;
      if (!*dir && i + 1 < cc_argc) dir = cc_args[++i];
      char joined[PATH_MAX];
      if (*dir != '/') {
        int n = snprintf(joined, sizeof(joined), "%s/%s", working_dir, dir);
        if (n < 0 || n >= (int)sizeof(joined)) continue;
        dir = joined;
      }
      struct stat explicit_dir;
      if (stat(dir, &explicit_dir) == 0 && explicit_dir.st_dev == builtin.st_dev &&
          explicit_dir.st_ino == builtin.st_ino) {
        skip_builtin = true;
        break;
      }
    }
    if (!skip_builtin) {
      eff_args[eff_argc++] = "-idirafter";
      eff_args[eff_argc++] = g_builtin_include;
    }
  }
#endif

  enum CXErrorCode ec = g_lc.parseTranslationUnit2(
    idx, translation_unit, eff_args, eff_argc, NULL, 0,
    opts->visit_include ? CXTranslationUnit_SkipFunctionBodies
                        : CXTranslationUnit_DetailedPreprocessingRecord, &tu);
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

  if (opts->visit_include) {
    g_lc.getInclusions(tu, visit_inclusion, (void *)opts);
    g_lc.disposeTranslationUnit(tu);
    g_lc.disposeIndex(idx);
    return 0;
  }

  scan_ctx ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.tu = tu;
  ctx.main_file = g_lc.getFile(tu, abs_path);
  if (!ctx.main_file && opts->translation_unit) {
    out->parse_errors++;
    out->fragment_absent = true;
    if (out->parse_diag_count < TMT_SCAN_DIAG_MAX) {
      snprintf(out->parse_diags[out->parse_diag_count++], TMT_SCAN_DIAG_LEN,
               "selected fragment is absent from the translation unit");
    }
    g_lc.disposeTranslationUnit(tu);
    g_lc.disposeIndex(idx);
    free(src);
    return 0;
  }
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
  g_lc.visitChildren(root, collect_macro_expansions, &ctx);
  g_lc.visitChildren(root, collect_file_names, &ctx);
  g_lc.visitChildren(root, ast_visit, &ctx);
  if (ctx.omp_regions > 0) {
    /* No error, so not counted in parse_errors: scan_diag.c knows it by its first word. It takes the
       last place when errors fill them all */
    uint32_t at = out->parse_diag_count < TMT_SCAN_DIAG_MAX ? out->parse_diag_count++ : TMT_SCAN_DIAG_MAX - 1;
    snprintf(out->parse_diags[at], TMT_SCAN_DIAG_LEN, "OpenMP: %u region(s) not scanned in 1 file(s) (first: %.300s:%u)",
             ctx.omp_regions, rel_path ? rel_path : "", ctx.omp_first_line);
  }
  tmt_ignore_map_free(&ctx.ignores);
  free(ctx.seen_s);
  free(ctx.seen_op);
  free(ctx.mx_s);
  free(ctx.mx_e);
  free(ctx.mx_c);
  free(ctx.mnodes);
  free(ctx.fns);
  free(ctx.mdefs);
  free(ctx.mcalls);
  free(ctx.src_seen);

  g_lc.disposeTranslationUnit(tu);
  g_lc.disposeIndex(idx);
  free(src);
  return 0;
}
