/* test_schema_regex — compile-cost guard and matching behind `pattern`
 * and `patternProperties` (fuzz issue #2: stacked `+` made glibc's
 * regcomp allocate gigabytes). */

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "test.h"
#include "cmcp.h"
#include "cmcp_json.h"
#include "cmcp_schema.h"
#include "../src/schema_regex.h"

static void test_ordinary_patterns_are_cheap(void) {
    const char *pats[] = {
        "^[A-Z][a-z]+$",
        "^[a-z0-9_-]{1,64}$",
        "^([a-z0-9]{1,63}\\.){1,10}[a-z]{2,63}$",
        "^[[:digit:]]{4}-[[:digit:]]{2}-[[:digit:]]{2}$",
        "^(foo|bar|baz)*$",
        "[]a-]+",
        "\\{literal\\}+",
    };
    for (size_t i = 0; i < sizeof pats / sizeof pats[0]; i++)
        TEST_ASSERT(cmcp_schema_regex_cost(pats[i]) <=
                    CMCP_SCHEMA_REGEX_MAX_COST);
}

static void test_stacked_plus_is_over_bound(void) {
    /* The minimised fuzz input from issue #2. */
    TEST_ASSERT(
        cmcp_schema_regex_cost("|ey++++#++++++++++++++++++++++++++++++") >
        CMCP_SCHEMA_REGEX_MAX_COST);
}

static void test_nested_bounds_are_over_bound(void) {
    TEST_ASSERT(cmcp_schema_regex_cost("((a{255}){255}){255}") >
                CMCP_SCHEMA_REGEX_MAX_COST);
    TEST_ASSERT(cmcp_schema_regex_cost("(((((a+)+)+)+)+){1000}") >
                CMCP_SCHEMA_REGEX_MAX_COST);
}

static void test_cost_saturates_without_overflow(void) {
    char pat[512];
    memset(pat, '+', sizeof pat - 1);
    pat[0] = 'a';
    pat[sizeof pat - 1] = '\0';
    TEST_ASSERT(cmcp_schema_regex_cost(pat) == CMCP_SCHEMA_REGEX_MAX_COST + 1);
}

static void test_long_flat_pattern_is_over_bound(void) {
    static char pat[CMCP_SCHEMA_REGEX_MAX_COST + 64];
    memset(pat, 'a', sizeof pat - 1);
    pat[sizeof pat - 1] = '\0';
    TEST_ASSERT(cmcp_schema_regex_cost(pat) > CMCP_SCHEMA_REGEX_MAX_COST);
}

static void test_match_rejects_over_bound_pattern(void) {
    TEST_ASSERT(cmcp_schema_regex_match("((a{255}){255}){255}", "a") == -1);
    TEST_ASSERT(cmcp_schema_regex_match("^[a-z]+$", "abc") == 1);
    TEST_ASSERT(cmcp_schema_regex_match("^[a-z]+$", "ABC") == 0);
    TEST_ASSERT(cmcp_schema_regex_match("[unterminated", "x") == -1);
}

static void test_validate_drops_explosive_pattern_property(void) {
    /* Same shape as the fuzz artefact: the explosive key is dropped like an
     * invalid regex, so validation finishes and accepts the value. */
    const char *schema_src =
        "{\"type\":\"object\",\"patternProperties\":"
        "{\"|ey++++#++++++++++++++++++++++++++++++\":{\"type\":\"integer\"}}}";
    const char *value_src = "{\"\":\"not an integer\"}";
    cmcp_json_t *s = cmcp_json_parse(schema_src, strlen(schema_src));
    cmcp_json_t *v = cmcp_json_parse(value_src, strlen(value_src));
    TEST_ASSERT(s && v);
    TEST_ASSERT(cmcp_schema_validate(s, v, NULL) == CMCP_OK);
    cmcp_json_free(s);
    cmcp_json_free(v);
}

static void test_validate_drops_explosive_pattern(void) {
    const char *schema_src = "{\"pattern\":\"((a{255}){255}){255}\"}";
    cmcp_json_t *s = cmcp_json_parse(schema_src, strlen(schema_src));
    cmcp_json_t *v = cmcp_json_parse("\"zzz\"", 5);
    TEST_ASSERT(s && v);
    TEST_ASSERT(cmcp_schema_validate(s, v, NULL) == CMCP_OK);
    cmcp_json_free(s);
    cmcp_json_free(v);
}

int main(void) {
    fprintf(stderr, "test_schema_regex:\n");
    TEST_RUN(test_ordinary_patterns_are_cheap);
    TEST_RUN(test_stacked_plus_is_over_bound);
    TEST_RUN(test_nested_bounds_are_over_bound);
    TEST_RUN(test_cost_saturates_without_overflow);
    TEST_RUN(test_long_flat_pattern_is_over_bound);
    TEST_RUN(test_match_rejects_over_bound_pattern);
    TEST_RUN(test_validate_drops_explosive_pattern_property);
    TEST_RUN(test_validate_drops_explosive_pattern);
    TEST_DONE();
}
