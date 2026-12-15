/* File qualified names grouped by declared namespace. */
#include "pipeline/pipeline_internal.h"
#include "foundation/dyn_array.h"

#include <stdlib.h>
#include <string.h>

/* Own the file names individually. Appending a sibling must not copy all
 * previous names, and lookup must not split or truncate an existing QN. */
typedef CBM_DYN_ARRAY(const char *) namespace_files_t;

void cbm_pipeline_normalize_namespace(char *name) {
    char *dst = name;
    for (const char *p = name; *p; p++) {
        char c = (*p == '\\' || *p == ':' || *p == '/') ? '.' : *p;
        if (c != '.' || dst == name || dst[-1] != '.') {
            *dst++ = c;
        }
    }
    *dst = '\0';
}

CBMHashTable *cbm_pipeline_namespace_map_build(const char *project_name,
                                               CBMFileResult *const *results,
                                               const char *const *rels, int count) {
    if (!results || !rels) {
        return NULL;
    }
    CBMHashTable *map = NULL;
    for (int i = 0; i < count; i++) {
        const CBMFileResult *r = results[i];
        if (!r || !r->namespace_name || !r->namespace_name[0] || !rels[i]) {
            continue;
        }
        if (!map) {
            map = cbm_ht_create(CBM_SZ_64);
            if (!map) {
                return NULL;
            }
        }
        char *key = strdup(r->namespace_name);
        if (!key) {
            continue;
        }
        cbm_pipeline_normalize_namespace(key);
        namespace_files_t *files = cbm_ht_get(map, key);
        if (files) {
            free(key);
        } else {
            files = calloc(1, sizeof(*files));
            if (!files || !cbm_ht_set_checked(map, key, files)) {
                free(files);
                free(key);
                continue;
            }
        }
        char *file_qn = cbm_pipeline_fqn_compute(project_name, rels[i], "__file__");
        if (file_qn) {
            int before = files->count;
            cbm_da_push(files, file_qn);
            if (before == files->count) {
                free(file_qn);
            }
        }
    }
    return map;
}

const char *const *cbm_pipeline_namespace_files(const CBMHashTable *map, const char *key,
                                                int *count) {
    const namespace_files_t *files = cbm_ht_get(map, key);
    *count = files ? files->count : 0;
    return files ? files->items : NULL;
}

static void ns_map_free_entry(const char *key, void *value, void *ud) {
    (void)ud;
    namespace_files_t *files = value;
    for (int i = 0; i < files->count; i++) {
        free((void *)files->items[i]);
    }
    cbm_da_free(files);
    free(files);
    free((void *)key);
}

void cbm_pipeline_namespace_map_free(CBMHashTable *map) {
    if (!map) {
        return;
    }
    cbm_ht_foreach(map, ns_map_free_entry, NULL);
    cbm_ht_free(map);
}
