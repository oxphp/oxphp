/* Takes every slot zend_get_resource_handle() has to give, as several debuggers,
 * profilers and encoders loaded together can: PHP has six for all extensions, and keeps
 * one for its own optimizer. */

#include "php.h"
#include "zend_extensions.h"
#include "zend_modules.h"

static PHP_MINIT_FUNCTION(oxphp_test_slots) {
    /* Loaded later, it would leave the server the slot these tests are to run without. */
    const zend_module_entry *server = zend_hash_str_find_ptr(&module_registry, ZEND_STRL("oxphp_sapi"));
    if (server != NULL && server->module_started) {
        php_error_docref(NULL, E_CORE_ERROR, "oxphp_test_slots has to be loaded before oxphp_sapi");
        return FAILURE;
    }
    while (zend_get_resource_handle("oxphp_test_slots") >= 0) {
    }
    return SUCCESS;
}

zend_module_entry oxphp_test_slots_module_entry = {
    STANDARD_MODULE_HEADER,
    "oxphp_test_slots",
    NULL,
    PHP_MINIT(oxphp_test_slots), NULL, NULL, NULL, NULL,
    "1.0",
    STANDARD_MODULE_PROPERTIES
};

ZEND_GET_MODULE(oxphp_test_slots)
