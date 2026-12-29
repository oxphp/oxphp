#include "oxphp_bridge.h"
#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <time.h>
#include <inttypes.h>
#include <sys/resource.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#if defined(__linux__)
#include <dlfcn.h>
#include <pthread.h>
#include <link.h>
#endif

/**
 * Thread-local context — one per OS thread.
 * Both the Rust binary and the PHP extension link against this shared library,
 * so they share the same __thread variable.
 */
static __thread oxphp_ctx_t ctx;

/* Set by a flush that opens a stream once the script has ended
 * (oxphp_bridge_wrap_exception_handler_after_flush()); the wrap is made by
 * oxphp_bridge_flush() after the Rust side has returned, so that a bailout out
 * of it crosses no Rust frame and unwinds the user code that flushed, as one
 * out of any builtin does. */
static __thread bool wrap_after_flush = false;
static void oxphp_wrap_after_flush(void);

void oxphp_bridge_init_ctx(void) {
    memset(&ctx, 0, sizeof(ctx));
}

void oxphp_bridge_clear_ctx(void) {
    memset(&ctx, 0, sizeof(ctx));
}

oxphp_ctx_t *oxphp_bridge_get_ctx(void) {
    return &ctx;
}

void oxphp_bridge_set_request_id(const char *id) {
    if (id) {
        strncpy(ctx.request_id, id, sizeof(ctx.request_id) - 1);
        ctx.request_id[sizeof(ctx.request_id) - 1] = '\0';
    } else {
        ctx.request_id[0] = '\0';
    }
}

const char *oxphp_bridge_get_request_id(void) {
    return ctx.request_id;
}

void oxphp_bridge_set_worker_id(int32_t id) {
    ctx.worker_id = id;
}

int32_t oxphp_bridge_get_worker_id(void) {
    return ctx.worker_id;
}

void oxphp_bridge_set_request_time(double time) {
    ctx.request_time = time;
}

double oxphp_bridge_get_request_time(void) {
    return ctx.request_time;
}

void oxphp_bridge_set_worker_start_time(double time) {
    ctx.worker_start_time = time;
}

double oxphp_bridge_get_worker_start_time(void) {
    return ctx.worker_start_time;
}

void oxphp_bridge_set_stream_mode(bool mode) {
    ctx.stream_mode = mode;
}

bool oxphp_bridge_is_streaming(void) {
    return ctx.stream_mode;
}

void oxphp_bridge_set_finished(bool finished) {
    ctx.finished = finished;
}

bool oxphp_bridge_is_finished(void) {
    return ctx.finished;
}

void oxphp_bridge_set_finishing(bool finishing) {
    ctx.finishing = finishing;
}

bool oxphp_bridge_is_finishing(void) {
    return ctx.finishing;
}

void oxphp_bridge_set_headers_sent(bool sent) {
    ctx.headers_sent = sent;
}

bool oxphp_bridge_get_headers_sent(void) {
    return ctx.headers_sent;
}

/* ─── Plugin Function Registry (global, NOT __thread) ─────────── */
/*
 * Thread safety: written once from the main thread during startup, then read
 * during MINIT on the same thread (before any worker thread is spawned).
 * No concurrent access — single-writer, single-reader, strictly sequential.
 *
 * The registry is never freed — it lives for the entire process lifetime.
 */

typedef struct {
    char *name;
    int required_params;
    int total_params;
} oxphp_plugin_fn_entry_t;

static oxphp_plugin_fn_entry_t *plugin_functions = NULL;
static int plugin_function_count = 0;
static int plugin_function_capacity = 0;

void oxphp_bridge_register_plugin_fn(const char* name, int required_params, int total_params) {
    if (!name) return;
    if (plugin_function_count >= plugin_function_capacity) {
        int new_cap = plugin_function_capacity == 0 ? 16 : plugin_function_capacity * 2;
        oxphp_plugin_fn_entry_t *new_arr = realloc(plugin_functions, new_cap * sizeof(oxphp_plugin_fn_entry_t));
        if (!new_arr) return;
        plugin_functions = new_arr;
        plugin_function_capacity = new_cap;
    }
    char *dup = strdup(name);
    if (!dup) return;
    plugin_functions[plugin_function_count].name = dup;
    plugin_functions[plugin_function_count].required_params = required_params;
    plugin_functions[plugin_function_count].total_params = total_params;
    plugin_function_count++;
}

int oxphp_bridge_get_plugin_fn_count(void) {
    return plugin_function_count;
}

const char* oxphp_bridge_get_plugin_fn_name(int index) {
    if (index < 0 || index >= plugin_function_count) return NULL;
    return plugin_functions[index].name;
}

int oxphp_bridge_get_plugin_fn_required(int index) {
    if (index < 0 || index >= plugin_function_count) return 0;
    return plugin_functions[index].required_params;
}

int oxphp_bridge_get_plugin_fn_total(int index) {
    if (index < 0 || index >= plugin_function_count) return 0;
    return plugin_functions[index].total_params;
}

/* ═══════════════════════════════════════════════════════════
 *  Plugin Class Registry (global, NOT __thread)
 *
 *  Same thread-safety model as the function registry: written once
 *  from the main thread during startup, read during MINIT on the
 *  same thread. No concurrent access.
 * ═══════════════════════════════════════════════════════════ */

/* Sub-entries for class properties, constants, and methods. */

typedef struct {
    char *name;
    uint32_t visibility;
    uint32_t modifiers;
    int type_info;
    char *default_value;    /* NULL = no default */
} oxphp_class_property_t;

typedef struct {
    char *name;
    uint32_t visibility;
    char *value;
} oxphp_class_constant_t;

typedef struct {
    char *name;
    uint32_t visibility;
    uint32_t flags;
    int required_params;
    int total_params;
    int is_variadic;
    int return_type;
    int return_nullable;
    /* Per-param metadata (length = total_params, NULL when total_params == 0). */
    char **param_names;
    int *param_types;
    int *param_optional;
    char **param_defaults;
} oxphp_class_method_t;

typedef struct {
    char *fqn;
    char *parent_fqn;           /* NULL if no parent */
    uint32_t flags;             /* ZEND_ACC_FINAL, ZEND_ACC_ABSTRACT, etc. */
    int has_custom_object;

    /* Interfaces */
    char **interface_fqns;
    int interface_count;
    int interface_capacity;

    /* Properties */
    oxphp_class_property_t *properties;
    int property_count;
    int property_capacity;

    /* Constants */
    oxphp_class_constant_t *constants;
    int constant_count;
    int constant_capacity;

    /* Methods */
    oxphp_class_method_t *methods;
    int method_count;
    int method_capacity;
} oxphp_plugin_class_entry_t;

static oxphp_plugin_class_entry_t *plugin_classes = NULL;
static int plugin_class_count = 0;
static int plugin_class_capacity = 0;

int oxphp_bridge_register_class(const char *fqn, const char *parent_fqn, uint32_t flags) {
    if (!fqn) return -1;
    if (plugin_class_count >= plugin_class_capacity) {
        int new_cap = plugin_class_capacity == 0 ? 8 : plugin_class_capacity * 2;
        oxphp_plugin_class_entry_t *new_arr = realloc(plugin_classes, new_cap * sizeof(*plugin_classes));
        if (!new_arr) return -1;
        plugin_classes = new_arr;
        plugin_class_capacity = new_cap;
    }
    int idx = plugin_class_count++;
    oxphp_plugin_class_entry_t *e = &plugin_classes[idx];
    memset(e, 0, sizeof(*e));
    e->fqn = strdup(fqn);
    e->parent_fqn = parent_fqn ? strdup(parent_fqn) : NULL;
    e->flags = flags;
    return idx;
}

void oxphp_bridge_class_implements(int h, const char *interface_fqn) {
    if (h < 0 || h >= plugin_class_count || !interface_fqn) return;
    oxphp_plugin_class_entry_t *e = &plugin_classes[h];
    if (e->interface_count >= e->interface_capacity) {
        int new_cap = e->interface_capacity == 0 ? 4 : e->interface_capacity * 2;
        char **new_arr = realloc(e->interface_fqns, new_cap * sizeof(char*));
        if (!new_arr) return;
        e->interface_fqns = new_arr;
        e->interface_capacity = new_cap;
    }
    e->interface_fqns[e->interface_count++] = strdup(interface_fqn);
}

void oxphp_bridge_class_add_property(int h, const char *name,
    uint32_t visibility, uint32_t modifiers, int type_info, const char *default_value)
{
    if (h < 0 || h >= plugin_class_count || !name) return;
    oxphp_plugin_class_entry_t *e = &plugin_classes[h];
    if (e->property_count >= e->property_capacity) {
        int new_cap = e->property_capacity == 0 ? 4 : e->property_capacity * 2;
        oxphp_class_property_t *new_arr = realloc(e->properties, new_cap * sizeof(*e->properties));
        if (!new_arr) return;
        e->properties = new_arr;
        e->property_capacity = new_cap;
    }
    oxphp_class_property_t *p = &e->properties[e->property_count++];
    p->name = strdup(name);
    p->visibility = visibility;
    p->modifiers = modifiers;
    p->type_info = type_info;
    p->default_value = default_value ? strdup(default_value) : NULL;
}

void oxphp_bridge_class_add_constant(int h, const char *name,
    uint32_t visibility, const char *value)
{
    if (h < 0 || h >= plugin_class_count || !name || !value) return;
    oxphp_plugin_class_entry_t *e = &plugin_classes[h];
    if (e->constant_count >= e->constant_capacity) {
        int new_cap = e->constant_capacity == 0 ? 4 : e->constant_capacity * 2;
        oxphp_class_constant_t *new_arr = realloc(e->constants, new_cap * sizeof(*e->constants));
        if (!new_arr) return;
        e->constants = new_arr;
        e->constant_capacity = new_cap;
    }
    oxphp_class_constant_t *c = &e->constants[e->constant_count++];
    c->name = strdup(name);
    c->visibility = visibility;
    c->value = strdup(value);
}

void oxphp_bridge_class_add_method(int h, const char *name,
    uint32_t visibility, uint32_t flags, int required_params, int total_params, int is_variadic,
    int return_type, int return_nullable,
    const char * const *param_names,
    const int *param_types,
    const int *param_optional,
    const char * const *param_defaults)
{
    if (h < 0 || h >= plugin_class_count || !name) return;
    oxphp_plugin_class_entry_t *e = &plugin_classes[h];
    if (e->method_count >= e->method_capacity) {
        int new_cap = e->method_capacity == 0 ? 8 : e->method_capacity * 2;
        oxphp_class_method_t *new_arr = realloc(e->methods, new_cap * sizeof(*e->methods));
        if (!new_arr) return;
        e->methods = new_arr;
        e->method_capacity = new_cap;
    }
    oxphp_class_method_t *m = &e->methods[e->method_count++];
    memset(m, 0, sizeof(*m));
    m->name = strdup(name);
    m->visibility = visibility;
    m->flags = flags;
    m->required_params = required_params;
    m->total_params = total_params;
    m->is_variadic = is_variadic;
    m->return_type = return_type;
    m->return_nullable = return_nullable;
    if (total_params > 0) {
        m->param_names = calloc(total_params, sizeof(char *));
        m->param_types = calloc(total_params, sizeof(int));
        m->param_optional = calloc(total_params, sizeof(int));
        m->param_defaults = calloc(total_params, sizeof(char *));
        if (m->param_names && m->param_types && m->param_optional && m->param_defaults) {
            for (int i = 0; i < total_params; i++) {
                const char *pn = (param_names && param_names[i]) ? param_names[i] : "";
                m->param_names[i] = strdup(pn);
                m->param_types[i] = param_types ? param_types[i] : 0;
                m->param_optional[i] = param_optional ? param_optional[i] : 0;
                const char *pd = param_defaults ? param_defaults[i] : NULL;
                m->param_defaults[i] = pd ? strdup(pd) : NULL;
            }
        }
    }
}

void oxphp_bridge_class_enable_custom_object(int h) {
    if (h < 0 || h >= plugin_class_count) return;
    plugin_classes[h].has_custom_object = 1;
}

int oxphp_bridge_get_plugin_class_count(void) { return plugin_class_count; }

const char *oxphp_bridge_get_class_fqn(int i) {
    if (i < 0 || i >= plugin_class_count) return NULL;
    return plugin_classes[i].fqn;
}
const char *oxphp_bridge_get_class_parent(int i) {
    if (i < 0 || i >= plugin_class_count) return NULL;
    return plugin_classes[i].parent_fqn;
}
uint32_t oxphp_bridge_get_class_flags(int i) {
    if (i < 0 || i >= plugin_class_count) return 0;
    return plugin_classes[i].flags;
}
int oxphp_bridge_get_class_has_custom_object(int i) {
    if (i < 0 || i >= plugin_class_count) return 0;
    return plugin_classes[i].has_custom_object;
}
int oxphp_bridge_get_class_interface_count(int i) {
    if (i < 0 || i >= plugin_class_count) return 0;
    return plugin_classes[i].interface_count;
}
const char *oxphp_bridge_get_class_interface_fqn(int ci, int ii) {
    if (ci < 0 || ci >= plugin_class_count) return NULL;
    if (ii < 0 || ii >= plugin_classes[ci].interface_count) return NULL;
    return plugin_classes[ci].interface_fqns[ii];
}
int oxphp_bridge_get_class_property_count(int i) {
    if (i < 0 || i >= plugin_class_count) return 0;
    return plugin_classes[i].property_count;
}
const char *oxphp_bridge_get_class_property_name(int ci, int pi) {
    if (ci < 0 || ci >= plugin_class_count) return NULL;
    if (pi < 0 || pi >= plugin_classes[ci].property_count) return NULL;
    return plugin_classes[ci].properties[pi].name;
}
uint32_t oxphp_bridge_get_class_property_visibility(int ci, int pi) {
    if (ci < 0 || ci >= plugin_class_count) return 0;
    if (pi < 0 || pi >= plugin_classes[ci].property_count) return 0;
    return plugin_classes[ci].properties[pi].visibility;
}
uint32_t oxphp_bridge_get_class_property_modifiers(int ci, int pi) {
    if (ci < 0 || ci >= plugin_class_count) return 0;
    if (pi < 0 || pi >= plugin_classes[ci].property_count) return 0;
    return plugin_classes[ci].properties[pi].modifiers;
}
const char *oxphp_bridge_get_class_property_default(int ci, int pi) {
    if (ci < 0 || ci >= plugin_class_count) return NULL;
    if (pi < 0 || pi >= plugin_classes[ci].property_count) return NULL;
    return plugin_classes[ci].properties[pi].default_value;
}
int oxphp_bridge_get_class_constant_count(int i) {
    if (i < 0 || i >= plugin_class_count) return 0;
    return plugin_classes[i].constant_count;
}
const char *oxphp_bridge_get_class_constant_name(int ci, int ki) {
    if (ci < 0 || ci >= plugin_class_count) return NULL;
    if (ki < 0 || ki >= plugin_classes[ci].constant_count) return NULL;
    return plugin_classes[ci].constants[ki].name;
}
uint32_t oxphp_bridge_get_class_constant_visibility(int ci, int ki) {
    if (ci < 0 || ci >= plugin_class_count) return 0;
    if (ki < 0 || ki >= plugin_classes[ci].constant_count) return 0;
    return plugin_classes[ci].constants[ki].visibility;
}
const char *oxphp_bridge_get_class_constant_value(int ci, int ki) {
    if (ci < 0 || ci >= plugin_class_count) return NULL;
    if (ki < 0 || ki >= plugin_classes[ci].constant_count) return NULL;
    return plugin_classes[ci].constants[ki].value;
}
int oxphp_bridge_get_class_method_count(int i) {
    if (i < 0 || i >= plugin_class_count) return 0;
    return plugin_classes[i].method_count;
}
const char *oxphp_bridge_get_class_method_name(int ci, int mi) {
    if (ci < 0 || ci >= plugin_class_count) return NULL;
    if (mi < 0 || mi >= plugin_classes[ci].method_count) return NULL;
    return plugin_classes[ci].methods[mi].name;
}
uint32_t oxphp_bridge_get_class_method_visibility(int ci, int mi) {
    if (ci < 0 || ci >= plugin_class_count) return 0;
    if (mi < 0 || mi >= plugin_classes[ci].method_count) return 0;
    return plugin_classes[ci].methods[mi].visibility;
}
uint32_t oxphp_bridge_get_class_method_flags(int ci, int mi) {
    if (ci < 0 || ci >= plugin_class_count) return 0;
    if (mi < 0 || mi >= plugin_classes[ci].method_count) return 0;
    return plugin_classes[ci].methods[mi].flags;
}
int oxphp_bridge_get_class_method_required(int ci, int mi) {
    if (ci < 0 || ci >= plugin_class_count) return 0;
    if (mi < 0 || mi >= plugin_classes[ci].method_count) return 0;
    return plugin_classes[ci].methods[mi].required_params;
}
int oxphp_bridge_get_class_method_total(int ci, int mi) {
    if (ci < 0 || ci >= plugin_class_count) return 0;
    if (mi < 0 || mi >= plugin_classes[ci].method_count) return 0;
    return plugin_classes[ci].methods[mi].total_params;
}
int oxphp_bridge_get_class_method_is_variadic(int ci, int mi) {
    if (ci < 0 || ci >= plugin_class_count) return 0;
    if (mi < 0 || mi >= plugin_classes[ci].method_count) return 0;
    return plugin_classes[ci].methods[mi].is_variadic;
}
int oxphp_bridge_get_class_method_return_type(int ci, int mi) {
    if (ci < 0 || ci >= plugin_class_count) return 0;
    if (mi < 0 || mi >= plugin_classes[ci].method_count) return 0;
    return plugin_classes[ci].methods[mi].return_type;
}
int oxphp_bridge_get_class_method_return_nullable(int ci, int mi) {
    if (ci < 0 || ci >= plugin_class_count) return 0;
    if (mi < 0 || mi >= plugin_classes[ci].method_count) return 0;
    return plugin_classes[ci].methods[mi].return_nullable;
}
const char *oxphp_bridge_get_class_method_param_name(int ci, int mi, int pi) {
    if (ci < 0 || ci >= plugin_class_count) return NULL;
    if (mi < 0 || mi >= plugin_classes[ci].method_count) return NULL;
    oxphp_class_method_t *m = &plugin_classes[ci].methods[mi];
    if (pi < 0 || pi >= m->total_params || !m->param_names) return NULL;
    return m->param_names[pi];
}
int oxphp_bridge_get_class_method_param_type(int ci, int mi, int pi) {
    if (ci < 0 || ci >= plugin_class_count) return 0;
    if (mi < 0 || mi >= plugin_classes[ci].method_count) return 0;
    oxphp_class_method_t *m = &plugin_classes[ci].methods[mi];
    if (pi < 0 || pi >= m->total_params || !m->param_types) return 0;
    return m->param_types[pi];
}
int oxphp_bridge_get_class_method_param_optional(int ci, int mi, int pi) {
    if (ci < 0 || ci >= plugin_class_count) return 0;
    if (mi < 0 || mi >= plugin_classes[ci].method_count) return 0;
    oxphp_class_method_t *m = &plugin_classes[ci].methods[mi];
    if (pi < 0 || pi >= m->total_params || !m->param_optional) return 0;
    return m->param_optional[pi];
}
const char *oxphp_bridge_get_class_method_param_default(int ci, int mi, int pi) {
    if (ci < 0 || ci >= plugin_class_count) return NULL;
    if (mi < 0 || mi >= plugin_classes[ci].method_count) return NULL;
    oxphp_class_method_t *m = &plugin_classes[ci].methods[mi];
    if (pi < 0 || pi >= m->total_params || !m->param_defaults) return NULL;
    return m->param_defaults[pi];
}

/* ═══════════════════════════════════════════════════════════
 *  Plugin Interface Registry
 * ═══════════════════════════════════════════════════════════ */

typedef struct {
    char *name;
    uint32_t flags;
    int required_params;
    int total_params;
    int is_variadic;
    int return_type;
    int return_nullable;
    char **param_names;
    int *param_types;
    int *param_optional;
    char **param_defaults;
} oxphp_iface_method_t;

typedef struct {
    char *name;
    uint32_t visibility;
    char *value;
} oxphp_iface_constant_t;

typedef struct {
    char *fqn;
    char *parent_fqn;   /* NULL if no parent */

    oxphp_iface_method_t *methods;
    int method_count;
    int method_capacity;

    oxphp_iface_constant_t *constants;
    int constant_count;
    int constant_capacity;
} oxphp_plugin_iface_entry_t;

static oxphp_plugin_iface_entry_t *plugin_interfaces = NULL;
static int plugin_interface_count = 0;
static int plugin_interface_capacity = 0;

int oxphp_bridge_register_interface(const char *fqn, const char *parent_fqn) {
    if (!fqn) return -1;
    if (plugin_interface_count >= plugin_interface_capacity) {
        int new_cap = plugin_interface_capacity == 0 ? 8 : plugin_interface_capacity * 2;
        oxphp_plugin_iface_entry_t *new_arr = realloc(plugin_interfaces, new_cap * sizeof(*plugin_interfaces));
        if (!new_arr) return -1;
        plugin_interfaces = new_arr;
        plugin_interface_capacity = new_cap;
    }
    int idx = plugin_interface_count++;
    oxphp_plugin_iface_entry_t *e = &plugin_interfaces[idx];
    memset(e, 0, sizeof(*e));
    e->fqn = strdup(fqn);
    e->parent_fqn = parent_fqn ? strdup(parent_fqn) : NULL;
    return idx;
}

void oxphp_bridge_interface_add_method(int h, const char *name,
    uint32_t flags, int required_params, int total_params, int is_variadic,
    int return_type, int return_nullable,
    const char * const *param_names,
    const int *param_types,
    const int *param_optional,
    const char * const *param_defaults)
{
    if (h < 0 || h >= plugin_interface_count || !name) return;
    oxphp_plugin_iface_entry_t *e = &plugin_interfaces[h];
    if (e->method_count >= e->method_capacity) {
        int new_cap = e->method_capacity == 0 ? 4 : e->method_capacity * 2;
        oxphp_iface_method_t *new_arr = realloc(e->methods, new_cap * sizeof(*e->methods));
        if (!new_arr) return;
        e->methods = new_arr;
        e->method_capacity = new_cap;
    }
    oxphp_iface_method_t *m = &e->methods[e->method_count++];
    memset(m, 0, sizeof(*m));
    m->name = strdup(name);
    m->flags = flags;
    m->required_params = required_params;
    m->total_params = total_params;
    m->is_variadic = is_variadic;
    m->return_type = return_type;
    m->return_nullable = return_nullable;
    if (total_params > 0) {
        m->param_names = calloc(total_params, sizeof(char *));
        m->param_types = calloc(total_params, sizeof(int));
        m->param_optional = calloc(total_params, sizeof(int));
        m->param_defaults = calloc(total_params, sizeof(char *));
        if (m->param_names && m->param_types && m->param_optional && m->param_defaults) {
            for (int i = 0; i < total_params; i++) {
                const char *pn = (param_names && param_names[i]) ? param_names[i] : "";
                m->param_names[i] = strdup(pn);
                m->param_types[i] = param_types ? param_types[i] : 0;
                m->param_optional[i] = param_optional ? param_optional[i] : 0;
                const char *pd = param_defaults ? param_defaults[i] : NULL;
                m->param_defaults[i] = pd ? strdup(pd) : NULL;
            }
        }
    }
}

void oxphp_bridge_interface_add_constant(int h, const char *name,
    uint32_t visibility, const char *value)
{
    if (h < 0 || h >= plugin_interface_count || !name || !value) return;
    oxphp_plugin_iface_entry_t *e = &plugin_interfaces[h];
    if (e->constant_count >= e->constant_capacity) {
        int new_cap = e->constant_capacity == 0 ? 4 : e->constant_capacity * 2;
        oxphp_iface_constant_t *new_arr = realloc(e->constants, new_cap * sizeof(*e->constants));
        if (!new_arr) return;
        e->constants = new_arr;
        e->constant_capacity = new_cap;
    }
    oxphp_iface_constant_t *c = &e->constants[e->constant_count++];
    c->name = strdup(name);
    c->visibility = visibility;
    c->value = strdup(value);
}

int oxphp_bridge_get_plugin_interface_count(void) { return plugin_interface_count; }

const char *oxphp_bridge_get_interface_fqn(int i) {
    if (i < 0 || i >= plugin_interface_count) return NULL;
    return plugin_interfaces[i].fqn;
}
const char *oxphp_bridge_get_interface_parent(int i) {
    if (i < 0 || i >= plugin_interface_count) return NULL;
    return plugin_interfaces[i].parent_fqn;
}
int oxphp_bridge_get_interface_method_count(int i) {
    if (i < 0 || i >= plugin_interface_count) return 0;
    return plugin_interfaces[i].method_count;
}
const char *oxphp_bridge_get_interface_method_name(int ii, int mi) {
    if (ii < 0 || ii >= plugin_interface_count) return NULL;
    if (mi < 0 || mi >= plugin_interfaces[ii].method_count) return NULL;
    return plugin_interfaces[ii].methods[mi].name;
}
uint32_t oxphp_bridge_get_interface_method_flags(int ii, int mi) {
    if (ii < 0 || ii >= plugin_interface_count) return 0;
    if (mi < 0 || mi >= plugin_interfaces[ii].method_count) return 0;
    return plugin_interfaces[ii].methods[mi].flags;
}
int oxphp_bridge_get_interface_method_required(int ii, int mi) {
    if (ii < 0 || ii >= plugin_interface_count) return 0;
    if (mi < 0 || mi >= plugin_interfaces[ii].method_count) return 0;
    return plugin_interfaces[ii].methods[mi].required_params;
}
int oxphp_bridge_get_interface_method_total(int ii, int mi) {
    if (ii < 0 || ii >= plugin_interface_count) return 0;
    if (mi < 0 || mi >= plugin_interfaces[ii].method_count) return 0;
    return plugin_interfaces[ii].methods[mi].total_params;
}
int oxphp_bridge_get_interface_method_is_variadic(int ii, int mi) {
    if (ii < 0 || ii >= plugin_interface_count) return 0;
    if (mi < 0 || mi >= plugin_interfaces[ii].method_count) return 0;
    return plugin_interfaces[ii].methods[mi].is_variadic;
}
int oxphp_bridge_get_interface_method_return_type(int ii, int mi) {
    if (ii < 0 || ii >= plugin_interface_count) return 0;
    if (mi < 0 || mi >= plugin_interfaces[ii].method_count) return 0;
    return plugin_interfaces[ii].methods[mi].return_type;
}
int oxphp_bridge_get_interface_method_return_nullable(int ii, int mi) {
    if (ii < 0 || ii >= plugin_interface_count) return 0;
    if (mi < 0 || mi >= plugin_interfaces[ii].method_count) return 0;
    return plugin_interfaces[ii].methods[mi].return_nullable;
}
const char *oxphp_bridge_get_interface_method_param_name(int ii, int mi, int pi) {
    if (ii < 0 || ii >= plugin_interface_count) return NULL;
    if (mi < 0 || mi >= plugin_interfaces[ii].method_count) return NULL;
    oxphp_iface_method_t *m = &plugin_interfaces[ii].methods[mi];
    if (pi < 0 || pi >= m->total_params || !m->param_names) return NULL;
    return m->param_names[pi];
}
int oxphp_bridge_get_interface_method_param_type(int ii, int mi, int pi) {
    if (ii < 0 || ii >= plugin_interface_count) return 0;
    if (mi < 0 || mi >= plugin_interfaces[ii].method_count) return 0;
    oxphp_iface_method_t *m = &plugin_interfaces[ii].methods[mi];
    if (pi < 0 || pi >= m->total_params || !m->param_types) return 0;
    return m->param_types[pi];
}
int oxphp_bridge_get_interface_method_param_optional(int ii, int mi, int pi) {
    if (ii < 0 || ii >= plugin_interface_count) return 0;
    if (mi < 0 || mi >= plugin_interfaces[ii].method_count) return 0;
    oxphp_iface_method_t *m = &plugin_interfaces[ii].methods[mi];
    if (pi < 0 || pi >= m->total_params || !m->param_optional) return 0;
    return m->param_optional[pi];
}
const char *oxphp_bridge_get_interface_method_param_default(int ii, int mi, int pi) {
    if (ii < 0 || ii >= plugin_interface_count) return NULL;
    if (mi < 0 || mi >= plugin_interfaces[ii].method_count) return NULL;
    oxphp_iface_method_t *m = &plugin_interfaces[ii].methods[mi];
    if (pi < 0 || pi >= m->total_params || !m->param_defaults) return NULL;
    return m->param_defaults[pi];
}
int oxphp_bridge_get_interface_constant_count(int i) {
    if (i < 0 || i >= plugin_interface_count) return 0;
    return plugin_interfaces[i].constant_count;
}
const char *oxphp_bridge_get_interface_constant_name(int ii, int ki) {
    if (ii < 0 || ii >= plugin_interface_count) return NULL;
    if (ki < 0 || ki >= plugin_interfaces[ii].constant_count) return NULL;
    return plugin_interfaces[ii].constants[ki].name;
}
uint32_t oxphp_bridge_get_interface_constant_visibility(int ii, int ki) {
    if (ii < 0 || ii >= plugin_interface_count) return 0;
    if (ki < 0 || ki >= plugin_interfaces[ii].constant_count) return 0;
    return plugin_interfaces[ii].constants[ki].visibility;
}
const char *oxphp_bridge_get_interface_constant_value(int ii, int ki) {
    if (ii < 0 || ii >= plugin_interface_count) return NULL;
    if (ki < 0 || ki >= plugin_interfaces[ii].constant_count) return NULL;
    return plugin_interfaces[ii].constants[ki].value;
}

/* ═══════════════════════════════════════════════════════════
 *  Plugin Enum Registry
 * ═══════════════════════════════════════════════════════════ */

typedef struct {
    char *name;
    char *value;    /* NULL for unit enums */
} oxphp_enum_case_t;

typedef struct {
    char *name;
    uint32_t flags;
    int required_params;
    int total_params;
    int is_variadic;
    int return_type;
    int return_nullable;
    char **param_names;
    int *param_types;
    int *param_optional;
    char **param_defaults;
} oxphp_enum_method_t;

typedef struct {
    char *fqn;
    int backing_type;   /* 0=unit, 4=IS_LONG, 6=IS_STRING */

    char **interface_fqns;
    int interface_count;
    int interface_capacity;

    oxphp_enum_case_t *cases;
    int case_count;
    int case_capacity;

    oxphp_enum_method_t *methods;
    int method_count;
    int method_capacity;
} oxphp_plugin_enum_entry_t;

static oxphp_plugin_enum_entry_t *plugin_enums = NULL;
static int plugin_enum_count = 0;
static int plugin_enum_capacity = 0;

int oxphp_bridge_register_enum(const char *fqn, int backing_type) {
    if (!fqn) return -1;
    if (plugin_enum_count >= plugin_enum_capacity) {
        int new_cap = plugin_enum_capacity == 0 ? 4 : plugin_enum_capacity * 2;
        oxphp_plugin_enum_entry_t *new_arr = realloc(plugin_enums, new_cap * sizeof(*plugin_enums));
        if (!new_arr) return -1;
        plugin_enums = new_arr;
        plugin_enum_capacity = new_cap;
    }
    int idx = plugin_enum_count++;
    oxphp_plugin_enum_entry_t *e = &plugin_enums[idx];
    memset(e, 0, sizeof(*e));
    e->fqn = strdup(fqn);
    e->backing_type = backing_type;
    return idx;
}

void oxphp_bridge_enum_implements(int h, const char *interface_fqn) {
    if (h < 0 || h >= plugin_enum_count || !interface_fqn) return;
    oxphp_plugin_enum_entry_t *e = &plugin_enums[h];
    if (e->interface_count >= e->interface_capacity) {
        int new_cap = e->interface_capacity == 0 ? 4 : e->interface_capacity * 2;
        char **new_arr = realloc(e->interface_fqns, new_cap * sizeof(char*));
        if (!new_arr) return;
        e->interface_fqns = new_arr;
        e->interface_capacity = new_cap;
    }
    e->interface_fqns[e->interface_count++] = strdup(interface_fqn);
}

void oxphp_bridge_enum_add_case(int h, const char *name, const char *value) {
    if (h < 0 || h >= plugin_enum_count || !name) return;
    oxphp_plugin_enum_entry_t *e = &plugin_enums[h];
    if (e->case_count >= e->case_capacity) {
        int new_cap = e->case_capacity == 0 ? 8 : e->case_capacity * 2;
        oxphp_enum_case_t *new_arr = realloc(e->cases, new_cap * sizeof(*e->cases));
        if (!new_arr) return;
        e->cases = new_arr;
        e->case_capacity = new_cap;
    }
    oxphp_enum_case_t *c = &e->cases[e->case_count++];
    c->name = strdup(name);
    c->value = value ? strdup(value) : NULL;
}

void oxphp_bridge_enum_add_method(int h, const char *name,
    uint32_t flags, int required_params, int total_params, int is_variadic,
    int return_type, int return_nullable,
    const char * const *param_names,
    const int *param_types,
    const int *param_optional,
    const char * const *param_defaults)
{
    if (h < 0 || h >= plugin_enum_count || !name) return;
    oxphp_plugin_enum_entry_t *e = &plugin_enums[h];
    if (e->method_count >= e->method_capacity) {
        int new_cap = e->method_capacity == 0 ? 4 : e->method_capacity * 2;
        oxphp_enum_method_t *new_arr = realloc(e->methods, new_cap * sizeof(*e->methods));
        if (!new_arr) return;
        e->methods = new_arr;
        e->method_capacity = new_cap;
    }
    oxphp_enum_method_t *m = &e->methods[e->method_count++];
    memset(m, 0, sizeof(*m));
    m->name = strdup(name);
    m->flags = flags;
    m->required_params = required_params;
    m->total_params = total_params;
    m->is_variadic = is_variadic;
    m->return_type = return_type;
    m->return_nullable = return_nullable;
    if (total_params > 0) {
        m->param_names = calloc(total_params, sizeof(char *));
        m->param_types = calloc(total_params, sizeof(int));
        m->param_optional = calloc(total_params, sizeof(int));
        m->param_defaults = calloc(total_params, sizeof(char *));
        if (m->param_names && m->param_types && m->param_optional && m->param_defaults) {
            for (int i = 0; i < total_params; i++) {
                const char *pn = (param_names && param_names[i]) ? param_names[i] : "";
                m->param_names[i] = strdup(pn);
                m->param_types[i] = param_types ? param_types[i] : 0;
                m->param_optional[i] = param_optional ? param_optional[i] : 0;
                const char *pd = param_defaults ? param_defaults[i] : NULL;
                m->param_defaults[i] = pd ? strdup(pd) : NULL;
            }
        }
    }
}

int oxphp_bridge_get_plugin_enum_count(void) { return plugin_enum_count; }

const char *oxphp_bridge_get_enum_fqn(int i) {
    if (i < 0 || i >= plugin_enum_count) return NULL;
    return plugin_enums[i].fqn;
}
int oxphp_bridge_get_enum_backing_type(int i) {
    if (i < 0 || i >= plugin_enum_count) return 0;
    return plugin_enums[i].backing_type;
}
int oxphp_bridge_get_enum_interface_count(int i) {
    if (i < 0 || i >= plugin_enum_count) return 0;
    return plugin_enums[i].interface_count;
}
const char *oxphp_bridge_get_enum_interface_fqn(int ei, int ii) {
    if (ei < 0 || ei >= plugin_enum_count) return NULL;
    if (ii < 0 || ii >= plugin_enums[ei].interface_count) return NULL;
    return plugin_enums[ei].interface_fqns[ii];
}
int oxphp_bridge_get_enum_case_count(int i) {
    if (i < 0 || i >= plugin_enum_count) return 0;
    return plugin_enums[i].case_count;
}
const char *oxphp_bridge_get_enum_case_name(int ei, int ci) {
    if (ei < 0 || ei >= plugin_enum_count) return NULL;
    if (ci < 0 || ci >= plugin_enums[ei].case_count) return NULL;
    return plugin_enums[ei].cases[ci].name;
}
const char *oxphp_bridge_get_enum_case_value(int ei, int ci) {
    if (ei < 0 || ei >= plugin_enum_count) return NULL;
    if (ci < 0 || ci >= plugin_enums[ei].case_count) return NULL;
    return plugin_enums[ei].cases[ci].value;
}
int oxphp_bridge_get_enum_method_count(int i) {
    if (i < 0 || i >= plugin_enum_count) return 0;
    return plugin_enums[i].method_count;
}
const char *oxphp_bridge_get_enum_method_name(int ei, int mi) {
    if (ei < 0 || ei >= plugin_enum_count) return NULL;
    if (mi < 0 || mi >= plugin_enums[ei].method_count) return NULL;
    return plugin_enums[ei].methods[mi].name;
}
uint32_t oxphp_bridge_get_enum_method_flags(int ei, int mi) {
    if (ei < 0 || ei >= plugin_enum_count) return 0;
    if (mi < 0 || mi >= plugin_enums[ei].method_count) return 0;
    return plugin_enums[ei].methods[mi].flags;
}
int oxphp_bridge_get_enum_method_required(int ei, int mi) {
    if (ei < 0 || ei >= plugin_enum_count) return 0;
    if (mi < 0 || mi >= plugin_enums[ei].method_count) return 0;
    return plugin_enums[ei].methods[mi].required_params;
}
int oxphp_bridge_get_enum_method_total(int ei, int mi) {
    if (ei < 0 || ei >= plugin_enum_count) return 0;
    if (mi < 0 || mi >= plugin_enums[ei].method_count) return 0;
    return plugin_enums[ei].methods[mi].total_params;
}
int oxphp_bridge_get_enum_method_is_variadic(int ei, int mi) {
    if (ei < 0 || ei >= plugin_enum_count) return 0;
    if (mi < 0 || mi >= plugin_enums[ei].method_count) return 0;
    return plugin_enums[ei].methods[mi].is_variadic;
}
int oxphp_bridge_get_enum_method_return_type(int ei, int mi) {
    if (ei < 0 || ei >= plugin_enum_count) return 0;
    if (mi < 0 || mi >= plugin_enums[ei].method_count) return 0;
    return plugin_enums[ei].methods[mi].return_type;
}
int oxphp_bridge_get_enum_method_return_nullable(int ei, int mi) {
    if (ei < 0 || ei >= plugin_enum_count) return 0;
    if (mi < 0 || mi >= plugin_enums[ei].method_count) return 0;
    return plugin_enums[ei].methods[mi].return_nullable;
}
const char *oxphp_bridge_get_enum_method_param_name(int ei, int mi, int pi) {
    if (ei < 0 || ei >= plugin_enum_count) return NULL;
    if (mi < 0 || mi >= plugin_enums[ei].method_count) return NULL;
    oxphp_enum_method_t *m = &plugin_enums[ei].methods[mi];
    if (pi < 0 || pi >= m->total_params || !m->param_names) return NULL;
    return m->param_names[pi];
}
int oxphp_bridge_get_enum_method_param_type(int ei, int mi, int pi) {
    if (ei < 0 || ei >= plugin_enum_count) return 0;
    if (mi < 0 || mi >= plugin_enums[ei].method_count) return 0;
    oxphp_enum_method_t *m = &plugin_enums[ei].methods[mi];
    if (pi < 0 || pi >= m->total_params || !m->param_types) return 0;
    return m->param_types[pi];
}
int oxphp_bridge_get_enum_method_param_optional(int ei, int mi, int pi) {
    if (ei < 0 || ei >= plugin_enum_count) return 0;
    if (mi < 0 || mi >= plugin_enums[ei].method_count) return 0;
    oxphp_enum_method_t *m = &plugin_enums[ei].methods[mi];
    if (pi < 0 || pi >= m->total_params || !m->param_optional) return 0;
    return m->param_optional[pi];
}
const char *oxphp_bridge_get_enum_method_param_default(int ei, int mi, int pi) {
    if (ei < 0 || ei >= plugin_enum_count) return NULL;
    if (mi < 0 || mi >= plugin_enums[ei].method_count) return NULL;
    oxphp_enum_method_t *m = &plugin_enums[ei].methods[mi];
    if (pi < 0 || pi >= m->total_params || !m->param_defaults) return NULL;
    return m->param_defaults[pi];
}

/* ═══════════════════════════════════════════════════════════
 *  Plugin Attribute Registry
 * ═══════════════════════════════════════════════════════════ */

typedef struct {
    char *name;
    int type_info;
    int is_required;
    char *default_value;    /* NULL if none */
} oxphp_attr_param_t;

typedef struct {
    char *name;
    int type_info;
    uint32_t visibility;
} oxphp_attr_property_t;

typedef struct {
    char *fqn;
    uint32_t targets;
    int is_repeatable;

    oxphp_attr_param_t *params;
    int param_count;
    int param_capacity;

    oxphp_attr_property_t *properties;
    int property_count;
    int property_capacity;
} oxphp_plugin_attr_entry_t;

static oxphp_plugin_attr_entry_t *plugin_attributes = NULL;
static int plugin_attribute_count = 0;
static int plugin_attribute_capacity = 0;

int oxphp_bridge_register_attribute(const char *fqn, uint32_t targets, int is_repeatable) {
    if (!fqn) return -1;
    if (plugin_attribute_count >= plugin_attribute_capacity) {
        int new_cap = plugin_attribute_capacity == 0 ? 4 : plugin_attribute_capacity * 2;
        oxphp_plugin_attr_entry_t *new_arr = realloc(plugin_attributes, new_cap * sizeof(*plugin_attributes));
        if (!new_arr) return -1;
        plugin_attributes = new_arr;
        plugin_attribute_capacity = new_cap;
    }
    int idx = plugin_attribute_count++;
    oxphp_plugin_attr_entry_t *e = &plugin_attributes[idx];
    memset(e, 0, sizeof(*e));
    e->fqn = strdup(fqn);
    e->targets = targets;
    e->is_repeatable = is_repeatable;
    return idx;
}

void oxphp_bridge_attribute_add_param(int h, const char *name,
    int type_info, int is_required, const char *default_value)
{
    if (h < 0 || h >= plugin_attribute_count || !name) return;
    oxphp_plugin_attr_entry_t *e = &plugin_attributes[h];
    if (e->param_count >= e->param_capacity) {
        int new_cap = e->param_capacity == 0 ? 4 : e->param_capacity * 2;
        oxphp_attr_param_t *new_arr = realloc(e->params, new_cap * sizeof(*e->params));
        if (!new_arr) return;
        e->params = new_arr;
        e->param_capacity = new_cap;
    }
    oxphp_attr_param_t *p = &e->params[e->param_count++];
    p->name = strdup(name);
    p->type_info = type_info;
    p->is_required = is_required;
    p->default_value = default_value ? strdup(default_value) : NULL;
}

void oxphp_bridge_attribute_add_property(int h, const char *name,
    int type_info, uint32_t visibility)
{
    if (h < 0 || h >= plugin_attribute_count || !name) return;
    oxphp_plugin_attr_entry_t *e = &plugin_attributes[h];
    if (e->property_count >= e->property_capacity) {
        int new_cap = e->property_capacity == 0 ? 4 : e->property_capacity * 2;
        oxphp_attr_property_t *new_arr = realloc(e->properties, new_cap * sizeof(*e->properties));
        if (!new_arr) return;
        e->properties = new_arr;
        e->property_capacity = new_cap;
    }
    oxphp_attr_property_t *p = &e->properties[e->property_count++];
    p->name = strdup(name);
    p->type_info = type_info;
    p->visibility = visibility;
}

int oxphp_bridge_get_plugin_attribute_count(void) { return plugin_attribute_count; }

const char *oxphp_bridge_get_attribute_fqn(int i) {
    if (i < 0 || i >= plugin_attribute_count) return NULL;
    return plugin_attributes[i].fqn;
}
uint32_t oxphp_bridge_get_attribute_targets(int i) {
    if (i < 0 || i >= plugin_attribute_count) return 0;
    return plugin_attributes[i].targets;
}
int oxphp_bridge_get_attribute_is_repeatable(int i) {
    if (i < 0 || i >= plugin_attribute_count) return 0;
    return plugin_attributes[i].is_repeatable;
}
int oxphp_bridge_get_attribute_param_count(int i) {
    if (i < 0 || i >= plugin_attribute_count) return 0;
    return plugin_attributes[i].param_count;
}
const char *oxphp_bridge_get_attribute_param_name(int ai, int pi) {
    if (ai < 0 || ai >= plugin_attribute_count) return NULL;
    if (pi < 0 || pi >= plugin_attributes[ai].param_count) return NULL;
    return plugin_attributes[ai].params[pi].name;
}
int oxphp_bridge_get_attribute_param_is_required(int ai, int pi) {
    if (ai < 0 || ai >= plugin_attribute_count) return 0;
    if (pi < 0 || pi >= plugin_attributes[ai].param_count) return 0;
    return plugin_attributes[ai].params[pi].is_required;
}
const char *oxphp_bridge_get_attribute_param_default(int ai, int pi) {
    if (ai < 0 || ai >= plugin_attribute_count) return NULL;
    if (pi < 0 || pi >= plugin_attributes[ai].param_count) return NULL;
    return plugin_attributes[ai].params[pi].default_value;
}
int oxphp_bridge_get_attribute_property_count(int i) {
    if (i < 0 || i >= plugin_attribute_count) return 0;
    return plugin_attributes[i].property_count;
}
const char *oxphp_bridge_get_attribute_property_name(int ai, int pi) {
    if (ai < 0 || ai >= plugin_attribute_count) return NULL;
    if (pi < 0 || pi >= plugin_attributes[ai].property_count) return NULL;
    return plugin_attributes[ai].properties[pi].name;
}
uint32_t oxphp_bridge_get_attribute_property_visibility(int ai, int pi) {
    if (ai < 0 || ai >= plugin_attribute_count) return 0;
    if (pi < 0 || pi >= plugin_attributes[ai].property_count) return 0;
    return plugin_attributes[ai].properties[pi].visibility;
}

/* ═══════════════════════════════════════════════════════════
 *  Plugin Function Registry (new builder-based)
 * ═══════════════════════════════════════════════════════════ */

typedef struct {
    char *fqn;
    int required_params;
    int total_params;
    int is_variadic;
    int return_type;
    int return_nullable;
    char **param_names;
    int *param_types;
    int *param_optional;
    char **param_defaults;
} oxphp_plugin_func_entry_t;

static oxphp_plugin_func_entry_t *plugin_builder_functions = NULL;
static int plugin_builder_function_count = 0;
static int plugin_builder_function_capacity = 0;

int oxphp_bridge_register_plugin_function(const char *fqn, int required_params,
    int total_params, int is_variadic, int return_type, int return_nullable,
    const char * const *param_names,
    const int *param_types,
    const int *param_optional,
    const char * const *param_defaults)
{
    if (!fqn) return -1;
    if (plugin_builder_function_count >= plugin_builder_function_capacity) {
        int new_cap = plugin_builder_function_capacity == 0 ? 16 : plugin_builder_function_capacity * 2;
        oxphp_plugin_func_entry_t *new_arr = realloc(plugin_builder_functions, new_cap * sizeof(*plugin_builder_functions));
        if (!new_arr) return -1;
        plugin_builder_functions = new_arr;
        plugin_builder_function_capacity = new_cap;
    }
    int idx = plugin_builder_function_count++;
    oxphp_plugin_func_entry_t *e = &plugin_builder_functions[idx];
    memset(e, 0, sizeof(*e));
    e->fqn = strdup(fqn);
    e->required_params = required_params;
    e->total_params = total_params;
    e->is_variadic = is_variadic;
    e->return_type = return_type;
    e->return_nullable = return_nullable;
    if (total_params > 0) {
        e->param_names = calloc(total_params, sizeof(char *));
        e->param_types = calloc(total_params, sizeof(int));
        e->param_optional = calloc(total_params, sizeof(int));
        e->param_defaults = calloc(total_params, sizeof(char *));
        if (e->param_names && e->param_types && e->param_optional && e->param_defaults) {
            for (int i = 0; i < total_params; i++) {
                const char *pn = (param_names && param_names[i]) ? param_names[i] : "";
                e->param_names[i] = strdup(pn);
                e->param_types[i] = param_types ? param_types[i] : 0;
                e->param_optional[i] = param_optional ? param_optional[i] : 0;
                const char *pd = param_defaults ? param_defaults[i] : NULL;
                e->param_defaults[i] = pd ? strdup(pd) : NULL;
            }
        }
    }
    return idx;
}

int oxphp_bridge_get_plugin_function_count(void) { return plugin_builder_function_count; }

const char *oxphp_bridge_get_plugin_function_fqn(int i) {
    if (i < 0 || i >= plugin_builder_function_count) return NULL;
    return plugin_builder_functions[i].fqn;
}
int oxphp_bridge_get_plugin_function_required(int i) {
    if (i < 0 || i >= plugin_builder_function_count) return 0;
    return plugin_builder_functions[i].required_params;
}
int oxphp_bridge_get_plugin_function_total(int i) {
    if (i < 0 || i >= plugin_builder_function_count) return 0;
    return plugin_builder_functions[i].total_params;
}
int oxphp_bridge_get_plugin_function_is_variadic(int i) {
    if (i < 0 || i >= plugin_builder_function_count) return 0;
    return plugin_builder_functions[i].is_variadic;
}
int oxphp_bridge_get_plugin_function_return_type(int i) {
    if (i < 0 || i >= plugin_builder_function_count) return 0;
    return plugin_builder_functions[i].return_type;
}
int oxphp_bridge_get_plugin_function_return_nullable(int i) {
    if (i < 0 || i >= plugin_builder_function_count) return 0;
    return plugin_builder_functions[i].return_nullable;
}
const char *oxphp_bridge_get_plugin_function_param_name(int i, int pi) {
    if (i < 0 || i >= plugin_builder_function_count) return NULL;
    oxphp_plugin_func_entry_t *e = &plugin_builder_functions[i];
    if (pi < 0 || pi >= e->total_params || !e->param_names) return NULL;
    return e->param_names[pi];
}
int oxphp_bridge_get_plugin_function_param_type(int i, int pi) {
    if (i < 0 || i >= plugin_builder_function_count) return 0;
    oxphp_plugin_func_entry_t *e = &plugin_builder_functions[i];
    if (pi < 0 || pi >= e->total_params || !e->param_types) return 0;
    return e->param_types[pi];
}
int oxphp_bridge_get_plugin_function_param_optional(int i, int pi) {
    if (i < 0 || i >= plugin_builder_function_count) return 0;
    oxphp_plugin_func_entry_t *e = &plugin_builder_functions[i];
    if (pi < 0 || pi >= e->total_params || !e->param_optional) return 0;
    return e->param_optional[pi];
}
const char *oxphp_bridge_get_plugin_function_param_default(int i, int pi) {
    if (i < 0 || i >= plugin_builder_function_count) return NULL;
    oxphp_plugin_func_entry_t *e = &plugin_builder_functions[i];
    if (pi < 0 || pi >= e->total_params || !e->param_defaults) return NULL;
    return e->param_defaults[pi];
}

/* ═══════════════════════════════════════════════════════════
 *  Method Dispatch + Storage Callbacks
 * ═══════════════════════════════════════════════════════════ */

static oxphp_method_dispatch_fn_t method_dispatch_fn = NULL;

void oxphp_bridge_set_method_dispatch(oxphp_method_dispatch_fn_t fn) { method_dispatch_fn = fn; }
oxphp_method_dispatch_fn_t oxphp_bridge_get_method_dispatch(void)    { return method_dispatch_fn; }

static oxphp_storage_create_fn_t storage_create_fn = NULL;
static oxphp_storage_drop_fn_t   storage_drop_fn   = NULL;
static oxphp_storage_clone_fn_t  storage_clone_fn  = NULL;

void oxphp_bridge_set_storage_callbacks(
    oxphp_storage_create_fn_t create_fn,
    oxphp_storage_drop_fn_t drop_fn,
    oxphp_storage_clone_fn_t clone_fn)
{
    storage_create_fn = create_fn;
    storage_drop_fn   = drop_fn;
    storage_clone_fn  = clone_fn;
}

oxphp_storage_create_fn_t oxphp_bridge_get_storage_create(void) { return storage_create_fn; }
oxphp_storage_drop_fn_t   oxphp_bridge_get_storage_drop(void)   { return storage_drop_fn; }
oxphp_storage_clone_fn_t  oxphp_bridge_get_storage_clone(void)  { return storage_clone_fn; }

/* ═══════════════════════════════════════════════════════════
 *  Native Bridge API — Zero-Serialization Value Access
 * ═══════════════════════════════════════════════════════════ */

#include "php.h"
#include "php_globals.h"
#include "SAPI.h"
#include "Zend/zend_API.h"
#include "Zend/zend_hash.h"
#include "Zend/zend_closures.h"
#include "Zend/zend_exceptions.h"
#include "Zend/zend_attributes.h"
#include "Zend/zend_execute.h"
#include "Zend/zend_interfaces.h"
#include "Zend/zend_enum.h"
#include "Zend/zend_weakrefs.h"

/* Custom object struct — defined here because it depends on zend_object from php.h.
 * oxphp_bridge.h declares this inside #ifdef PHP_H, but the header is included
 * before php.h, so PHP_H is not defined at that point.  Define it locally with
 * an include-guard so the two definitions don't conflict on compilers that allow
 * duplicate identical typedefs (C11 §6.7p3). */
#ifndef OXPHP_CUSTOM_OBJECT_DEFINED
#define OXPHP_CUSTOM_OBJECT_DEFINED
typedef struct {
    void       *rust_data;
    uint32_t    class_index;
    zend_object std;   /* MUST be last */
} oxphp_custom_object;

#define OXPHP_OBJ(zobj) \
    ((oxphp_custom_object *)((char *)(zobj) - offsetof(oxphp_custom_object, std)))
#endif /* OXPHP_CUSTOM_OBJECT_DEFINED */

/* Define thread-local TSRM cache for this compilation unit.
 * SG()/CG()/EG() macros expand to use TSRMLS_CACHE (_tsrm_ls_cache).
 * Each .so gets its own copy of this TLS variable.
 * Must call oxphp_bridge_tsrm_update() on each worker thread after ts_resource_ex(). */
#ifdef ZTS
TSRMLS_CACHE_DEFINE()
#endif

/* ── Type mapping (branchless lookup table) ── */

/* PHP IS_* constants → OXPHP_TYPE_* (max IS_* value is ~12, pad to 16). */
static const uint8_t ztype_to_oxphp[16] = {
    [IS_NULL]     = OXPHP_TYPE_NULL,
    [IS_FALSE]    = OXPHP_TYPE_FALSE,
    [IS_TRUE]     = OXPHP_TYPE_TRUE,
    [IS_LONG]     = OXPHP_TYPE_LONG,
    [IS_DOUBLE]   = OXPHP_TYPE_DOUBLE,
    [IS_STRING]   = OXPHP_TYPE_STRING,
    [IS_ARRAY]    = OXPHP_TYPE_ARRAY,
    [IS_OBJECT]   = OXPHP_TYPE_OBJECT,
    [IS_RESOURCE] = OXPHP_TYPE_RESOURCE,
    /* remaining slots default to 0 = OXPHP_TYPE_NULL */
};

static inline uint8_t type_to_oxphp(uint8_t ztype) {
    return (ztype < 16) ? ztype_to_oxphp[ztype] : OXPHP_TYPE_NULL;
}

uint8_t oxphp_val_type(void *zv) {
    return type_to_oxphp(Z_TYPE_P((zval*)zv));
}

uint8_t oxphp_val_arg_type(void *args, uint32_t idx) {
    return type_to_oxphp(Z_TYPE_P(((zval*)args) + idx));
}

/* ── Scalar reading from args[idx] ── */

int64_t oxphp_arg_long(void *args, uint32_t idx) {
    zval *z = ((zval*)args) + idx;
    return Z_TYPE_P(z) == IS_LONG ? Z_LVAL_P(z) : 0;
}

double oxphp_arg_double(void *args, uint32_t idx) {
    zval *z = ((zval*)args) + idx;
    if (Z_TYPE_P(z) == IS_DOUBLE) return Z_DVAL_P(z);
    if (Z_TYPE_P(z) == IS_LONG) return (double)Z_LVAL_P(z);
    return 0.0;
}

int oxphp_arg_bool(void *args, uint32_t idx) {
    zval *z = ((zval*)args) + idx;
    if (Z_TYPE_P(z) == IS_TRUE) return 1;
    if (Z_TYPE_P(z) == IS_FALSE) return 0;
    return zend_is_true(z);
}

const uint8_t *oxphp_arg_str(void *args, uint32_t idx, size_t *out_len) {
    zval *z = ((zval*)args) + idx;
    if (Z_TYPE_P(z) != IS_STRING) {
        *out_len = 0;
        return NULL;
    }
    *out_len = Z_STRLEN_P(z);
    return (const uint8_t*)Z_STRVAL_P(z);
}

int64_t oxphp_arg_enum_long(void *args, uint32_t idx) {
    zval *z = ((zval*)args) + idx;
    if (Z_TYPE_P(z) != IS_OBJECT) {
        return 0;
    }
    zend_object *obj = Z_OBJ_P(z);
    zend_class_entry *ce = obj->ce;
    if ((ce->ce_flags & ZEND_ACC_ENUM) == 0) {
        return 0;
    }
    if (ce->enum_backing_type != IS_LONG) {
        return 0;
    }
    zval *backing = zend_enum_fetch_case_value(obj);
    if (Z_TYPE_P(backing) != IS_LONG) {
        return 0;
    }
    return Z_LVAL_P(backing);
}

/* ── Array reading ── */

uint32_t oxphp_arg_array_count(void *args, uint32_t idx) {
    zval *z = ((zval*)args) + idx;
    if (Z_TYPE_P(z) != IS_ARRAY) return 0;
    return zend_hash_num_elements(Z_ARRVAL_P(z));
}

void *oxphp_arg_array(void *args, uint32_t idx) {
    zval *z = ((zval*)args) + idx;
    if (Z_TYPE_P(z) != IS_ARRAY) return NULL;
    return z;
}

/* ── Exception extraction ── */

/* Ceiling on the discard loop below. A destructor that throws is user code and
 * gets another turn; a pair of classes whose destructors throw each other frees
 * one object and allocates one per turn, so nothing bounds the loop by itself.
 * Mirrors OXPHP_EXCEPTION_DRAIN_LIMIT in ext/oxphp_fiber.h — the two cannot
 * share a header, because this file is a separate shared library. */
#define OXPHP_BRIDGE_EXCEPTION_DRAIN_LIMIT 16u

/* The exception the engine unwinds with for exit(), an overrun of memory_limit
 * or a fiber ended while suspended, rather than one a script threw. */
static bool oxphp_is_exit(const zend_object *ex) {
    return zend_is_unwind_exit(ex) || zend_is_graceful_exit(ex);
}

void oxphp_exception_capture(void *ex_v,
    const char **out_class, size_t *out_class_len,
    char **out_message, size_t *out_message_len,
    char **out_trace, size_t *out_trace_len)
{
    zend_object *ex = (zend_object *)ex_v;
    *out_class = NULL;
    *out_class_len = 0;
    *out_message = NULL;
    *out_message_len = 0;
    *out_trace = NULL;
    *out_trace_len = 0;

    /* UnwindExit and GracefulExit, which the engine unwinds with for exit() and
     * for a fiber ended while suspended, are not Throwables, and their classes
     * are never registered: the method table is left zeroed, not empty, so the method
     * lookup below would read through NULL.
     * SYNC: php-src/Zend/zend_exceptions.c zend_register_default_exception() */
    if (!instanceof_function(ex->ce, zend_ce_throwable)) return;

    /* Class name is length-delimited too: an anonymous class name is
     * "<parent>@anonymous\0<file>:<line>$<hash>" with an embedded NUL, so a
     * NUL-terminated read would collapse every anonymous class to the same
     * "<parent>@anonymous". Borrowed interned identifier, stable for the call. */
    *out_class = ZSTR_VAL(ex->ce->name);
    *out_class_len = ZSTR_LEN(ex->ce->name);

    /* message property: a plain read, safe with an exception pending (mirrors
     * the fiber-side capture). Copied into a malloc'd buffer (like the trace
     * below), so both out-strings are caller-owned and stable — the API hands
     * out no borrows into `ex` whose validity would depend on the object
     * outliving the call or $this->message not being reassigned. Length-
     * delimited: a message may hold binary/latin1 bytes or NULs. */
    zval rv;
    zval *msg = zend_read_property(ex->ce, ex, "message", sizeof("message") - 1, 1, &rv);
    if (msg && Z_TYPE_P(msg) == IS_STRING && Z_STRLEN_P(msg) > 0) {
        size_t mlen = Z_STRLEN_P(msg);
        char *mbuf = malloc(mlen);
        if (mbuf) {
            memcpy(mbuf, Z_STRVAL_P(msg), mlen);
            *out_message = mbuf;
            *out_message_len = mlen;
        }
    }

    /* getTraceAsString() dispatches a method; Zend refuses to call with an
     * exception in flight, so always save/clear/restore EG(exception) around it
     * (unconditionally — symmetric across paths, so a live exception is never
     * released instead of restored). The call re-enters the VM and allocates.
     * A spent max_execution_time ends it with a zend_bailout (longjmp), and so
     * does a spent memory_limit where no PHP frame is running. Where one is, the
     * engine reports the overrun at the call's entry or once it returns, as the
     * exception exit() raises, which is kept below.
     * SYNC: php-src/Zend/zend_execute_API.c zend_call_function();
     *       php-src/Zend/zend_alloc.c zend_handle_delayed_oom()
     * The zend_try exists only to run our own cleanup on
     * a bailout — restore EG(exception), free the message copy — and then
     * re-raise the bailout: swallowing it would let the request keep executing
     * past a resource limit the engine meant to be fatal. zend_catch runs with
     * EG(bailout) already restored to the outer target, so zend_bailout() there
     * propagates to request shutdown.
     * NOTE: on a stack of N decorated frames the exception fires this end hook
     * per frame, so the trace is formatted O(N) times on the (cold) error path. */
    zend_object *volatile saved = EG(exception);
    EG(exception) = NULL;

    zval trace_ret;
    ZVAL_UNDEF(&trace_ret);
    zend_try {
        zend_call_method_with_0_params(ex, ex->ce, NULL, "gettraceasstring", &trace_ret);
    } zend_catch {
        free(*out_message);
        *out_message = NULL;
        *out_message_len = 0;
        EG(exception) = saved;
        zend_bailout();
    } zend_end_try();

    if (Z_TYPE(trace_ret) == IS_STRING && Z_STRLEN(trace_ret) > 0) {
        size_t len = Z_STRLEN(trace_ret);
        char *buf = malloc(len);
        if (buf) {
            memcpy(buf, Z_STRVAL(trace_ret), len);
            *out_trace = buf;
            *out_trace_len = len;
        }
    }
    zval_ptr_dtor(&trace_ret); /* safe on UNDEF (bailout path) */

    /* getTraceAsString() must not leave an exception; clear defensively before
     * restoring the caller's original exception (NULL on the non-decorator
     * paths, the in-flight exception on the decorator path).
     *
     * Slot first, then the object. The engine refuses to run a destructor on
     * the object EG(exception) still names and makes that refusal a core
     * error, so releasing in place costs a fatal for any class declaring
     * __destruct — out of a capture that is only meant to read. No call here
     * is known to reach this branch with such an object: getTraceAsString() is
     * final on both Exception and Error and userland cannot implement Throwable
     * directly, so the method dispatched above is always the engine's own. Not
     * that this makes it userland-free: the engine's trace formatter diagnoses a
     * tampered trace array with E_WARNING, and in worker mode an error handler
     * an earlier request installed is still installed, so a handler that throws
     * does reach this slot. The order is still the one every other
     * discard in this tree uses, and the cost of the branch being wrong is not
     * proportional to how easy it is to reach.
     *
     * Spelled out rather than done through zend_clear_exception(): that one
     * also releases EG(prev_exception) and writes
     * EG(current_execute_data)->opline, and this function's job is to read an
     * exception its caller still owns — discarding the caller's saved exception
     * or moving its instruction pointer is not part of that.
     *
     * Draining, because once a destructor actually runs it is user code and can
     * throw, and the restore below overwrites EG(exception) outright: anything
     * left standing would not merely be ignored, it would be dropped along with
     * the only reference to it. Bounded, because a pair of destructors that
     * throw each other trade one allocation for one free every turn and would
     * spin here for ever; past the ceiling the last object is dropped with its
     * destructor refused, which is what IS_OBJ_DESTRUCTOR_CALLED buys.
     *
     * Never an exit: that is the engine ending the code that called this, for
     * running out of memory or for an exit() in that error handler. Dropped, the
     * code would run on, after an overrun with every callback refused and every
     * destructor skipped. It takes the place of the caller's exception, as it
     * does of any in flight when the engine raises it.
     *
     * And under the same guard the call above has, doing the same cleanup. A
     * fatal out of a destructor here is a bailout leaving a function that has
     * already taken the caller's exception out of the slot: without this the
     * restore never happens, so the caller's in-flight exception goes with the
     * only reference to it and both malloc'd out-strings leak. */
    zend_try {
        for (unsigned turn = 0; EG(exception) && !oxphp_is_exit(EG(exception)); turn++) {
            zend_object *stray = EG(exception);
            EG(exception) = NULL;
            if (turn >= OXPHP_BRIDGE_EXCEPTION_DRAIN_LIMIT) {
                GC_ADD_FLAGS(stray, IS_OBJ_DESTRUCTOR_CALLED);
                OBJ_RELEASE(stray);
                fprintf(stderr,
                        "oxphp_exception_capture: an exception destructor threw "
                        "again on every attempt to discard it — the last one was "
                        "dropped without running its destructor\n");
                break;
            }
            OBJ_RELEASE(stray);
        }
        if (EG(exception) && saved) {
            zend_object *given_up = saved;
            saved = NULL;
            OBJ_RELEASE(given_up);
        }
    } zend_catch {
        free(*out_message);
        *out_message = NULL;
        *out_message_len = 0;
        free(*out_trace);
        *out_trace = NULL;
        *out_trace_len = 0;
        EG(exception) = saved;
        zend_bailout();
    } zend_end_try();
    if (!EG(exception)) {
        EG(exception) = saved;
    }
}

void oxphp_arg_exception_capture(
    void *args, uint32_t idx, oxphp_exc_capture_cb cb, void *user_data)
{
    zval *z = ((zval*)args) + idx;
    if (Z_TYPE_P(z) != IS_OBJECT) return;
    zend_object *ex = Z_OBJ_P(z);
    if (!instanceof_function(ex->ce, zend_ce_throwable)) return;

    const char *cls = NULL;
    char *msg = NULL, *trace = NULL;
    size_t cls_len = 0, msg_len = 0, trace_len = 0;
    /* The exception was caught in PHP and passed as an argument, so EG(exception)
     * is not in flight here; the capture saves/restores it regardless. */
    oxphp_exception_capture(ex, &cls, &cls_len, &msg, &msg_len, &trace, &trace_len);
    cb(cls, cls_len, msg, msg_len, trace, trace_len, user_data);
    free(msg);   /* free(NULL) is safe */
    free(trace);
}

/* ── Array iteration ── */

void oxphp_array_foreach(void *zv_array, oxphp_array_iter_fn cb, void *user_data) {
    zval *arr = (zval*)zv_array;
    if (Z_TYPE_P(arr) != IS_ARRAY) return;

    HashTable *ht = Z_ARRVAL_P(arr);
    zend_ulong num_idx;
    zend_string *str_key;
    zval *val;

    ZEND_HASH_FOREACH_KEY_VAL(ht, num_idx, str_key, val) {
        if (str_key) {
            cb((const uint8_t*)ZSTR_VAL(str_key), ZSTR_LEN(str_key),
               (int64_t)num_idx, val, user_data);
        } else {
            cb(NULL, 0, (int64_t)num_idx, val, user_data);
        }
    } ZEND_HASH_FOREACH_END();
}

/* ── Direct value reading ── */

int64_t oxphp_val_long(void *zv)  { return Z_TYPE_P((zval*)zv) == IS_LONG ? Z_LVAL_P((zval*)zv) : 0; }
double  oxphp_val_double(void *zv){ return Z_TYPE_P((zval*)zv) == IS_DOUBLE ? Z_DVAL_P((zval*)zv) : 0.0; }
int     oxphp_val_bool(void *zv)  { return zend_is_true((zval*)zv); }

const uint8_t *oxphp_val_str(void *zv, size_t *out_len) {
    if (Z_TYPE_P((zval*)zv) != IS_STRING) { *out_len = 0; return NULL; }
    *out_len = Z_STRLEN_P((zval*)zv);
    return (const uint8_t*)Z_STRVAL_P((zval*)zv);
}

uint32_t oxphp_val_array_count(void *zv) {
    if (Z_TYPE_P((zval*)zv) != IS_ARRAY) return 0;
    return zend_hash_num_elements(Z_ARRVAL_P((zval*)zv));
}

/* ── Value writing ── */

void oxphp_ret_null(void *rv)                   { ZVAL_NULL((zval*)rv); }
void oxphp_ret_bool(void *rv, int val)          { ZVAL_BOOL((zval*)rv, val); }
void oxphp_ret_long(void *rv, int64_t val)      { ZVAL_LONG((zval*)rv, (zend_long)val); }
void oxphp_ret_double(void *rv, double val)     { ZVAL_DOUBLE((zval*)rv, val); }

void oxphp_ret_str(void *rv, const uint8_t *s, size_t len) {
    ZVAL_STRINGL((zval*)rv, (const char*)s, len);
}

void oxphp_ret_array_init(void *rv, uint32_t size_hint) {
    array_init_size((zval*)rv, size_hint);
}

/* ── Array builders (keyed) ── */

void oxphp_arr_add_null(void *arr, const char *key, size_t klen) {
    add_assoc_null_ex((zval*)arr, key, klen);
}
void oxphp_arr_add_bool(void *arr, const char *key, size_t klen, int val) {
    add_assoc_bool_ex((zval*)arr, key, klen, val);
}
void oxphp_arr_add_long(void *arr, const char *key, size_t klen, int64_t val) {
    add_assoc_long_ex((zval*)arr, key, klen, (zend_long)val);
}
void oxphp_arr_add_double(void *arr, const char *key, size_t klen, double val) {
    add_assoc_double_ex((zval*)arr, key, klen, val);
}
void oxphp_arr_add_str(void *arr, const char *key, size_t klen, const uint8_t *s, size_t slen) {
    add_assoc_stringl_ex((zval*)arr, key, klen, (const char*)s, slen);
}

void *oxphp_arr_add_array(void *arr, const char *key, size_t klen, uint32_t size_hint) {
    zval sub;
    array_init_size(&sub, size_hint);
    /* Single hash op: insert and return the stored zval pointer. */
    return zend_hash_str_update(Z_ARRVAL_P((zval*)arr), key, klen, &sub);
}

/* ── Array builders (indexed / push) ── */

void oxphp_arr_push_null(void *arr)                { add_next_index_null((zval*)arr); }
void oxphp_arr_push_bool(void *arr, int val)       { add_next_index_bool((zval*)arr, val); }
void oxphp_arr_push_long(void *arr, int64_t val)   { add_next_index_long((zval*)arr, (zend_long)val); }
void oxphp_arr_push_double(void *arr, double val)  { add_next_index_double((zval*)arr, val); }
void oxphp_arr_push_str(void *arr, const uint8_t *s, size_t len) {
    add_next_index_stringl((zval*)arr, (const char*)s, len);
}

void *oxphp_arr_push_array(void *arr, uint32_t size_hint) {
    zval sub;
    array_init_size(&sub, size_hint);
    /* Single hash op: append and return the stored zval pointer. */
    return zend_hash_next_index_insert(Z_ARRVAL_P((zval*)arr), &sub);
}

/* ── Native dispatch callback ── */

static oxphp_native_dispatch_fn_t native_dispatch_fn = NULL;

void oxphp_bridge_set_native_dispatch(oxphp_native_dispatch_fn_t fn) { native_dispatch_fn = fn; }
oxphp_native_dispatch_fn_t oxphp_bridge_get_native_dispatch(void)    { return native_dispatch_fn; }

/* ── Decorator system — global callbacks (set once before worker threads) ── */
static void *decorator_registry_ptr = NULL;
static oxphp_decorator_resolve_fn_t decorator_resolve_fn = NULL;
static oxphp_decorator_begin_fn_t decorator_begin_fn = NULL;
static oxphp_decorator_end_fn_t decorator_end_fn = NULL;
static oxphp_decorator_forget_fn_t decorator_forget_fn = NULL;
static oxphp_decorator_register_php_fn_t decorator_register_php_fn = NULL;

void oxphp_bridge_set_decorator_registry(void *ptr) { decorator_registry_ptr = ptr; }
void *oxphp_bridge_get_decorator_registry(void) { return decorator_registry_ptr; }

void oxphp_bridge_set_decorator_resolve(oxphp_decorator_resolve_fn_t fn) { decorator_resolve_fn = fn; }
oxphp_decorator_resolve_fn_t oxphp_bridge_get_decorator_resolve(void) { return decorator_resolve_fn; }

void oxphp_bridge_set_decorator_begin(oxphp_decorator_begin_fn_t fn) { decorator_begin_fn = fn; }
oxphp_decorator_begin_fn_t oxphp_bridge_get_decorator_begin(void) { return decorator_begin_fn; }

void oxphp_bridge_set_decorator_end(oxphp_decorator_end_fn_t fn) { decorator_end_fn = fn; }
oxphp_decorator_end_fn_t oxphp_bridge_get_decorator_end(void) { return decorator_end_fn; }

void oxphp_bridge_set_decorator_forget(oxphp_decorator_forget_fn_t fn) { decorator_forget_fn = fn; }
oxphp_decorator_forget_fn_t oxphp_bridge_get_decorator_forget(void) { return decorator_forget_fn; }

void oxphp_bridge_set_decorator_register_php(oxphp_decorator_register_php_fn_t fn) { decorator_register_php_fn = fn; }
oxphp_decorator_register_php_fn_t oxphp_bridge_get_decorator_register_php(void) { return decorator_register_php_fn; }

/* ── Reject reason — per-thread TLS ── */
static __thread char decorator_reject_buf[256];
static __thread size_t decorator_reject_len = 0;

void oxphp_bridge_set_decorator_reject_reason(const char *reason, size_t len) {
    if (len > sizeof(decorator_reject_buf) - 1) len = sizeof(decorator_reject_buf) - 1;
    memcpy(decorator_reject_buf, reason, len);
    decorator_reject_buf[len] = '\0';
    decorator_reject_len = len;
}

const char *oxphp_bridge_get_decorator_reject_reason(size_t *out_len) {
    if (out_len) *out_len = decorator_reject_len;
    return decorator_reject_buf;
}

void oxphp_bridge_clear_decorator_reject_reason(void) {
    decorator_reject_len = 0;
    decorator_reject_buf[0] = '\0';
}

/* ── PHP decorator query callbacks ── */
static oxphp_php_dec_count_fn_t php_dec_count_fn = NULL;
static oxphp_php_dec_class_fn_t php_dec_class_fn = NULL;
static oxphp_php_dec_attr_fn_t php_dec_attr_fn = NULL;

void oxphp_bridge_set_php_decorator_count(oxphp_php_dec_count_fn_t fn) { php_dec_count_fn = fn; }
oxphp_php_dec_count_fn_t oxphp_bridge_get_php_decorator_count(void) { return php_dec_count_fn; }

void oxphp_bridge_set_php_decorator_class(oxphp_php_dec_class_fn_t fn) { php_dec_class_fn = fn; }
oxphp_php_dec_class_fn_t oxphp_bridge_get_php_decorator_class(void) { return php_dec_class_fn; }

void oxphp_bridge_set_php_decorator_attr(oxphp_php_dec_attr_fn_t fn) { php_dec_attr_fn = fn; }
oxphp_php_dec_attr_fn_t oxphp_bridge_get_php_decorator_attr(void) { return php_dec_attr_fn; }

/* TLS buffer for passing class name strings from Rust to C */
static __thread char decorator_class_buf[256];

void oxphp_bridge_set_decorator_class_buf(const char *s, size_t len) {
    if (len > sizeof(decorator_class_buf) - 1) len = sizeof(decorator_class_buf) - 1;
    memcpy(decorator_class_buf, s, len);
    decorator_class_buf[len] = '\0';
}

const char *oxphp_bridge_get_decorator_class_buf(void) {
    return decorator_class_buf;
}

/* ── PHP decorator registration pass-through ── */
void oxphp_bridge_register_php_decorator(const char *class_name, uint32_t targets) {
    if (decorator_register_php_fn) {
        decorator_register_php_fn(class_name, targets);
    }
}

/* ── PHP → Rust native call ── */

int oxphp_call_php_native(const char *func_name, void *args, uint32_t argc, void *result) {
    /* Resolve function entry directly — avoids ZVAL_STRING allocation +
     * zval_ptr_dtor for the function name zval on every call. */
    size_t name_len = strlen(func_name);
    zend_function *fbc = zend_hash_str_find_ptr(CG(function_table), func_name, name_len);
    if (!fbc) {
        ZVAL_NULL((zval*)result);
        return -1;
    }

    ZVAL_NULL((zval*)result);
    zend_call_known_function(fbc, NULL, NULL, (zval*)result, argc, (zval*)args, NULL);
    return 0;
}

int oxphp_call_callable_native(void *callable_zval, void *args, uint32_t argc, void *result) {
    ZVAL_NULL((zval*)result);
    if (!callable_zval) {
        return -1;
    }

    /* Resolve the callable in whatever form PHP handed it over — Closure,
     * "func" / "Cls::method" string, [obj, 'method'] array, invokable object.
     *
     * Only three of the five resolved fields are carried into the call below,
     * and that is complete: zend_call_function reads neither `calling_scope`
     * nor `closure` (zend_call_known_function leaves both uninitialized in the
     * cache it builds, which is only sound because they are never read). The
     * `closure` we drop is a borrow in any case — zend_is_callable_ex assigns
     * Z_OBJ_P without an addref, and the cache release on the call's own paths
     * touches only a trampoline function handler, never the closure.
     *
     * A failed resolve leaks nothing, though not because nothing was
     * allocated: the one path that builds a __call trampoline and then rejects
     * it releases the cache itself (zend_is_callable_check_func,
     * PHP-8.4.18 Zend/zend_API.c:4039). */
    zend_fcall_info fci;
    zend_fcall_info_cache fcc;
    char *err = NULL;
    if (zend_fcall_info_init((zval*)callable_zval, 0, &fci, &fcc, NULL, &err) != SUCCESS) {
        if (err) efree(err);
        /* Resolution is not inert: a "Cls::method" string goes through
         * zend_lookup_class, which runs the autoloader, and the autoloader may
         * throw. Report that as "an exception is pending" rather than "not
         * callable" — a caller told -1 raises a TypeError about its own
         * argument, which would name the wrong cause and bury the real
         * exception as `previous`. */
        return EG(exception) ? -2 : -1;
    }
    if (err) efree(err);

    /* Arguments stay owned by the caller: zend_call_function ZVAL_COPY's each
     * one into the callee frame rather than taking it over. A __call
     * trampoline, if resolution produced one, is consumed by this call — so
     * `fcc.function_handler` must not be read afterwards. */
    zend_call_known_function(fcc.function_handler,
                             fcc.object,
                             fcc.called_scope,
                             (zval*)result,
                             argc, (zval*)args, NULL);

    /* An internal function must not hand a reference back to userland, and a
     * callable declared `function &cb()` returns one. call_user_func unwraps it
     * for the same reason (PHP-8.4.18 ext/standard/basic_functions.c:1462). */
    if (Z_ISREF_P((zval*)result)) {
        zend_unwrap_reference((zval*)result);
    }

    /* The result slot is droppable unconditionally: whatever the call left in
     * it is ours, UNDEF where zend_call_function() released a value or never
     * wrote one. So the dtor below is a no-op or a correct release, and
     * re-NULLing keeps that true for the Rust owner. EG(exception) stays set
     * for the caller to propagate.
     *
     * -2 means "an exception is pending after the attempt", not the stronger
     * "the callable threw". check_flags is 0, so IS_CALLABLE_SUPPRESS_DEPRECATIONS
     * is unset: resolving a deprecated callable form raises a deprecation, and a
     * throwing error handler leaves an exception pending. Where it is found
     * depends on which check raised it (8.4.28, 8.5.13, 8.6.0):
     * - zend_is_callable_check_class(), for the class part ("self::m",
     *   ['self', 'm'] and the like), reports the resolve as failed when an
     *   exception is pending, so the -2 comes from the early return above;
     * - zend_is_callable_check_func() (zend_is_method_callable() on 8.6), for
     *   an array whose method names a class (['Cls', 'A::m']), deprecates after
     *   resolving, with no such check, so the resolve succeeds and
     *   zend_call_function() finds the exception at its head and returns
     *   without invoking anything. That exit only covers a call
     *   made at once, as this one is: a callable kept and called later runs
     *   unchecked.
     * Either way the callable did not run here. */
    if (EG(exception)) {
        zval_ptr_dtor((zval*)result);
        ZVAL_NULL((zval*)result);
        return -2;
    }
    return 0;
}

/* ── TSRM cache update ── */

void oxphp_bridge_tsrm_update(void) {
#ifdef ZTS
    TSRMLS_CACHE_UPDATE();
#endif
}

/* ── Input limits ── */

size_t oxphp_bridge_max_input_vars(void) {
    /* PG() and not zend_ini_long(): that one reads the setting with strtol, so it
     * would take "5K" for 5 where the engine's own limit is 5120
     * (PHP 8.4.27, 8.5.12). */
    return (size_t)PG(max_input_vars);
}

/* ── SAPI request_info ── */

void oxphp_bridge_set_request_info(
    const char *method,
    const char *query_string,
    const char *content_type,
    long content_length
) {
    /* Reset response code from the bridge's TSRM context.
     * sapi_activate() (called by php_request_startup) resets this in libphp's
     * TSRM context, but the bridge library has its own _tsrm_ls_cache that
     * may resolve to stale memory. Explicitly resetting here ensures
     * collect_response_code() reads 200 (not a leaked value from the
     * previous request) when called after script execution. */
    SG(sapi_headers).http_response_code = 200;

    /* Set a non-NULL server_context — PHP checks this in sapi_activate()
     * to decide whether to read POST data and cookies. Without it,
     * $_POST/$_FILES/$_COOKIE are never populated. */
    SG(server_context) = (void*)(intptr_t)(method ? 1 : 0);
    SG(request_info).request_method = method;
    SG(request_info).query_string = (char*)query_string;
    SG(request_info).content_type = content_type;
    SG(request_info).content_length = content_length;
}

/* ── CLI one-shot (oxphp run) ── */

void oxphp_bridge_set_cli_args(int argc, char **argv) {
    /* php_build_argv() (called during php_request_startup: on PHP 8.4 only
     * when register_argc_argv is on) reads these to build $argv/$argc. The
     * caller owns the array and must keep it alive past php_request_startup. */
    SG(request_info).argc = argc;
    SG(request_info).argv = argv;
}

void oxphp_bridge_server_ini_defaults(void *configuration_hash) {
#if PHP_VERSION_ID >= 80600
    /* The level PHP already applies to a request when the directive is unset. PHP 8.6
     * seeds a new Fiber from the directive alone, so with nothing set every Fiber the
     * application starts runs at level 0 and reports no error, fatal ones included.
     * The string is persistent: the configuration hash frees it with config_zval_dtor.
     * SYNC: php-src 8.6.1 Zend/zend_fibers.c zend_fiber_execute(), main/php_ini.c php_init_config() */
    char level[16];
    const int len = snprintf(level, sizeof(level), "%d", E_ALL);
    zval tmp;
    ZVAL_NEW_STR(&tmp, zend_string_init(level, (size_t)len, 1));
    zend_hash_str_update((HashTable *)configuration_hash, "error_reporting",
                         sizeof("error_reporting") - 1, &tmp);
#else
    (void)configuration_hash;
#endif
}

void oxphp_bridge_cli_ini_defaults(void *configuration_hash) {
    /* php-cli's INI_DEFAULT (sapi/cli/php_cli.c). The string is persistent:
     * the configuration hash frees it with config_zval_dtor. */
    zval tmp;
    ZVAL_NEW_STR(&tmp, zend_string_init("stderr", sizeof("stderr") - 1, 1));
    zend_hash_str_update((HashTable *)configuration_hash, "display_errors",
                         sizeof("display_errors") - 1, &tmp);
    oxphp_bridge_server_ini_defaults(configuration_hash);
}

int oxphp_bridge_get_exit_status(void) {
    return EG(exit_status);
}

/* Compile + execute a PHP snippet under zend_try protection. Used to define
 * the CLI STDIN/STDOUT/STDERR constants. Returns 1 on success, 0 on bailout. */
int oxphp_bridge_eval(const char *code) {
    int ok = 0;
    zend_try {
        zend_eval_string(code, NULL, "oxphp-cli-bootstrap");
        ok = 1;
    } zend_catch {
        ok = 0;
    } zend_end_try();
    return ok;
}

/* Skip a leading `#!` shebang line when compiling the next script (php-cli
 * parity, sapi/cli/php_cli.c). Without this the shebang line is emitted as
 * inline text and leaks into the script's output. */
void oxphp_bridge_skip_shebang(void) {
    CG(skip_shebang) = 1;
}

/* Keep the working directory when executing the primary script, as php-cli
 * does (sapi/cli/php_cli.c). Without it oxphp_run_scripts() changes into the
 * script's directory and then resolves the relative name from there. */
void oxphp_bridge_set_no_chdir(void) {
    SG(options) |= SAPI_OPTION_NO_CHDIR;
}

/* Open the primary script as php-cli does (cli_seek_file_begin): by its path
 * from the working directory. A handle initialised from the name instead is
 * opened through the stream layer, which looks a relative name up in
 * include_path, and the plain-files wrapper checks open_basedir; php-cli does
 * neither.
 *
 * A FILE*, not the stream oxphp_file_handle_init_fd() makes to avoid the
 * FILE*'s gaps: run executes one script per process, so a FILE* that phar
 * leaves open closes at exit, and a failed read is missed as php-cli misses
 * it. */
int oxphp_bridge_cli_open_script(void *file_handle, const char *path) {
    FILE *fp = VCWD_FOPEN(path, "rb");
    if (!fp) {
        return -1;
    }
    zend_stream_init_fp((zend_file_handle *)file_handle, fp, path);
    return 0;
}

/* Open standard input as the primary script, as a bare php-cli does. On a
 * duplicate of fd 0, not on `stdin` itself: a handle whose script was never
 * compiled (an error in auto_prepend_file stops it) still holds a FILE*, and
 * zend_destroy_file_handle fcloses it before the request's shutdown functions
 * run, while the bootstrap's STDIN constant holds `stdin` and closes it again
 * at request end. Once compiled, Zend's closer skips `stdin` (Zend/zend_stream.c,
 * PHP 8.4.27 and 8.5.12). The name is the one php-cli gives, which
 * oxphp_run_scripts() does not resolve as a path. */
int oxphp_bridge_cli_open_stdin(void *file_handle) {
    int fd = dup(STDIN_FILENO);
    if (fd < 0) {
        return -1;
    }
    FILE *fp = fdopen(fd, "rb");
    if (!fp) {
        close(fd);
        return -1;
    }
    zend_stream_init_fp((zend_file_handle *)file_handle, fp, "Standard input code");
    return 0;
}

/* `php -r <code>`: the same call php-cli makes, so an uncaught exception is
 * reported and sets the exit status to 255 as there. zend_try stands in for
 * php-cli's own around do_cli: a fatal error bails out to here.
 *
 * php_request_startup() leaves PG(during_request_startup) set; for a file,
 * oxphp_run_scripts() clears it, and php-cli clears it itself before `-r`.
 * While set, an internal function's warning names "PHP Request Startup"
 * instead of the function, and errors are displayed only under
 * display_startup_errors (main/main.c, PHP 8.4.27 and 8.5.12). */
void oxphp_bridge_cli_eval_code(const char *code) {
    PG(during_request_startup) = 0;
    zend_try {
        zend_eval_string_ex(code, NULL, "Command line code", 1);
    } zend_end_try();
}

#include "main/php_main.h"  /* php_handle_aborted_connection() */

/* A failed write is handled as php-cli's ub_write handles it (sapi_cli_ub_write,
 * PHP 8.4.27 and 8.5.12): exit status 255, then php_handle_aborted_connection(),
 * which marks the connection aborted, turns output off for the rest of the
 * request and bails out unless ignore_user_abort is on. In C so that the
 * bailout has no Rust frame of this write to cross.
 *
 * Not on an async pool thread: there the bailout would fail the task with a
 * fatal error, which oxphp_async_await() hands the script as an exception, and
 * the aborted state would carry over to the thread's later tasks, because its
 * one request lasts as long as the thread. */
size_t oxphp_bridge_cli_ub_write(const char *str, size_t str_length) {
    size_t written = 0;
    while (written < str_length) {
        ssize_t n = write(STDOUT_FILENO, str + written, str_length - written);
        if (n > 0) {
            written += (size_t)n;
            continue;
        }
        if (n == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN) {
            struct pollfd pfd = { .fd = STDOUT_FILENO, .events = POLLOUT };
            poll(&pfd, 1, -1);
            continue;
        }
        if (!ctx.is_async_worker) {
            EG(exit_status) = 255;
            php_handle_aborted_connection();
        }
        break;
    }
    return written;
}

/* ── SAPI response code ── */

int oxphp_bridge_get_response_code(void) {
#ifdef ZTS
    TSRMLS_CACHE_UPDATE();
#endif
    return SG(sapi_headers).http_response_code;
}

/* ── Zval lifecycle ── */

void oxphp_zval_dtor(void *zv) {
    zval_ptr_dtor((zval*)zv);
}

void oxphp_zval_addref(void *zv) {
    Z_TRY_ADDREF_P((zval*)zv);
}

/* ── Object property access ── */

void *oxphp_object_read_property(void *object_zval, const char *property_name) {
    /* Caller contract: property is plain private/protected, no __get / hooks /
     * readonly. zend_std_read_property's rv-write branches are not handled —
     * for those branches Zend writes into the stack-allocated `rv` below and
     * returns its address, which would dangle once we leave this frame. */
    zval *obj = (zval *)object_zval;
    if (!obj || Z_TYPE_P(obj) != IS_OBJECT || !property_name) return NULL;
    size_t len = strlen(property_name);
    zval rv;
    /* zend_read_property returns &EG(uninitialized_zval) when the property is
     * unset; the caller must check via oxphp_zval_is_null_or_unset. */
    zval *result = zend_read_property(
        Z_OBJCE_P(obj), Z_OBJ_P(obj), property_name, len, /* silent */ 1, &rv);
    return (void *)result;
}

int oxphp_zval_is_null_or_unset(const void *zval_ptr) {
    if (!zval_ptr) return 1;
    const zval *z = (const zval *)zval_ptr;
    return (Z_ISUNDEF_P(z) || Z_ISNULL_P(z)) ? 1 : 0;
}

void oxphp_zval_copy_to_retval(const void *src_zval, void *dst_zval) {
    if (!src_zval || !dst_zval) return;
    zval *src = (zval *)src_zval;
    zval *dst = (zval *)dst_zval;
    ZVAL_COPY(dst, src);
}

void *oxphp_closure_addref(void *closure_zv) {
    zval *zv = (zval*)closure_zv;
    if (Z_TYPE_P(zv) == IS_OBJECT) {
        zend_object *obj = Z_OBJ_P(zv);
        GC_ADDREF(obj);
        return obj;
    }
    return NULL;
}

size_t oxphp_zval_size(void) {
    return sizeof(zval);
}

size_t oxphp_op_array_size(void) {
    return sizeof(zend_op_array);
}

/* The prefix of OPcache's zend_shared_segment and zend_smm_shared_globals
 * (ext/opcache/zend_shared_alloc.h, the same in PHP 8.4, 8.5 and 8.6). OPcache
 * exports smm_shared_globals but not zend_accel_in_shm(), which this repeats. */
typedef struct {
    size_t size;
    size_t end;
    size_t pos;
    void *p;
} oxphp_opcache_shm_segment;

typedef struct {
    oxphp_opcache_shm_segment **shared_segments;
    int shared_segments_count;
} oxphp_opcache_smm_globals;

static oxphp_opcache_smm_globals **oxphp_opcache_smm;
static pthread_once_t oxphp_opcache_smm_once = PTHREAD_ONCE_INIT;

static void oxphp_opcache_smm_resolve(void) {
    oxphp_opcache_smm = dlsym(RTLD_DEFAULT, "smm_shared_globals");
}

/* Whether OPcache keeps scripts in shared memory. Needs module startup done. */
static bool oxphp_opcache_has_shm(void) {
    pthread_once(&oxphp_opcache_smm_once, oxphp_opcache_smm_resolve);
    return oxphp_opcache_smm && *oxphp_opcache_smm;
}

/* Whether `ptr` is in OPcache's shared memory. Needs module startup done, which
 * loads OPcache and maps that memory; false when OPcache has none — not loaded,
 * opcache.enable=0 or opcache.file_cache_only. */
static bool oxphp_in_opcache_shm(const void *ptr) {
    pthread_once(&oxphp_opcache_smm_once, oxphp_opcache_smm_resolve);
    const oxphp_opcache_smm_globals *smm = oxphp_opcache_smm ? *oxphp_opcache_smm : NULL;
    if (!smm) {
        return false;
    }
    for (int i = 0; i < smm->shared_segments_count; i++) {
        const oxphp_opcache_shm_segment *seg = smm->shared_segments[i];
        if ((const char *)ptr >= (const char *)seg->p
                && (const char *)ptr < (const char *)seg->p + seg->end) {
            return true;
        }
    }
    return false;
}

/*
 * OPcache gives an op_array it stores in shared memory no refcount, and so it
 * gives one it holds for its file cache in a request's own memory, read from
 * that cache or compiled for it (opcache.file_cache_only, or shared memory full
 * or restarting). Whatever is not in shared memory is in the memory of the
 * request that compiled or loaded it.
 */
int oxphp_op_array_in_request_memory(const void *op_array) {
    const zend_op_array *op = (const zend_op_array *)op_array;
    return op->refcount != NULL || !oxphp_in_opcache_shm(op->opcodes);
}

/* Whether an OPcache restart leaves `ce` in place: no class, a built-in one, or
 * one opcache.preload loaded. Preloading links that one only against built-in
 * classes and others it loaded (preload_resolve_deps(), PHP 8.4.29, 8.5.14), and
 * one it left unlinked is linked in the memory of each request that loads it:
 * the extension keeps it out of OPcache's inheritance cache. */
static bool oxphp_class_preloaded(const zend_class_entry *ce) {
    return !ce || ce->type == ZEND_INTERNAL_CLASS || (ce->ce_flags & ZEND_ACC_PRELOADED);
}

/* Whether an OPcache restart leaves `ce` in place, as above or because it is
 * outside the shared memory: a request's own, which a restart does not touch. */
static bool oxphp_class_outlives_restart(const zend_class_entry *ce) {
    return oxphp_class_preloaded(ce) || !oxphp_in_opcache_shm(ce);
}

/* PHP flags every function, method, closure and class it compiles while
 * opcache.preload runs (zend_compile_func_decl, zend_compile_class_decl), a
 * closure keeps the flag of what it was made from (zend_create_closure_ex), and
 * accel_preload() saves the state an OPcache restart goes back to only once the
 * preloaded scripts are in shared memory. A method a class that was not
 * preloaded takes from a preloaded trait keeps the flag too, with that class as
 * its scope and, under an alias, a name from that class's script
 * (zend_add_trait_method), and so does a closure bound to such a class. A task
 * carries that name past the request that dispatched it, and the script can be
 * in the shared memory where the class is not: PHP links an enum, and a class
 * it cannot cache, outside it (zend_do_link_class). So the scope must be
 * preloaded too, built in, or none (PHP 8.4.29, 8.5.14). */
int oxphp_op_array_preloaded(const void *op_array) {
    const zend_op_array *op = (const zend_op_array *)op_array;
    return (op->fn_flags & ZEND_ACC_PRELOADED) && oxphp_class_preloaded(op->scope);
}

/* ─── Worker Mode ─────────────────────────────────────────── */

/*
 * Global (not __thread) — set once at startup BEFORE any worker threads
 * are spawned, so no data race. All workers share the same callback pointers.
 */
/* ─── Superglobals Configuration ─── */
static bool g_superglobals_enabled = true;

void oxphp_bridge_set_superglobals_enabled(bool enabled) {
    g_superglobals_enabled = enabled;
}

bool oxphp_bridge_get_superglobals_enabled(void) {
    return g_superglobals_enabled;
}

/* ─── $_SERVER: the process environment ─── */
#include "php_variables.h"

/* Global, not __thread, like the flag above: set before php_module_startup()
 * and interned during it, then only read. The pointers are into the
 * environment snapshot Rust keeps for the life of the process. */
static const char *const *g_env_keys;
static const size_t *g_env_val_lens;
static const char *const *g_env_vals;
static size_t g_env_count;
/* NULL name: one php_register_variable_ex() would rewrite or store under an
 * integer key, which goes through it instead. NULL array: the extension's
 * MINIT never ran (`oxphp run -n` loads no extension), so every variable does. */
static zend_string **g_env_names;
static zend_string **g_env_values;

void oxphp_bridge_set_env(const char *const *keys, const char *const *vals,
                          const size_t *val_lens, size_t count) {
    g_env_keys = keys;
    g_env_vals = vals;
    g_env_val_lens = val_lens;
    g_env_count = count;
}

/* Whether php_register_variable_ex() (main/php_variables.c, 8.4.28, 8.5.13,
 * 8.6.0) stores `name` in an array that is not a symbol table as itself, a
 * string key: no leading space, no ' ' or '.' it turns into '_', no '[' that
 * opens a nested array, not a number it stores as an integer key. */
static bool oxphp_env_name_is_plain(const char *name, size_t len) {
    zend_ulong idx;
    if (len == 0 || strpbrk(name, " .[") != NULL) {
        return false;
    }
    return !ZEND_HANDLE_NUMERIC_STR(name, len, idx);
}

void oxphp_bridge_env_intern(void) {
    if (g_env_count == 0) {
        return;
    }
    zend_string **names = pemalloc(sizeof(zend_string *) * g_env_count, 1);
    zend_string **values = pemalloc(sizeof(zend_string *) * g_env_count, 1);
    for (size_t i = 0; i < g_env_count; i++) {
        size_t key_len = strlen(g_env_keys[i]);
        names[i] = oxphp_env_name_is_plain(g_env_keys[i], key_len)
            ? zend_string_init_interned(g_env_keys[i], key_len, 1)
            : NULL;
        values[i] = zend_string_init_interned(g_env_vals[i], g_env_val_lens[i], 1);
    }
    g_env_names = names;
    g_env_values = values;
}

/* Room in $_SERVER for the keys PHP adds after the SAPI's: PHP_AUTH_USER,
 * PHP_AUTH_PW, PHP_AUTH_DIGEST, REQUEST_TIME_FLOAT, REQUEST_TIME, argv, argc
 * (main/php_variables.c, 8.4.28, 8.5.13, 8.6.0). */
#define OXPHP_SERVER_KEYS_FROM_PHP 7

void oxphp_bridge_register_env(void *track_vars_array, size_t more) {
    zval *arr = (zval *)track_vars_array;
    if (Z_TYPE_P(arr) != IS_ARRAY) {
        return;
    }
    /* Left to grow, the table would be copied and rehashed on every request
     * each time it is full, from 8 keys on. */
    zend_hash_extend(Z_ARRVAL_P(arr),
                     (uint32_t)(g_env_count + more + OXPHP_SERVER_KEYS_FROM_PHP), 0);
    for (size_t i = 0; i < g_env_count; i++) {
        if (g_env_names && g_env_names[i]) {
            zval value;
            ZVAL_INTERNED_STR(&value, g_env_values[i]);
            zend_hash_update_ind(Z_ARRVAL_P(arr), g_env_names[i], &value);
        } else {
            php_register_variable_safe(g_env_keys[i], g_env_vals[i], g_env_val_lens[i], arr);
        }
    }
}

void oxphp_bridge_register_server_var(void *track_vars_array, const char *name, size_t name_len,
                                      const char *val, size_t val_len) {
    zval *arr = (zval *)track_vars_array;
    if (Z_TYPE_P(arr) != IS_ARRAY) {
        return;
    }
    zval value;
    ZVAL_STRINGL_FAST(&value, val, val_len);
    php_register_known_variable(name, name_len, &value, arr);
}

/* ─── Async pool ─── */
/* Global, not __thread, like the superglobals flag above: set before
 * php_module_startup(), which fixes the fcall observers, and only read after. */
static bool g_async_pool = false;

void oxphp_bridge_set_async_pool(bool enabled) {
    g_async_pool = enabled;
}

bool oxphp_bridge_has_async_pool(void) {
    return g_async_pool;
}

/* ─── Runtime Hooks Reporting ─── */
/* Same global-not-__thread reasoning as the flag above: written once from the
 * extension's MINIT, on the startup thread, before any worker thread is
 * spawned, and never mutated after. The capacity is public, so the publisher
 * can prove its value fits before calling; for any other caller a longer value
 * is truncated rather than refused, because a report is not worth failing a
 * startup over. */
static char g_runtime_hooks[OXPHP_BRIDGE_RUNTIME_HOOKS_MAX] = "";

void oxphp_bridge_set_runtime_hooks(const char *csv) {
    if (csv == NULL) {
        g_runtime_hooks[0] = '\0';
        return;
    }
    snprintf(g_runtime_hooks, sizeof(g_runtime_hooks), "%s", csv);
}

const char *oxphp_bridge_get_runtime_hooks(void) {
    return g_runtime_hooks;
}

/* ─── HTTP Request Data Accessors ─── */
static oxphp_req_str_fn_t     g_req_method_fn = NULL;
static oxphp_req_str_fn_t     g_req_path_fn = NULL;
static oxphp_req_str_fn_t     g_req_full_uri_fn = NULL;
static oxphp_req_str_fn_t     g_req_scheme_fn = NULL;
static oxphp_req_str_fn_t     g_req_host_fn = NULL;
static oxphp_req_u16_fn_t     g_req_port_fn = NULL;
static oxphp_req_str_fn_t     g_req_query_string_fn = NULL;
static oxphp_req_str_key_fn_t g_req_header_fn = NULL;
static oxphp_req_str_key_fn_t g_req_cookie_fn = NULL;
static oxphp_req_str_fn_t     g_req_ip_fn = NULL;
static oxphp_req_str_fn_t     g_req_protocol_version_fn = NULL;
static oxphp_req_double_fn_t  g_req_start_time_fn = NULL;
static oxphp_req_bool_fn_t    g_req_is_secure_fn = NULL;
static oxphp_req_str_fn_t     g_req_content_type_fn = NULL;
static oxphp_req_pairs_fn_t   g_req_headers_all_fn = NULL;
static oxphp_req_pairs_fn_t   g_req_cookies_all_fn = NULL;
static oxphp_req_body_fn_t    g_req_body_fn = NULL;
static oxphp_req_u64_fn_t     g_req_seq_fn = NULL;
static oxphp_req_str_fn_t     g_req_script_name_fn = NULL;
static oxphp_req_str_fn_t     g_req_script_filename_fn = NULL;
static oxphp_req_str_fn_t     g_req_path_info_fn = NULL;
static oxphp_req_u16_fn_t     g_req_remote_port_fn = NULL;
static oxphp_req_str_fn_t     g_req_denied_pattern_fn = NULL;
static oxphp_req_str_fn_t     g_req_trace_id_fn = NULL;
static oxphp_req_str_fn_t     g_req_span_id_fn = NULL;
static oxphp_req_str_fn_t     g_req_parent_span_id_fn = NULL;
static oxphp_req_str_fn_t     g_req_traceparent_fn = NULL;

void oxphp_bridge_set_request_accessors(
    oxphp_req_str_fn_t      method_fn,
    oxphp_req_str_fn_t      path_fn,
    oxphp_req_str_fn_t      full_uri_fn,
    oxphp_req_str_fn_t      scheme_fn,
    oxphp_req_str_fn_t      host_fn,
    oxphp_req_u16_fn_t      port_fn,
    oxphp_req_str_fn_t      query_string_fn,
    oxphp_req_str_key_fn_t  header_fn,
    oxphp_req_str_key_fn_t  cookie_fn,
    oxphp_req_str_fn_t      ip_fn,
    oxphp_req_str_fn_t      protocol_version_fn,
    oxphp_req_double_fn_t   start_time_fn,
    oxphp_req_bool_fn_t     is_secure_fn,
    oxphp_req_str_fn_t      content_type_fn,
    oxphp_req_pairs_fn_t    headers_all_fn,
    oxphp_req_pairs_fn_t    cookies_all_fn,
    oxphp_req_body_fn_t     body_fn,
    oxphp_req_u64_fn_t      seq_fn,
    oxphp_req_str_fn_t      script_name_fn,
    oxphp_req_str_fn_t      script_filename_fn,
    oxphp_req_str_fn_t      path_info_fn,
    oxphp_req_u16_fn_t      remote_port_fn,
    oxphp_req_str_fn_t      denied_pattern_fn,
    oxphp_req_str_fn_t      trace_id_fn,
    oxphp_req_str_fn_t      span_id_fn,
    oxphp_req_str_fn_t      parent_span_id_fn,
    oxphp_req_str_fn_t      traceparent_fn
) {
    g_req_method_fn = method_fn;
    g_req_path_fn = path_fn;
    g_req_full_uri_fn = full_uri_fn;
    g_req_scheme_fn = scheme_fn;
    g_req_host_fn = host_fn;
    g_req_port_fn = port_fn;
    g_req_query_string_fn = query_string_fn;
    g_req_header_fn = header_fn;
    g_req_cookie_fn = cookie_fn;
    g_req_ip_fn = ip_fn;
    g_req_protocol_version_fn = protocol_version_fn;
    g_req_start_time_fn = start_time_fn;
    g_req_is_secure_fn = is_secure_fn;
    g_req_content_type_fn = content_type_fn;
    g_req_headers_all_fn = headers_all_fn;
    g_req_cookies_all_fn = cookies_all_fn;
    g_req_body_fn = body_fn;
    g_req_seq_fn = seq_fn;
    g_req_script_name_fn = script_name_fn;
    g_req_script_filename_fn = script_filename_fn;
    g_req_path_info_fn = path_info_fn;
    g_req_remote_port_fn = remote_port_fn;
    g_req_denied_pattern_fn = denied_pattern_fn;
    g_req_trace_id_fn = trace_id_fn;
    g_req_span_id_fn = span_id_fn;
    g_req_parent_span_id_fn = parent_span_id_fn;
    g_req_traceparent_fn = traceparent_fn;
}

/* Convenience wrappers — call through registered function pointers */
const char* oxphp_req_method(size_t *out_len) {
    return g_req_method_fn ? g_req_method_fn(out_len) : NULL;
}
const char* oxphp_req_path(size_t *out_len) {
    return g_req_path_fn ? g_req_path_fn(out_len) : NULL;
}
const char* oxphp_req_full_uri(size_t *out_len) {
    return g_req_full_uri_fn ? g_req_full_uri_fn(out_len) : NULL;
}
const char* oxphp_req_scheme(size_t *out_len) {
    return g_req_scheme_fn ? g_req_scheme_fn(out_len) : NULL;
}
const char* oxphp_req_host(size_t *out_len) {
    return g_req_host_fn ? g_req_host_fn(out_len) : NULL;
}
uint16_t oxphp_req_port(void) {
    return g_req_port_fn ? g_req_port_fn() : 0;
}
const char* oxphp_req_query_string(size_t *out_len) {
    return g_req_query_string_fn ? g_req_query_string_fn(out_len) : NULL;
}
const char* oxphp_req_header(const char *name, size_t name_len, size_t *out_len) {
    return g_req_header_fn ? g_req_header_fn(name, name_len, out_len) : NULL;
}
const char* oxphp_req_cookie(const char *name, size_t name_len, size_t *out_len) {
    return g_req_cookie_fn ? g_req_cookie_fn(name, name_len, out_len) : NULL;
}
const char* oxphp_req_ip(size_t *out_len) {
    return g_req_ip_fn ? g_req_ip_fn(out_len) : NULL;
}
const char* oxphp_req_protocol_version(size_t *out_len) {
    return g_req_protocol_version_fn ? g_req_protocol_version_fn(out_len) : NULL;
}
double oxphp_req_start_time(void) {
    return g_req_start_time_fn ? g_req_start_time_fn() : 0.0;
}
int oxphp_req_is_secure(void) {
    return g_req_is_secure_fn ? g_req_is_secure_fn() : 0;
}
const char* oxphp_req_content_type(size_t *out_len) {
    return g_req_content_type_fn ? g_req_content_type_fn(out_len) : NULL;
}
void oxphp_req_headers_all(oxphp_req_pairs_cb_t cb, void *user_data) {
    if (g_req_headers_all_fn) g_req_headers_all_fn(cb, user_data);
}
void oxphp_req_cookies_all(oxphp_req_pairs_cb_t cb, void *user_data) {
    if (g_req_cookies_all_fn) g_req_cookies_all_fn(cb, user_data);
}
const uint8_t* oxphp_req_body(size_t *out_len) {
    return g_req_body_fn ? g_req_body_fn(out_len) : NULL;
}
uint64_t oxphp_req_seq(void) {
    return g_req_seq_fn ? g_req_seq_fn() : 0;
}
const char* oxphp_req_script_name(size_t *out_len) {
    return g_req_script_name_fn ? g_req_script_name_fn(out_len) : NULL;
}
const char* oxphp_req_script_filename(size_t *out_len) {
    return g_req_script_filename_fn ? g_req_script_filename_fn(out_len) : NULL;
}
const char* oxphp_req_path_info(size_t *out_len) {
    return g_req_path_info_fn ? g_req_path_info_fn(out_len) : NULL;
}
uint16_t oxphp_req_remote_port(void) {
    return g_req_remote_port_fn ? g_req_remote_port_fn() : 0;
}
const char* oxphp_req_denied_pattern(size_t *out_len) {
    return g_req_denied_pattern_fn ? g_req_denied_pattern_fn(out_len) : NULL;
}
const char* oxphp_req_trace_id(size_t *out_len) {
    return g_req_trace_id_fn ? g_req_trace_id_fn(out_len) : NULL;
}
const char* oxphp_req_span_id(size_t *out_len) {
    return g_req_span_id_fn ? g_req_span_id_fn(out_len) : NULL;
}
const char* oxphp_req_parent_span_id(size_t *out_len) {
    return g_req_parent_span_id_fn ? g_req_parent_span_id_fn(out_len) : NULL;
}
const char* oxphp_req_traceparent(size_t *out_len) {
    return g_req_traceparent_fn ? g_req_traceparent_fn(out_len) : NULL;
}

/* ─── Document Root ─── */
/* Global, not __thread, for the reason the runtime hooks report above is:
 * written once on the startup thread before any PHP thread is spawned. */
static char  *g_document_root = NULL;
static size_t g_document_root_len = 0;

void oxphp_bridge_set_document_root(const char *root, size_t len) {
    free(g_document_root);
    g_document_root = NULL;
    g_document_root_len = 0;
    if (root == NULL) {
        return;
    }
    g_document_root = malloc(len + 1);
    if (g_document_root == NULL) {
        return;
    }
    memcpy(g_document_root, root, len);
    g_document_root[len] = '\0';
    g_document_root_len = len;
}

const char* oxphp_bridge_get_document_root(size_t *out_len) {
    if (out_len) {
        *out_len = g_document_root_len;
    }
    return g_document_root;
}

/* ─── Worker Mode ─── */
static oxphp_worker_wait_fn_t rust_worker_wait = NULL;
static oxphp_worker_send_fn_t rust_worker_send = NULL;
static oxphp_worker_idle_fn_t rust_worker_idle = NULL;
static oxphp_worker_loop_end_fn_t rust_worker_loop_end = NULL;

void oxphp_bridge_set_worker_callbacks(oxphp_worker_wait_fn_t wait_fn,
                                       oxphp_worker_send_fn_t send_fn,
                                       oxphp_worker_idle_fn_t idle_fn,
                                       oxphp_worker_loop_end_fn_t loop_end_fn) {
    rust_worker_wait = wait_fn;
    rust_worker_send = send_fn;
    rust_worker_idle = idle_fn;
    rust_worker_loop_end = loop_end_fn;
}

void oxphp_bridge_set_worker_mode(uint64_t max_memory_mib) {
    ctx.worker_mode = 1;
    ctx.max_memory_bytes = max_memory_mib * 1024 * 1024;  /* pre-compute to avoid per-request mul */
    ctx.requests_done = 0;
    ctx.exit_reason = 0;
    ctx.exit_memory_bytes = 0;
    ctx.exit_scheduled = false;
    ctx.exit_planned = false;
}

bool oxphp_bridge_is_worker_mode(void) {
    return ctx.worker_mode != 0;
}

void oxphp_bridge_reset_request_ctx(void) {
    wrap_after_flush = false;
    ctx.request_id[0] = '\0';
    ctx.request_time = 0.0;
    ctx.cancel_ptr = NULL;
    ctx.stream_mode = false;
    ctx.headers_sent = false;
    ctx.finished = false;
    ctx.finishing = false;
    /* Note: requests_done and worker_start_time are deliberately NOT
     * touched here — they are thread-persistent and only mutated by
     * oxphp_bridge_increment_requests_done() / set_worker_start_time(),
     * called from Rust at request start / thread boot respectively. */

    /* Free any unhandled-exception capture not popped by the send path (e.g. a
     * request whose status was forced below 500). */
    oxphp_bridge_clear_unhandled();

    /* Drop any thrown-class snapshot left by this request's throws. The Rust
     * error callback consumes it on a genuine Uncaught E_ERROR, but a request
     * that only threw-and-caught (or threw a chained/hookless exception) leaves a
     * live snapshot behind. Clearing it at this per-request choke point bounds
     * the slot to a single request, so a later request whose Uncaught fatal did
     * NOT fire the throw hook — e.g. an exception thrown without a stack frame,
     * which the engine sends straight to zend_exception_error — cannot borrow a
     * stale class from an earlier request on this thread. */
    oxphp_bridge_clear_thrown_class();
}

int oxphp_bridge_worker_wait(void) {
    /* Callbacks are guaranteed non-NULL in worker mode (set once at startup).
     * Use __builtin_expect to hint the branch predictor. */
    if (__builtin_expect(rust_worker_wait != NULL, 1)) {
        return rust_worker_wait();
    }
    return -1;
}

void oxphp_bridge_thread_idle(void) {
    if (rust_worker_idle != NULL) {
        rust_worker_idle();
    }
}

void oxphp_bridge_worker_loop_ended(void) {
    if (rust_worker_loop_end != NULL) {
        rust_worker_loop_end();
    }
}

int oxphp_bridge_worker_send_response(void) {
    if (__builtin_expect(rust_worker_send != NULL, 1)) {
        return rust_worker_send();
    }
    return -1;
}

/* ─── Fiber Scheduler Callbacks ────────────────────────── */

static oxphp_worker_try_recv_fn_t rust_worker_try_recv = NULL;
static oxphp_prepare_request_fn_t rust_prepare_request = NULL;

void oxphp_bridge_set_fiber_callbacks(
    oxphp_worker_try_recv_fn_t try_recv_fn,
    oxphp_prepare_request_fn_t prepare_fn
) {
    rust_worker_try_recv = try_recv_fn;
    rust_prepare_request = prepare_fn;
}

int oxphp_bridge_worker_try_recv(void) {
    if (__builtin_expect(rust_worker_try_recv != NULL, 1)) {
        return rust_worker_try_recv();
    }
    return 1; /* empty, not shutdown — safe fallback if callbacks not registered */
}

int oxphp_bridge_prepare_request(void) {
    if (__builtin_expect(rust_prepare_request != NULL, 1)) {
        return rust_prepare_request();
    }
    return 0;
}

void oxphp_bridge_set_cancel_ptr(_Atomic(uint8_t)* ptr) {
    ctx.cancel_ptr = ptr;
}

_Atomic(uint8_t)* oxphp_bridge_get_cancel_ptr(void) {
    return ctx.cancel_ptr;
}

oxphp_cancel_reason_t oxphp_bridge_get_cancel_reason(void) {
    if (!ctx.cancel_ptr) return OXPHP_CANCEL_NONE;
    uint8_t v = atomic_load_explicit(ctx.cancel_ptr, memory_order_relaxed);
    return (oxphp_cancel_reason_t)v;
}

bool oxphp_bridge_set_cancel_reason(oxphp_cancel_reason_t reason) {
    return oxphp_bridge_set_cancel_reason_at(ctx.cancel_ptr, reason);
}

bool oxphp_bridge_clear_cancel_reason(oxphp_cancel_reason_t reason) {
    if (!ctx.cancel_ptr || reason == OXPHP_CANCEL_NONE) return false;
    uint8_t expected = (uint8_t)reason;
    return atomic_compare_exchange_strong_explicit(
        ctx.cancel_ptr, &expected, (uint8_t)OXPHP_CANCEL_NONE,
        memory_order_relaxed, memory_order_relaxed);
}

/* CAS a specific request's cancel cell to `reason` (first-writer-wins, so an
 * in-flight ClientAbort/Timeout is not clobbered). Used by the fiber
 * scheduler's drain sweep to mark each suspended fiber's OWN cell, rather than
 * the single per-thread ctx pointer. */
bool oxphp_bridge_set_cancel_reason_at(_Atomic(uint8_t)* ptr, oxphp_cancel_reason_t reason) {
    if (!ptr || reason == OXPHP_CANCEL_NONE) return false;
    uint8_t expected = OXPHP_CANCEL_NONE;
    return atomic_compare_exchange_strong_explicit(
        ptr, &expected, (uint8_t)reason,
        memory_order_relaxed, memory_order_relaxed);
}

/* Process-global graceful-shutdown drain latch (NOT __thread — every worker
 * and the scheduler must observe it). One-way: set true once, never reset. */
static atomic_bool g_draining = false;

void oxphp_bridge_set_draining(void) {
    atomic_store_explicit(&g_draining, true, memory_order_relaxed);
}

bool oxphp_bridge_is_draining(void) {
    return atomic_load_explicit(&g_draining, memory_order_relaxed);
}

/* Second drain phase, latched when the drain deadline passes. Read by the
 * interrupt handler to self-cancel whatever request is running when the
 * broadcast vm_interrupt kick lands. One-way, like g_draining. */
static atomic_bool g_drain_hard = false;

void oxphp_bridge_set_drain_hard(void) {
    atomic_store_explicit(&g_drain_hard, true, memory_order_release);
}

bool oxphp_bridge_is_drain_hard(void) {
    return atomic_load_explicit(&g_drain_hard, memory_order_acquire);
}

void* oxphp_bridge_vm_interrupt_addr(void) {
    return ctx.vm_interrupt_addr;
}

_Thread_local _Atomic(uint64_t)* g_tick_ptr = NULL;

void oxphp_bridge_set_tick_ptr(_Atomic(uint64_t)* ptr) {
    g_tick_ptr = ptr;
}

_Thread_local _Atomic(uint64_t)* g_request_fibers_ptr = NULL;

void oxphp_bridge_set_request_fibers_ptr(_Atomic(uint64_t)* ptr) {
    g_request_fibers_ptr = ptr;
}


void oxphp_bridge_set_vm_interrupt_addr(void* addr) {
    ctx.vm_interrupt_addr = addr;
}

void oxphp_bridge_request_interrupt(void) {
    oxphp_bridge_request_interrupt_at(ctx.vm_interrupt_addr);
}

void oxphp_bridge_request_interrupt_at(void* addr) {
    /* EG(vm_interrupt) is `zend_atomic_bool` (struct wrapping _Atomic(bool)
     * under HAVE_C11_ATOMICS). Aliasing it as plain uint8_t* and writing
     * with __atomic_store_n is C11 strict-aliasing UB — works on current
     * GCC/Clang on x86_64 but not guaranteed. The Zend public API
     * zend_atomic_bool_store_ex is the supported way to mutate it
     * cross-thread (used by pcntl_signal, win32/signal.c). */
    if (addr) {
        zend_atomic_bool_store_ex((zend_atomic_bool*)addr, true);
    }
}

void oxphp_bridge_schedule_exit(void) {
    ctx.exit_scheduled = true;
    ctx.exit_planned = false;
}

void oxphp_bridge_schedule_planned_exit(void) {
    if (!ctx.exit_scheduled) {
        ctx.exit_scheduled = true;
        ctx.exit_planned = true;
    }
}

bool oxphp_bridge_is_exit_scheduled(void) {
    return ctx.exit_scheduled;
}

uint8_t oxphp_bridge_get_exit_reason(void) {
    return ctx.exit_reason;
}

uint64_t oxphp_bridge_get_requests_done(void) {
    return ctx.requests_done;
}

uint64_t oxphp_bridge_increment_requests_done(void) {
    return ++ctx.requests_done;
}

/* Per-thread cached fd for /proc/self/statm. -1 = not opened, -2 = unavailable
 * (open failed once, don't retry). Never closed: lives until thread exits, at
 * which point process exit closes it. */
static __thread int rss_statm_fd = -1;

uint64_t oxphp_bridge_get_rss_bytes(void) {
#if defined(__linux__)
    static long page_size = 0;  /* never changes within a process */
    if (page_size == 0) {
        page_size = sysconf(_SC_PAGESIZE);
        if (page_size <= 0) page_size = 4096;  /* defensive default */
    }

    if (rss_statm_fd == -1) {
        rss_statm_fd = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
        if (rss_statm_fd < 0) rss_statm_fd = -2;  /* permanently unavailable */
    }

    if (rss_statm_fd >= 0) {
        /* /proc/self/statm is ~30 bytes, 7 space-separated page counts.
         * Field #2 is resident pages. */
        char buf[64];
        if (lseek(rss_statm_fd, 0, SEEK_SET) == 0) {
            ssize_t n = read(rss_statm_fd, buf, sizeof(buf) - 1);
            if (n > 0) {
                buf[n] = '\0';
                const char *p = strchr(buf, ' ');
                if (p) {
                    unsigned long resident_pages = strtoul(p + 1, NULL, 10);
                    if (resident_pages > 0) {
                        return (uint64_t)resident_pages * (uint64_t)page_size;
                    }
                }
            }
        }
        /* read/parse failed — fall through to getrusage */
    }

    /* Fallback when /proc/self/statm is unavailable or unparseable
     * (restrictive seccomp, certain container runtimes). */
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) return 0;
    return (uint64_t)ru.ru_maxrss * 1024ULL;  /* Linux: ru_maxrss in KiB */
#elif defined(__APPLE__) && defined(__MACH__)
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) return 0;
    /* Darwin: ru_maxrss is bytes. */
    return (uint64_t)ru.ru_maxrss;
#else
    /* Unsupported OS — log once per process, then return 0 on every call.
     * Callers (Worker::rss()) treat 0 as "no info available". */
    static bool warned = false;
    if (!warned) {
        fprintf(stderr,
                "oxphp_bridge_get_rss_bytes: not supported on this OS — "
                "returning 0\n");
        warned = true;
    }
    return 0;
#endif
}

bool oxphp_bridge_get_handler_failed(void) {
    return ctx.handler_failed;
}

uint64_t oxphp_bridge_get_max_memory_bytes(void) {
    return ctx.max_memory_bytes;
}

uint64_t oxphp_bridge_get_exit_memory_bytes(void) {
    return ctx.exit_memory_bytes;
}

/* ── Bailout wrapper ── */

void oxphp_bridge_bailout(void) {
    zend_bailout();
}

/* ═══════════════════════════════════════════════════════════
 *  Exception Bridge (PHP-dependent)
 * ═══════════════════════════════════════════════════════════ */

void oxphp_throw_exception(const char *class_fqn, const char *message, int64_t code) {
    zend_class_entry *ce = NULL;
    if (class_fqn && class_fqn[0] != '\0') {
        zend_string *name = zend_string_init(class_fqn, strlen(class_fqn), 0);
        ce = zend_lookup_class(name);
        zend_string_release(name);
    }
    if (!ce) {
        /* zend_ce_runtime_exception does not exist in PHP 8.x — look up by name. */
        zend_string *rt = zend_string_init("RuntimeException", sizeof("RuntimeException") - 1, 0);
        ce = zend_lookup_class(rt);
        zend_string_release(rt);
    }
    if (!ce) {
        ce = zend_ce_exception; /* last resort */
    }
    zend_throw_exception(ce, message, (zend_long)code);
}

int oxphp_exception_pending(void) {
    return EG(exception) != NULL ? 1 : 0;
}

/* The engine leaves checking an internal function's arguments to the
 * function's own parameter parsing, so a plugin function refuses a call with
 * the errors that parsing throws: the engine builds the message from the
 * function being called, the parameter name in its arginfo and the value
 * passed. Both are no-ops with an exception already pending. */
void oxphp_throw_arg_count_error(uint32_t min_args, uint32_t max_args) {
    zend_wrong_parameters_count_error(min_args, max_args);
}

/* `expected` is the bridge's own code for the type, not the engine's
 * zend_expected_type: the engine's list is ordered by its macro and may grow
 * between PHP versions, so the Rust side cannot pin its values. */
void oxphp_throw_arg_type_error(void *args, uint32_t idx, uint32_t expected) {
    static const zend_expected_type engine[] = {
        Z_EXPECTED_STRING, Z_EXPECTED_STRING_OR_NULL,
        Z_EXPECTED_LONG, Z_EXPECTED_LONG_OR_NULL,
        Z_EXPECTED_ARRAY, Z_EXPECTED_ARRAY_OR_NULL,
    };
    if (expected >= sizeof(engine) / sizeof(engine[0])) {
        return;
    }
    zend_wrong_parameter_type_error(idx + 1, engine[expected], ((zval *)args) + idx);
}

/* Sub-design A: capture &EG(vm_interrupt) for this worker thread.
 * The address is stable for the thread's lifetime once TSRM is
 * initialised. Subsequent calls re-store the same pointer (no-op). */
void oxphp_capture_vm_interrupt(void) {
    oxphp_bridge_set_vm_interrupt_addr((void*)&EG(vm_interrupt));
}

/* Thread-local buffers for exception class name (avoids allocation) */
static __thread char exc_class_buf[256];
static __thread char exc_message_buf[4096];

void oxphp_exception_get(const char **class_out, const char **message_out, int64_t *code_out) {
    if (!EG(exception)) {
        if (class_out) *class_out = NULL;
        if (message_out) *message_out = NULL;
        if (code_out) *code_out = 0;
        return;
    }

    zend_object *exc = EG(exception);

    /* Class name */
    if (class_out) {
        const char *name = ZSTR_VAL(exc->ce->name);
        size_t len = ZSTR_LEN(exc->ce->name);
        if (len >= sizeof(exc_class_buf)) len = sizeof(exc_class_buf) - 1;
        memcpy(exc_class_buf, name, len);
        exc_class_buf[len] = '\0';
        *class_out = exc_class_buf;
    }

    /* Message — read the 'message' property directly.
     *
     * The scope is the object's own class, not zend_ce_exception. `message` and
     * `code` are protected and are declared *twice* upstream — once in
     * Exception, once in Error (PHP-8.4.18 Zend/zend_exceptions_arginfo.h,
     * register_class_Exception and register_class_Error) — and the two
     * hierarchies are unrelated. Reading an Error with Exception as the scope
     * fails is_protected_compatible_scope (Zend/zend_object_handlers.c:282-286,
     * used at :422), and because these reads are silent the failure is not an
     * error but ZEND_WRONG_PROPERTY_OFFSET → &EG(uninitialized_zval) → an empty
     * message and a zero code for every TypeError, ValueError,
     * DivisionByZeroError and the rest of the Error side. */
    if (message_out) {
        zval rv;
        zval *msg_prop = zend_read_property(
            exc->ce, exc, "message", sizeof("message") - 1, 1, &rv);
        if (msg_prop && Z_TYPE_P(msg_prop) == IS_STRING) {
            size_t len = Z_STRLEN_P(msg_prop);
            if (len >= sizeof(exc_message_buf)) len = sizeof(exc_message_buf) - 1;
            memcpy(exc_message_buf, Z_STRVAL_P(msg_prop), len);
            exc_message_buf[len] = '\0';
            *message_out = exc_message_buf;
        } else {
            exc_message_buf[0] = '\0';
            *message_out = exc_message_buf;
        }
    }

    /* Code */
    if (code_out) {
        zval rv;
        zval *code_prop = zend_read_property(
            exc->ce, exc, "code", sizeof("code") - 1, 1, &rv);
        if (code_prop && Z_TYPE_P(code_prop) == IS_LONG) {
            *code_out = (int64_t)Z_LVAL_P(code_prop);
        } else {
            *code_out = 0;
        }
    }
}

void oxphp_exception_clear(void) {
    if (EG(exception)) {
        zend_clear_exception();
    }
}

/* ═══════════════════════════════════════════════════════════
 *  Custom Object Handlers (PHP-dependent)
 *  One set of handlers per class with custom storage.
 * ═══════════════════════════════════════════════════════════ */

/* Per-class handlers array (allocated during MINIT). */
static zend_object_handlers *oxphp_custom_handlers_arr = NULL;
static int oxphp_custom_handler_capacity = 0;

/* Per-class zend_class_entry* array to map class_index -> ce.
 * Populated during MINIT to enable create_object reverse lookup. */
static zend_class_entry **oxphp_plugin_class_ces = NULL;
static int oxphp_plugin_class_ce_count = 0;

void oxphp_plugin_init_custom_objects(int class_count) {
    if (class_count <= 0) return;
    oxphp_custom_handlers_arr = calloc(class_count, sizeof(zend_object_handlers));
    oxphp_custom_handler_capacity = class_count;
    oxphp_plugin_class_ces = calloc(class_count, sizeof(zend_class_entry *));
    oxphp_plugin_class_ce_count = class_count;

    /* Initialize all handler sets from std_object_handlers */
    for (int i = 0; i < class_count; i++) {
        memcpy(&oxphp_custom_handlers_arr[i], &std_object_handlers, sizeof(zend_object_handlers));
        oxphp_custom_handlers_arr[i].offset = offsetof(oxphp_custom_object, std);
    }
}

void oxphp_plugin_set_class_ce(int index, zend_class_entry *ce) {
    if (index < 0 || index >= oxphp_plugin_class_ce_count) return;
    oxphp_plugin_class_ces[index] = ce;
}

zend_object_handlers *oxphp_plugin_get_handlers(int index) {
    if (index < 0 || index >= oxphp_custom_handler_capacity) return NULL;
    return &oxphp_custom_handlers_arr[index];
}

zend_object *oxphp_plugin_create_object(zend_class_entry *ce) {
    oxphp_custom_object *intern = zend_object_alloc(sizeof(oxphp_custom_object), ce);

    /* Find class_index by matching ce against the registered class_entry array */
    intern->class_index = 0;
    for (int i = 0; i < oxphp_plugin_class_ce_count; i++) {
        if (oxphp_plugin_class_ces[i] == ce) {
            intern->class_index = (uint32_t)i;
            break;
        }
    }

    /* Allocate Rust storage immediately so __construct can use it */
    if (storage_create_fn) {
        intern->rust_data = storage_create_fn(intern->class_index);
    } else {
        intern->rust_data = NULL;
    }

    zend_object_std_init(&intern->std, ce);
    object_properties_init(&intern->std, ce);
    intern->std.handlers = &oxphp_custom_handlers_arr[intern->class_index];
    return &intern->std;
}

void oxphp_plugin_free_object(zend_object *obj) {
    oxphp_custom_object *intern = OXPHP_OBJ(obj);
    if (intern->rust_data && storage_drop_fn) {
        /* Dropping the storage can let go of the last reference to a
         * Shared\Pool, and the pool's teardown runs $destroy on this
         * thread's idle slots, guarded: a bailout in it is held back until
         * the Rust code has returned here (see OXPHP_SHARED_RUN_GUARDED),
         * and is raised again before anything else runs. Only one held back
         * in this drop: one held back before it belongs to the C code that
         * the Rust code which reached this handler returns to, and that C
         * code raises it.
         *
         * The object is left as it is then. zend_object_std_dtor() releases
         * its properties, which can run destructors, and no userland may
         * run before the bailout is raised again. Its caller —
         * zend_objects_store_del() or the GC's free loop — has already
         * invalidated the object's handle and marked it free-called, so
         * nothing frees it twice; its memory is reclaimed with the request
         * heap.
         *
         * Weak references to the object go first, as zend_object_std_dtor()
         * lets them go first: while they live, WeakReference::get() and a
         * WeakMap hand the object to the PHP code the drop runs, although
         * its memory goes once this handler returns; and an object left
         * weakly referenced by a bailout keeps an entry in a WeakMap that
         * the GC then counts a reference short. Letting go of them can run
         * a WeakMap value's destructor, so this is skipped while a bailout
         * is held back. zend_object_std_dtor() below then lets them go,
         * destructor and all, as it did before: a bailout held back before
         * this drop is not this handler's to raise (above). */
        int pending_before = oxphp_bridge_deferred_bailout_pending();
        if (!pending_before && (GC_FLAGS(obj) & IS_OBJ_WEAKLY_REFERENCED)) {
            zend_weakrefs_notify(obj);
            GC_DEL_FLAGS(obj, IS_OBJ_WEAKLY_REFERENCED);
        }
        storage_drop_fn(intern->class_index, intern->rust_data);
        intern->rust_data = NULL;
        if (!pending_before && oxphp_bridge_take_deferred_bailout()) {
            zend_bailout();
        }
    }
    zend_object_std_dtor(&intern->std);
}

zend_object *oxphp_plugin_clone_object(zend_object *obj) {
    oxphp_custom_object *old = OXPHP_OBJ(obj);
    zend_object *new_obj = oxphp_plugin_create_object(obj->ce);
    oxphp_custom_object *new_intern = OXPHP_OBJ(new_obj);
    zend_objects_clone_members(&new_intern->std, &old->std);
    if (old->rust_data && storage_clone_fn) {
        /* Drop the default-created storage and replace with clone */
        if (new_intern->rust_data && storage_drop_fn) {
            storage_drop_fn(new_intern->class_index, new_intern->rust_data);
        }
        new_intern->rust_data = storage_clone_fn(old->class_index, old->rust_data);
    }
    return new_obj;
}

/* ── SAPI callback wrappers with cooperative cancellation check ── */

/*
 * Global (not __thread) — set once at startup by build_sapi_module() BEFORE
 * any worker threads are spawned, so no data race.  All workers share the
 * same Rust function pointers; per-request state lives in __thread ctx.
 */
static oxphp_ub_write_fn_t rust_ub_write = NULL;
static oxphp_flush_fn_t    rust_flush    = NULL;
static oxphp_client_gone_fn_t rust_client_gone = NULL;

void oxphp_bridge_set_sapi_callbacks(oxphp_ub_write_fn_t ub_write, oxphp_flush_fn_t flush,
                                     oxphp_client_gone_fn_t client_gone) {
    rust_ub_write    = ub_write;
    rust_flush       = flush;
    rust_client_gone = client_gone;
}

bool oxphp_bridge_client_gone(void) {
    return rust_client_gone != NULL && rust_client_gone() != 0;
}

/* Set once at MINIT by the extension, before any worker thread exists — same
 * pattern as the worker and SAPI callbacks above, so no synchronisation. */
static oxphp_cancel_mark_fn_t sapi_cancel_mark = NULL;

void oxphp_bridge_set_cancel_mark_fn(oxphp_cancel_mark_fn_t fn) {
    sapi_cancel_mark = fn;
}

/**
 * Check cancellation and bailout if needed.
 * Called from C — longjmp stays within C frames, never crosses Rust FFI.
 */
static inline void check_cancelled_c(void) {
    if (ctx.cancel_ptr == NULL) {
        return;
    }
    oxphp_cancel_reason_t reason = (oxphp_cancel_reason_t)
        atomic_load_explicit(ctx.cancel_ptr, memory_order_relaxed);
    if (reason == OXPHP_CANCEL_NONE) {
        return;
    }
    /* Say what this bailout is before making it. It carries no message and no
     * mark of its own, so whoever catches it sees what a fatal looks like —
     * and the worker's consecutive-error breaker retires a worker over three
     * of those. The SAPI's marker is what keeps a request the server ended
     * from being read as a handler that failed. */
    /* And ask whether this write should end the request. A client that has
     * gone is a cancellation that often must not: ending a request here
     * is a longjmp, and a longjmp never re-enters the VM, so no `finally` on
     * the way out is ever reached. In worker mode the thread outlives the
     * request, so anything the script had marked on it would stay marked for
     * every request after this one. Destructors are not the gap — the frames
     * this bailout abandons are walked afterwards and their locals released,
     * which runs them, late and by the worker rather than by the request.
     * `finally` has nothing that does the same for it. The SAPI's answer: a
     * request that called ignore_user_abort(true) writes on, and so does any
     * worker-mode request that is not streaming; a worker-mode stream, or a
     * request outside worker mode, that did not make that call is still ended
     * here, as PHP ends it. A request a drain has raised its interrupt for
     * writes on too, by its own `echo`, until the interrupt ends it. With no
     * callback registered
     * the old answer stands. */
    if (sapi_cancel_mark != NULL && sapi_cancel_mark(reason) == 0) {
        return;
    }
    zend_bailout();
}

size_t oxphp_bridge_ub_write(const char *str, size_t str_length) {
    check_cancelled_c();
    if (rust_ub_write) {
        return rust_ub_write(str, str_length);
    }
    return 0;
}

/* How long a flush that found its stream's queue full stays parked before it
 * looks again. Parked on the descriptor its stream hands back, it is resumed
 * as soon as the client takes a chunk, and the last interval only bounds how
 * long a client that has stopped reading keeps it from seeing that its
 * request is to stop. With no descriptor to park on, the park is timed
 * instead, doubling from the first interval to the last. */
#define OXPHP_FLUSH_PARK_FIRST_US 1000
#define OXPHP_FLUSH_PARK_LAST_US  16000

static int oxphp_flush_park(int room_fd, uint64_t duration_us);

/* Whether a flush may wait for room in its stream's queue: not once PHP has
 * marked the request's connection aborted or timed out, and not while the
 * engine reports memory_limit exhausted. The time limit marks it as its timer
 * fires, ahead of the interrupt that ends the request where the engine next
 * looks for one — once the call that flushed has returned, or after an echo at
 * the next call or loop iteration — which a flush still waiting for room would
 * hold off for as long as the client did not read. The report of
 * memory_limit is made with the limit set aside on the heap, and the heap is
 * the thread's: parked there, the request would leave every other request on
 * the thread allocating with no limit, and waiting on the thread instead would
 * hold them all for a request about to end. The output stays in the response
 * buffer with any other output not flushed yet. */
static bool oxphp_flush_may_wait(void) {
    return PG(connection_status) == PHP_CONNECTION_NORMAL
        && !zend_alloc_in_memory_limit_error_reporting();
}

void oxphp_bridge_flush(void *server_context) {
    check_cancelled_c();
    if (rust_flush) {
        /* A stream's flush is where its headers go out, so PHP is told here,
         * as PHP-FPM's flush tells it: headers_sent() turns true, the default
         * Content-Type and a header_register_callback() callback join the
         * headers first. Called here rather than from the Rust side because
         * the callback is userland, and may end the request with a bailout. */
        if (ctx.stream_mode) {
            sapi_send_headers();
        }
        /* A stream whose queue is full hands its output back rather than
         * waiting for room, and the wait is made here: by parking the request
         * where it can be parked, so that the worker runs its other requests
         * meanwhile, and the client the stream waits for may be one of them.
         * A drain, a cancellation and the time limit reach the park as they
         * reach a sleep. The park is made after the Rust side has returned,
         * so the bailout a drain ends it with crosses none of the flush's Rust
         * frames. Where no park is possible the Rust side waits on the thread,
         * and stops for the same reasons. */
        uint64_t step_us = OXPHP_FLUSH_PARK_FIRST_US;
        int room_fd = -1;
        while (rust_flush(server_context, 0, &room_fd) && oxphp_flush_may_wait()) {
            int rc = oxphp_flush_park(room_fd, step_us);
            if (rc == 0) {
                rust_flush(server_context, 1, &room_fd);
                break;
            }
            if (rc != 1) {
                /* Cancelled, or unwinding with an exception pending: the
                 * output waits for the next flush, or for the end of the
                 * request. */
                break;
            }
            if (step_us < OXPHP_FLUSH_PARK_LAST_US) {
                step_us *= 2;
            }
        }
        oxphp_wrap_after_flush();
        /* A flush is also where a client leaving is found out: sending to a
         * stream whose client has gone, or probing a request that has not sent
         * its headers yet, records CLIENT_ABORT on the way through — after the
         * check above. The interrupt it raises does not end the request (a
         * client leaving is acted on only at a write), so this flush is asked
         * again rather than leaving it to the next one: the write that failed
         * is where PHP's own SAPIs end the request, and a stream would
         * otherwise run one more pass of its loop for nobody. Only for this
         * reason — a drain's self-cancel on this path is ended by the
         * interrupt, which marks it for what it is. */
        if (ctx.cancel_ptr != NULL
            && atomic_load_explicit(ctx.cancel_ptr, memory_order_relaxed)
                   == OXPHP_CANCEL_CLIENT_ABORT) {
            check_cancelled_c();
        }
    }
}

/* ── Running a request's scripts ──
 *
 * oxphp_run_scripts() and oxphp_run_script() are the engine's
 * php_execute_script_ex() and zend_execute_script(), as they are in 8.4.28,
 * 8.5.13 and 8.6.0, for a Linux build, with one step added:
 * oxphp_fail_request_left_by_exception() between a script's frame returning and
 * the handler set with set_exception_handler() being called. The hooks that can
 * see that moment from outside cost every user function. With zend_execute_ex
 * replaced, the VM enters each one through the replacement instead of in place,
 * and OPcache switches its JIT off. An fcall observer would need a begin handler
 * on each one: the engine asks for it at a function's first call, when the
 * function may not be the exception handler yet. An end handler on the script's
 * own frame runs too early: before the frame frees its temporaries, which can
 * still send the headers.
 * scripts/check-engine-copy.sh fails when a PHP release changes either function.
 * SYNC: php-src/main/main.c php_execute_script_ex();
 *       php-src/Zend/zend.c zend_execute_script() */

#include "main/php_main.h"

/* An exception that leaves a script fails its request even when a handler set
 * with set_exception_handler() then takes it: PHP counts that exception as
 * handled and raises no error, so a stream would end as complete. It counts only
 * once PHP has sent the headers: until then the handler still chooses the
 * status, and its response is the request's answer. PHP sends them when output
 * leaves its buffers, and a stream's flush has it send them first
 * (oxphp_bridge_flush). Read once the frame has unwound, so headers that a
 * destructor or a generator's finally block sends on the way out count too.
 * exit() unwinds through an internal exception of its own, which PHP does not
 * treat as uncaught either. */
static void oxphp_fail_request_left_by_exception(void)
{
    zend_object *ex = EG(exception);
    if (ex && !zend_is_unwind_exit(ex) && SG(headers_sent)) {
        oxphp_bridge_mark_request_failed();
    }
}

static zend_result oxphp_run_script(zend_file_handle *file_handle)
{
    zend_op_array *op_array = zend_compile_file(file_handle, ZEND_REQUIRE);
    if (file_handle->opened_path) {
        zend_hash_add_empty_element(&EG(included_files), file_handle->opened_path);
    }

    zend_result ret = SUCCESS;
    if (op_array) {
        zend_execute(op_array, NULL);
        if (ZEND_HAS_OOM()) {
            zend_handle_delayed_oom();
        }
#if PHP_VERSION_ID < 80600
        zend_exception_restore();
#endif
        if (UNEXPECTED(EG(exception))) {
            oxphp_fail_request_left_by_exception();
            if (Z_TYPE(EG(user_exception_handler)) != IS_UNDEF) {
                zend_user_exception_handler();
            }
            if (EG(exception)) {
                ret = zend_exception_error(EG(exception), E_ERROR);
            }
        }
        zend_destroy_static_vars(op_array);
        destroy_op_array(op_array);
        efree_size(op_array, sizeof(zend_op_array));
    } else {
        ret = FAILURE;
    }
    return ret;
}

static bool oxphp_run_scripts(zend_file_handle *primary_file)
{
    zend_file_handle *volatile prepend_file_p = NULL;
    zend_file_handle *volatile append_file_p = NULL;
    zend_file_handle prepend_file, append_file;
    char old_cwd[4096];
    volatile bool result = true;

    old_cwd[0] = '\0';

    zend_try {
        char realfile[MAXPATHLEN];

        PG(during_request_startup) = 0;

        if (primary_file->filename && !(SG(options) & SAPI_OPTION_NO_CHDIR)) {
            php_ignore_value(VCWD_GETCWD(old_cwd, sizeof(old_cwd) - 1));
            VCWD_CHDIR_FILE(ZSTR_VAL(primary_file->filename));
        }

        if (primary_file->filename
                && !zend_string_equals_literal(primary_file->filename, "Standard input code")
                && primary_file->opened_path == NULL
                && primary_file->type != ZEND_HANDLE_FILENAME) {
            if (expand_filepath(ZSTR_VAL(primary_file->filename), realfile)) {
                primary_file->opened_path = zend_string_init(realfile, strlen(realfile), 0);
                zend_hash_add_empty_element(&EG(included_files), primary_file->opened_path);
            }
        }

        if (PG(auto_prepend_file) && PG(auto_prepend_file)[0]) {
            zend_stream_init_filename(&prepend_file, PG(auto_prepend_file));
            prepend_file_p = &prepend_file;
        }
        if (PG(auto_append_file) && PG(auto_append_file)[0]) {
            zend_stream_init_filename(&append_file, PG(auto_append_file));
            append_file_p = &append_file;
        }
        if (PG(max_input_time) != -1) {
            zend_set_timeout(zend_ini_long("max_execution_time", sizeof("max_execution_time") - 1, 0), false);
        }

        if (prepend_file_p && result) {
            result = oxphp_run_script(prepend_file_p) == SUCCESS;
        }
        if (result) {
            result = oxphp_run_script(primary_file) == SUCCESS;
        }
        if (append_file_p && result) {
            result = oxphp_run_script(append_file_p) == SUCCESS;
        }
    } zend_catch {
        result = false;
    } zend_end_try();

    if (prepend_file_p) {
        zend_destroy_file_handle(prepend_file_p);
    }
    if (append_file_p) {
        zend_destroy_file_handle(append_file_p);
    }

    if (EG(exception)) {
        zend_try {
            zend_exception_error(EG(exception), E_ERROR);
        } zend_end_try();
    }

    if (old_cwd[0] != '\0') {
        php_ignore_value(VCWD_CHDIR(old_cwd));
    }
    return result;
}

/* The engine looks for a pending interrupt at a jump, as a user function
 * starts and after the call zend_call_function() makes, but not as a script
 * returns: zend_leave_helper does not, and zend_execute() runs a script without
 * zend_call_function() (Zend 8.4.29, 8.5.14, 8.6.1). A worker's request handler
 * is called through zend_call_function() and needs nothing more. A drain's
 * interrupt raised while a script's last statements were only writes — an
 * `echo` the write path lets through for it, or one the hard kick lands on —
 * would then first be looked at as the first shutdown function starts, and end
 * that one and every one after it. So it is looked at here, at the end of the
 * script's own code, as the engine would: it ends that code, and the shutdown
 * functions run. Past the drain deadline whatever reason the request's cell
 * holds: the hard kick ends the request under any of them
 * (oxphp_zend_interrupt_handler()). */
void oxphp_bridge_settle_drain_interrupt(void) {
    if ((oxphp_bridge_get_cancel_reason() != OXPHP_CANCEL_SHUTDOWN
         && !oxphp_bridge_is_drain_hard())
        || !zend_atomic_bool_exchange_ex(&EG(vm_interrupt), false)) {
        return;
    }
    if (zend_atomic_bool_load_ex(&EG(timed_out))) {
        zend_timeout();
    } else if (zend_interrupt_function) {
        zend_interrupt_function(EG(current_execute_data));
    }
}

/* Takes void* to avoid exposing zend_file_handle in the Rust FFI bindings.
 * Caller is responsible for passing a valid zend_file_handle pointer. */
int oxphp_execute_script_safe(void *file_handle) {
    int result = 0;
    zend_try {
        oxphp_run_scripts((zend_file_handle *)file_handle);
        oxphp_bridge_settle_drain_interrupt();
        result = 1;  /* success */
    } zend_catch {
        result = 0;  /* bailout occurred */
    } zend_end_try();
    return result;
}

#include "main/php_streams.h"  /* php_stream_*: the script's file is a PHP stream */

/* The two stream callbacks php_stream_open_for_zend_ex() installs for a script
 * it opens itself; both are static in main.c, so these are their equivalents.
 *
 * The size differs from PHP's in one case. PHP allocates as many bytes as the
 * stream says the file has, and takes only -1 for a failure. Any other negative
 * size, which a userland wrapper's stream_stat() can return, is a huge one as a
 * size_t: the allocation overflows or passes the hard memory limit, and PHP
 * ends the process.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 main/main.c php_zend_stream_fsizer(),
 *       Zend/zend_stream.c zend_stream_fixup() */
static size_t oxphp_script_stream_fsizer(void *handle) {
    php_stream *stream = (php_stream *)handle;
    php_stream_statbuf ssb;

    /* What a filter makes of the file can have another length. */
    if (stream->readfilters.head != NULL || php_stream_stat(stream, &ssb) != 0) {
        return 0;
    }
    return ssb.sb.st_size < 0 ? (size_t)-1 : (size_t)ssb.sb.st_size;
}

static void oxphp_script_stream_closer(void *handle) {
    php_stream_close((php_stream *)handle);
}

/* What reads a handle over a PHP stream; one that phar made has a reader of its own. */
#if PHP_VERSION_ID >= 80600
# define OXPHP_SCRIPT_STREAM_READER ((zend_stream_reader_t)php_stream_read)
#else
# define OXPHP_SCRIPT_STREAM_READER ((zend_stream_reader_t)_php_stream_read)
#endif

void oxphp_stream_size_guard(void *file_handle) {
    zend_file_handle *handle = (zend_file_handle *)file_handle;

    if (handle->type == ZEND_HANDLE_STREAM
        && handle->handle.stream.reader == OXPHP_SCRIPT_STREAM_READER) {
        handle->handle.stream.fsizer = oxphp_script_stream_fsizer;
    }
}

static zend_result (*oxphp_prev_stream_open)(zend_file_handle *handle);

static zend_result oxphp_size_guarded_stream_open(zend_file_handle *handle) {
    zend_result opened = oxphp_prev_stream_open(handle);

    if (opened == SUCCESS) {
        oxphp_stream_size_guard(handle);
    }
    return opened;
}

void oxphp_stream_size_guard_install(void) {
    oxphp_prev_stream_open = zend_stream_open_function;
    zend_stream_open_function = oxphp_size_guarded_stream_open;
}

/* Initialises a primary script's handle from a file the caller already opened
 * and checked, instead of leaving PHP to open the path itself. Returns 0, or -1
 * when no stream could be made, in which case `fd` is still open and the
 * caller's to close.
 *
 * open_basedir is not applied here: the engine applies it where it opens a
 * script by name, and no such open happens for a handle that is already open.
 * oxphp_script_guard_install() puts the check back where the engine has it.
 *
 * `fd` is taken over by a PHP stream that the handle owns:
 * zend_destroy_file_handle() closes it, and a request that ends first closes it
 * with the rest of the request's resources.
 *
 * The handle has the shape php_stream_open_for_zend_ex() gives a script it
 * opens by name — a ZEND_HANDLE_STREAM over a php_stream — because that is the
 * shape the engine's extensions are written against, not a FILE*. phar replaces
 * the handle of a script whose name contains ".phar" and closes the old one only
 * if it is a stream handle, so a FILE* would be left open by every request that
 * runs a tar or zip phar; and stdio's fread cannot tell the engine a read
 * failed, where the stream reader can, so a script whose read fails would run as
 * whatever was read before the failure — the empty file, if the first read
 * fails — instead of failing the request.
 *
 * `path` is the location the caller found the open file at, symlinks resolved.
 * It is set as the handle's `filename` and as its `opened_path`, so that
 * everything the engine works out from the handle by name names the file that
 * was checked rather than whatever the requested path points at by the time it
 * looks: OPcache looks the script up by `filename` and by `opened_path`;
 * oxphp_run_scripts() changes into the directory of `filename`; and when
 * `opened_path` is unset it derives one from `filename` with expand_filepath(),
 * which resolves symlinks by name through the realpath cache — a different file
 * from the open one if the link has moved. `opened_path` is also what `__FILE__`
 * and get_included_files() report. SCRIPT_FILENAME does not come from the
 * handle: the SAPI sets it from the requested path.
 *
 * Takes void* for the same reason as oxphp_execute_script_safe. Call it inside
 * a request: the stream and `opened_path` are allocated from the request. */
int oxphp_file_handle_init_fd(void *file_handle, int fd, const char *path) {
    zend_file_handle *handle = (zend_file_handle *)file_handle;
    /* The descriptor is freshly opened, so its offset is 0 — what the engine
     * tells the stream for a file it opens itself. */
    php_stream *stream = _php_stream_fopen_from_fd(fd, "rb", NULL, true STREAMS_CC);

    if (stream == NULL) {
        return -1;
    }
    memset(handle, 0, sizeof(*handle));
    handle->type = ZEND_HANDLE_STREAM;
    handle->filename = zend_string_init(path, strlen(path), 0);
    handle->opened_path = zend_string_init(path, strlen(path), 0);
    handle->handle.stream.handle = stream;
    handle->handle.stream.reader = OXPHP_SCRIPT_STREAM_READER;
    handle->handle.stream.fsizer = oxphp_script_stream_fsizer;
    handle->handle.stream.closer = oxphp_script_stream_closer;
    handle->handle.stream.isatty = 0;
    /* A stream still open when the request ends is closed without a notice. */
    php_stream_auto_cleanup(stream);
    /* The zend stream layer reads the whole file in large chunks itself. */
    php_stream_set_option(stream, PHP_STREAM_OPTION_READ_BUFFER, PHP_STREAM_BUFFER_NONE, NULL);
    return 0;
}

/* open_basedir for the primary script.
 *
 * The engine checks open_basedir where it opens a script by name, in the
 * plain-files wrapper, and does so inside zend_compile_file() — after
 * oxphp_run_scripts() has changed into the script's directory and run
 * auto_prepend_file. A script handed over as an open file never goes through
 * that open, so it is checked here, at the same moment: relative open_basedir
 * entries such as "." resolve against the directory the engine changed into, and
 * an open_basedir that auto_prepend_file narrowed with ini_set() applies to the
 * script it prepends to. The check sits in front of OPcache, so a script it
 * holds is checked too.
 *
 * Only the handle oxphp_file_handle_init_fd() made is looked at — recognised by
 * its closer; includes, the prepended and appended files and everything else
 * pass straight through.
 *
 * A refusal is reported the way the engine reports a primary script it cannot
 * open: it opens the path by name, which open_basedir refuses with its own
 * warnings, then raises the fatal error that compile_file() raises after a
 * failed open, which sets the response status and bails out. As in
 * compile_file(), no fatal error is raised while an exception is pending (an
 * error handler may have thrown one from the warnings); the op_array is NULL
 * then and the caller reports the exception.
 *
 * Whatever that open yields is closed unused. open_basedir refused the path an
 * instant ago, so a file opened by name now means the path was swapped in
 * between, and the file this request may run is the one that was opened and
 * checked. */
static zend_op_array *(*oxphp_prev_compile_file)(zend_file_handle *file_handle, int type);

static zend_op_array *oxphp_script_guard_compile_file(zend_file_handle *file_handle, int type) {
    if (file_handle->type == ZEND_HANDLE_STREAM
        && file_handle->handle.stream.closer == oxphp_script_stream_closer
        && php_check_open_basedir_ex(ZSTR_VAL(file_handle->filename), 0) != 0) {
        zend_file_handle probe;

        zend_stream_init_filename(&probe, ZSTR_VAL(file_handle->filename));
        php_stream_open_for_zend_ex(&probe, USE_PATH | REPORT_ERRORS | STREAM_OPEN_FOR_INCLUDE);
        zend_destroy_file_handle(&probe);
        if (!EG(exception)) {
            zend_message_dispatcher(
                type == ZEND_REQUIRE ? ZMSG_FAILED_REQUIRE_FOPEN : ZMSG_FAILED_INCLUDE_FOPEN,
                ZSTR_VAL(file_handle->filename));
        }
        return NULL;
    }
    return oxphp_prev_compile_file(file_handle, type);
}

/* Puts the open_basedir check above in front of whatever compiles files —
 * OPcache's hook, when it is loaded — so call it after php_module_startup(),
 * once, before any worker thread runs. Idempotent. */
void oxphp_script_guard_install(void) {
    if (zend_compile_file == oxphp_script_guard_compile_file) {
        return;
    }
    oxphp_prev_compile_file = zend_compile_file;
    zend_compile_file = oxphp_script_guard_compile_file;
}

/* Closes every persistent resource this thread opened — pooled PDO connections,
 * mysqli `p:` links, pfsockopen() streams — by destroying the thread's own
 * EG(persistent_list).
 *
 * For a worker thread PHP destroys this list only in zend_shutdown(), which
 * covers the calling thread and every thread still registered with TSRM at that
 * point. A worker thread that exits earlier releases its TSRM block with
 * ts_free_thread(), and that does not touch the list (executor_globals_dtor
 * frees the ini directives and constants only), so its connections would stay
 * open in the process with nothing left that could reach them.
 *
 * Called on the exiting thread itself, after its last php_request_shutdown() and
 * immediately before ts_free_thread(). The list is left destroyed, not empty, so
 * nothing on this thread may use PHP between the two calls. The body is
 * zend_destroy_rsrc_list(), which libphp does not export. */
void oxphp_bridge_destroy_persistent_list(void) {
    zend_hash_graceful_reverse_destroy(&EG(persistent_list));
}

/* Deletes the POSIX timer the thread keeps for max_execution_time, if it still
 * has one. PHP deletes it only in shutdown_executor(), and ts_free_thread()
 * does not (PHP 8.4.28, 8.5.13, 8.6.0), so a thread whose last
 * php_request_startup() failed, with no request shutdown after it, would leave
 * its timer to the process until the process exits.
 *
 * Called on the exiting thread, just before oxphp_bridge_destroy_persistent_list().
 *
 * SYNC: php-src Zend/zend_max_execution_timer.c zend_max_execution_timer_shutdown(),
 * which libphp does not export. */
void oxphp_bridge_delete_execution_timer(void) {
#ifdef ZEND_MAX_EXECUTION_TIMERS
    if (EG(pid) != getpid()) {
        return;
    }
    EG(pid) = 0;
    timer_delete(EG(max_execution_timer_timer));
#endif
}

/* ─── Request Shutdown Guard ───────────────────────────────── */

/* From PHP 8.4.28 / 8.5.13, zend_deactivate_modules() calls _exit(1) when a
 * bailout cuts a module's RSHUTDOWN short (GHSA-g3vh-838c-65v7): the module's
 * globals may still point into the request heap the shutdown goes on to free.
 * That costs FPM one child; here every PHP thread shares the process. The
 * guard catches the bailout around each module's RSHUTDOWN, lets the shutdown
 * go on as PHP 8.4.27 did, and records the module for the thread, which must
 * then serve no further request: in ZTS the suspect globals are the thread's
 * own. An OS resource only those globals still hold, such as a session file's
 * lock, outlives the thread. */

typedef struct {
    zend_result (*original)(SHUTDOWN_FUNC_ARGS);
    const char *name;
} oxphp_rshutdown_entry;

/* Indexed by module_number, the one thing the engine tells a module's RSHUTDOWN
 * about the module. Written before any other thread runs PHP, read-only after. */
static oxphp_rshutdown_entry *rshutdown_entries = NULL;

static __thread const char *rshutdown_interrupted = NULL;

static zend_result oxphp_guarded_request_shutdown(SHUTDOWN_FUNC_ARGS) {
    const oxphp_rshutdown_entry *entry = &rshutdown_entries[module_number];
    volatile zend_result rc = FAILURE;

    zend_try {
        rc = entry->original(type, module_number);
    } zend_catch {
        if (rshutdown_interrupted == NULL) {
            rshutdown_interrupted = entry->name;
        }
    } zend_end_try();
    return rc;
}

int oxphp_bridge_guard_request_shutdown(const char **first_unguarded) {
    zend_module_entry *module;
    int max_number = -1;
    int unguarded = 0;

    *first_unguarded = NULL;
    /* A second pass would save the trampoline as an original and recurse. */
    if (rshutdown_entries != NULL) {
        return 0;
    }
    ZEND_HASH_MAP_FOREACH_PTR(&module_registry, module) {
        if (module->request_shutdown_func != NULL && module->module_number > max_number) {
            max_number = module->module_number;
        }
    } ZEND_HASH_FOREACH_END();
    if (max_number < 0) {
        return 0;
    }
    rshutdown_entries = calloc((size_t)max_number + 1, sizeof(*rshutdown_entries));

    ZEND_HASH_MAP_FOREACH_PTR(&module_registry, module) {
        if (module->request_shutdown_func == NULL) {
            continue;
        }
        /* A module number can repeat: the engine numbers a module by the
         * registry's size, which shrinks when a module missing a required
         * dependency is dropped at startup. The trampoline could not tell the
         * two apart, so the later one keeps its own RSHUTDOWN. */
        if (rshutdown_entries == NULL
            || rshutdown_entries[module->module_number].original != NULL) {
            if (*first_unguarded == NULL) {
                *first_unguarded = module->name;
            }
            unguarded++;
            continue;
        }
        rshutdown_entries[module->module_number].original = module->request_shutdown_func;
        rshutdown_entries[module->module_number].name = module->name;
        /* The engine reads the pointer from the entry each time it calls it,
         * through module_registry and module_request_shutdown_handlers alike. */
        module->request_shutdown_func = oxphp_guarded_request_shutdown;
    } ZEND_HASH_FOREACH_END();
    return unguarded;
}

const char *oxphp_bridge_take_interrupted_request_shutdown(void) {
    const char *name = rshutdown_interrupted;

    rshutdown_interrupted = NULL;
    return name;
}

/* ─── Async Dispatch Function Pointers ─────────────────────── */

/*
 * Global (not __thread) — set once at startup BEFORE any worker threads
 * are spawned, so no data race. Same pattern as worker callbacks.
 */
static oxphp_async_dispatch_fn_t rust_async_dispatch = NULL;
static oxphp_await_dispatch_fn_t rust_await_dispatch = NULL;
static oxphp_await_race_dispatch_fn_t rust_await_race_dispatch = NULL;
static oxphp_await_any_dispatch_fn_t rust_await_any_dispatch = NULL;

void oxphp_bridge_set_async_dispatch(oxphp_async_dispatch_fn_t fn) {
    rust_async_dispatch = fn;
}

void oxphp_bridge_set_await_dispatch(oxphp_await_dispatch_fn_t fn) {
    rust_await_dispatch = fn;
}

void oxphp_bridge_set_await_race_dispatch(oxphp_await_race_dispatch_fn_t fn) {
    rust_await_race_dispatch = fn;
}

void oxphp_bridge_set_await_any_dispatch(oxphp_await_any_dispatch_fn_t fn) {
    rust_await_any_dispatch = fn;
}

static oxphp_fiber_await_fn_t sapi_fiber_await = NULL;

void oxphp_bridge_set_fiber_await(oxphp_fiber_await_fn_t fn) {
    sapi_fiber_await = fn;
}

static oxphp_fiber_yield_fn_t sapi_fiber_yield = NULL;

void oxphp_bridge_set_fiber_yield(oxphp_fiber_yield_fn_t fn) {
    sapi_fiber_yield = fn;
}

static oxphp_fiber_sleep_fn_t sapi_fiber_sleep = NULL;

void oxphp_bridge_set_fiber_sleep(oxphp_fiber_sleep_fn_t fn) {
    sapi_fiber_sleep = fn;
}

static oxphp_fiber_fd_wait_fn_t sapi_fiber_fd_wait = NULL;

void oxphp_bridge_set_fiber_fd_wait(oxphp_fiber_fd_wait_fn_t fn) {
    sapi_fiber_fd_wait = fn;
}

/* The park behind oxphp_bridge_flush's wait for room: on `room_fd` where the
 * stream offers one, and otherwise — or where the scheduler cannot watch it —
 * the fiber sleep for `duration_us`. Called from C, with none of the flush's
 * Rust frames between it and the engine.
 * Not with an exception pending in a request fiber that can park: an output
 * handler that threw on the way here, whose output PHP then hands on without it
 * and flushes. Zend does not carry EG(exception) across a fiber switch, and the
 * scheduler clears what it finds pending once the fiber has parked. The wait
 * on `room_fd` sets the exception aside for the suspension and puts it back;
 * the fiber sleep does not, and a flush that slept would come back with the
 * exception gone and the script carry on as though the handler had returned.
 * The flush does not wait there at all: the
 * output is left for the next flush, or for the end of the request, which hands
 * it to the stream without waiting. Waiting on the thread would keep the
 * exception too, but hold every other request on the thread until the client
 * read.
 * Not while the engine is compiling — a diagnostic it displays mid-compilation
 * into a stream that flushes implicitly gets here — since some of the
 * compiler's state is the thread's and a compilation that starts does not set
 * it aside: a script another request on the thread compiled meanwhile would be
 * compiled inside the class this compilation is in, with its loop and delayed
 * opline stacks — what the engine itself sets aside before it calls a user
 * error handler mid-compilation. The flush waits on the thread there instead.
 * The engine says it is not compiling while a user error handler runs, though,
 * and still while it displays a warning such a handler declined by returning
 * false, so a flush from either parks mid-compilation, as a sleep inside such
 * a handler does.
 * Returns what the wait returns, 0 where it does not park, and -1 where the
 * flush is not to wait. */
static int oxphp_flush_park(int room_fd, uint64_t duration_us) {
    if (EG(exception) != NULL && oxphp_bridge_in_fiber() == OXPHP_IN_FIBER_CAN_PARK) {
        return -1;
    }
    if (zend_is_compiling()) {
        return 0;
    }
    if (room_fd >= 0 && sapi_fiber_fd_wait != NULL) {
        int rc = sapi_fiber_fd_wait(room_fd, OXPHP_FLUSH_PARK_LAST_US);
        if (rc != 0) {
            return rc;
        }
    }
    return sapi_fiber_sleep != NULL ? sapi_fiber_sleep(duration_us) : 0;
}

static oxphp_task_trace_fn_t sapi_task_trace = NULL;

void oxphp_bridge_set_task_trace_getter(oxphp_task_trace_fn_t fn) {
    sapi_task_trace = fn;
}

const void *oxphp_bridge_current_task_trace(void) {
    return sapi_task_trace != NULL ? sapi_task_trace() : NULL;
}

static oxphp_in_fiber_check_fn_t sapi_in_fiber_check = NULL;

void oxphp_bridge_set_in_fiber_check(oxphp_in_fiber_check_fn_t fn) {
    sapi_in_fiber_check = fn;
}

int oxphp_bridge_in_fiber(void) {
    /* The only authoritative answer lives in the SAPI: it owns the
     * `oxphp_current_fiber` __thread pointer that `oxphp_bridge_fiber_await`
     * keys off. */
    if (sapi_in_fiber_check != NULL) {
        return sapi_in_fiber_check();
    }
    return OXPHP_IN_FIBER_NO;
}

static oxphp_request_end_check_fn_t sapi_request_end_check = NULL;

void oxphp_bridge_set_request_end_check(oxphp_request_end_check_fn_t fn) {
    sapi_request_end_check = fn;
}

int oxphp_bridge_request_end_pending(void) {
    if (sapi_request_end_check != NULL) {
        return sapi_request_end_check();
    }
    return 0;
}

static void (*sapi_decorator_abandon)(void) = NULL;

void oxphp_bridge_set_decorator_abandon(void (*fn)(void)) {
    sapi_decorator_abandon = fn;
}

void oxphp_bridge_decorator_abandon(void) {
    if (sapi_decorator_abandon != NULL) {
        sapi_decorator_abandon();
    }
}

/* ─── Async-task fiber scheduler callbacks ─────────────────── */

/* Set once at startup (MINIT) before any worker threads spawn — same
 * non-__thread, no-data-race pattern as the other SAPI callbacks. */
static oxphp_async_sched_spawn_fn_t   sched_async_spawn   = NULL;
static oxphp_async_sched_tick_fn_t    sched_async_tick    = NULL;
static oxphp_async_sched_poll_fn_t    sched_async_poll    = NULL;
static oxphp_async_sched_release_fn_t sched_async_release = NULL;
static oxphp_async_sched_cancel_fn_t  sched_async_cancel  = NULL;
static oxphp_async_sched_drain_fn_t   sched_async_drain   = NULL;

void oxphp_bridge_set_async_sched_callbacks(
    oxphp_async_sched_spawn_fn_t spawn,
    oxphp_async_sched_tick_fn_t tick,
    oxphp_async_sched_poll_fn_t poll,
    oxphp_async_sched_release_fn_t release,
    oxphp_async_sched_cancel_fn_t cancel,
    oxphp_async_sched_drain_fn_t drain
) {
    sched_async_spawn   = spawn;
    sched_async_tick    = tick;
    sched_async_poll    = poll;
    sched_async_release = release;
    sched_async_cancel  = cancel;
    sched_async_drain   = drain;
}

int64_t oxphp_bridge_async_spawn(
    void *op_array, void *static_vars, int bind_this,
    uint32_t argc, void *args, void *cancel_cell, int code_in_request_memory,
    const void *task_trace
) {
    if (sched_async_spawn != NULL) {
        return sched_async_spawn(op_array, static_vars, bind_this, argc, args, cancel_cell,
                                 code_in_request_memory, task_trace);
    }
    return -1; /* no scheduler registered */
}

int oxphp_bridge_async_tick(void) {
    if (sched_async_tick != NULL) {
        return sched_async_tick();
    }
    return -1;
}

int64_t oxphp_bridge_async_poll_completed(
    void **out_retval, const char **out_exc_class, const char **out_exc_message
) {
    if (sched_async_poll != NULL) {
        return sched_async_poll(out_retval, out_exc_class, out_exc_message);
    }
    return -1;
}

void oxphp_bridge_async_release(int64_t fiber_id) {
    if (sched_async_release != NULL) {
        sched_async_release(fiber_id);
    }
}

int oxphp_bridge_async_cancel(int64_t fiber_id) {
    if (sched_async_cancel != NULL) {
        return sched_async_cancel(fiber_id);
    }
    return 0;
}

uint64_t oxphp_bridge_async_drain_output(void) {
    if (sched_async_drain != NULL) {
        return sched_async_drain();
    }
    return 0; /* no scheduler registered */
}

static void oxphp_publish_map_ptr_last(void);

/*
 * Without OPcache the literals of a request's code are counted values in that
 * request's memory, shared by every thread that runs the code: a task's thread
 * would count its copies on them and list them as its own garbage roots. The
 * thread that compiled the code gives them, before a task's thread sees it, the
 * form OPcache gives the literals it stores (zend_persist_zval,
 * ext/opcache/zend_persist.c): zvals that copy without counting, arrays a
 * writer copies first, strings flagged interned. This and the engine code cited
 * below were read from PHP 8.4.26 and 8.5.11.
 *
 * Nothing releases them after that, since an uncounted copy may outlive the
 * code: the end of the request frees them with its memory. Code compiled again
 * and again inside a request that does not end — Worker mode's, or the one an
 * async worker thread keeps open for its lifetime — leaves its literals behind
 * each time.
 */
static void oxphp_op_array_make_literals_immutable(zend_op_array *op);

static void oxphp_make_literal_immutable(zval *zv);

static void oxphp_make_ast_literals_immutable(zend_ast *ast) {
    if (!ast) {
        return;
    }
    if (ast->kind == ZEND_AST_ZVAL || ast->kind == ZEND_AST_CONSTANT) {
        oxphp_make_literal_immutable(&((zend_ast_zval *)ast)->val);
        return;
    }
#if PHP_VERSION_ID >= 80500
    if (ast->kind == ZEND_AST_OP_ARRAY) {
        oxphp_op_array_make_literals_immutable(zend_ast_get_op_array(ast)->op_array);
        return;
    }
#endif
    if (zend_ast_is_list(ast)) {
        zend_ast_list *list = zend_ast_get_list(ast);
        for (uint32_t i = 0; i < list->children; i++) {
            oxphp_make_ast_literals_immutable(list->child[i]);
        }
        return;
    }
    if (zend_ast_is_special(ast)) {
        return;
    }
    for (uint32_t i = 0; i < zend_ast_get_num_children(ast); i++) {
        oxphp_make_ast_literals_immutable(ast->child[i]);
    }
}

static void oxphp_make_literal_immutable(zval *zv) {
    if (!Z_REFCOUNTED_P(zv)) {
        return;
    }
    switch (Z_TYPE_P(zv)) {
        case IS_STRING:
            /* Computed now, the hash is not stored later by whichever thread
             * reads it first. */
            zend_string_hash_val(Z_STR_P(zv));
            GC_ADD_FLAGS(Z_STR_P(zv), IS_STR_INTERNED);
            break;
        case IS_ARRAY: {
            HashTable *ht = Z_ARRVAL_P(zv);
            if (GC_FLAGS(ht) & IS_ARRAY_IMMUTABLE) {
                break;
            }
            /* zend_array_dup copies an immutable array's elements without
             * counting them (Zend/zend_hash.c), so none may be counted. */
            if (HT_IS_PACKED(ht)) {
                zval *val;
                ZEND_HASH_PACKED_FOREACH_VAL(ht, val) {
                    oxphp_make_literal_immutable(val);
                } ZEND_HASH_FOREACH_END();
            } else {
                Bucket *p;
                ZEND_HASH_MAP_FOREACH_BUCKET(ht, p) {
                    /* A key OPcache interned lies in its shared memory, which
                     * opcache.protect_memory=1 keeps read-only. */
                    if (p->key && !ZSTR_IS_INTERNED(p->key)) {
                        GC_ADD_FLAGS(p->key, IS_STR_INTERNED);
                    }
                    oxphp_make_literal_immutable(&p->val);
                } ZEND_HASH_FOREACH_END();
            }
            /* SEPARATE_ARRAY writes in place to an array counted once, so
             * OPcache sets the count to 2. Copies this thread took before still
             * count theirs and release them later, so one is added to them
             * instead: with the literal's own, which nothing releases now, the
             * count stays at 2 or more, also while this thread's collector
             * subtracts those copies' references. */
            GC_ADDREF(ht);
            GC_ADD_FLAGS(ht, IS_ARRAY_IMMUTABLE);
            /* zend_hash_compare (Zend/zend_hash.c) checks this flag on any
             * array but clears it only on a mutable one, and a comparison of
             * this array can be what runs the dispatch. A literal cannot hold
             * itself, so the check has nothing to find. */
            GC_DEL_FLAGS(ht, GC_PROTECTED);
            break;
        }
        case IS_CONSTANT_AST:
            oxphp_make_ast_literals_immutable(GC_AST(Z_AST_P(zv)));
            /* zval_update_constant_with_ctx counts the expression while it
             * evaluates it unless it is immutable (Zend/zend_execute_API.c). */
            GC_ADD_FLAGS(Z_AST_P(zv), GC_IMMUTABLE);
            break;
        default:
            return;
    }
    Z_TYPE_FLAGS_P(zv) = 0;
}

/* Closures declared inside, and on PHP 8.5 those in a constant expression, run
 * from literals of their own. Arguments of the function's and its parameters'
 * attributes are copied out as literals are: Reflection and #[\Deprecated] read
 * them through zend_get_attribute_value (Zend/zend_attributes.c, 8.4.26 and
 * 8.5.11). */
static void oxphp_op_array_make_literals_immutable(zend_op_array *op) {
    for (int i = 0; i < op->last_literal; i++) {
        oxphp_make_literal_immutable(&op->literals[i]);
    }
    if (op->attributes) {
        zend_attribute *attr;
        ZEND_HASH_FOREACH_PTR(op->attributes, attr) {
            for (uint32_t i = 0; i < attr->argc; i++) {
                oxphp_make_literal_immutable(&attr->args[i].value);
            }
        } ZEND_HASH_FOREACH_END();
    }
    for (uint32_t i = 0; i < op->num_dynamic_func_defs; i++) {
        oxphp_op_array_make_literals_immutable(op->dynamic_func_defs[i]);
    }
}

/* Code without a refcount is OPcache's, whose literals have that form already.
 * The literals are allocated with the opcodes (pass_two, Zend/zend_opcode.c),
 * so opcodes in this thread's heap mean this thread may write them; code of
 * another thread's request is left alone. With PHP's allocator switched off
 * (USE_ZEND_ALLOC=0 without USE_TRACKED_ALLOC=1) or replaced by an extension's
 * handlers, the heap check finds nothing, and the literals stay counted.
 *
 * The file name is given the same form. Every op_array of a file holds the one
 * counted string (init_op_array, Zend/zend_opcode.c), and a task's thread copies
 * it, unsynchronised with this one, into whatever names where code ran: the
 * last error, a backtrace, on 8.5 a constant. Checked on its own, as a name this
 * thread did not allocate is not its to write. */
static void oxphp_make_dispatched_literals_immutable(zend_op_array *op) {
    if (op->refcount != NULL && is_zend_ptr(op->opcodes)) {
        oxphp_op_array_make_literals_immutable(op);
        zend_string *filename = op->filename;
        if (filename && !ZSTR_IS_INTERNED(filename) && is_zend_ptr(filename)) {
            zend_string_hash_val(filename);
            GC_ADD_FLAGS(filename, IS_STR_INTERNED);
        }
    }
}

int64_t oxphp_bridge_async_dispatch(
    void *op_array, void *static_vars, void *this_ptr,
    uint32_t argc, void *args, void *closure_zval
) {
    if (__builtin_expect(rust_async_dispatch != NULL, 1)) {
        oxphp_publish_map_ptr_last();
        oxphp_make_dispatched_literals_immutable((zend_op_array *)op_array);
        return rust_async_dispatch(op_array, static_vars, this_ptr, argc, args, closure_zval);
    }
    return -1;
}

int oxphp_bridge_await_dispatch(int64_t promise_id, double timeout, void *retval) {
    if (__builtin_expect(rust_await_dispatch != NULL, 1)) {
        return rust_await_dispatch(promise_id, timeout, retval);
    }
    return -1;
}

int oxphp_bridge_await_race_dispatch(
    const int64_t *promise_ids, uint32_t count, double timeout,
    int64_t *out_winner_id, void *retval
) {
    if (__builtin_expect(rust_await_race_dispatch != NULL, 1)) {
        return rust_await_race_dispatch(promise_ids, count, timeout, out_winner_id, retval);
    }
    return -1;
}

int oxphp_bridge_await_any_dispatch(
    const int64_t *promise_ids, uint32_t count, double timeout,
    int64_t *out_winner_id, void *retval
) {
    if (__builtin_expect(rust_await_any_dispatch != NULL, 1)) {
        return rust_await_any_dispatch(promise_ids, count, timeout, out_winner_id, retval);
    }
    return -1;
}

/* ─── Non-Blocking Await Poll ──────────────────────────────── */
static oxphp_await_poll_fn_t rust_await_poll = NULL;

void oxphp_bridge_set_await_poll(oxphp_await_poll_fn_t fn) {
    rust_await_poll = fn;
}

int oxphp_bridge_await_poll(int64_t promise_id) {
    if (__builtin_expect(rust_await_poll != NULL, 1)) {
        return rust_await_poll(promise_id);
    }
    return 0;
}

/* ─── Async Promise Cleanup ─────────────────────────────────── */
static oxphp_cleanup_promises_fn_t rust_cleanup_promises = NULL;

void oxphp_bridge_set_cleanup_promises(oxphp_cleanup_promises_fn_t fn) {
    rust_cleanup_promises = fn;
}

static oxphp_cleanup_promises_for_fiber_fn_t rust_cleanup_promises_for_fiber = NULL;

void oxphp_bridge_set_cleanup_promises_for_fiber(oxphp_cleanup_promises_for_fiber_fn_t fn) {
    rust_cleanup_promises_for_fiber = fn;
}

static oxphp_fiber_owns_promises_fn_t rust_fiber_owns_promises = NULL;

void oxphp_bridge_set_fiber_owns_promises(oxphp_fiber_owns_promises_fn_t fn) {
    rust_fiber_owns_promises = fn;
}

bool oxphp_bridge_fiber_owns_promises(uint64_t fiber_id) {
    return rust_fiber_owns_promises != NULL && rust_fiber_owns_promises(fiber_id);
}

/* The promise cleanups and the deferred drain below release promise results
 * and the closures promises were dispatched with. A result can hold the last
 * reference to a Shared\Pool, whose teardown runs $destroy on this thread's
 * idle slots, and a closure what it captured, whose destructor runs: both
 * guarded, with a bailout in them held back until the Rust callback has
 * returned (see OXPHP_SHARED_RUN_GUARDED). Raised again as soon as it has,
 * before anything else runs. It lands where a fatal raised at this point would
 * land anyway: in the zend_try of the window each of these runs in — a request
 * fiber's end for the per-fiber cleanup, the scheduler's finalize where it
 * repeats that cleanup, the serve loop's for the drain — and for the
 * thread-wide cleanup, which runs in RSHUTDOWN, in the one the request
 * shutdown guard puts around each module's RSHUTDOWN: a traditional thread is
 * then retired, and any other thread is already on its way out. */
static void oxphp_bridge_raise_held_back_bailout(void) {
    if (oxphp_bridge_take_deferred_bailout()) {
        zend_bailout();
    }
}

void oxphp_bridge_cleanup_outstanding_promises(void) {
    if (__builtin_expect(rust_cleanup_promises != NULL, 1)) {
        rust_cleanup_promises();
        oxphp_bridge_raise_held_back_bailout();
    }
}

void oxphp_bridge_cleanup_promises_for_fiber(uint64_t fiber_id) {
    if (__builtin_expect(rust_cleanup_promises_for_fiber != NULL, 1)) {
        rust_cleanup_promises_for_fiber(fiber_id);
        oxphp_bridge_raise_held_back_bailout();
    }
}

/* ─── Current Request Fiber Identity ────────────────────────── */
static oxphp_current_fiber_id_fn_t ext_current_fiber_id = NULL;

void oxphp_bridge_set_current_fiber_id_fn(oxphp_current_fiber_id_fn_t fn) {
    ext_current_fiber_id = fn;
}

uint64_t oxphp_bridge_current_fiber_id(void) {
    if (ext_current_fiber_id != NULL) {
        return ext_current_fiber_id();
    }
    return 0;
}

static oxphp_current_task_code_in_request_memory_fn_t ext_current_task_code_in_request_memory = NULL;

void oxphp_bridge_set_current_task_code_in_request_memory_fn(
    oxphp_current_task_code_in_request_memory_fn_t fn) {
    ext_current_task_code_in_request_memory = fn;
}

int oxphp_bridge_current_task_code_in_request_memory(void) {
    if (ext_current_task_code_in_request_memory != NULL) {
        return ext_current_task_code_in_request_memory();
    }
    return 0;
}

/* ─── Deferred Promise Drain (worker mode) ────────────────────── */
static oxphp_poll_deferred_drains_fn_t rust_poll_deferred_drains = NULL;
static oxphp_has_deferred_drains_fn_t  rust_has_deferred_drains  = NULL;

void oxphp_bridge_set_deferred_drain_callbacks(oxphp_poll_deferred_drains_fn_t poll,
                                               oxphp_has_deferred_drains_fn_t pending) {
    rust_poll_deferred_drains = poll;
    rust_has_deferred_drains  = pending;
}

void oxphp_bridge_poll_deferred_drains(void) {
    if (__builtin_expect(rust_poll_deferred_drains != NULL, 1)) {
        rust_poll_deferred_drains();
        oxphp_bridge_raise_held_back_bailout();
    }
}

int oxphp_bridge_has_deferred_drains(void) {
    if (__builtin_expect(rust_has_deferred_drains != NULL, 1)) {
        return rust_has_deferred_drains();
    }
    return 0;
}

/* ─── Async Task Scheduler: descriptor-aware idle backoff ────── */
static oxphp_async_io_backoff_fn_t ext_async_io_backoff = NULL;

void oxphp_bridge_set_async_io_backoff_fn(oxphp_async_io_backoff_fn_t fn) {
    ext_async_io_backoff = fn;
}

int oxphp_bridge_async_io_backoff(uint64_t ns) {
    if (ext_async_io_backoff != NULL) {
        return ext_async_io_backoff(ns);
    }
    return 0;
}

/* ─── Async Task Scheduler: nearest deadline it is holding ───── */
static oxphp_async_next_deadline_fn_t ext_async_next_deadline = NULL;

void oxphp_bridge_set_async_next_deadline_fn(oxphp_async_next_deadline_fn_t fn) {
    ext_async_next_deadline = fn;
}

uint64_t oxphp_bridge_async_next_deadline_ns(void) {
    if (ext_async_next_deadline != NULL) {
        return ext_async_next_deadline();
    }
    return 0; /* no extension: nothing to bound the driver's pause with */
}

/* === Async Promise: Freeze/Unfreeze === */

static void oxphp_freeze_zval_recursive(zval *zv);

int oxphp_freeze_zval(zval *zv, uint32_t *out_orig_refcount, uint32_t *out_orig_gc_flags, uint32_t *out_orig_type_flags) {
    /* Unwrap references */
    if (Z_TYPE_P(zv) == IS_REFERENCE) {
        zv = Z_REFVAL_P(zv);
    }

    switch (Z_TYPE_P(zv)) {
        case IS_ARRAY: {
            /* Separate COW-shared arrays before freezing */
            SEPARATE_ARRAY(zv);
            HashTable *ht = Z_ARRVAL_P(zv);
            *out_orig_refcount = GC_REFCOUNT(ht);
            *out_orig_gc_flags = GC_FLAGS(ht);
            *out_orig_type_flags = Z_TYPE_FLAGS_P(zv);

            GC_ADD_FLAGS(ht, IS_ARRAY_IMMUTABLE);
            GC_SET_REFCOUNT(ht, 2); /* GC_IMMUTABLE_REFCOUNT */

            zval *val;
            ZEND_HASH_FOREACH_VAL(ht, val) {
                oxphp_freeze_zval_recursive(val);
            } ZEND_HASH_FOREACH_END();
            return 0;
        }
        case IS_STRING: {
            *out_orig_refcount = 0;
            *out_orig_gc_flags = 0;
            *out_orig_type_flags = Z_TYPE_FLAGS_P(zv);
            /* Clear refcounted flag — engine skips refcount ops */
            Z_TYPE_FLAGS_P(zv) &= ~(IS_TYPE_REFCOUNTED | IS_TYPE_COLLECTABLE);
            return 0;
        }
        case IS_LONG:
        case IS_DOUBLE:
        case IS_TRUE:
        case IS_FALSE:
        case IS_NULL:
            /* Value types — no freeze needed */
            *out_orig_refcount = 0;
            *out_orig_gc_flags = 0;
            *out_orig_type_flags = 0;
            return 0;
        default:
            /* Objects, resources — cannot freeze */
            return -1;
    }
}

/* Recursive freeze for array elements */
static void oxphp_freeze_zval_recursive(zval *zv) {
    if (Z_TYPE_P(zv) == IS_REFERENCE) {
        zv = Z_REFVAL_P(zv);
    }
    if (Z_TYPE_P(zv) == IS_ARRAY) {
        HashTable *ht = Z_ARRVAL_P(zv);
        GC_ADD_FLAGS(ht, IS_ARRAY_IMMUTABLE);
        GC_SET_REFCOUNT(ht, 2);
        zval *val;
        ZEND_HASH_FOREACH_VAL(ht, val) {
            oxphp_freeze_zval_recursive(val);
        } ZEND_HASH_FOREACH_END();
    } else if (Z_TYPE_P(zv) == IS_STRING) {
        Z_TYPE_FLAGS_P(zv) &= ~(IS_TYPE_REFCOUNTED | IS_TYPE_COLLECTABLE);
    }
}

/* === Async Promise: Unfreeze === */

static void oxphp_unfreeze_zval_recursive(zval *zv);

void oxphp_unfreeze_zval(zval *zv, uint32_t orig_refcount, uint32_t orig_gc_flags, uint32_t orig_type_flags) {
    if (Z_TYPE_P(zv) == IS_REFERENCE) {
        zv = Z_REFVAL_P(zv);
    }
    switch (Z_TYPE_P(zv)) {
        case IS_ARRAY: {
            HashTable *ht = Z_ARRVAL_P(zv);
            GC_SET_REFCOUNT(ht, orig_refcount);
            /* Clear all flags then restore originals (GC_FLAGS is not an lvalue in PHP 8.4) */
            GC_DEL_FLAGS(ht, GC_FLAGS(ht));
            GC_ADD_FLAGS(ht, orig_gc_flags);
            Z_TYPE_FLAGS_P(zv) = (uint8_t)orig_type_flags;

            zval *val;
            ZEND_HASH_FOREACH_VAL(ht, val) {
                oxphp_unfreeze_zval_recursive(val);
            } ZEND_HASH_FOREACH_END();
            break;
        }
        case IS_STRING:
            Z_TYPE_FLAGS_P(zv) = (uint8_t)orig_type_flags;
            break;
        default:
            break;
    }
}

static void oxphp_unfreeze_zval_recursive(zval *zv) {
    if (Z_TYPE_P(zv) == IS_REFERENCE) {
        zv = Z_REFVAL_P(zv);
    }
    if (Z_TYPE_P(zv) == IS_ARRAY) {
        HashTable *ht = Z_ARRVAL_P(zv);
        GC_DEL_FLAGS(ht, IS_ARRAY_IMMUTABLE);
        GC_SET_REFCOUNT(ht, 1);
        zval *val;
        ZEND_HASH_FOREACH_VAL(ht, val) {
            oxphp_unfreeze_zval_recursive(val);
        } ZEND_HASH_FOREACH_END();
    } else if (Z_TYPE_P(zv) == IS_STRING) {
        Z_TYPE_FLAGS_P(zv) |= IS_TYPE_REFCOUNTED;
    }
}

/* === Async Promise: Deep Copy === */

void oxphp_deep_copy_zval(zval *dst, const zval *src) {
    switch (Z_TYPE_P(src)) {
        case IS_NULL:
        case IS_TRUE:
        case IS_FALSE:
        case IS_LONG:
        case IS_DOUBLE:
            ZVAL_COPY_VALUE(dst, src);
            break;
        case IS_STRING: {
            size_t len = Z_STRLEN_P(src);
            ZVAL_STRINGL(dst, Z_STRVAL_P(src), len);
            break;
        }
        case IS_ARRAY: {
            uint32_t count = zend_hash_num_elements(Z_ARRVAL_P(src));
            array_init_size(dst, count);
            zend_ulong idx;
            zend_string *key;
            zval *val;
            ZEND_HASH_FOREACH_KEY_VAL(Z_ARRVAL_P(src), idx, key, val) {
                zval copied;
                oxphp_deep_copy_zval(&copied, val);
                if (key) {
                    zend_string *key_copy = zend_string_init(
                        ZSTR_VAL(key), ZSTR_LEN(key), 0
                    );
                    zend_hash_add_new(Z_ARRVAL_P(dst), key_copy, &copied);
                    zend_string_release(key_copy);
                } else {
                    zend_hash_index_add_new(Z_ARRVAL_P(dst), idx, &copied);
                }
            } ZEND_HASH_FOREACH_END();
            break;
        }
        case IS_REFERENCE:
            oxphp_deep_copy_zval(dst, Z_REFVAL_P(src));
            break;
        default:
            /* Objects, resources — cannot deep copy across threads */
            ZVAL_NULL(dst);
            break;
    }
}

void oxphp_deep_free_zval(zval *zv) {
    zval_ptr_dtor(zv);
}

/* === Portable (cross-thread) serialization ===
 *
 * Serializes zvals into a flat byte buffer allocated via system malloc().
 * The buffer can cross ZTS thread boundaries safely.  The receiver calls
 * oxphp_portable_deserialize() which allocates strings/arrays via emalloc
 * on ITS OWN thread's zend_mm_heap — avoiding the cross-heap corruption
 * that oxphp_deep_copy_zval/oxphp_deep_free_zval cause.
 *
 * Wire format per zval:
 *   [1 byte type tag] [payload …]
 *
 * Type tags:
 *   0 = null, 1 = true, 2 = false, 3 = long (8 bytes),
 *   4 = double (8 bytes), 5 = string (4 bytes length + N bytes data),
 *   6 = array (4 bytes count + N×(1 byte key_type + key + value) entries),
 *       key_type: 0 = index (8 bytes ulong), 1 = string key (4 bytes len + data)
 *   7 = Shared\* wrapper (1 byte type tag + 8 bytes shared id),
 *   8 = reference to the value that follows; only in a closure's table of
 *       variables, at its top level (oxphp_portable_serialize_closure_vars())
 */

/* Growable buffer using system malloc */
typedef struct {
    unsigned char *data;
    size_t len;
    size_t cap;
} portbuf_t;

static void portbuf_init(portbuf_t *b) {
    b->cap = 256;
    b->data = (unsigned char *)malloc(b->cap);
    b->len = 0;
}

static int portbuf_ensure(portbuf_t *b, size_t extra) {
    if (b->len + extra <= b->cap) return 0;
    size_t need = b->len + extra;
    size_t ncap = b->cap * 2;
    while (ncap < need) ncap *= 2;
    unsigned char *p = (unsigned char *)realloc(b->data, ncap);
    if (!p) return -1;
    b->data = p;
    b->cap = ncap;
    return 0;
}

static void portbuf_put(portbuf_t *b, const void *src, size_t n) {
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void portbuf_u8(portbuf_t *b, uint8_t v) {
    b->data[b->len++] = v;
}

static void portbuf_u32(portbuf_t *b, uint32_t v) {
    memcpy(b->data + b->len, &v, 4);
    b->len += 4;
}

static void portbuf_u64(portbuf_t *b, uint64_t v) {
    memcpy(b->data + b->len, &v, 8);
    b->len += 8;
}

/* Forward declaration for recursive serialization */
static int portbuf_ser_zval(portbuf_t *b, const zval *zv);

/* Forward declarations for Shared\* wrapper helpers (tag 7).
 * Full definitions live near the bottom of this file alongside
 * oxphp_is_shareable. The Rust-side FFI exports below provide the
 * pointer-based handle lifecycle used by the serializer and by
 * cross-thread (de)serialization.
 *
 * Weak linkage: the bridge library is also dlopen()'d by a bare `php`
 * CLI invocation (via /usr/local/etc/php/conf.d/extension.ini), with
 * no oxphp Rust binary in the process to provide these symbols. musl
 * does eager relocation on dlopen, so non-weak references would abort
 * the load. With weak linkage the unresolved refs become NULL; the
 * call sites below are guarded by NULL checks or by semantic
 * invariants (cross-thread serialization only runs from oxphp's Rust
 * workers, never from CLI). */
extern const void *oxphp_shared_handle_clone(const void *entry_ptr) __attribute__((weak));
extern void        oxphp_shared_handle_drop(const void *entry_ptr) __attribute__((weak));
extern uint64_t    oxphp_shared_entry_id(const void *entry_ptr) __attribute__((weak));
extern const void *oxphp_shared_handle_from_id(uint64_t id) __attribute__((weak));
int oxphp_plugin_get_shared_handle(zval *obj,
                                   uint8_t *out_type_tag,
                                   const void **out_entry_ptr);
int oxphp_shared_wrapper_new(zval *out,
                             uint8_t type_tag,
                             const void *entry_ptr);

/* An array, tag 6. A reference in it is written as the value it holds, unless
 * keep_refs: then a slot of this table holding one is written as tag 8 and
 * that value, which the reader wraps in a reference of its own. */
static int portbuf_ser_table(portbuf_t *b, HashTable *ht, bool keep_refs) {
    uint32_t count = zend_hash_num_elements(ht);
    if (portbuf_ensure(b, 1 + 4) != 0) return -1;
    portbuf_u8(b, 6);
    portbuf_u32(b, count);

    zend_ulong idx;
    zend_string *key;
    zval *val;
    ZEND_HASH_FOREACH_KEY_VAL(ht, idx, key, val) {
        if (key) {
            size_t klen = ZSTR_LEN(key);
            if (portbuf_ensure(b, 1 + 4 + klen) != 0) return -1;
            portbuf_u8(b, 1); /* string key */
            portbuf_u32(b, (uint32_t)klen);
            portbuf_put(b, ZSTR_VAL(key), klen);
        } else {
            if (portbuf_ensure(b, 1 + 8) != 0) return -1;
            portbuf_u8(b, 0); /* index key */
            portbuf_u64(b, (uint64_t)idx);
        }
        const zval *item = val;
        if (keep_refs && Z_ISREF_P(item)) {
            if (portbuf_ensure(b, 1) != 0) return -1;
            portbuf_u8(b, 8);
            item = Z_REFVAL_P(item);
        }
        if (portbuf_ser_zval(b, item) != 0) return -1;
    } ZEND_HASH_FOREACH_END();
    return 0;
}

static int portbuf_ser_zval(portbuf_t *b, const zval *zv) {
    if (portbuf_ensure(b, 16) != 0) return -1;

    switch (Z_TYPE_P(zv)) {
        case IS_NULL:
        case IS_UNDEF:
            portbuf_u8(b, 0);
            break;
        case IS_TRUE:
            portbuf_u8(b, 1);
            break;
        case IS_FALSE:
            portbuf_u8(b, 2);
            break;
        case IS_LONG: {
            portbuf_u8(b, 3);
            int64_t v = (int64_t)Z_LVAL_P(zv);
            if (portbuf_ensure(b, 8) != 0) return -1;
            memcpy(b->data + b->len, &v, 8);
            b->len += 8;
            break;
        }
        case IS_DOUBLE: {
            portbuf_u8(b, 4);
            double v = Z_DVAL_P(zv);
            if (portbuf_ensure(b, 8) != 0) return -1;
            memcpy(b->data + b->len, &v, 8);
            b->len += 8;
            break;
        }
        case IS_STRING: {
            size_t slen = Z_STRLEN_P(zv);
            uint32_t slen32 = (uint32_t)slen;
            if (portbuf_ensure(b, 1 + 4 + slen) != 0) return -1;
            portbuf_u8(b, 5);
            portbuf_u32(b, slen32);
            portbuf_put(b, Z_STRVAL_P(zv), slen);
            break;
        }
        case IS_ARRAY:
            return portbuf_ser_table(b, Z_ARRVAL_P(zv), false);
        case IS_REFERENCE:
            return portbuf_ser_zval(b, Z_REFVAL_P(zv));
        case IS_OBJECT: {
            /* Only OxPHP\Shared\* wrappers cross the wire. Closures,
             * stdClass, user objects, etc. are non-Shareable — refuse
             * the value so the caller can surface a precise diagnostic
             * (BAD_RETURN / TypeException "non-serialisable value
             * (closure / resource / non-Shareable object)") instead of
             * silently coercing it to null and losing data. */
            if (!oxphp_is_shareable((void *)zv)) {
                return -1;
            }
            uint8_t     type_tag;
            const void *entry_ptr;
            if (oxphp_plugin_get_shared_handle((zval *)zv, &type_tag, &entry_ptr) != 0) {
                /* Shared\* wrapper exists but its handle is unbound
                 * (constructor not finished) — cannot encode an id. */
                return -1;
            }
            /* Need the wire id. If the Rust binary is absent (bare CLI
             * dlopen), entry_id is unresolved — can't encode. */
            if (oxphp_shared_entry_id == NULL) {
                return -1;
            }
            uint64_t shared_id = oxphp_shared_entry_id(entry_ptr);
            if (portbuf_ensure(b, 1 + 1 + 8) != 0) return -1;
            portbuf_u8(b, 7);
            portbuf_u8(b, type_tag);
            /* shared_id: u64 host-endian — intra-host transient buffer. */
            memcpy(b->data + b->len, &shared_id, 8);
            b->len += 8;
            /* No sender-side retain: the source PHP object is alive for
             * the whole serialization, so its Arc keeps the Weak in the
             * registry upgradable. The receiver gets its own strong ref
             * via oxphp_shared_handle_from_id. */
            break;
        }
        default:
            /* IS_RESOURCE and any other non-encodable type — refuse so
             * BAD_RETURN points at the value, not at the callable. */
            return -1;
    }
    return 0;
}

int oxphp_portable_serialize(const zval *args, uint32_t argc,
                             unsigned char **out_buf, size_t *out_len) {
    portbuf_t b;
    portbuf_init(&b);
    if (!b.data) return -1;

    for (uint32_t i = 0; i < argc; i++) {
        if (portbuf_ser_zval(&b, &args[i]) != 0) {
            free(b.data);
            return -1;
        }
    }
    *out_buf = b.data;
    *out_len = b.len;
    return 0;
}

/* Reader state for deserialization */
typedef struct {
    const unsigned char *data;
    size_t len;
    size_t pos;
} portrd_t;

static int portrd_u8(portrd_t *r, uint8_t *out) {
    if (r->pos >= r->len) return -1;
    *out = r->data[r->pos++];
    return 0;
}

static int portrd_u32(portrd_t *r, uint32_t *out) {
    if (r->pos + 4 > r->len) return -1;
    memcpy(out, r->data + r->pos, 4);
    r->pos += 4;
    return 0;
}

static int portrd_u64(portrd_t *r, uint64_t *out) {
    if (r->pos + 8 > r->len) return -1;
    memcpy(out, r->data + r->pos, 8);
    r->pos += 8;
    return 0;
}

static int portrd_bytes(portrd_t *r, size_t n, const unsigned char **out) {
    if (r->pos + n > r->len) return -1;
    *out = r->data + r->pos;
    r->pos += n;
    return 0;
}

/* Forward declaration for recursive deserialization */
static int portrd_deser_zval(portrd_t *r, zval *out);

static int portrd_deser_zval(portrd_t *r, zval *out) {
    uint8_t tag;
    if (portrd_u8(r, &tag) != 0) return -1;

    switch (tag) {
        case 0: /* null */
            ZVAL_NULL(out);
            break;
        case 1: /* true */
            ZVAL_TRUE(out);
            break;
        case 2: /* false */
            ZVAL_FALSE(out);
            break;
        case 3: { /* long */
            int64_t v;
            if (r->pos + 8 > r->len) return -1;
            memcpy(&v, r->data + r->pos, 8);
            r->pos += 8;
            ZVAL_LONG(out, (zend_long)v);
            break;
        }
        case 4: { /* double */
            double v;
            if (r->pos + 8 > r->len) return -1;
            memcpy(&v, r->data + r->pos, 8);
            r->pos += 8;
            ZVAL_DOUBLE(out, v);
            break;
        }
        case 5: { /* string */
            uint32_t slen;
            if (portrd_u32(r, &slen) != 0) return -1;
            const unsigned char *sdata;
            if (portrd_bytes(r, slen, &sdata) != 0) return -1;
            /* ZVAL_STRINGL uses emalloc on the CURRENT thread's heap — correct! */
            ZVAL_STRINGL(out, (const char *)sdata, slen);
            break;
        }
        case 6: { /* array */
            uint32_t count;
            if (portrd_u32(r, &count) != 0) return -1;
            /* array_init_size uses emalloc on the CURRENT thread's heap — correct! */
            array_init_size(out, count);
            for (uint32_t i = 0; i < count; i++) {
                uint8_t key_type;
                if (portrd_u8(r, &key_type) != 0) return -1;

                zval elem;
                ZVAL_UNDEF(&elem);

                if (key_type == 1) {
                    /* string key */
                    uint32_t klen;
                    if (portrd_u32(r, &klen) != 0) return -1;
                    const unsigned char *kdata;
                    if (portrd_bytes(r, klen, &kdata) != 0) return -1;
                    if (portrd_deser_zval(r, &elem) != 0) {
                        zval_ptr_dtor(&elem);
                        return -1;
                    }
                    zend_string *zkey = zend_string_init(
                        (const char *)kdata, klen, 0
                    );
                    zend_hash_add_new(Z_ARRVAL_P(out), zkey, &elem);
                    zend_string_release(zkey);
                } else {
                    /* index key */
                    uint64_t idx;
                    if (portrd_u64(r, &idx) != 0) return -1;
                    if (portrd_deser_zval(r, &elem) != 0) {
                        zval_ptr_dtor(&elem);
                        return -1;
                    }
                    zend_hash_index_add_new(Z_ARRVAL_P(out), (zend_ulong)idx, &elem);
                }
            }
            break;
        }
        case 7: { /* Shared\* wrapper */
            uint8_t  type_tag;
            uint64_t shared_id;
            if (portrd_u8(r, &type_tag) != 0) return -1;
            if (portrd_u64(r, &shared_id) != 0) return -1;
            /* Resolve the wire id to a fresh strong ref. NULL means the
             * entry died in the transfer window — a correct StaleHandle,
             * deserialize as null. Also NULL if the Rust binary is
             * absent (weak-linked symbol unresolved). */
            const void *entry_ptr = NULL;
            if (oxphp_shared_handle_from_id != NULL) {
                entry_ptr = oxphp_shared_handle_from_id(shared_id);
            }
            if (entry_ptr == NULL) {
                ZVAL_NULL(out);
                break;
            }
            if (oxphp_shared_wrapper_new(out, type_tag, entry_ptr) != 0) {
                /* Could not build the wrapper — drop the strong ref
                 * handle_from_id handed us, leave null. */
                if (oxphp_shared_handle_drop != NULL) {
                    oxphp_shared_handle_drop(entry_ptr);
                }
                ZVAL_NULL(out);
                break;
            }
            /* On success, oxphp_shared_wrapper_new moved `entry_ptr`
             * into the new wrapper's handle storage — do NOT drop it
             * here. */
            break;
        }
        case 8: { /* reference to the value that follows */
            zval val;
            ZVAL_UNDEF(&val);
            if (portrd_deser_zval(r, &val) != 0) {
                zval_ptr_dtor(&val);
                return -1;
            }
            ZVAL_NEW_REF(out, &val);
            break;
        }
        default:
            ZVAL_NULL(out);
            break;
    }
    return 0;
}

int oxphp_portable_deserialize(const unsigned char *buf, size_t len,
                               uint32_t argc, zval *out) {
    portrd_t r = { buf, len, 0 };
    for (uint32_t i = 0; i < argc; i++) {
        if (portrd_deser_zval(&r, &out[i]) != 0) {
            /* Cleanup already-deserialized zvals on error */
            for (uint32_t j = 0; j < i; j++) {
                zval_ptr_dtor(&out[j]);
            }
            return -1;
        }
    }
    return 0;
}

int oxphp_portable_serialize_ht(HashTable *ht,
                                unsigned char **out_buf, size_t *out_len) {
    /* Wrap the HashTable in a temporary IS_ARRAY zval and serialize as 1 zval */
    zval tmp;
    ZVAL_ARR(&tmp, ht);
    return oxphp_portable_serialize(&tmp, 1, out_buf, out_len);
}

int oxphp_portable_serialize_closure_vars(HashTable *ht,
                                          unsigned char **out_buf, size_t *out_len) {
    portbuf_t b;
    portbuf_init(&b);
    if (!b.data) return -1;
    if (portbuf_ser_table(&b, ht, true) != 0) {
        free(b.data);
        return -1;
    }
    *out_buf = b.data;
    *out_len = b.len;
    return 0;
}

int oxphp_portable_deserialize_ht(const unsigned char *buf, size_t len,
                                  HashTable **out_ht) {
    /* Deserialize as 1 zval, then extract the HashTable */
    zval tmp;
    ZVAL_UNDEF(&tmp);
    if (oxphp_portable_deserialize(buf, len, 1, &tmp) != 0) {
        return -1;
    }
    if (Z_TYPE(tmp) != IS_ARRAY) {
        zval_ptr_dtor(&tmp);
        return -1;
    }
    /* Separate the HashTable from the zval — caller owns it.
     * Increment refcount so the zval_ptr_dtor below doesn't free it. */
    *out_ht = Z_ARRVAL(tmp);
    GC_ADDREF(*out_ht);
    zval_ptr_dtor(&tmp);
    return 0;
}

void oxphp_portable_free(unsigned char *buf) {
    free(buf);
}

void oxphp_portable_free_ht(HashTable *ht) {
    if (ht) {
        zend_array_destroy(ht);
    }
}

/* Iterate a PHP array and portbuf-serialize each element independently.
 * Produces:
 *   (a) one libc::malloc'd buffer holding every per-element portbuf
 *       concatenated (NULL when the total length is zero, e.g. empty
 *       array or all-null elements);
 *   (b) a libc::malloc'd [size_t; n+1] offsets array whose i-th entry is
 *       the byte offset of payload i inside the concat buffer, with
 *       offsets[n] == total length.
 *
 * On any failure partial allocations are freed and all out-params are
 * zeroed, so the caller can early-return on non-zero.
 *
 * String keys are ignored — this is intentionally `array_values()`-style
 * for batch channel send. */
int oxphp_iter_array_to_portbufs(const zval *arr,
                                  unsigned char **out_concat,
                                  size_t *out_concat_len,
                                  size_t **out_offsets,
                                  size_t *out_n) {
    if (!out_concat || !out_concat_len || !out_offsets || !out_n) return -1;
    *out_concat = NULL;
    *out_concat_len = 0;
    *out_offsets = NULL;
    *out_n = 0;
    if (!arr || Z_TYPE_P(arr) != IS_ARRAY) return -3;

    HashTable *ht = Z_ARRVAL_P(arr);
    uint32_t count = zend_hash_num_elements(ht);
    if (count == 0) return 0;

    /* Phase 1: serialize each element to a transient per-element buffer.
     * We keep every per-element buffer via its (ptr, len) tuple, then
     * concatenate in a single malloc at the end. */
    unsigned char **bufs = (unsigned char **)calloc(count, sizeof(unsigned char *));
    size_t *lens = (size_t *)calloc(count, sizeof(size_t));
    if (!bufs || !lens) {
        free(bufs);
        free(lens);
        return -1;
    }

    uint32_t i = 0;
    zval *val;
    int err = 0;
    ZEND_HASH_FOREACH_VAL(ht, val) {
        if (i >= count) break;
        /* Dereference IS_REFERENCE wrappers so the serializer sees the
         * underlying scalar/array/object. */
        zval *z = val;
        if (Z_TYPE_P(z) == IS_REFERENCE) {
            z = Z_REFVAL_P(z);
        }
        if (oxphp_portable_serialize(z, 1, &bufs[i], &lens[i]) != 0) {
            err = -1;
            break;
        }
        i++;
    } ZEND_HASH_FOREACH_END();

    if (err != 0) {
        for (uint32_t j = 0; j < i; j++) {
            if (bufs[j]) free(bufs[j]);
        }
        free(bufs);
        free(lens);
        return -1;
    }

    /* Adjust count if iteration stopped short for any reason. */
    count = i;

    /* Phase 2: compute total length, allocate final buffers. */
    size_t total = 0;
    for (uint32_t j = 0; j < count; j++) {
        total += lens[j];
    }

    unsigned char *concat = NULL;
    if (total > 0) {
        concat = (unsigned char *)malloc(total);
        if (!concat) {
            for (uint32_t j = 0; j < count; j++) {
                if (bufs[j]) free(bufs[j]);
            }
            free(bufs);
            free(lens);
            return -1;
        }
    }

    size_t *offsets = (size_t *)malloc((count + 1) * sizeof(size_t));
    if (!offsets) {
        if (concat) free(concat);
        for (uint32_t j = 0; j < count; j++) {
            if (bufs[j]) free(bufs[j]);
        }
        free(bufs);
        free(lens);
        return -1;
    }

    size_t cursor = 0;
    offsets[0] = 0;
    for (uint32_t j = 0; j < count; j++) {
        if (lens[j] > 0 && concat && bufs[j]) {
            memcpy(concat + cursor, bufs[j], lens[j]);
        }
        cursor += lens[j];
        offsets[j + 1] = cursor;
        if (bufs[j]) free(bufs[j]);
    }
    free(bufs);
    free(lens);

    *out_concat = concat;
    *out_concat_len = total;
    *out_offsets = offsets;
    *out_n = count;
    return 0;
}

/* Deserialize a portbuf slice and append the resulting zval to `arr` via
 * zend_hash_next_index_insert. `arr` must already be IS_ARRAY. */
int oxphp_arr_push_portbuf(zval *arr, const unsigned char *buf, size_t len) {
    if (!arr || Z_TYPE_P(arr) != IS_ARRAY) return -1;
    zval tmp;
    ZVAL_UNDEF(&tmp);
    if (oxphp_portable_deserialize(buf, len, 1, &tmp) != 0) {
        zval_ptr_dtor(&tmp);
        return -1;
    }
    /* add_next_index_zval transfers ownership — no extra addref needed. */
    zend_hash_next_index_insert(Z_ARRVAL_P(arr), &tmp);
    return 0;
}

/* === Async Promise: Closure Inspection === */

/* PHP 8.4: zend_closure struct is opaque — use public API only */

void *oxphp_closure_get_op_array(zval *closure) {
    if (Z_TYPE_P(closure) != IS_OBJECT || !instanceof_function(Z_OBJCE_P(closure), zend_ce_closure)) {
        return NULL;
    }
    const zend_function *func = zend_get_closure_method_def(Z_OBJ_P(closure));
    if (!func || func->type != ZEND_USER_FUNCTION) {
        return NULL; /* Internal function — cannot transfer */
    }
    return (void *)&func->op_array;
}

int oxphp_closure_get_static_vars(zval *closure, HashTable **out_ht) {
    if (Z_TYPE_P(closure) != IS_OBJECT || !instanceof_function(Z_OBJCE_P(closure), zend_ce_closure)) {
        *out_ht = NULL;
        return -1;
    }
    const zend_function *func = zend_get_closure_method_def(Z_OBJ_P(closure));
    if (!func || func->type != ZEND_USER_FUNCTION) {
        *out_ht = NULL;
        return -1;
    }
    /* The bound use-var / static-var values live in the per-closure HT
     * reachable via the static_variables MAP_PTR slot: zend_create_closure()
     * dups the template into that slot and ZEND_BIND_LEXICAL writes each
     * captured value there (see zend_closure_bind_var_ex). The direct
     * `static_variables` field is only the compile-time template whose
     * use-var entries are IS_UNDEF placeholders — reading it loses every
     * captured value. Read the slot first; fall back to the template only
     * when the slot is unset (closures with no captures at all). */
    HashTable *bound = ZEND_MAP_PTR_GET(func->op_array.static_variables_ptr);
    *out_ht = bound ? bound : func->op_array.static_variables;
    return 0;
}

/* oxphp_bridge.h is included above php.h here, so its PHP_H-gated closure
 * declarations never reach this file; repeat the ones used before definition. */
#if PHP_VERSION_ID >= 80600
typedef zend_object oxphp_closure_this;
#else
typedef zval oxphp_closure_this;
#endif
oxphp_closure_this *oxphp_closure_get_this(zval *closure);

int oxphp_closure_has_this(zval *closure) {
    if (Z_TYPE_P(closure) != IS_OBJECT || !instanceof_function(Z_OBJCE_P(closure), zend_ce_closure)) {
        return 0;
    }
    return oxphp_closure_get_this(closure) ? 1 : 0;
}

oxphp_closure_this *oxphp_closure_get_this(zval *closure) {
    if (Z_TYPE_P(closure) != IS_OBJECT || !instanceof_function(Z_OBJCE_P(closure), zend_ce_closure)) {
        return NULL;
    }
#if PHP_VERSION_ID >= 80600
    return zend_get_closure_this_ptr(closure);
#else
    zval *this_ptr = zend_get_closure_this_ptr(closure);
    return (this_ptr && Z_TYPE_P(this_ptr) != IS_UNDEF) ? this_ptr : NULL;
#endif
}

/* ─── Async Exception Details ────────────────────────────── */
static __thread char *async_exc_class = NULL;
static __thread char *async_exc_msg = NULL;

void oxphp_bridge_set_async_exception(const char *cls, const char *msg) {
    free(async_exc_class);
    free(async_exc_msg);
    async_exc_class = cls ? strdup(cls) : NULL;
    async_exc_msg = msg ? strdup(msg) : NULL;
}

const char *oxphp_bridge_get_async_exc_class(void) { return async_exc_class; }
const char *oxphp_bridge_get_async_exc_message(void) { return async_exc_msg; }

void oxphp_bridge_clear_async_exception(void) {
    free(async_exc_class);
    free(async_exc_msg);
    async_exc_class = NULL;
    async_exc_msg = NULL;
}

/* ─── Async Aggregate Exception (multi-error) ──────────────── */

typedef struct aggregate_entry_s {
    char *exception_class;   /* strdup'd, free in clear() */
    char *message;           /* strdup'd, free in clear() */
    int64_t promise_id;
} aggregate_entry_t;

static __thread aggregate_entry_t *aggregate_buf = NULL;
static __thread size_t aggregate_len = 0;
static __thread size_t aggregate_cap = 0;

void oxphp_bridge_aggregate_clear(void) {
    for (size_t i = 0; i < aggregate_len; i++) {
        free(aggregate_buf[i].exception_class);
        free(aggregate_buf[i].message);
    }
    aggregate_len = 0;
    /* Keep allocation across requests; reset length only. */
}

void oxphp_bridge_aggregate_push(
    const char *exception_class,
    const char *message,
    int64_t promise_id
) {
    if (aggregate_len == aggregate_cap) {
        size_t new_cap = aggregate_cap ? aggregate_cap * 2 : 8;
        aggregate_entry_t *grown = realloc(aggregate_buf, new_cap * sizeof(*grown));
        if (!grown) {
            php_error_docref(NULL, E_WARNING,
                "oxphp_bridge_aggregate_push: realloc(%zu bytes) failed; "
                "dropping aggregate entry for promise_id=%" PRId64,
                new_cap * sizeof(*grown), promise_id);
            return;
        }
        aggregate_buf = grown;
        aggregate_cap = new_cap;
    }
    aggregate_buf[aggregate_len].exception_class =
        exception_class ? strdup(exception_class) : NULL;
    aggregate_buf[aggregate_len].message =
        message ? strdup(message) : NULL;
    aggregate_buf[aggregate_len].promise_id = promise_id;
    aggregate_len++;
}

/* Build a Throwable zval for one aggregate entry. Caller owns the zval.
 * Walks a fallback chain: entry's class → OxPHP\Async\AsyncException →
 * builtin \Exception. The last step is always reachable (zend_ce_exception
 * is provided by Zend itself), so the only remaining -1 path is
 * object_init_ex failure (catastrophic OOM). */
static int build_throwable_zval(zval *out, const aggregate_entry_t *entry) {
    const char *cls_name = entry->exception_class
        ? entry->exception_class
        : "OxPHP\\Async\\AsyncException";
    size_t cls_len = strlen(cls_name);

    zend_string *name = zend_string_init(cls_name, cls_len, 0);
    zend_class_entry *ce = zend_lookup_class(name);
    zend_string_release(name);
    if (!ce) {
        zend_string *fallback = zend_string_init(
            "OxPHP\\Async\\AsyncException",
            sizeof("OxPHP\\Async\\AsyncException") - 1,
            0
        );
        ce = zend_lookup_class(fallback);
        zend_string_release(fallback);
        if (!ce) {
            /* Last-resort fallback. zend_ce_exception is the global
             * builtin \Exception class entry, registered by Zend during
             * MINIT — always available. Preserves the list<Throwable>
             * contract on getErrors() even if the async plugin's classes
             * somehow weren't registered yet. */
            ce = zend_ce_exception;
        }
    }
    if (object_init_ex(out, ce) != SUCCESS) return -1;
    if (entry->message) {
        zend_update_property_string(
            ce, Z_OBJ_P(out),
            "message", sizeof("message") - 1,
            entry->message
        );
    }
    return 0;
}

int oxphp_bridge_aggregate_throw(void) {
    zend_string *agg_name = zend_string_init(
        "OxPHP\\Async\\AggregateAsyncException",
        sizeof("OxPHP\\Async\\AggregateAsyncException") - 1,
        0
    );
    zend_class_entry *agg_ce = zend_lookup_class(agg_name);
    zend_string_release(agg_name);
    if (!agg_ce) {
        oxphp_bridge_aggregate_clear();
        return -1;
    }
    zval ex;
    ZVAL_UNDEF(&ex);
    if (object_init_ex(&ex, agg_ce) != SUCCESS) {
        oxphp_bridge_aggregate_clear();
        return -1;
    }

    char msg_buf[64];
    snprintf(msg_buf, sizeof(msg_buf),
             "All %zu promises rejected", aggregate_len);
    zend_update_property_string(
        agg_ce, Z_OBJ(ex),
        "message", sizeof("message") - 1,
        msg_buf
    );

    /* __errors: list<Throwable> in push order (Rust pushes in input-array order). */
    zval errors;
    array_init(&errors);
    /* __errorMap: array<int, Throwable> keyed by promise_id. */
    zval err_map;
    array_init(&err_map);
    /* __promiseIds: list<int>. */
    zval ids;
    array_init(&ids);

    for (size_t i = 0; i < aggregate_len; i++) {
        /* __promiseIds always records the id — it's just a long, no
         * allocation can fail per-element. Doing this first keeps the
         * id list complete even if Throwable construction below OOMs. */
        add_next_index_long(&ids, (zend_long)aggregate_buf[i].promise_id);

        zval throwable;
        if (build_throwable_zval(&throwable, &aggregate_buf[i]) != 0) {
            /* OOM during object_init_ex on every fallback class. Skip
             * this entry from __errors/__errorMap rather than pushing a
             * null — the property stubs declare list<Throwable> /
             * array<int, Throwable>, and a null violates that contract
             * (foreach ($e->getErrors() as $err) { $err->...; } would
             * TypeError downstream). The id is still present in
             * __promiseIds, so the rejection isn't silently lost. */
            continue;
        }
        /* Each Throwable goes into both `errors` (list) and `err_map`
         * (id-keyed map). zend_hash_index_update / add_next_index_zval take
         * ownership of one ref; bumping the refcount lets us hand the same
         * zval to two arrays without double-free. */
        Z_TRY_ADDREF(throwable);
        add_next_index_zval(&errors, &throwable);
        zend_hash_index_update(
            Z_ARRVAL(err_map),
            (zend_long)aggregate_buf[i].promise_id,
            &throwable
        );
    }

    zend_update_property(agg_ce, Z_OBJ(ex), "__errors", sizeof("__errors") - 1, &errors);
    zend_update_property(agg_ce, Z_OBJ(ex), "__errorMap", sizeof("__errorMap") - 1, &err_map);
    zend_update_property(agg_ce, Z_OBJ(ex), "__promiseIds", sizeof("__promiseIds") - 1, &ids);
    zval_ptr_dtor(&errors);
    zval_ptr_dtor(&err_map);
    zval_ptr_dtor(&ids);

    zend_throw_exception_object(&ex);
    oxphp_bridge_aggregate_clear();
    return 0;
}

int oxphp_bridge_aggregate_throw_timeout(
    const int64_t *pending_ids,
    uint32_t pending_count
) {
    zend_string *to_name = zend_string_init(
        "OxPHP\\Async\\TimeoutException",
        sizeof("OxPHP\\Async\\TimeoutException") - 1,
        0
    );
    zend_class_entry *to_ce = zend_lookup_class(to_name);
    zend_string_release(to_name);
    if (!to_ce) {
        oxphp_bridge_aggregate_clear();
        return -1;
    }
    zval ex;
    ZVAL_UNDEF(&ex);
    if (object_init_ex(&ex, to_ce) != SUCCESS) {
        oxphp_bridge_aggregate_clear();
        return -1;
    }

    char msg_buf[96];
    snprintf(msg_buf, sizeof(msg_buf),
             "oxphp_async_await_any timed out (%u pending, %zu rejected before timeout)",
             pending_count, aggregate_len);
    zend_update_property_string(
        to_ce, Z_OBJ(ex),
        "message", sizeof("message") - 1,
        msg_buf
    );

    /* __partialErrors: array<int, Throwable> keyed by promise_id. */
    zval partial;
    array_init(&partial);
    for (size_t i = 0; i < aggregate_len; i++) {
        zval throwable;
        if (build_throwable_zval(&throwable, &aggregate_buf[i]) != 0) {
            ZVAL_NULL(&throwable);
        }
        zend_hash_index_update(
            Z_ARRVAL(partial),
            (zend_long)aggregate_buf[i].promise_id,
            &throwable
        );
    }

    /* __cancelledPromiseIds: list<int>. The cancel flag has been set on
     * each of these promises and their receivers stranded — they are
     * not resumable via oxphp_async_await*(). */
    zval ids;
    array_init(&ids);
    for (uint32_t i = 0; i < pending_count; i++) {
        add_next_index_long(&ids, (zend_long)pending_ids[i]);
    }

    zend_update_property(to_ce, Z_OBJ(ex),
                         "__partialErrors", sizeof("__partialErrors") - 1, &partial);
    zend_update_property(to_ce, Z_OBJ(ex),
                         "__cancelledPromiseIds", sizeof("__cancelledPromiseIds") - 1, &ids);
    zval_ptr_dtor(&partial);
    zval_ptr_dtor(&ids);

    zend_throw_exception_object(&ex);
    oxphp_bridge_aggregate_clear();
    return 0;
}

/* === Async Promise: Async Worker State === */

void oxphp_bridge_set_async_worker(int is_async) {
    ctx.is_async_worker = is_async;
}

int oxphp_bridge_is_async_worker(void) {
    return ctx.is_async_worker;
}

/* ─── Async Fatal Error Capture ────────────────────────────── */
/* Thread-local buffer to capture the error message from zend_error_cb
 * before zend_bailout() is called. The Rust error callback writes here
 * for fatal errors on async worker threads; the task scheduler's
 * fatal-capture path (task_capture_fatal in oxphp_fiber.c) reads and
 * parses it via oxphp_bridge_pop_fatal(). */
static __thread char *captured_fatal_msg = NULL;

void oxphp_bridge_capture_fatal(const char *msg, size_t len) {
    free(captured_fatal_msg);
    if (msg && len > 0) {
        captured_fatal_msg = strndup(msg, len);
    } else {
        captured_fatal_msg = NULL;
    }
}

char *oxphp_bridge_pop_fatal(void) {
    char *msg = captured_fatal_msg;
    captured_fatal_msg = NULL;
    return msg; /* caller owns — free with free() */
}

/* ─── Worker-mode unhandled-exception capture ──────────────────
 * The fiber catch site stores the failing request's exception here; the Rust
 * worker send callback pops the fields and pushes a synthetic PhpScriptError.
 * Length-delimited: class names may embed a NUL (anonymous classes); messages
 * may be binary/latin1.
 *
 * There is one "active" slot per worker thread. Under fiber multiplexing the
 * capture happens after the handler returns but before shutdown functions run;
 * a shutdown function that suspends (oxphp_sleep/await) would otherwise let the
 * next request's oxphp_bridge_reset_request_ctx wipe this request's capture. The
 * fiber scheduler therefore moves the slot in and out of the running fiber via
 * oxphp_bridge_take_unhandled / oxphp_bridge_restore_unhandled around every
 * suspend/resume, so the capture travels with its request. Presence is
 * "cls != NULL" — set() requires a class and pop detaches all fields together. */
typedef struct {
    char *cls;   size_t cls_len;
    char *msg;   size_t msg_len;
    char *trace; size_t trace_len;
    char *file;  size_t file_len;
    uint32_t line;
} oxphp_unhandled_slot;

static __thread oxphp_unhandled_slot unhandled_exc = {0};

static char *unhandled_dup_n(const char *p, size_t len) {
    if (!p || len == 0) return NULL;
    char *b = malloc(len);
    if (b) memcpy(b, p, len);
    return b;
}

void oxphp_bridge_set_unhandled_exc(
    const char *cls, size_t cls_len,
    const char *msg, size_t msg_len,
    const char *trace, size_t trace_len,
    const char *file, size_t file_len,
    uint32_t line)
{
    oxphp_bridge_clear_unhandled();
    /* Class first: if it can't be duplicated there is no capture, so bail before
     * allocating the other fields (avoids a headerless orphan the pop path,
     * keyed on cls, could never reach). */
    char *c = unhandled_dup_n(cls, cls_len);
    if (!c) return;
    unhandled_exc.cls = c;
    unhandled_exc.cls_len = cls_len;
    unhandled_exc.msg = unhandled_dup_n(msg, msg_len);
    unhandled_exc.msg_len = unhandled_exc.msg ? msg_len : 0;
    unhandled_exc.trace = unhandled_dup_n(trace, trace_len);
    unhandled_exc.trace_len = unhandled_exc.trace ? trace_len : 0;
    unhandled_exc.file = unhandled_dup_n(file, file_len);
    unhandled_exc.file_len = unhandled_exc.file ? file_len : 0;
    unhandled_exc.line = line;
}

static char *unhandled_pop_field(char **slot, size_t *slot_len, size_t *out_len) {
    char *p = *slot;
    *slot = NULL;
    if (out_len) *out_len = *slot_len;
    *slot_len = 0;
    return p; /* caller frees with free() */
}

char *oxphp_bridge_pop_unhandled_class(size_t *out_len) {
    if (!unhandled_exc.cls) {
        if (out_len) *out_len = 0;
        return NULL;
    }
    return unhandled_pop_field(&unhandled_exc.cls, &unhandled_exc.cls_len, out_len);
}

char *oxphp_bridge_pop_unhandled_message(size_t *out_len) {
    return unhandled_pop_field(&unhandled_exc.msg, &unhandled_exc.msg_len, out_len);
}

char *oxphp_bridge_pop_unhandled_trace(size_t *out_len) {
    return unhandled_pop_field(&unhandled_exc.trace, &unhandled_exc.trace_len, out_len);
}

char *oxphp_bridge_pop_unhandled_file(size_t *out_len) {
    return unhandled_pop_field(&unhandled_exc.file, &unhandled_exc.file_len, out_len);
}

uint32_t oxphp_bridge_get_unhandled_line(void) {
    return unhandled_exc.line;
}

bool oxphp_bridge_has_unhandled(void) {
    return unhandled_exc.cls != NULL;
}

void oxphp_bridge_clear_unhandled(void) {
    free(unhandled_exc.cls);   unhandled_exc.cls = NULL;   unhandled_exc.cls_len = 0;
    free(unhandled_exc.msg);   unhandled_exc.msg = NULL;   unhandled_exc.msg_len = 0;
    free(unhandled_exc.trace); unhandled_exc.trace = NULL; unhandled_exc.trace_len = 0;
    free(unhandled_exc.file);  unhandled_exc.file = NULL;  unhandled_exc.file_len = 0;
    unhandled_exc.line = 0;
}

/* ── Per-fiber save/restore of the active capture ──────────────
 * The fiber scheduler parks a suspended request's capture off the thread-active
 * slot and restores it on resume, so a suspending shutdown function cannot let
 * another request's reset wipe it (and so two requests never cross-attribute). */

/* Move the active slot into a heap container (ownership of the inner strings
 * transfers with it) and clear the active slot. Returns NULL when empty. */
void *oxphp_bridge_take_unhandled(void) {
    if (!unhandled_exc.cls) {
        return NULL;
    }
    oxphp_unhandled_slot *p = malloc(sizeof(*p));
    if (!p) {
        /* OOM: drop the capture rather than leak or misattribute it. */
        oxphp_bridge_clear_unhandled();
        return NULL;
    }
    *p = unhandled_exc;
    memset(&unhandled_exc, 0, sizeof(unhandled_exc));
    return p;
}

/* Move a previously-taken container back into the active slot and free the
 * container. Any capture currently in the active slot is released first (it
 * should already be empty at a resume). NULL is a no-op. */
void oxphp_bridge_restore_unhandled(void *vp) {
    oxphp_bridge_clear_unhandled();
    if (!vp) {
        return;
    }
    oxphp_unhandled_slot *p = (oxphp_unhandled_slot *)vp;
    unhandled_exc = *p;
    free(p);
}

/* Free a taken container that will never be restored (fiber destroyed while
 * suspended with a capture parked). NULL is a no-op. */
void oxphp_bridge_free_unhandled(void *vp) {
    if (!vp) {
        return;
    }
    oxphp_unhandled_slot *p = (oxphp_unhandled_slot *)vp;
    free(p->cls);
    free(p->msg);
    free(p->trace);
    free(p->file);
    free(p);
}

/* ── Traditional-path structural class snapshot ────────────────
 * The worker path reads an escaping exception's class straight from
 * EG(exception) at the fiber-catch site. The traditional path never gets that
 * chance: PHP nulls EG(exception) inside zend_exception_error *before* our
 * zend_error_cb sees the "Uncaught …" text, so the class would otherwise have to
 * be parsed out of the formatted, partly user-controlled message (where a
 * message forging a "\n\nNext <FakeClass>: …" segment could poison the type).
 *
 * Instead, snapshot the class of every thrown exception here via
 * zend_throw_exception_hook; the Rust error callback reads the most-recent
 * snapshot when it records the Uncaught fatal and uses it as the authoritative
 * exception.type. The Rust callback reads it only for a genuine engine
 * `E_ERROR` "Uncaught" fatal and clears it immediately after copying
 * (oxphp_bridge_clear_thrown_class). That consume-on-read is not sufficient on
 * its own: an Uncaught fatal is NOT always preceded by a hook-firing throw in
 * the same request — an exception thrown without a stack frame goes straight to
 * zend_exception_error without the hook running (Zend/zend_exceptions.c), so a
 * snapshot left by an EARLIER request (which threw-and-caught, never clearing)
 * would be read as this request's class. oxphp_bridge_reset_request_ctx() clears
 * the slot per request to close that cross-request window. The class is
 * length-delimited (an anonymous class name carries an embedded NUL), matching
 * the worker capture. */
static __thread char *thrown_class = NULL;
static __thread size_t thrown_class_len = 0;

/* Chained so another extension's hook (if any) still runs. Set once at install. */
static void (*prev_throw_exception_hook)(zend_object *ex) = NULL;

void oxphp_bridge_note_thrown_class(const char *name, size_t len) {
    /* On OOM the slot is left empty, so the Rust side falls back to text parsing
     * rather than reporting a stale class. */
    char *dup = unhandled_dup_n(name, len);
    free(thrown_class);
    thrown_class = dup;
    thrown_class_len = dup ? len : 0;
}

static void oxphp_throw_exception_hook(zend_object *ex) {
    if (ex && ex->ce && ex->ce->name) {
        oxphp_bridge_note_thrown_class(ZSTR_VAL(ex->ce->name), ZSTR_LEN(ex->ce->name));
    }
    if (prev_throw_exception_hook) {
        prev_throw_exception_hook(ex);
    }
}

/* Install the throw hook once, after php_module_startup(). Idempotent. */
void oxphp_bridge_install_throw_hook(void) {
    if (zend_throw_exception_hook == oxphp_throw_exception_hook) {
        return;
    }
    prev_throw_exception_hook = zend_throw_exception_hook;
    zend_throw_exception_hook = oxphp_throw_exception_hook;
}

static oxphp_after_startup_fn_t ext_after_startup = NULL;

void oxphp_bridge_set_after_startup_fn(oxphp_after_startup_fn_t fn) {
    ext_after_startup = fn;
}

void oxphp_bridge_after_startup(void) {
    if (ext_after_startup != NULL) {
        ext_after_startup();
    }
}

static oxphp_request_failed_fn_t rust_request_failed = NULL;

void oxphp_bridge_set_request_failed_callback(oxphp_request_failed_fn_t fn) {
    rust_request_failed = fn;
}

void oxphp_bridge_mark_request_failed(void) {
    if (rust_request_failed) {
        rust_request_failed();
    }
}

static oxphp_fatal_converted_fn_t rust_fatal_converted = NULL;

void oxphp_bridge_set_fatal_converted_callback(oxphp_fatal_converted_fn_t fn) {
    rust_fatal_converted = fn;
}

void oxphp_bridge_fatal_converted(void) {
    if (rust_fatal_converted) {
        rust_fatal_converted();
    }
}

static oxphp_serve_loop_entered_fn_t rust_serve_loop_entered = NULL;

void oxphp_bridge_set_serve_loop_entered_callback(oxphp_serve_loop_entered_fn_t fn) {
    rust_serve_loop_entered = fn;
}

void oxphp_bridge_serve_loop_entered(void) {
    if (rust_serve_loop_entered) {
        rust_serve_loop_entered();
    }
}

static oxphp_wrap_exception_handler_fn_t sapi_wrap_exception_handler = NULL;

void oxphp_bridge_set_wrap_exception_handler_fn(oxphp_wrap_exception_handler_fn_t fn) {
    sapi_wrap_exception_handler = fn;
}

/* From Rust, where no zend_try stands between here and the Rust frames: a
 * bailout out of the wrapper's allocation (memory_limit) ends here instead of
 * crossing them. PHP has reported the fatal already; the request has failed,
 * as after a fatal in its script, and its stream is cut. */
void oxphp_bridge_wrap_exception_handler(void) {
    if (!sapi_wrap_exception_handler) {
        return;
    }
    zend_try {
        sapi_wrap_exception_handler();
    } zend_catch {
        oxphp_bridge_mark_request_failed();
    } zend_end_try();
}

void oxphp_bridge_wrap_exception_handler_after_flush(void) {
    wrap_after_flush = true;
}

static void oxphp_wrap_after_flush(void) {
    if (!wrap_after_flush) {
        return;
    }
    wrap_after_flush = false;
    if (sapi_wrap_exception_handler) {
        sapi_wrap_exception_handler();
    }
}

/* Borrow the most-recent thrown class (length-delimited, NUL-inclusive). NULL
 * when none has been thrown. Valid until the next throw overwrites it — the Rust
 * error callback copies it synchronously while recording the Uncaught fatal. */
const char *oxphp_bridge_peek_thrown_class(size_t *out_len) {
    if (out_len) *out_len = thrown_class_len;
    return thrown_class_len ? thrown_class : NULL;
}

/* Drop the thrown-class snapshot (consume-once). The Rust error callback calls
 * this right after copying the class while recording an Uncaught E_ERROR fatal,
 * so a stale class can never be borrowed by a later request on this thread. */
void oxphp_bridge_clear_thrown_class(void) {
    free(thrown_class);
    thrown_class = NULL;
    thrown_class_len = 0;
}

/* Whether php_error_cb (main/main.c, PHP 8.4 to 8.6), given this error with
 * the state it reads now, goes on to display or log it: not a repeat that
 * ignore_repeated_errors silences, not a warning that EH_THROW turns into an
 * exception, and within error_reporting. Where it then writes the line
 * (log_errors, error_log) is not asked. Call before php_error_cb runs: it
 * overwrites PG(last_error_*). */
int oxphp_bridge_php_logs_error(int orig_type, const void *file_ptr, uint32_t lineno,
                                const void *message_ptr) {
    zend_string *file = (zend_string *)file_ptr;
    zend_string *message = (zend_string *)message_ptr;
    int type = orig_type & E_ALL;
    if (PG(ignore_repeated_errors) && PG(last_error_message) && message
            && zend_string_equals(PG(last_error_message), message)
            && (PG(ignore_repeated_source)
                || ((int64_t)PG(last_error_lineno) == (int64_t)lineno
                    && file && zend_string_equals(PG(last_error_file), file)))) {
        return 0;
    }
    if (EG(error_handling) == EH_THROW) {
        switch (type) {
            case E_WARNING:
            case E_CORE_WARNING:
            case E_COMPILE_WARNING:
            case E_USER_WARNING:
                return 0;
            default:
                break;
        }
    }
    return (EG(error_reporting) & type) || (type & E_CORE);
}

int oxphp_bridge_log_errors(void) {
    return PG(log_errors) ? 1 : 0;
}

/* The backtrace PHP 8.5+ keeps of the fatal being reported
 * (EG(last_fatal_error_backtrace), set before zend_error_cb runs), as
 * php_error_cb writes it after "Stack trace:". Copies at most cap bytes into
 * buf and returns the whole length; 0 when there is none, and below 8.5. */
size_t oxphp_bridge_fatal_backtrace(char *buf, size_t cap) {
#if PHP_VERSION_ID >= 80500
    if (Z_ISUNDEF(EG(last_fatal_error_backtrace))) {
        return 0;
    }
    zend_string *trace = zend_trace_to_string(Z_ARRVAL(EG(last_fatal_error_backtrace)), true);
    size_t len = ZSTR_LEN(trace);
    if (buf && cap) {
        memcpy(buf, ZSTR_VAL(trace), len < cap ? len : cap);
    }
    zend_string_release(trace);
    return len;
#else
    (void)buf;
    (void)cap;
    return 0;
#endif
}

/* === Async Promise: Async Reset === */

#include "main/php_output.h"

void oxphp_async_reset(void) {
#if PHP_VERSION_ID >= 80500
    /* The backtrace PHP 8.5 keeps of the last fatal, which error_get_last()
     * reports beside the last error and which holds everything that fatal's
     * frames were given. The task that raised it lets go of it as it ends; this
     * is for one raised after that. First, so that the steps below clean up
     * the exception, the last error and the unclean-shutdown flag a destructor
     * it runs can leave, and under zend_try, so that a bailout from one has
     * somewhere to land short of the caller — though the collector's guard
     * that bailout raises stays up. Taken out of the slot before it is
     * destroyed, as the extension does. */
    if (!Z_ISUNDEF(EG(last_fatal_error_backtrace))) {
        zend_try {
            zval held;
            ZVAL_COPY_VALUE(&held, &EG(last_fatal_error_backtrace));
            ZVAL_UNDEF(&EG(last_fatal_error_backtrace));
            zval_ptr_dtor(&held);
        } zend_end_try();
    }
#endif

    /* Clear error state */
    CG(unclean_shutdown) = 0;
    if (EG(exception)) {
        zend_clear_exception();
    }

    /* Reset output buffers */
    php_output_end_all();
    php_output_deactivate();
    php_output_activate();

    /* Clear PHP error state */
    if (PG(last_error_message)) {
        zend_string_release(PG(last_error_message));
        PG(last_error_message) = NULL;
    }
    PG(last_error_type) = 0;
    PG(last_error_lineno) = 0;
    if (PG(last_error_file)) {
        zend_string_release(PG(last_error_file));
        PG(last_error_file) = NULL;
    }
}

/* Take the engine's execution deadline off this thread.
 *
 * max_execution_time is one timer per thread, and an async pool thread is not a
 * request: it runs one php_request_startup() for its whole life, and whatever
 * that call armed would otherwise run out once, in the middle of whichever task
 * happened to be executing opcodes at that moment. set_time_limit() inside a
 * task arms the same single timer, so a limit one task sets lands on whichever
 * task is executing when it runs out — the one after it, or a sibling that was
 * already running when the limit was set, or one that set no limit at all.
 *
 * The order of the two statements is the whole point, and it is the engine's own:
 * OnUpdateTimeout — what set_time_limit() and ini_set() go through — calls
 * zend_unset_timeout() before it writes the new limit, so that its disarm reads
 * the old one. On both of the POSIX timer paths, which are the ones built here,
 * zend_unset_timeout() disarms under `if (EG(timeout_seconds))`, so the field
 * must still hold the value the timer was armed with. Zeroing first is what makes
 * `zend_set_timeout(0, 0)` unable to disarm: it writes the field before anything
 * else, and the path that would reach the timer is itself taken only
 * `if (seconds > 0)`, so the live timer stays.
 *
 * What a timer that has run out leaves behind is not all undoable from here:
 * php_on_timeout() ORs PHP_CONNECTION_TIMEOUT into PG(connection_status), and
 * nothing on the task path puts that field back. So the callers take the timer
 * off at the two moments it can become armed — once the thread's own startup
 * returns, and from the max_execution_time ini handler — rather than waiting
 * for the next task boundary, by which time a task has already been ended.
 *
 * Writing the field afterwards is not bookkeeping for its own sake. Zero is the
 * engine's own encoding for "no execution deadline" — it is what a CLI process
 * runs under — so the field is left saying what is true of the thread, instead
 * of standing as a record of a deadline nothing is counting down. Note it is
 * not what ini_get('max_execution_time') reads: that returns the directive's
 * own string, which zend_alter_ini_entry_ex() commits once the ini handler has
 * returned success, and which nothing here puts back. So on a pool thread the
 * value set_time_limit() was given still reads back, while the deadline it
 * asked for does not exist.
 */
void oxphp_async_drop_execution_timer(void) {
    zend_unset_timeout();
    EG(timeout_seconds) = 0;
}

/* === Code compiled for another thread: check before running it here === */

#define OXPHP_NOT_LOADED_HERE \
    ": it belongs to a script this PHP thread has not loaded; only built-in " \
    "functions and classes and those loaded by opcache.preload exist on every " \
    "PHP thread, so the code was not run"

/**
 * Find a function or class `op` needs that the current thread's tables do not
 * hold. Returns the message for the Error to throw, or NULL when nothing is
 * missing.
 *
 * Code passed to a thread that never ran its script (an async task, a
 * Shared\Pool factory or destroy callback) still names that script's functions
 * and classes, and three opcodes take for granted that the compiler checked
 * the name exists: ZEND_INIT_FCALL (a call to a function the compiler already
 * knew, which in a file OPcache caches means one of the same file or a
 * preloaded one, and in any other file any function already declared when
 * the file was compiled),
 * ZEND_DECLARE_ANON_CLASS and ZEND_DECLARE_CLASS (a class declared inside a
 * function body). Each one asserts the lookup succeeded and dereferences what
 * it found, and in a release build the assert is gone, so a missing entry is
 * a NULL dereference that takes the whole process down. Every other opcode
 * that looks a name up checks the result and throws.
 *
 * ZEND_DECLARE_CLASS falls back to the class's lowercased name when its
 * runtime definition key is gone and reports a redeclaration from there, so
 * only both missing at once is a crash.
 *
 * The whole body is checked, a branch the call never takes included, along
 * with every closure or function declared inside it, a closure in a
 * parameter's default value included. A closure in an attribute's arguments
 * is not: it only runs if the code creates the attribute through reflection.
 *
 * When `uses` is not NULL, OXPHP_USES_* flags are added to it for what the
 * same code reaches without naming it (oxphp_pool_callable_missing_here). */
static zend_string *oxphp_op_array_missing_here(const zend_op_array *op, uint32_t *uses);

/* The body uses $this. */
#define OXPHP_USES_THIS (1u << 0)
/* The body calls a method, or creates an object, through self::, static:: or
 * parent::, runs eval() or include, or holds a callable that names its class
 * that way or the name of forward_static_call(). */
#define OXPHP_USES_SCOPE (1u << 1)
/* The body reads a constant or a static property through self::, static:: or
 * parent::. */
#define OXPHP_USES_SCOPE_DATA (1u << 2)

/* Whether a class name stands for a class of the calling frame rather than
 * for one looked up by name: self, static or parent, in any case. */
static bool oxphp_names_scope(const char *name, size_t len) {
    return zend_binary_strcasecmp(name, len, "self", sizeof("self") - 1) == 0
        || zend_binary_strcasecmp(name, len, "static", sizeof("static") - 1) == 0
        || zend_binary_strcasecmp(name, len, "parent", sizeof("parent") - 1) == 0;
}

/* Whether a value is, or holds in an array, a callable's class named that
 * way: "static::make", the "static::" of 'static::' . $name, or the "self" of
 * ['self', 'make']. A callable resolves such a name from the class of the
 * function that calls it (zend_is_callable_check_class(), PHP 8.4, 8.5).
 * The name of forward_static_call() or forward_static_call_array() counts too:
 * called with a method of a parent, they pass on the class their caller was
 * called through, with none of those names in sight (PHP 8.4, 8.5). A call by
 * name skips one leading backslash (zend_is_callable_check_func(), PHP 8.4,
 * 8.5). The arrays it is given do not hold themselves. */
static bool oxphp_value_names_scope(const zval *zv) {
    ZVAL_DEREF(zv);
    if (Z_TYPE_P(zv) == IS_STRING) {
        const char *function = Z_STRVAL_P(zv);
        size_t function_len = Z_STRLEN_P(zv);
        if (function_len > 0 && function[0] == '\\') {
            function++;
            function_len--;
        }
        if (zend_binary_strcasecmp(function, function_len, ZEND_STRL("forward_static_call")) == 0
                || zend_binary_strcasecmp(function, function_len, ZEND_STRL("forward_static_call_array")) == 0) {
            return true;
        }
        const char *colons = zend_memnstr(Z_STRVAL_P(zv), "::", sizeof("::") - 1,
            Z_STRVAL_P(zv) + Z_STRLEN_P(zv));
        return oxphp_names_scope(Z_STRVAL_P(zv),
            colons ? (size_t)(colons - Z_STRVAL_P(zv)) : Z_STRLEN_P(zv));
    }
    if (Z_TYPE_P(zv) == IS_ARRAY) {
        const zval *item;
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(zv), item) {
            if (oxphp_value_names_scope(item)) {
                return true;
            }
        } ZEND_HASH_FOREACH_END();
    }
    return false;
}

/* The same for a table of static variables as compiled: the initial values,
 * not the ones a call has set. */
static bool oxphp_statics_name_scope(const HashTable *statics) {
    if (!statics) {
        return false;
    }
    const zval *zv;
    ZEND_HASH_FOREACH_VAL(statics, zv) {
        if (oxphp_value_names_scope(zv)) {
            return true;
        }
    } ZEND_HASH_FOREACH_END();
    return false;
}

/* A constant expression, such as a parameter's default value. Evaluating
 * new self(), new parent() or, on PHP 8.5, self::make(...) there finds the
 * class from the function or the class the expression belongs to
 * (zend_ast_fetch_class()), as self:: in a body does, and so does self::CONST.
 * So does a callable the expression evaluates to, ['static', self::M], once
 * it is called.
 *
 * PHP 8.5 also accepts a static closure there. The compiler keeps that closure
 * inside the expression (ZEND_AST_OP_ARRAY) rather than in dynamic_func_defs,
 * and evaluating the expression creates it, so its body is checked as well,
 * and its static variables as compiled, as for a closure in dynamic_func_defs. */
static zend_string *oxphp_const_ast_missing_here(zend_ast *ast, uint32_t *uses) {
    if (!ast) {
        return NULL;
    }
#if PHP_VERSION_ID >= 80500
    if (ast->kind == ZEND_AST_OP_ARRAY) {
        const zend_op_array *op = zend_ast_get_op_array(ast)->op_array;
        if (uses && oxphp_statics_name_scope(op->static_variables)) {
            *uses |= OXPHP_USES_SCOPE;
        }
        return oxphp_op_array_missing_here(op, uses);
    }
#endif
    if (uses && ast->kind == ZEND_AST_ZVAL && oxphp_value_names_scope(zend_ast_get_zval(ast))) {
        *uses |= OXPHP_USES_SCOPE;
    }
    /* The children before `names` name a class or a member. One written out
     * is not a value: self::N reads a constant and calls nothing. A constant's
     * name written as an expression, self::{...}, is evaluated
     * (zend_ast_evaluate_inner(), PHP 8.4, 8.5). */
    uint32_t names = 0;
    if (ast->kind == ZEND_AST_NEW || ast->kind == ZEND_AST_STATIC_CALL
            || ast->kind == ZEND_AST_CLASS_CONST) {
        /* The compiler keeps self and parent here as written. */
        zend_ast *class_ast = ast->child[0];
        if (uses && class_ast->kind == ZEND_AST_ZVAL
                && Z_TYPE_P(zend_ast_get_zval(class_ast)) == IS_STRING) {
            const zend_string *name = zend_ast_get_str(class_ast);
            if (oxphp_names_scope(ZSTR_VAL(name), ZSTR_LEN(name))) {
                *uses |= ast->kind == ZEND_AST_CLASS_CONST
                    ? OXPHP_USES_SCOPE_DATA : OXPHP_USES_SCOPE;
            }
        }
        names = ast->kind == ZEND_AST_NEW ? 1 : 2;
    }
    if (zend_ast_is_list(ast)) {
        zend_ast_list *list = zend_ast_get_list(ast);
        for (uint32_t i = 0; i < list->children; i++) {
            zend_string *missing = oxphp_const_ast_missing_here(list->child[i], uses);
            if (missing) {
                return missing;
            }
        }
        return NULL;
    }
    if (zend_ast_is_special(ast)) {
        return NULL;
    }
    for (uint32_t i = 0; i < zend_ast_get_num_children(ast); i++) {
        if (i < names && ast->child[i]->kind == ZEND_AST_ZVAL) {
            continue;
        }
        zend_string *missing = oxphp_const_ast_missing_here(ast->child[i], uses);
        if (missing) {
            return missing;
        }
    }
    return NULL;
}

static zend_string *oxphp_op_array_missing_here(const zend_op_array *op, uint32_t *uses) {
    if (uses && (op->fn_flags & ZEND_ACC_USES_THIS)) {
        *uses |= OXPHP_USES_THIS;
    }
    for (int i = 0; uses && !(*uses & OXPHP_USES_SCOPE) && i < op->last_literal; i++) {
        if (oxphp_value_names_scope(&op->literals[i])) {
            *uses |= OXPHP_USES_SCOPE;
        }
    }
    for (uint32_t i = 0; i < op->last; i++) {
        const zend_op *opline = &op->opcodes[i];
        const zval *name;

        switch (opline->opcode) {
            case ZEND_RECV_INIT: {
                zval *dflt = RT_CONSTANT(opline, opline->op2);
                if (Z_TYPE_P(dflt) == IS_CONSTANT_AST) {
                    zend_string *missing = oxphp_const_ast_missing_here(Z_ASTVAL_P(dflt), uses);
                    if (missing) {
                        return missing;
                    }
                }
                break;
            }
            case ZEND_INIT_FCALL:
                name = RT_CONSTANT(opline, opline->op2);
                if (!zend_hash_exists(EG(function_table), Z_STR_P(name))) {
                    return zend_strpprintf(0,
                        "Call to undefined function %s() at %s:%u" OXPHP_NOT_LOADED_HERE,
                        Z_STRVAL_P(name), ZSTR_VAL(op->filename), opline->lineno);
                }
                break;
            case ZEND_DECLARE_ANON_CLASS:
                name = RT_CONSTANT(opline, opline->op1);
                if (!zend_hash_exists(EG(class_table), Z_STR_P(name))) {
                    return zend_strpprintf(0,
                        "Cannot declare anonymous class at %s:%u" OXPHP_NOT_LOADED_HERE,
                        ZSTR_VAL(op->filename), opline->lineno);
                }
                break;
            case ZEND_DECLARE_CLASS:
                /* op1 is the lowercased name, the literal after it the key. */
                name = RT_CONSTANT(opline, opline->op1);
                if (!zend_hash_exists(EG(class_table), Z_STR_P(name + 1))
                 && !zend_hash_exists(EG(class_table), Z_STR_P(name))) {
                    return zend_strpprintf(0,
                        "Cannot declare class %s at %s:%u" OXPHP_NOT_LOADED_HERE,
                        Z_STRVAL_P(name), ZSTR_VAL(op->filename), opline->lineno);
                }
                break;
            case ZEND_INIT_STATIC_METHOD_CALL:
            case ZEND_NEW:
                /* self, static and parent compile to an unused op1; a class
                 * named in the code is a constant, and an expression a
                 * variable. */
                if (uses && opline->op1_type == IS_UNUSED) {
                    *uses |= OXPHP_USES_SCOPE;
                }
                break;
            case ZEND_INCLUDE_OR_EVAL:
                /* The code it runs takes this frame's scope and called scope
                 * for self and static (PHP 8.4, 8.5), so what that code names
                 * through them is not in this body to be found. */
                if (uses) {
                    *uses |= OXPHP_USES_SCOPE;
                }
                break;
            case ZEND_FETCH_CLASS_CONSTANT:
                if (uses && opline->op1_type == IS_UNUSED) {
                    *uses |= OXPHP_USES_SCOPE_DATA;
                }
                break;
            /* The class of a static property is op2 (zend_compile_static_prop()). */
            case ZEND_FETCH_STATIC_PROP_R:
            case ZEND_FETCH_STATIC_PROP_W:
            case ZEND_FETCH_STATIC_PROP_RW:
            case ZEND_FETCH_STATIC_PROP_IS:
            case ZEND_FETCH_STATIC_PROP_FUNC_ARG:
            case ZEND_FETCH_STATIC_PROP_UNSET:
            case ZEND_ASSIGN_STATIC_PROP:
            case ZEND_ASSIGN_STATIC_PROP_REF:
            case ZEND_ASSIGN_STATIC_PROP_OP:
            case ZEND_PRE_INC_STATIC_PROP:
            case ZEND_PRE_DEC_STATIC_PROP:
            case ZEND_POST_INC_STATIC_PROP:
            case ZEND_POST_DEC_STATIC_PROP:
            case ZEND_ISSET_ISEMPTY_STATIC_PROP:
            case ZEND_UNSET_STATIC_PROP:
                if (uses && opline->op2_type == IS_UNUSED) {
                    *uses |= OXPHP_USES_SCOPE_DATA;
                }
                break;
        }
    }

    for (uint32_t i = 0; i < op->num_dynamic_func_defs; i++) {
        const zend_op_array *def = op->dynamic_func_defs[i];
        /* A closure created from `def` starts from a copy of these. */
        if (uses && oxphp_statics_name_scope(def->static_variables)) {
            *uses |= OXPHP_USES_SCOPE;
        }
        zend_string *missing = oxphp_op_array_missing_here(def, uses);
        if (missing) {
            return missing;
        }
    }
    return NULL;
}

zend_string *oxphp_bridge_function_missing_here(const zend_op_array *op) {
    return oxphp_op_array_missing_here(op, NULL);
}

/* Record `p` in `seen`. Returns false when it already was there. */
static bool oxphp_first_visit(HashTable *seen, const void *p) {
    return zend_hash_index_add_empty_element(seen, (zend_ulong)(uintptr_t)p) != NULL;
}

/* `fn` if `ce` declares it rather than inherits it, and it has a body. */
static zend_string *oxphp_own_function_missing_here(const zend_function *fn,
                                                    const zend_class_entry *ce) {
    if (fn->common.scope != ce || fn->type != ZEND_USER_FUNCTION) {
        return NULL;
    }
    return oxphp_op_array_missing_here(&fn->op_array, NULL);
}

/* What `ce`'s constants and property defaults hold that a callback reading a
 * constant or static property through self::, static:: or parent:: reaches: a
 * callable that names a class that way, written as the value of a constant or
 * static property or in a constant expression, a non-static property's default
 * included (one the expression takes from another constant is not seen), and
 * on PHP 8.5 the closures its constant expressions hold, the default values of
 * its properties included. A thread creates such a closure the first time it reads
 * the constant or the property, or creates an object of the class. A constant
 * `ce` inherits is evaluated with the class or interface that declares it as
 * scope, which self:: in such a closure stands for (zend_update_class_constants(),
 * zend_get_class_constant_ex(), PHP 8.4, 8.5), so that class's are looked at in
 * its place. Each class's are looked at once: `seen` holds its constants
 * table for that, as oxphp_class_missing_here() holds the class itself.
 *
 * Only a class OPcache made immutable is looked at: its tables, the constants
 * it inherits included, stay as compiled, and each thread evaluates them into
 * memory of its own (mutable_data, static_members_table). Any other class is
 * evaluated in place by the request that loaded it. Such a class is refused on
 * any other thread (oxphp_class_of_another_request()), and the thread that
 * loaded it has no need of the check. */
static zend_string *oxphp_class_data_missing_here(const zend_class_entry *ce, uint32_t *uses,
                                                  HashTable *seen) {
    if (!(ce->ce_flags & ZEND_ACC_IMMUTABLE) || !oxphp_first_visit(seen, &ce->constants_table)) {
        return NULL;
    }
    zend_string *missing;
    zend_class_constant *c;
    ZEND_HASH_MAP_FOREACH_PTR(&ce->constants_table, c) {
        if (Z_TYPE(c->value) == IS_CONSTANT_AST) {
            missing = c->ce == ce
                ? oxphp_const_ast_missing_here(Z_ASTVAL(c->value), uses)
                : oxphp_class_data_missing_here(c->ce, uses, seen);
            if (missing) {
                return missing;
            }
        } else if (uses && oxphp_value_names_scope(&c->value)) {
            *uses |= OXPHP_USES_SCOPE;
        }
    } ZEND_HASH_FOREACH_END();
    for (int i = 0; i < ce->default_properties_count; i++) {
        if (Z_TYPE(ce->default_properties_table[i]) == IS_CONSTANT_AST) {
            missing = oxphp_const_ast_missing_here(
                Z_ASTVAL(ce->default_properties_table[i]), uses);
            if (missing) {
                return missing;
            }
        }
    }
    /* An inherited static property is an INDIRECT to the parent's slot. */
    for (int i = 0; i < ce->default_static_members_count; i++) {
        zval *dflt = &ce->default_static_members_table[i];
        if (Z_TYPE_P(dflt) == IS_CONSTANT_AST) {
            missing = oxphp_const_ast_missing_here(Z_ASTVAL_P(dflt), uses);
            if (missing) {
                return missing;
            }
        } else if (uses && oxphp_value_names_scope(dflt)) {
            *uses |= OXPHP_USES_SCOPE;
        }
    }
    return NULL;
}

#define OXPHP_ENUM_NOT_PRELOADED \
    " was not loaded by opcache.preload: every request that loads such an enum has " \
    "a copy of its own, cases included, and on a thread other than the one that " \
    "created the pool a Shared\\Pool callback would reach the copy of the request " \
    "that created it, so the code was not run"
#define OXPHP_CLASS_LINKED_IN_REQUEST \
    " was linked in the memory of the request that loaded it, not in OPcache's shared " \
    "memory: every request that loads such a class has a copy of its own, and on a " \
    "thread other than the one that created the pool a Shared\\Pool callback would " \
    "reach the copy of the request that created it, so the code was not run"

/* The refusal of `ce`, a class written in PHP, when it belongs to a request
 * other than the one this thread runs and this thread's class table does not
 * hold it; NULL otherwise.
 *
 * A class OPcache did not make immutable belongs to the request that loaded it.
 * Each request links a copy of its own of such a class, among them an enum
 * opcache.preload did not load, which OPcache's inheritance cache leaves out, a
 * class whose parent, interface or trait is not in shared memory, one with a
 * method whose type was checked against a class like these
 * (track_class_dependency()), one linked while that memory was full
 * (zend_do_link_class(), zend_lazy_class_load(), PHP 8.4, 8.5), and one
 * opcache.preload compiled but could not link, which the extension keeps out of
 * that cache.
 * Such a class and the methods it declares keep static properties, `static`
 * variables and run-time caches in that request's memory, behind direct pointers
 * rather than the slots each thread has of its own (zend_lazy_method_load()),
 * and a thread that runs them writes its own memory there
 * (zend_class_init_statics(), init_func_run_time_cache_i(), ZEND_BIND_STATIC).
 * Reading an enum's case the first time creates it from the enum looked up by
 * name, whose result is not checked, and stores it in the table of the copy read
 * (ZEND_AST_CONST_ENUM_INIT, zend_class_constants_table(), PHP 8.4, 8.5).
 *
 * A class opcache.preload loaded is the one every class table holds.
 *
 * The name may be another thread's: zend_hash_find_ptr_lc() would take a
 * reference to one with nothing to lower (zend_string_tolower(), PHP 8.4, 8.5). */
static zend_string *oxphp_class_of_another_request(const zend_class_entry *ce) {
    if ((ce->ce_flags & ZEND_ACC_IMMUTABLE)
            || zend_hash_str_find_ptr_lc(EG(class_table), ZSTR_VAL(ce->name), ZSTR_LEN(ce->name))
                == ce) {
        return NULL;
    }
    return (ce->ce_flags & ZEND_ACC_ENUM)
        ? zend_strpprintf(0, "Enum %s" OXPHP_ENUM_NOT_PRELOADED, ZSTR_VAL(ce->name))
        : zend_strpprintf(0, "Class %s" OXPHP_CLASS_LINKED_IN_REQUEST, ZSTR_VAL(ce->name));
}

/* Every method and property hook `ce` declares, and every one its parents
 * declare, and on PHP 8.5 the closures in their constant expressions. A
 * trait's methods and hooks are copied into the class that uses it, with that
 * class as their scope. A built-in class has no body to check, and its parents
 * are built in too. A class of another request is refused for itself. */
static zend_string *oxphp_class_missing_here(zend_class_entry *ce, HashTable *seen) {
    for (; ce && ce->type == ZEND_USER_CLASS; ce = ce->parent) {
        if (!oxphp_first_visit(seen, ce)) {
            return NULL;
        }
        zend_string *missing = oxphp_class_of_another_request(ce);
        if (missing) {
            return missing;
        }
#if PHP_VERSION_ID >= 80500
        missing = oxphp_class_data_missing_here(ce, NULL, seen);
        if (missing) {
            return missing;
        }
#endif
        zend_function *fn;
        ZEND_HASH_MAP_FOREACH_PTR(&ce->function_table, fn) {
            missing = oxphp_own_function_missing_here(fn, ce);
            if (missing) {
                return missing;
            }
        } ZEND_HASH_FOREACH_END();
        /* A hook is kept with its property, not in the method table. */
        zend_property_info *prop;
        ZEND_HASH_MAP_FOREACH_PTR(&ce->properties_info, prop) {
            for (uint32_t i = 0; prop->hooks && i < ZEND_PROPERTY_HOOK_COUNT; i++) {
                if (prop->hooks[i]) {
                    missing = oxphp_own_function_missing_here(prop->hooks[i], ce);
                    if (missing) {
                        return missing;
                    }
                }
            }
        } ZEND_HASH_FOREACH_END();
    }
    return NULL;
}

/* A class whose constant or static property a body reads through self::,
 * static:: or parent::. An enum is checked whole, as its cases are among its
 * constants and reading one can create it. Any other class is refused when it
 * is another request's, and has what its constants and property defaults hold
 * looked at otherwise — a non-static property's default included, and the
 * constants it inherits from the class or interface that declares them — as
 * have its parents. */
static zend_string *oxphp_scope_data_missing_here(zend_class_entry *ce, uint32_t *uses,
                                                  HashTable *seen) {
    if (ce && (ce->ce_flags & ZEND_ACC_ENUM)) {
        return oxphp_class_missing_here(ce, seen);
    }
    for (; ce && ce->type == ZEND_USER_CLASS; ce = ce->parent) {
        zend_string *missing = oxphp_class_of_another_request(ce);
        if (!missing) {
            missing = oxphp_class_data_missing_here(ce, uses, seen);
        }
        if (missing) {
            return missing;
        }
    }
    return NULL;
}

static zend_string *oxphp_call_missing_here(const zend_function *fn, zend_object *obj,
                                            zend_class_entry *called_scope, uint32_t uses,
                                            bool captures, HashTable *seen);

/* An object a callback reaches: a closure as the call it makes, with what it
 * captured when `captures` is set, any other object by its class. Its
 * properties are not looked at. */
static zend_string *oxphp_object_missing_here(zend_object *obj, bool captures, HashTable *seen) {
    if (obj->ce != zend_ce_closure) {
        return oxphp_class_missing_here(obj->ce, seen);
    }
    if (!oxphp_first_visit(seen, obj)) {
        return NULL;
    }
    zend_class_entry *called_scope;
    zend_function *fn;
    zend_object *this_obj;
    obj->handlers->get_closure(obj, &called_scope, &fn, &this_obj, true);
    return oxphp_call_missing_here(fn, this_obj, called_scope, 0, captures, seen);
}

/* A value a closure captured: an object, or what an array holds, through
 * references. */
static zend_string *oxphp_value_missing_here(zval *zv, HashTable *seen) {
    ZVAL_DEREF(zv);
    if (Z_TYPE_P(zv) == IS_OBJECT) {
        return oxphp_object_missing_here(Z_OBJ_P(zv), true, seen);
    }
    if (Z_TYPE_P(zv) != IS_ARRAY || !oxphp_first_visit(seen, Z_ARRVAL_P(zv))) {
        return NULL;
    }
    zval *item;
    ZEND_HASH_FOREACH_VAL_IND(Z_ARRVAL_P(zv), item) {
        zend_string *missing = oxphp_value_missing_here(item, seen);
        if (missing) {
            return missing;
        }
    } ZEND_HASH_FOREACH_END();
    return NULL;
}

/* `fn` called with `obj` as $this and `called_scope` as static, starting
 * from the OXPHP_USES_* flags in `uses`. Its body is checked, then, for a
 * closure and when `captures` is set, what it captured, then $this if the
 * body uses it, as any object it reaches, then the classes self and static
 * stand for: what their constants and property defaults hold if the body
 * reads a constant or static property through them, as
 * oxphp_scope_data_missing_here() says, and the classes whole if it calls a
 * method or creates an object through them. */
static zend_string *oxphp_call_missing_here(const zend_function *fn, zend_object *obj,
                                            zend_class_entry *called_scope, uint32_t uses,
                                            bool captures, HashTable *seen) {
    if (fn->type != ZEND_USER_FUNCTION) {
        /* A built-in function of a script class: a closure made from a method
         * only __call() or __callStatic() answers ($obj->make(...),
         * Closure::fromCallable()), which calls the magic method of its
         * scope, or an enum's cases(), from() or tryFrom(). The class it is
         * called on is checked as well, for any built-in function: the magic
         * method reaches that class's methods through $this, and it need not
         * be a child of the scope (self::make(...) in a closure bound to an
         * object of another class), and a built-in static method can create
         * an object of the class it is called on, whose __destruct() runs
         * when the object is thrown away (DateTime::createFromInterface()). */
        zend_string *missing = fn->common.scope && fn->common.scope->type == ZEND_USER_CLASS
            ? oxphp_class_missing_here(fn->common.scope, seen) : NULL;
        return missing ? missing : oxphp_class_missing_here(called_scope, seen);
    }
    zend_string *missing = oxphp_op_array_missing_here(&fn->op_array, &uses);
    if (missing) {
        return missing;
    }
    bool own_table = (fn->common.fn_flags & (ZEND_ACC_CLOSURE | ZEND_ACC_FAKE_CLOSURE))
        == ZEND_ACC_CLOSURE;
    /* A function's static variables as compiled. Those of a closure not made
     * from a function or method are looked at where they are copied for
     * another thread (oxphp_pool_prepare_elsewhere()): on PHP 8.4 this field
     * is the closure's own table, which its calls change
     * (zend_create_closure_ex()). */
    if (!own_table && oxphp_statics_name_scope(fn->op_array.static_variables)) {
        uses |= OXPHP_USES_SCOPE;
    }
    /* A closure's captured values, and its static variables, are in a table
     * of its own. A closure made from a function (Closure::fromCallable(),
     * f(...)) points at that function's static variables instead, which hold
     * nothing it captured. */
    if (captures && own_table) {
        HashTable *vars = ZEND_MAP_PTR_GET(fn->op_array.static_variables_ptr);
        if (vars) {
            zval *zv;
            ZEND_HASH_FOREACH_VAL(vars, zv) {
                missing = oxphp_value_missing_here(zv, seen);
                if (missing) {
                    return missing;
                }
            } ZEND_HASH_FOREACH_END();
        }
    }
    if ((uses & OXPHP_USES_THIS) && obj) {
        missing = oxphp_object_missing_here(obj, captures, seen);
        if (missing) {
            return missing;
        }
    }
    /* Before the classes whole: a closure in a constant expression can call a
     * method of its class through self:: in turn. */
    if (uses & OXPHP_USES_SCOPE_DATA) {
        missing = oxphp_scope_data_missing_here(fn->common.scope, &uses, seen);
        if (!missing) {
            missing = oxphp_scope_data_missing_here(called_scope, &uses, seen);
        }
        if (missing) {
            return missing;
        }
    }
    if (uses & OXPHP_USES_SCOPE) {
        missing = oxphp_class_missing_here(fn->common.scope, seen);
        if (!missing) {
            missing = oxphp_class_missing_here(called_scope, seen);
        }
    }
    return missing;
}

/* The same check for a stored callable, a Shared\Pool factory or $destroy.
 * Unlike a task, such a callable can carry objects and a class with it, so
 * what it reaches through them is checked too: $this, and the classes self
 * and static stand for, when its body uses them, runs eval() or include, or
 * holds a callable that names a class that way or the name of
 * forward_static_call(), written as a
 * literal, a static variable's initial
 * value, the value of any constant or static property or a property default
 * written as a constant expression, of those classes, their parents or the
 * interfaces they inherit a constant from once it reads a constant or static
 * property through them, or a parameter's default
 * value (above); the class a built-in function is called on; for __call() or
 * __callStatic(), which has no body of its own, called directly or through a
 * closure made from the method name, the class; and for
 * [$closure, '__invoke'], the closure. A class is checked whole:
 * every method and property hook it and its parents declare, __destruct()
 * included, whichever the call takes.
 *
 * With `captures`, which only the thread that created the pool passes, the
 * objects and closures the callable captured are checked too, and arrays of
 * them. Any other thread does not read them: the creating request can change
 * a variable captured by reference, or a closure's static variable, while it
 * would. A closure with variables of its own runs there only as one rebuilt
 * from copies of them, which hold no object but OxPHP\Shared ones
 * (oxphp_pool_prepare_elsewhere()).
 *
 * Other ways a callable reaches code are not checked: among them an object's
 * properties, what a static variable or a static property holds once set, and
 * a built-in object that holds others (ArrayObject, a Generator). A callback whose code
 * oxphp_op_array_in_request_memory() finds in request memory, where closures
 * made from one declaration share its run-time cache too, does not run on
 * another thread (oxphp_pool_prepare_elsewhere). A callable resolved through self,
 * static or parent that the code makes at run time is not found here either: it is
 * checked at the call, as PHP resolves it (oxphp_scope_callable_observer()). */
static zend_string *oxphp_pool_callable_missing_here(const zend_fcall_info_cache *fcc,
                                                     bool captures) {
    const zend_function *fn = fcc->function_handler;
    HashTable seen;
    zend_hash_init(&seen, 8, NULL, NULL, 0);
    zend_string *missing;
    if (!(fn->common.fn_flags & ZEND_ACC_CALL_VIA_TRAMPOLINE)) {
        missing = oxphp_call_missing_here(fn, fcc->object, fcc->called_scope, 0, captures, &seen);
    } else if (fcc->object && fcc->object->ce == zend_ce_closure) {
        missing = oxphp_object_missing_here(fcc->object, captures, &seen);
    } else {
        /* The class the call names, or the class of the object it is made on. */
        missing = oxphp_class_missing_here(fcc->called_scope, &seen);
    }
    zend_hash_destroy(&seen);
    return missing;
}

/* === A callable resolved through self, static or parent, as PHP resolves it === */

#include "Zend/zend_observer.h"

/* Whether a deprecation is the one PHP raises for such a callable (8.4.27, 8.5.12, 8.6.0).
 * In ["Base", "self::make"] the class of the calling frame becomes the called class,
 * and PHP deprecates the array rather than self. "static::" is left out because the
 * class named first must then extend the calling class, and no class this thread has
 * extends one it lacks; "Base::" because a named class does not come from the frame.
 * A class name holds no quote, so the first separator ends it. */
static bool oxphp_message_is_scope_callable(const zend_string *message) {
    if (zend_string_equals_literal(message, "Use of \"static\" in callables is deprecated")
            || zend_string_equals_literal(message, "Use of \"self\" in callables is deprecated")
            || zend_string_equals_literal(message, "Use of \"parent\" in callables is deprecated")) {
        return true;
    }
    if (!zend_string_starts_with_literal(message, "Callables of the form [\"")) {
        return false;
    }
    const char *method = strstr(ZSTR_VAL(message), "\", \"");
    if (!method) {
        return false;
    }
    method += strlen("\", \"");
    return strncasecmp(method, "self::", strlen("self::")) == 0
        || strncasecmp(method, "parent::", strlen("parent::")) == 0;
}

/* PHP resolves such a callable from the class of the nearest PHP frame, whether
 * this thread has loaded that class or not. Refuses it there: when that class or
 * its called class is another thread's and the walk finds what this thread lacks,
 * throws the Error naming it and returns true.
 *
 * A class in this thread's table has what its methods call on this thread, and
 * legacy code can make such calls in a loop, so only another thread's class is
 * walked. */
static bool oxphp_scope_callable_refuse_at_frame(void) {
    zend_execute_data *frame = EG(current_execute_data);
    while (frame && (!frame->func || !ZEND_USER_CODE(frame->func->type))) {
        frame = frame->prev_execute_data;
    }
    if (!frame) {
        return false;
    }
    zend_class_entry *classes[] = {frame->func->common.scope, zend_get_called_scope(frame)};
    HashTable seen;
    zend_hash_init(&seen, 8, NULL, NULL, 0);
    zend_string *missing = NULL;
    if (classes[1] == classes[0]) {
        classes[1] = NULL;
    }
    for (size_t i = 0; !missing && i < sizeof(classes) / sizeof(classes[0]); i++) {
        /* The _str_ form lowercases on the stack; legacy code makes these calls in a loop. */
        if (classes[i] && zend_hash_str_find_ptr_lc(EG(class_table), ZSTR_VAL(classes[i]->name),
                                                    ZSTR_LEN(classes[i]->name)) != classes[i]) {
            missing = oxphp_class_missing_here(classes[i], &seen);
        }
    }
    zend_hash_destroy(&seen);
    if (!missing) {
        return false;
    }
    zend_throw_error(NULL, "%s", ZSTR_VAL(missing));
    zend_string_release_ex(missing, 0);
    return true;
}

/* PHP deprecates such a callable as it resolves it (zend_is_callable_check_class(),
 * zend_is_callable_check_func(), zend_is_method_callable() on 8.6), so a callable
 * built at run time, which no reading of a callback before its call finds, is seen
 * here.
 * Observers run before any error handler, whatever error_reporting says
 * (zend_error_zstr_at()), but from 8.5 on (read in 8.5.12 and 8.6.0) a recorded
 * error that is not fatal reaches them only when replayed. OPcache records for
 * the whole compile of a file, where a stream wrapper can run, so a callable such
 * a wrapper resolves is seen after its method has run, from the frame of the
 * include.
 *
 * An exception pending when zend_is_callable_check_class() returns makes the
 * callable invalid (GH-21699), so the method does not start. ZEND_INIT_USER_CALL,
 * what call_user_func() compiles to, then throws a TypeError of its own with this
 * Error as its previous exception, as it does for an error handler that throws.
 *
 * PHP deprecates the array form later, in the method check, and still reports it
 * valid. Callers with a resolved callable see the exception first, though one that
 * keeps the callable, such as ob_start(), calls it later with nothing here to stop
 * it. zend_call_function() resolving one itself, behind call_user_function(),
 * pushes the frame anyway. A frame running with an exception pending is not safe
 * even when it calls nothing missing: on 8.4 a `new` there unwinds from a stale
 * throw position and can end the process. So the throw raises the interrupt, and
 * the interrupt handler sends that frame to this Error before its first opcode.
 *
 * A caller that resolves with the deprecation suppressed and calls what it resolved
 * raises nothing here. On 8.6.0 filter_*() with FILTER_CALLBACK do
 * (ext/filter/callback_filter.c:22,29), and oxphp_scope_callable_refuse() checks
 * their callback before they run, along with one a filter can rewrite before they
 * resolve it; on 8.4 and 8.5 they call it through call_user_function(). */
static void oxphp_scope_callable_observer(int type, zend_string *file, uint32_t line,
                                          zend_string *message) {
    (void) file;
    (void) line;
    if (type == E_DEPRECATED && oxphp_message_is_scope_callable(message)
            && oxphp_scope_callable_refuse_at_frame()) {
        zend_atomic_bool_store_ex(&EG(vm_interrupt), true);
    }
}

/* The length of the class part of "Class::method", split at the last "::" as
 * zend_is_method_callable() splits it (8.6.0); false when there is none. */
static bool oxphp_callable_class_part(const zend_string *callable, size_t *len) {
    const char *colon = zend_memrchr(ZSTR_VAL(callable), ':', ZSTR_LEN(callable));
    if (!colon || colon == ZSTR_VAL(callable) || colon[-1] != ':') {
        return false;
    }
    *len = (size_t) (colon - 1 - ZSTR_VAL(callable));
    return true;
}

static bool oxphp_names_calling_class(const char *name, size_t len, bool or_static) {
    return (len == strlen("self") && strncasecmp(name, "self", len) == 0)
        || (len == strlen("parent") && strncasecmp(name, "parent", len) == 0)
        || (or_static && len == strlen("static") && strncasecmp(name, "static", len) == 0);
}

/* Whether resolving the callable raises a deprecation oxphp_message_is_scope_callable()
 * accepts, read off its shape as zend_is_callable_at_frame() reads it (8.6.0); "static::"
 * in the method of an array is left out for the reason given there. Whether it resolves
 * is not checked, since resolving can run an autoloader for the class named first: a
 * callable PHP would reject gets the refusal's Error in place of PHP's TypeError. */
static bool oxphp_callable_is_scope_form(const zval *callable) {
    size_t len;
    if (Z_TYPE_P(callable) == IS_STRING) {
        return oxphp_callable_class_part(Z_STR_P(callable), &len)
            && oxphp_names_calling_class(Z_STRVAL_P(callable), len, true);
    }
    if (Z_TYPE_P(callable) != IS_ARRAY || zend_hash_num_elements(Z_ARRVAL_P(callable)) != 2) {
        return false;
    }
    zval *target = zend_hash_index_find(Z_ARRVAL_P(callable), 0);
    zval *method = zend_hash_index_find(Z_ARRVAL_P(callable), 1);
    if (!target || !method) {
        return false;
    }
    ZVAL_DEREF(target);
    ZVAL_DEREF(method);
    if (Z_TYPE_P(method) != IS_STRING) {
        return false;
    }
    if (Z_TYPE_P(target) == IS_STRING
            && oxphp_names_calling_class(Z_STRVAL_P(target), Z_STRLEN_P(target), true)) {
        return true;
    }
    return (Z_TYPE_P(target) == IS_STRING || Z_TYPE_P(target) == IS_OBJECT)
        && oxphp_callable_class_part(Z_STR_P(method), &len)
        && oxphp_names_calling_class(Z_STRVAL_P(method), len, false);
}

bool oxphp_scope_callable_refuse(const zval *callable, bool may_change) {
    return (may_change || oxphp_callable_is_scope_form(callable))
        && oxphp_scope_callable_refuse_at_frame();
}

void oxphp_scope_callable_check_register(void) {
    zend_observer_error_register(oxphp_scope_callable_observer);
}

/* === Code compiled for another thread: cover its MAP_PTR slots here === */

/* The highest CG(map_ptr_last) of any thread that has handed code to another.
 * Only ever grows. */
static _Atomic size_t oxphp_handoff_map_ptr_last;

/**
 * Called on the thread that hands code to another one: an async task's
 * source, or the thread that stores a Shared\Pool callable.
 *
 * The functions, closures and classes OPcache caches in shared memory reach
 * their runtime cache, static variables, static properties and other
 * per-thread data through MAP_PTR offsets into the running thread's
 * CG(map_ptr_base) table. OPcache grows a thread's table only while that
 * thread itself loads or caches a script or links a class, so a thread that
 * runs code cached after its own last load can meet offsets past the end of
 * its table, and ZEND_MAP_PTR_GET/SET do not check. The handing thread's table
 * covers every offset in the code it hands over: it loaded or cached that code
 * itself, or was handed it and covered it first.
 *
 * Without OPcache's shared memory nothing is published. Code then reaches that
 * data through direct pointers, and its only offsets are the class-lookup
 * slots of its class names, which each thread numbers on its own: the names
 * it interns while compiling a request's scripts, numbered again from the
 * start after every request, and under opcache.file_cache_only the class
 * names of each script it loads from the file cache. Zend trusts such a slot
 * below CG(map_ptr_last) (ZSTR_VALID_CE_CACHE), so raising another thread's
 * map_ptr_last over them would have it read a class another thread stored
 * there. A thread interns strings for a request only without shared memory,
 * which is how zend_deactivate() tells the two apart too, but a script loaded
 * from the file cache interns none, so file_cache_only is read as well. With
 * shared memory and opcache.file_cache set, OPcache also loads scripts from
 * the file cache while its shared memory is full or restarting, and numbers
 * their class names the same way; those names give their numbers up as the
 * script loads (oxphp_compile_slots_settle()).
 */
static void oxphp_publish_map_ptr_last(void) {
    if (zend_hash_num_elements(&CG(interned_strings)) > 0) {
        return;
    }
    zend_string *file_cache_only = zend_ini_str(
        "opcache.file_cache_only", sizeof("opcache.file_cache_only") - 1, false);
    if (file_cache_only && zend_ini_parse_bool(file_cache_only)) {
        return;
    }
    size_t last = CG(map_ptr_last);
    size_t seen = atomic_load(&oxphp_handoff_map_ptr_last);
    while (seen < last
        && !atomic_compare_exchange_weak(&oxphp_handoff_map_ptr_last, &seen, last)) {
    }
}

/**
 * Called on the thread about to run code another thread handed over, before
 * it does: grows this thread's table to cover every offset published so far.
 * zend_map_ptr_extend() does nothing when this thread's CG(map_ptr_last)
 * already reaches that mark, and zero-fills the slots it adds.
 */
static void oxphp_cover_map_ptr_last(void) {
    zend_map_ptr_extend(atomic_load(&oxphp_handoff_map_ptr_last));
}

/* === Class-lookup slots a compile numbers on this thread alone === */

/* A class name keeps the MAP_PTR offset of its class-lookup slot in its
 * refcount (zend_alloc_ce_cache(), ZSTR_VALID_CE_CACHE(), PHP 8.4 / 8.5). A
 * name it took one from is looked up by hash from then on. */
typedef struct {
    size_t from;
    size_t to;
    size_t taken;      /* distinct numbers in [from, to) taken back, counted when `seen` is set */
    uint8_t *seen;     /* one bit per number in [from, to), or NULL */
} oxphp_slot_range;

static void oxphp_slot_take(oxphp_slot_range *r, zend_string *name) {
    if (!name || !ZSTR_HAS_CE_CACHE(name) || (GC_FLAGS(name) & IS_STR_PERMANENT)) {
        return;
    }
    size_t index = (GC_REFCOUNT(name) - 1) / sizeof(void *);
    if (index < r->from || index >= r->to) {
        return;
    }
    SET_CE_CACHE(GC_REFCOUNT(name), NULL);
    GC_DEL_FLAGS(name, IS_STR_CLASS_NAME_MAP_PTR);
    GC_SET_REFCOUNT(name, 1);
    if (r->seen) {
        size_t bit = index - r->from;
        if (!(r->seen[bit / 8] & (1u << (bit % 8)))) {
            r->seen[bit / 8] |= (uint8_t)(1u << (bit % 8));
            r->taken++;
        }
    }
}

static void oxphp_slot_take_type(oxphp_slot_range *r, const zend_type *type) {
    if (ZEND_TYPE_HAS_LIST(*type)) {
        const zend_type *member;
        ZEND_TYPE_LIST_FOREACH(ZEND_TYPE_LIST(*type), member) {
            oxphp_slot_take_type(r, member);
        } ZEND_TYPE_LIST_FOREACH_END();
    } else if (ZEND_TYPE_HAS_NAME(*type)) {
        oxphp_slot_take(r, ZEND_TYPE_NAME(*type));
    }
}

/* The literals are read too: they can be the same string as a name OPcache
 * numbered in a class the walk does not reach, such as a conditional class of
 * a file included again, whose copy OPcache does not add to the class table.
 * A name only such a class holds is not found. */
static void oxphp_slot_take_op_array(oxphp_slot_range *r, zend_op_array *op) {
    if (op->type != ZEND_USER_FUNCTION) {
        return;
    }
    if (op->arg_info) {
        zend_arg_info *arg = op->arg_info;
        zend_arg_info *end = arg + op->num_args;
        if (op->fn_flags & ZEND_ACC_HAS_RETURN_TYPE) {
            arg--;
        }
        if (op->fn_flags & ZEND_ACC_VARIADIC) {
            end++;
        }
        for (; arg < end; arg++) {
            oxphp_slot_take_type(r, &arg->type);
        }
    }
    for (int i = 0; i < op->last_literal; i++) {
        if (Z_TYPE(op->literals[i]) == IS_STRING) {
            oxphp_slot_take(r, Z_STR(op->literals[i]));
        }
    }
    for (uint32_t i = 0; i < op->num_dynamic_func_defs; i++) {
        oxphp_slot_take_op_array(r, op->dynamic_func_defs[i]);
    }
}

static void oxphp_slot_take_class(oxphp_slot_range *r, zend_class_entry *ce) {
    if (ce->type != ZEND_USER_CLASS) {
        return;
    }
    oxphp_slot_take(r, ce->name);
    zend_function *fn;
    ZEND_HASH_MAP_FOREACH_PTR(&ce->function_table, fn) {
        oxphp_slot_take_op_array(r, &fn->op_array);
    } ZEND_HASH_FOREACH_END();
    zend_property_info *prop;
    ZEND_HASH_MAP_FOREACH_PTR(&ce->properties_info, prop) {
        oxphp_slot_take_type(r, &prop->type);
        if (prop->hooks) {
            for (uint32_t i = 0; i < ZEND_PROPERTY_HOOK_COUNT; i++) {
                if (prop->hooks[i]) {
                    oxphp_slot_take_op_array(r, &prop->hooks[i]->op_array);
                }
            }
        }
    } ZEND_HASH_FOREACH_END();
    zend_class_constant *c;
    ZEND_HASH_MAP_FOREACH_PTR(CE_CONSTANTS_TABLE(ce), c) {
        oxphp_slot_take_type(r, &c->type);
    } ZEND_HASH_FOREACH_END();
}

typedef struct {
    size_t map_ptr_last;
    uint32_t functions_used;
    uint32_t classes_used;
    uint32_t interned_used;
} oxphp_compile_mark;

/* Each CG() and EG() in this library is a call into libphp, and this runs on every
 * include, most of which OPcache serves without a compile: the globals are looked up
 * once. */
static void oxphp_compile_mark_take(oxphp_compile_mark *mark) {
    const zend_compiler_globals *const cg = TSRMG_FAST_BULK(compiler_globals_offset, zend_compiler_globals *);
    mark->map_ptr_last = cg->map_ptr_last;
    mark->functions_used = cg->function_table->nNumUsed;
    mark->classes_used = cg->class_table->nNumUsed;
    mark->interned_used = cg->interned_strings.nNumUsed;
}

/* What a compile added: the script's code, and the functions and classes it
 * declared on loading. */
static void oxphp_slot_take_compiled(oxphp_slot_range *r, const oxphp_compile_mark *mark,
                                     zend_op_array *op) {
    if (op) {
        oxphp_slot_take_op_array(r, op);
    }
    zend_function *fn;
    ZEND_HASH_MAP_FOREACH_PTR_FROM(CG(function_table), fn, mark->functions_used) {
        oxphp_slot_take_op_array(r, &fn->op_array);
    } ZEND_HASH_FOREACH_END();
    zend_class_entry *ce;
    ZEND_HASH_MAP_FOREACH_PTR_FROM(CG(class_table), ce, mark->classes_used) {
        oxphp_slot_take_class(r, ce);
    } ZEND_HASH_FOREACH_END();
}

static void oxphp_slot_take_interned(oxphp_slot_range *r, uint32_t from, uint32_t to) {
    if (zend_hash_num_elements(&CG(interned_strings)) == 0) {
        return;
    }
    Bucket *b;
    ZEND_HASH_MAP_FOREACH_BUCKET_FROM(&CG(interned_strings), b, from) {
        if ((uint32_t)(b - CG(interned_strings).arData) >= to) {
            break;
        }
        oxphp_slot_take(r, b->key);
    } ZEND_HASH_FOREACH_END();
}

/*
 * Class-lookup slots stay in a thread's table from their first use on, and
 * Zend trusts one by its number alone (ZSTR_VALID_CE_CACHE). Two cases number
 * names on one thread only, where another thread's names can carry the same
 * numbers:
 *
 * - With shared memory, a script OPcache loads from its file cache into this
 *   thread's memory, while that memory is full or restarting, gets numbers from
 *   this thread's CG(map_ptr_last), and OPcache's own count of the numbers it
 *   gave out (ZCSG(map_ptr_last)) does not move: the next script it caches
 *   numbers its names from there again (zend_file_cache_script_load(),
 *   zend_accel_get_class_name_map_ptr(), PHP 8.4 / 8.5). The names of it the
 *   walk reaches give their slots up, here and wherever
 *   oxphp_publish_map_ptr_last() makes another thread cover them.
 *
 * - Without shared memory, the names an async task's thread compiles are
 *   numbered from the table's end, past which the names in code another thread
 *   hands over have to stay, or the task reads a class that thread's request
 *   never looked up. Those names give their slots up too, and the table's end
 *   goes back when that accounts for every number the compile gave out;
 *   otherwise some name still holds one and it stays.
 */
static void oxphp_compile_slots_settle(const oxphp_compile_mark *mark, zend_op_array *op,
                                       bool bailed_out) {
    oxphp_slot_range r = { mark->map_ptr_last, CG(map_ptr_last), 0, NULL };
    if (r.to <= r.from) {
        return;
    }
    if (oxphp_opcache_has_shm()) {
        if (op && op->refcount == NULL && !oxphp_in_opcache_shm(op->opcodes)) {
            oxphp_slot_take_compiled(&r, mark, op);
        }
        return;
    }
    if (!oxphp_bridge_is_async_worker()) {
        return;
    }
    r.seen = ecalloc((r.to - r.from + 7) / 8, 1);
    if (!bailed_out) {
        oxphp_slot_take_compiled(&r, mark, op);
    }
    oxphp_slot_take_interned(&r, mark->interned_used, UINT32_MAX);
    if (r.taken < r.to - r.from) {
        oxphp_slot_take_interned(&r, 0, mark->interned_used);
    }
    if (r.taken == r.to - r.from) {
        CG(map_ptr_last) = r.from;
    }
    efree(r.seen);
}

static zend_op_array *(*oxphp_slots_prev_compile_file)(zend_file_handle *file_handle, int type);
static zend_op_array *(*oxphp_slots_prev_compile_string)(zend_string *source, const char *filename,
                                                         zend_compile_position position);

/* A fatal error that ends a compile leaves the numbers it gave out, and the
 * thread lives on past it. Only the interned names are read then, and only
 * without shared memory: early binding adds a class to the class table before
 * linking it, which the error can cut short (zend_try_early_bind(), PHP 8.4 /
 * 8.5). A script OPcache was loading from its file cache when the error came
 * keeps its numbers: its names are in the loaded copy, not the interned table. */
static zend_op_array *oxphp_slots_compile_file(zend_file_handle *file_handle, int type) {
    oxphp_compile_mark mark;
    oxphp_compile_mark_take(&mark);
    zend_op_array *volatile op = NULL;
    /* zend_try with EG() looked up once, for the reason oxphp_compile_mark_take() gives.
     * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend.h zend_try, zend_catch, zend_end_try */
    zend_executor_globals *const eg = TSRMG_FAST_BULK(executor_globals_offset, zend_executor_globals *);
    JMP_BUF *const outer_bailout = eg->bailout;
    JMP_BUF bailout;
    eg->bailout = &bailout;
    if (SETJMP(bailout) == 0) {
        op = oxphp_slots_prev_compile_file(file_handle, type);
        eg->bailout = outer_bailout;
    } else {
        eg->bailout = outer_bailout;
        oxphp_compile_slots_settle(&mark, NULL, true);
        zend_bailout();
    }
    oxphp_compile_slots_settle(&mark, op, false);
    return op;
}

static zend_op_array *oxphp_slots_compile_string(zend_string *source, const char *filename,
                                                 zend_compile_position position) {
    oxphp_compile_mark mark;
    oxphp_compile_mark_take(&mark);
    zend_op_array *volatile op = NULL;
    zend_try {
        op = oxphp_slots_prev_compile_string(source, filename, position);
    } zend_catch {
        oxphp_compile_slots_settle(&mark, NULL, true);
        zend_bailout();
    } zend_end_try();
    oxphp_compile_slots_settle(&mark, op, false);
    return op;
}

void oxphp_compile_slots_install(void) {
    if (zend_compile_file == oxphp_slots_compile_file) {
        return;
    }
    oxphp_slots_prev_compile_file = zend_compile_file;
    zend_compile_file = oxphp_slots_compile_file;
    oxphp_slots_prev_compile_string = zend_compile_string;
    zend_compile_string = oxphp_slots_compile_string;
}

/* === Opcode handler table, built before any PHP thread but this one === */

#include "Zend/zend_vm.h"  /* zend_vm_set_opcode_handler(), zend_serialize_opcode_handler() */

/* zend_serialize_opcode_handler() builds its handler table on first use, with no
 * lock, and publishes the pointer before filling it. OPcache calls it to store a
 * script in opcache.file_cache under no lock two scripts share, so two threads'
 * first stores can read an empty table and crash (PHP 8.4.28 / 8.5.13 / 8.6.0,
 * php-src GH-25910).
 * Drop this once every supported version builds the table in zend_vm_init(). */
void oxphp_opcode_handlers_table_build(void) {
    zend_op op;
    memset(&op, 0, sizeof(op));
    op.opcode = ZEND_NOP;
    op.op1_type = op.op2_type = op.result_type = IS_UNUSED;
    /* The table lookup needs a handler that is in it; NULL is not. */
    zend_vm_set_opcode_handler(&op);
    zend_serialize_opcode_handler(&op);
}

/* === Async Promise: Fixup run_time_cache for cross-thread execution === */

/* A task's closure is built from a copy of the dispatching closure, whose
 * run-time cache is a direct pointer into the dispatching thread's memory.
 * ZEND_ACC_HEAP_RT_CACHE makes zend_create_closure() give the closure a cache
 * of its own from this thread's heap, which destroy_op_array() frees with it
 * (PHP 8.4 / 8.5 zend_create_closure_ex()). Without the flag the closure would
 * reuse that pointer, and with a NULL one take a cache from CG(arena), which
 * on the async thread lasts as long as the thread. */
static void oxphp_fixup_run_time_cache(zend_op_array *op) {
    ZEND_ASSERT(ZEND_MAP_PTR_GET(op->run_time_cache) != NULL);
    op->fn_flags |= ZEND_ACC_HEAP_RT_CACHE;
}

/* Puts a reference in each slot of `to`, a copy of the closure variables table
 * `from`, where `from` holds one: `from`'s own when `share`, else a new one
 * holding the value the copy took. zend_array_dup(), which zend_create_closure()
 * and `clone` copy a closure's table with, turns a reference that only the
 * table holds into its value (zend_array_dup_value(), PHP 8.4 / 8.5). A
 * `static` a call has set is one, and a release build of the engine reads a
 * `static` whose initializer the compiler did not fold to a literal as a
 * reference without checking (ZEND_BIND_INIT_STATIC_OR_JMP): the copy would
 * crash on reaching it. A shared reference is held twice, and the engine hands
 * one held twice out as itself, not as a copy of its value (zval_add_ref(),
 * which getStaticVariables() copies with, and zend_array_dup_value()).
 * zend_array_dup() keeps every slot at its index: nothing is ever deleted from
 * the table, and ZEND_BIND_STATIC finds a slot by its offset. */
static void oxphp_closure_vars_keep_refs(HashTable *from, HashTable *to, bool share) {
    if (!from || !to || from == to) {
        return;
    }
    for (uint32_t i = 0; i < from->nNumUsed; i++) {
        zval *ref = &from->arData[i].val;
        zval *slot = &to->arData[i].val;
        if (Z_ISREF_P(ref) && !Z_ISREF_P(slot)) {
            if (share) {
                zval_ptr_dtor(slot);
                ZVAL_COPY(slot, ref);
            } else {
                ZVAL_MAKE_REF(slot);
            }
        }
    }
}

/* === Async Promise: Reconstruct closure (shared sync + fiber path) === */

int oxphp_reconstruct_async_closure(
    zend_op_array *op_array,
    HashTable *static_vars,
    oxphp_closure_this *this_ptr,
    zval *out_closure,
    zend_fcall_info *fci,
    zend_fcall_info_cache *fcc,
    HashTable **out_own_static_vars,
    char **exc_class,
    char **exc_message
) {
    zend_function func;
    *out_own_static_vars = NULL;

    /* The task runs on a thread that never ran the script it came from. */
    zend_string *missing = oxphp_op_array_missing_here(op_array, NULL);
    if (missing) {
        *exc_class = strdup("Error");
        *exc_message = strdup(ZSTR_VAL(missing));
        zend_string_release_ex(missing, 0);
        return -1;
    }

    /* The closures the task creates, and on PHP 8.5 the callables in its
     * constant expressions, use MAP_PTR offsets the source thread's table
     * covers, not necessarily this one's. */
    oxphp_cover_map_ptr_last();

    /* A closure made from a function (f(...)) uses the table its op_array's
     * MAP_PTR points at instead of a copy (zend_create_closure_ex(), PHP 8.4 /
     * 8.5 / 8.6), and does not free it. The pool frees `static_vars` once this
     * call returns, while the task can reach a `static` after its first
     * suspend, so such a closure gets a copy the task's fiber frees after the
     * closure. */
    HashTable *vars = static_vars;
    if (static_vars && (op_array->fn_flags & ZEND_ACC_FAKE_CLOSURE)) {
        vars = zend_array_dup(static_vars);
        *out_own_static_vars = vars;
    }

    memcpy(&func, op_array, sizeof(zend_op_array));
    func.op_array.static_variables = vars;

    /* Outside OPcache's shared memory the body, its refcount and the
     * closure's name live in the memory of the request that compiled or loaded
     * the code, which owns their lifetime. The closure built here must not
     * count them from this thread, nor free the body when its count reaches
     * zero. A body in shared memory already has no refcount, and its name is
     * interned. */
    func.op_array.refcount = NULL;
    zend_string *own_name = NULL;
    if (!ZSTR_IS_INTERNED(func.op_array.function_name)) {
        own_name = zend_string_init(
            ZSTR_VAL(func.op_array.function_name), ZSTR_LEN(func.op_array.function_name), 0);
        func.op_array.function_name = own_name;
    }

    oxphp_fixup_run_time_cache(&func.op_array);

    /* Copied from the dispatching closure, the MAP_PTR names that closure's
     * table in the dispatching thread's memory. zend_create_closure() reads
     * the table from the MAP_PTR, except on PHP 8.4 for a closure not made
     * from a function, which reads op_array.static_variables (8.4 / 8.5 /
     * 8.6): pointed at `vars`, both name this thread's copy. A closure not
     * made from a function copies it into a table of its own, which it frees. */
    if (vars) {
        ZEND_MAP_PTR_INIT(func.op_array.static_variables_ptr, vars);
    }

    zend_create_closure(out_closure, &func,
        NULL, /* scope */
        NULL, /* called_scope */
        this_ptr /* this_ptr, may be NULL */
    );
    /* static_vars holds a reference where the dispatching request's table did
     * (oxphp_portable_serialize_closure_vars()), until the pool frees it after
     * the task's first run to a suspend: the task's references are its own. */
    oxphp_closure_vars_keep_refs(static_vars, ZEND_MAP_PTR_GET(
        zend_get_closure_method_def(Z_OBJ_P(out_closure))->op_array.static_variables_ptr),
        false);
    /* The closure took its own reference to the name. */
    if (own_name) {
        zend_string_release_ex(own_name, 0);
    }

    if (zend_fcall_info_init(out_closure, 0, fci, fcc, NULL, NULL) != SUCCESS) {
        zval_ptr_dtor(out_closure);
        if (*out_own_static_vars) {
            zend_array_destroy(*out_own_static_vars);
            *out_own_static_vars = NULL;
        }
        *exc_class = strdup("RuntimeException");
        *exc_message = strdup("Failed to initialize async closure call");
        return -1;
    }
    return 0;
}

/* === Async Promise: Borrow Proxy === */

/* CE pointer set by oxphp_sapi.c during MINIT via oxphp_bridge_set_borrow_proxy_ce() */
static zend_class_entry *borrow_proxy_ce = NULL;

void oxphp_bridge_set_borrow_proxy_ce(zend_class_entry *ce) {
    borrow_proxy_ce = ce;
}

int oxphp_ht_has_non_shareable_objects(HashTable *ht) {
    if (!ht) return 0;
    zval *val;
    ZEND_HASH_FOREACH_VAL(ht, val) {
        zval *check = val;
        if (Z_TYPE_P(check) == IS_REFERENCE) {
            check = Z_REFVAL_P(check);
        }
        if (Z_TYPE_P(check) == IS_RESOURCE) return 1;
        if (Z_TYPE_P(check) == IS_OBJECT) {
            if (!oxphp_is_shareable((void *)check)) return 1;
        }
        if (Z_TYPE_P(check) == IS_ARRAY) {
            if (oxphp_ht_has_non_shareable_objects(Z_ARRVAL_P(check))) return 1;
        }
    } ZEND_HASH_FOREACH_END();
    return 0;
}

void oxphp_arr_add_zval(zval *arr, const char *key, zval *val) {
    if (!arr || Z_TYPE_P(arr) != IS_ARRAY || !key || !val) return;
    zval copy;
    ZVAL_COPY(&copy, val);
    zend_hash_str_add_new(Z_ARRVAL_P(arr), key, strlen(key), &copy);
}

void oxphp_arr_add_index_zval(zval *arr, zend_ulong idx, zval *val) {
    if (!arr || Z_TYPE_P(arr) != IS_ARRAY || !val) return;
    zval copy;
    ZVAL_COPY(&copy, val);
    zend_hash_index_add_new(Z_ARRVAL_P(arr), idx, &copy);
}

void oxphp_create_borrow_proxy(zval *dst) {
    if (!borrow_proxy_ce) {
        ZVAL_NULL(dst);
        return;
    }
    object_init_ex(dst, borrow_proxy_ce);
}

/* ─── Fiber TLS Context Callbacks ──────────────────────── */

/*
 * Global (not __thread) — set once at startup BEFORE any worker threads
 * are spawned, so no data race. Same pattern as worker/async callbacks.
 */
static oxphp_fiber_save_ctx_fn_t    rust_fiber_save_ctx    = NULL;
static oxphp_fiber_restore_ctx_fn_t rust_fiber_restore_ctx = NULL;
static oxphp_fiber_drop_ctx_fn_t    rust_fiber_drop_ctx    = NULL;

void oxphp_bridge_set_fiber_ctx_callbacks(
    oxphp_fiber_save_ctx_fn_t save_fn,
    oxphp_fiber_restore_ctx_fn_t restore_fn,
    oxphp_fiber_drop_ctx_fn_t drop_fn
) {
    rust_fiber_save_ctx    = save_fn;
    rust_fiber_restore_ctx = restore_fn;
    rust_fiber_drop_ctx    = drop_fn;
}

void oxphp_bridge_fiber_save_ctx(uint64_t fiber_id) {
    if (__builtin_expect(rust_fiber_save_ctx != NULL, 1)) {
        rust_fiber_save_ctx(fiber_id);
    }
}

void oxphp_bridge_fiber_restore_ctx(uint64_t fiber_id) {
    if (__builtin_expect(rust_fiber_restore_ctx != NULL, 1)) {
        rust_fiber_restore_ctx(fiber_id);
    }
}

void oxphp_bridge_fiber_drop_ctx(uint64_t fiber_id) {
    if (__builtin_expect(rust_fiber_drop_ctx != NULL, 1)) {
        rust_fiber_drop_ctx(fiber_id);
    }
}

/* ─── Fiber Timer Service ──────────────────────────────── */

/*
 * Global (not __thread) — set once at startup BEFORE any worker threads
 * are spawned, so no data race. Same pattern as worker/async callbacks.
 */
static oxphp_timer_register_fn_t rust_timer_register = NULL;
static oxphp_timer_poll_fn_t     rust_timer_poll     = NULL;
static oxphp_timer_remove_fn_t   rust_timer_remove   = NULL;

void oxphp_bridge_set_timer_callbacks(
    oxphp_timer_register_fn_t reg,
    oxphp_timer_poll_fn_t poll,
    oxphp_timer_remove_fn_t rem
) {
    rust_timer_register = reg;
    rust_timer_poll     = poll;
    rust_timer_remove   = rem;
}

uint64_t oxphp_bridge_timer_register(uint64_t duration_ms) {
    if (__builtin_expect(rust_timer_register != NULL, 1)) {
        return rust_timer_register(duration_ms);
    }
    return 0;
}

uint32_t oxphp_bridge_timer_poll(uint64_t *out_ids, uint32_t max_count) {
    if (__builtin_expect(rust_timer_poll != NULL, 1)) {
        return rust_timer_poll(out_ids, max_count);
    }
    return 0;
}

void oxphp_bridge_timer_remove(uint64_t timer_id) {
    if (__builtin_expect(rust_timer_remove != NULL, 1)) {
        rust_timer_remove(timer_id);
    }
}

/* ═══════════════════════════════════════════════════════════
 *  APM Hook Infrastructure — Two-Phase Design
 *
 *  Phase 1 — Registration + Approval (global, during init):
 *    1) Rust calls oxphp_apm_register_hook() before PHP startup
 *       to record which functions should be hooked (pending list).
 *    2) oxphp_apm_approve_registered_hooks() runs during MINIT —
 *       validates each pending hook against CG(class_table)/CG(function_table)
 *       and copies approved entries to a global read-only list.
 *
 *  Phase 2 — Installation (per-thread, during first RINIT):
 *    3) oxphp_apm_install_on_thread() reads the global approved list
 *       and installs hooks into THIS thread's function tables.
 *       Idempotent — no-op after first call per thread.
 *
 *  Thread safety: pending + approved lists are global, written once
 *  before workers start, read-only after. Installed hooks (apm_hooks,
 *  apm_hook_count) are __thread — each ZTS worker has its own copy.
 * ═══════════════════════════════════════════════════════════ */

/* ── Types ── */

typedef struct {
    char class_name[128];
    char func_name[128];
} oxphp_apm_pending_hook_t;

typedef struct {
    char class_name[128];
    char func_name[128];
    zif_handler original_handler; /* captured during MINIT, before the wrapper replaces it */
} oxphp_apm_approved_hook_t;

typedef struct {
    char class_name[128];
    char func_name[128];
    zif_handler original_handler;
} oxphp_apm_hook_t;

/* ── Global state (written once during init, read-only after) ── */

static oxphp_apm_pending_hook_t apm_pending_hooks[OXPHP_APM_MAX_HOOKS];
static int apm_pending_count = 0;

static oxphp_apm_approved_hook_t approved_hooks[OXPHP_APM_MAX_HOOKS];
static int approved_hook_count = 0;

static oxphp_apm_before_fn_t apm_before_fn = NULL;
static oxphp_apm_after_fn_t  apm_after_fn  = NULL;

static void oxphp_apm_conn_mark(void *this_zv);

/* ── Per-thread state ── */

static __thread oxphp_apm_hook_t apm_hooks[OXPHP_APM_MAX_HOOKS];
static __thread int apm_hook_count = 0;
static __thread int apm_hooks_installed = 0;

/* ── Callbacks (set by Rust before PHP startup) ── */

void oxphp_apm_set_before(oxphp_apm_before_fn_t fn) { apm_before_fn = fn; }
void oxphp_apm_set_after(oxphp_apm_after_fn_t fn)   { apm_after_fn = fn; }

/* ── Registration (called by Rust before PHP startup) ── */

void oxphp_apm_register_hook(const char *class_name, const char *func_name) {
    if (!func_name || apm_pending_count >= OXPHP_APM_MAX_HOOKS) return;

    oxphp_apm_pending_hook_t *entry = &apm_pending_hooks[apm_pending_count];
    strncpy(entry->class_name, class_name ? class_name : "", sizeof(entry->class_name) - 1);
    entry->class_name[sizeof(entry->class_name) - 1] = '\0';
    strncpy(entry->func_name, func_name, sizeof(entry->func_name) - 1);
    entry->func_name[sizeof(entry->func_name) - 1] = '\0';

    apm_pending_count++;
}

/* ── Hook wrapper (per-thread, replaces original handler) ── */

static void oxphp_apm_hook_wrapper(zend_execute_data *execute_data, zval *return_value) {
    const char *fname = (execute_data->func->common.function_name)
        ? ZSTR_VAL(execute_data->func->common.function_name) : "";
    const char *cname = (execute_data->func->common.scope)
        ? ZSTR_VAL(execute_data->func->common.scope->name) : "";

    /* Find the hook entry to get the original handler. Case-insensitive, like
     * oxphp_apm_lookup(): hooks are registered by name in any case (Redis::rpush),
     * while fname/cname are the declared spelling (rPush). ASCII-only, so a
     * userland setlocale() cannot change the result. The name is compared, not
     * the zend_function pointer: a closure over the method ($r->rPush(...))
     * calls this wrapper with a copy of the function. */
    size_t fname_len = strlen(fname);
    size_t cname_len = strlen(cname);
    zif_handler orig = NULL;
    for (int i = 0; i < apm_hook_count; i++) {
        if (zend_binary_strcasecmp(apm_hooks[i].func_name, strlen(apm_hooks[i].func_name),
                                   fname, fname_len) == 0 &&
            zend_binary_strcasecmp(apm_hooks[i].class_name, strlen(apm_hooks[i].class_name),
                                   cname, cname_len) == 0) {
            orig = apm_hooks[i].original_handler;
            break;
        }
    }

    if (__builtin_expect(orig == NULL, 0)) {
        /* No entry for a function carrying this wrapper. Fail the call loudly
         * rather than return NULL without running it. */
        zend_throw_error(NULL, "OxPHP APM: no original handler for %s%s%s",
                         cname, cname[0] ? "::" : "", fname);
        return;
    }

    uint32_t argc = ZEND_CALL_NUM_ARGS(execute_data);
    zval *args = ZEND_CALL_ARG(execute_data, 1);

    /* Object receiver ($this) for method calls — handle 0 / NULL for global
     * functions. The handle keys connection metadata per PDO/mysqli instance;
     * the zval pointer lets the before-callback read a plain property such as
     * PDOStatement::queryString. `&execute_data->This` is stable for the call. */
    int has_this = (Z_TYPE(execute_data->This) == IS_OBJECT);
    uint32_t this_handle = has_this ? Z_OBJ_HANDLE(execute_data->This) : 0;
    void *this_zv = has_this ? (void *)&execute_data->This : NULL;

    if (apm_before_fn && apm_before_fn(cname, fname, argc, (void *)args, this_handle, this_zv)) {
        oxphp_apm_conn_mark(this_zv);
    }

    /* Call original handler */
    orig(execute_data, return_value);

    if (apm_after_fn) {
        apm_after_fn(cname, fname, argc, (void *)args, (void *)return_value);
    }
}

/* ── Helper: look up a zend_function by class+func name ── */

static zend_function *oxphp_apm_lookup(const char *class_name, const char *func_name) {
    if (!func_name || func_name[0] == '\0') return NULL;

    zend_function *func = NULL;

    if (class_name && class_name[0] != '\0') {
        zend_string *cls_lower = zend_string_init(class_name, strlen(class_name), 0);
        zend_str_tolower(ZSTR_VAL(cls_lower), ZSTR_LEN(cls_lower));
        zend_class_entry *ce = zend_hash_find_ptr(CG(class_table), cls_lower);
        zend_string_release(cls_lower);
        if (!ce) return NULL;

        zend_string *fn_lower = zend_string_init(func_name, strlen(func_name), 0);
        zend_str_tolower(ZSTR_VAL(fn_lower), ZSTR_LEN(fn_lower));
        func = zend_hash_find_ptr(&ce->function_table, fn_lower);
        zend_string_release(fn_lower);
    } else {
        zend_string *fn_lower = zend_string_init(func_name, strlen(func_name), 0);
        zend_str_tolower(ZSTR_VAL(fn_lower), ZSTR_LEN(fn_lower));
        func = zend_hash_find_ptr(CG(function_table), fn_lower);
        zend_string_release(fn_lower);
    }

    return func;
}

/* ── Phase 1: Approve hooks (MINIT, global) ── */

int oxphp_apm_approve_registered_hooks(void) {
    approved_hook_count = 0;

    for (int i = 0; i < apm_pending_count; i++) {
        zend_function *func = oxphp_apm_lookup(
            apm_pending_hooks[i].class_name,
            apm_pending_hooks[i].func_name
        );

        if (!func || func->type != ZEND_INTERNAL_FUNCTION) continue;

        oxphp_apm_approved_hook_t *entry = &approved_hooks[approved_hook_count];
        memcpy(entry->class_name, apm_pending_hooks[i].class_name, sizeof(entry->class_name));
        memcpy(entry->func_name, apm_pending_hooks[i].func_name, sizeof(entry->func_name));
        entry->original_handler = func->internal_function.handler;
        approved_hook_count++;
    }

    return approved_hook_count;
}

int oxphp_apm_hook_count_approved(void) {
    return approved_hook_count;
}

/* ── Phase 2: Install hooks (first RINIT, per-thread) ── */

void oxphp_apm_install_on_thread(void) {
    if (apm_hooks_installed) return;
    apm_hooks_installed = 1;

    apm_hook_count = 0;

    for (int i = 0; i < approved_hook_count; i++) {
        if (apm_hook_count >= OXPHP_APM_MAX_HOOKS) break;

        zend_function *func = oxphp_apm_lookup(
            approved_hooks[i].class_name,
            approved_hooks[i].func_name
        );

        if (!func || func->type != ZEND_INTERNAL_FUNCTION) continue;

        oxphp_apm_hook_t *entry = &apm_hooks[apm_hook_count];
        /* snprintf truncates and NUL-terminates in one call; the strncpy +
         * explicit-NUL pair triggered -Wstringop-truncation when the source
         * could exceed the dest buffer (which the Rust-side approved_hooks
         * table can in theory do). */
        snprintf(entry->class_name, sizeof(entry->class_name), "%s",
                 approved_hooks[i].class_name);
        snprintf(entry->func_name, sizeof(entry->func_name), "%s",
                 approved_hooks[i].func_name);
        /* Use the handler captured during MINIT, not the current one, which may
           already be our wrapper from another thread. The captured handler is
           not necessarily the extension's own: approval runs after the SAPI's
           other handler swaps, so it can be one of those, which the wrapper
           then calls through. */
        entry->original_handler = approved_hooks[i].original_handler;

        func->internal_function.handler = oxphp_apm_hook_wrapper;
        apm_hook_count++;
    }
}

/* ── Unhook (per-thread) ── */

void oxphp_apm_unhook_all(void) {
    for (int i = 0; i < apm_hook_count; i++) {
        zend_function *func = oxphp_apm_lookup(
            apm_hooks[i].class_name,
            apm_hooks[i].func_name
        );

        if (func && func->type == ZEND_INTERNAL_FUNCTION) {
            func->internal_function.handler = apm_hooks[i].original_handler;
        }
    }
    apm_hook_count = 0;
    apm_hooks_installed = 0;
}

/* ── Diagnostics ── */

int oxphp_apm_hook_count_installed(void) {
    return apm_hook_count;
}

/* ── Connection objects (per-thread) ──
 *
 * The objects whose connection metadata the APM plugin has stored. Each is a
 * weak key: freeing the object deletes it, since zend_object_std_dtor() calls
 * zend_weakrefs_notify() for a weakly referenced object (Zend/zend_objects.c,
 * PHP 8.4-8.6), and the free handlers of PDO and mysqli call it. The plugin
 * keys its metadata by object handle, which the engine hands to the next
 * object once this one is freed, so it needs this to tell the object it
 * described from a later one at the same handle. */
static __thread HashTable *apm_conn_objects = NULL;

static void oxphp_apm_conn_mark(void *this_zv) {
    zval *zv = (zval *)this_zv;
    if (!zv || Z_TYPE_P(zv) != IS_OBJECT) return;
    if (!apm_conn_objects) {
        apm_conn_objects = pemalloc(sizeof(HashTable), 1);
        zend_hash_init(apm_conn_objects, 8, NULL, NULL, 1);
    }
    zend_object *obj = Z_OBJ_P(zv);
    zval present;
    ZVAL_TRUE(&present);
    zend_try {
        /* Adds nothing for an object already in the set, so it is registered once. */
        zend_weakrefs_hash_add(apm_conn_objects, obj, &present);
    } zend_catch {
        /* memory_limit as the engine grew EG(weakrefs): the object went into
         * the set, but its registration did not, so freeing the object would
         * leave it there for a later object at the same address. The flag
         * zend_weakref_register() set first goes too, unless the object has a
         * registration of someone else's. */
        zend_ulong key = zend_object_to_weakref_key(obj);
        zend_hash_index_del(apm_conn_objects, key);
        if (!zend_hash_index_exists(&EG(weakrefs), key)) {
            GC_DEL_FLAGS(obj, IS_OBJ_WEAKLY_REFERENCED);
        }
        zend_bailout();
    } zend_end_try();
}

int oxphp_apm_conn_is_marked(void *this_zv) {
    zval *zv = (zval *)this_zv;
    if (!zv || Z_TYPE_P(zv) != IS_OBJECT || !apm_conn_objects) return 0;
    return zend_hash_index_exists(apm_conn_objects,
                                  zend_object_to_weakref_key(Z_OBJ_P(zv)));
}

void oxphp_apm_conn_forget_all(void) {
    if (!apm_conn_objects) return;
    /* Without unregistering: the engine's registrations live in EG(weakrefs),
     * which shutdown_executor() destroys once the objects are freed and
     * init_executor() builds anew without reading the old one
     * (Zend/zend_execute_API.c). Outside an open request neither the old
     * registrations nor their objects are reached again. */
    zend_hash_destroy(apm_conn_objects);
    pefree(apm_conn_objects, 1);
    apm_conn_objects = NULL;
}

/* ============================================================ *
 * Profiler observer state                                      *
 * ============================================================ *
 *
 * Per-thread state for the ox_profiler plugin's observer hook.
 * Adds the TLS struct and entry points so Rust can read/write the
 * mode flag and drain the ring buffer; the Observer install +
 * begin/end callbacks are defined below.
 */

#define OXPHP_PROF_BUF_DEPTH        256
#define OXPHP_PROF_NAME_ARENA_BYTES 8192
#define OXPHP_PROF_NAME_MAX_BYTES     64

/* Forward declaration. The flush sink is implemented in Rust
 * (src/profiling/flush.rs) and exported as a #[no_mangle]
 * extern "C" symbol; the dynamic linker resolves it at load time
 * when the oxphp Rust binary is the process image.
 *
 * Weak linkage: under a bare `php` CLI invocation (no oxphp binary
 * in the process) musl's eager relocation would otherwise abort the
 * dlopen of liboxphp_bridge.so. See the matching comment near the
 * oxphp_shared_* declarations for the full rationale. Under that
 * configuration g_prof.mode stays at OXPHP_PROFILING_MODE_OFF, so
 * oxphp_prof_flush_buffer() never populates the ring buffer; the
 * NULL check below is belt-and-suspenders. */
extern void oxphp_profiler_flush_span_events(const ox_span_event_t *events,
                                              uint32_t count)
    __attribute__((weak));

static __thread struct {
    uint8_t  mode;
    uint8_t  paused;            /* set/cleared by oxphp_bridge_set_profiling_paused */
    uint8_t  open_depth;
    /* Set once a call under PROFILE_ALL went unrecorded for the span cap
     * or a full mirror; oxphp_bridge_snapshot_open_stack then reports no
     * path. */
    uint8_t  open_stack_overflow;
    /* Set once the per-request span cap is reached and no further
     * spans are recorded. Rust reports it as the run's `truncated` flag. */
    uint8_t  spans_truncated;
    uint16_t buf_len;
    uint16_t name_arena_used;

    uint64_t next_seq;          /* incremented on every BEGIN emitted */

    /* Calls not recorded because the mirror was full or they were made
     * inside such a call, so their spans are absent from the run rather
     * than open in it. Rust adds it to the run's dropped-depth count. */
    uint32_t depth_skipped;

    uint8_t  capture_mem;
    uint8_t  capture_cpu;

    ox_span_event_t buf[OXPHP_PROF_BUF_DEPTH];

    /* The recorded calls that have not returned, oldest first. Calls of
     * several fiber contexts interleave here: a fiber suspended inside a
     * call leaves its frames open while the context that resumed it goes
     * on calling and returning. */
    oxphp_prof_frame_t open[OXPHP_PROF_OPEN_STACK_MAX];

    /* Per-flush string arena. Reset whenever buf_len returns to 0. */
    char     name_arena[OXPHP_PROF_NAME_ARENA_BYTES];
} g_prof;

/* Process-wide cap on span count per request. Set once at plugin
 * init from ProfilerConfig.max_spans via oxphp_bridge_set_profiler_max_spans.
 * 0 means "no cap" (we map it to UINT32_MAX internally). */
static uint32_t g_prof_max_spans_cap = UINT32_MAX;

_Static_assert(sizeof(ox_span_event_t) == 64,
               "ox_span_event_t must be exactly 64 bytes (one cache line)");

/* Process-wide capture toggles, set once at plugin init by
 * oxphp_bridge_set_profiler_capture; each thread copies them into g_prof
 * on set_profiling_mode. */
static uint8_t oxphp_prof_capture_mem_default = 1;
static uint8_t oxphp_prof_capture_cpu_default = 1;

void oxphp_bridge_set_profiler_capture(uint8_t mem, uint8_t cpu) {
    oxphp_prof_capture_mem_default = mem ? 1 : 0;
    oxphp_prof_capture_cpu_default = cpu ? 1 : 0;
}

static bool oxphp_prof_enabled = false;

void oxphp_bridge_set_profiler_enabled(bool enabled) {
    oxphp_prof_enabled = enabled;
}

bool oxphp_bridge_profiler_enabled(void) {
    return oxphp_prof_enabled;
}

/* --- internal helpers ----------------------------------------- */

/* Drain the ring buffer into Rust, then reset buf_len + name_arena.
 * Called from the begin/end callbacks when the buffer fills, and
 * from the public RSHUTDOWN flush below. */
static void oxphp_prof_flush_buffer(void) {
    if (g_prof.buf_len == 0) return;
    /* Weak-linked — NULL when the bridge is loaded without the oxphp
     * Rust binary (e.g. a standalone `php` CLI session). */
    if (oxphp_profiler_flush_span_events != NULL) {
        oxphp_profiler_flush_span_events(g_prof.buf, g_prof.buf_len);
    }
    g_prof.buf_len = 0;
    g_prof.name_arena_used = 0;
}

/* --- public entry points -------------------------------------- */

void oxphp_bridge_set_profiling_mode(uint8_t mode) {
    g_prof.mode = mode;
    g_prof.capture_mem = oxphp_prof_capture_mem_default;
    g_prof.capture_cpu = oxphp_prof_capture_cpu_default;
    if (mode == OXPHP_PROFILING_MODE_OFF) {
        /* Clean reset between requests so the next worker run
         * starts with empty state. We do not flush here — anything
         * still in the buffer when mode flips to OFF is dropped on
         * purpose (the request that produced it is over). */
        g_prof.buf_len = 0;
        g_prof.name_arena_used = 0;
        g_prof.open_depth = 0;
        g_prof.open_stack_overflow = 0;
        g_prof.spans_truncated = 0;
        g_prof.next_seq = 0;
        g_prof.depth_skipped = 0;
        g_prof.paused = 0;          /* Fresh request starts unpaused */
    }
}

uint8_t oxphp_bridge_get_profiling_mode(void) {
    return g_prof.mode;
}

_Static_assert(OXPHP_PROF_OPEN_STACK_MAX <= UINT8_MAX,
               "open_depth counts mirror entries in a uint8_t");

void oxphp_bridge_profiler_park(oxphp_prof_parked_t *dst) {
    if (dst == NULL) return;

    /* Drain first. The events still in the ring buffer were recorded by the
     * request being parked, and the span stack they belong in is parked by
     * the caller right after this returns — so anything left here would be
     * applied to whichever request's stack is installed when the buffer next
     * flushes, arriving as that request's own calls and, because the parked
     * request's frames are still open on the stack this builds, as the
     * ancestors of everything it goes on to record. */
    oxphp_prof_flush_buffer();

    dst->mode                = g_prof.mode;
    dst->paused              = g_prof.paused;
    dst->open_depth          = g_prof.open_depth;
    dst->open_stack_overflow = g_prof.open_stack_overflow;
    dst->spans_truncated     = g_prof.spans_truncated;
    dst->next_seq            = g_prof.next_seq;
    dst->depth_skipped       = g_prof.depth_skipped;
    /* Only the occupied entries: a request parks at every await and
     * hooked read, and its mirror is rarely deep. */
    memcpy(dst->open, g_prof.open, (size_t)g_prof.open_depth * sizeof(g_prof.open[0]));

    /* What stays behind is what a thread serving nobody looks like — the same
     * fields the OFF branch of set_profiling_mode clears, for the same reason.
     * Mode included: a request admitted into this window that was never asked
     * for must not find the observer recording it on its behalf.
     *
     * capture_mem and capture_cpu are deliberately not touched: they are copies
     * of process-wide defaults and do not describe a request. */
    g_prof.mode                = OXPHP_PROFILING_MODE_OFF;
    g_prof.paused              = 0;
    g_prof.open_depth          = 0;
    g_prof.open_stack_overflow = 0;
    g_prof.spans_truncated     = 0;
    g_prof.next_seq            = 0;
    g_prof.depth_skipped       = 0;
    g_prof.buf_len             = 0;
    g_prof.name_arena_used     = 0;
}

void oxphp_bridge_profiler_unpark(const oxphp_prof_parked_t *src) {
    if (src == NULL) return;

    /* The ring buffer is not restored, because park did not take it — it
     * drained it. What it is instead is emptied: nothing standing here can
     * belong to the request being resumed (its own events left at park), and
     * the next flush runs with that request's span stack installed, so a
     * leftover would arrive there as one of its calls. */
    g_prof.buf_len             = 0;
    g_prof.name_arena_used     = 0;

    g_prof.mode                = src->mode;
    g_prof.paused              = src->paused;
    g_prof.open_depth          = src->open_depth;
    g_prof.open_stack_overflow = src->open_stack_overflow;
    g_prof.spans_truncated     = src->spans_truncated;
    g_prof.next_seq            = src->next_seq;
    g_prof.depth_skipped       = src->depth_skipped;
    memcpy(g_prof.open, src->open, (size_t)src->open_depth * sizeof(g_prof.open[0]));
}

uint8_t oxphp_bridge_snapshot_open_stack(uint32_t *dst, uint8_t max_depth) {
    if (g_prof.open_stack_overflow) return 255;
    uintptr_t ctx = (uintptr_t)EG(current_fiber_context);
    uint8_t n = 0;
    for (uint8_t i = 0; i < g_prof.open_depth && n < max_depth; i++) {
        if (g_prof.open[i].ctx != ctx) continue;
        if (dst != NULL) dst[n] = g_prof.open[i].seq;
        n++;
    }
    return n;
}

void oxphp_bridge_profiler_rshutdown_flush(void) {
    oxphp_prof_flush_buffer();
}

uint8_t oxphp_bridge_profiler_was_truncated(void) {
    return g_prof.spans_truncated;
}

uint32_t oxphp_bridge_profiler_depth_skipped(void) {
    return g_prof.depth_skipped;
}

/* ── Profiler paused flag ───────────────────────────── */

void oxphp_bridge_set_profiling_paused(uint8_t paused) {
    g_prof.paused = paused ? 1 : 0;
}

uint8_t oxphp_bridge_is_profiling_paused(void) {
    return g_prof.paused;
}

int64_t oxphp_bridge_get_memory_usage_bytes(void) {
    /* Bytes currently allocated on this thread's Zend heap; per-thread
     * under ZTS. Used by MemoryThresholdDecorator for delta-based
     * threshold detection, and by the per-worker memory gauge at the end
     * of each worker-mode request. Not request-scoped: the engine returns
     * AG(mm_heap)->size with no check for an in-flight request. */
    return (int64_t)zend_memory_usage(0);
}

/* `ox_attr_resolver_ctx_t` is declared in oxphp_bridge.h so the SAPI
 * translation unit can build it for the decorator resolve path. */

zend_attribute *
oxphp_bridge_lookup_nth_attribute(HashTable *attrs, const char *attr_name, uint32_t idx) {
    if (!attrs) return NULL;
    uint32_t seen = 0;
    zend_attribute *a;
    ZEND_HASH_FOREACH_PTR(attrs, a) {
        if (a && a->name && strcmp(ZSTR_VAL(a->name), attr_name) == 0) {
            if (seen == idx) return a;
            seen++;
        }
    } ZEND_HASH_FOREACH_END();
    return NULL;
}

size_t oxphp_bridge_read_attr_arg_name(
    void *attr_resolver_ctx,
    int is_class_scope,
    const char *attr_name,
    uint32_t attr_idx,
    uint32_t arg_idx,
    char *out, size_t out_cap)
{
    ox_attr_resolver_ctx_t *ctx = (ox_attr_resolver_ctx_t *)attr_resolver_ctx;
    HashTable *attrs = is_class_scope ? ctx->class_attrs : ctx->fn_attrs;
    zend_attribute *attr = oxphp_bridge_lookup_nth_attribute(attrs, attr_name, attr_idx);
    if (!attr || arg_idx >= attr->argc || out_cap == 0) return 0;

    /* Positional arguments carry a NULL name; only `name:`-style
     * arguments record one. Zend stores args in source-call order, so
     * the name is the only way to map them back to constructor params. */
    zend_string *name = attr->args[arg_idx].name;
    if (!name) return 0;
    size_t src_len = ZSTR_LEN(name);
    size_t copy = src_len < out_cap - 1 ? src_len : out_cap - 1;
    memcpy(out, ZSTR_VAL(name), copy);
    out[copy] = '\0';
    return copy;
}

int oxphp_bridge_attr_arg_count(
    void *attr_resolver_ctx,
    int is_class_scope,
    const char *attr_name,
    uint32_t attr_idx)
{
    ox_attr_resolver_ctx_t *ctx = (ox_attr_resolver_ctx_t *)attr_resolver_ctx;
    HashTable *attrs = is_class_scope ? ctx->class_attrs : ctx->fn_attrs;
    zend_attribute *attr = oxphp_bridge_lookup_nth_attribute(attrs, attr_name, attr_idx);
    if (!attr) return -1;
    return (int)attr->argc;
}

int oxphp_bridge_read_attr_arg_variant(
    void *attr_resolver_ctx,
    int is_class_scope,
    const char *attr_name,
    uint32_t attr_idx,
    uint32_t arg_idx,
    int64_t *out_long,
    double *out_double,
    int *out_bool,
    char *out, size_t out_cap)
{
    ox_attr_resolver_ctx_t *ctx = (ox_attr_resolver_ctx_t *)attr_resolver_ctx;
    HashTable *attrs = is_class_scope ? ctx->class_attrs : ctx->fn_attrs;
    zend_attribute *attr = oxphp_bridge_lookup_nth_attribute(attrs, attr_name, attr_idx);
    if (!attr || arg_idx >= attr->argc) return 0;

    zval val;
    if (zend_get_attribute_value(&val, attr, arg_idx, ctx->scope) != SUCCESS) {
        return 0;
    }
    int tag = 0;
    switch (Z_TYPE(val)) {
        case IS_LONG:
            *out_long = (int64_t)Z_LVAL(val);
            tag = 1;
            break;
        case IS_DOUBLE:
            *out_double = Z_DVAL(val);
            tag = 2;
            break;
        case IS_STRING:
            if (out_cap > 0) {
                size_t src_len = Z_STRLEN(val);
                size_t copy = src_len < out_cap - 1 ? src_len : out_cap - 1;
                memcpy(out, Z_STRVAL(val), copy);
                out[copy] = '\0';
            }
            tag = 3;
            break;
        case IS_TRUE:
            *out_bool = 1;
            tag = 4;
            break;
        case IS_FALSE:
            *out_bool = 0;
            tag = 4;
            break;
        case IS_NULL:
            tag = 5;
            break;
        default:
            tag = 0;
            break;
    }
    zval_ptr_dtor(&val);
    return tag;
}

/* ============================================================ *
 * Profiler observer init + begin/end callbacks                 *
 * ============================================================ */

#include "Zend/zend_observer.h"
#include "Zend/zend_compile.h"
#include "Zend/zend_fibers.h"
/* zend_attributes.h is included higher up alongside the other PHP
 * headers. */

/* Synthesise a span name for a zend_function. Returns a pointer into
 * a per-thread static buffer (overwritten on next call). May return
 * NULL when the function has no name and no scope. Caller copies into
 * the per-flush arena via oxphp_prof_arena_copy(). */
static const char *oxphp_prof_synthesise_name(zend_function *func, size_t *out_len) {
    static __thread char tmp[OXPHP_PROF_NAME_MAX_BYTES + 1];

    if (func == NULL) { *out_len = 0; return NULL; }

    const char *fn  = func->common.function_name
                       ? ZSTR_VAL(func->common.function_name)
                       : "{closure}";
    size_t       fnl = func->common.function_name
                       ? ZSTR_LEN(func->common.function_name)
                       : 9;

    if (func->common.scope) {
        const char *cn  = ZSTR_VAL(func->common.scope->name);
        size_t       cnl = ZSTR_LEN(func->common.scope->name);
        size_t       total = cnl + 2 + fnl;
        if (total > OXPHP_PROF_NAME_MAX_BYTES) total = OXPHP_PROF_NAME_MAX_BYTES;
        size_t cn_take = (cnl < total - 2) ? cnl : (total - 2);
        size_t fn_take = total - 2 - cn_take;
        memcpy(tmp, cn, cn_take);
        tmp[cn_take]     = ':';
        tmp[cn_take + 1] = ':';
        memcpy(tmp + cn_take + 2, fn, fn_take);
        *out_len = total;
        tmp[total] = '\0';
        return tmp;
    }

    if (fnl > OXPHP_PROF_NAME_MAX_BYTES) fnl = OXPHP_PROF_NAME_MAX_BYTES;
    memcpy(tmp, fn, fnl);
    tmp[fnl] = '\0';
    *out_len = fnl;
    return tmp;
}

/* Copy `name` of `name_len` bytes into the per-thread arena. Returns a
 * pointer into the arena, or NULL when the arena is full. Pointer is
 * valid only until the next flush (which resets the arena). */
static const char *oxphp_prof_arena_copy(const char *name, size_t name_len) {
    if (name == NULL || name_len == 0) return NULL;
    if (name_len > OXPHP_PROF_NAME_MAX_BYTES) name_len = OXPHP_PROF_NAME_MAX_BYTES;
    if ((size_t)g_prof.name_arena_used + name_len > OXPHP_PROF_NAME_ARENA_BYTES) {
        return NULL;
    }
    char *dst = &g_prof.name_arena[g_prof.name_arena_used];
    memcpy(dst, name, name_len);
    g_prof.name_arena_used += (uint16_t)name_len;
    return dst;
}

static inline uint64_t oxphp_prof_clock_mono_ns(void) {
    struct timespec ts;
    /* CLOCK_MONOTONIC (not _RAW) goes through the vDSO on Linux, so
     * it's ~10-20 ns instead of ~300 ns for a full syscall. The NTP
     * slew that _RAW avoids is irrelevant for intra-request span
     * durations, and the observer reads the same clock on BEGIN and
     * END so any slew applies equally to both. */
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline uint64_t oxphp_prof_clock_cpu_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* Index of the innermost recorded call of fiber context `ctx`, or -1. Without
 * userland fibers that is the last entry, so the scan stops at once. */
static inline int oxphp_prof_innermost_of(uintptr_t ctx) {
    for (int i = (int)g_prof.open_depth - 1; i >= 0; i--) {
        if (g_prof.open[i].ctx == ctx) return i;
    }
    return -1;
}

/* Index of the call a fiber's first frame hangs under: the innermost recorded
 * call of the context that resumed the fiber, or of the one that resumed that,
 * and so on out to the main context. -1 when none of them has one.
 *
 * zend_fiber_resume_internal sets fiber->caller before it switches in and a
 * running fiber's caller stays set until it suspends; the main context is the
 * only one whose kind is not zend_ce_fiber (php-src 8.4.27, 8.5.12, 8.6.0,
 * Zend/zend_fibers.c). */
static int oxphp_prof_innermost_of_callers(uintptr_t ctx) {
    zend_fiber *fiber = EG(active_fiber);
    while (fiber != NULL && (uintptr_t)&fiber->context == ctx && fiber->caller != NULL) {
        zend_fiber_context *caller = fiber->caller;
        int i = oxphp_prof_innermost_of((uintptr_t)caller);
        if (i >= 0) return i;
        if (caller->kind != zend_ce_fiber) return -1;
        ctx = (uintptr_t)caller;
        fiber = zend_fiber_from_context(caller);
    }
    return -1;
}

/* A call that begins and is not recorded. Counted on the innermost recorded
 * call of its own context, so that its return is told apart from that call's;
 * with none, nothing of its context is open for its return to be taken for. */
static inline void oxphp_prof_skip(int innermost) {
    if (innermost >= 0) g_prof.open[innermost].unrecorded++;
}

static void oxphp_profiler_begin(zend_execute_data *execute_data) {
    if (g_prof.mode != OXPHP_PROFILING_MODE_PROFILE_ALL) return;

    uintptr_t ctx = (uintptr_t)EG(current_fiber_context);
    int innermost = oxphp_prof_innermost_of(ctx);

    if (UNEXPECTED(g_prof.paused)) {
        oxphp_prof_skip(innermost);
        return;
    }
    /* The per-request span cap. A skipped call takes no seq, so next_seq
     * counts the BEGINs emitted. */
    if (UNEXPECTED(g_prof.next_seq >= g_prof_max_spans_cap)) {
        g_prof.spans_truncated = 1;
        g_prof.open_stack_overflow = 1;
        oxphp_prof_skip(innermost);
        return;
    }
    int parent = innermost >= 0 ? innermost : oxphp_prof_innermost_of_callers(ctx);
    /* A call the full mirror kept out is cut with everything it calls, as
     * Rust cuts a call past PROFILER_MAX_DEPTH: once a suspended fiber's
     * calls return and free entries, a call made in it would otherwise be
     * recorded under the cut call's caller. The cut is carried by the
     * innermost recorded call of the cut call's own context; with none open
     * (a fiber's first call, code that began before profiling did) nothing
     * carries it, and what the call makes once entries are free is recorded
     * under whoever resumed the fiber, or at the top. */
    if (UNEXPECTED(g_prof.open_depth == OXPHP_PROF_OPEN_STACK_MAX
                   || (parent >= 0 && g_prof.open[parent].cut_at != 0))) {
        if (g_prof.depth_skipped < UINT32_MAX) g_prof.depth_skipped++;
        g_prof.open_stack_overflow = 1;
        oxphp_prof_skip(innermost);
        if (innermost >= 0 && g_prof.open[innermost].cut_at == 0) {
            g_prof.open[innermost].cut_at = g_prof.open[innermost].unrecorded;
        }
        return;
    }

    /* The parent's seq goes with every kind that has one, so Rust can tell a
     * parent it kept out by depth from one it holds. */
    uint8_t  parent_kind = OXPHP_SPAN_PARENT_LAST;
    uint64_t parent_seq  = 0;
    if (parent >= 0) {
        parent_seq = g_prof.open[parent].seq;
        if (parent != (int)g_prof.open_depth - 1) parent_kind = OXPHP_SPAN_PARENT_SEQ;
    } else if (g_prof.open_depth > 0) {
        parent_kind = OXPHP_SPAN_PARENT_NONE;
    }

    if (UNEXPECTED(g_prof.buf_len == OXPHP_PROF_BUF_DEPTH)) {
        oxphp_prof_flush_buffer();
    }

    size_t name_len = 0;
    const char *raw = oxphp_prof_synthesise_name(execute_data->func, &name_len);
    const char *arena_name = oxphp_prof_arena_copy(raw, name_len);

    uint64_t seq = ++g_prof.next_seq;
    ox_span_event_t *ev = &g_prof.buf[g_prof.buf_len++];
    ev->kind        = OXPHP_SPAN_EVENT_KIND_BEGIN;
    ev->parent_kind = parent_kind;
    ev->name_len    = arena_name ? (uint16_t)name_len : 0;
    ev->reserved1   = 0;
    ev->seq         = seq;
    ev->ts_ns       = oxphp_prof_clock_mono_ns();
    ev->cpu_ns      = g_prof.capture_cpu ? oxphp_prof_clock_cpu_ns() : 0;
    ev->mem         = g_prof.capture_mem ? (int64_t)zend_memory_usage(0) : 0;
    ev->mem_peak    = g_prof.capture_mem ? (int64_t)zend_memory_peak_usage(0) : 0;
    ev->name_ptr    = arena_name;
    ev->parent_seq  = parent_seq;

    oxphp_prof_frame_t *frame = &g_prof.open[g_prof.open_depth++];
    frame->seq        = (uint32_t)seq;
    frame->unrecorded = 0;
    frame->cut_at     = 0;
    frame->fn         = (uintptr_t)execute_data->func;
    frame->ctx        = ctx;
}

static void oxphp_profiler_end(zend_execute_data *execute_data, zval *retval) {
    (void)retval;
    if (EXPECTED(g_prof.mode != OXPHP_PROFILING_MODE_PROFILE_ALL)) {
        return;
    }

    /* Within one fiber context calls return in the reverse order they began,
     * so a return belongs to the innermost recorded call of its context, to a
     * call begun inside it that was not recorded, or to a call begun before
     * recording did. Another context's calls are not looked at: a fiber
     * suspended inside a call leaves it open while its resumer goes on. */
    int i = oxphp_prof_innermost_of((uintptr_t)EG(current_fiber_context));
    if (i < 0) return;
    oxphp_prof_frame_t *frame = &g_prof.open[i];
    if (frame->unrecorded > 0) {
        if (frame->unrecorded == frame->cut_at) frame->cut_at = 0;
        frame->unrecorded--;
        return;
    }
    if (frame->fn != (uintptr_t)execute_data->func) return;

    uint64_t seq = frame->seq;
    memmove(frame, frame + 1, (size_t)(g_prof.open_depth - 1 - i) * sizeof(*frame));
    g_prof.open_depth--;

    if (UNEXPECTED(g_prof.buf_len == OXPHP_PROF_BUF_DEPTH)) {
        oxphp_prof_flush_buffer();
    }

    ox_span_event_t *ev = &g_prof.buf[g_prof.buf_len++];
    ev->kind        = OXPHP_SPAN_EVENT_KIND_END;
    ev->parent_kind = OXPHP_SPAN_PARENT_LAST;
    ev->name_len    = 0;
    ev->reserved1   = 0;
    ev->seq         = seq;
    ev->ts_ns       = oxphp_prof_clock_mono_ns();
    ev->cpu_ns      = g_prof.capture_cpu ? oxphp_prof_clock_cpu_ns() : 0;
    ev->mem         = g_prof.capture_mem ? (int64_t)zend_memory_usage(0) : 0;
    ev->mem_peak    = g_prof.capture_mem ? (int64_t)zend_memory_peak_usage(0) : 0;
    ev->name_ptr    = NULL;
    ev->parent_seq  = 0;
}

/* Set the per-request span cap. 0 is interpreted as "unlimited" and
 * stored as UINT32_MAX so the hot-path comparison stays a simple
 * unsigned less-than. Process-wide; intended to be called once from
 * Rust at plugin init (ProfilerPlugin::init). */
void oxphp_bridge_set_profiler_max_spans(uint32_t cap) {
    g_prof_max_spans_cap = cap ? cap : UINT32_MAX;
}

/* Per-fn-creation init. The Observer API caches the returned handler
 * pair for the lifetime of `execute_data->func`, so we MUST NOT make
 * the result depend on a runtime-mutable flag (the cached result
 * would freeze early-on-first-request decisions for the rest of the
 * process). Instead we always return our handler pair for user
 * functions; the begin/end callbacks themselves consult g_prof.mode. */
zend_observer_fcall_handlers
oxphp_profiler_observer_init(zend_execute_data *execute_data) {
    if (UNEXPECTED(execute_data == NULL || execute_data->func == NULL)) {
        return (zend_observer_fcall_handlers){NULL, NULL};
    }
    if (execute_data->func->common.type != ZEND_USER_FUNCTION) {
        /* The profiler records userland frames only. */
        return (zend_observer_fcall_handlers){NULL, NULL};
    }

    return (zend_observer_fcall_handlers){
        oxphp_profiler_begin,
        oxphp_profiler_end,
    };
}

/* ═══════════════════════════════════════════════════════════
 *  Shareable interface
 * ═══════════════════════════════════════════════════════════ */

zend_class_entry *oxphp_shareable_ce = NULL;

/* Only the plugin's own classes may implement the interface. A Shareable
 * object crosses threads through the handle oxphp_plugin_get_shared_handle
 * reads from the oxphp_custom_object prefix in front of it, and a class
 * declared in PHP has no such prefix. The engine calls this hook for
 * inherited interfaces as well as declared ones, so the declaration is
 * refused either way, as Throwable and UnitEnum refuse the classes they are
 * not meant for. A PHP subclass of a Shared type never gets this far: the
 * Shared types are final, and the engine refuses to extend a final class
 * before it looks at the interfaces. */
static int oxphp_shareable_implement(zend_class_entry *iface, zend_class_entry *class_type)
{
    if (class_type->type == ZEND_INTERNAL_CLASS) {
        return SUCCESS;
    }
    zend_error_noreturn(E_ERROR, "%s %s cannot implement interface %s, it is reserved for the OxPHP\\Shared types",
        zend_get_object_type_uc(class_type), ZSTR_VAL(class_type->name), ZSTR_VAL(iface->name));
    return FAILURE;
}

int oxphp_shareable_register_ce(void)
{
    zend_class_entry tmp_ce;
    INIT_NS_CLASS_ENTRY(tmp_ce, "OxPHP\\Shared", "Shareable", NULL);
    oxphp_shareable_ce = zend_register_internal_interface(&tmp_ce);
    if (!oxphp_shareable_ce) {
        return FAILURE;
    }
    oxphp_shareable_ce->interface_gets_implemented = oxphp_shareable_implement;
    return SUCCESS;
}

int oxphp_shareable_unregister_ce(void)
{
    /* The engine frees the class_entry at module shutdown; just clear
     * our cached pointer so a later re-init of the module starts fresh. */
    oxphp_shareable_ce = NULL;
    return SUCCESS;
}

int oxphp_is_shareable(void *z)
{
    zval *zv = (zval *)z;
    if (zv == NULL) return 0;
    if (Z_TYPE_P(zv) != IS_OBJECT) return 0;
    if (oxphp_shareable_ce == NULL) return 0;
    return instanceof_function(Z_OBJCE_P(zv), oxphp_shareable_ce) ? 1 : 0;
}

/* ─── Synthetic promise callbacks ─────── */

static oxphp_async_synth_alloc_fn_t   g_synth_alloc   = NULL;
static oxphp_async_synth_resolve_fn_t g_synth_resolve = NULL;
static oxphp_async_synth_reject_fn_t  g_synth_reject  = NULL;
static oxphp_async_synth_cancel_fn_t  g_synth_cancel  = NULL;

void oxphp_bridge_set_async_synth_alloc(oxphp_async_synth_alloc_fn_t fn) {
    g_synth_alloc = fn;
}
void oxphp_bridge_set_async_synth_resolve(oxphp_async_synth_resolve_fn_t fn) {
    g_synth_resolve = fn;
}
void oxphp_bridge_set_async_synth_reject(oxphp_async_synth_reject_fn_t fn) {
    g_synth_reject = fn;
}
void oxphp_bridge_set_async_synth_cancel(oxphp_async_synth_cancel_fn_t fn) {
    g_synth_cancel = fn;
}

int64_t oxphp_async_synthetic_promise_alloc(void)
{
    return g_synth_alloc ? g_synth_alloc() : 0;
}

int oxphp_async_synthetic_promise_resolve(int64_t id,
                                           const uint8_t *payload_bytes,
                                           size_t payload_len)
{
    return g_synth_resolve ? g_synth_resolve(id, payload_bytes, payload_len) : 0;
}

int oxphp_async_synthetic_promise_reject(int64_t id,
                                          const char *cls_fqn,
                                          const char *message)
{
    return g_synth_reject ? g_synth_reject(id, cls_fqn, message) : 0;
}

int oxphp_async_synthetic_promise_cancel(int64_t id)
{
    return g_synth_cancel ? g_synth_cancel(id) : 0;
}

/* ═══════════════════════════════════════════════════════════
 *  Shared wrapper cross-thread helpers
 *  Used by portbuf_ser_zval (tag 7) and portrd_deser_zval (tag 7)
 *  to cross a Shared\* object between threads. SharedHandle is
 *  #[repr(C)] in Rust so reading offsets 0 (*const Entry) and 8
 *  (u8 type_tag) is well-defined.
 * ═══════════════════════════════════════════════════════════ */

/* See the forward-declared externs near the serializer. Only the
 * tag→FQN mapping needs re-declaring at this site. */
extern const char *oxphp_shared_class_name(uint8_t type_tag) __attribute__((weak));

int oxphp_plugin_get_shared_handle(zval *obj,
                                   uint8_t *out_type_tag,
                                   const void **out_entry_ptr) {
    if (!obj || Z_TYPE_P(obj) != IS_OBJECT) return -1;
    if (!oxphp_is_shareable((void *)obj)) return -1;
    /* OXPHP_OBJ steps back over the prefix only oxphp_plugin_create_object
     * allocates; in front of any other object that memory is not ours.
     * oxphp_shareable_implement keeps every such class away from the
     * interface, and this keeps the arithmetic from resting on that alone. */
    if (Z_OBJCE_P(obj)->create_object != oxphp_plugin_create_object) return -1;
    oxphp_custom_object *intern = OXPHP_OBJ(Z_OBJ_P(obj));
    if (intern == NULL || intern->rust_data == NULL) return -1;
    /* SharedHandle layout: *const Entry at offset 0, u8 type_tag at 8 */
    unsigned char *storage = (unsigned char *)intern->rust_data;
    const void *eptr;
    memcpy(&eptr, storage, sizeof(const void *));
    uint8_t tt = storage[8];
    if (eptr == NULL) return -1; /* uninitialised wrapper */
    *out_entry_ptr = eptr;
    *out_type_tag  = tt;
    return 0;
}

int oxphp_shared_wrapper_new(zval *out, uint8_t type_tag, const void *entry_ptr) {
    if (!out || entry_ptr == NULL) return -1;

    /* Look up the PHP class_entry by type_tag. Weak-linked: in a bare
     * PHP CLI dlopen() the Rust binary is absent and the symbol is
     * NULL — fail closed. Cross-thread tag-7 deserialization only runs
     * from oxphp's Rust workers, where the symbol is always present. */
    if (oxphp_shared_class_name == NULL) return -1;
    const char *fqn = oxphp_shared_class_name(type_tag);
    if (fqn == NULL) return -1; /* unknown type tag */
    zend_string *cname = zend_string_init(fqn, strlen(fqn), 0);
    zend_class_entry *ce = zend_lookup_class_ex(cname, NULL, 0);
    zend_string_release(cname);
    if (ce == NULL) return -1;

    /* object_init_ex runs the create_object handler (→ storage_factory)
     * but NOT __construct. The factory populates a fresh SharedHandle
     * { entry_ptr: NULL, type_tag: ... }; we overwrite entry_ptr with
     * the transferred strong-ref pointer below. */
    if (object_init_ex(out, ce) != SUCCESS) return -1;

    oxphp_custom_object *intern = OXPHP_OBJ(Z_OBJ_P(out));
    if (intern == NULL || intern->rust_data == NULL) {
        zval_ptr_dtor(out);
        return -1;
    }
    unsigned char *storage = (unsigned char *)intern->rust_data;
    /* The caller (tag-7 deserializer) obtained `entry_ptr` from
     * oxphp_shared_handle_from_id, which already incremented the strong
     * count. Move it into the wrapper's handle — the wrapper's
     * SharedHandle::drop will balance it. */
    memcpy(storage, &entry_ptr, sizeof(const void *));
    storage[8] = type_tag;
    return 0;
}

/* ─── Shared\* synchronous closure-invoke shims ─────────
 *
 * Same-thread synchronous invocation of a PHP callable, with state
 * crossing the Rust↔C boundary as portbuf bytes (same wire format
 * as oxphp_portable_serialize / oxphp_portable_deserialize).
 *
 * Rust never touches emalloc — all zvals allocated and freed here.
 * On closure throw, EG(exception) stays set; caller returns
 * RETURN_THROWS-style from its plugin method handler.
 */

#define OXPHP_SHARED_INVOKE_OK          0
#define OXPHP_SHARED_INVOKE_PHP_THREW   1
#define OXPHP_SHARED_INVOKE_BAD_CALLABLE -1
#define OXPHP_SHARED_INVOKE_BAD_RETURN  -2
/* The pool destroy helpers below freed the slot without calling the
 * $destroy they were given: no PHP code is executing on the thread, or it has
 * run out of memory. */
#define OXPHP_SHARED_INVOKE_SKIPPED     2
/* A bailout ended the helper, which is being held back — see
 * OXPHP_SHARED_RUN_GUARDED. Returned by every helper below that runs under
 * it, the Pool helpers included, so it sits outside the codes any of them
 * uses otherwise. The pool destroy helper also returns it, with nothing held
 * back and the slot freed, when the thread ran out of memory there: the
 * engine calls no further $destroy, so its caller stops all the same. */
#define OXPHP_SHARED_INVOKE_BAILOUT     -4

/* A bailout OXPHP_SHARED_RUN_GUARDED caught and is holding back. Set in its
 * zend_catch; taken — read and cleared — once the Rust code between the
 * guarded helper and the C that called into it has returned: by the plugin
 * dispatch stubs (oxphp_method_dispatch, oxphp_native_dispatch), which
 * re-raise it, by the serve loop's window around the plugins' thread_idle
 * event (oxphp_serve_loop_window), which re-raises it into its own zend_try
 * and recovers, and by the C that
 * the Rust code letting go of a Shared\Pool or of a promise returns to,
 * which re-raises it: the plugin objects' free_obj handler
 * (oxphp_plugin_free_object), the worker scheduler's promise cleanup and
 * deferred drain (oxphp_bridge_cleanup_promises_for_fiber,
 * oxphp_bridge_poll_deferred_drains) and the thread-wide promise cleanup in
 * RSHUTDOWN (oxphp_bridge_cleanup_outstanding_promises).
 *
 * Every guarded helper is called either from inside a plugin method or
 * function handler, from the plugins' thread_idle event, from the teardown
 * of a pool whose last reference one of those, a free_obj handler or a
 * promise cleanup let go of, or from a promise cleanup releasing the
 * promise's closure, so a flag that is set has one of those below it to take
 * it. Nothing between the two parks the fiber that set it: a park whose resume
 * bailed out goes back to its handler, an await returns from the promise
 * cleanup that set it without waiting on anything more, and a park reached
 * after any other release is refused while the flag is up. A
 * guarded helper called from anywhere else would leave the flag for the next
 * stub on the thread to raise in a request that never failed. One teardown is
 * called from elsewhere and does just that: the loop of an oxphp_async()
 * worker thread, between tasks, drops a task result nobody receives any more,
 * which can hold the last reference to a pool. $destroy is skipped there,
 * with no frame, but freeing a slot the thread parked runs its object's
 * destructor under the guard, and so does freeing the callables of a pool a
 * task made there; a bailout in either is raised by the next stub on that
 * thread, in another task. */
static __thread int oxphp_shared_deferred_bailout = 0;

int oxphp_bridge_deferred_bailout_pending(void) {
    return oxphp_shared_deferred_bailout;
}

int oxphp_bridge_out_of_memory(void) {
    /* A thread PHP never started on has no engine state to ask: the Rust tests
     * that build with PHP evict on such threads. */
    return TSRMLS_CACHE != NULL && ZEND_HAS_OOM();
}

int oxphp_bridge_take_deferred_bailout(void) {
    int pending = oxphp_shared_deferred_bailout;
    oxphp_shared_deferred_bailout = 0;
    return pending;
}

/* Runs `call` — one of the helpers below, start to finish: resolving its
 * callable (which can autoload), the call, and the destructors that freeing
 * what it got back can run — under zend_try, with a bailout kept on this
 * side of the Rust frames that called the helper.
 *
 * Most helpers are called from a Rust handler that holds something across
 * the call and gives it back once the call is over: a Mutex's lock, a Once's
 * init lock and a Registry key's creation slot in a Drop, a Pool slot and the
 * budget for one in a call the handler makes after the helper returns. A
 * fatal error, max_execution_time or a hard drain in any of that ends in
 * zend_bailout(), whose longjmp lands in the request's zend_try past those
 * frames, and on a frame a longjmp crosses neither a Drop nor the code after
 * the call runs: what the handler held would stay held for the life of the
 * process. So the bailout is caught here, `rc` is set to
 * OXPHP_SHARED_INVOKE_BAILOUT so the handler returns normally, and the
 * dispatch stub raises it again once it is back in C. The engine does the
 * same on one stack in zend_mm_safe_error() — catch its own fatal's bailout,
 * put the heap right, bail out again — and across two in a Fiber:
 * zend_fiber_execute catches it, and zend_fiber_switch_to raises it again on
 * the other side of the switch. Map::forEach holds nothing across the call
 * and goes through here all the same, so that no bailout out of it jumps
 * across the Rust frames that called it.
 *
 * Nothing is freed or called here. The frames the bailout abandoned stay
 * where they are for whoever recovers from the raised-again one, as the
 * direct longjmp would have left them, and so do the helper's own locals:
 * they can hold user objects that a bailout with no fatal error behind it
 * has not flagged as destructed, and releasing one could run a destructor
 * in a request that is already over. The one thing put back is
 * EG(current_execute_data), which _zend_bailout() clears before it jumps:
 * the handler's own frame is still live, and the engine treats an exception
 * thrown with no frame as uncaught on the spot — it runs the user exception
 * handler, or reports a fatal of its own.
 *
 * A helper called while a caught bailout is still waiting to be raised again
 * is refused rather than run: no userland runs between a caught bailout and
 * its re-raise. */
#define OXPHP_SHARED_RUN_GUARDED(rc, call)                                  \
    do {                                                                    \
        if (oxphp_shared_deferred_bailout) {                                \
            (rc) = OXPHP_SHARED_INVOKE_BAILOUT;                             \
            break;                                                          \
        }                                                                   \
        zend_execute_data *oxphp_execute_data_on_entry =                    \
            EG(current_execute_data);                                       \
        zend_try {                                                          \
            (rc) = (call);                                                  \
        } zend_catch {                                                      \
            EG(current_execute_data) = oxphp_execute_data_on_entry;         \
            oxphp_shared_deferred_bailout = 1;                              \
            (rc) = OXPHP_SHARED_INVOKE_BAILOUT;                             \
        } zend_end_try();                                                   \
    } while (0)

static int oxphp_closure_release_unguarded(void *obj_ptr) {
    if (obj_ptr) {
        OBJ_RELEASE((zend_object *)obj_ptr);
    }
    return 0;
}

/* Releases a reference taken with oxphp_closure_addref(), which the promise
 * code holds for each promise until it cleans the promise up. The last one
 * releases what the closure captured, and a destructor that runs then can bail
 * out. Returns OXPHP_SHARED_INVOKE_BAILOUT when one did, or one was already
 * waiting to be raised again and the reference was left alone, to go with the
 * request's heap. */
int oxphp_closure_release_guarded(void *obj_ptr) {
    int rc;
    OXPHP_SHARED_RUN_GUARDED(rc, oxphp_closure_release_unguarded(obj_ptr));
    return rc;
}

/* Invoke a zero-argument closure/callable. Returns its portbuf-encoded
 * return value in *out_ret_buf (emalloc'd via the same free path as
 * oxphp_portable_serialize — caller calls oxphp_portable_free).
 *
 * On closure throw: returns OXPHP_SHARED_INVOKE_PHP_THREW. EG(exception)
 * stays set for the caller's plugin-method wrapper to surface.
 *
 * On a bailout anywhere in it: returns OXPHP_SHARED_INVOKE_BAILOUT with
 * every out-param NULL.
 */
static int oxphp_shared_invoke_0_portbuf_unguarded(zval *callable,
                                                   uint8_t **out_ret_buf,
                                                   size_t *out_ret_len,
                                                   const void **out_retained_entry)
{
    if (!callable || !out_ret_buf || !out_ret_len || !out_retained_entry)
        return OXPHP_SHARED_INVOKE_BAD_CALLABLE;
    *out_ret_buf = NULL;
    *out_ret_len = 0;
    *out_retained_entry = NULL;

    zend_fcall_info fci;
    zend_fcall_info_cache fcc;
    char *err = NULL;
    if (zend_fcall_info_init(callable, 0, &fci, &fcc, NULL, &err) != SUCCESS) {
        if (err) efree(err);
        return OXPHP_SHARED_INVOKE_BAD_CALLABLE;
    }
    if (err) efree(err);

    zval ret_zv;
    ZVAL_UNDEF(&ret_zv);

    zend_call_known_function(fcc.function_handler,
                             fcc.object,
                             fcc.called_scope,
                             &ret_zv,
                             0, NULL, NULL);

    if (EG(exception)) {
        zval_ptr_dtor(&ret_zv);
        return OXPHP_SHARED_INVOKE_PHP_THREW;
    }

    /* Serialise ret_zv into portbuf bytes for Rust to decode. The
     * callable executed successfully — failure here means the *return
     * value* is not portbuf-serialisable (e.g. a closure, a resource,
     * or a non-Shareable PHP object). Surface as BAD_RETURN so the
     * caller can distinguish it from "could not invoke at all" and
     * raise a precise PHP exception. */
    if (oxphp_portable_serialize(&ret_zv, 1, out_ret_buf, out_ret_len) != 0) {
        zval_ptr_dtor(&ret_zv);
        return OXPHP_SHARED_INVOKE_BAD_RETURN;
    }

    /* Top-level Shared return: retain the entry across the wrapper
     * drop. The buffer only carries the id; if the wrapper was the
     * sole strong ref to the Entry, zval_ptr_dtor would fire
     * Entry::drop, the registry's Weak would die, and the Rust
     * receiver's lookup(id) would return StaleHandle — manifesting as
     * "factory must return a Shared\\* instance" even though it did.
     *
     * The +1 strong ref is conceptually owned by *out_ret_buf; the
     * Rust caller MUST drop it (Arc::from_raw + drop) after decoding,
     * symmetric to oxphp_portable_free for the byte buffer.
     *
     * Nested Shared\* (e.g., a Shared inside an array return) is NOT
     * retained here — those values land in the wildcard arm of the
     * Registry/Once factory match and surface a TypeException anyway,
     * so the early Entry::drop has no observable effect. */
    if (Z_TYPE(ret_zv) == IS_OBJECT && oxphp_is_shareable(&ret_zv)
        && oxphp_shared_handle_clone != NULL) {
        uint8_t type_tag;
        const void *entry_ptr;
        if (oxphp_plugin_get_shared_handle(&ret_zv, &type_tag, &entry_ptr) == 0) {
            oxphp_shared_handle_clone(entry_ptr);
            *out_retained_entry = entry_ptr;
        }
    }

    zval_ptr_dtor(&ret_zv);
    return OXPHP_SHARED_INVOKE_OK;
}

int oxphp_shared_invoke_0_portbuf(zval *callable,
                                  uint8_t **out_ret_buf,
                                  size_t *out_ret_len,
                                  const void **out_retained_entry)
{
    int rc;
    OXPHP_SHARED_RUN_GUARDED(rc, oxphp_shared_invoke_0_portbuf_unguarded(
        callable, out_ret_buf, out_ret_len, out_retained_entry));
    if (rc == OXPHP_SHARED_INVOKE_BAILOUT
        && out_ret_buf && out_ret_len && out_retained_entry) {
        /* What it filled in before the bailout is not handed back. */
        *out_ret_buf = NULL;
        *out_ret_len = 0;
        *out_retained_entry = NULL;
    }
    return rc;
}

/* Invoke a 1-argument closure where arg 0 is a by-reference zval
 * materialised from the caller's SharedValue (encoded in state_buf).
 * After the closure returns, re-serialise the (possibly mutated)
 * state zval into *new_state_buf for Rust to write back.
 *
 * Semantics:
 *   *did_mutate is always set to 1 by this shim — we cannot cheaply
 *   diff pre/post, so callers always write back on INVOKE_OK. Rust
 *   keeps the state lock held across this call.
 *
 * Return codes:
 *   INVOKE_OK            — closure ran, state and return value serialised.
 *   INVOKE_PHP_THREW     — closure threw; EG(exception) set. Partial
 *                          state (mutations before the throw) IS
 *                          serialised into *new_state_buf so callers
 *                          can honour a no-rollback policy.
 *   INVOKE_BAD_CALLABLE  — callable itself is unusable (NULL, fcall_init
 *                          failure, missing required args).
 *   INVOKE_BAILOUT       — a bailout ended it, in the closure or around
 *                          it. Every out-param is NULL (and *did_mutate
 *                          0): no state is handed back, so what the
 *                          closure wrote before it was ended is not
 *                          kept.
 *   INVOKE_BAD_RETURN    — callable ran to completion but either its
 *                          return value or the post-call state contains
 *                          a non-Shareable zval (closure, resource,
 *                          non-Shareable object) that the portbuf
 *                          serialiser refused. Distinct from
 *                          BAD_CALLABLE so the caller can point the
 *                          PHP-level diagnostic at the return/state
 *                          instead of the callable.
 *
 *                          State-preservation contract (symmetric with
 *                          PHP_THREW): if the *state* serialised cleanly
 *                          and only the return value is the offender,
 *                          *new_state_buf is non-NULL and carries the
 *                          partial mutation for the caller to apply per
 *                          its no-rollback policy. If the state itself
 *                          contained the non-Shareable value (caught at
 *                          the state-serialise step), *new_state_buf
 *                          stays NULL — nothing to apply. The caller
 *                          frees *new_state_buf on every non-OK return.
 *
 * Embedded-Shareable retention (*out_retained_state, *out_retained_ret):
 *   Symmetric pin for both the by-ref state and the return value. If the
 *   closure assigns a fresh Shared\* into the by-ref state (e.g.
 *   `$s = new Map()`) OR returns one (`return new Map()`), that wrapper's
 *   only PHP-level strong ref is `state_zv` / `ret_zv` itself. The
 *   serialiser writes the wire id into `new_state_buf` / `out_ret_buf`,
 *   but the Rust-side decode (`raw_to_owned` → `Weak::upgrade`) runs
 *   AFTER this function returns — and AFTER the `zval_ptr_dtor`s below
 *   would drop the wrapper and GC the Entry, invalidating the wire id.
 *   To bridge that lifetime gap, on every code path where the
 *   corresponding wire buffer is non-NULL we `ZVAL_COPY` the post-call
 *   value into a heap-allocated zval and hand its pointer back via the
 *   out-param. The copy pins every embedded Shareable across the dtor
 *   (ZVAL_COPY on an array bumps refcounts on every nested element);
 *   the caller MUST balance with `oxphp_shared_free_zval_guarded()` after
 *   decoding (or on any early exit). NULL when there is nothing to
 *   retain (serialise step failed, ret was IS_UNDEF/IS_NULL, etc.).
 */
static int oxphp_shared_invoke_byref_1_portbuf_unguarded(zval *callable,
                                                        const uint8_t *state_buf,
                                                        size_t state_len,
                                                        uint8_t **new_state_buf,
                                                        size_t *new_state_len,
                                                        uint8_t **out_ret_buf,
                                                        size_t *out_ret_len,
                                                        int *did_mutate,
                                                        void **out_retained_state,
                                                        void **out_retained_ret)
{
    if (!callable || !state_buf || state_len == 0 ||
        !new_state_buf || !new_state_len ||
        !out_ret_buf || !out_ret_len || !did_mutate ||
        !out_retained_state || !out_retained_ret) {
        return OXPHP_SHARED_INVOKE_BAD_CALLABLE;
    }
    *new_state_buf = NULL;
    *new_state_len = 0;
    *out_ret_buf = NULL;
    *out_ret_len = 0;
    *did_mutate = 0;
    *out_retained_state = NULL;
    *out_retained_ret = NULL;

    zend_fcall_info fci;
    zend_fcall_info_cache fcc;
    char *err = NULL;
    if (zend_fcall_info_init(callable, 0, &fci, &fcc, NULL, &err) != SUCCESS) {
        if (err) efree(err);
        return OXPHP_SHARED_INVOKE_BAD_CALLABLE;
    }
    if (err) efree(err);

    /* Materialise state_buf into a stack zval on the invoking thread. */
    zval state_zv;
    ZVAL_UNDEF(&state_zv);
    if (oxphp_portable_deserialize(state_buf, state_len, 1, &state_zv) != 0) {
        zval_ptr_dtor(&state_zv);
        return OXPHP_SHARED_INVOKE_BAD_CALLABLE;
    }

    /* Wrap as a by-reference zval so mutations inside the closure
     * persist on the outer state_zv. ZVAL_MAKE_REF upgrades in
     * place to IS_REFERENCE. */
    ZVAL_MAKE_REF(&state_zv);

    zval ret_zv;
    ZVAL_UNDEF(&ret_zv);

    zval args[1];
    ZVAL_COPY_VALUE(&args[0], &state_zv);

    zend_call_known_function(fcc.function_handler,
                             fcc.object,
                             fcc.called_scope,
                             &ret_zv,
                             1, args, NULL);

    /* Unwrap the reference so serialise sees the underlying value.
     * Do this BEFORE checking EG(exception) so partial mutations made
     * by the closure before it threw are preserved in new_state_buf.
     * Callers check the return code to decide whether to apply the
     * new state; they always free new_state_buf when rc != INVOKE_OK. */
    zval *state_inner = Z_ISREF(state_zv) ? Z_REFVAL(state_zv) : &state_zv;

    if (oxphp_portable_serialize(state_inner, 1, new_state_buf, new_state_len) != 0) {
        zval_ptr_dtor(&state_zv);
        zval_ptr_dtor(&ret_zv);
        /* Closure completed (or threw); the serialiser refused the
         * (possibly partially-mutated) state — e.g. the closure assigned
         * a non-Shareable value into the by-ref state. If a PHP exception
         * is also pending, report PHP_THREW so the caller surfaces it
         * unchanged; otherwise BAD_RETURN distinguishes "callable is
         * fine, return/state value is unusable" from "callable itself
         * is unusable" (BAD_CALLABLE).
         *
         * No state to retain: serialise itself rejected the value,
         * `*new_state_buf` is NULL, so embedded Shareables (if any)
         * never reached the wire format. */
        return EG(exception) ? OXPHP_SHARED_INVOKE_PHP_THREW : OXPHP_SHARED_INVOKE_BAD_RETURN;
    }

    /* State serialised cleanly. Pin embedded Shareables across the
     * upcoming `zval_ptr_dtor(&state_zv)` so the Rust-side decode can
     * resolve their wire ids. The caller MUST balance via
     * `oxphp_shared_free_zval_guarded()` after decoding. */
    {
        zval *retained = (zval *)emalloc(sizeof(zval));
        ZVAL_COPY(retained, state_inner);
        *out_retained_state = retained;
    }

    if (EG(exception)) {
        /* State serialised above for callers that want to keep partial
         * mutations (Mutex "no rollback on PHP throw" policy).
         * Caller is responsible for freeing *new_state_buf. */
        zval_ptr_dtor(&state_zv);
        zval_ptr_dtor(&ret_zv);
        return OXPHP_SHARED_INVOKE_PHP_THREW;
    }

    if (oxphp_portable_serialize(&ret_zv, 1, out_ret_buf, out_ret_len) != 0) {
        /* Callable ran to completion without throwing; the serialiser
         * refused the returned value (closure, resource, non-Shareable
         * object). The by-ref STATE serialised cleanly at the call
         * above and lives in *new_state_buf — hand it back so the
         * caller can apply the partial mutation per Mutex's no-rollback
         * policy, symmetric with PHP_THREW. The caller frees
         * *new_state_buf on every non-OK return.
         *
         * No ret to retain: the serialiser rejected the value, so the
         * wire bytes carry nothing for the Rust decoder to upgrade. */
        zval_ptr_dtor(&state_zv);
        zval_ptr_dtor(&ret_zv);
        return OXPHP_SHARED_INVOKE_BAD_RETURN;
    }

    /* Ret serialised cleanly. Symmetric to the state-retention block
     * above: pin any Shareables embedded in the return value across the
     * upcoming `zval_ptr_dtor(&ret_zv)` so the Rust caller's
     * `raw_to_owned` can resolve the wire ids. Without this, a closure
     * returning a freshly-constructed `new Shared\*()` (whose only
     * strong ref is `ret_zv` itself) would have its Entry GC'd before
     * the receiver decodes the wire bytes — manifesting as a silent
     * PHP-side `null` return. `ZVAL_COPY` on an array bumps refcounts
     * on every nested element too, so nested Shareables are covered.
     * The caller MUST balance via `oxphp_shared_free_zval_guarded()` after
     * decoding (or on any early exit). */
    if (Z_TYPE(ret_zv) != IS_UNDEF && Z_TYPE(ret_zv) != IS_NULL) {
        zval *retained = (zval *)emalloc(sizeof(zval));
        ZVAL_COPY(retained, &ret_zv);
        *out_retained_ret = retained;
    }

    *did_mutate = 1;
    zval_ptr_dtor(&state_zv);
    zval_ptr_dtor(&ret_zv);
    return OXPHP_SHARED_INVOKE_OK;
}

int oxphp_shared_invoke_byref_1_portbuf(zval *callable,
                                         const uint8_t *state_buf,
                                         size_t state_len,
                                         uint8_t **new_state_buf,
                                         size_t *new_state_len,
                                         uint8_t **out_ret_buf,
                                         size_t *out_ret_len,
                                         int *did_mutate,
                                         void **out_retained_state,
                                         void **out_retained_ret)
{
    int rc;
    OXPHP_SHARED_RUN_GUARDED(rc, oxphp_shared_invoke_byref_1_portbuf_unguarded(
        callable, state_buf, state_len, new_state_buf, new_state_len,
        out_ret_buf, out_ret_len, did_mutate, out_retained_state,
        out_retained_ret));
    if (rc == OXPHP_SHARED_INVOKE_BAILOUT
        && new_state_buf && new_state_len && out_ret_buf && out_ret_len
        && did_mutate && out_retained_state && out_retained_ret) {
        /* What it filled in before the bailout is not handed back, the
         * state the closure wrote included — and not freed either, since
         * a destructor after the state was retained can be what bailed
         * out: a retained value can hold the last reference to a Shared
         * object whose release runs userland (a Pool's $destroy), and
         * nothing may run before the stub raises the bailout again. */
        *new_state_buf = NULL;
        *new_state_len = 0;
        *out_ret_buf = NULL;
        *out_ret_len = 0;
        *did_mutate = 0;
        *out_retained_state = NULL;
        *out_retained_ret = NULL;
    }
    return rc;
}

static int oxphp_shared_free_zval_unguarded(zval *z)
{
    zval_ptr_dtor(z);
    efree(z);
    return 0;
}

/* Releases a value oxphp_shared_invoke_byref_1_portbuf() retained. NULL is a
 * no-op. The value can hold the last reference to a Shared wrapper, and
 * releasing the wrapper can run the destructor of a value a WeakMap keeps for
 * it, which can bail out. Returns OXPHP_SHARED_INVOKE_BAILOUT when one did, or
 * one was already waiting to be raised again and the value was left alone, to
 * go with the request's heap. */
int oxphp_shared_free_zval_guarded(void *p)
{
    int rc;
    if (!p) return 0;
    OXPHP_SHARED_RUN_GUARDED(rc, oxphp_shared_free_zval_unguarded((zval *)p));
    return rc;
}

/* Invoke $fn(key, value) for Shared\Map::forEach. The key is the tagged
 * tuple (key_kind: 0=int → IS_LONG, 1=str → IS_STRING); the value is
 * portbuf bytes deserialised into a zval on this thread. No Map lock is
 * held across this call (the Rust side snapshots keys, releases the
 * shard, then calls here per key).
 *
 * Returns 1 to STOP iteration (callback returned bool false), 0 to
 * continue, <0 on a bad callable, a deserialise failure, or a PHP throw
 * (EG(exception) stays set for the caller's method wrapper to surface),
 * and OXPHP_SHARED_INVOKE_BAILOUT — also <0 — when a bailout ended it,
 * in the callback or around it. */
static int oxphp_shared_invoke_2_ret_stop_unguarded(zval *callable,
                                                    int key_kind,
                                                    int64_t key_int,
                                                    const char *key_ptr,
                                                    size_t key_len,
                                                    const char *val_buf,
                                                    size_t val_len)
{
    if (!callable) return -1;

    zend_fcall_info fci;
    zend_fcall_info_cache fcc;
    char *err = NULL;
    if (zend_fcall_info_init(callable, 0, &fci, &fcc, NULL, &err) != SUCCESS) {
        if (err) efree(err);
        return -1;
    }
    if (err) efree(err);

    zval args[2];
    /* arg 0: key */
    if (key_kind == 0) {
        ZVAL_LONG(&args[0], (zend_long)key_int);
    } else {
        ZVAL_STRINGL(&args[0], key_ptr ? key_ptr : "", key_len);
    }
    /* arg 1: value, materialised from portbuf */
    ZVAL_UNDEF(&args[1]);
    if (oxphp_portable_deserialize((const uint8_t *)val_buf, val_len, 1, &args[1]) != 0) {
        zval_ptr_dtor(&args[0]);
        zval_ptr_dtor(&args[1]);
        return -1;
    }

    zval ret_zv;
    ZVAL_UNDEF(&ret_zv);
    zend_call_known_function(fcc.function_handler,
                             fcc.object,
                             fcc.called_scope,
                             &ret_zv,
                             2, args, NULL);

    zval_ptr_dtor(&args[0]);
    zval_ptr_dtor(&args[1]);

    if (EG(exception)) {
        zval_ptr_dtor(&ret_zv);
        return -1;
    }

    int stop = (Z_TYPE(ret_zv) == IS_FALSE) ? 1 : 0;
    zval_ptr_dtor(&ret_zv);
    return stop;
}

int oxphp_shared_invoke_2_ret_stop(zval *callable,
                                   int key_kind,
                                   int64_t key_int,
                                   const char *key_ptr,
                                   size_t key_len,
                                   const char *val_buf,
                                   size_t val_len)
{
    int rc;
    OXPHP_SHARED_RUN_GUARDED(rc, oxphp_shared_invoke_2_ret_stop_unguarded(
        callable, key_kind, key_int, key_ptr, key_len, val_buf, val_len));
    return rc;
}

/* ═══════════════════════════════════════════════════════════
 *  Shared\Pool helpers
 *
 *  Factory/body closure invocation + slot-zval lifecycle.
 *  Called from Rust's oxphp_shared_pool_* FFI.
 *
 *  oxphp_pool_fcc_t is emalloc'd at pool_create and holds a
 *  ZVAL_COPY of the callable, which keeps a closure alive, and with
 *  it the function and the $this the fcc points to. A closure, and
 *  the closure of [$closure, '__invoke'], is held as the pool's own
 *  copy of it (oxphp_pool_own_closure), which the fcc then points to.
 *  fcc.object gets a reference of its own, as zend_fcc_addref() gives
 *  it: the callable does not hold the object the engine took from the
 *  $this of the code creating the pool, nor the one of
 *  [&$object, 'method'] once $object is reassigned. The callable is resolved
 *  once, on the thread creating the pool, and called through
 *  oxphp_pool_invoke on whichever thread runs the factory or
 *  $destroy: on that thread, through the fcc; on any other, a
 *  closure through a closure of that thread's own
 *  (oxphp_pool_call_elsewhere), a closure made from a function or
 *  method, where it can, through that function
 *  (oxphp_pool_made_from()), and a function that keeps its run-time
 *  cache in itself through a closure of that thread's own too.
 *
 *  Per-resource zvals are emalloc'd once at factory invocation
 *  and owned by the pool; acquire ZVAL_COPYs them into user
 *  out-zvals; release does not touch the slot zval (it stays
 *  refcounted by the pool). A slot is freed, after any
 *  $destroy, only on the thread holding it: by idle eviction,
 *  evict() or the pool going away. Other threads' slots are
 *  forgotten when the pool goes away, not freed.
 * ═══════════════════════════════════════════════════════════ */

typedef struct {
    zend_fcall_info_cache fcc;
    zval callable_zv; /* keeps the Closure/callable op_array alive */
    /* The heap of the thread that created the pool. Everything below is
     * written there, before the pool is published, and only read after. */
    zend_mm_heap *home;
    /* Why another thread does not run the callable, or NULL. */
    zend_string *refused_elsewhere;
    /* What another thread calls instead of a closure made from a function or
     * method (oxphp_pool_made_from()), or NULL. */
    const zend_function *made_from;
    /* What another thread builds a closure from to run the callable
     * (oxphp_pool_call_elsewhere), or NULL: a closure not made from a function
     * or method, or a function that keeps its run-time cache in itself. For
     * such a closure, also its table of variables as
     * oxphp_portable_serialize_ht() wrote it, what each slot held that the
     * table as written does not keep (OXPHP_POOL_SLOT_*), and the
     * OxPHP\Shared objects in it, which the table names by id only. */
    const zend_function *rebuilt_from;
    zend_class_entry *called_scope;
    /* Whether a variable of the table holds a callable naming a class as
     * self, static or parent. */
    bool vars_name_scope;
    unsigned char *vars;
    size_t vars_len;
    uint8_t *slots;
    uint32_t slot_count;
    HashTable *held;
} oxphp_pool_fcc_t;

#define OXPHP_POOL_SLOT_REF   1
#define OXPHP_POOL_SLOT_UNDEF 2

/* The pool's own copy of a closure it stores: the same body, $this and
 * captured values. `clone` copies the closure's table of variables, and the
 * copy turns a variable that only the closure holds a reference to into a
 * plain value: one captured by reference whose variable outside has gone
 * away, or a `static` a call has already set. The copy would not share it,
 * and the first call of a copy whose `static` has a non-constant initializer
 * would crash, expecting a reference there. Such a slot gets the closure's
 * reference back. A `static` not set yet is set in the copy's own table when
 * the copy runs it, unless the closure was made from a function or method, as
 * f(...) makes one, which uses the function's table. The copy of a closure
 * not made from one runs only on the thread that created the pool; any other
 * runs a closure of its own built from it (oxphp_pool_call_elsewhere).
 *
 * A call to a closure takes a reference to it and drops it when the call
 * returns (zend_call_function(), the VM's leave helper), and a drop that
 * leaves references puts the object in the garbage collector's buffer of
 * possible roots of the thread making the call, writing that buffer's index
 * into the object. The copy of a closure made from a built-in function, or from
 * a method only __call() or __callStatic() answers, runs on another PHP thread
 * too (oxphp_pool_prepare_elsewhere()), and each thread has a buffer of its
 * own: an entry in another thread's buffer points
 * at an object the creating request frees, and that request, freeing it,
 * takes it out of its own buffer by the other buffer's index. The copy is
 * marked not collectable, which the engine checks before it adds an object it
 * releases as a root (GC_MAY_LEAK), so no call on any thread adds it. The
 * collector still frees a cycle through the copy when it starts from another
 * object in it; a cycle with no other object it could start from, as keeping
 * what Closure::getCurrent() returns can make, stays until the request ends. */
static void oxphp_pool_own_closure(zval *out, zend_object *closure) {
    zend_object *copy = closure->handlers->clone_obj(closure);
    const zend_function *func = zend_get_closure_method_def(closure);
    if (func->type == ZEND_USER_FUNCTION) {
        oxphp_closure_vars_keep_refs(ZEND_MAP_PTR_GET(func->op_array.static_variables_ptr),
            ZEND_MAP_PTR_GET(zend_get_closure_method_def(copy)->op_array.static_variables_ptr),
            true);
    }
    ZVAL_OBJ(out, copy);
    GC_ADD_FLAGS(copy, GC_NOT_COLLECTABLE);
}

#define OXPHP_POOL_COPY_TAIL ": on a thread other than the one that created the pool, " \
    "a Shared\\Pool callback runs with copies of its closure's variables, and only null, " \
    "booleans, numbers, strings, arrays of these and OxPHP\\Shared objects are copied, " \
    "so the code was not run"
#define OXPHP_POOL_OBJECT_TAIL ": on a thread other than the one that created the pool, " \
    "a Shared\\Pool callback cannot use an object of the request that created it, " \
    "so the code was not run"
#define OXPHP_POOL_THIS_TAIL " uses $this" OXPHP_POOL_OBJECT_TAIL
#define OXPHP_POOL_ON_OBJECT_TAIL " is called on an object" OXPHP_POOL_OBJECT_TAIL
#define OXPHP_POOL_SHM_TAIL " is not in OPcache's shared memory: on a thread other than the " \
    "one that created the pool, a Shared\\Pool callback runs only when its code is there, " \
    "so the code was not run"
#define OXPHP_POOL_STATIC_TAIL " keeps its static variables in the memory of the request " \
    "that created the pool: on a thread other than that one, a Shared\\Pool callback " \
    "cannot use them, so the code was not run"

/* What a value of a closure's variables is that oxphp_portable_serialize_ht()
 * does not copy, through references and arrays, or NULL. An array holding
 * itself would have it recurse without end. Each OxPHP\Shared object on the
 * way is kept in held: the copy names it by its id, which no longer leads to
 * it once nothing holds it, as when the creating request replaces it in a
 * variable captured by reference. */
static zend_string *oxphp_pool_not_copied(zval *zv, HashTable *held) {
    ZVAL_DEREF(zv);
    switch (Z_TYPE_P(zv)) {
        case IS_OBJECT:
            if (oxphp_is_shareable(zv)) {
                Z_ADDREF_P(zv);
                zend_hash_next_index_insert_new(held, zv);
                return NULL;
            }
            return zend_strpprintf(0, "an object of class %s", ZSTR_VAL(Z_OBJCE_P(zv)->name));
        case IS_RESOURCE:
            return zend_string_init("a resource", sizeof("a resource") - 1, 0);
        case IS_ARRAY: {
            HashTable *ht = Z_ARRVAL_P(zv);
            if (GC_IS_RECURSIVE(ht)) {
                return zend_string_init(
                    "an array that holds itself", sizeof("an array that holds itself") - 1, 0);
            }
            zend_string *what = NULL;
            GC_TRY_PROTECT_RECURSION(ht);
            zval *item;
            ZEND_HASH_FOREACH_VAL(ht, item) {
                what = oxphp_pool_not_copied(item, held);
                if (what) {
                    break;
                }
            } ZEND_HASH_FOREACH_END();
            GC_TRY_UNPROTECT_RECURSION(ht);
            return what;
        }
        default:
            return NULL;
    }
}

/* Whether the code of op_array, or of a closure it declares, uses $this. A
 * closure declared in a closure bound to an object is bound to it too. */
static bool oxphp_pool_uses_this(const zend_op_array *op_array) {
    if (op_array->fn_flags & ZEND_ACC_USES_THIS) {
        return true;
    }
    for (uint32_t i = 0; i < op_array->num_dynamic_func_defs; i++) {
        if (oxphp_pool_uses_this(op_array->dynamic_func_defs[i])) {
            return true;
        }
    }
    return false;
}

/* The function written in PHP that a call to fn runs first, or NULL when the
 * call runs a built-in one. A trampoline, and the built-in function of a
 * closure made from a method only __call() or __callStatic() answers, run the
 * magic method of their scope, which ZEND_CALL_TRAMPOLINE and
 * zend_closure_call_magic() pick by the function's ZEND_ACC_STATIC (PHP 8.4,
 * 8.5). Such a function bears the method's name, which its scope can still
 * have as a method the call could not reach, written in PHP or built into a
 * parent class; a built-in method a closure is made from is found under its
 * name in its own scope. */
static const zend_function *oxphp_pool_code_of(const zend_function *fn) {
    /* A trampoline is a ZEND_USER_FUNCTION too. */
    bool trampoline = fn->common.fn_flags & ZEND_ACC_CALL_VIA_TRAMPOLINE;
    if (!trampoline && fn->type == ZEND_USER_FUNCTION) {
        return fn;
    }
    const zend_class_entry *scope = fn->common.scope;
    if (!scope) {
        return NULL;
    }
    if (!trampoline) {
        const zend_function *named =
            zend_hash_find_ptr_lc(&scope->function_table, fn->common.function_name);
        if (named && named->type == ZEND_INTERNAL_FUNCTION && named->common.scope == scope) {
            return NULL;
        }
    }
    const zend_function *magic =
        (fn->common.fn_flags & ZEND_ACC_STATIC) ? scope->__callstatic : scope->__call;
    return magic && magic->type == ZEND_USER_FUNCTION ? magic : NULL;
}

/* Whether another thread can call a function directly: its `static` variables
 * and run-time cache are in slots each thread has of its own (MAP_PTR offsets),
 * as OPcache gives them to the functions and linked classes' methods it keeps
 * in shared memory (ZEND_MAP_PTR_NEW(), zend_persist.c and zend_file_cache.c,
 * PHP 8.4, 8.5). A function that keeps them in itself, as a method that a class
 * linked in request memory declares does (zend_lazy_method_load()), would be
 * left a table or a run-time cache of that thread's memory. */
static bool oxphp_pool_slots_per_thread(const zend_op_array *op) {
    return ZEND_MAP_PTR_IS_OFFSET(op->run_time_cache)
        && (!op->static_variables || ZEND_MAP_PTR_IS_OFFSET(op->static_variables_ptr));
}

/* For fn, the function of a closure made from a function or method as f(...)
 * makes one: that function, when another thread can call it in the closure's
 * place (oxphp_pool_slots_per_thread()), or NULL. The closure points at the
 * `static` variables the function has on the thread that made it, and at its
 * run-time cache when it had one (zend_create_closure_ex()). */
static const zend_function *oxphp_pool_made_from(const zend_function *fn) {
    const HashTable *table = fn->common.scope ? &fn->common.scope->function_table
                                              : EG(function_table);
    const zend_function *named = zend_hash_find_ptr_lc(table, fn->common.function_name);
    if (!named || named->type != ZEND_USER_FUNCTION
            || named->op_array.opcodes != fn->op_array.opcodes) {
        return NULL;
    }
    return oxphp_pool_slots_per_thread(&named->op_array) ? named : NULL;
}

/* The refusal of code, named by what it is, followed by tail. */
static zend_string *oxphp_pool_refusal(const zend_function *code, const char *tail) {
    if ((code->common.fn_flags & (ZEND_ACC_CLOSURE | ZEND_ACC_FAKE_CLOSURE)) == ZEND_ACC_CLOSURE) {
        return zend_strpprintf(0, "The closure at %s:%u%s",
            ZSTR_VAL(code->op_array.filename), code->op_array.line_start, tail);
    }
    if (code->common.scope) {
        return zend_strpprintf(0, "Method %s::%s()%s",
            ZSTR_VAL(code->common.scope->name), ZSTR_VAL(code->common.function_name), tail);
    }
    return zend_strpprintf(0, "Function %s()%s", ZSTR_VAL(code->common.function_name), tail);
}

/* What another thread is to run, decided on the thread creating the pool.
 *
 * Code that is not in OPcache's shared memory belongs to the request that
 * compiled it, and so do its literals: another thread that ran it would count
 * the arrays among them from that thread and list them among its own possible
 * garbage roots, unless OPcache's file cache loaded them in the form nothing
 * counts, and a slot it made could keep any of them past the end of that
 * request. So the function written in PHP that a call runs first is
 * refused there when oxphp_op_array_in_request_memory() finds its code in
 * request memory, whichever callable leads to it.
 *
 * A closure that is not made from a function or method runs there as a
 * closure built on that thread, from a copy of the pool's copy's table of
 * variables made there on each call: what it captured and the values of its
 * `static`s when the pool was created. Run with the table itself, a call put
 * what it took from the table in its own thread's buffer of possible garbage
 * roots, as it did the closure (see oxphp_pool_own_closure), and set a
 * `static` with memory of its own thread in a table the creating request
 * frees. The closure built there has no $this, which code compiled in a method
 * reads without checking that it exists (this_guaranteed_exists()), so a
 * closure whose code uses $this, as PHP refuses to unbind one, and one whose
 * variables hold what the copy does not take, are refused there instead. So
 * is a method written in PHP called on an object, __call() and __invoke()
 * included, whether or not its code names $this. Called with the object, it
 * can still reach it through a non-static method it calls with self::,
 * parent::, static:: or its class name, a closure it declares or
 * debug_backtrace(). Called without it, it breaks what PHP 8.4 and 8.5 rely
 * on, that a method that is not static has one: parent::$x::get() in a
 * property hook (ZEND_INIT_PARENT_PROPERTY_HOOK_CALL) and, on 8.5, the JIT
 * for a self:: or parent:: call to a static method read This as an object
 * unchecked. So is a built-in method called on an object, for which nothing
 * says what it does with the object: it can take
 * an object of the request out of it (SplQueue::dequeue()) or run the
 * request's closure (Closure::call(), ReflectionFunction::invoke()). An
 * OxPHP\Shared object is made to be used from any thread, and its built-in
 * methods run there.
 *
 * A closure made from a function or a static method uses the `static`
 * variables the function has on this thread, and its run-time cache when it
 * had one (zend_create_closure_ex()): another thread that set a `static`
 * there did so with memory of its own, in a table this request goes on using
 * and frees. There the function is called in the closure's place, as its name
 * would call it, with that thread's own.
 *
 * A function that keeps them in itself (oxphp_pool_slots_per_thread()) has no
 * such slots for that thread, whether a closure or its name leads to it: it is
 * refused there when it has a `static`, and when it has none runs there through
 * a closure built on that thread, whose run-time cache is its own.
 *
 * Any other callable is called there as it is called here: a built-in
 * function or static method, or one whose code
 * oxphp_op_array_in_request_memory() does not find in request memory. What a
 * call reaches through self::, static::, parent:: or __callStatic() is looked
 * at when it is made (oxphp_pool_callable_missing_here()). */
static void oxphp_pool_prepare_elsewhere(oxphp_pool_fcc_t *heap) {
    const zend_function *fn = heap->fcc.function_handler;
    zend_object *this_obj = heap->fcc.object;
    bool closure = Z_TYPE(heap->callable_zv) == IS_OBJECT
        && Z_OBJCE(heap->callable_zv) == zend_ce_closure;

    if (closure) {
        zend_object *obj = Z_OBJ(heap->callable_zv);
        zend_function *closure_fn;
        obj->handlers->get_closure(obj, &heap->called_scope, &closure_fn, &this_obj, true);
        fn = closure_fn;
    } else {
        heap->called_scope = heap->fcc.called_scope;
    }
    const zend_function *code = oxphp_pool_code_of(fn);
    if (code && oxphp_op_array_in_request_memory(&code->op_array)) {
        heap->refused_elsewhere = oxphp_pool_refusal(code, OXPHP_POOL_SHM_TAIL);
        return;
    }

    if (closure && fn->type == ZEND_USER_FUNCTION && !(fn->common.fn_flags & ZEND_ACC_FAKE_CLOSURE)) {
        const zend_op_array *op = &fn->op_array;
        HashTable *vars = ZEND_MAP_PTR_GET(op->static_variables_ptr);
        if (vars) {
            heap->held = zend_new_array(0);
            zend_string *name;
            zval *val;
            ZEND_HASH_FOREACH_STR_KEY_VAL(vars, name, val) {
                zend_string *what = oxphp_pool_not_copied(val, heap->held);
                if (what) {
                    heap->refused_elsewhere = zend_strpprintf(0,
                        "Variable $%s of the closure at %s:%u holds %s" OXPHP_POOL_COPY_TAIL,
                        ZSTR_VAL(name), ZSTR_VAL(op->filename), op->line_start, ZSTR_VAL(what));
                    zend_string_release_ex(what, 0);
                    return;
                }
                /* oxphp_pool_not_copied() refuses an array that holds itself. */
                if (oxphp_value_names_scope(val)) {
                    heap->vars_name_scope = true;
                }
            } ZEND_HASH_FOREACH_END();
        }
        if (this_obj && oxphp_pool_uses_this(op)) {
            heap->refused_elsewhere = zend_strpprintf(0,
                "The closure at %s:%u" OXPHP_POOL_THIS_TAIL,
                ZSTR_VAL(op->filename), op->line_start);
            return;
        }
        if (vars) {
            /* An arrow function binds each variable its body names, the
             * parameters of an arrow function in it too, and one that is
             * not defined where it is declared stays undefined in the
             * table (ZEND_BIND_LEXICAL), which the serializer counts but
             * does not write. Such a slot is written as null, in the
             * pool's own copy, which no call has run yet. */
            heap->slot_count = vars->nNumUsed;
            heap->slots = ecalloc(vars->nNumUsed, 1);
            for (uint32_t i = 0; i < vars->nNumUsed; i++) {
                zval *slot = &vars->arData[i].val;
                if (Z_ISREF_P(slot)) {
                    heap->slots[i] = OXPHP_POOL_SLOT_REF;
                } else if (Z_ISUNDEF_P(slot)) {
                    heap->slots[i] = OXPHP_POOL_SLOT_UNDEF;
                    ZVAL_NULL(slot);
                }
            }
            unsigned char *buf;
            size_t len;
            int rc = oxphp_portable_serialize_ht(vars, &buf, &len);
            for (uint32_t i = 0; i < vars->nNumUsed; i++) {
                if (heap->slots[i] == OXPHP_POOL_SLOT_UNDEF) {
                    ZVAL_UNDEF(&vars->arData[i].val);
                }
            }
            if (rc != 0) {
                /* An OxPHP\Shared object it cannot name. */
                heap->refused_elsewhere = zend_strpprintf(0,
                    "A variable of the closure at %s:%u holds a value that is not copied"
                    OXPHP_POOL_COPY_TAIL, ZSTR_VAL(op->filename), op->line_start);
                return;
            }
            heap->vars = emalloc(len);
            memcpy(heap->vars, buf, len);
            heap->vars_len = len;
            oxphp_portable_free(buf);
        }
        heap->rebuilt_from = fn;
        return;
    }
    /* A closure written in PHP is here one made from a function or method, and
     * what its name would call takes its place; a name calls that already. A
     * trampoline has no slots or `static` of its own: its class is looked at. */
    if (!this_obj && fn->type == ZEND_USER_FUNCTION
            && !(fn->common.fn_flags & ZEND_ACC_CALL_VIA_TRAMPOLINE)) {
        heap->made_from = closure ? oxphp_pool_made_from(fn) : NULL;
        if (heap->made_from || oxphp_pool_slots_per_thread(&fn->op_array)) {
            return;
        }
        if (fn->op_array.static_variables) {
            heap->refused_elsewhere = oxphp_pool_refusal(code, OXPHP_POOL_STATIC_TAIL);
        } else {
            heap->rebuilt_from = fn;
        }
        return;
    }

    if (!this_obj) {
        return;
    }
    if (!code) {
        zval obj;
        ZVAL_OBJ(&obj, this_obj);
        if (!oxphp_is_shareable(&obj)) {
            heap->refused_elsewhere = zend_strpprintf(0, "Built-in method %s::%s()"
                OXPHP_POOL_ON_OBJECT_TAIL, ZSTR_VAL(this_obj->ce->name),
                ZSTR_VAL(fn->common.function_name));
        }
        return;
    }
    heap->refused_elsewhere = oxphp_pool_refusal(code, OXPHP_POOL_ON_OBJECT_TAIL);
}

/* Allocate a fcc_heap from a user callable. Returns 0 on success
 * with `*out_fcc_heap` populated, -1 if `callable` is not a valid
 * PHP callable. The caller must pair with oxphp_pool_fcc_free_guarded. */
int oxphp_pool_fcc_new(void *callable_zval, void **out_fcc_heap) {
    if (!callable_zval || !out_fcc_heap) return -1;
    *out_fcc_heap = NULL;

    zval *callable = (zval *)callable_zval;
    zval stored;
    if (Z_TYPE_P(callable) == IS_OBJECT && Z_OBJCE_P(callable) == zend_ce_closure) {
        oxphp_pool_own_closure(&stored, Z_OBJ_P(callable));
    } else {
        ZVAL_COPY(&stored, callable);
    }
    zend_fcall_info fci;
    zend_fcall_info_cache fcc;
    char *err = NULL;
    if (zend_fcall_info_init(&stored, 0, &fci, &fcc, NULL, &err) != SUCCESS) {
        if (err) efree(err);
        zval_ptr_dtor(&stored);
        return -1;
    }
    if (err) efree(err);

    /* [$closure, '__invoke'] calls the closure it is made on. */
    if ((fcc.function_handler->common.fn_flags & ZEND_ACC_CALL_VIA_TRAMPOLINE)
            && fcc.object && fcc.object->ce == zend_ce_closure) {
        zval copy;
        oxphp_pool_own_closure(&copy, fcc.object);
        fcc.object = Z_OBJ(copy);
        zval_ptr_dtor(&stored);
        ZVAL_COPY_VALUE(&stored, &copy);
    }

    /* A callable reaching __call() or __callStatic() resolves to a
     * trampoline, which the engine builds for a single call, in a slot of
     * the thread's own while that slot is free. Keep a copy and free the
     * slot as zend_free_trampoline() does, attributes included;
     * zend_fcc_addref() clears the name only. The next function built in
     * the slot for a parent::$prop::get() or set() call, or for an FFI
     * call, sets no attributes of its own and would report those left
     * behind. */
    if (fcc.function_handler == &EG(trampoline)) {
        zend_function *copy = emalloc(sizeof(zend_function));
        memcpy(copy, fcc.function_handler, sizeof(zend_function));
        EG(trampoline).common.attributes = NULL;
        EG(trampoline).common.function_name = NULL;
        fcc.function_handler = copy;
    }

    /* Counted on this thread only: fcc_free runs in the request creating the
     * pool, and a call on another thread does not count This. */
    if (fcc.object) {
        GC_ADDREF(fcc.object);
    }

    oxphp_pool_fcc_t *heap = ecalloc(1, sizeof(oxphp_pool_fcc_t));
    heap->fcc = fcc;
    ZVAL_COPY_VALUE(&heap->callable_zv, &stored);
    heap->home = zend_mm_get_heap();
    oxphp_pool_prepare_elsewhere(heap);
    *out_fcc_heap = (void *)heap;
    oxphp_publish_map_ptr_last();
    return 0;
}

/* Free a fcc_heap. efree() takes it back into the calling thread's
 * heap, so only the request that allocated it may call this: another
 * thread's heap aborts the process ("zend_mm_heap corrupted"), and a
 * request that has ended had its heap reset, the fcc with it. */
static int oxphp_pool_fcc_free_unguarded(void *fcc_heap) {
    if (!fcc_heap) return 0;
    oxphp_pool_fcc_t *heap = (oxphp_pool_fcc_t *)fcc_heap;
    zend_release_fcall_info_cache(&heap->fcc);
    if (heap->fcc.object) {
        OBJ_RELEASE(heap->fcc.object);
    }
    zval_ptr_dtor(&heap->callable_zv);
    if (heap->refused_elsewhere) {
        zend_string_release_ex(heap->refused_elsewhere, 0);
    }
    if (heap->vars) {
        efree(heap->vars);
    }
    if (heap->slots) {
        efree(heap->slots);
    }
    if (heap->held) {
        zend_array_destroy(heap->held);
    }
    efree(heap);
    return 0;
}

/* For a pool's callables, in the request that made them. Releasing a callable
 * releases what it captured, and a destructor that runs then can bail out.
 * Returns OXPHP_SHARED_INVOKE_BAILOUT when one did, or one was already waiting
 * to be raised again: what is left of the fcc_heap is not freed then, and goes
 * with the request's heap. */
int oxphp_pool_fcc_free_guarded(void *fcc_heap) {
    int rc;
    OXPHP_SHARED_RUN_GUARDED(rc, oxphp_pool_fcc_free_unguarded(fcc_heap));
    return rc;
}

/* Call a stored fcc. A trampoline — the function a callable reaching
 * __call(), __callStatic() or a closure's __invoke resolves to — is freed by
 * the call it is made for, which takes its name over too, so each call gets
 * a copy of it, as zend_call_known_fcc() makes. Unlike that one, the copy
 * gets a name of its own rather than another reference to the stored one:
 * the stored name can be a string in the heap of the thread that created the
 * pool, the call can run on any thread, and a reference count is not
 * atomic. */
static void oxphp_pool_call_fcc(const zend_fcall_info_cache *fcc,
                                zval *retval, uint32_t argc, zval *argv) {
    zend_function *func = fcc->function_handler;
    if (UNEXPECTED(func->common.fn_flags & ZEND_ACC_CALL_VIA_TRAMPOLINE)) {
        zend_string *name = func->common.function_name;
        func = emalloc(sizeof(zend_function));
        memcpy(func, fcc->function_handler, sizeof(zend_function));
        func->common.function_name = zend_string_init(ZSTR_VAL(name), ZSTR_LEN(name), 0);
    }
    zend_call_known_function(func, fcc->object, fcc->called_scope, retval, argc, argv, NULL);
}

/* Call what the pool stores on a thread other than the one that created the
 * pool, through a closure built on this thread from heap->rebuilt_from, as
 * oxphp_reconstruct_async_closure() builds a task's: its body, scope and called
 * scope, no $this, and the variables of the pool's copy of a closure as they
 * were when the pool was created, in memory of this thread. Released when the
 * call returns, before the caller looks at what it threw: the release runs the
 * destructor of an object the call put in a `static`. */
static void oxphp_pool_call_elsewhere(const oxphp_pool_fcc_t *heap,
                                      zval *retval, uint32_t argc, zval *argv) {
    HashTable *vars = NULL;
    if (heap->vars && oxphp_portable_deserialize_ht(heap->vars, heap->vars_len, &vars) != 0) {
        zend_throw_error(NULL, "Shared\\Pool could not copy the variables of its callback");
        return;
    }

    zend_function func;
    memcpy(&func, heap->rebuilt_from, sizeof(zend_op_array));
    /* The body's refcount and the name may live in the memory of the request
     * that created the pool, which a count from this thread must not touch. */
    func.op_array.refcount = NULL;
    zend_string *own_name = NULL;
    if (!ZSTR_IS_INTERNED(func.op_array.function_name)) {
        own_name = zend_string_init(
            ZSTR_VAL(func.op_array.function_name), ZSTR_LEN(func.op_array.function_name), 0);
        func.op_array.function_name = own_name;
    }
    /* zend_create_closure() copies the table of variables from its MAP_PTR on
     * PHP 8.5 and from op_array.static_variables on 8.4. */
    func.op_array.static_variables = vars;
    ZEND_MAP_PTR_INIT(func.op_array.static_variables_ptr, vars);
    /* The run-time cache it has, which it usually shares with the closure or
     * the function it was made from, holds what calls on the thread that
     * created the pool looked up, a class of a script this thread never loaded
     * among them. With this flag set zend_create_closure() gives the closure a
     * cache of its own, in this thread's memory, which the closure frees. It
     * makes one in the arena only for a closure with no cache, and a closure
     * that exists has one, while a function is no closure at that point
     * (zend_create_closure_ex(), PHP 8.4, 8.5). */
    func.op_array.fn_flags |= ZEND_ACC_HEAP_RT_CACHE;
    /* A function called by its name stays one to the code it runs, as a closure
     * made from it does: on PHP 8.5 Closure::getCurrent() throws, and leaving
     * its frame releases the closure on the slow path, as code the JIT compiled
     * for a function releases none on the fast one (zend_jit_leave_func(),
     * PHP 8.4, 8.5). */
    if (!(func.common.fn_flags & ZEND_ACC_CLOSURE)) {
        func.common.fn_flags |= ZEND_ACC_FAKE_CLOSURE;
    }

    zval closure;
    zend_create_closure(&closure, &func, func.common.scope, heap->called_scope, NULL);
    if (own_name) {
        zend_string_release_ex(own_name, 0);
    }
    zend_function *fn = (zend_function *)zend_get_closure_method_def(Z_OBJ(closure));
    if (vars) {
        HashTable *own = ZEND_MAP_PTR_GET(fn->op_array.static_variables_ptr);
        /* The copy above turned each reference into the value it held, and a
         * `static` once set is read as a reference (ZEND_BIND_INIT_STATIC_OR_JMP
         * takes one without checking); a variable left undefined was written
         * as null. zend_array_dup() keeps every slot at its index, as the
         * serialized table does. */
        for (uint32_t i = 0; i < heap->slot_count; i++) {
            zval *slot = &own->arData[i].val;
            if (heap->slots[i] == OXPHP_POOL_SLOT_REF) {
                ZVAL_MAKE_REF(slot);
            } else if (heap->slots[i] == OXPHP_POOL_SLOT_UNDEF) {
                ZVAL_UNDEF(slot);
            }
        }
        /* 8.5 left the closure's op_array.static_variables pointing at the
         * table it copied; point it at the closure's own, as 8.4 does. */
        fn->op_array.static_variables = own;
        zend_array_destroy(vars);
    }

    zend_call_known_function(fn, NULL, heap->called_scope, retval, argc, argv, NULL);
    zval_ptr_dtor(&closure);
}

/* oxphp_pool_callable_missing_here() for a callable that runs here through a
 * closure built on this thread (oxphp_pool_call_elsewhere): what it captured is
 * not looked at. It runs with copies of the variables as they were when the pool
 * was created, which hold no object but OxPHP\Shared ones, and whether one
 * holds a callable naming a class as self, static or parent was found there
 * (oxphp_pool_prepare_elsewhere()). The copy's own table shares a variable
 * captured by reference with the creating request, which can change it while
 * this thread reads it. */
static zend_string *oxphp_pool_rebuilt_missing_here(const oxphp_pool_fcc_t *heap) {
    HashTable seen;
    zend_hash_init(&seen, 8, NULL, NULL, 0);
    zend_string *missing = oxphp_call_missing_here(
        heap->rebuilt_from, NULL, heap->called_scope,
        heap->vars_name_scope ? OXPHP_USES_SCOPE : 0, false, &seen);
    zend_hash_destroy(&seen);
    return missing;
}

/* Code a pool callback runs on a thread that need not have declared it, whose
 * static tables that thread keeps in its own slots. PHP's full shutdown
 * destroys only those of the functions and classes in the thread's own tables
 * (zend_shutdown_executor_values(), 8.4.27, 8.5.12); the fast one, taken with
 * Zend's allocator outside a debug build, leaves every table to the heap reset,
 * so nothing is noted then. */
static __thread HashTable *oxphp_pool_foreign_functions;
static __thread HashTable *oxphp_pool_foreign_classes;

/* The note is released by a resource registered before the request runs any
 * PHP code. PHP closes resources after every module's RSHUTDOWN, where a session
 * save handler can still call the code, newest first and again from the newest
 * when a close adds one, so this one closes after every resource whose close
 * can run PHP code, and before PHP frees the objects the tables hold
 * (zend_close_rsrc_list(), zend_shutdown_executor_values(), 8.4.27, 8.5.12,
 * 8.6.0). Code that runs later finds its slot empty, not a freed table. */
static int oxphp_pool_statics_le = -1;
/* Set while that resource is open: nothing is noted outside it. */
static __thread bool oxphp_pool_statics_armed;

/* Whether shutdown_executor() takes the path that destroys static tables
 * (8.4.27, 8.5.12, 8.6.0). An ASan build that ZEND_ASAN_FORCE_FAST_SHUTDOWN
 * sends down the fast path without Zend's allocator is read as taking it, which
 * only destroys tables that path would leave alone. */
static bool oxphp_full_shutdown_ahead(void) {
#if ZEND_DEBUG
    return true;
#else
    return !is_zend_mm() || EG(full_tables_cleanup);
#endif
}

static void oxphp_pool_note(HashTable **set, void *ptr) {
    if (!*set) {
        ALLOC_HASHTABLE(*set);
        zend_hash_init(*set, 8, NULL, NULL, 0);
    }
    zend_hash_index_add_ptr(*set, (zend_ulong)(uintptr_t)ptr, ptr);
}

/* `fn`, and the classes whose methods it reaches through self, static and
 * parent, those of them in OPcache's shared memory: only such code keeps its
 * static tables in this thread's slots, and only it is sure to outlast this
 * request, whose end reads the note — a closure or a class linked in another
 * thread's request goes with that request. */
static void oxphp_pool_note_foreign_statics(const zend_function *fn,
                                            zend_class_entry *called_scope) {
    if (!oxphp_pool_statics_armed) {
        return;
    }
    if (fn->type == ZEND_USER_FUNCTION && !fn->common.scope && fn->op_array.static_variables
            && oxphp_in_opcache_shm(fn)) {
        oxphp_pool_note(&oxphp_pool_foreign_functions, (void *)fn);
    }
    zend_class_entry *scopes[2] = {fn->common.scope, called_scope};
    for (int i = 0; i < 2; i++) {
        for (zend_class_entry *ce = scopes[i]; ce; ce = ce->parent) {
            if (ce->type == ZEND_USER_CLASS && (ce->ce_flags & ZEND_HAS_STATIC_IN_METHODS)
                    && oxphp_in_opcache_shm(ce)) {
                oxphp_pool_note(&oxphp_pool_foreign_classes, ce);
            }
        }
    }
}

/* Only a slot numbered per thread holds this thread's table: code in the memory
 * of a request keeps the table in itself, for whichever thread runs it. */
static void oxphp_destroy_own_static_table(zend_op_array *op) {
    if (op->type != ZEND_USER_FUNCTION || !ZEND_MAP_PTR_IS_OFFSET(op->static_variables_ptr)) {
        return;
    }
    HashTable *ht = ZEND_MAP_PTR_GET(op->static_variables_ptr);
    if (ht) {
        ZEND_MAP_PTR_SET(op->static_variables_ptr, NULL);
        zend_array_destroy(ht);
    }
}

static void oxphp_pool_release_foreign_statics(zend_resource *res) {
    (void)res;
    HashTable *functions = oxphp_pool_foreign_functions;
    HashTable *classes = oxphp_pool_foreign_classes;
    oxphp_pool_statics_armed = false;
    oxphp_pool_foreign_functions = NULL;
    oxphp_pool_foreign_classes = NULL;
    if (functions) {
        zend_op_array *op;
        ZEND_HASH_FOREACH_PTR(functions, op) {
            oxphp_destroy_own_static_table(op);
        } ZEND_HASH_FOREACH_END();
        zend_hash_destroy(functions);
        FREE_HASHTABLE(functions);
    }
    if (classes) {
        zend_class_entry *ce;
        ZEND_HASH_FOREACH_PTR(classes, ce) {
            zend_op_array *op;
            ZEND_HASH_MAP_FOREACH_PTR(&ce->function_table, op) {
                oxphp_destroy_own_static_table(op);
            } ZEND_HASH_FOREACH_END();
            zend_property_info *prop;
            ZEND_HASH_MAP_FOREACH_PTR(&ce->properties_info, prop) {
                for (uint32_t i = 0; prop->ce == ce && prop->hooks && i < ZEND_PROPERTY_HOOK_COUNT; i++) {
                    if (prop->hooks[i]) {
                        oxphp_destroy_own_static_table(&prop->hooks[i]->op_array);
                    }
                }
            } ZEND_HASH_FOREACH_END();
        } ZEND_HASH_FOREACH_END();
        zend_hash_destroy(classes);
        FREE_HASHTABLE(classes);
    }
}

void oxphp_pool_statics_register(int module_number) {
    oxphp_pool_statics_le = zend_register_list_destructors_ex(
        oxphp_pool_release_foreign_statics, NULL, "OxPHP\\Shared\\Pool static tables",
        module_number);
}

void oxphp_pool_statics_activate(void) {
    ZEND_ASSERT(!oxphp_pool_foreign_functions && !oxphp_pool_foreign_classes);
    oxphp_pool_statics_armed = oxphp_full_shutdown_ahead();
    if (oxphp_pool_statics_armed) {
        zend_register_resource(NULL, oxphp_pool_statics_le);
    }
}

/* Defined by the oxphp binary; NULL under a bare `php` CLI, for the reason
 * given at the oxphp_shared_* declarations. */
extern void oxphp_opcache_restart_adopt(void) __attribute__((weak));

/* Whether a pool call starts only from what an OPcache restart keeps: `fn`, what
 * it runs first, is code opcache.preload loaded, and its scope and the class it
 * is called on, as static, outlive a restart. The thread running it then need
 * not hold restarts for it. What the call goes on to reach is this thread's
 * own, built in or preloaded: oxphp_pool_invoke() checks what it can follow, and
 * Shared\Pool's documentation asks the same of the rest. A class outside the
 * shared memory counts: holding the restart for one would have each worker
 * that calls the callable of a worker that started without the cache hold it
 * in place of the worker it replaced. A trampoline for __call() or
 * __callStatic() carries no flag, and counts as code a restart drops. */
static bool oxphp_pool_call_preloaded(const zend_function *fn,
                                      const zend_class_entry *called_scope) {
    return fn->type == ZEND_USER_FUNCTION && (fn->common.fn_flags & ZEND_ACC_PRELOADED)
        && oxphp_class_outlives_restart(fn->common.scope)
        && oxphp_class_outlives_restart(called_scope);
}

/* Run the factory or $destroy the pool stores. Returns NULL once it has run,
 * or the message saying why this thread does not run it, which the caller
 * throws or reports. An acquire can run it on a thread that never ran its
 * script, a task's, or another worker thread's when the pool is shared. */
static zend_string *oxphp_pool_invoke(const oxphp_pool_fcc_t *heap,
                                      zval *retval, uint32_t argc, zval *argv) {
    bool elsewhere = zend_mm_get_heap() != heap->home;
    zend_string *missing = elsewhere && heap->rebuilt_from
        ? oxphp_pool_rebuilt_missing_here(heap)
        : oxphp_pool_callable_missing_here(&heap->fcc, !elsewhere);
    if (missing) {
        return missing;
    }
    if (elsewhere && heap->refused_elsewhere) {
        /* A string of this thread's: the stored one's count is not atomic. */
        return zend_string_init(
            ZSTR_VAL(heap->refused_elsewhere), ZSTR_LEN(heap->refused_elsewhere), 0);
    }
    const zend_function *runs = heap->rebuilt_from ? heap->rebuilt_from
        : heap->made_from ? heap->made_from : heap->fcc.function_handler;
    if (elsewhere && oxphp_opcache_restart_adopt
            && !oxphp_pool_call_preloaded(runs, heap->called_scope)) {
        /* What runs from here is in OPcache's shared memory or built in, and
         * the request open here holds OPcache restarts until it closes. A
         * call refused above ran nothing, so it holds none. */
        oxphp_opcache_restart_adopt();
    }
    oxphp_cover_map_ptr_last();
    if (elsewhere && heap->rebuilt_from) {
        oxphp_pool_note_foreign_statics(heap->rebuilt_from, heap->called_scope);
        oxphp_pool_call_elsewhere(heap, retval, argc, argv);
    } else if (elsewhere && heap->made_from) {
        oxphp_pool_note_foreign_statics(heap->made_from, heap->called_scope);
        zend_call_known_function((zend_function *)heap->made_from, NULL, heap->called_scope,
            retval, argc, argv, NULL);
    } else {
        if (elsewhere) {
            oxphp_pool_note_foreign_statics(heap->fcc.function_handler, heap->fcc.called_scope);
        }
        oxphp_pool_call_fcc(&heap->fcc, retval, argc, argv);
    }
    return NULL;
}

/* Invoke the factory with 0 args. On success, emalloc a fresh
 * zval and ZVAL_COPY the factory's return into it; the heap
 * pointer is written to `*out_slot_zv_heap`. The pool owns this
 * allocation from here on.
 *
 * Status codes:
 *   0  — OK, `*out_slot_zv_heap` populated (IS_OBJECT guaranteed).
 *  -1  — factory threw; EG(exception) set, nothing allocated.
 *  OXPHP_SHARED_INVOKE_BAILOUT — a bailout ended it, in the factory
 *        or around it; `*out_slot_zv_heap` is NULL.
 *  -2  — factory returned non-object. v1 requires objects so the
 *        release path can match via spl_object_id-style identity
 *        stored in the Shared\Pool\Handle wrapper's rust_data slot.
 *        Caller surfaces TypeException; nothing allocated. */
static int oxphp_pool_factory_invoke_unguarded(void *fcc_heap, void **out_slot_zv_heap) {
    if (!fcc_heap || !out_slot_zv_heap) return -1;
    *out_slot_zv_heap = NULL;

    oxphp_pool_fcc_t *heap = (oxphp_pool_fcc_t *)fcc_heap;

    zval ret_zv;
    ZVAL_UNDEF(&ret_zv);

    zend_string *refused = oxphp_pool_invoke(heap, &ret_zv, 0, NULL);
    if (refused) {
        zend_throw_error(NULL, "%s", ZSTR_VAL(refused));
        zend_string_release_ex(refused, 0);
        return -1;
    }

    if (EG(exception)) {
        zval_ptr_dtor(&ret_zv);
        return -1;
    }
    if (Z_TYPE(ret_zv) != IS_OBJECT) {
        zval_ptr_dtor(&ret_zv);
        return -2;
    }

    zval *slot_zv = emalloc(sizeof(zval));
    ZVAL_COPY(slot_zv, &ret_zv);
    zval_ptr_dtor(&ret_zv);
    *out_slot_zv_heap = (void *)slot_zv;
    return 0;
}

int oxphp_pool_factory_invoke(void *fcc_heap, void **out_slot_zv_heap) {
    int rc;
    OXPHP_SHARED_RUN_GUARDED(rc, oxphp_pool_factory_invoke_unguarded(
        fcc_heap, out_slot_zv_heap));
    if (rc == OXPHP_SHARED_INVOKE_BAILOUT && out_slot_zv_heap) {
        *out_slot_zv_heap = NULL;
    }
    return rc;
}

/* Invoke a 1-arg body: body($resource). The resource is the
 * pool's slot_zv, passed as the argument itself: the call copies it
 * into the body's frame and never writes to it, so the body gets its
 * own reference (Z_OBJ identity preserved) and a bailout leaves no
 * extra one held here.
 *
 * On success, ZVAL_COPY the return into `*user_out_zv`. On
 * throw, EG(exception) stays set and `user_out_zv` is untouched.
 *
 * Status codes:
 *   0  — OK, user_out_zv filled.
 *  -1  — body is not a valid callable.
 *  -2  — body threw; EG(exception) set.
 *  OXPHP_SHARED_INVOKE_BAILOUT — a bailout ended it, in the body or
 *        around it; user_out_zv untouched. */
static int oxphp_pool_body_invoke_unguarded(void *body_callable_zv,
                                            void *slot_zv_heap,
                                            void *user_out_zv)
{
    if (!body_callable_zv || !slot_zv_heap || !user_out_zv) return -1;
    zval *body = (zval *)body_callable_zv;
    zval *slot = (zval *)slot_zv_heap;
    zval *out = (zval *)user_out_zv;

    zend_fcall_info fci;
    zend_fcall_info_cache fcc;
    char *err = NULL;
    if (zend_fcall_info_init(body, 0, &fci, &fcc, NULL, &err) != SUCCESS) {
        if (err) efree(err);
        return -1;
    }
    if (err) efree(err);

    zval ret_zv;
    ZVAL_UNDEF(&ret_zv);

    zend_call_known_function(fcc.function_handler,
                              fcc.object,
                              fcc.called_scope,
                              &ret_zv,
                              1, slot, NULL);

    if (EG(exception)) {
        zval_ptr_dtor(&ret_zv);
        return -2;
    }

    ZVAL_COPY(out, &ret_zv);
    zval_ptr_dtor(&ret_zv);
    return 0;
}

int oxphp_pool_body_invoke(void *body_callable_zv,
                            void *slot_zv_heap,
                            void *user_out_zv)
{
    int rc;
    OXPHP_SHARED_RUN_GUARDED(rc, oxphp_pool_body_invoke_unguarded(
        body_callable_zv, slot_zv_heap, user_out_zv));
    return rc;
}

/* ZVAL_COPY a heap slot-zval into a user out-zval. Used by
 * pool_acquire (hand resource to user) and by Handle::get()
 * (read-only accessor — pool retains ownership). */
void oxphp_pool_slot_to_user(void *slot_zv_heap, void *user_out_zv) {
    if (!slot_zv_heap || !user_out_zv) return;
    zval *slot = (zval *)slot_zv_heap;
    zval *out = (zval *)user_out_zv;
    ZVAL_COPY(out, slot);
}

/* zval_ptr_dtor + efree on a slot-zval heap allocation. Same
 * caveat as oxphp_pool_fcc_free_guarded: only the request that allocated it
 * may free it. */
void oxphp_pool_slot_free(void *slot_zv_heap) {
    if (!slot_zv_heap) return;
    zval *slot = (zval *)slot_zv_heap;
    zval_ptr_dtor(slot);
    efree(slot);
}

/* $destroy($resource), then slot teardown.
 *
 * Frees the slot into the calling thread's heap, so it must be called
 * by the request that allocated the slot — as oxphp_pool_slot_free —
 * and the caller makes sure it is.
 *
 *  - If `destroy_fcc_heap == NULL` (user opted out by passing
 *    `$destroy: null`), we skip invocation entirely.
 *  - If `EG(current_execute_data) == NULL` — the request's own
 *    teardown, or no PHP code running on the thread — we skip it
 *    too and say so: with no frame to return to, a throw from
 *    $destroy would end as a fatal error, or in a user exception
 *    handler run from inside the pool's teardown.
 *  - If $destroy runs out of memory, the exit the engine unwinds it with
 *    is left set, for the code that called into the pool to end with, and
 *    OXPHP_SHARED_INVOKE_BAILOUT says to stop: until a recovery the engine
 *    refuses to call the $destroy of the next slot.
 *  - If $destroy throws, its exception is dropped so that the caller
 *    can go on to the next slot. The message is handed to
 *    `oxphp_bridge_capture_fatal`, which only a failed async task reads
 *    back. A destructor that throws as the exception is released throws
 *    as one run at the frame's instruction does, and its exception is
 *    left set for the caller.
 *  - If an exception is already in flight — the pool's last
 *    reference went away while a throw or an exit() was on its way
 *    out of a function, a built-in one included, or a destructor threw
 *    as the slot before this one was freed — it is set aside while
 *    $destroy runs and put back after, as the engine does around a
 *    destructor. Left set, it would keep the engine from calling
 *    $destroy, and would be taken for $destroy's own and dropped in
 *    the middle of the unwinding.
 *
 * Frees `slot_zv_heap` (zval_ptr_dtor + efree) and returns
 * OXPHP_SHARED_INVOKE_SKIPPED when a $destroy was given and could not
 * be called: no PHP code was executing to call it from, or memory had
 * run out before. OXPHP_SHARED_INVOKE_BAILOUT when it ran out here, 0
 * otherwise — never another failure of $destroy — unless a bailout ends
 * it, which oxphp_pool_destroy_invoke_guarded() holds back. */
static int oxphp_pool_destroy_invoke_unguarded(void *destroy_fcc_heap, void *slot_zv_heap) {
    if (!slot_zv_heap) return 0;
    zval *slot = (zval *)slot_zv_heap;
    /* From then on the engine refuses every call, and the refusal is a fatal
     * error of its own here, which would leave the slot unfreed and cut short
     * the unwinding that let go of the pool.
     * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_execute_API.c
     *       zend_call_function(), zend_call_known_function() */
    const bool out_of_memory = ZEND_HAS_OOM();
    int skipped = destroy_fcc_heap && (out_of_memory || !EG(current_execute_data));

    if (destroy_fcc_heap && !skipped) {
        oxphp_pool_fcc_t *heap = (oxphp_pool_fcc_t *)destroy_fcc_heap;

        /* An exception set on entry is not $destroy's: it was in flight
         * already — the caller's, or one a destructor threw as the slot
         * before this one was freed. Set aside step for step as
         * zend_objects_destroy_object() sets one aside around a destructor:
         * a frame of PHP code is pointed back at the instruction it was
         * running, so that it reads as running it while $destroy does and a
         * throw out of $destroy is recorded against it (an internal
         * function's frame gets the same write, as the engine gives it
         * there), and the exception is out of EG(exception) for the call. A
         * bailout before it is put back leaves it set aside, as the engine
         * leaves the one it set aside around a destructor. */
        zend_execute_data *frame = EG(current_execute_data);
        bool user_frame = frame->func && ZEND_USER_CODE(frame->func->common.type);
        zend_object *pending = EG(exception);
        /* The instruction the frame is running: the one its handler saved
         * before letting go of the pool, or, with an exception in flight, the
         * one recorded as having thrown. The VM gives an internal function's
         * frame no instruction of its own, so there is nothing to read there. */
        const zend_op *frame_opline = user_frame ? frame->opline : NULL;
        if (pending) {
            if (user_frame) {
                zend_rethrow_exception(frame);
            }
            frame_opline = EG(opline_before_exception);
            frame->opline = frame_opline;
            EG(exception) = NULL;
        }

        zval args[1];
        ZVAL_COPY(&args[0], slot);

        zval ret_zv;
        ZVAL_UNDEF(&ret_zv);

        /* Refused on this thread: handled the way a throw from it is. */
        zend_string *refused = oxphp_pool_invoke(heap, &ret_zv, 1, args);
        if (refused) {
            oxphp_bridge_capture_fatal(ZSTR_VAL(refused), ZSTR_LEN(refused));
            zend_string_release_ex(refused, 0);
        }

        zval_ptr_dtor(&args[0]);

        if (EG(exception) && !(ZEND_HAS_OOM() && oxphp_is_exit(EG(exception)))) {
            zend_object *ex = EG(exception);
            zend_class_entry *ce = ex->ce;
            zval rv;
            zval *msg_zv = zend_read_property(
                ce, ex, "message", sizeof("message") - 1, 1, &rv);
            if (msg_zv && Z_TYPE_P(msg_zv) == IS_STRING) {
                oxphp_bridge_capture_fatal(
                    Z_STRVAL_P(msg_zv), Z_STRLEN_P(msg_zv));
            }
            /* Dropped as a catch with no variable drops what it caught: out
             * of EG(exception), the frame back on its instruction, then
             * released, so that a destructor throwing there throws at that
             * instruction. zend_clear_exception() (PHP 8.4.27, 8.5.12)
             * releases with the frame still at HANDLE_EXCEPTION, and then
             * points it at EG(opline_before_exception): the destructor's
             * throw, if one threw. */
            EG(exception) = NULL;
            if (frame_opline) {
                frame->opline = frame_opline;
            }
            OBJ_RELEASE(ex);
        }

        /* Put back once $destroy's own is dropped. An exception set here was
         * thrown by a destructor the release above ran, and the one set
         * aside is chained to it, as the engine chains it to one a destructor
         * throws; or it is the exit $destroy ran out of memory with, which
         * takes its place. What is released below — $destroy's return value, then the
         * slot — is released with an exception set again, and the engine
         * guards any destructor that runs there from it itself. */
        if (pending) {
            frame->opline = EG(exception_op);
            EG(opline_before_exception) = frame_opline;
            if (EG(exception)) {
                zend_exception_set_previous(EG(exception), pending);
            } else {
                EG(exception) = pending;
            }
        }

        zval_ptr_dtor(&ret_zv);
    }

    zval_ptr_dtor(slot);
    efree(slot);
    /* Asked last, and not of EG(exception): the slot's own destructor can run
     * out of memory too, and code under $destroy can drop the exit it raises. */
    if (!out_of_memory && ZEND_HAS_OOM()) {
        return OXPHP_SHARED_INVOKE_BAILOUT;
    }
    return skipped ? OXPHP_SHARED_INVOKE_SKIPPED : 0;
}

/* For a caller inside a plugin handler (Shared\Pool::evict), the
 * thread_idle event (the idle-timeout eviction) or the teardown of a pool
 * (its last reference let go of on the thread that parked the slots).
 * Returns
 * OXPHP_SHARED_INVOKE_BAILOUT when a bailout ended $destroy or freeing
 * the slot, or one was already waiting to be raised again, and when either
 * ran out of memory with no bailout. The slot is not freed after a bailout.
 * The bailout may have come from freeing it. Or it may have come from
 * releasing what $destroy returned, and then freeing the slot could run a
 * destructor, while no userland may run before the bailout is raised again. */
int oxphp_pool_destroy_invoke_guarded(void *destroy_fcc_heap, void *slot_zv_heap) {
    int rc;
    OXPHP_SHARED_RUN_GUARDED(rc, oxphp_pool_destroy_invoke_unguarded(
        destroy_fcc_heap, slot_zv_heap));
    return rc;
}

/* The fiber sleep oxphp_usleep() parks in, for Shared\Pool::acquire's wait.
 * A request the server ends while it is parked there — a worker retiring,
 * a drain once its deadline passes, a streaming request on any drain — is
 * resumed only to be ended, and the sleep ends it uncatchably from inside
 * its own frame, by zend_bailout(). Called bare, that longjmp would cross
 * the acquire's Rust frames, and the waiter count the acquire raised for the
 * park would stay raised until the thread exits. So it runs guarded
 * like the helpers above. What runs while it is parked runs on other fibers,
 * each under a bailout of its own (below). On this fiber userland runs in it
 * only once the request is being ended: an output handler the error message
 * is written through ahead of the bailout, which lands in the same catch.
 *
 * zend_try across the park is sound: a fiber switch saves and restores
 * EG(bailout) with the rest of the VM state (zend_fiber_switch_context), so
 * the request running while this one is parked bails out to its own catch,
 * and this catch is back in force once this fiber runs again. */
int oxphp_pool_park_guarded(uint64_t duration_us) {
    if (sapi_fiber_sleep == NULL) {
        return 0;
    }
    int rc;
    OXPHP_SHARED_RUN_GUARDED(rc, sapi_fiber_sleep(duration_us));
    return rc;
}

/* The SAPI's OXPHP_FIBER_UNWIND (oxphp_fiber.h), which the bridge does not
 * include. */
#define OXPHP_BRIDGE_FIBER_UNWIND (-9)

/* The await and the yield, the two suspend points Rust calls into directly:
 * what ends a request parked in one — a drain, a worker retiring — is an
 * uncatchable bailout from inside the suspend point, with Rust frames under it.
 * Guarded as the sleep above is, and for the same reasons; to the Rust caller
 * the held-back bailout reads as OXPHP_FIBER_UNWIND, which every caller
 * answers by returning to PHP without an error of its own, and the dispatch
 * stub it returns to raises the bailout again. */
int oxphp_bridge_fiber_await(int64_t promise_id, double timeout, void *retval) {
    if (sapi_fiber_await == NULL) {
        return 1; /* not in fiber — caller should do blocking await */
    }
    int rc;
    OXPHP_SHARED_RUN_GUARDED(rc, sapi_fiber_await(promise_id, timeout, retval));
    return rc == OXPHP_SHARED_INVOKE_BAILOUT ? OXPHP_BRIDGE_FIBER_UNWIND : rc;
}

int oxphp_bridge_fiber_yield(void) {
    if (sapi_fiber_yield == NULL) {
        return 0; /* not in fiber — caller should fall back to blocking */
    }
    int rc;
    OXPHP_SHARED_RUN_GUARDED(rc, sapi_fiber_yield());
    return rc == OXPHP_SHARED_INVOKE_BAILOUT ? OXPHP_BRIDGE_FIBER_UNWIND : rc;
}

/* ─── Shared\Pool\Handle rust_data wrapper helpers ──────────────
 * Handle's storage struct (Rust `#[repr(C)] PoolHandleStorage`):
 *   u64    pool_id       @ offset 0
 *   u64    owner_tid     @ offset 8
 *   void * slot_zv_heap  @ offset 16
 * Total: 24 bytes on LP64.
 *
 * The Rust side registers `OxPHP\Shared\Pool\Handle` via
 * `register_class` + `with_storage(PoolHandleStorage::default)` —
 * the storage_factory zero-inits the slot when object_init_ex
 * runs, so a Handle before alloc-fill has pool_id=0 and
 * slot_zv_heap=NULL. We treat NULL slot as "cleared" to make
 * the release / auto-release paths idempotent.
 */

static zend_class_entry *oxphp_pool_handle_ce_lookup(void) {
    zend_string *cname = zend_string_init(
        "OxPHP\\Shared\\Pool\\Handle",
        sizeof("OxPHP\\Shared\\Pool\\Handle") - 1,
        0);
    zend_class_entry *ce = zend_lookup_class_ex(cname, NULL, 0);
    zend_string_release(cname);
    return ce;
}

/* Allocate a new Handle object into out_zv and populate its
 * storage. Returns 0 on success, -1 if the class is not
 * registered or object_init_ex fails. */
int oxphp_shared_pool_handle_alloc(void *out_zv,
                                    uint64_t pool_id,
                                    uint64_t owner_tid,
                                    void *slot_zv_heap) {
    if (!out_zv) return -1;
    zval *out = (zval *)out_zv;

    zend_class_entry *ce = oxphp_pool_handle_ce_lookup();
    if (!ce) return -1;
    if (object_init_ex(out, ce) != SUCCESS) return -1;

    oxphp_custom_object *intern = OXPHP_OBJ(Z_OBJ_P(out));
    if (!intern || !intern->rust_data) {
        zval_ptr_dtor(out);
        return -1;
    }
    unsigned char *storage = (unsigned char *)intern->rust_data;
    memcpy(storage,       &pool_id,       sizeof(uint64_t));
    memcpy(storage + 8,   &owner_tid,     sizeof(uint64_t));
    memcpy(storage + 16,  &slot_zv_heap,  sizeof(void *));
    return 0;
}

/* ─── Shared\Map\KeyCursor rust_data wrapper helper ─────────────
 * KeyCursor's storage struct (Rust `#[repr(C)] KeyCursorStorage`):
 *   void * state  @ offset 0   (Box::into_raw(Box<KeyCursorState>))
 * The storage_factory zero-inits the slot (state = NULL) when
 * object_init_ex runs; this helper stamps the real state pointer. */
static zend_class_entry *oxphp_map_cursor_ce_lookup(void) {
    zend_string *cname = zend_string_init(
        "OxPHP\\Shared\\Map\\KeyCursor",
        sizeof("OxPHP\\Shared\\Map\\KeyCursor") - 1,
        0);
    zend_class_entry *ce = zend_lookup_class_ex(cname, NULL, 0);
    zend_string_release(cname);
    return ce;
}

/* Construct a KeyCursor into out_zv and stamp state_ptr into its
 * rust_data slot (offset 0). Returns 0 on success, -1 if the class is
 * not registered or object_init_ex fails (caller reclaims the box). */
int oxphp_shared_map_cursor_alloc(void *out_zv, void *state_ptr) {
    if (!out_zv) return -1;
    zval *out = (zval *)out_zv;

    zend_class_entry *ce = oxphp_map_cursor_ce_lookup();
    if (!ce) return -1;
    if (object_init_ex(out, ce) != SUCCESS) return -1;

    oxphp_custom_object *intern = OXPHP_OBJ(Z_OBJ_P(out));
    if (!intern || !intern->rust_data) {
        zval_ptr_dtor(out);
        return -1;
    }
    memcpy(intern->rust_data, &state_ptr, sizeof(void *));
    return 0;
}

/* ═══════════════════════════════════════════════════════════
 *  Generic PHP object construction helpers
 *  See oxphp_bridge.h for the contract. Used by Rust handlers
 *  for value-typed return classes (RecvResult / SendResult).
 * ═══════════════════════════════════════════════════════════ */

int oxphp_bridge_make_object(void *out, const char *cls_fqn, size_t cls_len) {
    if (!out || !cls_fqn || cls_len == 0) return -1;
    zend_string *name = zend_string_init(cls_fqn, cls_len, 0);
    zend_class_entry *ce = zend_lookup_class(name);
    zend_string_release(name);
    if (!ce) return -1;
    if (object_init_ex((zval *)out, ce) != SUCCESS) return -1;
    return 0;
}

int oxphp_bridge_object_set_property_long(void *obj,
                                          const char *name,
                                          size_t name_len,
                                          long val) {
    if (!obj) return -1;
    zval *z = (zval *)obj;
    if (Z_TYPE_P(z) != IS_OBJECT) return -1;
    zend_update_property_long(Z_OBJCE_P(z), Z_OBJ_P(z), name, name_len, (zend_long)val);
    return 0;
}

int oxphp_bridge_object_set_property_zval(void *obj,
                                          const char *name,
                                          size_t name_len,
                                          void *src) {
    if (!obj || !src) return -1;
    zval *z = (zval *)obj;
    if (Z_TYPE_P(z) != IS_OBJECT) return -1;
    zend_update_property(Z_OBJCE_P(z), Z_OBJ_P(z), name, name_len, (zval *)src);
    return 0;
}

int oxphp_bridge_get_enum_case(void *out,
                               const char *cls_fqn,
                               size_t cls_len,
                               const char *case_name,
                               size_t case_len) {
    if (!out || !cls_fqn || cls_len == 0 || !case_name || case_len == 0) return -1;
    zend_string *cname = zend_string_init(cls_fqn, cls_len, 0);
    zend_class_entry *ce = zend_lookup_class(cname);
    zend_string_release(cname);
    if (!ce) return -1;
    zend_string *case_str = zend_string_init(case_name, case_len, 0);
    zend_object *case_obj = zend_enum_get_case(ce, case_str);
    zend_string_release(case_str);
    if (!case_obj) return -1;
    /* Enum cases are process-global singletons; bump refcount so the
     * caller's zval owns one strong reference (zval_ptr_dtor will balance). */
    GC_ADDREF(case_obj);
    ZVAL_OBJ((zval *)out, case_obj);
    return 0;
}

int oxphp_bridge_wrap_result_ok_inplace(void *retval,
                                        const char *cls_fqn,
                                        size_t cls_len,
                                        const char *value_prop,
                                        size_t value_prop_len,
                                        const char *status_prop,
                                        size_t status_prop_len,
                                        long status_val) {
    if (!retval || !cls_fqn || cls_len == 0) return -1;

    zend_string *name = zend_string_init(cls_fqn, cls_len, 0);
    zend_class_entry *ce = zend_lookup_class(name);
    zend_string_release(name);
    if (!ce) return -1;

    zval *rv = (zval *)retval;

    /* Snapshot the payload WITHOUT touching its refcount — `tmp` and `rv`
     * briefly alias the same value. */
    zval tmp;
    ZVAL_COPY_VALUE(&tmp, rv);

    /* Overwrite rv with a fresh result object. object_init_ex writes into
     * rv, so the payload now lives only in `tmp`. */
    if (object_init_ex(rv, ce) != SUCCESS) {
        ZVAL_COPY_VALUE(rv, &tmp); /* restore; caller still owns the payload */
        return -1;
    }

    /* value_prop = payload. zend_update_property does ZVAL_DEREF + ZVAL_COPY
     * (refcount++ on the payload). */
    zend_update_property(ce, Z_OBJ_P(rv), value_prop, value_prop_len, &tmp);

    /* Balance the reference we moved out of rv: the property now holds its
     * own ref, so drop ours. Net payload refcount is unchanged across the
     * whole call. */
    zval_ptr_dtor(&tmp);

    zend_update_property_long(ce, Z_OBJ_P(rv), status_prop, status_prop_len,
                              (zend_long)status_val);
    return 0;
}

/* ═══════════════════════════════════════════════════════════
 *  libc wait interposition (RUNTIME_HOOKS categories "net" and "curl")
 *
 *  poll() is defined here with default visibility. This library is listed ahead
 *  of libc, so the dynamic linker binds every poll() resolved through the
 *  global scope — libphp's, and libcurl's unless a shared ext/curl was loaded
 *  with RTLD_DEEPBIND, which the SAPI checks for — to this definition; libc's own
 *  is reached through RTLD_NEXT. Only a poll() that libphp or libcurl issues and that is
 *  meant to wait — a timeout other than zero, an infinite one included — from
 *  inside a fiber, is acted on, and the decision costs two NULL tests, a range
 *  check over the executable segments of one or two shared objects, and the
 *  fiber lookup. Everything else goes straight through.
 * ═══════════════════════════════════════════════════════════ */

#if defined(__linux__)

#define OXPHP_NET_MAX_RANGES 8

typedef struct { uintptr_t lo, hi; } net_range;

static net_range net_libphp_ranges[OXPHP_NET_MAX_RANGES];
static size_t net_libphp_range_count = 0;
static net_range net_curl_ranges[OXPHP_NET_MAX_RANGES];
static size_t net_curl_range_count = 0;

/* Written once from the PHP extension's MINIT, before any worker thread exists,
 * and only read afterwards. */
static oxphp_net_park_fn_t net_park_fn = NULL;
static oxphp_net_park_fn_t curl_park_fn = NULL;

typedef int (*net_poll_fn_t)(struct pollfd *, nfds_t, int);
static net_poll_fn_t net_real_poll = NULL;

struct net_scan {
    uintptr_t anchor;
    net_range *ranges;
    size_t *count;
    int visited;
    bool found;
    bool in_main_exe;
};

/* dl_iterate_phdr() callback: find the object whose loadable segments contain
 * the anchor, and keep the executable ones — a return address always lands in
 * code. Stops the walk at that object. */
static int net_scan_object(struct dl_phdr_info *info, size_t size, void *data)
{
    (void) size;
    struct net_scan *scan = data;

    /* The first object walked is the main program on every libc this runs on. Its
     * name is not a reliable sign of that: glibc reports an empty string, musl
     * reports argv[0]. */
    bool is_main = scan->visited++ == 0;

    bool contains = false;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD) continue;
        uintptr_t lo = info->dlpi_addr + ph->p_vaddr;
        if (scan->anchor >= lo && scan->anchor < lo + ph->p_memsz) {
            contains = true;
            break;
        }
    }
    if (!contains) return 0;

    scan->found = true;
    if (is_main) {
        scan->in_main_exe = true;
        return 1;
    }
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_X)) continue;
        if (*scan->count == OXPHP_NET_MAX_RANGES) break;
        uintptr_t lo = info->dlpi_addr + ph->p_vaddr;
        scan->ranges[*scan->count].lo = lo;
        scan->ranges[*scan->count].hi = lo + ph->p_memsz;
        (*scan->count)++;
    }
    return 1;
}

/* Whether the poll() a caller in libphp is bound to is the one defined here. The
 * symbol is looked up through the global scope, in load order, so a libc that
 * comes ahead of this library — another link order, a preloaded library — would
 * leave every call going straight past it, and the category would be reported as
 * installed while doing nothing. */
static bool net_poll_is_ours(void)
{
    void *bound = dlsym(RTLD_DEFAULT, "poll");
    Dl_info self_info, bound_info;
    if (bound == NULL || dladdr((void *) oxphp_bridge_set_net_park_fn, &self_info) == 0
        || dladdr(bound, &bound_info) == 0) {
        return false;
    }
    return bound_info.dli_fbase == self_info.dli_fbase;
}

int oxphp_bridge_set_net_park_fn(oxphp_net_park_fn_t fn, const void *libphp_anchor)
{
    if (fn == NULL) {
        __atomic_store_n(&net_park_fn, NULL, __ATOMIC_RELAXED);
        return 0;
    }

    struct net_scan scan = { .anchor = (uintptr_t) libphp_anchor,
                             .ranges = net_libphp_ranges,
                             .count = &net_libphp_range_count };
    net_libphp_range_count = 0;
    dl_iterate_phdr(net_scan_object, &scan);
    if (scan.in_main_exe) {
        net_libphp_range_count = 0;
        return -3;
    }
    if (!scan.found || net_libphp_range_count == 0) {
        net_libphp_range_count = 0;
        return -1;
    }

    if (!net_poll_is_ours()) {
        net_libphp_range_count = 0;
        return -2;
    }

    __atomic_store_n(&net_park_fn, fn, __ATOMIC_RELAXED);
    return 0;
}

int oxphp_bridge_set_curl_park_fn(oxphp_net_park_fn_t fn, const void *libphp_anchor)
{
    if (fn == NULL) {
        __atomic_store_n(&curl_park_fn, NULL, __ATOMIC_RELAXED);
        return 0;
    }

    net_range libphp_ranges[OXPHP_NET_MAX_RANGES];
    size_t libphp_count = 0;
    struct net_scan php_scan = { .anchor = (uintptr_t) libphp_anchor,
                                 .ranges = libphp_ranges,
                                 .count = &libphp_count };
    dl_iterate_phdr(net_scan_object, &php_scan);
    if (php_scan.in_main_exe) return -3;

    /* Looked up rather than linked against: this library is not built with
     * libcurl, and a PHP without ext/curl has none to find. */
    void *curl_anchor = dlsym(RTLD_DEFAULT, "curl_easy_perform");
    if (curl_anchor == NULL) return -4;
    for (size_t i = 0; i < libphp_count; i++) {
        if ((uintptr_t) curl_anchor >= libphp_ranges[i].lo
            && (uintptr_t) curl_anchor < libphp_ranges[i].hi) {
            return -4;
        }
    }

    struct net_scan scan = { .anchor = (uintptr_t) curl_anchor,
                             .ranges = net_curl_ranges,
                             .count = &net_curl_range_count };
    net_curl_range_count = 0;
    dl_iterate_phdr(net_scan_object, &scan);
    if (!scan.found || scan.in_main_exe || net_curl_range_count == 0) {
        net_curl_range_count = 0;
        return -4;
    }

    if (!net_poll_is_ours()) {
        net_curl_range_count = 0;
        return -2;
    }

    __atomic_store_n(&curl_park_fn, fn, __ATOMIC_RELAXED);
    return 0;
}

/* Raised by the park callback for the length of a connect that is being torn down
 * outside any fiber — see oxphp_bridge_net_set_abort. Per thread: it describes what
 * this thread is in the middle of, and nothing else runs on it meanwhile. */
static __thread int net_abort_waits = 0;

void oxphp_bridge_net_set_abort(int on)
{
    net_abort_waits = on;
}

static inline bool net_called_from(const net_range *ranges, size_t count,
                                   const void *return_address)
{
    uintptr_t addr = (uintptr_t) return_address;
    for (size_t i = 0; i < count; i++) {
        if (addr >= ranges[i].lo && addr < ranges[i].hi) return true;
    }
    return false;
}

static int net_libc_poll(struct pollfd *fds, nfds_t nfds, int timeout)
{
    net_poll_fn_t real = __atomic_load_n(&net_real_poll, __ATOMIC_RELAXED);
    if (__builtin_expect(real == NULL, 0)) {
        real = (net_poll_fn_t) dlsym(RTLD_NEXT, "poll");
        if (real == NULL) {
            errno = ENOSYS;
            return -1;
        }
        __atomic_store_n(&net_real_poll, real, __ATOMIC_RELAXED);
    }
    return real(fds, nfds, timeout);
}

static int64_t net_monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* The wait handed to `park`, from the point where it is known to be one this
 * library acts on. `fail_cancelled` picks what a cancelled wait reads as to the
 * caller — see the two callers below. */
static int net_parked_poll(oxphp_net_park_fn_t park, struct pollfd *fds, nfds_t nfds,
                           int timeout, bool fail_cancelled)
{
    if (oxphp_bridge_current_fiber_id() == 0) {
        return net_libc_poll(fds, nfds, timeout);
    }

    /* Ready already: answered without suspending anything. */
    int rc = net_libc_poll(fds, nfds, 0);
    if (rc != 0) return rc;

    int64_t deadline_ns = timeout > 0 ? net_monotonic_ns() + (int64_t) timeout * 1000000 : -1;
    for (;;) {
        int left_ms = -1;
        if (deadline_ns >= 0) {
            int64_t left_ns = deadline_ns - net_monotonic_ns();
            if (left_ns <= 0) return 0;
            left_ms = (int) ((left_ns + 999999) / 1000000);
        }

        switch (park(fds, (unsigned long) nfds, left_ms)) {
        case OXPHP_NET_PARK_DECLINED:
            /* The caller waits the way it always did, for what is left. */
            return net_libc_poll(fds, nfds, left_ms);
        case OXPHP_NET_PARK_DEADLINE:
            return 0;
        case OXPHP_NET_PARK_CANCELLED:
            if (fail_cancelled) {
                errno = ENOMEM;
                return -1;
            }
            return 0;
        default:
            break;
        }

        /* Woken: the descriptor may have been drained by someone else in the
         * meantime, in which case this goes round again for the time that is left. */
        rc = net_libc_poll(fds, nfds, 0);
        if (rc != 0) return rc;
    }
}

int poll(struct pollfd *fds, nfds_t nfds, int timeout)
{
    oxphp_net_park_fn_t park = __atomic_load_n(&net_park_fn, __ATOMIC_RELAXED);
    oxphp_net_park_fn_t curl_park = __atomic_load_n(&curl_park_fn, __ATOMIC_RELAXED);
    if ((park == NULL && curl_park == NULL) || timeout == 0 || nfds == 0) {
        return net_libc_poll(fds, nfds, timeout);
    }

    const void *ra = __builtin_return_address(0);
    if (park != NULL && net_called_from(net_libphp_ranges, net_libphp_range_count, ra)) {
        /* A connect that was cancelled in the middle of its wait, while the fiber
         * was being torn down — which runs outside any fiber, so the fiber test
         * would send the next address's wait to the thread. Answered at once, as
         * the park would. */
        if (__builtin_expect(net_abort_waits, 0)) return 0;

        /* A cancelled wait reads, to libphp, as its own timeout: EINTR would be
         * retried by every loop that can reach this, and a different error would
         * be reported as a fault of the connection rather than the end of the
         * task. What the task sees is the exception the park callback has
         * already thrown. */
        return net_parked_poll(park, fds, nfds, timeout, false);
    }
    if (curl_park != NULL && net_called_from(net_curl_ranges, net_curl_range_count, ra)) {
        /* libcurl reads a timeout as one more turn of its transfer loop and waits
         * again, and retries EINTR; any other error ends the transfer
         * (CURLM_UNRECOVERABLE_POLL, which curl_exec() reports as
         * CURLE_BAD_FUNCTION_ARGUMENT). ENOMEM is one poll() itself can give.
         * SYNC: libcurl 8.23.0 lib/select.c Curl_poll(), lib/multi.c
         *       multi_posix_poll() */
        return net_parked_poll(curl_park, fds, nfds, timeout, true);
    }
    return net_libc_poll(fds, nfds, timeout);
}

#else /* !__linux__ */

/* The interposition relies on ELF symbol binding and dl_iterate_phdr(). */
int oxphp_bridge_set_net_park_fn(oxphp_net_park_fn_t fn, const void *libphp_anchor)
{
    (void) fn;
    (void) libphp_anchor;
    return -1;
}

int oxphp_bridge_set_curl_park_fn(oxphp_net_park_fn_t fn, const void *libphp_anchor)
{
    (void) fn;
    (void) libphp_anchor;
    return -1;
}

void oxphp_bridge_net_set_abort(int on)
{
    (void) on;
}

#endif /* __linux__ */
