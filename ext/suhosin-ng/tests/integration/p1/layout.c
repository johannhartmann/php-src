#include "php.h"
#include "Zend/zend_extensions.h"
#include "Zend/zend_stream.h"
#include "main/SAPI.h"

#include <stddef.h>
#include <stdio.h>

#define SIZE(type) printf(#type " %zu\n", sizeof(type))
#define OFFSET(type, field) printf(#type "." #field " %zu\n", offsetof(type, field))

int main(void)
{
	SIZE(zval);
	SIZE(zend_function);
	SIZE(zend_op_array);
	SIZE(zend_internal_function);
	SIZE(zend_execute_data);
	SIZE(zend_class_entry);
	SIZE(zend_extension);
	SIZE(zend_module_entry);
	SIZE(zend_file_handle);
	SIZE(sapi_globals_struct);
	OFFSET(zend_function, common.fn_flags2);
	OFFSET(zend_function, common.scope);
	OFFSET(zend_internal_function, handler);
	OFFSET(zend_op_array, opcodes);
	OFFSET(zend_op_array, reserved);
	OFFSET(zend_execute_data, func);
	OFFSET(zend_execute_data, prev_execute_data);
	OFFSET(zend_execute_data, extra_named_params);
	OFFSET(zend_class_entry, function_table);
	OFFSET(zend_file_handle, type);
	OFFSET(zend_file_handle, handle);
	OFFSET(zend_file_handle, opened_path);
	OFFSET(sapi_globals_struct, read_post_bytes);
	OFFSET(sapi_globals_struct, request_info);
	OFFSET(sapi_globals_struct, request_parse_body_context);
	return 0;
}
