/* oxphp_test_eval(): evaluates code the way an extension does for the application.
 * Nothing that ships with PHP calls zend_eval_stringl() while a request runs. */

#include "php.h"
#include "zend_execute.h"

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

static const zend_function_entry oxphp_test_eval_functions[] = {
    PHP_FE(oxphp_test_eval, arginfo_oxphp_test_eval)
    PHP_FE_END
};

zend_module_entry oxphp_test_eval_module_entry = {
    STANDARD_MODULE_HEADER,
    "oxphp_test_eval",
    oxphp_test_eval_functions,
    NULL, NULL, NULL, NULL, NULL,
    "1.0",
    STANDARD_MODULE_PROPERTIES
};

ZEND_GET_MODULE(oxphp_test_eval)
