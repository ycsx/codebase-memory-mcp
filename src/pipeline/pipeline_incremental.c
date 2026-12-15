/*
 * pipeline_incremental.c — Disk-based incremental re-indexing.
 *
 * Classify changes by mtime and size, load the old graph, replace changed
 * nodes in one batch and re-resolve affected files. Stage the new graph
 * and its metadata before publishing with the SQLite backup API.
 *
 * Called from pipeline.c when a DB with stored hashes already exists.
 */
#include "foundation/constants.h"

enum { INCR_RING_BUF = 4, INCR_RING_MASK = 3, INCR_TS_BUF = 24 };
#include "pipeline/pipeline.h"
#include "pipeline/artifact.h"
#include <stdio.h>
#include <time.h>
#include "pipeline/pipeline_internal.h"
#include "store/store.h"
#include "graph_buffer/graph_buffer.h"
#include "discover/discover.h"
#include "foundation/log.h"
#include "foundation/hash_table.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/platform.h"
#include "yyjson/yyjson.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <stdint.h>

static bool incremental_document_links_missing(cbm_store_t *store, const char *project) {
    cbm_node_t *documents = NULL;
    int count = 0;
    if (cbm_store_find_nodes_by_label(store, project, "Document", &documents, &count) !=
        CBM_STORE_OK) {
        return true;
    }
    bool missing = false;
    for (int i = 0; i < count && !missing; i++) {
        const char *properties = documents[i].properties_json;
        yyjson_doc *json = properties ? yyjson_read(properties, strlen(properties), 0) : NULL;
        yyjson_val *links =
            json ? yyjson_obj_get(yyjson_doc_get_root(json), "document_links") : NULL;
        missing = yyjson_get_int(yyjson_obj_get(links, "index_version")) != 1;
        const char *status = yyjson_get_str(yyjson_obj_get(links, "status"));
        const char *reason = yyjson_get_str(yyjson_obj_get(links, "reason"));
        if (status && strcmp(status, "limited") == 0 && reason &&
            (strcmp(reason, "read_failed") == 0 || strcmp(reason, "allocation_failed") == 0 ||
             strcmp(reason, "cancelled") == 0)) {
            missing = true;
        }
        yyjson_doc_free(json);
    }
    cbm_store_free_nodes(documents, count);
    return missing;
}

/* ── Constants ───────────────────────────────────────────────────── */

#define CBM_MS_PER_SEC 1000.0
#define CBM_NS_PER_MS 1000000.0

/* ── Timing helper (same as pipeline.c) ──────────────────────────── */

static double elapsed_ms(struct timespec start) {
    struct timespec now;
    cbm_clock_gettime(CLOCK_MONOTONIC, &now);
    double s = (double)(now.tv_sec - start.tv_sec);
    double ns = (double)(now.tv_nsec - start.tv_nsec);
    return (s * CBM_MS_PER_SEC) + (ns / CBM_NS_PER_MS);
}

/* itoa into static buffer — matches pipeline.c helper */
static const char *itoa_buf(int v) {
    static _Thread_local char buf[INCR_RING_BUF][INCR_TS_BUF];
    static _Thread_local int idx = 0;
    idx = (idx + SKIP_ONE) & INCR_RING_MASK;
    snprintf(buf[idx], sizeof(buf[idx]), "%d", v);
    return buf[idx];
}

static const char *incr_mode_name(int mode) {
    switch (mode) {
    case CBM_MODE_FULL:
        return "full";
    case CBM_MODE_MODERATE:
        return "moderate";
    case CBM_MODE_FAST:
        return "fast";
    default:
        return "unknown";
    }
}

/* ── File classification ─────────────────────────────────────────── */

/* Classify discovered files against stored hashes using mtime+size.
 * Returns a boolean array: changed[i] = true if files[i] needs re-parsing.
 * Caller must free the returned array. */
static bool *classify_files(cbm_file_info_t *files, int file_count, cbm_file_hash_t *stored,
                            int stored_count, int *out_changed, int *out_unchanged) {
    bool *changed = calloc((size_t)file_count, sizeof(bool));
    if (!changed) {
        return NULL;
    }

    int n_changed = 0;
    int n_unchanged = 0;

    /* Build lookup: rel_path -> stored hash */
    CBMHashTable *ht =
        cbm_ht_create(stored_count > 0 ? (size_t)stored_count * PAIR_LEN : CBM_SZ_64);
    if (!ht) {
        free(changed);
        return NULL;
    }
    for (int i = 0; i < stored_count; i++) {
        if (!cbm_ht_set_checked(ht, stored[i].rel_path, &stored[i])) {
            cbm_ht_free(ht);
            free(changed);
            return NULL;
        }
    }

    for (int i = 0; i < file_count; i++) {
        cbm_file_hash_t *h = cbm_ht_get(ht, files[i].rel_path);
        if (!h) {
            /* New file */
            changed[i] = true;
            n_changed++;
            continue;
        }

        cbm_file_stat_t st;
        if (cbm_stat_utf8(files[i].path, &st) != 0) {
            changed[i] = true;
            n_changed++;
            continue;
        }

        if (st.mtime_ns != h->mtime_ns || st.size != h->size) {
            changed[i] = true;
            n_changed++;
        } else {
            n_unchanged++;
        }
    }

    cbm_ht_free(ht);
    *out_changed = n_changed;
    *out_unchanged = n_unchanged;
    return changed;
}

static bool c_family(CBMLanguage lang) {
    return lang == CBM_LANG_C || lang == CBM_LANG_CPP || lang == CBM_LANG_OBJC ||
           lang == CBM_LANG_CUDA;
}

static void free_module_key(const char *key, void *value, void *ud) {
    (void)value;
    (void)ud;
    free((void *)key);
}

static bool record_c_module(CBMHashTable **modules, const char *project, const char *path) {
    if (!*modules) {
        *modules = cbm_ht_create(CBM_SZ_64);
        if (!*modules) {
            return false;
        }
    }
    char *qn = cbm_pipeline_fqn_module(project, path);
    if (!qn) {
        return false;
    }
    if (cbm_ht_has(*modules, qn)) {
        free(qn);
    } else if (!cbm_ht_set_checked(*modules, qn, qn)) {
        free(qn);
        return false;
    }
    return true;
}

/* foo.h and foo.c can contribute usages to the very same Module. Deleting
 * either owner removes the shared node and its edges. Reparse discovered
 * siblings as a unit, leaving excluded files and unrelated modules alone. */
static int include_changed_c_modules(const char *project, const cbm_file_info_t *files, int count,
                                     bool *changed, char **deleted, int deleted_count) {
    CBMHashTable *modules = NULL;
    int added = 0;
    for (int i = 0; i < deleted_count; i++) {
        if (c_family(cbm_language_for_filename(deleted[i])) &&
            !record_c_module(&modules, project, deleted[i])) {
            added = CBM_NOT_FOUND;
            goto cleanup;
        }
    }
    for (int i = 0; i < count; i++) {
        if (changed[i] && c_family(files[i].language) &&
            !record_c_module(&modules, project, files[i].rel_path)) {
            added = CBM_NOT_FOUND;
            goto cleanup;
        }
    }
    if (!modules) {
        return 0;
    }
    for (int i = 0; i < count; i++) {
        if (changed[i] || !c_family(files[i].language)) {
            continue;
        }
        char *qn = cbm_pipeline_fqn_module(project, files[i].rel_path);
        if (!qn) {
            added = CBM_NOT_FOUND;
            break;
        }
        if (cbm_ht_has(modules, qn)) {
            changed[i] = true;
            added++;
        }
        free(qn);
    }
cleanup:
    if (modules) {
        cbm_ht_foreach(modules, free_module_key, NULL);
        cbm_ht_free(modules);
    }
    return added;
}

/* Free a mode_skipped array allocated by find_deleted_files. */
static void free_mode_skipped(cbm_file_hash_t *ms, int count) {
    if (!ms) {
        return;
    }
    for (int i = 0; i < count; i++) {
        free((void *)ms[i].rel_path);
        free((void *)ms[i].sha256);
    }
    free(ms);
}

/* Classify stored files that are absent from current discovery. Returns the
 * count of truly-deleted files (or -1 if classification failed) and collects
 * mode-skipped files into out_mode_skipped (caller frees both).
 *
 * A stored file is classified as:
 *   - "deleted"      — `stat()` returns ENOENT or ENOTDIR. Its nodes will
 *                       be purged and its hash row dropped.
 *   - "mode-skipped" — `stat()` succeeds. The file exists on disk but the
 *                       current discovery pass didn't visit it (e.g. excluded
 *                       by FAST_SKIP_DIRS in fast/moderate mode). Its nodes
 *                       must be preserved AND its hash row must be carried
 *                       forward into the new DB so subsequent reindexes can
 *                       still see it as "known" rather than treating it as
 *                       new-or-deleted.
 *
 * Without this distinction, a fast-mode reindex after a full-mode index
 * would silently purge every file under `tools/`, `scripts/`, `bin/`,
 * `build/`, `docs/`, `__tests__/`, etc. — see task
 * claude-connectors/codebase-memory-index-repository-is-destructive-...
 * and the 2026-04-13 Skyline incident (packages/mcp/src/tools/ vanished
 * from a live graph mid-session).
 *
 * Mode-skipped hash preservation is the second half of the additive-merge
 * contract: dump_and_persist re-upserts these hash rows so the next reindex
 * can correctly detect a real on-disk deletion of a mode-skipped file (as
 * opposed to seeing it as "never existed" → noop → orphaned graph nodes).
 *
 * Fail-safe rules (preserve nodes on uncertainty):
 *   - repo_path NULL → log error and preserve everything (return 0
 *     deletions, empty mode_skipped). The caller contract is that
 *     repo_path is required; a NULL means a misconfigured pipeline,
 *     not a deletion signal.
 *   - snprintf truncation (combined path ≥ CBM_SZ_4K) → preserve. We can't
 *     reliably stat a truncated path. Treat as mode-skipped.
 *   - stat() errno != ENOENT/ENOTDIR (EACCES, EIO, ELOOP, transient NFS,
 *     etc.) → preserve. The file may exist; we just can't see it right now.
 *     Treat as mode-skipped.
 *
 * Note: we use stat() (not lstat()) on purpose. A symlink whose target was
 * deleted should be classified as deleted from the indexer's perspective
 * because the indexer follows symlinks during discovery — a stale symlink
 * has no source to parse. */
static int find_deleted_files(const char *repo_path, cbm_file_info_t *files, int file_count,
                              cbm_file_hash_t *stored, int stored_count, char ***out_deleted,
                              cbm_file_hash_t **out_mode_skipped, int *out_mode_skipped_count) {
    *out_deleted = NULL;
    *out_mode_skipped = NULL;
    *out_mode_skipped_count = 0;

    if (!repo_path) {
        /* Misconfigured pipeline. Preserve everything rather than risk
         * silently re-introducing the destructive overwrite this function
         * was rewritten to prevent. */
        cbm_log_error("incremental.err", "msg", "find_deleted_files_null_repo_path");
        return 0;
    }

    CBMHashTable *current = cbm_ht_create((size_t)file_count * PAIR_LEN);
    if (!current) {
        return CBM_NOT_FOUND;
    }
    for (int i = 0; i < file_count; i++) {
        if (!cbm_ht_set_checked(current, files[i].rel_path, &files[i])) {
            cbm_ht_free(current);
            return CBM_NOT_FOUND;
        }
    }

    int del_count = 0;
    int del_cap = CBM_SZ_64;
    char **deleted = malloc((size_t)del_cap * sizeof(char *));
    if (!deleted) {
        cbm_log_error("incremental.err", "msg", "find_deleted_files_oom");
        cbm_ht_free(current);
        return CBM_NOT_FOUND;
    }

    int ms_count = 0;
    int ms_cap = CBM_SZ_64;
    cbm_file_hash_t *mode_skipped = malloc((size_t)ms_cap * sizeof(cbm_file_hash_t));
    if (!mode_skipped) {
        cbm_log_error("incremental.err", "msg", "find_deleted_files_oom_ms");
        free(deleted);
        cbm_ht_free(current);
        return CBM_NOT_FOUND;
    }

    for (int i = 0; i < stored_count; i++) {
        if (cbm_ht_get(current, stored[i].rel_path)) {
            continue; /* still visited by current pass */
        }
        /* Not in current discovery — check if it's truly deleted or just
         * mode-skipped (excluded by FAST_SKIP_DIRS etc.). */
        bool preserve = false;
        char abs_path[CBM_SZ_4K];
        int n = snprintf(abs_path, sizeof(abs_path), "%s/%s", repo_path, stored[i].rel_path);
        if (n < 0 || n >= (int)sizeof(abs_path)) {
            /* Truncation or encoding error — can't reliably stat. Preserve. */
            cbm_log_warn("incremental.path_truncated", "rel_path", stored[i].rel_path);
            preserve = true;
        } else {
            cbm_file_stat_t st;
            errno = 0;
            if (cbm_stat_utf8(abs_path, &st) == 0) {
                /* File exists on disk — mode-skipped, not deleted. */
                preserve = true;
            } else if (errno != ENOENT && errno != ENOTDIR) {
                /* Transient or permission error — fail safe by preserving.
                 * EACCES, EIO, ELOOP, ENAMETOOLONG, etc. */
                cbm_log_warn("incremental.stat_uncertain", "rel_path", stored[i].rel_path, "errno",
                             itoa_buf(errno));
                preserve = true;
            }
        }

        if (preserve) {
            /* Carry forward the existing hash row so subsequent reindexes
             * can correctly classify this file. */
            if (ms_count >= ms_cap) {
                ms_cap *= PAIR_LEN;
                cbm_file_hash_t *tmp = realloc(mode_skipped, (size_t)ms_cap * sizeof(*tmp));
                if (!tmp) {
                    cbm_log_error("incremental.err", "msg", "find_deleted_files_realloc_oom_ms");
                    goto fail;
                }
                mode_skipped = tmp;
            }
            char *rp = strdup(stored[i].rel_path);
            char *sh = stored[i].sha256 ? strdup(stored[i].sha256) : NULL;
            if (!rp || (stored[i].sha256 && !sh)) {
                cbm_log_error("incremental.err", "msg", "find_deleted_files_strdup_oom", "rel_path",
                              stored[i].rel_path);
                free(rp);
                free(sh);
                goto fail;
            }
            mode_skipped[ms_count].project = NULL; /* unused by upsert API */
            mode_skipped[ms_count].rel_path = rp;
            mode_skipped[ms_count].sha256 = sh;
            mode_skipped[ms_count].mtime_ns = stored[i].mtime_ns;
            mode_skipped[ms_count].size = stored[i].size;
            ms_count++;
            continue;
        }

        /* File is truly gone — record for purge. */
        if (del_count >= del_cap) {
            del_cap *= PAIR_LEN;
            char **tmp = realloc(deleted, (size_t)del_cap * sizeof(char *));
            if (!tmp) {
                cbm_log_error("incremental.err", "msg", "find_deleted_files_realloc_oom");
                goto fail;
            }
            deleted = tmp;
        }
        deleted[del_count] = strdup(stored[i].rel_path);
        if (!deleted[del_count]) {
            goto fail;
        }
        del_count++;
    }

    cbm_ht_free(current);
    *out_deleted = deleted;
    *out_mode_skipped = mode_skipped;
    *out_mode_skipped_count = ms_count;
    return del_count;

fail:
    cbm_ht_free(current);
    for (int i = 0; i < del_count; i++) {
        free(deleted[i]);
    }
    free(deleted);
    free_mode_skipped(mode_skipped, ms_count);
    return CBM_NOT_FOUND;
}

/* ── Inbound cross-file edge preservation (incremental correctness) ──
 *
 * The purge step (cbm_gbuf_delete_by_file) removes a changed file's nodes,
 * and the cascade then drops every edge referencing them — INCLUDING inbound
 * edges whose source lives in an UNCHANGED file (e.g. StudyService.grade ->
 * SM2.review, or a Folder -> File containment edge). Because incremental only
 * re-parses the changed files, the resolution passes never regenerate those
 * inbound edges, so the graph silently loses cross-file CALLS / USAGE /
 * CONTAINS_FILE / INHERITS / ... edges on every edit and diverges from a
 * clean full reindex (which resolves every file).
 *
 * Fix: snapshot the inbound cross-file edges into changed files BEFORE the
 * purge, keyed by endpoint qualified_name (stable across re-parse), then
 * re-link them AFTER re-resolution + post-passes. Notes:
 *   - Only edges whose target is in a changed file and whose source is NOT
 *     are snapshotted; edges out of a changed file are regenerated when that
 *     file is re-resolved.
 *   - Edge types recomputed wholesale by post-passes (SIMILAR_TO,
 *     SEMANTICALLY_RELATED) are skipped — re-linking a stale snapshot could
 *     add edges a full reindex would not produce.
 *   - cbm_gbuf_insert_edge dedups, so re-linking an edge the resolver already
 *     recreated is a harmless no-op.
 *   - A target whose qualified_name no longer exists (symbol deleted or
 *     renamed by the edit) is dropped — matching full-reindex semantics. */

typedef struct {
    char *source_qn;
    char *target_qn;
    char *type;
    char *props;
} cbm_saved_edge_t;

typedef struct {
    cbm_gbuf_t *gbuf;
    CBMHashTable *changed_paths; /* rel_path -> non-NULL sentinel (membership set) */
    cbm_saved_edge_t *items;
    int count;
    int cap;
    bool failed;
} cbm_edge_capture_t;

/* Edge types that must NOT be re-linked from the pre-purge snapshot, because a
 * full reindex (re)computes them via a pass whose result can differ from the
 * snapshot — restoring a stale copy could leave wrong properties or even an
 * edge a full reindex would not produce:
 *   - SIMILAR_TO / SEMANTICALLY_RELATED: rebuilt wholesale by the incremental
 *     post-passes (similarity / semantic_edges) over a drifting corpus.
 *   - FILE_CHANGES_WITH (git-history coupling) and DATA_FLOWS (route data flow):
 *     produced only by full-pipeline post-passes (githistory / route_nodes)
 *     that do NOT run during incremental; they remain a known incremental
 *     limitation rather than something to restore stale.
 * Every other edge type IS safe to re-link, by one of two routes that both
 * match a full reindex: edges re-emitted by the per-file resolution passes that
 * run incrementally (CALLS, USAGE, DEFINES, DEFINES_METHOD, INHERITS,
 * IMPLEMENTS) and structural edges regenerated for changed files are
 * deduplicated on re-link. */
static bool incr_edge_type_is_recomputed(const char *type) {
    return type && (strcmp(type, "SIMILAR_TO") == 0 || strcmp(type, "SEMANTICALLY_RELATED") == 0 ||
                    strcmp(type, "FILE_CHANGES_WITH") == 0 || strcmp(type, "DATA_FLOWS") == 0);
}

/* cbm_gbuf_foreach_edge visitor: snapshot inbound cross-file edges into
 * changed files so they survive the purge and can be re-linked afterward. */
static void incr_capture_inbound_edge(const cbm_gbuf_edge_t *edge, void *userdata) {
    cbm_edge_capture_t *cap = (cbm_edge_capture_t *)userdata;
    if (cap->failed || incr_edge_type_is_recomputed(edge->type)) {
        return;
    }
    const cbm_gbuf_node_t *src = cbm_gbuf_find_by_id(cap->gbuf, edge->source_id);
    const cbm_gbuf_node_t *tgt = cbm_gbuf_find_by_id(cap->gbuf, edge->target_id);
    if (!src || !tgt || !src->qualified_name || !tgt->qualified_name || !src->file_path ||
        !tgt->file_path) {
        return;
    }
    /* Keep only edges that the purge would orphan permanently: target is in a
     * changed file (its node is deleted + re-created), source is NOT (its file
     * is never re-parsed, so the resolver won't regenerate the edge). */
    if (!cbm_ht_get(cap->changed_paths, tgt->file_path) ||
        cbm_ht_get(cap->changed_paths, src->file_path)) {
        return;
    }
    if (cap->count >= cap->cap) {
        int ncap = (cap->cap > 0) ? cap->cap * PAIR_LEN : CBM_SZ_64;
        cbm_saved_edge_t *tmp = realloc(cap->items, (size_t)ncap * sizeof(*tmp));
        if (!tmp) {
            cbm_log_warn("incremental.edge_snapshot_oom", "captured", itoa_buf(cap->count));
            cap->failed = true;
            return;
        }
        cap->items = tmp;
        cap->cap = ncap;
    }
    cbm_saved_edge_t *s = &cap->items[cap->count];
    s->source_qn = strdup(src->qualified_name);
    s->target_qn = strdup(tgt->qualified_name);
    s->type = strdup(edge->type);
    s->props = strdup(edge->properties_json ? edge->properties_json : "{}");
    if (!s->source_qn || !s->target_qn || !s->type || !s->props) {
        free(s->source_qn);
        free(s->target_qn);
        free(s->type);
        free(s->props);
        cap->failed = true;
        return;
    }
    cap->count++;
}

static bool is_stale_file_node(const cbm_gbuf_node_t *node, const void *paths) {
    return node->file_path && cbm_ht_has(paths, node->file_path);
}

/* The inbound snapshot and the purge share a file set. Add removed files
 * only after capturing, since their targets must not be re-linked. Fail
 * before changing the graph if we could not record the complete snapshot. */
static bool snapshot_and_purge(cbm_edge_capture_t *cap, cbm_file_info_t *changed, int changed_count,
                               char **deleted, int deleted_count) {
    struct timespec t;
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    CBMHashTable *paths = cbm_ht_create((uint32_t)changed_count + (uint32_t)deleted_count);
    if (!paths) {
        return false;
    }
    for (int i = 0; i < changed_count; i++) {
        if (!cbm_ht_set_checked(paths, changed[i].rel_path, &changed[i])) {
            cbm_ht_free(paths);
            return false;
        }
    }
    if (changed_count) {
        cap->changed_paths = paths;
        cbm_gbuf_foreach_edge(cap->gbuf, incr_capture_inbound_edge, cap);
        cap->changed_paths = NULL;
        if (cap->failed) {
            cbm_ht_free(paths);
            return false;
        }
    }
    cbm_log_info("incremental.edge_snapshot", "captured", itoa_buf(cap->count), "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t)));

    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    for (int i = 0; i < deleted_count; i++) {
        if (!cbm_ht_set_checked(paths, deleted[i], deleted[i])) {
            cbm_ht_free(paths);
            return false;
        }
    }
    int purged = cbm_gbuf_delete_nodes_if(cap->gbuf, is_stale_file_node, paths);
    cbm_ht_free(paths);
    cbm_log_info("incremental.purge", "nodes", itoa_buf(purged), "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t)));
    return purged >= 0;
}

/* Re-link snapshotted inbound edges to the freshly re-created target nodes.
 * Returns the number of edges re-linked. */
static int incr_restore_inbound_edges(cbm_gbuf_t *gbuf, cbm_edge_capture_t *cap) {
    int restored = 0;
    for (int i = 0; i < cap->count; i++) {
        cbm_saved_edge_t *s = &cap->items[i];
        const cbm_gbuf_node_t *src = cbm_gbuf_find_by_qn(gbuf, s->source_qn);
        const cbm_gbuf_node_t *tgt = cbm_gbuf_find_by_qn(gbuf, s->target_qn);
        if (src && tgt) {
            if (cbm_gbuf_insert_edge(gbuf, src->id, tgt->id, s->type, s->props) <= 0) {
                return CBM_NOT_FOUND;
            }
            restored++;
        }
    }
    return restored;
}

static void incr_free_edge_capture(cbm_edge_capture_t *cap) {
    for (int i = 0; i < cap->count; i++) {
        free(cap->items[i].source_qn);
        free(cap->items[i].target_qn);
        free(cap->items[i].type);
        free(cap->items[i].props);
    }
    free(cap->items);
    cap->items = NULL;
    cap->count = 0;
    cap->cap = 0;
}

/* ── Persist file hashes ─────────────────────────────────────────── */

/* Persist file hash rows for the current discovery and any mode-skipped
 * files preserved from the previous DB.
 *
 * Partial-failure policy: an `upsert` failure on any single row is logged
 * as a warning and the loop continues. We deliberately do NOT abort the
 * whole reindex on a single bad row — partial preservation is better than
 * total loss, and a transient failure on one file should not invalidate
 * the entire incremental update. The trade-off is that a silently-failed
 * row produces the same downstream effect as if the file were never
 * indexed at all (forced re-parse on the next run for current-files,
 * potential orphaned-node revival for mode_skipped). The warning surface
 * is the only signal that something went wrong. */
static bool persist_hashes(cbm_store_t *store, const char *project, cbm_file_info_t *files,
                           int file_count, const cbm_file_hash_t *mode_skipped,
                           int mode_skipped_count) {
    int current_failed = 0;
    int ms_failed = 0;

    /* Current discovery: re-stat to capture any mtime/size that changed
     * during the run, and write fresh hash rows for visited files. */
    for (int i = 0; i < file_count; i++) {
        cbm_file_stat_t st;
        if (cbm_stat_utf8(files[i].path, &st) != 0) {
            current_failed++;
            continue;
        }
        int rc =
            cbm_store_upsert_file_hash(store, project, files[i].rel_path, "", st.mtime_ns, st.size);
        if (rc != CBM_STORE_OK) {
            cbm_log_warn("incremental.persist_hash_failed", "scope", "current", "rel_path",
                         files[i].rel_path, "rc", itoa_buf(rc));
            current_failed++;
        }
    }

    /* Mode-skipped (preserved): re-upsert hash rows from the previous DB
     * so the next reindex can still classify these files correctly. Without
     * this, an orphaned-node bug emerges where:
     *   - full mode indexes everything
     *   - fast mode runs and drops mode-skipped hash rows
     *   - file is then deleted on disk
     *   - next reindex's stored hashes don't include the file → noop or
     *     can't detect the deletion → graph nodes for the deleted file
     *     remain forever (or until a destructive rebuild).
     *
     * A failure here is more serious than a current-files failure because
     * it can revive the orphaned-node bug for that specific file. Logged
     * with scope=mode_skipped so the warning is searchable. */
    if (mode_skipped) {
        for (int i = 0; i < mode_skipped_count; i++) {
            int rc =
                cbm_store_upsert_file_hash(store, project, mode_skipped[i].rel_path,
                                           mode_skipped[i].sha256 ? mode_skipped[i].sha256 : "",
                                           mode_skipped[i].mtime_ns, mode_skipped[i].size);
            if (rc != CBM_STORE_OK) {
                cbm_log_warn("incremental.persist_hash_failed", "scope", "mode_skipped", "rel_path",
                             mode_skipped[i].rel_path, "rc", itoa_buf(rc));
                ms_failed++;
            }
        }
    }

    if (current_failed > 0 || ms_failed > 0) {
        cbm_log_warn("incremental.persist_summary", "current_failed", itoa_buf(current_failed),
                     "mode_skipped_failed", itoa_buf(ms_failed));
    }
    return current_failed == 0 && ms_failed == 0;
}

/* ── Registry seed visitor ────────────────────────────────────────── */

/* Labels the full-index definition pass seeds into the registry
 * (pass_definitions.c — KEEP IN SYNC). Incremental re-resolution must see the
 * SAME symbol set, or it diverges from a clean full reindex: seeding extra
 * container nodes (File / Module / Folder / ...) lets a type usage like `Word`
 * resolve to the same-named Module node instead of the Class node. Only
 * callable / declared symbols belong in the registry. */
static bool incr_label_is_registry_symbol(const char *label) {
    /* Mirror pass_definitions.c / pass_parallel.c registry seeding EXACTLY:
     * callables + every type-like container (Class/Struct/Interface/Enum/Type/
     * Trait) + Variable/Field. Struct included so an incremental re-resolve seeds
     * the same struct type nodes a full reindex would. */
    return label && (strcmp(label, "Function") == 0 || strcmp(label, "Method") == 0 ||
                     cbm_label_is_type_like(label) || strcmp(label, "Variable") == 0 ||
                     strcmp(label, "Field") == 0);
}

/* Callback for cbm_gbuf_foreach_node: seed the registry with the existing
 * project's definition symbols so the resolver can match cross-file symbols
 * during incremental. Mirrors the full-index registry contents exactly so an
 * incremental re-resolve picks the same nodes a full reindex would. */
static void registry_visitor(const cbm_gbuf_node_t *node, void *userdata) {
    cbm_registry_t *r = (cbm_registry_t *)userdata;
    if (!incr_label_is_registry_symbol(node->label)) {
        return;
    }
    cbm_registry_add(r, node->name, node->qualified_name, node->label);
}

/* Run parallel or sequential extract+resolve for changed files. */
static int run_extract_resolve(cbm_pipeline_ctx_t *ctx, cbm_file_info_t *changed_files, int ci) {
    struct timespec t;

    /* Per-file LSP always runs (every mode). Cross-file LSP stays disabled in
     * incremental regardless (cbm_parallel_resolve is called with NULL
     * cross_registries below). */

#define MIN_FILES_FOR_PARALLEL_INCR 50
    int worker_count = cbm_default_worker_count(true);
    bool use_parallel = (worker_count > SKIP_ONE && ci > MIN_FILES_FOR_PARALLEL_INCR);

    /* As in full indexing, all sequential passes share one extraction per
     * file. The signature pass needs the cached calls and definitions. */
    CBMFileResult **cache = calloc((size_t)ci, sizeof(*cache));
    if (!cache && ci > 0) {
        return CBM_NOT_FOUND;
    }
    int rc = 0;
    if (use_parallel) {
        cbm_log_info("incremental.mode", "mode", "parallel", "workers", itoa_buf(worker_count),
                     "changed", itoa_buf(ci));

        _Atomic int64_t shared_ids;
        atomic_init(&shared_ids, cbm_gbuf_next_id(ctx->gbuf));

        cbm_clock_gettime(CLOCK_MONOTONIC, &t);
        rc = cbm_parallel_extract(ctx, changed_files, ci, cache, &shared_ids, worker_count);
        cbm_gbuf_set_next_id(ctx->gbuf, atomic_load(&shared_ids));
        cbm_log_info("pass.timing", "pass", "incr_extract", "elapsed_ms",
                     itoa_buf((int)elapsed_ms(t)));

        cbm_clock_gettime(CLOCK_MONOTONIC, &t);
        if (rc != 0) {
            goto cleanup;
        }
        rc = cbm_build_registry_from_cache(ctx, changed_files, ci, cache);
        if (rc != 0) {
            goto cleanup;
        }
        cbm_log_info("pass.timing", "pass", "incr_registry", "elapsed_ms",
                     itoa_buf((int)elapsed_ms(t)));

        /* Incremental skips cross-file LSP precondition build — it
         * would need all_defs from the full project, not just the
         * changed slice. Per-file LSP (run inside cbm_extract_file)
         * still fires; cross-file resolution is deferred to the
         * next full re-index. Pass NULL/0/NULL to make the fused
         * step in resolve_worker a no-op. */
        cbm_clock_gettime(CLOCK_MONOTONIC, &t);
        rc = cbm_parallel_resolve(ctx, changed_files, ci, cache, &shared_ids, worker_count, NULL, 0,
                                  NULL, NULL /* module_def_index */,
                                  NULL /* cross_registries — incremental skips Tier 2 prebuild */);
        cbm_gbuf_set_next_id(ctx->gbuf, atomic_load(&shared_ids));
        cbm_log_info("pass.timing", "pass", "incr_resolve", "elapsed_ms",
                     itoa_buf((int)elapsed_ms(t)));

        if (rc == 0) {
            cbm_pipeline_pass_fastapi_depends(ctx, changed_files, ci, cache);
        }
    } else {
        cbm_log_info("incremental.mode", "mode", "sequential", "changed", itoa_buf(ci));
        cbm_pipeline_set_pkgmap(cbm_pkgmap_build_from_repo(ctx->repo_path, changed_files, ci,
                                                           ctx->project_name, ctx->excluded_dirs,
                                                           ctx->excluded_count));
        ctx->result_cache = cache;
        if (cbm_pipeline_pass_definitions(ctx, changed_files, ci) != 0 ||
            cbm_pipeline_pass_calls(ctx, changed_files, ci) != 0 ||
            cbm_pipeline_pass_usages(ctx, changed_files, ci) != 0 ||
            cbm_pipeline_pass_semantic(ctx, changed_files, ci) != 0) {
            rc = CBM_NOT_FOUND;
        }
        ctx->result_cache = NULL;
    }
cleanup:
    if (cache) {
        for (int j = 0; j < ci; j++) {
            if (cache[j]) {
                cbm_free_result(cache[j]);
            }
        }
        free(cache);
    }
    cbm_pkgmap_free(cbm_pipeline_get_pkgmap());
    cbm_pipeline_set_pkgmap(NULL);
    return rc;
}

/* Run post-extraction passes (tests, decorator tags, configlink). */
static void run_postpasses(cbm_pipeline_ctx_t *ctx, cbm_file_info_t *changed_files, int ci,
                           const char *project) {
    struct timespec t;

    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    cbm_pipeline_pass_tests(ctx, changed_files, ci);
    cbm_log_info("pass.timing", "pass", "incr_tests", "elapsed_ms", itoa_buf((int)elapsed_ms(t)));

    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    cbm_pipeline_pass_decorator_tags(ctx->gbuf, project);
    cbm_pipeline_ensure_decorator_routes(ctx->gbuf);
    cbm_log_info("pass.timing", "pass", "incr_decorator_tags", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t)));

    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    cbm_pipeline_pass_configlink(ctx);
    cbm_log_info("pass.timing", "pass", "incr_configlink", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t)));
}

/* Similarity is a corpus-wide snapshot. The current CALLS graph must include
 * inbound edges from untouched files before computing the semantic vectors. */
static int rebuild_similarity(cbm_pipeline_ctx_t *ctx) {
    struct timespec t;
    /* SIMILAR_TO + SEMANTICALLY_RELATED edges only in moderate/full modes */
    if (ctx->mode <= CBM_MODE_MODERATE) {
        cbm_clock_gettime(CLOCK_MONOTONIC, &t);
        cbm_gbuf_delete_edge_types(ctx->gbuf, "SIMILAR_TO", "SEMANTICALLY_RELATED");
        if (cbm_pipeline_pass_similarity(ctx) != 0) {
            return CBM_NOT_FOUND;
        }
        cbm_log_info("pass.timing", "pass", "incr_similarity", "elapsed_ms",
                     itoa_buf((int)elapsed_ms(t)));

        cbm_clock_gettime(CLOCK_MONOTONIC, &t);
        if (cbm_pipeline_pass_semantic_edges(ctx) != 0) {
            return CBM_NOT_FOUND;
        }
        cbm_log_info("pass.timing", "pass", "incr_semantic_edges", "elapsed_ms",
                     itoa_buf((int)elapsed_ms(t)));
    }
    return 0;
}

static int dump_and_persist(cbm_gbuf_t *gbuf, const char *db_path, const char *project,
                            cbm_file_info_t *files, int file_count,
                            const cbm_file_hash_t *mode_skipped, int mode_skipped_count,
                            const char *repo_path, const cbm_coverage_row_t *cov, int cov_count,
                            const cbm_coverage_meta_t *meta_template) {
    struct timespec t;
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);

    char *stage = cbm_pipeline_create_stage(db_path);
    if (!stage) {
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }
    int dump_rc = cbm_gbuf_dump_to_sqlite(gbuf, stage);
    cbm_log_info("incremental.dump", "rc", itoa_buf(dump_rc), "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t)));

    int result = CBM_PIPELINE_ABORT_PRESERVE_DB;
    cbm_store_t *hash_store = dump_rc == 0 ? cbm_store_open_path(stage) : NULL;
    if (hash_store) {
        bool hash_records_complete = persist_hashes(hash_store, project, files, file_count,
                                                    mode_skipped, mode_skipped_count);

        /* Coverage rows (#963): re-write the merged set into the rebuilt DB
         * (AFTER hashes, so the deleted-file prune sees the live file set). */
        cbm_project_t project_info = {0};
        bool have_project_info =
            cbm_store_get_project(hash_store, project, &project_info) == CBM_STORE_OK;
        cbm_coverage_meta_t meta = meta_template ? *meta_template : (cbm_coverage_meta_t){0};
        meta.generation = have_project_info ? project_info.indexed_at : NULL;
        meta.hash_records_complete = hash_records_complete;
        bool metadata_ok =
            have_project_info && cbm_store_coverage_replace_ex(hash_store, project, cov, cov_count,
                                                               &meta) == CBM_STORE_OK;
        if (!metadata_ok) {
            cbm_log_error("incremental.err", "msg", "persist_coverage", "project", project);
        }
        if (have_project_info) {
            cbm_project_free_fields(&project_info);
        }

        if (metadata_ok && cbm_pipeline_backfill_fts(hash_store) == CBM_STORE_OK &&
            cbm_pipeline_publish_stage(db_path, hash_store, project) == CBM_STORE_OK) {
            result = 0;
        }
        cbm_store_close(hash_store);
    }
    cbm_pipeline_discard_stage(stage);
    if (result != 0) {
        cbm_log_error("incremental.err", "msg", "publish_failed", "project", project);
        return result;
    }

    /* Auto-update artifact if one already exists (persistence was enabled previously) */
    if (repo_path && cbm_artifact_exists(repo_path)) {
        cbm_artifact_export(db_path, repo_path, project, CBM_ARTIFACT_FAST);
    }
    return 0;
}

/* ── Incremental pipeline entry point ────────────────────────────── */

int cbm_pipeline_run_incremental(cbm_pipeline_t *p, const char *db_path, cbm_file_info_t *files,
                                 int file_count) {
    struct timespec t0;
    cbm_clock_gettime(CLOCK_MONOTONIC, &t0);

    const char *project = cbm_pipeline_project_name(p);

    /* Open existing disk DB */
    cbm_store_t *store = cbm_store_open_path(db_path);
    if (!store) {
        cbm_log_error("incremental.err", "msg", "open_db_failed", "path", db_path);
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }

    /* Load stored file hashes */
    cbm_file_hash_t *stored = NULL;
    int stored_count = 0;
    if (cbm_store_get_file_hashes(store, project, &stored, &stored_count) != CBM_STORE_OK) {
        cbm_store_close(store);
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }

    /* Classify files */
    int n_changed = 0;
    int n_unchanged = 0;
    bool *is_changed =
        classify_files(files, file_count, stored, stored_count, &n_changed, &n_unchanged);
    if (!is_changed && file_count > 0) {
        cbm_store_free_file_hashes(stored, stored_count);
        cbm_store_close(store);
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }

    /* Classify stored files absent from current discovery: truly-deleted
     * (purge) vs mode-skipped (preserve nodes AND hash rows). */
    char **deleted = NULL;
    cbm_file_hash_t *mode_skipped = NULL;
    int mode_skipped_count = 0;
    int deleted_count =
        find_deleted_files(cbm_pipeline_repo_path(p), files, file_count, stored, stored_count,
                           &deleted, &mode_skipped, &mode_skipped_count);

    if (deleted_count < 0) {
        free(is_changed);
        cbm_store_free_file_hashes(stored, stored_count);
        cbm_store_close(store);
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }
    if ((n_changed || deleted_count) && n_unchanged) {
        int extra = include_changed_c_modules(project, files, file_count, is_changed, deleted,
                                              deleted_count);
        if (extra < 0) {
            free(is_changed);
            for (int i = 0; i < deleted_count; i++) {
                free(deleted[i]);
            }
            free(deleted);
            free_mode_skipped(mode_skipped, mode_skipped_count);
            cbm_store_free_file_hashes(stored, stored_count);
            cbm_store_close(store);
            return CBM_PIPELINE_ABORT_PRESERVE_DB;
        }
        n_changed += extra;
        n_unchanged -= extra;
    }

    cbm_log_info("incremental.classify", "changed", itoa_buf(n_changed), "unchanged",
                 itoa_buf(n_unchanged), "deleted", itoa_buf(deleted_count), "mode_skipped",
                 itoa_buf(mode_skipped_count));

    /* Fast path: nothing changed → skip. The on-disk DB is left untouched,
     * which means existing hash rows (including for any mode-skipped files
     * that were already preserved by an earlier run) remain intact. */
    if (n_changed == 0 && deleted_count == 0 &&
        !incremental_document_links_missing(store, project)) {
        cbm_log_info("incremental.noop", "reason", "no_changes");
        free(is_changed);
        free(deleted);
        free_mode_skipped(mode_skipped, mode_skipped_count);
        cbm_store_free_file_hashes(stored, stored_count);
        cbm_store_close(store);
        return 0;
    }

    cbm_store_free_file_hashes(stored, stored_count);

    /* Coverage rows (#963): the dump below rebuilds the DB file, wiping the
     * separate index_coverage table — capture the previous rows now (store
     * still open) so entries for files NOT re-extracted this run survive. */
    cbm_coverage_row_t *old_cov = NULL;
    int old_cov_count = 0;
    cbm_file_info_t *changed_files =
        (n_changed > 0) ? malloc((size_t)n_changed * sizeof(cbm_file_info_t)) : NULL;
    if ((n_changed > 0 && !changed_files) ||
        cbm_store_coverage_get(store, project, &old_cov, &old_cov_count) != CBM_STORE_OK) {
        cbm_log_error("incremental.err", "msg",
                      n_changed > 0 && !changed_files ? "changed_files_alloc_failed"
                                                      : "coverage_read_failed",
                      "project", project);
        free(changed_files);
        cbm_store_free_coverage(old_cov, old_cov_count);
        free(is_changed);
        for (int i = 0; i < deleted_count; i++) {
            free(deleted[i]);
        }
        free(deleted);
        free_mode_skipped(mode_skipped, mode_skipped_count);
        cbm_store_close(store);
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }

    /* Build list of changed files */
    int ci = 0;
    for (int i = 0; i < file_count; i++) {
        if (is_changed[i]) {
            changed_files[ci++] = files[i];
        }
    }
    free(is_changed);

    cbm_log_info("incremental.reparse", "files", itoa_buf(ci));

    struct timespec t;

    /* Step 1: Load existing graph into RAM */
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    cbm_gbuf_t *existing = cbm_gbuf_new(project, cbm_pipeline_repo_path(p));
    int load_rc = cbm_gbuf_load_from_db(existing, db_path, project);
    cbm_log_info("incremental.load_db", "rc", itoa_buf(load_rc), "nodes",
                 itoa_buf(cbm_gbuf_node_count(existing)), "edges",
                 itoa_buf(cbm_gbuf_edge_count(existing)), "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t)));

    if (load_rc != 0) {
        cbm_log_error("incremental.err", "msg", "load_db_failed");
        cbm_gbuf_free(existing);
        free(changed_files);
        for (int i = 0; i < deleted_count; i++) {
            free(deleted[i]);
        }
        free(deleted);
        free_mode_skipped(mode_skipped, mode_skipped_count);
        cbm_store_free_coverage(old_cov, old_cov_count);
        cbm_store_close(store);
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }

    cbm_store_close(store);

    /* Step 2: save inbound edges and remove all stale nodes in one pass. */
    cbm_edge_capture_t edge_cap = {.gbuf = existing};
    bool purged = snapshot_and_purge(&edge_cap, changed_files, ci, deleted, deleted_count);
    for (int i = 0; i < deleted_count; i++) {
        free(deleted[i]);
    }
    free(deleted);
    if (!purged || cbm_pipeline_pass_structure(p, existing, changed_files, ci) != 0) {
        cbm_log_error("incremental.err", "msg",
                      purged ? "structure_failed" : "incomplete_edge_snapshot");
        incr_free_edge_capture(&edge_cap);
        cbm_gbuf_free(existing);
        free(changed_files);
        free_mode_skipped(mode_skipped, mode_skipped_count);
        cbm_store_free_coverage(old_cov, old_cov_count);
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }

    /* Step 3-5: Registry + extract + resolve */
    cbm_registry_t *registry = cbm_registry_new();
    if (!registry) {
        incr_free_edge_capture(&edge_cap);
        cbm_gbuf_free(existing);
        free(changed_files);
        free_mode_skipped(mode_skipped, mode_skipped_count);
        cbm_store_free_coverage(old_cov, old_cov_count);
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    cbm_gbuf_foreach_node(existing, registry_visitor, registry);
    cbm_log_info("incremental.registry_seed", "symbols", itoa_buf(cbm_registry_size(registry)),
                 "elapsed_ms", itoa_buf((int)elapsed_ms(t)));

    /* Discovery exclusions (gitignore + skip dirs) captured by the run that
     * routed here. Borrowed from the pipeline so the auxiliary repo walks
     * (pkgmap via merge_pkg_entries, path aliases) skip excluded subtrees on
     * incremental runs too — same borrow as the full path (#792/#804). */
    char **excluded_dirs = NULL;
    int excluded_count = 0;
    cbm_pipeline_get_excluded(p, &excluded_dirs, &excluded_count);

    cbm_path_alias_collection_t *path_aliases =
        cbm_load_path_aliases_excluded(cbm_pipeline_repo_path(p), excluded_dirs, excluded_count);

    cbm_pipeline_ctx_t ctx = {
        .project_name = project,
        .repo_path = cbm_pipeline_repo_path(p),
        .gbuf = existing,
        .registry = registry,
        .cancelled = cbm_pipeline_cancelled_ptr(p),
        .pipeline = p, /* so passes can record per-file skips (Track B) */
        .mode = cbm_pipeline_get_mode(p),
        .path_aliases = path_aliases,
        .excluded_dirs = excluded_dirs,
        .excluded_count = excluded_count,
    };

    bool complete =
        run_extract_resolve(&ctx, changed_files, ci) == 0 && !atomic_load(ctx.cancelled);
    if (complete) {
        cbm_pipeline_pass_k8s(&ctx, changed_files, ci);
        run_postpasses(&ctx, changed_files, ci, project);

        /* Restore cross-file calls only after their targets have been rebuilt. */
        cbm_clock_gettime(CLOCK_MONOTONIC, &t);
        int relinked = incr_restore_inbound_edges(existing, &edge_cap);
        cbm_log_info("incremental.edge_relink", "relinked", itoa_buf(relinked), "captured",
                     itoa_buf(edge_cap.count), "elapsed_ms", itoa_buf((int)elapsed_ms(t)));
        complete = relinked >= 0 && rebuild_similarity(&ctx) == 0;
    }
    incr_free_edge_capture(&edge_cap);
    if (complete) {
        /* Changed callees can affect retained callers at any distance. */
        cbm_pipeline_pass_complexity(&ctx);
    }

    /* Free ObjectScript tables built by pass_calls during run_extract_resolve. */
    if (ctx.return_type_table) {
        for (int i = 0; i < ctx.return_type_table->count; i++) {
            free((void *)ctx.return_type_table->entries[i].return_type);
        }
        free((void *)ctx.return_type_table);
        ctx.return_type_table = NULL;
    }
    if (ctx.macro_table) {
        free((void *)ctx.macro_table);
        ctx.macro_table = NULL;
    }

    if (!complete || atomic_load(ctx.cancelled)) {
        cbm_log_error("incremental.err", "msg", "incomplete_resolution");
        free(changed_files);
        cbm_registry_free(registry);
        cbm_path_alias_collection_free(path_aliases);
        cbm_store_free_coverage(old_cov, old_cov_count);
        free_mode_skipped(mode_skipped, mode_skipped_count);
        cbm_gbuf_free(existing);
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }

    /* Coverage rows (#963): merge = previous FAILURE rows for files NOT
     * re-extracted this run + this run's fresh entries (changed files replace
     * their old rows — a file that parses cleanly now simply contributes
     * nothing, so its stale flag dies here). By-design not_indexed_* rows are
     * NOT carried over: discovery runs completely on every route, so this
     * run's excluded dirs + ignored files are the fresh, authoritative set.
     * Rows for deleted files are pruned against file_hashes inside the
     * replace. Borrowed strings: old_cov and the pipeline own them past the
     * dump_and_persist call below. */
    cbm_file_error_t *run_errs = NULL;
    int run_err_count = 0;
    cbm_pipeline_get_file_errors(p, &run_errs, &run_err_count);
    char **run_excluded = NULL;
    int run_excluded_count = 0;
    cbm_pipeline_get_excluded(p, &run_excluded, &run_excluded_count);
    cbm_ignored_file_t *run_ignored = NULL;
    int run_ignored_count = 0;
    int run_ignored_total = 0;
    cbm_pipeline_get_ignored(p, &run_ignored, &run_ignored_count, &run_ignored_total);
    cbm_coverage_row_t *cov = NULL;
    int cov_n = 0;
    int cov_cap = old_cov_count + run_err_count + run_excluded_count + run_ignored_count;
    if (cov_cap > 0) {
        cov = (cbm_coverage_row_t *)malloc((size_t)cov_cap * sizeof(*cov));
    }
    bool coverage_rows_available = cov_cap == 0 || cov != NULL;
    if (cov) {
        CBMHashTable *changed_set = cbm_ht_create(ci > 0 ? (size_t)ci * PAIR_LEN : CBM_SZ_64);
        for (int i = 0; i < ci; i++) {
            cbm_ht_set(changed_set, changed_files[i].rel_path, &changed_files[i]);
        }
        for (int i = 0; i < old_cov_count; i++) {
            bool by_design = old_cov[i].kind && strncmp(old_cov[i].kind, "not_indexed", 11) == 0;
            if (!by_design && old_cov[i].rel_path &&
                !cbm_ht_get(changed_set, old_cov[i].rel_path)) {
                cov[cov_n++] = old_cov[i];
            }
        }
        cbm_ht_free(changed_set);
        for (int i = 0; i < run_err_count; i++) {
            cov[cov_n].rel_path = run_errs[i].path;
            cov[cov_n].kind = run_errs[i].phase;
            cov[cov_n].detail = run_errs[i].reason;
            cov_n++;
        }
        for (int i = 0; i < run_excluded_count; i++) {
            cov[cov_n].rel_path = run_excluded[i];
            cov[cov_n].kind = "not_indexed_dir";
            cov[cov_n].detail = "excluded subtree";
            cov_n++;
        }
        for (int i = 0; i < run_ignored_count; i++) {
            cov[cov_n].rel_path = run_ignored[i].rel_path;
            cov[cov_n].kind = "not_indexed_file";
            cov[cov_n].detail = run_ignored[i].reason;
            cov_n++;
        }
    }

    free(changed_files);
    cbm_registry_free(registry);
    cbm_path_alias_collection_free(path_aliases);

    /* Rebuild after restoring inbound edges so old document evidence cannot
     * overwrite current references when only the code target changed. */
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    cbm_pipeline_pass_document_links(&ctx);
    cbm_log_info("pass.timing", "pass", "incr_document_links", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t)));

    /* Step 7: Dump to disk (preserves mode-skipped hash rows so the next
     * reindex can correctly classify those files instead of seeing them
     * as never-existed; also exports a fast-mode artifact when one is
     * already present alongside the repo). */
    /* Record committed counts before dump_and_persist (whose dump frees the
     * gbuf node index, zeroing the count) so the #334 plausibility gate also
     * covers incremental reindexes, not just full ones. */
    cbm_pipeline_set_committed_counts(p, cbm_gbuf_node_count(existing),
                                      cbm_gbuf_edge_count(existing));
    int index_mode = cbm_pipeline_get_mode(p);
    cbm_project_metadata_t generation = {0};
    bool have_generation = cbm_store_project_metadata_create(cbm_pipeline_indexed_commit(p),
                                                             &generation) == CBM_STORE_OK;
    cbm_coverage_meta_t coverage_meta = {
        .generation_id = have_generation ? generation.generation_id : NULL,
        .indexed_commit = have_generation ? generation.indexed_commit : NULL,
        .generated_at = have_generation ? generation.generated_at : NULL,
        .index_mode = incr_mode_name(index_mode),
        .recording_status =
            !coverage_rows_available
                ? "unavailable"
                : (run_ignored_total > run_ignored_count ? "truncated" : "complete"),
        .ignored_files_stored = run_ignored_count,
        .ignored_files_total = run_ignored_total,
        .coverage_version = 1,
    };
    int result = atomic_load(ctx.cancelled)
                     ? CBM_PIPELINE_ABORT_PRESERVE_DB
                     : dump_and_persist(existing, db_path, project, files, file_count, mode_skipped,
                                        mode_skipped_count, cbm_pipeline_repo_path(p), cov, cov_n,
                                        &coverage_meta);
    cbm_store_project_metadata_clear(&generation);
    free(cov);
    cbm_store_free_coverage(old_cov, old_cov_count);
    free_mode_skipped(mode_skipped, mode_skipped_count);
    cbm_gbuf_free(existing);

    cbm_log_info("incremental.done", "elapsed_ms", itoa_buf((int)elapsed_ms(t0)), "rc",
                 itoa_buf(result));
    return result;
}
