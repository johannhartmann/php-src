/*
  +----------------------------------------------------------------------+
  | Copyright © The PHP Group and Contributors.                          |
  +----------------------------------------------------------------------+
  | This source file is subject to the Modified BSD License that is      |
  | bundled with this package in the file LICENSE, and is available      |
  | through the World Wide Web at <https://www.php.net/license/>.        |
  |                                                                      |
  | SPDX-License-Identifier: BSD-3-Clause                                |
  +----------------------------------------------------------------------+
*/

#include "operations.h"
#include "../zend/call_abi.h"

static bool suhosin_ng_ident_start(unsigned char chr)
{
	return (chr >= 'a' && chr <= 'z') || (chr >= 'A' && chr <= 'Z') || chr == '_' || chr >= 0x80;
}

static bool suhosin_ng_selector_part(const char *text, size_t length, bool namespaced)
{
	bool start = true;
	for (size_t i = 0; i < length; i++) {
		unsigned char chr = text[i];
		if (!start && namespaced && chr == '\\') {
			start = true;
		} else if (suhosin_ng_ident_start(chr) || (!start && chr >= '0' && chr <= '9')) {
			start = false;
		} else {
			return false;
		}
	}
	return !start;
}

static zend_string *suhosin_ng_lower_selector(const char *text, size_t length)
{
	zend_string *part = zend_string_init(text, length, true);
	zend_str_tolower(ZSTR_VAL(part), length);
	return part;
}

static int suhosin_ng_function_cmp(const void *left, const void *right)
{
	const suhosin_ng_function_rule *a = left, *b = right;
	int scope = strcmp(ZSTR_VAL(a->scope), ZSTR_VAL(b->scope));
	return scope ? scope : strcmp(ZSTR_VAL(a->name), ZSTR_VAL(b->name));
}

static const char *suhosin_ng_read_function(suhosin_ng_function_rule *rule, const zval *item)
{
	const zval *target = item, *arg = NULL, *prefix = NULL;
	HashTable *object = suhosin_ng_json_object(item);
	if (object) {
		target = zend_hash_str_find(object, ZEND_STRL("target"));
		arg = zend_hash_str_find(object, ZEND_STRL("argument"));
		prefix = zend_hash_str_find(object, ZEND_STRL("prefix"));
		if (suhosin_ng_json_fields(object) != 3 || !arg || Z_TYPE_P(arg) != IS_LONG
				|| Z_LVAL_P(arg) < 1 || Z_LVAL_P(arg) > UINT32_MAX
				|| !prefix || Z_TYPE_P(prefix) != IS_STRING) {
			return "functions.deny predicates need target, positive argument index and string prefix";
		}
	}
	if (!target || Z_TYPE_P(target) != IS_STRING || zend_str_has_nul_byte(Z_STR_P(target))) {
		return "functions.deny needs an exact function or Class::method selector";
	}
	const char *selector = Z_STRVAL_P(target);
	if (*selector == '\\') {
		selector++;
	}
	const char *separator = strstr(selector, "::");
	const char *name = separator ? separator + 2 : selector;
	size_t scope_len = separator ? (size_t) (separator - selector) : 0;
	if ((separator && !suhosin_ng_selector_part(selector, scope_len, true))
			|| !suhosin_ng_selector_part(name, strlen(name), !separator)) {
		return "functions.deny needs an exact function or Class::method selector";
	}
	rule->scope = suhosin_ng_lower_selector(selector, scope_len);
	rule->name = suhosin_ng_lower_selector(name, strlen(name));
	if (prefix) {
		rule->prefix = zend_string_init(Z_STRVAL_P(prefix), Z_STRLEN_P(prefix), true);
		rule->argument = (uint32_t) Z_LVAL_P(arg);
	}
	return NULL;
}

const char *suhosin_ng_policy_functions(suhosin_ng_policy *policy, const HashTable *document)
{
	const zval *configured = zend_hash_str_find(document, ZEND_STRL("functions"));
	if (!configured) {
		return NULL;
	}
	if (!policy->engine) {
		return "functions rules require profile engine";
	}
	HashTable *functions = suhosin_ng_json_object(configured);
	const zval *depth = functions ? zend_hash_str_find(functions, ZEND_STRL("max_depth")) : NULL;
	if (!functions || suhosin_ng_json_fields(functions) != 2 + (depth != NULL)) {
		return "functions needs explicit default allow and a deny list";
	}
	if (depth) {
		if (Z_TYPE_P(depth) != IS_LONG || Z_LVAL_P(depth) < 1) {
			return "functions.max_depth must be a positive integer";
		}
		policy->max_call_depth = Z_LVAL_P(depth);
	}
	const zval *fallback = zend_hash_str_find(functions, ZEND_STRL("default"));
	const zval *deny = zend_hash_str_find(functions, ZEND_STRL("deny"));
	if (!fallback || Z_TYPE_P(fallback) != IS_STRING || !zend_string_equals_literal(Z_STR_P(fallback), "allow")
			|| !deny || Z_TYPE_P(deny) != IS_ARRAY || !zend_array_is_list(Z_ARRVAL_P(deny))) {
		return "functions needs explicit default allow and a deny list";
	}
	uint32_t count = zend_hash_num_elements(Z_ARRVAL_P(deny));
	if (!count) {
		return NULL;
	}
	if (count > ZEND_SUHOSIN_MAX_CALL_SELECTOR - (policy->max_call_depth != 0)) {
		return "too many function selectors";
	}
	policy->functions = pecalloc(count, sizeof(*policy->functions), true);
	const zval *item;
	ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(deny), item) {
		const char *error = suhosin_ng_read_function(&policy->functions[policy->function_count], item);
		if (error) {
			return error;
		}
		policy->function_count++;
	} ZEND_HASH_FOREACH_END();
	qsort(policy->functions, policy->function_count, sizeof(*policy->functions), suhosin_ng_function_cmp);
	for (uint32_t i = 1; i < policy->function_count; i++) {
		if (!suhosin_ng_function_cmp(&policy->functions[i - 1], &policy->functions[i])) {
			return "functions.deny contains duplicate selectors";
		}
	}
	return NULL;
}

void suhosin_ng_free_functions(suhosin_ng_policy *policy)
{
	for (uint32_t i = 0; i < policy->function_count; i++) {
		suhosin_ng_function_rule *rule = &policy->functions[i];
		zend_string_release_ex(rule->scope, true);
		zend_string_release_ex(rule->name, true);
		if (rule->prefix) {
			zend_string_release_ex(rule->prefix, true);
		}
	}
	if (policy->functions) {
		pefree(policy->functions, true);
	}
}

void suhosin_ng_hash_functions(const suhosin_ng_policy *policy, PHP_SHA256_CTX *hash)
{
	if (policy->max_call_depth) {
		char depth[64];
		int length = snprintf(depth, sizeof(depth), "call_depth=" ZEND_LONG_FMT "|", policy->max_call_depth);
		PHP_SHA256Update(hash, (const unsigned char *) depth, length);
	}
	PHP_SHA256Update(hash, (const unsigned char *) "calls", sizeof("calls"));
	for (uint32_t i = 0; i < policy->function_count; i++) {
		const suhosin_ng_function_rule *rule = &policy->functions[i];
		PHP_SHA256Update(hash, (const unsigned char *) ZSTR_VAL(rule->scope), ZSTR_LEN(rule->scope) + 1);
		PHP_SHA256Update(hash, (const unsigned char *) ZSTR_VAL(rule->name), ZSTR_LEN(rule->name) + 1);
		char predicate[32];
		int length = snprintf(predicate, sizeof(predicate), "%u:%zu:", rule->argument,
			rule->prefix ? ZSTR_LEN(rule->prefix) : 0);
		PHP_SHA256Update(hash, (const unsigned char *) predicate, length);
		if (rule->prefix) {
			PHP_SHA256Update(hash, (const unsigned char *) ZSTR_VAL(rule->prefix), ZSTR_LEN(rule->prefix));
		}
	}
}
