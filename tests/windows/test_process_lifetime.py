"""Exercise Windows stdio client death and index-worker ownership on a real binary."""

import contextlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

if os.name == "nt":
    import _winapi


@contextlib.contextmanager
def owned_child(pid):
    # Hold the original process object, not just a PID that could be reused.
    process_terminate = 1
    handle = _winapi.OpenProcess(_winapi.SYNCHRONIZE | process_terminate, False, pid)
    try:
        yield handle
    finally:
        if _winapi.WaitForSingleObject(handle, 0) == _winapi.WAIT_TIMEOUT:
            _winapi.TerminateProcess(handle, 1)
            _winapi.WaitForSingleObject(handle, 5000)
        _winapi.CloseHandle(handle)


def wait_for(log, pattern, parent):
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline:
        match = re.search(pattern, log.read_bytes())
        if match:
            return match
        if parent.poll() is not None:
            break
        time.sleep(0.01)
    raise AssertionError(f"missing {pattern!r} in {log.read_bytes()[-800:]!r}")


@contextlib.contextmanager
def launch(command, root, env, log):
    with log.open("wb") as output:
        proc = subprocess.Popen(command, cwd=root, env=env, stdin=subprocess.PIPE,
                                stdout=output, stderr=output)
        try:
            yield proc
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.wait(10)
            proc.stdin.close()


def check_stdio(binary, root, env):
    # This test keeps a duplicate of the pipe writer open when the client's
    # process dies. An EOF-only implementation would wait forever.
    wrapper = (
        "import subprocess,sys; "
        "p=subprocess.Popen([sys.argv[1], '--tool-profile=scout']); "
        "print('server_pid='+str(p.pid),flush=True); p.wait()"
    )
    log = root / "stdio.log"
    with launch([sys.executable, "-c", wrapper, binary], root, env, log) as client:
        pid = int(wait_for(log, rb"server_pid=(\d+)\r?\n", client)[1])
        with owned_child(pid) as server:
            client.stdin.write(b'{"jsonrpc":"2.0","id":17,"method":"ping"}\n')
            client.stdin.flush()
            wait_for(log, rb'"id":\s*17\b', client)
            assert _winapi.WaitForSingleObject(server, 100) == _winapi.WAIT_TIMEOUT
            client.kill()
            client.wait(10)
            assert _winapi.WaitForSingleObject(server, 5000) == _winapi.WAIT_OBJECT_0, (
                "stdio server outlived its client with stdin still open")
    print("PASS: stdio server exited on parent death without EOF")


def check_worker(binary, root, env):
    repo = root / "项目"
    repo.mkdir()
    # Leave enough work to observe a live worker, even on a fast CI host.
    for i in range(160):
        (repo / f"file{i}.py").write_text("".join(
            f"def example_{i}_{j}(): return {j}\n" for j in range(40)), encoding="utf-8")
    command = [binary, "cli", "index_repository", json.dumps(
        {"repo_path": str(repo), "mode": "fast", "name": "worker-test"})]
    log = root / "index.log"
    with launch(command, root, env, log) as supervisor:
        pid = int(wait_for(log, rb"index\.supervisor\.spawn worker_pid=(\d+)\r?\n", supervisor)[1])
        with owned_child(pid) as worker:
            assert _winapi.WaitForSingleObject(worker, 0) == _winapi.WAIT_TIMEOUT
            supervisor.kill()
            supervisor.wait(10)
            assert _winapi.WaitForSingleObject(worker, 5000) == _winapi.WAIT_OBJECT_0, (
                "worker outlived its supervisor")
            response = Path(env["CBM_CACHE_DIR"]) / "logs" / f".worker-{supervisor.pid}.response"
            assert not response.exists(), "orphan continued to publish an index result"
    # A fresh supervisor should be able to run, reap and clean up in the same cache.
    with launch(command, root, env, log) as supervisor:
        assert supervisor.wait(60) == 0, log.read_bytes()[-800:]
        assert log.read_bytes().count(b"index.supervisor.reap outcome=clean") == 1
        assert not list(response.parent.glob(f".worker-{supervisor.pid}.*"))
    print("PASS: index worker stopped with its supervisor and a new index completed")


def main(binary):
    with tempfile.TemporaryDirectory(prefix="cbm-lifetime-") as sandbox:
        root = Path(sandbox)
        env = {k: os.environ[k] for k in ("PATH", "SystemRoot", "WINDIR", "COMSPEC", "PATHEXT")
               if k in os.environ}
        env.update(HOME=sandbox, USERPROFILE=sandbox, TEMP=sandbox, TMP=sandbox, TMPDIR=sandbox,
                   CODEX_HOME=str(root / ".codex"), CBM_CACHE_DIR=str(root / "缓存"),
                   CBM_WORKERS="2", CBM_INDEX_SUPERVISOR="1")
        check_stdio(binary, root, env)
        check_worker(binary, root, env)


if __name__ == "__main__":
    if os.name != "nt":
        sys.exit("Windows only")
    main(Path(sys.argv[1]).resolve())
