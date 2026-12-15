"""Check the graph after full and incremental indexing, below and above the parallel threshold."""
import contextlib
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile


CPP = r'''#include "ops.hpp"
void Head() {}
void Middle() {
    const wchar_t* s = L"line 0\r\n\
line 1\r\n";
}
int after_one() {
    Ops o;
    return o.run(3);
}
void Trailer() {}
'''

FILES = {
    "package.json": '{"name":"fixture","dependencies":{"ws":"1","connect":"1"}}',
    "tsconfig.json": '{"compilerOptions":{"baseUrl":".","paths":{"@app/*":["src/*"]}}}',
    "src/server/index.ts": """import { WebSocketServer } from 'ws';
import connect from 'connect';
import { readFileSync } from 'fs';
import App from './App.vue';
import Widget from './Widget.vue';
import { CatService } from '@app/cats/cat.service';
import { local } from './util';
export function run() {
    connect(); readFileSync(); local(); new WebSocketServer(); new CatService();
    return [App, Widget];
}
""",
    "src/server/ws.ts": "export class WebSocketServer {}",
    "src/client/connect.ts": "export function connect() {}",
    "src/server/fs.ts": "export function readFileSync() {}",
    "src/server/util.ts": "export function local() {}",
    "src/cats/cat.service.ts": "export class CatService {}",
    "src/other/service.ts": "export function service() {}",
    "src/tests/app.spec.ts": "export function App() {}",
    "src/server/Widget.vue": "<template><div /></template>",
    "pair.h": """typedef struct WidgetConfig WidgetConfig;
typedef struct PairItem PairItem;
WidgetConfig *buildPair(WidgetConfig *args);
extern PairItem *item;
""",
    "pair.c": """#include "pair.h"
struct PairItem { int other; };
struct WidgetConfig { int width; };
WidgetConfig *buildPair(WidgetConfig *args) { return args; }
""",
    "work.go": """package example
func Work() { for i := 0; i < 10; i++ { Inner() } }
""",
    "inner.go": "package example\nfunc Inner() { for i := 0; i < 10; i++ {} }\n",
    "ops.hpp": "struct Ops { int run(int x) { return x; } };\n",
    "api/OrderApi.java": 'package api;\npublic interface OrderApi {\n'
                         '    @GET("v1/orders/{id}") Order getOrder(String id);\n}\n',
    "api/Books.kt": 'package api\ninterface Books {\n'
                    '    @GET("v1/books/{id}")\n    fun book(id: String): String\n}\n',
    "api/Resource.java": 'package api;\n@Path("api/") interface Resource {\n'
                         '    @GET @Path("/resource") String getResource();\n'
                         '    @Path("health") @HEAD String health();\n'
                         '    @Path("sub") String sub();\n}\n',
    "api/Controller.java": 'package api;\nclass Controller {\n'
                           '    @GET("/server") String controller() { return ""; }\n}\n',
    "src/main/java/demo/repo/Alpha.java": ("package demo.repo;\n"
                                            "public interface Alpha { interface Custom {} }\n"),
    "src/main/java/demo/repo/Beta.java": ("package demo.repo;\n"
                                           "public interface Beta { interface Custom {} }\n"),
    "alt/Beta.java": "package other;\npublic interface Beta { interface Custom {} }\n",
    "app/Impl.java": ("package app;\nimport demo.repo.Beta.Custom;\n"
                      "public class Impl implements Custom {}\n"),
    "app/Another.java": ("package app;\nimport other.Beta.Custom;\n"
                         "public class Another implements Custom {}\n"),
    "app/External.java": ("package app;\nimport vendor.Beta.Custom;\n"
                          "public class External implements Custom {}\n"),
    "deploy/helm/values.yaml": "replicas: 1\n",
    "deployed/start.sh": "#!/bin/sh\nexit 0\n",
    "deploy/copied.py": "def copied(): pass\n",
    "deploy/package.json": '{"name":"copy"}',
    # The scanner must terminate at EOF even inside the COBOL prefix columns.
    "prefix.cob": "X",
    "prefix.cbl": "12345",
    "good.cob": ("       IDENTIFICATION DIVISION.\n       PROGRAM-ID. HELLO.\n"
                 "       PROCEDURE DIVISION.\n           STOP RUN."),
    "jobs.cpp": """void spawn_child() {}
struct JobRunner { void run() { spawn_child(); } };
struct Other { void run() {} };
""",
    "go.mod": "module example.com/client\n\ngo 1.22\n",
    "client.go": """package example
import h "net/http"
func probe() { h.Head("https://payments/v1/probe") }
func shared() { h.DefaultClient.Get("https://payments/v1/shared") }
func join(base string) { h.Get(base + "/v1/join") }
func encoded() { h.PostForm("/v1/form", nil) }
""",
    "local/http/http.go": "package http\nfunc Get(url string) {}\n",
    "other/own.go": """package other
import "example.com/client/local/http"
func own() { http.Get("https://payments/v1/own") }
""",
    "calls.go": """package example
func Helper(s string) string { return s }
func Main() {
    Helper("first")
    Helper("second")
}
""",
    "auth.py": "def get_current_user(token: str):\n    return token\n",
    "routes.py": """from fastapi import Depends
from auth import get_current_user

def get_profile(user = Depends(get_current_user)):
    return user
""",
    "src/Elsewhere.tsx": """export function submitForm(v: string) { return v; }
export function setOpen(v: boolean) { return v; }
export function onDone() { return true; }
""",
    "src/Caller.tsx": """import { useCallback, useState } from 'react';
export function Caller() {
    const [open, setOpen] = useState(false);
    const submitForm = useCallback(async (v: string) => v.length, []);
    const localStep = () => 1;
    const go = () => {
        void submitForm('x');
        setOpen(!open);
        localStep();
    };
    return <button onClick={go} />;
}
export function useRunner(onDone: () => void) {
    const finish = () => { onDone(); };
    return finish;
}
""",
    "src/NoBinding.tsx": "export function callsUnbound() { return submitForm('y'); }\n",
    "app/env/settings.py": "def setting(): pass\n",
    "virtual/env/pyvenv.cfg": "home = venv\n",
    "virtual/env/ignored.py": "def ignored(): pass\n",
    "kept/deploy/retained.py": "def retained(): pass\n",
    "ignored/deploy/values.yaml": "ignore: true\n",
    ".cbmignore": "!kept/deploy/\nignored/\n",
}
EDGES = """SELECT s.name, e.type, t.label, t.name, t.file_path, e.properties
           FROM edges e JOIN nodes s ON s.id=e.source_id JOIN nodes t ON t.id=e.target_id
           WHERE s.file_path = ?"""


def check_pair(db):
    # The .c and .h share one Module. Both type references come from the header.
    refs = db.execute("""SELECT t.name FROM edges e
                         JOIN nodes s ON s.id=e.source_id JOIN nodes t ON t.id=e.target_id
                         WHERE s.label='Module' AND s.file_path IN ('pair.c', 'pair.h')
                         AND e.type='USAGE' AND t.label='Class' ORDER BY t.name""").fetchall()
    assert refs == [("PairItem",), ("WidgetConfig",)], refs


def check(db, incremental):
    check_pair(db)
    metadata = dict(db.execute("""SELECT file_path, json_extract(properties, '$.extension')
                                  FROM nodes WHERE label='File' AND
                                  file_path IN ('pair.c', 'pair.h', 'inner.go', 'extra/deep/notes.md')"""))
    assert metadata["pair.c"] == ".c" and metadata["pair.h"] == ".h", metadata
    assert metadata["inner.go"] == ".go", metadata
    if incremental:
        assert metadata["extra/deep/notes.md"] == ".md", metadata
        chain = db.execute("""SELECT a.label, b.file_path, c.file_path, d.file_path, e.label
                             FROM edges x JOIN nodes a ON a.id=x.source_id JOIN nodes b ON b.id=x.target_id
                             JOIN edges y ON y.source_id=b.id JOIN nodes c ON c.id=y.target_id
                             JOIN edges z ON z.source_id=c.id JOIN nodes d ON d.id=z.target_id
                             JOIN edges w ON w.source_id=d.id JOIN nodes e ON e.id=w.target_id
                             WHERE x.type='CONTAINS_FOLDER' AND y.type='CONTAINS_FOLDER'
                             AND z.type='CONTAINS_FILE' AND w.type='HAS_DOCUMENT'
                             AND d.file_path='extra/deep/notes.md'""").fetchall()
        assert len(chain) == 1 and chain[0][0] in ("Branch", "Project"), chain
        assert chain[0][1:] == ("extra", "extra/deep", "extra/deep/notes.md", "Document"), chain
    # Only the callee was edited. Retained callers also need fresh metrics.
    depths = db.execute("""SELECT name, json_extract(properties, '$.transitive_loop_depth')
                           FROM nodes WHERE label='Function' AND name IN ('Work', 'Inner')
                           ORDER BY name""").fetchall()
    assert depths == [("Inner", 0 if incremental else 1), ("Work", 1 if incremental else 2)], depths
    bases = sorted((caller, kind, path)
                   for file in ("app/Impl.java", "app/Another.java", "app/External.java")
                   for caller, kind, _, _, path, _ in db.execute(EDGES, (file,))
                   if kind in ("IMPLEMENTS", "INHERITS"))
    assert bases == [("Another", "IMPLEMENTS", "alt/Beta.java"),
                     ("Impl", "IMPLEMENTS", "src/main/java/demo/repo/Beta.java")], bases
    meta = json.loads(db.execute("SELECT properties FROM nodes WHERE label='File' "
                                 "AND file_path='alt/Beta.java'").fetchone()[0])
    assert meta["package"] == "other" and meta["extension"] == ".java", meta
    http = {(s, t, json.loads(props).get("method")) for s, kind, _, t, _, props
            in db.execute(EDGES, ("client.go",)) if kind == "HTTP_CALLS"}
    assert http == {("probe", "https://payments/v1/probe", "HEAD"),
                    ("shared", "https://payments/v1/shared", "GET"),
                    ("join", "/v1/join", "GET"), ("encoded", "/v1/form", "POST")}, http
    own = [(kind, path) for s, kind, _, _, path, _ in db.execute(EDGES, ("other/own.go",))
           if s == "own" and kind in ("HTTP_CALLS", "CALLS", "HANDLES")]
    assert own == [("CALLS", "local/http/http.go")], own
    dependencies = [(s, t, path, json.loads(props).get("strategy")) for s, kind, _, t, path, props
                    in db.execute(EDGES, ("routes.py",)) if kind == "CALLS" and t == "get_current_user"]
    assert dependencies == [("get_profile", "get_current_user", "auth.py", "fastapi_depends")], dependencies
    caller = [(s, t, path) for s, kind, _, t, path, _ in db.execute(EDGES, ("src/Caller.tsx",))
              if kind == "CALLS"]
    assert not any(path == "src/Elsewhere.tsx" for _, _, path in caller), caller
    assert ("go", "localStep", "src/Caller.tsx") in caller, caller
    assert any(s == "callsUnbound" and kind == "CALLS" and t == "submitForm"
               for s, kind, _, t, _, _ in db.execute(EDGES, ("src/NoBinding.tsx",)))
    calls = [json.loads(props) for s, kind, _, t, _, props in db.execute(EDGES, ("calls.go",))
             if s == "Main" and t == "Helper" and kind == "CALLS"]
    assert len(calls) == 1 and calls[0].get("line") == 4, calls
    assert calls[0]["args"][0]["v"] == "first", calls
    modules = db.execute(EDGES, ("src/server/index.ts",)).fetchall()
    imports = {(name, label, path) for _, kind, label, name, path, _ in modules if kind == "IMPORTS"}
    assert {("ws", "ExternalPackage", ""), ("fs", "ExternalPackage", ""),
            ("connect", "ExternalPackage", "")} <= imports, imports
    assert {"src/cats/cat.service.ts", "src/server/Widget.vue", "src/server/util.ts"} <= {
        path for _, _, path in imports
    }, imports
    assert {path for _, kind, _, _, path, _ in modules if kind in ("IMPORTS", "CALLS")}.isdisjoint(
        {"src/server/ws.ts", "src/server/fs.ts", "src/client/connect.ts", "src/tests/app.spec.ts"}
    ), modules
    assert {"CatService", "local"} <= {name for _, kind, _, name, _, _ in modules if kind == "CALLS"}
    for file, name, endpoint in [("api/OrderApi.java", "getOrder", "/v1/orders/{id}"),
                                 ("api/Books.kt", "book", "/v1/books/{id}")]:
        routes = [(kind, target) for caller, kind, _, target, _, _ in db.execute(EDGES, (file,))
                  if caller == name and kind in ("HANDLES", "HTTP_CALLS")]
        assert routes == [("HTTP_CALLS", endpoint)], (file, routes)
    handles = sorted((caller, target) for caller, kind, _, target, _, _
                     in db.execute(EDGES, ("api/Resource.java",)) if kind == "HANDLES")
    assert handles == [("getResource", "/api/resource"), ("health", "/api/health")], handles
    for file in ("api/Resource.java", "api/Controller.java"):
        kinds = {kind for _, kind, _, _, _, _ in db.execute(EDGES, (file,))}
        assert "HANDLES" in kinds and "HTTP_CALLS" not in kinds, (file, kinds)
    paths = {p for (p,) in db.execute("SELECT file_path FROM nodes WHERE label='File'")}
    assert {"prefix.cob", "prefix.cbl", "good.cob"} <= paths, paths
    assert db.execute("SELECT count(*) FROM nodes WHERE file_path='good.cob' "
                      "AND label NOT IN ('File', 'Module')").fetchone()[0] > 0
    assert {"deploy/helm/values.yaml", "deployed/start.sh", "app/env/settings.py",
            "kept/deploy/retained.py"} <= paths, paths
    assert paths.isdisjoint({"deploy/copied.py", "deploy/package.json", "virtual/env/ignored.py",
                             "ignored/deploy/values.yaml"}), paths
    assert ("deploy/helm/extra.yaml" in paths) == incremental
    for file in ("lf.cpp", "crlf.cpp"):
        positions = db.execute("SELECT name,start_line,end_line FROM nodes WHERE file_path=? "
                               "AND label='Function' ORDER BY start_line", (file,)).fetchall()
        expected = [("Head", 2, 2), ("Middle", 3, 6), ("after_one", 7, 10), ("Trailer", 11, 11)]
        if incremental and file == "crlf.cpp":
            expected.append(("Added", 12, 12))
        assert positions == expected, (file, positions)
        # The full index resolves cross-file LSP. An incremental pass retains
        # those edges for unchanged callers and reparses the edited CRLF file.
        if not incremental or file == "lf.cpp":
            edges = db.execute(EDGES, (file,)).fetchall()
            assert any(caller == "after_one" and kind == "CALLS" and path == "ops.hpp" and
                       name == "run" and json.loads(props).get("strategy", "").startswith("lsp")
                       for caller, kind, _, name, path, props in edges), (file, edges)


def index(binary, repo, cache, env, incremental, parallel):
    result = subprocess.run([binary, "cli", "index_repository"],
                            input=json.dumps({"repo_path": str(repo), "mode": "full"}).encode(),
                            capture_output=True, env=env, check=True, timeout=90)
    info = json.loads(result.stdout)
    assert info["status"] == "indexed", info
    routes = [line.split(b"path=", 1)[1].split()[0] for line in result.stderr.splitlines()
              if b"msg=pipeline.route path=" in line]
    if incremental:
        assert routes == [b"incremental"], routes
    else:
        assert routes in ([b"full"], [b"mode_change_reindex", b"full"]), routes
    mode = b"parallel" if parallel else b"sequential"
    phase = b"incremental" if incremental else b"pipeline"
    assert b"msg=" + phase + b".mode mode=" + mode in result.stderr, mode
    database = cache / (info["project"] + ".db")
    return info, database


def isolated_env(root, cache):
    env = {k: os.environ[k] for k in ("PATH", "SystemRoot", "WINDIR", "COMSPEC", "PATHEXT",
                                       "LD_LIBRARY_PATH", "DYLD_LIBRARY_PATH") if k in os.environ}
    # Run the production CLI in-process so its pipeline route is visible on stderr.
    env.update(CBM_WORKERS="4", CBM_CACHE_DIR=str(cache), CBM_INDEX_SUPERVISOR="0",
               CBM_LOG_LEVEL="info", CBM_LOG_FORMAT="text", HOME=str(root), USERPROFILE=str(root),
               TMP=str(root), TEMP=str(root), TMPDIR=str(root))
    return env


def check_publication(binary, root):
    """Use only this disposable cache for the controlled write and held locks."""
    repo = root / "工程"
    cache = root / "缓存"
    repo.mkdir()
    cache.mkdir()
    env = isolated_env(root, cache)
    (repo / "a.py").write_bytes(b"def first(): return 1\n")
    (repo / "b.py").write_bytes(b"def other(): pass\n")
    _, database = index(binary, repo, cache, env, incremental=False, parallel=False)
    with contextlib.closing(sqlite3.connect(database.as_uri() + "?mode=rw", uri=True)) as db:
        db.execute("INSERT INTO project_summaries SELECT name, '架构决定', 'source', 'a', 'b' "
                   "FROM projects")
        db.commit()

        def verify(name):
            assert db.execute("PRAGMA integrity_check").fetchone() == ("ok",)
            assert db.execute("SELECT name FROM nodes WHERE file_path='a.py' "
                              "AND label='Function'").fetchall() == [(name,)]
            assert db.execute("SELECT summary, source_hash, created_at, updated_at "
                              "FROM project_summaries").fetchall() == [("架构决定", "source", "a", "b")]
            assert not list(cache.glob("*.index-*"))

        old = "first"
        for replace_all, new in ((False, "modified"), (True, "rebuilt")):
            if replace_all:
                # Force a full rebuild by exceeding the new-file threshold.
                for i in range(3):
                    (repo / f"more{i}.py").write_bytes(f"def more{i}(): pass\n".encode())
            (repo / "a.py").write_bytes(f"def {new}(): return 9999\n".encode())
            db.execute("BEGIN IMMEDIATE")
            failed = subprocess.run([binary, "cli", "index_repository"],
                                    input=json.dumps({"repo_path": str(repo), "mode": "full"}).encode(),
                                    capture_output=True, env=env, timeout=90)
            assert failed.returncode and b"publish_failed" in failed.stderr, failed.stderr[-800:]
            db.rollback()
            verify(old)

            # Hold a read transaction over a successful publication. Keep
            # seeing its old snapshot until we start a fresh transaction.
            db.execute("BEGIN")
            verify(old)
            _, current = index(binary, repo, cache, env, incremental=not replace_all, parallel=False)
            assert current == database
            verify(old)
            db.rollback()
            verify(new)
            old = new
    print("incremental and full rebuilds preserve the previous index on failure and retry")


def run(binary, root, padding):
    repo = root / "工程"
    cache = root / "缓存"
    cache.mkdir()
    files = {**FILES, "lf.cpp": CPP, "crlf.cpp": CPP.replace("\n", "\r\n")}
    for i in range(padding):
        files[f"pad/f{i}.ts"] = f"export const v{i} = {i};\n"
    for name, value in files.items():
        target = repo / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(value.encode())
    env = isolated_env(root, cache)
    for incremental in (False, True):
        if incremental:
            (repo / "extra/deep").mkdir(parents=True)
            (repo / "extra/deep/notes.md").write_text("# Release notes\n")
            (repo / "deploy/helm/extra.yaml").write_text("replicas: 2\n")
            with (repo / "crlf.cpp").open("ab") as source:
                source.write(b"void Added() {}\r\n")
            (repo / "inner.go").write_bytes(b"package example\nfunc Inner() {}\n")
            changed = ["pair.c", "app/Impl.java", "app/Another.java", "app/External.java",
                       "client.go", "other/own.go", "calls.go", "routes.py", "src/Caller.tsx", "src/NoBinding.tsx",
                       "deploy/helm/values.yaml", "src/server/index.ts", "api/Books.kt",
                       "api/OrderApi.java", "api/Resource.java", "api/Controller.java"]
            for name in changed + [f"pad/f{i}.ts" for i in range(padding)]:
                with (repo / name).open("ab") as change:
                    change.write(b"\n")
        info, database = index(binary, repo, cache, env, incremental, bool(padding))
        with contextlib.closing(sqlite3.connect(database.as_uri() + "?mode=ro", uri=True)) as db:
            check(db, incremental)
        for name in ("JobRunner.run", "JobRunner::run"):
            args = {"project": info["project"], "function_name": name, "direction": "outbound"}
            trace = subprocess.run([binary, "cli", "trace_path"], input=json.dumps(args).encode(),
                                   capture_output=True, env=env, check=True, timeout=30)
            assert b"spawn_child" in trace.stdout, (name, trace.stdout)
        query = {"project": info["project"],
                 "query": "MATCH (f:Function) WHERE NOT f.name =~ '.*Order(' RETURN f.name"}
        warning = subprocess.run([binary, "cli", "query_graph"], input=json.dumps(query).encode(),
                                 capture_output=True, env=env, check=True, timeout=30)
        assert b"Invalid =~ regex" in warning.stdout, warning.stdout
        print(f"padding={padding}, {'incremental' if incremental else 'full'} graph verified")

    # Delete only the .c owner. The surviving .h must repopulate its shared module.
    (repo / "pair.c").unlink()
    _, database = index(binary, repo, cache, env, incremental=True, parallel=False)
    with contextlib.closing(sqlite3.connect(database.as_uri() + "?mode=ro", uri=True)) as db:
        check_pair(db)
        assert not db.execute("SELECT 1 FROM nodes WHERE file_path='pair.c'").fetchone()
        assert db.execute("PRAGMA integrity_check").fetchone() == ("ok",)
    print(f"padding={padding}, source deletion verified")


if __name__ == "__main__":
    for padding in (0, 60):
        with tempfile.TemporaryDirectory(prefix="cbm-index-regression-") as tmp:
            run(Path(sys.argv[1]).resolve(), Path(tmp).resolve(), padding)
    with tempfile.TemporaryDirectory(prefix="cbm-publish-regression-") as tmp:
        check_publication(Path(sys.argv[1]).resolve(), Path(tmp).resolve())
