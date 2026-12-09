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

#include "php.h"
#include "main/SAPI.h"
#include "Zend/zend_extensions.h"

#define ZEND_EXT_API __attribute__((visibility("default")))

static size_t (*original_reader)(char *buffer, size_t count);

static size_t test_reader(char *buffer, size_t count)
{
	static const char example[] = "a=xy";
	const char *fixture = sapi_module.getenv("HTTP_X_SUHOSIN_TEST_READER", strlen("HTTP_X_SUHOSIN_TEST_READER"));
	if (!fixture || strcmp(fixture, "synthetic") != 0) {
		return original_reader(buffer, count);
	}
	/* Model a native SAPI reader that does not use Content-Length to
	 * determine the size actually forwarded to PHP. */
	size_t offset = SG(read_post_bytes);
	if (offset >= sizeof(example) - 1) {
		return 0;
	}
	size_t size = MIN(count, sizeof(example) - 1 - offset);
	memcpy(buffer, example + offset, size);
	return size;
}

static int install_reader(zend_extension *extension)
{
	original_reader = sapi_module.read_post;
	sapi_module.read_post = test_reader;
	return SUCCESS;
}

static void restore_reader(zend_extension *extension)
{
	sapi_module.read_post = original_reader;
}

ZEND_EXTENSION();

ZEND_EXT_API zend_extension zend_extension_entry = {
	.name = "suhosin-ng test body reader",
	.version = "1",
	.author = "suhosin-ng contributors",
	.URL = "",
	.copyright = "PHP Group and Contributors",
	.startup = install_reader,
	.shutdown = restore_reader,
	.resource_number = -1,
};
