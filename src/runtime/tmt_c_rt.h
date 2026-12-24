/* A guard no project header would choose: one named tmt_c_rt.h with its own TMT_C_RT_H guard is
   not skipped in an instrumented translation unit */
#ifndef TMT_C_RT_RUNTIME_HEADER_INCLUDED_
#define TMT_C_RT_RUNTIME_HEADER_INCLUDED_

/* An instrumented translation unit includes this header before the first line of the user's
 * source. A system header included here would fix the libc feature-test macros (_POSIX_C_SOURCE,
 * _GNU_SOURCE, ...) before the source defines them, hiding declarations the source relies on.
 * That part therefore includes nothing and names its integer types through the compiler's
 * predefined macros, which match <stdint.h> on GCC and clang. */
#if defined(TMT_RT_INSTRUMENTED_TU) && defined(__INT32_TYPE__) && defined(__UINT32_TYPE__) && \
    defined(__INT64_TYPE__) && defined(__UINT64_TYPE__)
/* The user's own warning flags (-Werror -Wfloat-equal -Wcast-qual -Wpedantic ...) are not about this
 * header. In an instrumented translation unit only: tmtc's own build keeps its warnings. */
#if defined(__GNUC__)
#pragma GCC system_header
#endif
typedef __INT32_TYPE__ tmt_rt_i32;
typedef __UINT32_TYPE__ tmt_rt_u32;
typedef __INT64_TYPE__ tmt_rt_i64;
typedef __UINT64_TYPE__ tmt_rt_u64;
#else
#include <stdbool.h>
#include <stdint.h>
typedef int32_t tmt_rt_i32;
typedef uint32_t tmt_rt_u32;
typedef int64_t tmt_rt_i64;
typedef uint64_t tmt_rt_u64;
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define TMT_RT_ABI_VERSION 1u
#define TMT_RT_MAX_SITES   98304u
/* Switched operators take slots below this only; the 65536 above it are left to comparisons, && and || */
#define TMT_RT_SWITCH_SITES 32768u

/* Fast inline gate sentinel values for tmt_rt_fast_active_site */
#define TMT_RT_FAST_SLOWPATH 0xFFFFFFFFu
#define TMT_RT_FAST_OFF      0xFFFFFFFEu

/* Comparison operators (must match TmtCTypes.fst) */
#define TMT_OP_LT 1u
#define TMT_OP_LE 2u
#define TMT_OP_GT 3u
#define TMT_OP_GE 4u
#define TMT_OP_EQ 5u
#define TMT_OP_NE 6u

/* Domains (must match TmtCTypes.fst) */
#define TMT_DOM_I32 1u
#define TMT_DOM_U32 2u
#define TMT_DOM_I64 3u
#define TMT_DOM_U64 4u
#define TMT_DOM_F64 5u
#define TMT_DOM_PTR 6u
#define TMT_DOM_F32 7u

/* Rule kinds (1..TMT_RULE_LAST) */
#define TMT_RULE_CMP_BOUNDARY    1u
#define TMT_RULE_CMP_NEGATION    2u
#define TMT_RULE_INT_THRESHOLD   3u
#define TMT_RULE_CMP_MARGIN      4u
#define TMT_RULE_LOGICAL_OP      5u
#define TMT_RULE_LOGICAL_OPERAND 6u
#define TMT_RULE_COND_CONST      7u
#define TMT_RULE_COND_NEGATE     8u
#define TMT_RULE_ARITH_OP        9u
#define TMT_RULE_BITWISE_OP      10u
#define TMT_RULE_UNARY_OP        11u
#define TMT_RULE_RETURN_VALUE    12u
#define TMT_RULE_LOOP_CONTROL    13u
#define TMT_RULE_STMT_REMOVE     14u
#define TMT_RULE_COMPOUND_ASSIGN 15u
#define TMT_RULE_INC_DEC         16u
#define TMT_RULE_PR_REVERT       17u
#define TMT_RULE_MEMCPY_LENGTH   18u
#define TMT_RULE_MACRO_SWAP      19u
#define TMT_RULE_GUARD_OUTCOME   20u
#define TMT_RULE_LAST            20u

/* Modes of the probe of a condition or of !x (tmt_rt_truth) */
#define TMT_TRUTH_FLIP     1u
#define TMT_TRUTH_DROP_NOT 3u
#define TMT_TRUTH_SKIP     4u

/* Runtime probe entry points called from instrumented C code */
void tmt_rt_register_build(tmt_rt_u64 build_id, tmt_rt_u32 site_count);
int tmt_rt_cmp_i32(tmt_rt_u32 site_id, tmt_rt_i32 lhs, tmt_rt_i32 rhs, tmt_rt_u32 op);
int tmt_rt_cmp_u32(tmt_rt_u32 site_id, tmt_rt_u32 lhs, tmt_rt_u32 rhs, tmt_rt_u32 op);
int tmt_rt_cmp_i64(tmt_rt_u32 site_id, tmt_rt_i64 lhs, tmt_rt_i64 rhs, tmt_rt_u32 op);
int tmt_rt_cmp_u64(tmt_rt_u32 site_id, tmt_rt_u64 lhs, tmt_rt_u64 rhs, tmt_rt_u32 op);
int tmt_rt_cmp_f64(tmt_rt_u32 site_id, double lhs, double rhs, tmt_rt_u32 op);
int tmt_rt_cmp_ptr(tmt_rt_u32 site_id, const void *lhs, const void *rhs, tmt_rt_u32 op);
tmt_rt_u32 tmt_rt_logic_mode(tmt_rt_u32 site_id);
void tmt_rt_mark_reached(tmt_rt_u32 site_id);
int tmt_rt_truth(tmt_rt_u32 site_id, int v);
void tmt_rt_mark_diverged(tmt_rt_u32 site_id);
#ifndef C2PULSE
int tmt_rt_arith_differs_i64(tmt_rt_u32 kind, tmt_rt_i64 l, tmt_rt_i64 r);
int tmt_rt_arith_differs_u64(tmt_rt_u32 kind, tmt_rt_u64 mask, tmt_rt_u64 l, tmt_rt_u64 r);
#endif

/* The operands of a switched arithmetic operator, each evaluated once. C++ has no __auto_type */
#ifdef __cplusplus
#define TMT_RT_AUTO auto
#else
#define TMT_RT_AUTO __auto_type
#endif
/* Whether exchanging the operator changes the result in T, the type the operands meet in */
#define TMT_RT_INT_DIFFERS(kind, T, l, r) \
  ((T)-1 < (T)0 ? tmt_rt_arith_differs_i64((kind), (tmt_rt_i64)(T)(l), (tmt_rt_i64)(T)(r)) \
                : tmt_rt_arith_differs_u64((kind), sizeof(T) == 8u ? ~(tmt_rt_u64)0 : (tmt_rt_u64)0xffffffffu, \
                                           (tmt_rt_u64)(T)(l), (tmt_rt_u64)(T)(r)))

#ifndef C2PULSE
/*
 * Phase 2 fast inline gate:
 * In replay mode, non-selected sites execute the original comparison inline
 * with zero function call overhead (allowing the compiler to constant-fold op
 * and restore loop optimizations). Selected sites, baseline mode, invalid specs,
 * and out-of-range site IDs fall through to the full runtime entry points.
 */
extern tmt_rt_u32 tmt_rt_fast_active_site;

static __inline__ tmt_rt_u32 tmt_rt_load_fast_site(void) {
  return __atomic_load_n(&tmt_rt_fast_active_site, __ATOMIC_ACQUIRE);
}

static __inline__ int tmt_rt_gate_i32(tmt_rt_u32 site_id, tmt_rt_i32 lhs, tmt_rt_i32 rhs, tmt_rt_u32 op) {
  tmt_rt_u32 act = tmt_rt_load_fast_site();
  if (__builtin_expect(act != TMT_RT_FAST_SLOWPATH && act != site_id && site_id < TMT_RT_MAX_SITES, 1)) {
    switch (op) {
      case TMT_OP_LT: return lhs < rhs ? 1 : 0;
      case TMT_OP_LE: return lhs <= rhs ? 1 : 0;
      case TMT_OP_GT: return lhs > rhs ? 1 : 0;
      case TMT_OP_GE: return lhs >= rhs ? 1 : 0;
      case TMT_OP_EQ: return lhs == rhs ? 1 : 0;
      case TMT_OP_NE: return lhs != rhs ? 1 : 0;
      default: return 0;
    }
  }
  return tmt_rt_cmp_i32(site_id, lhs, rhs, op);
}

static __inline__ int tmt_rt_gate_u32(tmt_rt_u32 site_id, tmt_rt_u32 lhs, tmt_rt_u32 rhs, tmt_rt_u32 op) {
  tmt_rt_u32 act = tmt_rt_load_fast_site();
  if (__builtin_expect(act != TMT_RT_FAST_SLOWPATH && act != site_id && site_id < TMT_RT_MAX_SITES, 1)) {
    switch (op) {
      case TMT_OP_LT: return lhs < rhs ? 1 : 0;
      case TMT_OP_LE: return lhs <= rhs ? 1 : 0;
      case TMT_OP_GT: return lhs > rhs ? 1 : 0;
      case TMT_OP_GE: return lhs >= rhs ? 1 : 0;
      case TMT_OP_EQ: return lhs == rhs ? 1 : 0;
      case TMT_OP_NE: return lhs != rhs ? 1 : 0;
      default: return 0;
    }
  }
  return tmt_rt_cmp_u32(site_id, lhs, rhs, op);
}

static __inline__ int tmt_rt_gate_i64(tmt_rt_u32 site_id, tmt_rt_i64 lhs, tmt_rt_i64 rhs, tmt_rt_u32 op) {
  tmt_rt_u32 act = tmt_rt_load_fast_site();
  if (__builtin_expect(act != TMT_RT_FAST_SLOWPATH && act != site_id && site_id < TMT_RT_MAX_SITES, 1)) {
    switch (op) {
      case TMT_OP_LT: return lhs < rhs ? 1 : 0;
      case TMT_OP_LE: return lhs <= rhs ? 1 : 0;
      case TMT_OP_GT: return lhs > rhs ? 1 : 0;
      case TMT_OP_GE: return lhs >= rhs ? 1 : 0;
      case TMT_OP_EQ: return lhs == rhs ? 1 : 0;
      case TMT_OP_NE: return lhs != rhs ? 1 : 0;
      default: return 0;
    }
  }
  return tmt_rt_cmp_i64(site_id, lhs, rhs, op);
}

static __inline__ int tmt_rt_gate_u64(tmt_rt_u32 site_id, tmt_rt_u64 lhs, tmt_rt_u64 rhs, tmt_rt_u32 op) {
  tmt_rt_u32 act = tmt_rt_load_fast_site();
  if (__builtin_expect(act != TMT_RT_FAST_SLOWPATH && act != site_id && site_id < TMT_RT_MAX_SITES, 1)) {
    switch (op) {
      case TMT_OP_LT: return lhs < rhs ? 1 : 0;
      case TMT_OP_LE: return lhs <= rhs ? 1 : 0;
      case TMT_OP_GT: return lhs > rhs ? 1 : 0;
      case TMT_OP_GE: return lhs >= rhs ? 1 : 0;
      case TMT_OP_EQ: return lhs == rhs ? 1 : 0;
      case TMT_OP_NE: return lhs != rhs ? 1 : 0;
      default: return 0;
    }
  }
  return tmt_rt_cmp_u64(site_id, lhs, rhs, op);
}

static __inline__ int tmt_rt_gate_f64(tmt_rt_u32 site_id, double lhs, double rhs, tmt_rt_u32 op) {
  tmt_rt_u32 act = tmt_rt_load_fast_site();
  if (__builtin_expect(act != TMT_RT_FAST_SLOWPATH && act != site_id && site_id < TMT_RT_MAX_SITES, 1)) {
    switch (op) {
      case TMT_OP_LT: return lhs < rhs ? 1 : 0;
      case TMT_OP_LE: return lhs <= rhs ? 1 : 0;
      case TMT_OP_GT: return lhs > rhs ? 1 : 0;
      case TMT_OP_GE: return lhs >= rhs ? 1 : 0;
      case TMT_OP_EQ: return lhs == rhs ? 1 : 0;
      case TMT_OP_NE: return lhs != rhs ? 1 : 0;
      default: return 0;
    }
  }
  return tmt_rt_cmp_f64(site_id, lhs, rhs, op);
}

static __inline__ int tmt_rt_gate_ptr(tmt_rt_u32 site_id, const volatile void *lhs, const volatile void *rhs, tmt_rt_u32 op) {
  tmt_rt_u32 act = tmt_rt_load_fast_site();
  if (__builtin_expect(act != TMT_RT_FAST_SLOWPATH && act != site_id && site_id < TMT_RT_MAX_SITES, 1)) {
    return (op == TMT_OP_EQ) ? (lhs == rhs ? 1 : 0) : (op == TMT_OP_NE ? (lhs != rhs ? 1 : 0) : 0);
  }
  return tmt_rt_cmp_ptr(site_id, (const void *)lhs, (const void *)rhs, op);
}

static __inline__ tmt_rt_u32 tmt_rt_gate_logic_mode(tmt_rt_u32 site_id) {
  tmt_rt_u32 act = tmt_rt_load_fast_site();
  if (__builtin_expect(act != TMT_RT_FAST_SLOWPATH && act != site_id && site_id < TMT_RT_MAX_SITES, 1)) {
    return 0u;
  }
  return tmt_rt_logic_mode(site_id);
}

/* v is evaluated before the site counts as reached */
static __inline__ int tmt_rt_gate_truth(tmt_rt_u32 site_id, int v) {
  tmt_rt_u32 act = tmt_rt_load_fast_site();
  if (__builtin_expect(act != TMT_RT_FAST_SLOWPATH && act != site_id && site_id < TMT_RT_MAX_SITES, 1)) {
    return v;
  }
  return tmt_rt_truth(site_id, v);
}
#endif

#ifdef __cplusplus
}
#endif

#endif

/* An explicit include after the probe preamble still needs the full API. */
#if !defined(TMT_RT_INSTRUMENTED_TU) && !defined(TMT_C_RT_FULL_API_INCLUDED_)
#define TMT_C_RT_FULL_API_INCLUDED_
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Order-class bitmask */
#define TMT_MASK_BELOW     1u
#define TMT_MASK_EQ        2u
#define TMT_MASK_ABOVE     4u
#define TMT_MASK_UNORDERED 8u

typedef struct tmt_rt_slot_s {
  uint64_t count;
  uint64_t max_below;
  uint64_t min_above;
  uint64_t last_rhs;
  uint32_t order_mask;
  uint32_t dom;
  uint32_t op;
  uint8_t has_below;
  uint8_t has_eq;
  uint8_t has_above;
  uint8_t rhs_init;
  uint8_t rhs_const;
  uint8_t overflow_hit;
  uint8_t reached;
  uint8_t diverged;
} tmt_rt_slot;

typedef struct tmt_rt_mutant_spec_s {
  uint64_t build_id;
  uint64_t param_u64;
  uint32_t site_id;
  uint32_t rule;
  uint32_t op_or_mode;
  uint8_t active;
  uint8_t is_signed;
  uint8_t invalid;
} tmt_rt_mutant_spec;

/* PAL-verified pure/sequential core kernels (tmt_c_rt_core.c) */
#ifndef C2PULSE
uint64_t tmt_rt_rank_i64(int64_t v);
int64_t tmt_rt_unrank_i64(uint64_t r);
int tmt_rt_parse_hex_u64(const uint8_t *buf, uint32_t len, uint64_t *out);
void tmt_rt_slot_record_u64(tmt_rt_slot *s, uint32_t dom, uint32_t op, uint64_t lhs_rank, uint64_t rhs_rank);
void tmt_rt_slot_merge(tmt_rt_slot *dst, const tmt_rt_slot *src);
int tmt_rt_eval_cmp_i32_op(uint32_t op, int32_t lhs, int32_t rhs);
int tmt_rt_eval_cmp_u32_op(uint32_t op, uint32_t lhs, uint32_t rhs);
int tmt_rt_eval_cmp_i64_op(uint32_t op, int64_t lhs, int64_t rhs);
int tmt_rt_eval_cmp_u64_op(uint32_t op, uint64_t lhs, uint64_t rhs);
int tmt_rt_truth_next(uint32_t mode, int v);
#endif

/* Mutant spec parser (also exposed for unit tests) */
int tmt_rt_parse_mutant_spec(const char *env, tmt_rt_mutant_spec *out);

#ifdef __cplusplus
}
#endif
#endif
