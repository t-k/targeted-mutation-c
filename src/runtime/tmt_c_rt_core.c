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

void tmt_rt_slot_merge(tmt_rt_slot *dst, const tmt_rt_slot *src)
{
  if (src->reached == 0u && src->count == 0ULL) {
    return;
  }
  if (dst->reached == 0u && dst->count == 0ULL) {
    *dst = *src;
    return;
  }
  if (UINT64_MAX - dst->count < src->count) {
    dst->count = UINT64_MAX;
  } else {
    dst->count = dst->count + src->count;
  }
  dst->order_mask = dst->order_mask | src->order_mask;
  if (src->reached != 0u) dst->reached = 1u;
  if (src->diverged != 0u) dst->diverged = 1u;
  if (src->overflow_hit != 0u) dst->overflow_hit = 1u;
  if (src->rhs_init != 0u) {
    if (dst->rhs_init == 0u) {
      dst->rhs_init = 1u;
      dst->rhs_const = src->rhs_const;
      dst->last_rhs = src->last_rhs;
    } else if (src->rhs_const == 0u || dst->last_rhs != src->last_rhs) {
      dst->rhs_const = 0u;
    }
  }
  if (src->has_below != 0u) {
    if (dst->has_below == 0u || src->max_below > dst->max_below) {
      dst->has_below = 1u;
      dst->max_below = src->max_below;
    }
  }
  if (src->has_eq != 0u) {
    dst->has_eq = 1u;
  }
  if (src->has_above != 0u) {
    if (dst->has_above == 0u || src->min_above < dst->min_above) {
      dst->has_above = 1u;
      dst->min_above = src->min_above;
    }
  }
}

int tmt_rt_eval_cmp_i32_op(uint32_t op, int32_t lhs, int32_t rhs)
  _ensures(return == 0 || return == 1)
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
  _ensures(return == 0 || return == 1)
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
  _ensures(return == 0 || return == 1)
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
  _ensures(return == 0 || return == 1)
{
  if (op == TMT_OP_LT) return lhs < rhs ? 1 : 0;
  if (op == TMT_OP_LE) return lhs <= rhs ? 1 : 0;
  if (op == TMT_OP_GT) return lhs > rhs ? 1 : 0;
  if (op == TMT_OP_GE) return lhs >= rhs ? 1 : 0;
  if (op == TMT_OP_EQ) return lhs == rhs ? 1 : 0;
  if (op == TMT_OP_NE) return lhs != rhs ? 1 : 0;
  return 0;
}
