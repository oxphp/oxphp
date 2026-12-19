/* What other extensions do to PHP code and nothing that ships with PHP does while a
 * request runs: oxphp_test_eval() evaluates code for the application, and an observer
 * follows the calls of one internal function, array_map(), as a profiler would. */

#include "php.h"
#include "zend_execute.h"
#include "zend_observer.h"

ZEND_TLS zend_long oxphp_test_calls_observed = 0;

static void oxphp_test_call_begin(zend_execute_data *execute_data) {
    oxphp_test_calls_observed++;
}

static void oxphp_test_call_end(zend_execute_data *execute_data, zval *return_value) {
}

static zend_observer_fcall_handlers oxphp_test_observe(zend_execute_data *execute_data) {
    zend_observer_fcall_handlers handlers = {NULL, NULL};
    const zend_function *func = execute_data->func;
    if (func->type == ZEND_INTERNAL_FUNCTION && func->common.function_name != NULL &&
        zend_string_equals_literal(func->common.function_name, "array_map")) {
        handlers.begin = oxphp_test_call_begin;
        handlers.end = oxphp_test_call_end;
    }
    return handlers;
}

static PHP_MINIT_FUNCTION(oxphp_test_eval) {
    zend_observer_fcall_register(oxphp_test_observe);
    return SUCCESS;
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_test_eval, 0, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, code, IS_STRING, 0)
ZEND_END_ARG_INFO()

PHP_FUNCTION(oxphp_test_eval) {
    zend_string *code;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STR(code)
    ZEND_PARSE_PARAMETERS_END();

    zend_eval_stringl(ZSTR_VAL(code), ZSTR_LEN(code), NULL, "oxphp_test_eval");
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_test_calls_observed, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()

/* How many calls the observer has seen on this thread. */
PHP_FUNCTION(oxphp_test_calls_observed) {
    ZEND_PARSE_PARAMETERS_NONE();
    RETURN_LONG(oxphp_test_calls_observed);
}

static const zend_function_entry oxphp_test_eval_functions[] = {
    PHP_FE(oxphp_test_eval, arginfo_oxphp_test_eval)
    PHP_FE(oxphp_test_calls_observed, arginfo_oxphp_test_calls_observed)
    PHP_FE_END
};

zend_module_entry oxphp_test_eval_module_entry = {
    STANDARD_MODULE_HEADER,
    "oxphp_test_eval",
    oxphp_test_eval_functions,
    PHP_MINIT(oxphp_test_eval), NULL, NULL, NULL, NULL,
    "1.0",
    STANDARD_MODULE_PROPERTIES
};

ZEND_GET_MODULE(oxphp_test_eval)
