/* schema_regex.c — POSIX ERE matching for `pattern` / `patternProperties`.
 *
 * Two parts: a compile-cost guard, and the process-wide compiled-regex
 * cache that used to live in schema.c.
 *
 * Why the guard: patterns come from tool schemas, which an MCP client
 * receives from servers it does not control, and glibc's regcomp expands
 * repetition by copying the repeated subtree (`x+` → `xx*`, `x{n,m}` → m
 * copies). Stacked or nested repetition therefore costs memory
 * multiplicatively at compile time, before regexec ever runs: the nightly
 * fuzzer found a 38-byte pattern that made regcomp allocate 2.7 GB
 * (issue #2). The guard estimates the expanded size with a single
 * recursive pass and refuses patterns over CMCP_SCHEMA_REGEX_MAX_COST.
 * The estimate is deliberately coarse and errs high; it never has to be
 * exact, only to bound what regcomp will build. */

#include "schema_regex.h"

#include <ctype.h>
#include <pthread.h>
#include <regex.h>
#include <stdlib.h>
#include <string.h>

/* ====================================================================== */
/* Compile-cost estimate                                                   */
/* ====================================================================== */

#define COST_CAP (CMCP_SCHEMA_REGEX_MAX_COST + 1u)

/* Group nesting beyond this is priced at the cap: it bounds the recursion
 * below, and no real schema nests groups this deep. */
#define COST_MAX_GROUP_DEPTH 64

static unsigned sat_add(unsigned a, unsigned b) {
    if (a >= COST_CAP || b >= COST_CAP)
        return COST_CAP;
    return a + b >= COST_CAP ? COST_CAP : a + b;
}

static unsigned sat_mul(unsigned a, unsigned b) {
    if (a == 0 || b == 0)
        return 0;
    return a > COST_CAP / b ? COST_CAP : a * b;
}

/* Skip a bracket expression starting at `[`. A `]` right after `[` or
 * `[^` is a literal, and `[:class:]`, `[=x=]`, `[.x.]` may contain `]`. */
static const char *skip_bracket(const char *p) {
    p++;
    if (*p == '^')
        p++;
    if (*p == ']')
        p++;
    while (*p && *p != ']') {
        if (*p == '[' && (p[1] == ':' || p[1] == '=' || p[1] == '.')) {
            char delim = p[1];
            const char *e = p + 2;
            while (*e && !(e[0] == delim && e[1] == ']'))
                e++;
            if (*e) {
                p = e + 2;
                continue;
            }
        }
        p++;
    }
    return *p == ']' ? p + 1 : p;
}

static unsigned parse_count(const char **pp) {
    unsigned n = 0;
    while (isdigit((unsigned char)**pp)) {
        n = sat_add(sat_mul(n, 10), (unsigned)(**pp - '0'));
        (*pp)++;
    }
    return n;
}

/* At `{`: if it opens a valid bound ({m}, {m,}, {m,n}), advance past `}`
 * and return the copy factor; otherwise return 0 and leave *pp alone
 * (the `{` is then an ordinary character or a regcomp syntax error). */
static unsigned bound_factor(const char **pp) {
    const char *p = *pp + 1;
    if (!isdigit((unsigned char)*p))
        return 0;
    unsigned lo = parse_count(&p);
    unsigned hi = lo;
    if (*p == ',') {
        p++;
        if (isdigit((unsigned char)*p))
            hi = parse_count(&p);
    }
    if (*p != '}')
        return 0;
    *pp = p + 1;
    return sat_add(lo > hi ? lo : hi, 1);
}

/* Apply every repetition operator that follows an atom. */
static unsigned apply_quantifiers(const char **pp, unsigned atom) {
    for (;;) {
        const char *p = *pp;
        if (*p == '*' || *p == '?') {
            atom = sat_add(atom, 1);
            *pp = p + 1;
        } else if (*p == '+') {
            atom = sat_mul(atom, 2);
            *pp = p + 1;
        } else if (*p == '{') {
            unsigned f = bound_factor(pp);
            if (f == 0)
                return atom;
            atom = sat_mul(atom, f);
        } else {
            return atom;
        }
    }
}

static unsigned cost_alternation(const char **pp, int depth);

static unsigned cost_atom(const char **pp, int depth) {
    const char *p = *pp;
    unsigned atom = 1;
    if (*p == '(') {
        p++;
        atom = depth >= COST_MAX_GROUP_DEPTH
                   ? COST_CAP
                   : sat_add(cost_alternation(&p, depth + 1), 1);
        if (*p == ')')
            p++;
    } else if (*p == '[') {
        p = skip_bracket(p);
    } else if (*p == '\\' && p[1]) {
        p += 2;
    } else {
        p++;
    }
    *pp = p;
    return atom;
}

static unsigned cost_sequence(const char **pp, int depth) {
    unsigned total = 0;
    while (**pp && **pp != '|' && !(**pp == ')' && depth > 0) &&
           total < COST_CAP) {
        unsigned atom = cost_atom(pp, depth);
        total = sat_add(total, apply_quantifiers(pp, atom));
    }
    return total;
}

static unsigned cost_alternation(const char **pp, int depth) {
    unsigned total = cost_sequence(pp, depth);
    while (**pp == '|' && total < COST_CAP) {
        (*pp)++;
        total = sat_add(sat_add(total, 1), cost_sequence(pp, depth));
    }
    return total;
}

unsigned cmcp_schema_regex_cost(const char *pat) {
    if (!pat)
        return 0;
    const char *p = pat;
    return cost_alternation(&p, 0);
}

/* ====================================================================== */
/* Compiled-regex cache                                                    */
/* ====================================================================== */
/* Patterns come from a tool's registered inputSchema (static for the
 * process lifetime), so the distinct-pattern set is small; compiling per
 * validate() call was avoidable work under load (threat-model 1.10).
 *
 * The cache never evicts and never frees, so a regex_t pointer handed out
 * under the lock stays valid for the whole process — which lets regexec()
 * run OUTSIDE the lock (POSIX permits concurrent regexec on an unmodified
 * regex_t, and existing slots are never mutated, only appended past). If
 * the cache fills, we fall back to compile-use-free per call so
 * correctness never depends on cache capacity. Held allocations are
 * reachable via the static array, so neither valgrind (definite-only) nor
 * LSan flags them. Patterns over the cost bound are never compiled and
 * never cached. */
#define SCHEMA_REGEX_CACHE_CAP 256
#define SCHEMA_REGEX_FLAGS (REG_EXTENDED | REG_NOSUB)

static struct {
    char *pat;
    regex_t re;
} g_regex_cache[SCHEMA_REGEX_CACHE_CAP];
static size_t g_regex_cache_len = 0;
static pthread_mutex_t g_regex_cache_mu = PTHREAD_MUTEX_INITIALIZER;

static const regex_t *cache_find(const char *pat) {
    for (size_t i = 0; i < g_regex_cache_len; i++)
        if (strcmp(g_regex_cache[i].pat, pat) == 0)
            return &g_regex_cache[i].re;
    return NULL;
}

/* Compile `pat` into the next free slot. Caller holds the lock and has
 * checked that a slot is free. */
static const regex_t *cache_insert(const char *pat) {
    size_t slot = g_regex_cache_len;
    if (regcomp(&g_regex_cache[slot].re, pat, SCHEMA_REGEX_FLAGS) != 0)
        return NULL;
    size_t n = strlen(pat);
    char *copy = malloc(n + 1);
    if (!copy) {
        regfree(&g_regex_cache[slot].re);
        return NULL;
    }
    memcpy(copy, pat, n + 1);
    g_regex_cache[slot].pat = copy;
    g_regex_cache_len++;
    return &g_regex_cache[slot].re;
}

int cmcp_schema_regex_match(const char *pat, const char *text) {
    if (!pat || !text)
        return -1;

    pthread_mutex_lock(&g_regex_cache_mu);
    const regex_t *re = cache_find(pat);
    if (!re && g_regex_cache_len < SCHEMA_REGEX_CACHE_CAP) {
        if (cmcp_schema_regex_cost(pat) > CMCP_SCHEMA_REGEX_MAX_COST) {
            pthread_mutex_unlock(&g_regex_cache_mu);
            return -1;
        }
        re = cache_insert(pat);
        if (!re) {
            pthread_mutex_unlock(&g_regex_cache_mu);
            return -1;
        }
    }
    pthread_mutex_unlock(&g_regex_cache_mu);

    if (re)
        return regexec(re, text, 0, NULL, 0) == 0 ? 1 : 0;

    /* Cache full: compile, use, free. */
    if (cmcp_schema_regex_cost(pat) > CMCP_SCHEMA_REGEX_MAX_COST)
        return -1;
    regex_t local;
    if (regcomp(&local, pat, SCHEMA_REGEX_FLAGS) != 0)
        return -1;
    int matched = regexec(&local, text, 0, NULL, 0) == 0;
    regfree(&local);
    return matched ? 1 : 0;
}
