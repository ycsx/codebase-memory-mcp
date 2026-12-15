/*
 * main.c — Entry point for codebase-memory-mcp.
 *
 * Modes:
 *   (default)       Run as MCP server on stdin/stdout (JSON-RPC 2.0)
 *   cli <tool> <json>  Run a single tool call and print result
 *   console         Run the local visual console in the foreground
 *   serve           Run
 * authenticated MCP Streamable HTTP server
 *   --version       Print version and exit
 *   --help          Print usage and exit
 *   --ui=true/false Enable/disable HTTP UI server (persisted)
 *   --port=N        Set HTTP UI port (persisted, default 9749)
 *   --tool-profile=analysis|scout  Expose a restricted agent tool surface
 *
 * Signal handling: SIGTERM/SIGINT trigger graceful shutdown.
 * Watcher runs in a background thread, polling for git changes.
 * HTTP UI server (optional) runs in a background thread on localhost.
 */
#include "cbm.h" // cbm_alloc_init — bind 3rd-party allocators to mimalloc before any sqlite/git init
#include "mcp/mcp.h"
#include "mcp/http_transport.h"
#include "mcp/remote_auth.h"
#include "mcp/index_supervisor.h"
#include "watcher/watcher.h"
#include "pipeline/pipeline.h"
#include "store/store.h"
#include "cli/cli.h"
#include "cli/progress_sink.h"
#include "foundation/constants.h"

enum {
    MAIN_MIN_ARGC = 1,
    MAIN_CLI_ARGC = 2,
    MAIN_FLAG_OFF = 5, /* strlen("--ui=") */
    MAIN_PORT_OFF = 7, /* strlen("--port=") */
    MAIN_MAX_PORT = 65536,
    PARENT_WATCHDOG_STACK_SIZE = 64 * CBM_SZ_1K, /* watchdog only polls — tiny stack suffices */
};
#define SLEN(s) (sizeof(s) - 1)
#include "foundation/log.h"
#include "foundation/diagnostics.h"
#include "foundation/platform.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/compat_thread.h"
#include "foundation/mem.h"
#include "foundation/profile.h"
#include "foundation/win_utf8.h" /* cbm_wide_to_utf8 — Windows UTF-8 argv (#423/#20); no-op on POSIX */
#ifdef _WIN32
#include <shellapi.h> /* CommandLineToArgvW — not pulled in by windows.h under WIN32_LEAN_AND_MEAN */
#include <tlhelp32.h>
#endif
#include "ui/config.h"
#include "ui/http_server.h"
#include "ui/embedded_assets.h"
#include <yyjson/yyjson.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <stdatomic.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#ifndef CBM_VERSION
#define CBM_VERSION "dev"
#endif

/* ── Globals for signal handling ────────────────────────────────── */

static cbm_watcher_t *g_watcher = NULL;
static cbm_mcp_server_t *g_server = NULL;
static cbm_http_server_t *g_http_server = NULL;
static cbm_mcp_http_server_t *g_mcp_http_server = NULL;
static atomic_int g_shutdown = 0;

/* Idempotent shutdown: cancels the active pipeline, stops background servers,
 * and closes stdin to unblock the MCP read loop. */
static void request_shutdown(void) {
    if (atomic_exchange(&g_shutdown, 1)) {
        return; /* already shutting down */
    }

    /* Cancel any in-progress pipeline (async-signal-safe: only does atomic_store) */
    if (g_server) {
        cbm_pipeline_t *p = cbm_mcp_server_active_pipeline(g_server);
        if (p) {
            cbm_pipeline_cancel(p);
        }
    }
    /* Release pipeline lock to prevent stale lock on restart */
    cbm_pipeline_unlock();

    if (g_watcher) {
        cbm_watcher_stop(g_watcher);
    }
    if (g_http_server) {
        cbm_http_server_stop(g_http_server);
    }
    if (g_mcp_http_server) {
        cbm_mcp_http_server_stop(g_mcp_http_server);
    }
    /* Close stdin to unblock getline in the MCP server loop */
    (void)fclose(stdin);
}

static void signal_handler(int sig) {
    (void)sig;
    request_shutdown();
}

static void setup_signal_handlers(void);

/* ── Parent-process watchdog ────────────────────────────────────── */
/* parent-death watchdog — distilled from #407 (fixes #406, thanks @nvt-pankajsharma).
 *
 * When this stdio MCP server is launched by an agent that later dies without a
 * clean SIGTERM (e.g. the editor is force-killed), the orphaned server would
 * otherwise linger forever blocked on stdin. POSIX has no portable "notify on
 * parent death" primitive (PR_SET_PDEATHSIG is Linux-only), so we poll getppid:
 * once the parent dies the process is reparented (ppid changes, typically to 1)
 * and we shut down. A Windows client need not use a job object, so watch
 * its process handle even if another process still holds the pipe open. */

#ifndef _WIN32
static void *parent_watchdog_thread(void *arg) {
    pid_t initial_ppid = *(pid_t *)arg;
    const unsigned int poll_interval_us = 500000; /* 500ms */

    while (!atomic_load(&g_shutdown)) {
        cbm_usleep(poll_interval_us);
        if (atomic_load(&g_shutdown)) {
            break;
        }
        /* initial_ppid > 1 guards against an already-orphaned start (ppid==1),
         * where a changing ppid carries no signal. */
        if (initial_ppid > 1 && getppid() != initial_ppid) {
            static const char msg[] = "level=warn msg=parent.exited reason=ppid_changed\n";
            (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
            _exit(0);
        }
    }
    return NULL;
}
#else
typedef struct {
    HANDLE process;
    HANDLE wait;
} parent_watchdog_t;

static void CALLBACK stdio_parent_exited(void *arg, BOOLEAN timed_out) {
    (void)arg;
    if (!timed_out) {
        /* The client is gone. Avoid CRT cleanup and logging here: another
         * thread may hold a stdio lock or be blocked writing to a full pipe.
         * The OS also releases our private index-worker job on exit. */
        (void)TerminateProcess(GetCurrentProcess(), 0);
    }
}

static void start_parent_watchdog(parent_watchdog_t *watch) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return;
    }
    PROCESSENTRY32W entry = {.dwSize = sizeof(entry)};
    DWORD parent_id = 0;
    DWORD self = GetCurrentProcessId();
    for (BOOL ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry)) {
        if (entry.th32ProcessID == self) {
            parent_id = entry.th32ParentProcessID;
            break;
        }
    }
    CloseHandle(snapshot);
    if (!parent_id) {
        return;
    }

    /* Check creation times once to reject a PID recycled before OpenProcess.
     * The held handle then identifies the same parent for the whole session.
     * If the launcher is inaccessible, ordinary stdin EOF still works. */
    HANDLE parent = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, parent_id);
    if (!parent) {
        return;
    }
    FILETIME parent_start, self_start, end, kernel, user;
    if (!GetProcessTimes(parent, &parent_start, &end, &kernel, &user) ||
        !GetProcessTimes(GetCurrentProcess(), &self_start, &end, &kernel, &user) ||
        CompareFileTime(&parent_start, &self_start) > 0 ||
        !RegisterWaitForSingleObject(&watch->wait, parent, stdio_parent_exited, NULL, INFINITE,
                                     WT_EXECUTEONLYONCE)) {
        CloseHandle(parent);
        return;
    }
    watch->process = parent;
}

static void stop_parent_watchdog(parent_watchdog_t *watch) {
    if (watch->process) {
        (void)UnregisterWaitEx(watch->wait, INVALID_HANDLE_VALUE);
        CloseHandle(watch->process);
    }
}
#endif

/* ── Watcher background thread ──────────────────────────────────── */

static void *watcher_thread(void *arg) {
    cbm_watcher_t *w = arg;
#define WATCHER_BASE_INTERVAL_MS 5000

    cbm_watcher_run(w, WATCHER_BASE_INTERVAL_MS);
    return NULL;
}

/* ── HTTP UI background thread ──────────────────────────────────── */

static void *http_thread(void *arg) {
    cbm_http_server_t *srv = arg;
    cbm_http_server_run(srv);
    return NULL;
}

/* ── Index callback for watcher ─────────────────────────────────── */

static int watcher_index_fn(const char *project_name, const char *root_path, void *user_data) {
    (void)user_data;

    /* Skip indexing if shutdown is in progress (skipped, not indexed) */
    if (atomic_load(&g_shutdown)) {
        return 1;
    }

    /* Non-blocking: skip if another pipeline is already running. The
     * positive return keeps the watcher's baselines uncommitted so the
     * change is retried on the next poll cycle (5-60s) instead of being
     * recorded as seen and lost (#937). */
    if (!cbm_pipeline_try_lock()) {
        cbm_log_info("watcher.skip", "project", project_name, "reason", "pipeline_busy");
        return 1;
    }

    cbm_log_info("watcher.reindex", "project", project_name, "path", root_path);

    /* #832: route the re-index through the supervised worker subprocess so this
     * long-lived server process hands its RSS back to the OS on every cycle
     * instead of ratcheting (mimalloc v3 does not reclaim pages that worker
     * threads abandon at exit). The child writes the DB; the parent only needs the
     * return code. The pipeline lock (already held) still serialises re-indexes.
     * Degrade to the in-process pipeline when the supervisor is off (kill switch)
     * or the spawn fails. */
    if (cbm_index_supervisor_should_wrap()) {
        char *resp = cbm_mcp_index_run_supervised_project(root_path, project_name);
        if (resp) {
            bool ok = cbm_mcp_index_response_ok(resp);
            free(resp);
            cbm_pipeline_unlock();
            return ok ? 0 : CBM_NOT_FOUND;
        }
        /* resp == NULL → spawn-failure degrade → fall through to in-process. */
    }

    cbm_pipeline_t *p = cbm_pipeline_new(root_path, NULL, CBM_MODE_FULL);
    if (!p || !cbm_pipeline_set_project_name(p, project_name)) {
        cbm_pipeline_free(p);
        cbm_pipeline_unlock();
        return CBM_NOT_FOUND;
    }

    int rc = cbm_pipeline_run(p);
    cbm_pipeline_free(p);
    cbm_pipeline_unlock();
    return rc;
}

/* ── CLI mode ───────────────────────────────────────────────────── */

#define CLI_USAGE "Usage: codebase-memory-mcp cli [--progress] [--json] <tool_name> [json_args]\n"

/* Extract text content from MCP tool result envelope and print it.
 * MCP results: {"content":[{"type":"text","text":"..."}],"isError":...}
 * Returns 1 if the result was an error, 0 otherwise. */
static int cli_print_mcp_result(const char *result) {
    yyjson_doc *doc = yyjson_read(result, strlen(result), 0);
    if (!doc) {
        printf("%s\n", result);
        return 0;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *err_val = yyjson_obj_get(root, "isError");
    bool is_error = err_val && yyjson_get_bool(err_val);

    const char *text = NULL;
    yyjson_val *content = yyjson_obj_get(root, "content");
    if (yyjson_is_arr(content) && yyjson_arr_size(content) > 0) {
        yyjson_val *tv = yyjson_obj_get(yyjson_arr_get_first(content), "text");
        text = tv ? yyjson_get_str(tv) : NULL;
    }

    if (text) {
        (void)fprintf(is_error ? stderr : stdout, "%s\n", text);
    } else {
        printf("%s\n", result);
    }

    yyjson_doc_free(doc);
    return is_error ? SKIP_ONE : 0;
}

/* Strip a flag from argv, returning true if found. */
static bool cli_strip_flag(int *argc, char **argv, const char *flag) {
    for (int i = 0; i < *argc; i++) {
        if (strcmp(argv[i], flag) != 0) {
            continue;
        }
        for (int j = i; j < *argc - SKIP_ONE; j++) {
            argv[j] = argv[j + SKIP_ONE];
        }
        (*argc)--;
        return true;
    }
    return false;
}

/* Strip a flag AND its following value from argv, returning the value (a pointer
 * into the original argv strings, valid for the process lifetime) or NULL if the
 * flag is absent. */
static const char *cli_strip_flag_value(int *argc, char **argv, const char *flag) {
    for (int i = 0; i < *argc; i++) {
        if (strcmp(argv[i], flag) != 0) {
            continue;
        }
        const char *value = (i + SKIP_ONE < *argc) ? argv[i + SKIP_ONE] : NULL;
        int remove_count = value ? 2 : 1;
        for (int j = i; j < *argc - remove_count; j++) {
            argv[j] = argv[j + remove_count];
        }
        *argc -= remove_count;
        return value;
    }
    return NULL;
}

/* Portable "is fd a terminal?" — _isatty on Windows, isatty on POSIX. */
#ifdef _WIN32
#define cli_isatty(fd) _isatty(fd)
#else
#define cli_isatty(fd) isatty(fd)
#endif

enum { CLI_SLURP_CHUNK = 4096 };

/* Read an open stream fully into a heap, NUL-terminated string. Caller frees.
 * Returns NULL on allocation failure. Reads binary-clean (UTF-8 JSON, no shell
 * quoting needed). */
static char *cli_slurp_stream(FILE *f) {
    size_t cap = CLI_SLURP_CHUNK;
    size_t len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        return NULL;
    }
    char tmp[CLI_SLURP_CHUNK];
    size_t n;
    while ((n = fread(tmp, 1, sizeof(tmp), f)) > 0) {
        if (len + n + 1 > cap) {
            while (len + n + 1 > cap) {
                cap *= 2;
            }
            char *nb = realloc(buf, cap);
            if (!nb) {
                free(buf);
                return NULL;
            }
            buf = nb;
        }
        memcpy(buf + len, tmp, n);
        len += n;
    }
    buf[len] = '\0';
    return buf;
}

/* Slurp a file path into a heap, NUL-terminated string. Caller frees. */
static char *cli_slurp_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    char *s = cli_slurp_stream(f);
    (void)fclose(f);
    return s;
}

/* True if the first non-whitespace byte of s is '{' (raw-JSON detection). */
static bool cli_first_nonspace_is_brace(const char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') {
        s++;
    }
    return *s == '{';
}

static int run_cli(int argc, char **argv) {
    if (argc < MAIN_MIN_ARGC) {
        (void)fprintf(stderr, CLI_USAGE);
        return SKIP_ONE;
    }

    bool progress = cli_strip_flag(&argc, argv, "--progress");
    bool raw_json = cli_strip_flag(&argc, argv, "--json");

    /* Supervisor worker role: when this process was spawned as a supervised index
     * worker, run indexing in-process (never re-supervise) and write the result to
     * the given file for the parent to read back. Stripped here so the tool
     * dispatch below sees only the tool name + its args. */
    bool index_worker = cli_strip_flag(&argc, argv, "--index-worker");
    const char *response_out = cli_strip_flag_value(&argc, argv, "--response-out");
    cbm_index_set_worker_role(index_worker, response_out);

#ifdef __APPLE__
    /* Large macOS projects can deadlock in the cross-file LSP resolver after
     * extraction (the worker then appears to index forever to both CLI agents
     * and the UI).  A supervised worker is already the recovery boundary, so
     * prefer the reliable per-file resolver on macOS unless the caller has
     * explicitly selected the existing opt-out/override themselves.  The
     * graph still contains the structural and per-file edges. Advanced users
     * can opt into the experimental cross-file phase for workers with
     * CBM_ENABLE_LSP_CROSS=1.
     */
    if (index_worker && getenv("CBM_DISABLE_LSP_CROSS") == NULL &&
        getenv("CBM_ENABLE_LSP_CROSS") == NULL) {
        cbm_setenv("CBM_DISABLE_LSP_CROSS", "1", 1);
    }
#endif

#ifndef _WIN32
    /* #845: a supervised worker must not outlive its supervisor. If the parent
     * dies without reaping us (agent killed, supervisor crashed), an orphaned
     * worker would index on unsupervised — observed contributing to memory
     * pressure during the 2026-07-04 host panics. Reuse the parent-death
     * watchdog (safe outside server mode: on ppid change it only writes to
     * stderr and _exit(0)s — no cleanup dependencies). Detached: the worker
     * exits by returning from run_cli; exit() tears the thread down. Failure
     * to start is non-fatal, same policy as the MCP-server watchdog. */
    if (index_worker) {
        static pid_t worker_initial_ppid; /* static: outlives run_cli for the thread */
        worker_initial_ppid = getppid();
        cbm_thread_t worker_watchdog_tid;
        if (cbm_thread_create(&worker_watchdog_tid, PARENT_WATCHDOG_STACK_SIZE,
                              parent_watchdog_thread, &worker_initial_ppid) == 0) {
            (void)cbm_thread_detach(&worker_watchdog_tid);
            cbm_log_info("worker.watchdog.start");
        } else {
            cbm_log_warn("worker.watchdog.unavailable", "reason", "thread_create_failed");
        }
    }
#endif

    if (argc < MAIN_MIN_ARGC) {
        (void)fprintf(stderr, CLI_USAGE);
        return SKIP_ONE;
    }

    const char *tool_name = argv[0];
    int rem_argc = argc - SKIP_ONE; /* args following the tool name */
    char **rem_argv = argv + SKIP_ONE;

    /* --help / -h : print per-tool help (from the tool's input_schema) and exit
     * before any server work. */
    for (int i = 0; i < rem_argc; i++) {
        if (strcmp(rem_argv[i], "--help") == 0 || strcmp(rem_argv[i], "-h") == 0) {
            if (cbm_cli_print_tool_help(tool_name) != 0) {
                (void)fprintf(stderr, "error: unknown tool '%s'\n", tool_name);
                return SKIP_ONE;
            }
            return 0;
        }
    }

    /* Resolve the JSON arguments. Precedence: --args-file, then raw JSON
     * (back-compat), then --flags, then piped stdin, then empty {}. */
    char *heap_args = NULL; /* freed before return when set */
    const char *args_json = "{}";

    int args_file_idx = -1;
    for (int i = 0; i < rem_argc; i++) {
        if (strcmp(rem_argv[i], "--args-file") == 0) {
            args_file_idx = i;
            break;
        }
    }

    if (args_file_idx >= 0) {
        if (args_file_idx + SKIP_ONE >= rem_argc) {
            (void)fprintf(stderr, "error: --args-file requires a path argument\n");
            return SKIP_ONE;
        }
        const char *path = rem_argv[args_file_idx + SKIP_ONE];
        heap_args = cli_slurp_file(path);
        if (!heap_args) {
            (void)fprintf(stderr, "error: cannot read args file '%s'\n", path);
            return SKIP_ONE;
        }
        args_json = heap_args;
    } else if (rem_argc >= SKIP_ONE && cli_first_nonspace_is_brace(rem_argv[0])) {
        /* raw-JSON back-compat: cli <tool> '{"k":"v"}' (deprecated path). Warn on
         * STDERR only — stdout must stay clean JSON for piping. */
        (void)fprintf(stderr,
                      "warning: passing raw JSON to 'cli %s' is deprecated and "
                      "will be removed in a future release; use flags (run 'cli "
                      "%s --help'), --args-file <path>, or piped stdin.\n",
                      tool_name, tool_name);
        args_json = rem_argv[0];
    } else if (rem_argc >= SKIP_ONE && strncmp(rem_argv[0], "--", 2) == 0) {
        /* flag form: cli <tool> --flag value --bare-bool ... */
        char *err = NULL;
        heap_args = cbm_cli_build_args_json(tool_name, rem_argc, rem_argv, &err);
        if (!heap_args) {
            (void)fprintf(stderr, "error: %s\n", err ? err : "invalid arguments");
            free(err);
            return SKIP_ONE;
        }
        args_json = heap_args;
    } else if (!cli_isatty(0)) {
        /* piped stdin (UTF-8 clean, no shell quoting): cli <tool> < args.json */
        heap_args = cli_slurp_stream(stdin);
        if (heap_args && heap_args[0]) {
            args_json = heap_args;
        } else {
            free(heap_args);
            heap_args = NULL;
            args_json = "{}";
        }
    }

    if (progress) {
        cbm_progress_sink_init(stderr);
    }

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    if (!srv) {
        (void)fprintf(stderr, "error: failed to create server\n");
        if (progress) {
            cbm_progress_sink_fini();
        }
        return SKIP_ONE;
    }

    char *result = cbm_mcp_handle_tool(srv, tool_name, args_json);
    int exit_code = 0;

    if (result) {
        /* Supervised worker: hand the full result string to the parent via the
         * response file before printing (parent reads it back on a clean exit). */
        const char *ro = cbm_index_worker_response_out();
        bool worker_response_written = false;
        if (ro) {
            FILE *rf = cbm_fopen(ro, "wb");
            if (rf) {
                int write_rc = fputs(result, rf);
                int close_rc = fclose(rf);
                worker_response_written = write_rc >= 0 && close_rc == 0;
            }
        }
        if (raw_json) {
            printf("%s\n", result);
        } else {
            exit_code = cli_print_mcp_result(result);
        }
        if (cbm_index_worker_active()) {
            /* Supervised worker: the response is delivered (file + stdout).
             * Skip the multi-GB teardown (server/store frees) — the process
             * dies now and the OS reclaims everything wholesale; piecemeal
             * free() of a kernel-scale graph costs minutes. _Exit skips
             * atexit/LSan by design for this prod worker path. */
            cbm_log_info("index.worker.fast_exit", "action", "_Exit");
            fflush(NULL);
            _Exit(worker_response_written ? 0 : SKIP_ONE);
        }
        free(result);
    }

    cbm_mcp_server_free(srv);
    if (progress) {
        cbm_progress_sink_fini();
    }
    free(heap_args);
    return exit_code;
}

/* ── Help ───────────────────────────────────────────────────────── */

static void print_help(void) {
    printf("codebase-memory-mcp %s\n\n", CBM_VERSION);
    printf("Usage:\n");
    printf("  codebase-memory-mcp              Run MCP server on stdio\n");
    printf("  codebase-memory-mcp cli <tool> [json]  Run a single tool\n");
    printf("  codebase-memory-mcp console [options]  Run local visual console\n");
    printf("  codebase-memory-mcp serve [options]    Run remote MCP on HTTP\n");
    printf("  codebase-memory-mcp install [-y|-n] [--force] [--dry-run]\n");
    printf("  codebase-memory-mcp uninstall [-y|-n] [--dry-run]\n");
    printf("  codebase-memory-mcp update [-y|-n]\n");
    printf("  codebase-memory-mcp config <list|get|set|reset>\n");
    printf("  codebase-memory-mcp remote-key <create|list|revoke|rotate> [options]\n");
    printf("  codebase-memory-mcp --version    Print version\n");
    printf("  codebase-memory-mcp --help       Print this help\n");
    printf("\nUI options:\n");
    printf("  console [--port=N] [--no-open]  Run UI on loopback without changing config\n");
    printf("  --ui=true    Enable HTTP graph visualization (persisted)\n");
    printf("  --ui=false   Disable HTTP graph visualization (persisted)\n");
    printf("  --port=N     Set UI port (default 9749, persisted)\n");
    printf("  --tool-profile=analysis|scout  Expose a restricted inspection surface\n");
    printf("\nRemote MCP options:\n");
    printf("  serve --bind=ADDR --port=N [--tool-profile=analysis|scout]\n");
    printf("  Requires CBM_MCP_AUTH_TOKEN and CBM_MCP_AUDIT_LOG in the environment\n");
    printf("  Managed keys: set CBM_MCP_AUTH_STORE (or use remote-key to create one)\n");
    printf("\nSupported automatic/conditional client surfaces (43):\n");
    printf("  Claude Code, Codex CLI, Gemini CLI, Zed, OpenCode,\n");
    printf("  Antigravity, Aider, KiloCode, VS Code, Cursor, Windsurf,\n");
    printf("  Augment / Auggie, OpenClaw, Kiro, Junie, Hermes, OpenHands,\n");
    printf("  Cline, Warp, Qwen Code, GitHub Copilot CLI, Factory Droid, Crush,\n");
    printf("  Goose, Mistral Vibe, Qoder CLI, Kimi Code CLI, GitLab Duo CLI,\n");
    printf("  Rovo Dev CLI, Amp, Devin CLI / Local, Tabnine, Continue / cn,\n");
    printf("  Visual Studio, TRAE, Roo Code, Amazon Q Developer IDE,\n");
    printf("  CodeBuddy Code CLI, IBM Bob IDE, IBM Bob Shell, Pochi, Pi,\n");
    printf("  Sourcegraph Cody\n");
    printf("  Conditional/explicit targets are changed only when their documented\n");
    printf("  platform, marker, or explicit existing config path is present.\n");
    printf("  Manual/UI MCP boundaries: Qodo, Warp, JetBrains AI/ACP, Replit,\n");
    printf("  Plandex, SWE-agent, BLACKBOX, GitHub cloud agents, Jules,\n");
    printf("  CodeRabbit.\n");
    printf("\nTools (22): index_repository, search_graph, query_graph, trace_path,\n");
    printf("  get_code_snippet, get_graph_schema, get_architecture, search_code,\n");
    printf("  list_projects, delete_project, index_status, detect_changes,\n");
    printf("  explain_impact, build_context, review_change, check_index_coverage, manage_adr, "
           "ingest_traces,\n");
    printf(
        "  get_document, get_related_documents, get_document_coverage, update_document_review\n");
    printf("  Document references: get_document by path/name; get_related_documents by exact\n");
    printf("  qualified symbol or file:relative/path (includes symbols in that file).\n");
    printf("  include_docs defaults: build_context/explain_impact=false, review_change=true.\n");
    printf("  Check evidence, analysis status, and truncation; empty results are not coverage "
           "proof.\n");
}

static void print_remote_key_help(void) {
    printf("Usage: codebase-memory-mcp remote-key <create|list|revoke|rotate> [options]\n");
    printf("  --store=PATH          Key store (default: cache/remote-auth.json)\n");
    printf("  create options: --principal=NAME --kind=user|ci|admin\n");
    printf("    --profile=analysis|scout --projects=A,B or *\n");
    printf("    --source-read --index --delete --admin\n");
    printf("  revoke/rotate: <key-id>\n");
    printf("  The plaintext key is printed once for create/rotate.\n");
}

static char *remote_key_strdup(const char *value) {
    if (!value) {
        return NULL;
    }
    size_t len = strlen(value);
    char *copy = malloc(len + 1U);
    if (copy) {
        memcpy(copy, value, len + 1U);
    }
    return copy;
}

static int run_remote_key(int argc, char **argv) {
    if (argc <= 0 || !argv || strcmp(argv[0], "--help") == 0 || strcmp(argv[0], "-h") == 0) {
        print_remote_key_help();
        return argc <= 0 ? 2 : 0;
    }
    const char *operation = argv[0];
    if (strcmp(operation, "create") != 0 && strcmp(operation, "list") != 0 &&
        strcmp(operation, "revoke") != 0 && strcmp(operation, "rotate") != 0) {
        fprintf(stderr, "remote-key: unknown operation: %s\n", operation);
        print_remote_key_help();
        return 2;
    }
    const char *store_path = NULL;
    char store_path_buf[CBM_SZ_2K];
    char principal_buf[CBM_REMOTE_PRINCIPAL_MAX] = "local-admin";
    char kind_buf[CBM_REMOTE_KIND_MAX] = "admin";
    char profile_buf[16] = "analysis";
    char *projects_buf = NULL;
    bool source_read = false;
    bool index_write = false;
    bool delete_write = false;
    bool admin = false;
    const char *key_id = NULL;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_remote_key_help();
            free(projects_buf);
            return 0;
        }
        if (strncmp(arg, "--store=", SLEN("--store=")) == 0) {
            store_path = arg + SLEN("--store=");
        } else if (strncmp(arg, "--principal=", SLEN("--principal=")) == 0) {
            snprintf(principal_buf, sizeof(principal_buf), "%s", arg + SLEN("--principal="));
        } else if (strncmp(arg, "--kind=", SLEN("--kind=")) == 0) {
            snprintf(kind_buf, sizeof(kind_buf), "%s", arg + SLEN("--kind="));
        } else if (strncmp(arg, "--profile=", SLEN("--profile=")) == 0) {
            snprintf(profile_buf, sizeof(profile_buf), "%s", arg + SLEN("--profile="));
        } else if (strncmp(arg, "--projects=", SLEN("--projects=")) == 0) {
            free(projects_buf);
            projects_buf = remote_key_strdup(arg + SLEN("--projects="));
        } else if (strcmp(arg, "--source-read") == 0) {
            source_read = true;
        } else if (strcmp(arg, "--index") == 0) {
            index_write = true;
        } else if (strcmp(arg, "--delete") == 0) {
            delete_write = true;
        } else if (strcmp(arg, "--admin") == 0) {
            admin = true;
        } else if (arg[0] != '-' && !key_id) {
            key_id = arg;
        } else {
            fprintf(stderr, "remote-key: unknown option: %s\n", arg);
            free(projects_buf);
            return 2;
        }
    }
    if (!store_path || !store_path[0]) {
        if (!cbm_remote_auth_default_path(store_path_buf, sizeof(store_path_buf))) {
            fprintf(stderr, "remote-key: cannot resolve default key store path\n");
            free(projects_buf);
            return 1;
        }
        store_path = store_path_buf;
    }
    cbm_mem_init(cbm_mem_ram_fraction_for_total(cbm_system_info().total_ram));
    cbm_remote_auth_store_t *store = cbm_remote_auth_store_open(store_path, true);
    if (!store) {
        fprintf(stderr, "remote-key: cannot open key store: %s\n", store_path);
        free(projects_buf);
        return 1;
    }
    int rc = 0;
    if (strcmp(operation, "list") == 0) {
        char *json = cbm_remote_auth_list_json(store);
        if (!json) {
            rc = 1;
        } else {
            puts(json);
            free(json);
        }
    } else if ((strcmp(operation, "revoke") == 0 || strcmp(operation, "rotate") == 0) && !key_id) {
        fprintf(stderr, "remote-key: %s requires a key id\n", operation);
        rc = 2;
    } else if (strcmp(operation, "revoke") == 0) {
        rc = cbm_remote_auth_revoke_key(store, key_id) == 0 ? 0 : 1;
    } else if (strcmp(operation, "rotate") == 0) {
        char *plaintext = NULL;
        char new_id[CBM_REMOTE_KEY_ID_LEN + 1];
        rc = cbm_remote_auth_rotate_key(store, key_id, &plaintext, new_id) == 0 ? 0 : 1;
        if (rc == 0) {
            printf("key_id=%s\nkey=%s\n", new_id, plaintext);
            memset(plaintext, 0, strlen(plaintext));
            free(plaintext);
        }
    } else {
        if (!projects_buf) {
            projects_buf = remote_key_strdup("*");
        }
        if (!projects_buf) {
            rc = 1;
        } else {
            const char *projects[64];
            size_t project_count = 0;
            char *cursor = projects_buf;
            while (cursor && *cursor && project_count < sizeof(projects) / sizeof(projects[0])) {
                projects[project_count++] = cursor;
                char *comma = strchr(cursor, ',');
                if (!comma) {
                    break;
                }
                *comma = '\0';
                cursor = comma + 1;
            }
            if (project_count == 0) {
                rc = 2;
            } else {
                if (strcmp(kind_buf, "admin") == 0) {
                    admin = true;
                    source_read = true;
                    index_write = true;
                    delete_write = true;
                }
                cbm_mcp_tool_profile_t profile = strcmp(profile_buf, "scout") == 0
                                                     ? CBM_MCP_TOOL_PROFILE_SCOUT
                                                     : CBM_MCP_TOOL_PROFILE_ANALYSIS;
                cbm_remote_key_options_t options = {
                    .principal = principal_buf,
                    .kind = kind_buf,
                    .tool_profile = profile,
                    .source_read = source_read,
                    .index_write = index_write,
                    .delete_write = delete_write,
                    .admin = admin,
                    .projects = projects,
                    .project_count = project_count,
                };
                char *plaintext = NULL;
                char new_id[CBM_REMOTE_KEY_ID_LEN + 1];
                rc = cbm_remote_auth_create_key(store, &options, &plaintext, new_id) == 0 ? 0 : 1;
                if (rc == 0) {
                    printf("key_id=%s\nkey=%s\n", new_id, plaintext);
                    memset(plaintext, 0, strlen(plaintext));
                    free(plaintext);
                }
            }
        }
    }
    cbm_remote_auth_store_close(store);
    free(projects_buf);
    return rc;
}

static int positive_env_int(const char *name, int fallback, int maximum) {
    char value_buf[64];
    const char *value = cbm_safe_getenv(name, value_buf, sizeof(value_buf), NULL);
    if (!value || value[0] == '\0')
        return fallback;
    char *end = NULL;
    long parsed = strtol(value, &end, 10);
    if (!end || *end != '\0' || parsed <= 0 || parsed > maximum)
        return fallback;
    return (int)parsed;
}

static int run_remote_mcp(int argc, char **argv) {
    char bind_buf[64];
    const char *bind_addr = cbm_safe_getenv("CBM_MCP_BIND", bind_buf, sizeof(bind_buf), "0.0.0.0");
    int port = positive_env_int("CBM_MCP_PORT", CBM_MCP_HTTP_DEFAULT_PORT, 65535);
    cbm_mcp_tool_profile_t profile = CBM_MCP_TOOL_PROFILE_ANALYSIS;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: codebase-memory-mcp serve [--bind=ADDR] [--port=N] "
                   "[--tool-profile=analysis|scout]\n");
            return 0;
        }
        if (strncmp(argv[i], "--bind=", SLEN("--bind=")) == 0) {
            bind_addr = argv[i] + SLEN("--bind=");
            if (bind_addr[0] == '\0') {
                fprintf(stderr, "codebase-memory-mcp: --bind requires an IPv4 address\n");
                return 2;
            }
            continue;
        }
        if (strncmp(argv[i], "--port=", SLEN("--port=")) == 0) {
            char *end = NULL;
            long parsed = strtol(argv[i] + SLEN("--port="), &end, 10);
            if (!end || *end != '\0' || parsed <= 0 || parsed >= MAIN_MAX_PORT) {
                fprintf(stderr, "codebase-memory-mcp: invalid remote MCP port\n");
                return 2;
            }
            port = (int)parsed;
            continue;
        }
        if (strcmp(argv[i], "--tool-profile=analysis") == 0) {
            profile = CBM_MCP_TOOL_PROFILE_ANALYSIS;
            continue;
        }
        if (strcmp(argv[i], "--tool-profile=scout") == 0) {
            profile = CBM_MCP_TOOL_PROFILE_SCOUT;
            continue;
        }
        fprintf(stderr, "codebase-memory-mcp: unknown serve option: %s\n", argv[i]);
        return 2;
    }

    char token_buf[1024];
    char auth_store_buf[CBM_SZ_2K];
    char audit_log_buf[CBM_SZ_2K];
    char trusted_proxies_buf[CBM_SZ_1K];
    const char *token = cbm_safe_getenv("CBM_MCP_AUTH_TOKEN", token_buf, sizeof(token_buf), NULL);
    const char *auth_store =
        cbm_safe_getenv("CBM_MCP_AUTH_STORE", auth_store_buf, sizeof(auth_store_buf), NULL);
    const char *audit_log =
        cbm_safe_getenv("CBM_MCP_AUDIT_LOG", audit_log_buf, sizeof(audit_log_buf), NULL);
    const char *trusted_proxies = cbm_safe_getenv("CBM_MCP_TRUSTED_PROXIES", trusted_proxies_buf,
                                                  sizeof(trusted_proxies_buf), "");
    if ((!token || strlen(token) < 32U) && (!auth_store || auth_store[0] == '\0')) {
        fprintf(stderr, "codebase-memory-mcp: set CBM_MCP_AUTH_TOKEN (32+ bytes) or "
                        "CBM_MCP_AUTH_STORE\n");
        return 2;
    }
    if (!audit_log || audit_log[0] == '\0') {
        fprintf(stderr, "codebase-memory-mcp: CBM_MCP_AUDIT_LOG is required\n");
        return 2;
    }

    cbm_mcp_http_config_t config = {
        .bind_addr = bind_addr,
        .port = port,
        .auth_token = token,
        .auth_store_path = auth_store,
        .audit_log_path = audit_log,
        .trusted_proxies = trusted_proxies,
        .session_ttl_sec = positive_env_int("CBM_MCP_SESSION_TTL_SEC",
                                            CBM_MCP_HTTP_DEFAULT_SESSION_TTL_SEC, 86400),
        .max_sessions =
            positive_env_int("CBM_MCP_MAX_SESSIONS", CBM_MCP_HTTP_DEFAULT_MAX_SESSIONS, 1024),
        .max_workers =
            positive_env_int("CBM_MCP_MAX_WORKERS", CBM_MCP_HTTP_DEFAULT_MAX_WORKERS, 256),
        .tool_profile = profile,
    };
    cbm_mem_init(cbm_mem_ram_fraction_for_total(cbm_system_info().total_ram));
    setup_signal_handlers();
    g_mcp_http_server = cbm_mcp_http_server_new(&config);
    if (!g_mcp_http_server) {
        fprintf(stderr,
                "codebase-memory-mcp: failed to start remote MCP server; check bind address, "
                "port, audit path, and token\n");
        return 1;
    }
    fprintf(stderr, "codebase-memory-mcp: remote MCP listening on %s:%d/mcp\n", bind_addr,
            cbm_mcp_http_server_port(g_mcp_http_server));
    char port_buf[16];
    snprintf(port_buf, sizeof(port_buf), "%d", cbm_mcp_http_server_port(g_mcp_http_server));
    cbm_log_info("mcp_http.start", "bind", bind_addr, "port", port_buf);
    int rc = cbm_mcp_http_server_run(g_mcp_http_server);
    cbm_mcp_http_server_free(g_mcp_http_server);
    g_mcp_http_server = NULL;
    return rc;
}

/* ── Main ───────────────────────────────────────────────────────── */

static bool open_console_browser(const char *url) {
#ifdef _WIN32
    wchar_t *wide_url = cbm_utf8_to_wide(url);
    if (!wide_url) {
        return false;
    }
    HINSTANCE result = ShellExecuteW(NULL, L"open", wide_url, NULL, NULL, SW_SHOWNORMAL);
    free(wide_url);
    return (INT_PTR)result > 32;
#else
#ifdef __APPLE__
    const char *const argv[] = {"open", url, NULL};
#else
    const char *const argv[] = {"xdg-open", url, NULL};
#endif
    return cbm_exec_no_shell(argv) == 0;
#endif
}

static int run_console(int argc, char **argv, const char *binary_path) {
    cbm_ui_config_t ui_cfg;
    cbm_ui_config_load(&ui_cfg);
    int port = ui_cfg.ui_port;
    bool open_browser = true;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: codebase-memory-mcp console [--port=N] [--no-open]\n");
            return 0;
        }
        if (strncmp(argv[i], "--port=", SLEN("--port=")) == 0) {
            char *end = NULL;
            long parsed = strtol(argv[i] + SLEN("--port="), &end, CBM_DECIMAL_BASE);
            if (!end || *end != '\0' || parsed <= 0 || parsed >= MAIN_MAX_PORT) {
                fprintf(stderr, "codebase-memory-mcp: invalid console port\n");
                return 2;
            }
            port = (int)parsed;
            continue;
        }
        if (strcmp(argv[i], "--no-open") == 0) {
            open_browser = false;
            continue;
        }
        fprintf(stderr, "codebase-memory-mcp: unknown console option: %s\n", argv[i]);
        return 2;
    }

    if (CBM_EMBEDDED_FILE_COUNT == 0) {
        fprintf(stderr,
                "codebase-memory-mcp: console requires the UI release asset; this binary was "
                "built without embedded UI resources\n");
        return 1;
    }

    cbm_mem_init(cbm_mem_ram_fraction_for_total(cbm_system_info().total_ram));
    cbm_http_server_set_binary_path(binary_path);
    cbm_ui_log_init();
    cbm_log_set_sink_ex(cbm_ui_log_append, CBM_LOG_SINK_TEE);
    cbm_diag_start();
    setup_signal_handlers();

    cbm_store_t *watch_store = cbm_store_open_memory();
    if (watch_store) {
        g_watcher = cbm_watcher_new(watch_store, watcher_index_fn, NULL);
        if (g_watcher) {
            (void)cbm_watcher_load_managed(g_watcher);
        }
    }

    g_http_server = cbm_http_server_new(port);
    if (!g_http_server) {
        fprintf(stderr, "codebase-memory-mcp: failed to start console on 127.0.0.1:%d\n", port);
        cbm_watcher_free(g_watcher);
        g_watcher = NULL;
        if (watch_store) {
            cbm_store_close(watch_store);
        }
        cbm_diag_stop();
        return 1;
    }
    cbm_http_server_set_watcher(g_http_server, g_watcher);
    char desktop_token[CBM_SZ_128];
    if (cbm_safe_getenv("CBM_DESKTOP_MCP_TOKEN", desktop_token, sizeof(desktop_token), NULL)) {
        if (!cbm_http_server_enable_desktop_mcp(g_http_server, desktop_token, g_watcher)) {
            fprintf(stderr, "codebase-memory-mcp: failed to initialize shared Desktop MCP\n");
            cbm_http_server_free(g_http_server);
            g_http_server = NULL;
            cbm_watcher_free(g_watcher);
            g_watcher = NULL;
            if (watch_store) {
                cbm_store_close(watch_store);
            }
            cbm_diag_stop();
            return 1;
        }
        cbm_desktop_clients_connect(cbm_get_home_dir(), binary_path,
                                    cbm_http_server_port(g_http_server), desktop_token);
    }

    cbm_thread_t watcher_tid;
    bool watcher_started = false;
    if (g_watcher && cbm_thread_create(&watcher_tid, 0, watcher_thread, g_watcher) == 0) {
        watcher_started = true;
    }

    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d", cbm_http_server_port(g_http_server));
    fprintf(stderr, "codebase-memory-mcp: console listening on %s\n", url);
    if (open_browser && !open_console_browser(url)) {
        fprintf(stderr, "codebase-memory-mcp: could not open a browser; open %s manually\n", url);
    }

    cbm_http_server_run(g_http_server);
    if (g_watcher) {
        cbm_watcher_stop(g_watcher);
    }
    if (watcher_started) {
        cbm_thread_join(&watcher_tid);
    }
    cbm_http_server_free(g_http_server);
    cbm_watcher_free(g_watcher);
    g_http_server = NULL;
    g_watcher = NULL;
    if (watch_store) {
        cbm_store_close(watch_store);
    }
    cbm_diag_stop();
    return 0;
}

/* Try to handle a subcommand (cli/install/uninstall/update/config/--version/--help).
 * Returns -1 if no subcommand matched, otherwise the exit code. */
static int handle_subcommand(int argc, char **argv) {
    /* First scan: global flags */
    for (int i = SKIP_ONE; i < argc; i++) {
        if (strcmp(argv[i], "--profile") == 0) {
            cbm_profile_enable();
        }
    }
    for (int i = SKIP_ONE; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0) {
            printf("codebase-memory-mcp %s\n", CBM_VERSION);
            return 0;
        }
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_help();
            return 0;
        }
        if (strcmp(argv[i], "cli") == 0) {
            cbm_mem_init(cbm_mem_ram_fraction_for_total(cbm_system_info().total_ram));
            return run_cli(argc - i - SKIP_ONE, argv + i + SKIP_ONE);
        }
        if (strcmp(argv[i], "serve") == 0) {
            return run_remote_mcp(argc - i - SKIP_ONE, argv + i + SKIP_ONE);
        }
        if (strcmp(argv[i], "console") == 0) {
            return run_console(argc - i - SKIP_ONE, argv + i + SKIP_ONE, argv[0]);
        }
        if (strcmp(argv[i], "hook-augment") == 0) {
            cbm_mem_init(cbm_mem_ram_fraction_for_total(cbm_system_info().total_ram));
            return cbm_cmd_hook_augment(argc - i - SKIP_ONE, argv + i + SKIP_ONE);
        }
        if (strcmp(argv[i], "install") == 0) {
            return cbm_cmd_install(argc - i - SKIP_ONE, argv + i + SKIP_ONE);
        }
        if (strcmp(argv[i], "uninstall") == 0) {
            return cbm_cmd_uninstall(argc - i - SKIP_ONE, argv + i + SKIP_ONE);
        }
        if (strcmp(argv[i], "update") == 0) {
            return cbm_cmd_update(argc - i - SKIP_ONE, argv + i + SKIP_ONE);
        }
        if (strcmp(argv[i], "config") == 0) {
            return cbm_cmd_config(argc - i - SKIP_ONE, argv + i + SKIP_ONE);
        }
        if (strcmp(argv[i], "remote-key") == 0) {
            return run_remote_key(argc - i - SKIP_ONE, argv + i + SKIP_ONE);
        }
    }
    return CBM_NOT_FOUND;
}

/* Parse --ui= and --port= flags. Returns true if config was modified. */
static bool parse_ui_flags(int argc, char **argv, cbm_ui_config_t *cfg, bool *explicit_enable) {
    bool changed = false;
    for (int i = SKIP_ONE; i < argc; i++) {
        if (strncmp(argv[i], "--ui=", SLEN("--ui=")) == 0) {
            cfg->ui_enabled = (strcmp(argv[i] + MAIN_FLAG_OFF, "true") == 0);
            if (explicit_enable && cfg->ui_enabled) {
                *explicit_enable = true;
            }
            changed = true;
        }
        if (strncmp(argv[i], "--port=", SLEN("--port=")) == 0) {
            int p = (int)strtol(argv[i] + MAIN_PORT_OFF, NULL, CBM_DECIMAL_BASE);
            if (p > 0 && p < MAIN_MAX_PORT) {
                cfg->ui_port = p;
                changed = true;
            }
        }
    }
    return changed;
}

/* Install platform-specific signal handlers. */
static void setup_signal_handlers(void) {
#ifdef _WIN32
    signal(SIGTERM, signal_handler);
    signal(SIGINT, signal_handler);
#else
    struct sigaction sa = {0};
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
#endif
}

#ifdef _WIN32
/* On Windows the CRT hands main() an argv encoded in the active ANSI code page, so a
 * non-ASCII CLI argument (e.g. a repo path like café_日本語_repo) is mangled before the
 * program ever sees it — the documented `cli index_repository "<json>"` then fails with
 * "repo_path is required" (#423/#20). Rebuild argv from the wide command line
 * (GetCommandLineW → CommandLineToArgvW) and convert each element to UTF-8 so the rest
 * of the program receives the same UTF-8 bytes it gets on POSIX. Returns a
 * NULL-terminated argv and sets *out_argc, or NULL on any failure (caller then keeps
 * the original narrow argv). The returned block lives for the whole process (argv must
 * stay valid until exit), so it is intentionally never freed. */
static char **cbm_win_utf8_argv(int *out_argc) {
    int wargc = 0;
    LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargv) {
        return NULL;
    }
    if (wargc <= 0) {
        LocalFree(wargv);
        return NULL;
    }
    char **u8argv = (char **)calloc((size_t)wargc + 1, sizeof(char *));
    if (!u8argv) {
        LocalFree(wargv);
        return NULL;
    }
    for (int i = 0; i < wargc; i++) {
        u8argv[i] = cbm_wide_to_utf8(wargv[i]);
        if (!u8argv[i]) {
            for (int j = 0; j < i; j++) {
                free(u8argv[j]);
            }
            free(u8argv);
            LocalFree(wargv);
            return NULL;
        }
    }
    LocalFree(wargv);
    *out_argc = wargc;
    return u8argv; /* NULL-terminated (calloc'd wargc+1) */
}
#endif /* _WIN32 */

int main(int argc, char **argv) {
    /* Defense-in-depth: bind tree-sitter and sqlite3 to mimalloc so a
     * correct binary does not rely on the fragile MI_OVERRIDE symbol override
     * (#424). MUST be the VERY FIRST statement: SQLITE_CONFIG_MALLOC has to run
     * before the first sqlite3_open* (cbm_mcp_server_new → cbm_store_open_memory
     * below opens sqlite early), else sqlite3_config returns SQLITE_MISUSE and
     * the bind is silently ignored. No-op in the test build. */
    cbm_alloc_init();
#ifdef _WIN32
    /* Replace the ANSI-code-page argv the CRT handed us with a UTF-8 argv rebuilt from
     * the wide command line, so non-ASCII CLI arguments survive (#423/#20). Falls back
     * to the original argv if the wide rebuild fails. Done after cbm_alloc_init (which
     * must stay the very first statement) but before argv is first read below. */
    {
        int win_argc = 0;
        char **win_argv = cbm_win_utf8_argv(&win_argc);
        if (win_argv) {
            argc = win_argc;
            argv = win_argv;
        }
    }
#endif
    /* #845: mark this process as the REAL binary so the index supervisor may
     * wrap index_repository in a worker subprocess. Must run before any
     * subcommand dispatch so MCP-server, CLI, and HTTP paths are all covered.
     * Embedders of cbm_mcp_handle_tool (test binaries) never mark themselves,
     * so they index in-process instead of re-invoking themselves as
     * `<self> cli --index-worker …` (recursive suite re-runs / spawn chains). */
    cbm_index_supervisor_mark_host();
    cbm_cli_set_version(CBM_VERSION);
    cbm_profile_init(); /* reads CBM_PROFILE env var, gates all prof macros */
    /* CBM_LOG_LEVEL support — distilled from #414 (closes #413). Apply before
     * the first log statement so the configured level governs all output. */
    cbm_log_init_from_env();
    int subcmd = handle_subcommand(argc, argv);
    if (subcmd >= 0) {
        return subcmd;
    }
    cbm_mcp_tool_profile_t tool_profile = CBM_MCP_TOOL_PROFILE_ALL;
    if (cbm_mcp_parse_tool_profile_args(argc, (const char *const *)argv, &tool_profile) != 0) {
        (void)fprintf(stderr, "codebase-memory-mcp: --tool-profile requires the supported value "
                              "'analysis' or 'scout'\n");
        return 2;
    }
    bool restricted_tool_profile = tool_profile != CBM_MCP_TOOL_PROFILE_ALL;

    /* Only the stdio server belongs to a launching client. Desktop console,
     * HTTP service and one-shot CLI commands have already been dispatched. */
#ifdef _WIN32
    parent_watchdog_t parent_watchdog = {0};
    start_parent_watchdog(&parent_watchdog);
#else
    /* main() outlives the watchdog (it joins before returning), so a stack
     * local is a valid lifetime for the thread's argument. */
    pid_t initial_ppid = getppid();
    cbm_thread_t parent_watchdog_tid;
    bool parent_watchdog_started = false;
    if (cbm_thread_create(&parent_watchdog_tid, PARENT_WATCHDOG_STACK_SIZE, parent_watchdog_thread,
                          &initial_ppid) == 0) {
        parent_watchdog_started = true;
    } else {
        cbm_log_warn("parent.watchdog.unavailable", "reason", "thread_create_failed");
    }
#endif

    /* Default: MCP server on stdio */
    cbm_mem_init(cbm_mem_ram_fraction_for_total(cbm_system_info().total_ram));
    /* Store binary path for subprocess spawning + hook log sink */
    cbm_http_server_set_binary_path(argv[0]);
    cbm_log_set_sink_ex(cbm_ui_log_append, CBM_LOG_SINK_TEE);
    cbm_log_info("server.start", "version", CBM_VERSION);
    cbm_diag_start(); /* starts if CBM_DIAGNOSTICS=1 */

    /* Parse --ui and --port flags (persisted config) */
    cbm_ui_config_t ui_cfg;
    cbm_ui_config_load(&ui_cfg);
    bool explicit_ui_enable = false;
    if (!restricted_tool_profile && parse_ui_flags(argc, argv, &ui_cfg, &explicit_ui_enable)) {
        cbm_ui_config_save(&ui_cfg);
    }
    if (!explicit_ui_enable) {
        /* A persisted UI preference must not make every stdio MCP session
         * start another watcher and HTTP listener. The Desktop owns the
         * explicit `console` process; stdio UI remains an opt-in legacy mode. */
        ui_cfg.ui_enabled = false;
    }
    /* If the user explicitly asked for the UI but this binary has no embedded
     * frontend, the HTTP server can never start (see below). The warning that
     * covers this goes to the log sink, which a user running `--ui=true` on a
     * terminal won't see — so tell them plainly on stderr why nothing happens
     * and which build to use (#350). */
    if (explicit_ui_enable && CBM_EMBEDDED_FILE_COUNT == 0) {
        (void)fprintf(stderr,
                      "codebase-memory-mcp: --ui requested, but this binary was built without the "
                      "embedded UI, so the HTTP server will not start.\n"
                      "Use the UI release asset (codebase-memory-mcp-ui) or rebuild with: "
                      "make -f Makefile.cbm cbm-with-ui\n");
    }

    setup_signal_handlers();

    /* Open config store for runtime settings */
    char config_dir[CBM_SZ_1K];
    const char *cfg_home = cbm_get_home_dir();
    cbm_config_t *runtime_config = NULL;
    if (cfg_home && !restricted_tool_profile) {
        snprintf(config_dir, sizeof(config_dir), "%s", cbm_resolve_cache_dir());
        runtime_config = cbm_config_open(config_dir);
    }

    /* Create MCP server */
    g_server = cbm_mcp_server_new(NULL);
    if (!g_server) {
        cbm_log_error("server.err", "msg", "failed to create server");
        cbm_config_close(runtime_config);
#ifdef _WIN32
        stop_parent_watchdog(&parent_watchdog);
#else
        if (parent_watchdog_started) {
            atomic_store(&g_shutdown, 1);
            cbm_thread_join(&parent_watchdog_tid);
        }
#endif
        return SKIP_ONE;
    }
    cbm_mcp_server_set_tool_profile(g_server, tool_profile);

    /* Create and start watcher in background thread */
    /* Initialize log mutex before any threads are created */
    cbm_ui_log_init();

    cbm_store_t *watch_store = NULL;
    if (!restricted_tool_profile) {
        watch_store = cbm_store_open_memory();
        g_watcher = cbm_watcher_new(watch_store, watcher_index_fn, NULL);
        (void)cbm_watcher_load_managed(g_watcher);
        /* Wire watcher + config into MCP server for session auto-index. */
        cbm_mcp_server_set_watcher(g_server, g_watcher);
        cbm_mcp_server_set_config(g_server, runtime_config);
    }
    cbm_thread_t watcher_tid;
    bool watcher_started = false;

    if (g_watcher) {
        if (cbm_thread_create(&watcher_tid, 0, watcher_thread, g_watcher) == 0) {
            watcher_started = true;
        }
    }

    /* Optionally start HTTP UI server in background thread */
    cbm_thread_t http_tid;
    bool http_started = false;

    if (cbm_mcp_tool_profile_allows_http(tool_profile) && ui_cfg.ui_enabled &&
        CBM_EMBEDDED_FILE_COUNT > 0) {
        g_http_server = cbm_http_server_new(ui_cfg.ui_port);
        if (g_http_server) {
            cbm_http_server_set_watcher(g_http_server, g_watcher);
            if (cbm_thread_create(&http_tid, 0, http_thread, g_http_server) == 0) {
                http_started = true;
            }
        }
    } else if (cbm_mcp_tool_profile_allows_http(tool_profile) && ui_cfg.ui_enabled &&
               CBM_EMBEDDED_FILE_COUNT == 0) {
        cbm_log_warn("ui.no_assets", "hint", "rebuild with: make -f Makefile.cbm cbm-with-ui");
    }

    /* Run MCP event loop (blocks until EOF or signal) */
    int rc = cbm_mcp_server_run(g_server, stdin, stdout);
    atomic_store(&g_shutdown, 1); /* unblock the watchdog poll loop */

    /* Shutdown */
    cbm_log_info("server.shutdown");

#ifndef _WIN32
    if (parent_watchdog_started) {
        cbm_thread_join(&parent_watchdog_tid);
    }
#endif

    if (http_started) {
        cbm_http_server_stop(g_http_server);
        cbm_thread_join(&http_tid);
        cbm_http_server_free(g_http_server);
        g_http_server = NULL;
    }

    if (watcher_started) {
        cbm_watcher_stop(g_watcher);
        cbm_thread_join(&watcher_tid);
    }
    /* An auto-index thread may still register its project on completion.
     * Join it while both the watcher and its config are still valid. */
    cbm_mcp_server_free(g_server);
    g_server = NULL;
    cbm_watcher_free(g_watcher);
    if (watch_store) {
        cbm_store_close(watch_store);
    }
    cbm_config_close(runtime_config);

    g_watcher = NULL;
    cbm_diag_stop();
#ifdef _WIN32
    stop_parent_watchdog(&parent_watchdog);
#endif

    return rc;
}
