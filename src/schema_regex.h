/* schema_regex.h — internal: POSIX ERE matching for `pattern` and
 * `patternProperties`, behind a compile-cost guard and a process cache.
 *
 * Not a public header: it lives in src/ and is linked into the core. */
#ifndef CMCP_SCHEMA_REGEX_H
#define CMCP_SCHEMA_REGEX_H

/* Upper bound on the estimated size of a compiled pattern, in parse-tree
 * nodes. glibc's regcomp expands `x+` to `xx*` and `x{n,m}` to m copies of
 * x, so stacked or nested repetition grows multiplicatively: thirty stacked
 * `+` is about 2^30 nodes, and `((a{255}){255}){255}` about 16 million.
 * Patterns over the bound are treated like invalid ones (the keyword is
 * dropped) instead of being compiled. */
#define CMCP_SCHEMA_REGEX_MAX_COST 10000u

/* Estimated compiled size of ERE `pat`, saturating at
 * CMCP_SCHEMA_REGEX_MAX_COST + 1. Syntax errors are left to regcomp. */
unsigned cmcp_schema_regex_cost(const char *pat);

/* Match `text` against POSIX ERE `pat`.
 * Returns 1 on match, 0 on no match, -1 if `pat` does not compile or is
 * over the cost bound. A NUL in `text` truncates the comparison. */
int cmcp_schema_regex_match(const char *pat, const char *text);

#endif
