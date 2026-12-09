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

#ifndef PHP_SUHOSIN_DATA_H
#define PHP_SUHOSIN_DATA_H

#include "php_var.h"
#include "zend_suhosin_abi.h"

typedef struct {
	const zend_suhosin_data_limits *limits;
	zend_suhosin_data_context denial;
	zend_suhosin_data_source source;
	uint64_t elements;
	uint32_t reported;
	void *dtor_checkpoint;
	zend_long dtor_offset;
	bool checkpointed;
} php_suhosin_data_budget;

PHPAPI bool php_suhosin_data_begin(php_suhosin_data_budget *budget, zend_suhosin_data_source source, size_t bytes);
PHPAPI int php_suhosin_parse_data(zval *rval, const unsigned char **p, const unsigned char *max,
	php_unserialize_data_t *var_hash, php_suhosin_data_budget *budget);
PHPAPI bool php_suhosin_data_exceeded(php_suhosin_data_budget *budget, zend_suhosin_data_reason reason);
PHPAPI bool php_suhosin_data_exceeded_measured(php_suhosin_data_budget *budget, zend_suhosin_data_reason reason,
	uint64_t limit, uint64_t observed);
PHPAPI bool php_suhosin_data_check_bytes(php_suhosin_data_budget *budget, size_t length, size_t extra);
PHPAPI bool php_suhosin_serialize_data(smart_str *buf, zval *value, php_serialize_data_t *var_hash,
	php_suhosin_data_budget *budget);
PHPAPI bool php_suhosin_native_data_denied(php_unserialize_data_t data);
PHPAPI void php_suhosin_data_finish(const php_suhosin_data_budget *budget);

static zend_always_inline bool php_suhosin_data_token(php_suhosin_data_budget *budget, uint64_t depth)
{
	if (depth > budget->limits->depth && php_suhosin_data_exceeded_measured(budget, ZEND_SUHOSIN_DATA_DEPTH,
			budget->limits->depth, depth)) {
		return false;
	}
	bool overflow = budget->elements == UINT64_MAX;
	if (!overflow) {
		budget->elements++;
	}
	return (!overflow && budget->elements <= budget->limits->elements)
		|| !php_suhosin_data_exceeded_measured(budget, ZEND_SUHOSIN_DATA_ELEMENTS,
			budget->limits->elements, budget->elements);
}

/* Check the minimum work implied by a container before allocating the
 * advertised table. At least one key and one value are needed per member. */
static zend_always_inline bool php_suhosin_data_members(php_suhosin_data_budget *budget, uint64_t depth, uint64_t members)
{
	if (!budget || !members) {
		return true;
	}
	if (depth >= budget->limits->depth && php_suhosin_data_exceeded_measured(budget, ZEND_SUHOSIN_DATA_DEPTH,
			budget->limits->depth, depth == UINT64_MAX ? UINT64_MAX : depth + 1)) {
		return false;
	}
	uint64_t limit = budget->limits->elements;
	return (budget->elements <= limit && members <= (limit - budget->elements) / 2)
		|| !php_suhosin_data_exceeded_measured(budget, ZEND_SUHOSIN_DATA_ELEMENTS, limit,
			members > (UINT64_MAX - budget->elements) / 2 ? UINT64_MAX : budget->elements + 2 * members);
}

#endif
