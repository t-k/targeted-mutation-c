#ifndef TMT_VERDICT_H
#define TMT_VERDICT_H

/* Verdict codes (mirror TmtCTypes.fst) */
#define TMT_V_KILLED             1u
#define TMT_V_INPUT_GAP          2u
#define TMT_V_ASSERTION_GAP      3u
#define TMT_V_SOURCE_SURVIVOR    4u
#define TMT_V_UNTESTED_CHANGE    5u
#define TMT_V_WEAKENED_TEST      6u
#define TMT_V_UNREACHED          7u
#define TMT_V_NON_VIABLE         8u
#define TMT_V_TIMEOUT            9u
#define TMT_V_UNSTABLE           10u
#define TMT_V_BUILD_ERROR        11u
#define TMT_V_ERROR              12u
#define TMT_V_AUDIT_DISAGREEMENT 13u
#define TMT_V_IGNORED            14u
#define TMT_V_PROBED_SURVIVOR    15u
#define TMT_V_UNEVALUATED        16u

#endif
