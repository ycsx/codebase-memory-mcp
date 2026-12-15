/*
 * pass_complexity.c — Interprocedural complexity propagation (Tier B).
 *
 * Tier A (in the extraction walk) stamps each Function/Method node with local
 * structural metrics: complexity (cyclomatic), cognitive, loop_count, loop_depth.
 * This pass propagates loop_depth along CALLS edges to estimate a worst-case
 * *transitive* nested-loop degree: a function with a depth-1 loop that calls an
 * O(n) helper is effectively O(n^2). The estimate assumes calls may occur inside
 * loops (an upper bound) — it is a queryable bottleneck *candidate* signal, not a
 * proof (true big-O is undecidable; cf. SPEED / Loopus). Cycles are collapsed into
 * strongly connected components and all members are marked recursive.
 *
 * Writes two extra node properties: transitive_loop_depth, recursive.
 */
#include "foundation/constants.h"
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_internal.h"
#include "graph_buffer/graph_buffer.h"
#include "foundation/log.h"
#include "foundation/platform.h"
#include "foundation/compat.h"
#include "foundation/hash_table.h"
#include "yyjson/yyjson.h"
#include <limits.h>

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdbool.h>

/* Int → string for structured logging (thread-safe ring buffer). */
static const char *itoa_cx(int val) {
    enum { RING = 2, MASK = 1 };
    static CBM_TLS char bufs[RING][CBM_SZ_32];
    static CBM_TLS int idx = 0;
    int i = idx;
    idx = (idx + 1) & MASK;
    snprintf(bufs[i], sizeof(bufs[i]), "%d", val);
    return bufs[i];
}

/* The graph buffer's ids include edges and holes from previous incremental
 * runs. Keep traversal state only for live Function and Method nodes. */
typedef struct cx_vertex {
    cbm_gbuf_node_t *node;
    struct cx_vertex *parent;
    const cbm_gbuf_edge_t **edges;
    int edge_count;
    int next_edge;
    int order;
    int low;
    int depth; /* local until its component closes, then transitive */
    int best_exit;
    int old_depth;
    bool old_recursive;
    bool recursive;
    bool active;
} cx_vertex_t;

static void read_metrics(cx_vertex_t *v) {
    const char *props = v->node->properties_json ? v->node->properties_json : "{}";
    yyjson_doc *doc = yyjson_read(props, strlen(props), 0);
    yyjson_val *obj = yyjson_doc_get_root(doc);
    yyjson_val *depth = yyjson_obj_get(obj, "loop_depth");
    if (yyjson_is_uint(depth)) {
        uint64_t d = yyjson_get_uint(depth);
        v->depth = d > INT_MAX ? INT_MAX : (int)d;
    }
    v->recursive = yyjson_get_bool(yyjson_obj_get(obj, "self_recursive"));
    yyjson_val *prev = yyjson_obj_get(obj, "transitive_loop_depth");
    yyjson_val *rec = yyjson_obj_get(obj, "recursive");
    v->old_depth = yyjson_is_uint(prev) && yyjson_get_uint(prev) <= INT_MAX && yyjson_is_bool(rec)
                       ? (int)yyjson_get_uint(prev)
                       : -1;
    v->old_recursive = yyjson_get_bool(rec);
    yyjson_doc_free(doc);
}

/* Incremental runs may change a retained caller's depth. Replace only these
 * two keys, preserving nested values and avoiding duplicate JSON fields. */
static void write_metrics(const cx_vertex_t *v) {
    if (v->old_depth == v->depth && v->old_recursive == v->recursive) {
        return;
    }
    const char *props = v->node->properties_json ? v->node->properties_json : "{}";
    yyjson_doc *src = yyjson_read(props, strlen(props), 0);
    if (!yyjson_is_obj(yyjson_doc_get_root(src))) {
        yyjson_doc_free(src);
        return;
    }
    yyjson_mut_doc *doc = yyjson_doc_mut_copy(src, NULL);
    yyjson_mut_val *obj = yyjson_mut_doc_get_root(doc);
    if (obj) {
        yyjson_mut_obj_remove_key(obj, "transitive_loop_depth");
        yyjson_mut_obj_remove_key(obj, "recursive");
        if (yyjson_mut_obj_add_sint(doc, obj, "transitive_loop_depth", v->depth) &&
            yyjson_mut_obj_add_bool(doc, obj, "recursive", v->recursive)) {
            char *updated = yyjson_mut_write(doc, 0, NULL);
            if (updated) {
                free(v->node->properties_json);
                v->node->properties_json = updated;
            }
        }
    }
    yyjson_mut_doc_free(doc);
    yyjson_doc_free(src);
}

static int add_depth(int a, int b) {
    return a > INT_MAX - b ? INT_MAX : a + b;
}

/* Tarjan emits components in reverse topological order. For a recursive
 * component, count each member's local loops once, plus the deepest exit.
 * This bounds one non-repeating path through the component, regardless of
 * which worker registered the first function or which edge was seen first. */
static int finish_component(cx_vertex_t **pending, int end, const cx_vertex_t *root) {
    int start = end;
    int total = 0;
    int best_exit = 0;
    do {
        cx_vertex_t *v = pending[--start];
        total = add_depth(total, v->depth);
        if (v->best_exit > best_exit) {
            best_exit = v->best_exit;
        }
    } while (pending[start] != root);
    total = add_depth(total, best_exit);
    for (int i = start; i < end; i++) {
        cx_vertex_t *v = pending[i];
        v->depth = total;
        v->recursive = v->recursive || end - start > 1;
        v->active = false;
    }
    return start;
}

/* A tree edge propagates low links only while the child is still pending.
 * A completed child instead contributes its component's depth. */
static void accept_child(cx_vertex_t *v, const cx_vertex_t *child, bool tree_edge) {
    if (child->active) {
        int low = tree_edge ? child->low : child->order;
        if (low < v->low) {
            v->low = low;
        }
        if (child == v) {
            v->recursive = true;
        }
    } else if (child->depth > v->best_exit) {
        v->best_exit = child->depth;
    }
}

/* Iterative Tarjan DFS. Parent links replace the recursive C stack so long
 * acyclic chains do not lose their tail at an arbitrary depth limit. */
static void propagate_depths(const cbm_gbuf_t *gb, const CBMHashTable *index, cx_vertex_t *vertices,
                             cx_vertex_t **pending, int count) {
    int order = 0;
    int top = 0;
    for (int i = 0; i < count; i++) {
        cx_vertex_t *v = &vertices[i];
        if (v->order) {
            continue;
        }
        while (v) {
            if (!v->order) {
                v->order = ++order;
                v->low = v->order;
                v->active = true;
                pending[top++] = v;
                cbm_gbuf_find_edges_by_source_type(gb, v->node->id, "CALLS", &v->edges,
                                                   &v->edge_count);
            }
            if (v->next_edge < v->edge_count) {
                int64_t id = v->edges[v->next_edge++]->target_id;
                const cbm_gbuf_node_t *node = cbm_gbuf_find_by_id(gb, id);
                cx_vertex_t *child = node ? cbm_ht_get(index, node->qualified_name) : NULL;
                if (!child) {
                    continue;
                }
                if (!child->order) {
                    child->parent = v;
                    v = child;
                } else {
                    accept_child(v, child, false);
                }
                continue;
            }
            if (v->order == v->low) {
                top = finish_component(pending, top, v);
            }
            if (v->parent) {
                accept_child(v->parent, v, true);
            }
            v = v->parent;
        }
    }
}

void cbm_pipeline_pass_complexity(cbm_pipeline_ctx_t *ctx) {
    const cbm_gbuf_node_t **functions = NULL;
    const cbm_gbuf_node_t **methods = NULL;
    int nf = 0;
    int nm = 0;
    cbm_gbuf_find_by_label(ctx->gbuf, "Function", &functions, &nf);
    cbm_gbuf_find_by_label(ctx->gbuf, "Method", &methods, &nm);
    if (nf > INT_MAX - nm || nf + nm == 0) {
        return;
    }
    int count = nf + nm;
    cx_vertex_t *vertices = calloc((size_t)count, sizeof(*vertices));
    cx_vertex_t **pending = calloc((size_t)count, sizeof(*pending));
    CBMHashTable *index = cbm_ht_create((uint32_t)count);
    if (!vertices || !pending || !index) {
        goto cleanup;
    }
    for (int i = 0; i < count; i++) {
        const cbm_gbuf_node_t *n = i < nf ? functions[i] : methods[i - nf];
        if (!cbm_ht_set_checked(index, n->qualified_name, &vertices[i])) {
            goto cleanup;
        }
        vertices[i].node = (cbm_gbuf_node_t *)n;
        read_metrics(&vertices[i]);
    }
    propagate_depths(ctx->gbuf, index, vertices, pending, count);
    for (int i = 0; i < count; i++) {
        write_metrics(&vertices[i]);
    }
    cbm_log_info("pass.complexity", "functions", itoa_cx(count));
cleanup:
    cbm_ht_free(index);
    free(pending);
    free(vertices);
}
