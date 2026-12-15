/* make -f Makefile.cbm bench-graph
 * Deterministic, in-memory graph workloads. Setup and warm-up are untimed.
 * Report per-operation means. Run multiple times on an idle machine. */
#include "cypher/cypher.h"
#include "foundation/platform.h"
#include "pipeline/pipeline_internal.h"
#include "store/store.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void require_ok(bool ok, const char *operation) {
    if (!ok) {
        fprintf(stderr, "Graph benchmark failed during %s\n", operation);
        exit(EXIT_FAILURE);
    }
}

static double elapsed_ms(uint64_t start, int iterations) {
    return (double)(cbm_now_ns() - start) / (1e6 * iterations);
}

static cbm_store_t *fixture(int n, int width, bool ring) {
    cbm_store_t *s = cbm_store_open_memory();
    require_ok(s && cbm_store_upsert_project(s, "bench", "/bench") == 0, "open");
    require_ok(cbm_store_begin(s) == 0, "begin");
    for (int i = 1; i <= n; i++) {
        char name[32];
        snprintf(name, sizeof(name), "node%06d", i);
        cbm_node_t node = {.project = "bench",
                           .label = "Function",
                           .name = name,
                           .qualified_name = name,
                           .file_path = "sample.c"};
        require_ok(cbm_store_upsert_node(s, &node) == i, "insert node");
    }
    for (int i = 1; i <= (ring ? n : 1); i++) {
        for (int j = 1; j <= width; j++) {
            cbm_edge_t edge = {.project = "bench",
                               .type = "CALLS",
                               .source_id = i,
                               .target_id = (i + j - 1) % n + 1};
            require_ok(cbm_store_insert_edge(s, &edge) > 0, "insert edge");
        }
    }
    require_ok(cbm_store_commit(s) == 0, "commit");
    return s;
}

static void traversal(int n, int width, int depth, int limit, bool ring, int iterations) {
    cbm_store_t *s = fixture(n, width, ring);
    uint64_t start = 0;
    int visited = 0, edges = 0;
    for (int i = -1; i < iterations; i++) {
        if (i == 0) {
            start = cbm_now_ns();
        }
        cbm_traverse_result_t result = {0};
        require_ok(cbm_store_bfs(s, 1, "outbound", NULL, 0, depth, limit, &result) == 0, "BFS");
        visited = result.visited_count;
        edges = result.edge_count;
        cbm_store_traverse_free(&result);
    }
    printf("%s n=%d width=%d depth=%d limit=%d visited=%d edges=%d ms=%.4f\n",
           ring ? "ring" : "star", n, width, depth, limit, visited, edges,
           elapsed_ms(start, iterations));
    cbm_store_close(s);
}

static uint32_t next_random(uint32_t *state) {
    *state = *state * 1664525U + 1013904223U;
    return *state;
}

static void clustering(void) {
    enum { N = 8000, M = 32000, RUNS = 4 };
    int64_t *nodes = malloc(N * sizeof(*nodes));
    cbm_louvain_edge_t *edges = malloc(M * sizeof(*edges));
    require_ok(nodes && edges, "allocate clustering data");
    uint32_t state = 17;
    for (int i = 0; i < N; i++) {
        nodes[i] = ((int64_t)(N - i) << 33) - 11;
    }
    for (int i = 0; i < M; i++) {
        edges[i].src = nodes[(next_random(&state) >> 4) % N];
        edges[i].dst = nodes[(next_random(&state) >> 3) % N];
        if (i && i % 13 == 0) {
            edges[i] = (cbm_louvain_edge_t){edges[i - 1].dst, edges[i - 1].src};
        }
        if (i % 113 == 0) {
            edges[i].dst = -29;
        }
    }
    uint64_t start = 0, hash = 7;
    for (int i = -1; i < RUNS; i++) {
        if (i == 0) {
            start = cbm_now_ns();
        }
        int count = 0;
        cbm_louvain_result_t *result = NULL;
        require_ok(cbm_leiden(nodes, N, edges, M, 1.0, &result, &count) == 0 && count == N,
                   "Leiden");
        if (i == -1) {
            for (int j = 0; j < N; j++) {
                require_ok(nodes[j] == result[j].node_id, "cluster order");
                hash = hash * 131 + (unsigned)result[j].community;
            }
        }
        free(result);
    }
    printf("leiden n=%d edges=%d hash=%" PRIu64 " ms=%.4f\n", N, M, hash, elapsed_ms(start, RUNS));
    free(edges);
    free(nodes);
}

static void query(cbm_store_t *s, const char *name, const char *text, int rows) {
    enum { RUNS = 3 };
    uint64_t start = 0;
    for (int i = -1; i < RUNS; i++) {
        if (i == 0) {
            start = cbm_now_ns();
        }
        cbm_cypher_result_t result = {0};
        require_ok(cbm_cypher_execute(s, text, "bench", rows, &result) == 0 &&
                       result.row_count == rows,
                   name);
        cbm_cypher_result_free(&result);
    }
    printf("cypher-%s rows=%d ms=%.4f\n", name, rows, elapsed_ms(start, RUNS));
}

/* Time construction separately from source generation and destruction.
 * A large package exposes repeated copying of all previously seen file QNs. */
static void namespace_build(int count) {
    CBMFileResult member = {.namespace_name = "com.example.shared"};
    const char **paths = calloc((size_t)count, sizeof(*paths));
    CBMFileResult **results = calloc((size_t)count, sizeof(*results));
    require_ok(paths && results, "namespace fixture");
    for (int i = 0; i < count; i++) {
        char *file = malloc(96);
        require_ok(file != NULL, "namespace path");
        snprintf(file, 96, "src/main/java/com/example/shared/Member%06d.java", i);
        paths[i] = file;
        results[i] = &member;
    }
    enum { RUNS = 5 };
    double total_ms = 0;
    for (int i = -1; i < RUNS; i++) {
        uint64_t start = cbm_now_ns();
        CBMHashTable *map =
            cbm_pipeline_namespace_map_build("namespace-bench", results, paths, count);
        double ms = elapsed_ms(start, 1);
        int found = 0;
        require_ok(map && cbm_ht_count(map) == 1 &&
                       cbm_pipeline_namespace_files(map, member.namespace_name, &found) &&
                       found == count,
                   "namespace map");
        if (i >= 0) {
            total_ms += ms;
        }
        cbm_pipeline_namespace_map_free(map);
    }
    printf("namespace files=%d ms=%.4f\n", count, total_ms / RUNS);
    for (int i = 0; i < count; i++) {
        free((void *)paths[i]);
    }
    free(paths);
    free(results);
}

int main(void) {
    traversal(512, 8, 64, 100, true, 10);
    traversal(5001, 5000, 1, 25, false, 20);
    traversal(1201, 1200, 1, 1200, false, 10);
    clustering();
    namespace_build(1000);
    namespace_build(10000);
    enum { ROWS = 3000 };
    cbm_store_t *s = fixture(ROWS, 0, false);
    query(s, "order", "MATCH (n:Function) RETURN n.name AS name ORDER BY name DESC", ROWS);
    query(s, "distinct", "MATCH (n:Function) RETURN DISTINCT n.name", ROWS);
    query(s, "group", "MATCH (n:Function) RETURN n.name, count(*)", ROWS);
    cbm_store_close(s);
    return 0;
}
