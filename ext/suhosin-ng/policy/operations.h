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

#ifndef SUHOSIN_NG_OPERATIONS_H
#define SUHOSIN_NG_OPERATIONS_H

#include "../suhosin_ng.h"
#include "ext/hash/php_hash.h"
#include "ext/hash/php_hash_sha.h"

/* JSON object keys are inserted as strings, including numeric-looking names.
 * The parser builds startup data without allocating executor objects. */
#define SUHOSIN_NG_JSON_OBJECT_MARKER ((zend_ulong) -1)

static inline HashTable *suhosin_ng_json_object(const zval *value)
{
	return value && Z_TYPE_P(value) == IS_ARRAY
		&& zend_hash_index_exists(Z_ARRVAL_P(value), SUHOSIN_NG_JSON_OBJECT_MARKER)
		? Z_ARRVAL_P(value) : NULL;
}

static inline uint32_t suhosin_ng_json_fields(const HashTable *object)
{
	return zend_hash_num_elements(object) - 1;
}

const char *suhosin_ng_policy_http(suhosin_ng_policy *policy, const zval *entry);
void suhosin_ng_hash_http(const suhosin_ng_policy *policy, PHP_SHA256_CTX *hash);
const char *suhosin_ng_policy_operations(suhosin_ng_policy *policy, const HashTable *document);
const char *suhosin_ng_policy_functions(suhosin_ng_policy *policy, const HashTable *document);
void suhosin_ng_free_functions(suhosin_ng_policy *policy);
void suhosin_ng_hash_functions(const suhosin_ng_policy *policy, PHP_SHA256_CTX *hash);
void suhosin_ng_hash_operations(const suhosin_ng_policy *policy, PHP_SHA256_CTX *hash);

#endif
