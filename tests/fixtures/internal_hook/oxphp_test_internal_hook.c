/* Replaces zend_execute_internal, as an APM extension does to time internal
 * functions: PHP then compiles every call of one as an ordinary call. And asks
 * for the opcodes a debugger stops at, around statements and calls. */

#include "php.h"
#include "zend_execute.h"

static void oxphp_test_execute_internal(zend_execute_data *execute_data, zval *return_value) {
    execute_internal(execute_data, return_value);
}

static PHP_RINIT_FUNCTION(oxphp_test_internal_hook) {
    CG(compiler_options) |= ZEND_COMPILE_EXTENDED_STMT | ZEND_COMPILE_EXTENDED_FCALL;
    return SUCCESS;
}

static PHP_MINIT_FUNCTION(oxphp_test_internal_hook) {
    zend_execute_internal = oxphp_test_execute_internal;
    return SUCCESS;
}

zend_module_entry oxphp_test_internal_hook_module_entry = {
    STANDARD_MODULE_HEADER,
    "oxphp_test_internal_hook",
    NULL,
    PHP_MINIT(oxphp_test_internal_hook), NULL, PHP_RINIT(oxphp_test_internal_hook), NULL, NULL,
    "1.0",
    STANDARD_MODULE_PROPERTIES
};

ZEND_GET_MODULE(oxphp_test_internal_hook)
