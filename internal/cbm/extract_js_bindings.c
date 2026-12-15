/*
 * Resolve bare JS/TS calls against lexical bindings before the registry falls
 * back to a project-wide name. The unified walk supplies declaration and call
 * sites in source order. A handler may reference a later const, so decide only
 * after the walk. All source slices and indices expire at the end of this file.
 */
#include "extract_unified.h"
#include "foundation/constants.h"
#include "foundation/dyn_array.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    int parent;
    int function;
    uint32_t depth;
} js_scope_t;

typedef struct {
    const char *name;
    uint32_t length;
    int scope;
    bool local_value;
} js_binding_t;

typedef struct {
    int scope;
    int call;
} js_site_t;

struct cbm_js_bindings {
    CBM_DYN_ARRAY(js_scope_t) scopes;
    CBM_DYN_ARRAY(js_binding_t) names;
    CBM_DYN_ARRAY(js_site_t) sites;
    int current;
    bool failed;
};

cbm_js_bindings_t *cbm_js_bindings_new(CBMLanguage language) {
    if (language != CBM_LANG_JAVASCRIPT && language != CBM_LANG_TYPESCRIPT &&
        language != CBM_LANG_TSX) {
        return NULL;
    }
    cbm_js_bindings_t *js = calloc(1, sizeof(*js));
    if (js) {
        js->current = -1;
    }
    return js;
}

static void js_note_name(cbm_js_bindings_t *js, const CBMExtractCtx *ctx, TSNode name, int scope,
                         bool local_value) {
    if (scope < 0 || ts_node_is_null(name)) {
        return;
    }
    uint32_t start = ts_node_start_byte(name);
    uint32_t end = ts_node_end_byte(name);
    if (end <= start || end > (uint32_t)ctx->source_len) {
        return;
    }
    js_binding_t binding = {ctx->source + start, end - start, scope, local_value};
    int before = js->names.count;
    cbm_da_push(&js->names, binding);
    if (js->names.count == before) {
        js->failed = true;
    }
}

static bool js_callable_value(TSNode value) {
    while (!ts_node_is_null(value)) {
        const char *kind = ts_node_type(value);
        if (strcmp(kind, "parenthesized_expression") && strcmp(kind, "as_expression") &&
            strcmp(kind, "satisfies_expression") && strcmp(kind, "non_null_expression")) {
            return !strcmp(kind, "arrow_function") || !strcmp(kind, "function_expression") ||
                   !strcmp(kind, "function") || !strcmp(kind, "generator_function") ||
                   !strcmp(kind, "class");
        }
        value = ts_node_named_child(value, 0);
    }
    return false;
}

/* Strip parameter annotations, rest syntax and default initializers, leaving
 * the binding, without visiting the default expression or type identifiers. */
static TSNode js_pattern(TSNode node) {
    while (!ts_node_is_null(node)) {
        const char *kind = ts_node_type(node);
        if (!strcmp(kind, "required_parameter") || !strcmp(kind, "optional_parameter")) {
            node = ts_node_child_by_field_name(node, TS_FIELD("pattern"));
        } else if (!strcmp(kind, "assignment_pattern") ||
                   !strcmp(kind, "object_assignment_pattern")) {
            node = ts_node_child_by_field_name(node, TS_FIELD("left"));
        } else if (!strcmp(kind, "rest_pattern")) {
            node = ts_node_named_child(node, 0);
        } else {
            break;
        }
    }
    return node;
}

static void js_note_pattern(cbm_js_bindings_t *js, const CBMExtractCtx *ctx, TSNode pattern,
                            int scope, bool local_value) {
    pattern = js_pattern(pattern);
    if (scope < 0 || ts_node_is_null(pattern)) {
        return;
    }
    const char *kind = ts_node_type(pattern);
    if (!strcmp(kind, "identifier")) {
        js_note_name(js, ctx, pattern, scope, local_value);
        return;
    }
    bool array = !strcmp(kind, "array_pattern");
    if (!array && strcmp(kind, "object_pattern")) {
        return;
    }
    /* An array element (e.g. a useState setter) gets its name locally.
     * A destructured object property can name a real method on a hook. */
    TSTreeCursor cursor = ts_tree_cursor_new(pattern);
    if (ts_tree_cursor_goto_first_child(&cursor)) {
        do {
            TSNode child = js_pattern(ts_tree_cursor_current_node(&cursor));
            if (!ts_node_is_null(child) && !strcmp(ts_node_type(child), "pair_pattern")) {
                child = js_pattern(ts_node_child_by_field_name(child, TS_FIELD("value")));
            }
            if (!ts_node_is_null(child) &&
                (!strcmp(ts_node_type(child), "identifier") ||
                 !strcmp(ts_node_type(child), "shorthand_property_identifier_pattern"))) {
                js_note_name(js, ctx, child, scope, array);
            }
        } while (ts_tree_cursor_goto_next_sibling(&cursor));
    }
    ts_tree_cursor_delete(&cursor);
}

static void js_function_params(cbm_js_bindings_t *js, const CBMExtractCtx *ctx, TSNode node) {
    TSNode params = ts_node_child_by_field_name(node, TS_FIELD("parameters"));
    if (ts_node_is_null(params)) {
        js_note_pattern(js, ctx, ts_node_child_by_field_name(node, TS_FIELD("parameter")),
                        js->current, true);
        return;
    }
    TSTreeCursor cursor = ts_tree_cursor_new(params);
    if (ts_tree_cursor_goto_first_child(&cursor)) {
        do {
            TSNode param = ts_tree_cursor_current_node(&cursor);
            if (ts_node_is_named(param)) {
                js_note_pattern(js, ctx, param, js->current, true);
            }
        } while (ts_tree_cursor_goto_next_sibling(&cursor));
    }
    ts_tree_cursor_delete(&cursor);
}

static void js_declarations(cbm_js_bindings_t *js, const CBMExtractCtx *ctx, TSNode node,
                            int scope) {
    TSTreeCursor cursor = ts_tree_cursor_new(node);
    if (ts_tree_cursor_goto_first_child(&cursor)) {
        do {
            TSNode decl = ts_tree_cursor_current_node(&cursor);
            if (strcmp(ts_node_type(decl), "variable_declarator")) {
                continue;
            }
            TSNode name = ts_node_child_by_field_name(decl, TS_FIELD("name"));
            TSNode value = ts_node_child_by_field_name(decl, TS_FIELD("value"));
            js_note_pattern(js, ctx, name, scope,
                            !ts_node_is_null(value) && !js_callable_value(value));
        } while (ts_tree_cursor_goto_next_sibling(&cursor));
    }
    ts_tree_cursor_delete(&cursor);
}

void cbm_js_bindings_visit(cbm_js_bindings_t *js, const CBMExtractCtx *ctx, TSNode node,
                           uint32_t depth, int first_call) {
    if (js->failed || !ts_node_is_named(node)) {
        return;
    }
    while (js->current >= 0 && js->scopes.items[js->current].depth >= depth) {
        js->current = js->scopes.items[js->current].parent;
    }
    int parent = js->current;
    const char *kind = ts_node_type(node);
    bool declaration =
        !strcmp(kind, "function_declaration") || !strcmp(kind, "generator_function_declaration");
    bool function = declaration || !strcmp(kind, "function_expression") ||
                    !strcmp(kind, "arrow_function") || !strcmp(kind, "method_definition") ||
                    !strcmp(kind, "generator_function");
    if (declaration || !strcmp(kind, "class_declaration")) {
        js_note_name(js, ctx, ts_node_child_by_field_name(node, TS_FIELD("name")), parent, false);
    }
    if (function ||
        (parent >= 0 && (!strcmp(kind, "statement_block") || !strcmp(kind, "for_statement") ||
                         !strcmp(kind, "for_in_statement") || !strcmp(kind, "switch_body") ||
                         !strcmp(kind, "catch_clause")))) {
        int id = js->scopes.count;
        js_scope_t scope = {parent, function ? id : js->scopes.items[parent].function, depth};
        cbm_da_push(&js->scopes, scope);
        if (id == js->scopes.count) {
            js->failed = true;
            return;
        }
        js->current = id;
        if (function) {
            js_function_params(js, ctx, node);
            if (!declaration && strcmp(kind, "method_definition")) {
                js_note_name(js, ctx, ts_node_child_by_field_name(node, TS_FIELD("name")), id,
                             false);
            }
        } else if (!strcmp(kind, "catch_clause")) {
            js_note_pattern(js, ctx, ts_node_child_by_field_name(node, TS_FIELD("parameter")), id,
                            true);
        }
    } else if (parent >= 0) {
        if (!strcmp(kind, "lexical_declaration")) {
            js_declarations(js, ctx, node, parent);
        } else if (!strcmp(kind, "variable_declaration")) {
            js_declarations(js, ctx, node, js->scopes.items[parent].function);
        } else if (first_call < ctx->result->calls.count && !strcmp(kind, "call_expression")) {
            TSNode fn = ts_node_child_by_field_name(node, TS_FIELD("function"));
            if (!ts_node_is_null(fn) && !strcmp(ts_node_type(fn), "identifier")) {
                js_site_t site = {parent, first_call};
                cbm_da_push(&js->sites, site);
            }
        }
    }
}

static int js_binding_cmp(const void *a, const void *b) {
    const js_binding_t *lhs = a;
    const js_binding_t *rhs = b;
    if (lhs->scope != rhs->scope) {
        return lhs->scope < rhs->scope ? -1 : 1;
    }
    if (lhs->length != rhs->length) {
        return lhs->length < rhs->length ? -1 : 1;
    }
    return memcmp(lhs->name, rhs->name, lhs->length);
}

void cbm_js_bindings_finish(cbm_js_bindings_t *js, CBMFileResult *result) {
    if (!js) {
        return;
    }
    if (!js->failed && js->sites.count && js->names.count) {
        js_binding_t *names = js->names.items;
        qsort(names, (size_t)js->names.count, sizeof(*names), js_binding_cmp);
        /* Duplicate declarations in one scope must agree before suppressing
         * an edge. A real callable in that scope always wins. */
        int count = 0;
        for (int i = 0; i < js->names.count; i++) {
            if (count && js_binding_cmp(&names[count - 1], &names[i]) == 0) {
                names[count - 1].local_value &= names[i].local_value;
            } else {
                names[count++] = names[i];
            }
        }
        for (int i = 0; i < js->sites.count; i++) {
            js_site_t site = js->sites.items[i];
            CBMCall *call = &result->calls.items[site.call];
            if (!call->callee_name) {
                continue;
            }
            js_binding_t key = {call->callee_name, (uint32_t)strlen(call->callee_name), site.scope,
                                false};
            while (key.scope >= 0) {
                const js_binding_t *binding =
                    bsearch(&key, names, (size_t)count, sizeof(*names), js_binding_cmp);
                if (binding) {
                    call->callee_is_locally_bound = binding->local_value;
                    break;
                }
                key.scope = js->scopes.items[key.scope].parent;
            }
        }
    }
    cbm_da_free(&js->scopes);
    cbm_da_free(&js->names);
    cbm_da_free(&js->sites);
    free(js);
}
