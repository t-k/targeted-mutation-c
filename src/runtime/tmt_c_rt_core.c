#include "tmt_c_rt.h"
#include "pal.h"

/*
 * PAL-verified sequential core kernels for the C probe runtime.
 * Caller (tmt_c_rt.c) holds exclusive ownership (mutex) over any tmt_rt_slot
 * passed to these functions.
 */

uint64_t tmt_rt_rank_i64(int64_t v)
  _ensures(return == ((uint64_t)v ^ 0x8000000000000000ULL))
{
  return ((uint64_t)v) ^ 0x8000000000000000ULL;
}

int64_t tmt_rt_unrank_i64(uint64_t r)
  _ensures(return == (int64_t)(r ^ 0x8000000000000000ULL))
{
  return (int64_t)(r ^ 0x8000000000000000ULL);
}

int tmt_rt_parse_hex_u64(_array const uint8_t *buf, uint32_t len, uint64_t *out)
  _requires(buf._length == len)
  _ensures(return == 0 || return == 1)
{
  if (len == 0u || len > 16u) {
    return 0;
  }
  uint64_t acc = 0ULL;
  for (uint32_t i = 0u; i < len; i++)
    _invariant(i <= len)
  {
    uint8_t c = buf[i];
    uint64_t digit = 0ULL;
    if (c >= (uint8_t)'0' && c <= (uint8_t)'9') {
      digit = (uint64_t)(c - (uint8_t)'0');
    } else if (c >= (uint8_t)'a' && c <= (uint8_t)'f') {
      digit = (uint64_t)(c - (uint8_t)'a') + 10ULL;
    } else if (c >= (uint8_t)'A' && c <= (uint8_t)'F') {
      digit = (uint64_t)(c - (uint8_t)'A') + 10ULL;
    } else {
      return 0;
    }
    acc = (acc << 4u) | digit;
  }
  *out = acc;
  return 1;
}

void tmt_rt_slot_record_u64(tmt_rt_slot *s, uint32_t dom, uint32_t op, uint64_t lhs_rank, uint64_t rhs_rank)
  _ensures(s->reached == 1u)
{
  s->reached = 1u;
  if (s->count < UINT64_MAX) {
    s->count = s->count + 1ULL;
  }
  s->dom = dom;
  s->op = op;
  if (s->rhs_init == 0u) {
    s->rhs_init = 1u;
    s->rhs_const = 1u;
    s->last_rhs = rhs_rank;
  } else if (s->last_rhs != rhs_rank) {
    s->rhs_const = 0u;
  }
  if (lhs_rank < rhs_rank) {
    s->order_mask = s->order_mask | TMT_MASK_BELOW;
    if (s->has_below == 0u || lhs_rank > s->max_below) {
      s->has_below = 1u;
      s->max_below = lhs_rank;
    }
  } else if (lhs_rank == rhs_rank) {
    s->order_mask = s->order_mask | TMT_MASK_EQ;
    s->has_eq = 1u;
  } else {
    s->order_mask = s->order_mask | TMT_MASK_ABOVE;
    if (s->has_above == 0u || lhs_rank < s->min_above) {
      s->has_above = 1u;
      s->min_above = lhs_rank;
    }
  }
}

/* Field rules of tmt_rt_slot_merge. Each returns the merged value of one field from the values
 * before the merge, so the merge itself is a straight line of stores. */

/* Sum of two hit counts, saturating at UINT64_MAX */
static uint64_t tmt_rt_merge_count(uint64_t dst, uint64_t src)
  _ensures(return == (UINT64_MAX - dst < src ? UINT64_MAX : dst + src))
{
  if (UINT64_MAX - dst < src) return UINT64_MAX;
  return dst + src;
}

/* A flag set on either side is set */
static uint8_t tmt_rt_merge_flag(uint8_t dst, uint8_t src)
  _ensures(return == (src != 0u ? 1u : dst))
{
  if (src != 0u) return 1u;
  return dst;
}

/* Largest value below the threshold, among the sides that saw one */
static uint64_t tmt_rt_merge_max_below(uint8_t dst_has, uint64_t dst, uint8_t src_has, uint64_t src)
  _ensures(return == ((src_has != 0u && (dst_has == 0u || src > dst)) ? src : dst))
{
  if (src_has == 0u) return dst;
  if (dst_has == 0u) return src;
  if (src > dst) return src;
  return dst;
}

/* Smallest value above the threshold, among the sides that saw one */
static uint64_t tmt_rt_merge_min_above(uint8_t dst_has, uint64_t dst, uint8_t src_has, uint64_t src)
  _ensures(return == ((src_has != 0u && (dst_has == 0u || src < dst)) ? src : dst))
{
  if (src_has == 0u) return dst;
  if (dst_has == 0u) return src;
  if (src < dst) return src;
  return dst;
}

/* The right-hand side stays constant only while both sides saw one and the same value */
static uint8_t tmt_rt_merge_rhs_const(uint8_t dst_init, uint8_t dst_const, uint64_t dst_rhs,
                                      uint8_t src_init, uint8_t src_const, uint64_t src_rhs)
  _ensures(return == (src_init == 0u ? dst_const
                      : dst_init == 0u ? src_const
                      : (src_const == 0u || dst_rhs != src_rhs) ? 0u : dst_const))
{
  if (src_init == 0u) return dst_const;
  if (dst_init == 0u) return src_const;
  if (src_const == 0u) return 0u;
  if (dst_rhs != src_rhs) return 0u;
  return dst_const;
}

static uint64_t tmt_rt_merge_last_rhs(uint8_t dst_init, uint64_t dst, uint8_t src_init, uint64_t src)
  _ensures(return == ((src_init != 0u && dst_init == 0u) ? src : dst))
{
  if (src_init == 0u) return dst;
  if (dst_init == 0u) return src;
  return dst;
}

/* An empty src leaves dst alone, an empty dst becomes src, otherwise every field follows its rule */
#define TMT_MERGED(field, rule) \
  _ensures(dst->field == ((src->reached == 0u && src->count == 0ULL) ? _old(dst->field) \
                          : (_old(dst->reached) == 0u && _old(dst->count) == 0ULL) ? src->field \
                          : (rule)))
#define TMT_MERGED_FLAG(field) TMT_MERGED(field, src->field != 0u ? 1u : _old(dst->field))

void tmt_rt_slot_merge(tmt_rt_slot *dst, const tmt_rt_slot *src)
  TMT_MERGED(count, UINT64_MAX - _old(dst->count) < src->count ? UINT64_MAX
                                                              : _old(dst->count) + src->count)
  TMT_MERGED(order_mask, _old(dst->order_mask) | src->order_mask)
  TMT_MERGED(dom, _old(dst->dom))
  TMT_MERGED(op, _old(dst->op))
  TMT_MERGED_FLAG(reached)
  TMT_MERGED_FLAG(diverged)
  TMT_MERGED_FLAG(overflow_hit)
  TMT_MERGED_FLAG(rhs_init)
  TMT_MERGED(rhs_const, src->rhs_init == 0u ? _old(dst->rhs_const)
                        : _old(dst->rhs_init) == 0u ? src->rhs_const
                        : (src->rhs_const == 0u || _old(dst->last_rhs) != src->last_rhs)
                            ? 0u : _old(dst->rhs_const))
  TMT_MERGED(last_rhs, (src->rhs_init != 0u && _old(dst->rhs_init) == 0u) ? src->last_rhs
                                                                         : _old(dst->last_rhs))
  TMT_MERGED_FLAG(has_below)
  TMT_MERGED(max_below, (src->has_below != 0u &&
                         (_old(dst->has_below) == 0u || src->max_below > _old(dst->max_below)))
                            ? src->max_below : _old(dst->max_below))
  TMT_MERGED_FLAG(has_eq)
  TMT_MERGED_FLAG(has_above)
  TMT_MERGED(min_above, (src->has_above != 0u &&
                         (_old(dst->has_above) == 0u || src->min_above < _old(dst->min_above)))
                            ? src->min_above : _old(dst->min_above))
{
  if (src->reached == 0u && src->count == 0ULL) {
    return;
  }
  if (dst->reached == 0u && dst->count == 0ULL) {
    *dst = *src;
    return;
  }
  dst->count = tmt_rt_merge_count(dst->count, src->count);
  dst->order_mask = dst->order_mask | src->order_mask;
  dst->reached = tmt_rt_merge_flag(dst->reached, src->reached);
  dst->diverged = tmt_rt_merge_flag(dst->diverged, src->diverged);
  dst->overflow_hit = tmt_rt_merge_flag(dst->overflow_hit, src->overflow_hit);
  /* Values before the flags that say whether they are set */
  dst->rhs_const = tmt_rt_merge_rhs_const(dst->rhs_init, dst->rhs_const, dst->last_rhs,
                                          src->rhs_init, src->rhs_const, src->last_rhs);
  dst->last_rhs = tmt_rt_merge_last_rhs(dst->rhs_init, dst->last_rhs, src->rhs_init, src->last_rhs);
  dst->rhs_init = tmt_rt_merge_flag(dst->rhs_init, src->rhs_init);
  dst->max_below = tmt_rt_merge_max_below(dst->has_below, dst->max_below, src->has_below, src->max_below);
  dst->has_below = tmt_rt_merge_flag(dst->has_below, src->has_below);
  dst->has_eq = tmt_rt_merge_flag(dst->has_eq, src->has_eq);
  dst->min_above = tmt_rt_merge_min_above(dst->has_above, dst->min_above, src->has_above, src->min_above);
  dst->has_above = tmt_rt_merge_flag(dst->has_above, src->has_above);
}

/* The exact result for every operator: 1 or 0 as the comparison holds or not, and 0 for a code
 * that names no operator. "0 or 1" alone would accept a kernel with the operators mixed up. */
#define TMT_ENSURES_CMP_RESULT \
  _ensures(return == 0 || return == 1) \
  _ensures(op != TMT_OP_LT || (return == 1) == (lhs < rhs)) \
  _ensures(op != TMT_OP_LE || (return == 1) == (lhs <= rhs)) \
  _ensures(op != TMT_OP_GT || (return == 1) == (lhs > rhs)) \
  _ensures(op != TMT_OP_GE || (return == 1) == (lhs >= rhs)) \
  _ensures(op != TMT_OP_EQ || (return == 1) == (lhs == rhs)) \
  _ensures(op != TMT_OP_NE || (return == 1) == (lhs != rhs)) \
  _ensures((op >= TMT_OP_LT && op <= TMT_OP_NE) || return == 0)

int tmt_rt_eval_cmp_i32_op(uint32_t op, int32_t lhs, int32_t rhs)
  TMT_ENSURES_CMP_RESULT
{
  if (op == TMT_OP_LT) return lhs < rhs ? 1 : 0;
  if (op == TMT_OP_LE) return lhs <= rhs ? 1 : 0;
  if (op == TMT_OP_GT) return lhs > rhs ? 1 : 0;
  if (op == TMT_OP_GE) return lhs >= rhs ? 1 : 0;
  if (op == TMT_OP_EQ) return lhs == rhs ? 1 : 0;
  if (op == TMT_OP_NE) return lhs != rhs ? 1 : 0;
  return 0;
}

int tmt_rt_eval_cmp_u32_op(uint32_t op, uint32_t lhs, uint32_t rhs)
  TMT_ENSURES_CMP_RESULT
{
  if (op == TMT_OP_LT) return lhs < rhs ? 1 : 0;
  if (op == TMT_OP_LE) return lhs <= rhs ? 1 : 0;
  if (op == TMT_OP_GT) return lhs > rhs ? 1 : 0;
  if (op == TMT_OP_GE) return lhs >= rhs ? 1 : 0;
  if (op == TMT_OP_EQ) return lhs == rhs ? 1 : 0;
  if (op == TMT_OP_NE) return lhs != rhs ? 1 : 0;
  return 0;
}

int tmt_rt_eval_cmp_i64_op(uint32_t op, int64_t lhs, int64_t rhs)
  TMT_ENSURES_CMP_RESULT
{
  if (op == TMT_OP_LT) return lhs < rhs ? 1 : 0;
  if (op == TMT_OP_LE) return lhs <= rhs ? 1 : 0;
  if (op == TMT_OP_GT) return lhs > rhs ? 1 : 0;
  if (op == TMT_OP_GE) return lhs >= rhs ? 1 : 0;
  if (op == TMT_OP_EQ) return lhs == rhs ? 1 : 0;
  if (op == TMT_OP_NE) return lhs != rhs ? 1 : 0;
  return 0;
}

int tmt_rt_eval_cmp_u64_op(uint32_t op, uint64_t lhs, uint64_t rhs)
  TMT_ENSURES_CMP_RESULT
{
  if (op == TMT_OP_LT) return lhs < rhs ? 1 : 0;
  if (op == TMT_OP_LE) return lhs <= rhs ? 1 : 0;
  if (op == TMT_OP_GT) return lhs > rhs ? 1 : 0;
  if (op == TMT_OP_GE) return lhs >= rhs ? 1 : 0;
  if (op == TMT_OP_EQ) return lhs == rhs ? 1 : 0;
  if (op == TMT_OP_NE) return lhs != rhs ? 1 : 0;
  return 0;
}
