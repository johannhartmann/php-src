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

#ifndef ZEND_SUHOSIN_ABI_H
#define ZEND_SUHOSIN_ABI_H

#include "zend_compile.h"
#include "zend_stream.h"

#define ZEND_SUHOSIN_API_VERSION 1
#define ZEND_SUHOSIN_CODE_API_VERSION 2
#define ZEND_SUHOSIN_HTTP_API_VERSION 3
#define ZEND_SUHOSIN_DATA_API_VERSION 4
#define ZEND_SUHOSIN_RUNTIME_API_VERSION 5
#define ZEND_SUHOSIN_FINGERPRINT_SIZE 32
#define ZEND_SUHOSIN_MAX_CALL_SELECTOR 0xffffffu
#define ZEND_SUHOSIN_CAP_INTERPRETER_CALLS (1u << 0)
#define ZEND_SUHOSIN_CAP_JIT_CALLS         (1u << 1)
#define ZEND_SUHOSIN_CAP_CODE_ADMISSION    (1u << 2)
#define ZEND_SUHOSIN_CAP_HTTP_FORM         (1u << 3)
#define ZEND_SUHOSIN_CAP_DATA_READ         (1u << 4)
#define ZEND_SUHOSIN_CAP_DATA_WRITE        (1u << 5)
#define ZEND_SUHOSIN_CAP_RESOURCE_POLICY    (1u << 6)
#define ZEND_SUHOSIN_CAP_EXPANSION_BUDGETS (1u << 7)

typedef enum {
	ZEND_SUHOSIN_CALL_ENTER = 0,
	ZEND_SUHOSIN_GENERATOR_START = 1,
	ZEND_SUHOSIN_GENERATOR_RESUME = 2,
	ZEND_SUHOSIN_GENERATOR_CLOSE = 3,
} zend_suhosin_call_phase;

typedef struct {
	size_t size;
	const zend_execute_data *call;
	const zend_execute_data *caller;
	zend_suhosin_call_phase phase;
	uint32_t selector;
} zend_suhosin_call_context;

typedef struct {
	size_t size;
	/* Return zero or a stable policy-local identifier. */
	uint32_t (*select)(const zend_function *function);
	/* Neither callback may execute PHP code or retain executor state. */
	zend_result (*check)(const zend_suhosin_call_context *context);
} zend_suhosin_call_hooks;

typedef struct {
	uint32_t version;
	size_t size;
	uint32_t capabilities;
	zend_result (*register_calls)(const zend_suhosin_call_hooks *hooks,
		const unsigned char fingerprint[ZEND_SUHOSIN_FINGERPRINT_SIZE]);
} zend_suhosin_api;

typedef enum {
	ZEND_SUHOSIN_FILE_REQUEST,
	ZEND_SUHOSIN_FILE_OPENED,
	ZEND_SUHOSIN_FILE_CACHED,
	ZEND_SUHOSIN_STRING_REQUEST,
	ZEND_SUHOSIN_STRING_COMPILE,
} zend_suhosin_code_phase;

#define ZEND_SUHOSIN_CODE_PRIMARY    (1u << 0)
#define ZEND_SUHOSIN_CODE_PRELOAD    (1u << 1)
#define ZEND_SUHOSIN_CODE_PRECOMPILE (1u << 2)
#define ZEND_SUHOSIN_CODE_SAPI_OPEN  (1u << 3) /* Primary source before any executor frame. */

typedef struct {
	size_t size;
	zend_suhosin_code_phase phase;
	uint32_t flags;
	const zend_string *filename;
	const zend_file_handle *file;
} zend_suhosin_code_context;

typedef struct {
	size_t size;
	/* Context is borrowed. The policy may reject, but must not execute PHP code. */
	zend_result (*check)(const zend_suhosin_code_context *context);
} zend_suhosin_code_hooks;

typedef struct {
	zend_suhosin_api base;
	zend_result (*register_code)(const zend_suhosin_code_hooks *hooks,
		const unsigned char fingerprint[ZEND_SUHOSIN_FINGERPRINT_SIZE]);
} zend_suhosin_code_api;

typedef enum {
	ZEND_SUHOSIN_HTTP_QUERY,
	ZEND_SUHOSIN_HTTP_COOKIE,
	ZEND_SUHOSIN_HTTP_POST,
	ZEND_SUHOSIN_HTTP_SOURCE_COUNT,
} zend_suhosin_http_source;

typedef enum {
	ZEND_SUHOSIN_HTTP_RAW_BYTES,
	ZEND_SUHOSIN_HTTP_FIELDS,
	ZEND_SUHOSIN_HTTP_NAME_BYTES,
	ZEND_SUHOSIN_HTTP_VALUE_BYTES,
	ZEND_SUHOSIN_HTTP_DECODED_BYTES,
	ZEND_SUHOSIN_HTTP_DEPTH,
	ZEND_SUHOSIN_HTTP_DUPLICATE,
	ZEND_SUHOSIN_HTTP_NORMALIZED_COLLISION,
	ZEND_SUHOSIN_HTTP_COLLISION,
	ZEND_SUHOSIN_HTTP_INCOMPLETE,
	ZEND_SUHOSIN_HTTP_INTERNAL,
	ZEND_SUHOSIN_HTTP_PARTS,
	ZEND_SUHOSIN_HTTP_FILES,
	ZEND_SUHOSIN_HTTP_FILE_BYTES,
	ZEND_SUHOSIN_HTTP_FILES_BYTES,
	ZEND_SUHOSIN_HTTP_HEADER_BYTES,
	ZEND_SUHOSIN_HTTP_PART_NAME_BYTES,
	ZEND_SUHOSIN_HTTP_FILENAME_BYTES,
	ZEND_SUHOSIN_HTTP_MALFORMED_MULTIPART,
} zend_suhosin_http_reason;

typedef struct {
	uint64_t fields;
	uint64_t name_bytes;
	uint64_t value_bytes;
	uint64_t decoded_bytes;
	uint64_t depth;
} zend_suhosin_http_fields;

typedef struct {
	uint64_t parts;
	uint64_t files;
	uint64_t file_bytes;
	uint64_t files_total_bytes;
	uint64_t header_bytes_per_part;
	uint64_t field_name_bytes;
	uint64_t filename_bytes;
	bool enabled;
	bool reject_incomplete;
} zend_suhosin_http_multipart;

typedef struct {
	size_t size;
	/* UINT64_MAX leaves a limit to PHP; zero is a hard zero. */
	uint64_t raw_bytes[ZEND_SUHOSIN_HTTP_SOURCE_COUNT];
	zend_suhosin_http_fields fields[ZEND_SUHOSIN_HTTP_SOURCE_COUNT];
	uint32_t field_sources; /* A bit per zend_suhosin_http_source. */
	bool forbid_duplicate;
	bool forbid_collision;
	zend_suhosin_http_multipart multipart;
} zend_suhosin_http_limits;

typedef struct {
	size_t size;
	zend_suhosin_http_source source;
	zend_suhosin_http_reason reason;
	bool explicit_parse;
} zend_suhosin_http_context;

typedef struct {
	size_t size;
	/* Return true to reject. This callback must not throw or execute PHP. */
	bool (*check)(const zend_suhosin_http_context *context);
	/* Called for explicit rejections, after the parser has released its state. */
	void (*throw_rejection)(const zend_suhosin_http_context *context);
} zend_suhosin_http_hooks;

typedef struct {
	zend_suhosin_code_api code;
	zend_result (*register_http)(const zend_suhosin_http_limits *limits,
		const zend_suhosin_http_hooks *hooks,
		const unsigned char fingerprint[ZEND_SUHOSIN_FINGERPRINT_SIZE]);
} zend_suhosin_http_api;

/* A check hook registered with the extended size may receive this prefix
 * extension when a native check has measured a numeric limit violation. */
typedef struct {
	uint64_t limit;
	uint64_t observed;
} zend_suhosin_measurement;

typedef struct {
	zend_suhosin_http_context base;
	zend_suhosin_measurement measurement;
} zend_suhosin_http_measured_context;

typedef struct {
	zend_suhosin_http_hooks base;
	/* Reserved zero. The enclosing size opts in to measured contexts. */
	uintptr_t reserved;
} zend_suhosin_http_measured_hooks;

typedef enum {
	ZEND_SUHOSIN_DATA_PUBLIC,
	ZEND_SUHOSIN_DATA_NATIVE,
	ZEND_SUHOSIN_DATA_SESSION_READ,
	ZEND_SUHOSIN_DATA_SESSION_WRITE,
} zend_suhosin_data_source;

typedef enum {
	ZEND_SUHOSIN_DATA_BYTES,
	ZEND_SUHOSIN_DATA_DEPTH,
	ZEND_SUHOSIN_DATA_ELEMENTS,
	ZEND_SUHOSIN_DATA_OBJECT,
	ZEND_SUHOSIN_DATA_SERIALIZER,
} zend_suhosin_data_reason;

typedef struct {
	size_t size;
	/* UINT64_MAX leaves a limit to PHP; zero is a hard zero. */
	uint64_t bytes;
	uint64_t depth;
	uint64_t elements;
	bool forbid_objects;
} zend_suhosin_data_limits;

typedef struct {
	size_t size;
	zend_suhosin_data_source source;
	zend_suhosin_data_reason reason;
} zend_suhosin_data_context;

typedef struct {
	size_t size;
	/* Return true to reject. This callback must not throw or execute PHP. */
	bool (*check)(const zend_suhosin_data_context *context);
	/* Called only at a PHP boundary, after suppressing pending parser callbacks. */
	void (*throw_rejection)(const zend_suhosin_data_context *context);
} zend_suhosin_data_hooks;

typedef struct {
	zend_suhosin_http_api http;
	zend_result (*register_data)(const zend_suhosin_data_limits *limits,
		const zend_suhosin_data_hooks *hooks,
		const unsigned char fingerprint[ZEND_SUHOSIN_FINGERPRINT_SIZE]);
} zend_suhosin_data_api;

typedef struct {
	zend_suhosin_data_context base;
	zend_suhosin_measurement measurement;
} zend_suhosin_data_measured_context;

typedef struct {
	zend_suhosin_data_hooks base;
	uintptr_t reserved;
} zend_suhosin_data_measured_hooks;

typedef enum {
	ZEND_SUHOSIN_RESOURCE_FILESYSTEM_READ,
	ZEND_SUHOSIN_RESOURCE_FILESYSTEM_WRITE,
	ZEND_SUHOSIN_RESOURCE_NETWORK_CONNECT,
	ZEND_SUHOSIN_RESOURCE_NETWORK_LISTEN,
	ZEND_SUHOSIN_RESOURCE_PROCESS_EXEC,
	ZEND_SUHOSIN_RESOURCE_ENVIRONMENT_READ,
	ZEND_SUHOSIN_RESOURCE_ENVIRONMENT_WRITE,
	ZEND_SUHOSIN_RESOURCE_COUNT,
} zend_suhosin_resource_operation;

typedef struct {
	size_t size;
	zend_suhosin_resource_operation operation;
	const char *resource;
	size_t resource_length;
} zend_suhosin_resource_context;

typedef struct {
	size_t size;
	/* Return FAILURE to deny. The callback must not execute PHP code. */
	zend_result (*check)(const zend_suhosin_resource_context *context);
} zend_suhosin_resource_hooks;

typedef enum {
	ZEND_SUHOSIN_EXPANSION_DECOMPRESSION,
	ZEND_SUHOSIN_EXPANSION_ARCHIVE,
	ZEND_SUHOSIN_EXPANSION_SOURCE_COUNT,
} zend_suhosin_expansion_source;

typedef struct {
	size_t size;
	zend_suhosin_expansion_source source;
	uint64_t operation_bytes;
	uint64_t added_bytes;
} zend_suhosin_expansion_context;

typedef struct {
	size_t size;
	/* Return FAILURE before the caller publishes the charged output. */
	zend_result (*charge)(const zend_suhosin_expansion_context *context);
} zend_suhosin_expansion_hooks;

typedef struct {
	zend_suhosin_data_api data;
	zend_result (*register_resources)(const zend_suhosin_resource_hooks *hooks,
		const unsigned char fingerprint[ZEND_SUHOSIN_FINGERPRINT_SIZE]);
	zend_result (*register_expansion)(const zend_suhosin_expansion_hooks *hooks,
		const unsigned char fingerprint[ZEND_SUHOSIN_FINGERPRINT_SIZE]);
} zend_suhosin_runtime_api;

#endif
