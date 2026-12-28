"""Build plugins in isolation, then run their Automation tests in ONE editor process.

All writable plugin copies are scoped to engine version + profile. No shared testbed is edited.
Python stdlib only; the host OS's UE toolchain (Windows, macOS or Linux). See docs/EXTENSION-MONOREPO.md.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import signal
import socket
import subprocess
import sys
import textwrap
import time

import connection_smoke as smoke
from editor_watch import CRASH_GRACE, CrashWatch
from extension_release import components as extensions, supports_engine
from ue_machine_lock import machine_lock
import ubt_conflict
import ue_json
import ue_zen

ROOT = Path(__file__).resolve().parents[1]
EXCLUDED = {"Binaries", "Intermediate", "Saved", "DerivedDataCache", ".git", ".vs", "node_modules"}
# This host's UBT platform, Build script and editor binary, relative to the engine root.
if os.name == "nt":
    UE_PLATFORM, UE_BUILD, UE_EDITOR = "Win64", "Engine/Build/BatchFiles/Build.bat", "Engine/Binaries/Win64/UnrealEditor-Cmd.exe"
elif sys.platform == "darwin":
    UE_PLATFORM, UE_BUILD, UE_EDITOR = "Mac", "Engine/Build/BatchFiles/Mac/Build.sh", "Engine/Binaries/Mac/UnrealEditor-Cmd"
else:
    UE_PLATFORM, UE_BUILD, UE_EDITOR = "Linux", "Engine/Build/BatchFiles/Linux/Build.sh", "Engine/Binaries/Linux/UnrealEditor-Cmd"
# POSIX: owned processes lead their own process group, so kill_owned can stop the whole tree.
NEW_SESSION = os.name != "nt"
LOG_TAIL = 100  # editor.log lines a failed run prints
STDERR_TAIL = 30  # and lines of the editor's stderr
STOP_SECONDS = 180  # how long a killed process may take to end: over 30 s on a Windows runner at 100% CPU


def sync_template(template: Path, dest: Path) -> None:
    """Write only changed template files: an identical Target.cs/Build.cs keeps UBT's caches valid."""
    for file in template.rglob("*"):
        if file.is_file():
            target = dest / file.relative_to(template)
            target.parent.mkdir(parents=True, exist_ok=True)
            data = file.read_bytes()
            if not target.exists() or target.read_bytes() != data:
                target.write_bytes(data)


def smoke_host(engine: Path) -> Path:
    """Sync tests/smoke-host and this checkout's UnrealMCP plugin source into @engine's smoke host; return the .uproject.

    The host lives beside the suite's build caches and keeps its own Binaries / Intermediate (and the
    plugin's), so the host editor build that follows recompiles only what changed. Like those caches it
    is keyed by the engine install: an Intermediate built by another install of the same UE version
    mixes both installs' headers and the build fails (C2011).
    """
    dest = default_output() / "smoke-host" / engine_key(engine) / "UnrealTestProject"
    sync_template(ROOT / "tests/smoke-host", dest)
    copy_plugin(ROOT / "UnrealMCP", dest / "Plugins" / "UnrealMCP")
    return dest / "UnrealTestProject.uproject"


def default_output() -> Path:
    if os.name == "nt":
        return Path(os.environ.get("SystemDrive", "C:") + "/wt/unreal-tests") / hashlib.sha256(str(ROOT).encode()).hexdigest()[:8]
    return ROOT / ".artifacts/tests"


def write_json(path: Path, value: object) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    text = json.dumps(value, indent=2) + "\n"
    if not path.exists() or path.read_text(encoding="utf-8") != text:
        path.write_text(text, encoding="utf-8")


TEST_MODULE = "UnrealMcpEditorTests"


def strict_rules(text: str, rules: Path) -> str:
    """The module's own no-PCH, no-unity build (BuildPlugin -StrictIncludes, scoped to one module).

    Module-scoped overrides keep installed engine build settings untouched."""
    # A committed bUseUnity assignment after ours would switch unity back on.
    text = re.sub(r"[ \t]*bUseUnity\s*=\s*[^;]+;[ \t]*\r?\n?", "", text)
    text, count = re.subn(r"PCHUsage\s*=\s*[^;]+;", "PCHUsage = PCHUsageMode.NoPCHs;\n\t\tbUseUnity = false;", text)
    if count != 1:
        # Without the rewrite the module would build with PCH and unity and pass blind.
        raise ValueError(f"{rules}: expected exactly one PCHUsage assignment to build the module strict, found {count}")
    return text


def copy_plugin(source: Path, dest: Path, strict: bool | frozenset[str] = False, *, core_tests: bool = False) -> None:
    """Incremental source sync, preserving ONLY this profile's own build cache.

    strict builds every module (True) or the named modules (a set) without PCH and unity.
    """
    expected: set[Path] = set()
    for file in source.rglob("*"):
        rel = file.relative_to(source)
        if rel.parts[0] == "Tests" or any(part in EXCLUDED for part in rel.parts) or not file.is_file():
            continue
        expected.add(rel)
        data = file.read_bytes()
        if core_tests and file.name == "UnrealMCP.uplugin":
            descriptor = ue_json.loads(data.decode("utf-8-sig"))
            descriptor["Modules"].append({"Name": TEST_MODULE, "Type": "Editor", "LoadingPhase": "Default"})
            data = (json.dumps(descriptor, indent=2) + "\n").encode("utf-8")
        module = file.name.removesuffix(".Build.cs")
        if module != file.name and (strict is True or (strict and module in strict)):
            data = strict_rules(data.decode("utf-8-sig"), file).encode("utf-8")
        target = dest / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        if not target.exists() or target.read_bytes() != data:
            target.write_bytes(data)
    for file in dest.rglob("*"):
        rel = file.relative_to(dest)
        if file.is_file() and not any(p in EXCLUDED for p in rel.parts) and rel not in expected:
            file.unlink()


def engine_version(engine: Path) -> tuple[int, int]:
    version = ue_json.read(engine / "Engine/Build/Build.version")
    return int(version["MajorVersion"]), int(version["MinorVersion"])


def for_engine(engine: tuple[int, int], requested: list[str] | None) -> list[str]:
    """The extensions this engine can build: @requested (default: all), without those whose extension.json
    minEngineVersion is newer (e.g. UnrealAIMeshTerrain needs UE 5.8: MeshPartition does not exist before)."""
    selected = list(extensions()) if requested is None else list(requested)
    skipped = [n for n in selected if not supports_engine(n, engine)]
    if skipped:
        print(f"UE {engine[0]}.{engine[1]}: skipping {', '.join(skipped)} (extension.json minEngineVersion)", flush=True)
    return [n for n in selected if n not in skipped]


def engine_key(engine: Path) -> str:
    """The build-cache directory name of one engine install: its version plus a hash of its path."""
    major, minor = engine_version(engine)
    return f"UE-{major}.{minor}-" + hashlib.sha256(str(engine).encode()).hexdigest()[:8]


def prepare(engine: Path, profile: str, selected: list[str], output: Path, *, strict: bool = False,
            core_tests: bool = False) -> Path:
    major, minor = engine_version(engine)
    base = output / engine_key(engine) / profile
    base.mkdir(parents=True, exist_ok=True)
    marker = base / ".unreal-mcp-suite"
    identity = str(ROOT)
    if any(base.iterdir()) and (not marker.exists() or marker.read_text() != identity):
        raise ValueError(f"Refusing foreign build directory: {base}")
    if not marker.exists():
        marker.write_text(identity)
    plugins = base / "Plugins"
    allowed = {"UnrealMCP", *selected}
    if plugins.exists() and any(p.name not in allowed for p in plugins.iterdir()):
        raise ValueError(f"Unexpected plugin in isolated profile {plugins}; use a fresh output directory")
    # The core's own modules build strict in ue_ci.py build-plugin-dist; its test module only here.
    core_strict = frozenset({TEST_MODULE}) if strict and core_tests else False
    copy_plugin(ROOT / "UnrealMCP", plugins / "UnrealMCP", core_strict, core_tests=core_tests)
    for name in selected:
        copy_plugin(extensions()[name], plugins / name, strict)
    sync_template(ROOT / "tests/host-project", base)
    project = base / "UnrealMcpTests.uproject"
    write_json(project, {"FileVersion": 3, "EngineAssociation": f"{major}.{minor}",
                        "Modules": [{"Name": "UnrealMcpTests", "Type": "Runtime", "LoadingPhase": "Default"}],
                        "Plugins": [{"Name": n, "Enabled": True} for n in sorted(allowed)],
                        "DisableEnginePluginsByDefault": True})
    filters = ["UnrealMcp."] if core_tests else []
    filters += selected
    config = base / "Config/DefaultEngine.ini"
    config.parent.mkdir(exist_ok=True)
    group = ",".join(f'(Contains="{p}",MatchFromStart=True)' for p in filters)
    config_text = ('[/Script/AutomationController.AutomationControllerSettings]\n'
                   f'+Groups=(Name="UnrealMcpSuite",Filters=({group}))\n')
    if not config.exists() or config.read_text(encoding="utf-8") != config_text:
        config.write_text(config_text, encoding="utf-8")
    return project


def build(engine: Path, project: Path) -> None:
    command = [str(engine / UE_BUILD), "UnrealMcpTestsEditor", UE_PLATFORM, "Development",
               f"-Project={project}", "-WaitMutex", "-NoHotReloadFromIDE",
               # UBT's default log is shared by every engine and moved away before the per-engine lock is taken.
               f"-log={project.parent / 'Saved/UnrealBuildTool/Log.txt'}"]
    print(f"Building {project.parent} (no editor launch)", flush=True)
    log_path = project.parent / "build.log"

    def attempt(watch) -> int:
        with log_path.open("w", encoding="utf-8") as log:
            code = subprocess.run(command, stdout=log, stderr=subprocess.STDOUT).returncode
        if code:
            lines = log_path.read_text(encoding="utf-8", errors="replace").splitlines()
            print("\n".join(lines[-80:]), flush=True)
            for line in lines:
                watch(line)
        return code

    # -WaitMutex waits only for a UBT of the same Windows session: one in another session (the CI runner is
    # session 0, a local build is not) fails this build at once, so ubt_conflict waits that out.
    code = ubt_conflict.retry(attempt, f"Build {project.parent.name}")
    if code:
        raise subprocess.CalledProcessError(code, command)


def check_report(report: Path, selected: list[str], core_tests: bool = True) -> dict:
    data = json.loads(report.read_text(encoding="utf-8-sig"))
    tests = data.get("tests", [])
    if not tests or data.get("failed", 0) or data.get("notRun", 0) or data.get("inProcess", 0):
        failures = [t for t in tests if t.get("state") not in ("Success", "SuccessWithWarnings")]
        raise ValueError(f"Incomplete/failed Automation report: {report}; "
                         f"counts={ {k: data.get(k) for k in ('succeeded', 'failed', 'notRun', 'inProcess')} }; "
                         f"nonpassing={json.dumps(failures, ensure_ascii=False)[:16000]}")
    paths: list[str] = []
    for test in tests:
        if test.get("state") not in ("Success", "SuccessWithWarnings"):
            raise ValueError(f"Automation test did not pass: {test}")
        paths.append(test["fullTestPath"])
    inventory = json.loads((ROOT / "tests/automation-inventory.json").read_text())
    required = {prefix: minimum for prefix, minimum in inventory.items()
                # A whole plugin name: UnrealAIMeshTerrain does not require UnrealAIMeshTerrainWater's tests.
                if (core_tests and prefix.startswith("UnrealMcp.")) or any(prefix == n or prefix.startswith(n + ".") for n in selected)}
    if any(not any(p == name or p.startswith(name + ".") for p in required) for name in selected):
        raise ValueError("A selected extension is missing from tests/automation-inventory.json")
    for prefix, minimum in required.items():
        count = sum(p == prefix or p.startswith(prefix + ".") for p in paths)
        if count < minimum:
            raise ValueError(f"Missing Automation coverage: {prefix}: expected >= {minimum}, got {count}")
    return {"passed": len(paths), "prefixes": len(required)}


def kill_owned(process: subprocess.Popen) -> None:
    """Kills the process tree and waits for its end. A stop that takes too long is logged, never raised: it must not
    fail a run whose report is good, nor hide the error of one that failed."""
    if NEW_SESSION:
        # Even after the leader exited: its group (e.g. ShaderCompileWorker) may still be alive.
        try:
            os.killpg(process.pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):  # macOS: EPERM for a group with only an unreaped leader left
            pass
    elif process.poll() is None:
        stopped = subprocess.run(["taskkill", "/PID", str(process.pid), "/T", "/F"], check=False, capture_output=True)
        if stopped.returncode and process.poll() is None:
            print(f"Owned process {process.pid} tree stop failed: {stopped.stdout!r} {stopped.stderr!r}", flush=True)
            try:
                process.kill()
            except PermissionError:  # Windows: it is already terminating
                pass
    try:
        process.wait(timeout=STOP_SECONDS)
    except subprocess.TimeoutExpired:
        print(f"WARNING: owned process {process.pid} is still running {STOP_SECONDS} s after its kill; "
              "going on without it (it may still hold its files)", flush=True)


class EditorFailure(RuntimeError):
    """The editor exited, crashed or ran out of time before the suite was done."""


def print_tail(name: str, path: Path, count: int) -> None:
    """Print a log's last lines, prefixed. The runner must not read one as a workflow command: `::x::` counts only at
    the line start (hence the prefix), `##[x]` anywhere."""
    print(textwrap.indent(smoke.tail(path, count).replace("##[", "## ["), f"{name}| ", lambda _: True), flush=True)


def editor_state(editor: subprocess.Popen) -> str:
    """'still running', or the exit code with its meaning: a POSIX signal, or the hex NTSTATUS of a Windows crash."""
    code = editor.poll()
    if code is None:
        return "still running"
    return f"exited with code {code} ({signal.strsignal(-code) if code < 0 else hex(code)})"


def automation(engine: Path, project: Path, selected: list[str], timeout: int,
               server: Path | None = None, bridge: Path | None = None, result_file: Path | None = None, *,
               zen_dir: Path) -> dict:
    report = project.parent / "Reports" / time.strftime("%Y%m%d-%H%M%S")
    report.mkdir(parents=True)
    if result_file:
        write_json(result_file, {"status": "running", "report": str(report)})
    env = os.environ.copy()
    # Inherit no credentials/remote endpoints from a developer or another task.
    for key in list(env):
        if key.startswith("UNREAL_MCP_"):
            del env[key]
    env.update(UNREAL_MCP_CONNECTION_MODE="Custom", UNREAL_MCP_KEEP_CONNECTED="false")
    server_proc = None
    server_log = None
    if server:
        if not bridge or not server.is_file() or not bridge.is_file():
            raise ValueError("Live E2E needs existing --server and --bridge binaries")
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        server_log = (report / "server.log").open("w")
        server_proc = subprocess.Popen([str(server), "--port", str(port), "--client-transport", "streamableHttp"],
                                       stdout=server_log, stderr=subprocess.STDOUT, cwd=server.parent,
                                       start_new_session=NEW_SESSION)
        print(f"Started owned server PID {server_proc.pid}", flush=True)
        if not smoke.wait_port(port, 40):
            kill_owned(server_proc)
            server_log.close()
            raise ValueError("Local MCP server failed to start")
        env.update(UNREAL_MCP_HOST=f"http://localhost:{port}", UNREAL_MCP_KEEP_CONNECTED="true",
                   UNREAL_MCP_BRIDGE_PATH=str(bridge))
    command = [str(engine / UE_EDITOR), str(project),
               "-nullrhi", "-nosplash", "-unattended", "-NoSound", "-log",
               "-ExecCmds=Automation RunTests Group:UnrealMcpSuite", f"-ReportExportPath={report}",
               f"-abslog={report / 'editor.log'}", *ue_zen.editor_args(zen_dir)]
    editor = None
    # What the C / C++ runtime prints when it aborts (libmalloc, libc++) reaches no engine log.
    stderr = report / "editor.stderr.log"
    try:
        with (report / "editor.stdout.log").open("wb") as out, stderr.open("wb") as err:
            editor = subprocess.Popen(command, env=env, cwd=project.parent, stdout=out, stderr=err, start_new_session=NEW_SESSION)
        print(f"Started ONE owned editor PID {editor.pid}; report {report}", flush=True)
        deadline = time.monotonic() + timeout
        crash = CrashWatch(editor.pid, report / "editor.log", report / "editor.stacks.txt")

        def check_waiting(stage: str) -> None:
            if editor.poll() is not None:
                raise EditorFailure(f"Editor {editor_state(editor)} {stage}")
            if crash.crashed():
                raise EditorFailure(f"Editor crashed (critical error in editor.log, {editor_state(editor)} {CRASH_GRACE} s later) {stage}")
            if time.monotonic() > deadline:
                raise EditorFailure(f"Editor timed out after {timeout} s {stage}")

        while not (report / "index.json").exists():
            check_waiting(f"without Automation report: {report}")
            time.sleep(1)
        while True:
            try:
                result = check_report(report / "index.json", selected)
                break
            except (json.JSONDecodeError, PermissionError) as error:
                check_waiting(f"without a readable Automation report ({error}): {report}")
                time.sleep(0.1)
        if server:
            # Reuse this SAME editor, server and sidecar for every preserved E2E check.
            url = f"http://localhost:{port}"
            while True:
                check_waiting("before the MCP connection for E2E")
                try:
                    status, sid = smoke.mcp_initialize(url + "/mcp", None, smoke.MCP_WAIT_TIMEOUT)
                    tools = smoke.mcp_list_tools(url + "/mcp", None, sid, smoke.MCP_WAIT_TIMEOUT) if status == 200 else []
                    expected = {t["name"] for n in selected for t in json.loads((extensions()[n] / "extension.json").read_text())["tools"]}
                    if expected.issubset(tools):
                        break
                except (OSError, ValueError):
                    pass
                time.sleep(1)
            from run_extension_e2e import run as run_e2e
            failures = run_e2e(project.parent, url, selected, env=env, timeout=max(1, deadline - time.monotonic()),
                               watch=lambda: check_waiting("during the extension E2E"))
            if failures:
                failed = "Extension E2E failed:\n" + "\n".join(failures)
                # The checks may have failed because the editor just died: then say so, after its crash output is written.
                check_waiting(f"during the extension E2E. {failed}")
                while crash.crash_seen:
                    time.sleep(1)
                    check_waiting(f"during the extension E2E. {failed}")
                raise ValueError(failed)
            result["e2e"] = "passed"
        result.update(editorLaunches=1, editorPid=editor.pid, report=str(report))
        return result
    except Exception as error:
        # The job log is all a chain run keeps (it uploads no report folder).
        if editor:
            if isinstance(error, EditorFailure) and editor.poll() is None:
                crash.take_stacks()
            print(f"Editor PID {editor.pid} {editor_state(editor)}; last {LOG_TAIL} lines of {report / 'editor.log'}:", flush=True)
            print_tail("editor.log", report / "editor.log", LOG_TAIL)
            print(f"Last {STDERR_TAIL} lines of {stderr}:", flush=True)
            print_tail("editor.stderr", stderr, STDERR_TAIL)
        raise
    finally:
        if editor:
            kill_owned(editor)
        if server_proc:
            kill_owned(server_proc)
        if server_log:
            server_log.close()


def main() -> int:
    smoke._ascii_safe_stdio()  # a redirected Windows stdout is cp1252: an editor.log line must not fail its own print
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine", type=Path, required=True)
    parser.add_argument("--output", type=Path, default=default_output())
    parser.add_argument("--extensions", nargs="*", help="Plugin names; default all")
    parser.add_argument("--mode", choices=["full", "verification", "isolated", "automation", "prepare"], default="full")
    parser.add_argument("--ue-lock-held", action="store_true", help="CI only: caller already holds the machine-wide lock")
    parser.add_argument("--result-file", type=Path)
    parser.add_argument("--timeout", type=int, default=1800)
    parser.add_argument("--server", type=Path)
    parser.add_argument("--bridge", type=Path)
    args = parser.parse_args()
    args.server = args.server.resolve() if args.server else None
    args.bridge = args.bridge.resolve() if args.bridge else None
    if args.mode in ("automation", "verification") and bool(args.server) != bool(args.bridge):
        parser.error("the live E2E needs both --server and --bridge (or --mode full, which fetches the missing one)")
    with machine_lock(args.ue_lock_held):
        engine = args.engine.resolve()
        if args.extensions and any(n not in extensions() for n in args.extensions):
            parser.error("Unknown extension")
        version = engine_version(engine)
        selected = for_engine(version, args.extensions)
        output = args.output.resolve()
        if args.result_file:
            write_json(args.result_file, {"status": "running"})
        if args.mode == "full" and (not args.server or not args.bridge):
            # Keep what the caller passed (a bridge built from this commit) and fetch only the missing binary.
            from suite_dependencies import resolve
            args.server, args.bridge = resolve(output, args.server, args.bridge)
        if args.mode in ("full", "verification", "isolated"):
            # No siblings are present in these copies, including their headers and DLLs. Every extension module
            # and the core's test module build strict (no PCH, no unity), so a missing include fails here.
            for name in [None, *selected]:
                project = prepare(engine, "isolated/" + (name or "core"), [name] if name else [], output, strict=True,
                                  core_tests=name is None)
                build(engine, project)
        if args.mode != "isolated":
            # The plugin set is in the name: a runner's cache shared by branches with other extension sets never collides.
            profile = ("all-" if args.extensions is None else "selected-") + hashlib.sha256(",".join(selected).encode()).hexdigest()[:8]
            project = prepare(engine, profile, selected, output, core_tests=True)
            if args.mode != "prepare":
                build(engine, project)
                # One private Zen store per output root (this checkout), shared by its profiles: DEV-296, scripts/ue_zen.py.
                result = automation(engine, project, selected, args.timeout, args.server, args.bridge, args.result_file,
                                    zen_dir=output / "zen")
                write_json(project.parent / "suite-result.json", result)
                if args.result_file:
                    write_json(args.result_file, result)
                print(json.dumps(result), flush=True)
        return 0



if __name__ == "__main__":
    sys.exit(main())
