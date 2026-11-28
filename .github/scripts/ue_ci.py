#!/usr/bin/env python3
"""The steps of the Unreal-MCP self-hosted UE jobs, one subcommand each (Python stdlib only).

Workflows stay thin: after the `.github/actions/ue-env` action, a step is
`${{ env.CHAIN_PY }} .github/scripts/ue_ci.py <command>`. No step depends on the runner's shell, so the
same job runs unchanged on Windows, macOS and Linux. Every UE job ends with ONE `teardown` step.

Self-hosted UE commands read what ue_env.py exported: UE_ROOT, UE_PLATFORM, UE_RUNUAT, UE_BUILD,
UE_EDITOR_CMD. Commands that export values for later steps append them to GITHUB_ENV.
"""
from __future__ import annotations

import argparse
import codecs
import hashlib
import json
import os
import re
from pathlib import Path
import shutil
import subprocess
import sys
import threading
import zipfile

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(Path(__file__).resolve().parent), str(ROOT / "scripts"), str(ROOT / "bridge")]

from chain_feed import NUGET_CONFIG_NAME, TARGETS_NAME, _is_ours  # noqa: E402  (vendored, same folder)
from publish import ALL_RUNTIMES as RIDS, PROJECT_FILE as BRIDGE_CSPROJ, zip_dir  # noqa: E402  (bridge/publish.py)
import ue_json  # noqa: E402  (scripts/)
import ubt_conflict  # noqa: E402  (scripts/)
import ue_machine_lock  # noqa: E402  (scripts/)
from ue_env import IS_WINDOWS, add_job_env, link_path, remove_link  # noqa: E402  (same folder)

PLUGIN = ROOT / "UnrealMCP"
STAGED_BRIDGE = PLUGIN / "Source/ThirdParty/UnrealMcpBridge"
# The SHA-256 manifest of the per-RID release zips, shipped INSIDE the plugin: FUnrealMcpBridgeDownloader, or the user of
# a Fab install, checks a downloaded bridge against it (docs/ARCHITECTURE.md §6.8). Gitignored, written by stage-bridge.
BRIDGE_SUMS = "SHA256SUMS"
# The supported engines: the release validates them (release.yml), the Fab listing offers one project file per engine,
# and the release ships one prebuilt Win64 plugin per engine (prebuilt-zip; its matrix reads `engines`).
ENGINES = ("5.5", "5.6", "5.7", "5.8")
# The RID of the platform a prebuilt plugin is for (prebuilt-zip): the one bridge payload it keeps.
PREBUILT_RIDS = {"Win64": "win-x64"}
# Fab asset only: its presence compiles UNREAL_MCP_FAB_DISTRIBUTION=1 (UnrealMcpRuntime.Build.cs): no download, no auto-start.
FAB_MARKER = "Config/FabDistribution.ini"
# The download code is not compiled in the Fab build, and Epic's review reads the source, so these files do not ship.
FAB_REMOVED_SOURCES = (
    "Source/UnrealMcpEditor/Private/Server/UnrealMcpServerDownload.cpp",
    "Source/UnrealMcpEditor/Private/Sidecar/UnrealMcpBridgeDownloader.cpp",
    "Source/UnrealMcpEditor/Private/Sidecar/UnrealMcpBridgeDownloader.h",
)
# Fab review wants a copyright comment at the top of every code file. The repo keeps vendored copies verbatim, so the
# Fab asset stamps them; both come from the same publisher, under the license in their folders.
FAB_CODE_SUFFIXES = {".c", ".cpp", ".cs", ".h", ".hpp", ".inl", ".py"}
FAB_VENDORED_CODE = ("Source/ThirdParty/RQL", "Content/Python/Lib/site-packages/code_exec")
FAB_VENDORED_COPYRIGHT = "Copyright (c) 2026 Ivan Murzak. Licensed under the PolyForm Shield License 1.0.0."
# The files of the source plugin assets, relative to UnrealMCP/.
SOURCE_ASSET_INPUTS = ("UnrealMCP.uplugin", "Config", "Resources", "Content", "Source/UnrealMcpRuntime", "Source/UnrealMcpRql",
                       "Source/UnrealMcpEditor", "Source/UnrealMcpFab", "Source/ThirdParty", "ThirdPartyNotices.txt")
# What Epic's Fab review calls an executable: native binaries by magic bytes (PE, ELF, Mach-O thin + fat), scripts by
# shebang, and the usual executable / native-library extensions.
EXECUTABLE_MAGIC = (b"MZ", b"\x7fELF", b"\xfe\xed\xfa\xce", b"\xfe\xed\xfa\xcf", b"\xce\xfa\xed\xfe", b"\xcf\xfa\xed\xfe",
                    b"\xca\xfe\xba\xbe", b"#!", b"PK\x03\x04")  # PK: a nested archive could hide any of the above
EXECUTABLE_SUFFIXES = {".exe", ".dll", ".so", ".dylib", ".bat", ".cmd", ".ps1", ".psm1", ".sh", ".command", ".vbs", ".jar", ".com",
                       ".msi", ".lib", ".a", ".pdb"}
# Only the chain's own feeds: .artifacts/tests holds the suite's build caches and the smoke host.
CHAIN_FEEDS = ("nuget", "npm", "server", "unity-dll", "nuget-cache")
# This job's per-run BuildPlugin / report outputs under RUNNER_TEMP.
TEMP_OUTPUTS = ("UnrealMCP-Package", "UnrealMCP-Dist-Package", "UnrealMCP-Source-Package", "UnrealMCP-Fab-Engines",
                "UnrealMCP-Prebuilt-Source", "UnrealMCP-Prebuilt-Package", "AutomationReport")


class StepError(Exception):
    """A step failure: printed as a GitHub error annotation, exit 1."""


def env(name: str) -> str:
    value = os.environ.get(name, "")
    if not value:
        raise StepError(f"{name} is not set")
    return value


def temp() -> Path:
    return Path(env("RUNNER_TEMP"))


def run(command: list, watch=None, **options) -> int:
    """Run `command`; with `watch`, also pass it each line of the (merged) output while echoing it."""
    command = [str(c) for c in command]
    print("+ " + subprocess.list2cmdline(command), flush=True)
    if watch is None:
        return subprocess.run(command, **options).returncode
    # Binary pipe, echoed as raw bytes: UBT/MSVC write the OEM codepage when redirected, and re-encoding a
    # decoded line through a cp1252 sys.stdout raised in the reader thread, which then stopped draining the
    # pipe and hung the build. Only the copy passed to `watch` is decoded (lossy is fine for detection).
    process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **options)
    out = getattr(sys.stdout, "buffer", None)

    def echo() -> None:
        for raw in process.stdout:
            try:
                if out is not None:
                    out.write(raw)
                    out.flush()
                else:
                    print(raw.decode("utf-8", "replace"), end="", flush=True)
                watch(raw.decode("utf-8", "replace"))
            except Exception as error:  # never stop draining: a stopped reader blocks the child on a full pipe
                print(f"(output echo failed: {error!r}; still draining)", file=sys.stderr, flush=True)

    # The pipe stays open while any grandchild that inherited it lives (mspdbsrv, an MSBuild node), so the step
    # waits for the command itself, then gives the reader a moment to drain what the command wrote.
    reader = threading.Thread(target=echo, daemon=True)
    reader.start()
    code = process.wait()
    reader.join(timeout=30)
    return code


def remove_tree(path: Path) -> None:
    """Best effort. Windows: rmdir handles paths past MAX_PATH that shutil cannot."""
    if not os.path.lexists(path):
        return
    print(f"Removing {path}", flush=True)
    if path.is_symlink() or path.is_file():
        path.unlink()
        return
    if IS_WINDOWS:
        subprocess.run(["cmd", "/c", "rmdir", "/s", "/q", str(path)], stderr=subprocess.DEVNULL)
    shutil.rmtree(path, ignore_errors=True)


def count_files(folder: Path) -> int:
    return sum(1 for p in folder.rglob("*") if p.is_file()) if folder.is_dir() else 0


def module_names(uplugin: Path) -> list:
    return [m.get("Name") for m in ue_json.read(uplugin).get("Modules") or []]


def build_plugin(package: Path, strict: bool = False, plugin: Path | None = None) -> None:
    """RunUAT BuildPlugin -Rocket of the committed (test-free) descriptor, or of `plugin`, for this host's platform.

    strict adds -StrictIncludes (UBT -NoPCH -NoSharedPCH -DisableUnity)."""
    remove_tree(package)
    command = [env("UE_RUNUAT"), "BuildPlugin", f"-Plugin={(plugin or PLUGIN) / 'UnrealMCP.uplugin'}", f"-Package={package}",
               f"-TargetPlatforms={env('UE_PLATFORM')}", "-Rocket"]
    if strict:
        command.append("-StrictIncludes")
    # Another UBT on this machine (a local or agent build) holding its mutex is waited out, not a failure.
    code = ubt_conflict.retry(lambda watch: run(command, watch=watch), "BuildPlugin")
    if code != 0:
        raise StepError(f"BuildPlugin failed with exit code {code}")


# ── shared by the UE jobs ────────────────────────────────────────────────────────────────────────

def clean_staged_bridge(_args) -> None:
    """Remove the gitignored, transiently staged bridge binaries from a persistent self-hosted workspace.

    The self-hosted Unreal jobs check out with `clean: false`, so untracked files survive between jobs on
    the same runner slot. release.yml's build-plugin-zip stages the self-contained bridge into the
    gitignored UnrealMCP/Source/ThirdParty/UnrealMcpBridge/<rid>/ folder. Left behind, a later PR plugin
    job BuildPlugin-packages those binaries, FUnrealMcpSidecarManager then finds a "bundled" bridge, and
    the "degrades when no bundled binary exists" spec fails. Removes ONLY ignored files:
      * Source/ThirdParty/UnrealMcpBridge with `git clean -fdX` (the tracked README.md and <rid>/.gitkeep
        stay: -X never touches tracked or non-ignored files);
      * Binaries/ThirdParty after proving nothing under it is tracked. Not `git clean`: Binaries/ is
        ignored as a whole, so git would delete all of UnrealMCP/Binaries/ even with the narrower pathspec.
    """
    git = ["git", "-c", f"safe.directory={ROOT.as_posix()}"]
    source, binaries = "UnrealMCP/Source/ThirdParty/UnrealMcpBridge", "UnrealMCP/Binaries/ThirdParty"
    if run(git + ["clean", "-fdX", "--", source], cwd=ROOT) != 0:
        raise StepError(f"git clean -fdX -- {source} failed")
    tracked = subprocess.run(git + ["ls-files", "--", binaries], cwd=ROOT, capture_output=True, text=True, check=True).stdout.strip()
    if tracked:
        raise StepError(f"Refusing to delete {binaries}: it contains tracked files:\n{tracked}")
    remove_tree(ROOT / binaries)
    remove_tree(ROOT / "bridge-zips")  # build-plugin-zip's downloaded release zips (hashed into SHA256SUMS)
    status = subprocess.run(git + ["status", "--porcelain=v1", "--ignored", "--", source, binaries],
                            cwd=ROOT, capture_output=True, text=True, check=True).stdout
    left = [line for line in status.splitlines() if line.startswith("!! ")]
    if left:
        raise StepError("Staged bridge files survived the clean:\n" + "\n".join(left))
    print(f"Staged bridge binaries cleaned ({source}, {binaries}).")


def chain_sweep(_args) -> None:
    """Remove a killed chain run's generated overrides and feeds from this `clean: false` workspace.

    Left behind, they would silently re-point the NEXT ordinary bridge build at a local feed.
    """
    for name in (NUGET_CONFIG_NAME, TARGETS_NAME):
        path = ROOT / name
        if path.is_file() and _is_ours(path):
            path.unlink()
            print(f"chain: removed stale generated {path}")
    for name in CHAIN_FEEDS:
        remove_tree(ROOT / ".artifacts" / name)


def build_plugin_dist(_args) -> None:
    """BuildPlugin -Rocket of the DISTRIBUTED (test-free) descriptor for this host's platform.

    C2 (#139): the committed UnrealMCP.uplugin omits the UnrealMcpEditorTests module (Fab review flags
    shipped test/automation modules), so this proves the marketplace package builds green without it.
    The Automation suite rebuilds WITH the test module in its own isolated copy. The Fab Win64 zip itself
    is built by release.yml's Windows-only build-plugin-zip.

    It builds with strict includes (no PCH, no unity), so a file that compiles only through the shared PCH or
    a unity neighbour fails here: a user's build can differ in both (PCH off, Epic's Fab recompile). The
    suite then builds the same code the usual way, with PCH and unity.
    """
    package = temp() / "UnrealMCP-Dist-Package"
    build_plugin(package, strict=True)
    descriptor = package / "UnrealMCP.uplugin"
    if descriptor.is_file():
        modules = module_names(descriptor)
        # An unreadable or empty Modules array would pass the guard below blind: fail loud.
        if not modules:
            raise StepError(f"Could not read Modules from the distributed .uplugin at {descriptor}; refusing to pass the C2 guard blind.")
        if "UnrealMcpEditorTests" in modules:
            raise StepError("Distributed package SHIPS UnrealMcpEditorTests; Fab review would flag it (C2 regression).")


def suite(args) -> None:
    """Isolated compilation + the one-editor Automation (and, in full mode, E2E) suite; exports REPORT_DIR."""
    result_file = ROOT / ".artifacts/suite-result.json"
    command = [sys.executable, ROOT / "scripts/extension_suite.py", "--engine", env("UE_ROOT"), "--mode", args.mode,
               "--ue-lock-held", "--result-file", result_file]
    # Each extension's extension.json minEngineVersion decides which engines build it (UE 5.5/5.6: core only).
    code = run(command, cwd=ROOT)
    if result_file.is_file():
        report = json.loads(result_file.read_text(encoding="utf-8")).get("report")
        if report:
            add_job_env("REPORT_DIR", report)
    if code != 0:
        raise StepError(f"Extension suite failed (exit {code})")


def teardown(_args) -> int:
    """The ONE always() step that ends every UE job. Best effort: it never fails the job.

    In order: this job's own regenerable outputs (RUNNER_TEMP is not pruned on these shared runners; the
    host DerivedDataCache / Intermediate / Binaries speed cache and Docker are deliberately kept), the
    staged bridge (build-plugin-zip), the machine-wide lock, and last the chain python link this very
    process runs through (removing a link never touches the engine behind it). Fails the job only when the
    staged bridge survived (it would leak to the next job on this slot); every part still runs first.
    """
    job = os.environ.get("GITHUB_JOB", "")
    lock_state = ue_machine_lock.State(temp() / "ue-machine-lock")
    holds_lock = lock_state.holds_lock()
    parts = [(lambda: cleanup(job, holds_lock), False)]
    if job == "build-plugin-zip":
        parts.append((lambda: clean_staged_bridge(None), True))
    parts += [(lambda: ue_machine_lock.release(lock_state), False), (lambda: remove_link(link_path()), False)]
    failed = False
    for part, required in parts:
        try:
            part()
        except Exception as error:  # noqa: BLE001  (every part runs, whatever failed before it)
            print(f"::{'error' if required else 'warning'}::teardown: {error}", flush=True)
            failed |= required
    return 1 if failed else 0


def cleanup(job: str, holds_lock: bool) -> None:
    (ROOT / "chain-leg.json").unlink(missing_ok=True)
    if job == "connection-smoke":
        chain_sweep(None)
        for name in ("chain", "chain-record", *(p.name for p in temp().glob("chain-fixture-unreal-*"))):
            remove_tree(temp() / name)
        host = os.environ.get("HOST_UPROJECT", "")
        # The host logs only while this job holds the machine-wide UE lock: another job may be using them.
        if holds_lock and host and Path(host).is_file():
            for sub in ("Saved/Logs", "Saved/Crashes"):
                remove_tree(Path(host).parent / sub)
    for name in TEMP_OUTPUTS:
        remove_tree(temp() / name)
    for log in temp().glob("UBT-*.log"):
        log.unlink(missing_ok=True)
    print("Per-run cleanup done (DDC / Intermediate / Binaries and Docker intentionally preserved).")


# ── connection-smoke ─────────────────────────────────────────────────────────────────────────────

def build_bridge(_args) -> None:
    """Build the bridge sidecar and export it as UNREAL_MCP_BRIDGE_PATH (PR builds bundle no sidecar)."""
    if run(["dotnet", "build", ROOT / "bridge/Unreal-MCP-Bridge.sln", "--configuration", "Debug"]) != 0:
        raise StepError("bridge build failed")
    # The flat framework-dependent output folder is named after the csproj's TFM; read it there.
    tfm = re.search(r"<TargetFramework>([^<]+)</TargetFramework>", BRIDGE_CSPROJ.read_text(encoding="utf-8"))
    if tfm is None:
        raise StepError(f"no single <TargetFramework> in {BRIDGE_CSPROJ}")
    bridge = BRIDGE_CSPROJ.parent / "bin/Debug" / tfm.group(1) / ("unreal-mcp-bridge.exe" if IS_WINDOWS else "unreal-mcp-bridge")
    if not bridge.is_file():
        raise StepError(f"bridge binary not found at {bridge}")
    add_job_env("UNREAL_MCP_BRIDGE_PATH", str(bridge))


def smoke_host(_args) -> None:
    """Sync tests/smoke-host + this checkout's plugin source into the smoke host; export HOST_UPROJECT, SMOKE_LOGS.

    The host lives beside extension_suite.py's build caches and survives jobs on this runner slot, so
    its Binaries / Intermediate / DerivedDataCache stay warm and the host build below is incremental.
    """
    from extension_suite import smoke_host as sync
    uproject = sync()
    add_job_env("HOST_UPROJECT", str(uproject))
    add_job_env("SMOKE_LOGS", str(uproject.parent / "Saved/Logs"))


def zen_data_dir() -> Path:
    """The suite's private Zen store (extension_suite.py), shared with the smoke host on this runner (DEV-296)."""
    from extension_suite import default_output
    return default_output() / "zen"


def build_host(_args) -> None:
    """Incremental host editor build with this checkout's plugin (and the host's game module) for this engine."""
    uproject = Path(env("HOST_UPROJECT"))
    target = uproject.stem + "Editor"
    log = temp() / f"UBT-{target}-{os.environ.get('GITHUB_JOB', 'job')}-{os.environ.get('RUNNER_NAME', 'runner')}.log"
    command = [env("UE_BUILD"), target, env("UE_PLATFORM"), "Development", f"-project={uproject}", "-WaitMutex",
               "-NoLiveCoding", f"-log={log}"]
    # -WaitMutex does not wait for a UBT in another Windows session (DEV-287): retry that conflict too.
    code = ubt_conflict.retry(lambda watch: run(command, watch=watch), "Build host")
    if code != 0:
        raise StepError(f"Host editor target ({target}) build failed for UE_ROOT={env('UE_ROOT')} (exit {code})")


def chain_server_released() -> bool:
    """Whether the chain lock (CHAIN_LOCK_PATH, written by chain_feed.py apply) keeps gamedev-mcp-server released."""
    lock = os.environ.get("CHAIN_LOCK_PATH", "")
    if not lock:
        return False
    try:
        node = json.loads(Path(lock).read_text(encoding="utf-8")).get("nodes", {}).get("gamedev-mcp-server") or {}
    except (OSError, ValueError) as error:
        raise StepError(f"chain: cannot read the lock {lock}: {error}")
    return node.get("state") == "released"


def smoke(_args) -> None:
    """The live relay smoke: client -> gamedev-mcp-server -> sidecar -> plugin -> editor -> tool.

    --mode custom downloads the public server release (or, under a chain lock, reuses the chain-built
    UNREAL_MCP_SERVER_PATH), launches the host editor in Custom mode and asserts the tool battery. The
    editor inherits UNREAL_MCP_BRIDGE_PATH. It also writes the RAW MCP dump for the T2 chain fixture to
    RUNNER_TEMP, never under the host project.
    """
    if os.environ.get("CHAIN_ACTIVE") == "1" and chain_server_released():
        # The lock keeps gamedev-mcp-server at its published release (nothing builds it): download that
        # public release like an ordinary run, the way the Godot leg does.
        print("chain: gamedev-mcp-server is released in this lock; the smoke uses the public server release")
    elif os.environ.get("CHAIN_ACTIVE") == "1":
        server = os.environ.get("UNREAL_MCP_SERVER_PATH", "")
        if not server or not Path(server).is_file():
            raise StepError(f"chain: UNREAL_MCP_SERVER_PATH '{server}' is not an existing chain-built server")
        print(f"chain: smoke server UNREAL_MCP_SERVER_PATH={server}")
        print((Path(server).parent / "chain-identity.json").read_text(encoding="utf-8"))
    code = run([sys.executable, ROOT / "scripts/connection_smoke.py", "--mode", "custom", "--project", env("HOST_UPROJECT"),
                "--ue", env("UE_EDITOR_CMD"), "--server-port", "18080", "--timeout", "240", "--zen-data-dir", zen_data_dir(),
                "--record-out", temp() / "chain-record/raw.json", "--battery", ROOT / "tests/chain-fixtures/battery.json"], cwd=ROOT)
    if code != 0:
        raise StepError(f"connection + tool smoke FAILED (exit {code})")


def fixture_diff(args) -> int:
    """T2 chain fixture (docs/chain-fixtures.md §F5): canonicalise the smoke's raw dump and diff it.

    Diffs against the committed tests/chain-fixtures/<ue>/tools.jsonl with the VENDORED chain_fixture.py.
    A missing committed fixture FAILS (fixture-missing); exit 3 is a contract-change: review fresh.jsonl
    in the chain-fixture-unreal-<ue> artifact and commit it.
    """
    raw = temp() / "chain-record/raw.json"
    out = temp() / f"chain-fixture-unreal-{args.ue}"
    committed = ROOT / f"tests/chain-fixtures/{args.ue}/tools.jsonl"
    out.mkdir(parents=True, exist_ok=True)
    if not raw.is_file():
        print(f"::error title=chain fixture::raw-dump-missing: {raw} was not written by the smoke")
        return 1
    fixture = [sys.executable, ROOT / ".github/scripts/chain_fixture.py"]
    child_env = dict(os.environ, PYTHONUTF8="1")
    fresh = out / "fresh.jsonl"
    code = run(fixture + ["canonicalize", raw, "--out", fresh], env=child_env)
    if code != 0:
        shutil.copy2(raw, out)  # no fresh.jsonl to review, so the raw dump is the only evidence
        print(f"::error title=chain fixture::canonicalize exited {code}")
        return code
    # Masking evidence without uploading the raw dump: the canonical form must carry <path>, never the host path.
    print(f"chain-mask: <path> placeholders in fresh.jsonl = {fresh.read_text(encoding='utf-8').count('<path>')}")
    if not committed.is_file():
        print(f"::error title=chain fixture::fixture-missing: {committed.relative_to(ROOT).as_posix()} is not committed. "
              f"Review fresh.jsonl in the chain-fixture-unreal-{args.ue} artifact and commit it.")
        return 1
    diff = subprocess.run([str(c) for c in fixture + ["diff", committed, fresh]], env=child_env, capture_output=True)
    text = diff.stdout.decode("utf-8", errors="replace")
    (out / "diff.txt").write_text(text, encoding="utf-8")
    print(text, end="")
    sys.stderr.write(diff.stderr.decode("utf-8", errors="replace"))
    if diff.returncode == 0:
        print(f"chain fixture: identical to {committed.relative_to(ROOT).as_posix()} (diff exit 0)")
    elif diff.returncode == 3:
        print(f"::error title=chain fixture::contract-change: the editor tool contract differs from "
              f"{committed.relative_to(ROOT).as_posix()} (unified diff above and in diff.txt)")
    else:
        print(f"::error title=chain fixture::diff exited {diff.returncode}")
    return diff.returncode


# ── release: signed bridge + plugin zips ─────────────────────────────────────────────────────────

def stage_bridge(_args) -> None:
    """Stage the 4 signed RID payloads (./bridge-staging/<rid>/) into the Fab-surviving Source/ThirdParty folder.

    The C++ resolver and UnrealMcpRuntime.Build.cs RuntimeDependencies read
    UnrealMCP/Source/ThirdParty/UnrealMcpBridge/<rid>/ (#139/#187), which survives a Fab strip (Binaries/
    is stripped) and is declared in Config/FilterPlugin.ini; BuildPlugin then stages it into the
    package's Binaries/ThirdParty/UnrealMcpBridge/<rid>/. The payloads are gitignored.

    Also writes SHA256SUMS over the per-RID release zips (./bridge-zips/, the exact bytes publish-release attaches):
    the plugin's trust anchor for downloading the bridge when it ships without one (the Fab asset, §6.8).
    """
    zips = ROOT / "bridge-zips"
    lines = []
    for rid in RIDS:
        name = f"unreal-mcp-bridge-{rid}.zip"
        if not (zips / name).is_file():
            raise StepError(f"Bridge release zip missing for RID '{rid}' at {zips / name}")
        lines.append(f"{hashlib.sha256((zips / name).read_bytes()).hexdigest()}  {name}\n")
    for rid in RIDS:
        source = ROOT / "bridge-staging" / rid
        if not source.is_dir():
            raise StepError(f"Staged bridge dir missing for RID '{rid}' at {source}")
        dest = STAGED_BRIDGE / rid
        remove_tree(dest)
        shutil.copytree(source, dest)
        count = count_files(dest)
        print(f"Staged {count} file(s) for {rid} -> {dest}")
        if count < 1:
            raise StepError(f"No files staged for RID '{rid}'.")
    (STAGED_BRIDGE / BRIDGE_SUMS).write_text("".join(lines), encoding="utf-8", newline="\n")
    print(f"Wrote {STAGED_BRIDGE / BRIDGE_SUMS}:\n{''.join(lines)}", end="")


def stage_source_asset(folder: str) -> Path:
    """Copy the distributed plugin source (test-free, no EngineVersion pin, with the bridge SHA256SUMS) to RUNNER_TEMP."""
    descriptor = ue_json.read(PLUGIN / "UnrealMCP.uplugin")
    if str(descriptor.get("EngineVersion") or "").strip():
        raise StepError(f"The distributed source descriptor must not pin EngineVersion (found '{descriptor['EngineVersion']}').")
    if "UnrealMcpEditorTests" in module_names(PLUGIN / "UnrealMCP.uplugin"):
        raise StepError("The distributed source descriptor must not ship UnrealMcpEditorTests.")
    if not (STAGED_BRIDGE / BRIDGE_SUMS).is_file():
        raise StepError(f"{STAGED_BRIDGE / BRIDGE_SUMS} is missing (stage-bridge writes it); a plugin without it cannot verify its bridge.")
    stage_root = temp() / folder
    remove_tree(stage_root)
    stage = stage_root / "UnrealMCP"
    for rel in SOURCE_ASSET_INPUTS:
        source = PLUGIN / rel
        if not source.exists():
            raise StepError(f"Source-asset input missing: {source}")
        target = stage / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copytree(source, target) if source.is_dir() else shutil.copy2(source, target)
    if (stage / "Source/UnrealMcpEditorTests").exists():
        raise StepError("The source asset staging unexpectedly included UnrealMcpEditorTests.")
    return stage


def source_zip(args) -> None:
    """The SOURCE install asset unreal-mcp-plugin-source-<version>.zip (the CLI install path; bundles the bridge)."""
    stage = stage_source_asset("UnrealMCP-Source-Package")
    for rid in RIDS:
        count = count_files(stage / "Source/ThirdParty/UnrealMcpBridge" / rid)
        print(f"Source asset bridge for {rid}: {count} file(s).")
        if count < 1:
            raise StepError(f"Source asset is missing the staged bridge payload for RID '{rid}'.")
    zip_dir(stage, ROOT / f"dist/unreal-mcp-plugin-source-{args.version}.zip", prefix="UnrealMCP/")


def find_executables(folder: Path) -> list:
    """Every file under `folder` an executable check flags: by extension, or by its first bytes (magic / shebang)."""
    found = []
    for path in sorted(p for p in folder.rglob("*") if p.is_file()):
        with path.open("rb") as handle:
            head = handle.read(4)
        if path.suffix.lower() in EXECUTABLE_SUFFIXES or any(head.startswith(magic) for magic in EXECUTABLE_MAGIC):
            found.append(path.relative_to(folder).as_posix())
    return found


def require_no_executable(stage: Path) -> None:
    found = find_executables(stage)
    if found:
        raise StepError("The Fab asset must contain no executable, found:\n" + "\n".join(found))


def code_files(stage: Path) -> list:
    return sorted(p for p in stage.rglob("*") if p.is_file() and p.suffix.lower() in FAB_CODE_SUFFIXES)


def has_copyright(path: Path) -> bool:
    with path.open("rb") as handle:
        return b"copyright" in b"\n".join(handle.read(4096).splitlines()[:5]).lower()


def stamp_vendored_copyright(stage: Path) -> None:
    """Prepend the copyright comment to the vendored code files of the staged Fab asset that lack one."""
    for folder in FAB_VENDORED_CODE:
        for path in code_files(stage / folder):
            if has_copyright(path):
                continue
            comment = "#" if path.suffix.lower() == ".py" else "//"
            data = path.read_bytes()
            bom = codecs.BOM_UTF8 if data.startswith(codecs.BOM_UTF8) else b""
            path.write_bytes(bom + f"{comment} {FAB_VENDORED_COPYRIGHT}\n".encode("utf-8") + data[len(bom):])


def require_fab_build(stage: Path) -> None:
    """An asset built before the manual bridge install is the code Epic rejected: refuse to make project files from it."""
    leftover = [rel for rel in FAB_REMOVED_SOURCES if (stage / rel).exists()]
    if leftover or not (stage / FAB_MARKER).is_file():
        raise StepError(f"Not a manual-bridge Fab asset (marker {FAB_MARKER}, download sources left: {leftover}).")
    require_copyright(stage)
    require_no_executable(stage)


def require_copyright(stage: Path) -> None:
    missing = [p.relative_to(stage).as_posix() for p in code_files(stage) if not has_copyright(p)]
    if missing:
        raise StepError("The Fab asset needs a copyright comment at the top of every code file, missing in:\n" + "\n".join(missing))


def fab_zip(args) -> None:
    """The Fab asset unreal-mcp-plugin-fab-<version>.zip: the source asset WITHOUT any executable or way to fetch one.

    Epic's Fab review accepts source files only, so the per-RID bridge payloads are dropped (their .gitkeep
    placeholders stay), and it forbids downloading or starting an executable on the plugin's own: the marker switches
    the build to the manual install of docs/ARCHITECTURE.md §6.8. Fails if anything executable is left.
    """
    stage = stage_source_asset("UnrealMCP-Fab-Package")
    for rid in RIDS:
        payload = stage / "Source/ThirdParty/UnrealMcpBridge" / rid
        remove_tree(payload)
        payload.mkdir(parents=True)
        (payload / ".gitkeep").write_bytes(b"")  # the tracked placeholder stage-bridge replaced with the payload
    for rel in FAB_REMOVED_SOURCES:
        (stage / rel).unlink()
    (stage / FAB_MARKER).write_text("; Compiles the Fab build: no bridge download, no auto-start (UnrealMcpRuntime.Build.cs).\n", encoding="utf-8")
    stamp_vendored_copyright(stage)
    require_fab_build(stage)
    print(f"Fab asset: {count_files(stage)} file(s), no executable.")
    zip_dir(stage, ROOT / f"dist/unreal-mcp-plugin-fab-{args.version}.zip", prefix="UnrealMCP/")


def set_output(name: str, value: str) -> None:
    """A step output for later jobs (no-op outside Actions)."""
    if os.environ.get("GITHUB_OUTPUT"):
        with open(os.environ["GITHUB_OUTPUT"], "a", encoding="utf-8") as output:
            output.write(f"{name}={value}\n")


def extract_dist_asset(name: str, folder: str) -> Path:
    """Extract dist/<name> (a zip with one UnrealMCP/ folder) into RUNNER_TEMP/<folder>; returns its UnrealMCP/."""
    source = ROOT / "dist" / name
    if not source.is_file():
        raise StepError(f"{source} is missing: build or download that asset there first.")
    stage_root = temp() / folder
    remove_tree(stage_root)
    with zipfile.ZipFile(source) as archive:
        archive.extractall(stage_root)
    return stage_root / "UnrealMCP"


def write_pinned_descriptor(descriptor_path: Path, descriptor: dict, engine: str) -> None:
    """Only per-engine assets pin EngineVersion, always to `<engine>.0` (any hotfix of that minor)."""
    descriptor_path.write_text(json.dumps({**descriptor, "EngineVersion": f"{engine}.0"}, indent=2) + "\n", encoding="utf-8")


def fab_engine_zips(args) -> None:
    """One Fab project file per engine: unreal-mcp-plugin-fab-<version>-ue<engine>.zip, from dist/'s Fab zip.

    Epic's Fab review requires EngineVersion in the .uplugin of what it compiles, while every engine-independent asset must stay
    unpinned (UE flags a plugin pinned to another engine version as incompatible), so only these zips carry it. The release builds and attaches
    them; they take the checkout's ThirdPartyNotices.txt and Description, so rerunning this on a released version's
    Fab zip corrects that text without a release. In CI the zip names go to the step output `fab_engine_zips`.
    """
    stage = extract_dist_asset(f"unreal-mcp-plugin-fab-{args.version}.zip", "UnrealMCP-Fab-Engines")
    descriptor_path = stage / "UnrealMCP.uplugin"
    descriptor = ue_json.read(descriptor_path)
    description = ue_json.read(PLUGIN / "UnrealMCP.uplugin")["Description"]
    shutil.copy2(PLUGIN / "ThirdPartyNotices.txt", stage / "ThirdPartyNotices.txt")
    require_fab_build(stage)
    names = [f"unreal-mcp-plugin-fab-{args.version}-ue{engine}.zip" for engine in ENGINES]
    for stale in (ROOT / "dist").glob(f"unreal-mcp-plugin-fab-{args.version}-ue*.zip"):
        stale.unlink()  # the runner keeps dist/; the release attaches every match, so drop engines no longer built
    for engine, name in zip(ENGINES, names):
        write_pinned_descriptor(descriptor_path, {**descriptor, "Description": description}, engine)
        zip_dir(stage, ROOT / "dist" / name, prefix="UnrealMCP/")
    set_output("fab_engine_zips", " ".join(names))
    print(f"Fab project files for UE {', '.join(ENGINES)}: {count_files(stage)} file(s) each, no executable.")


def require_packaged_bridge(package: Path, staged: Path, rids=RIDS) -> None:
    """Both bridge copies of a BuildPlugin package, per RID: Binaries/ThirdParty (the resolver's staged path) and the
    Fab-surviving Source/ThirdParty. RuntimeDependencies stage Source/ThirdParty/UnrealMcpBridge/<rid>/ into
    Binaries/ThirdParty/UnrealMcpBridge/<rid>/; where UBT did not (design R6, or a RID of another platform), copy it
    from `staged` so the shipped zip always carries it. The Source copy must ship INSIDE the package too: Fab strips
    Binaries/, so it is what Epic's recompile (or a game package build) stages from."""
    for rid in rids:
        packaged = package / "Binaries/ThirdParty/UnrealMcpBridge" / rid
        if count_files(packaged) < 1:
            print(f"RuntimeDependencies did not stage {rid} into the package; applying the post-step copy from "
                  "Source/ThirdParty/UnrealMcpBridge/ (design R6 fallback).")
            shutil.copytree(staged / rid, packaged, dirs_exist_ok=True)
        binaries, source = count_files(packaged), count_files(package / "Source/ThirdParty/UnrealMcpBridge" / rid)
        print(f"Packaged bridge for {rid}: {binaries} file(s) in Binaries/, {source} in the Fab-surviving Source/.")
        if binaries < 1:
            raise StepError(f"Packaged plugin is missing the bundled bridge for RID '{rid}'.")
        if source < 1:
            raise StepError(f"Packaged plugin is missing the Fab-surviving Source/ThirdParty/UnrealMcpBridge/{rid} payload (FilterPlugin.ini).")


def plugin_zip(args) -> None:
    """BuildPlugin -Rocket with the staged signed bridge, verify both bridge copies, zip the PACKAGED plugin."""
    package = temp() / "UnrealMCP-Package"
    build_plugin(package)
    require_packaged_bridge(package, STAGED_BRIDGE)
    zip_dir(package, ROOT / f"dist/unreal-mcp-plugin-{args.version}.zip")


def prebuilt_zip(args) -> None:
    """The prebuilt Win64 editor plugin for this runner's engine: unreal-mcp-plugin-<version>-ue<engine>-win64.zip.

    BuildPlugin -Rocket of the released SOURCE asset (dist/unreal-mcp-plugin-source-<version>.zip, signed bridge
    inside), so a Blueprint-only project needs no build: the editor loads Binaries/Win64 as is. Same layout as the
    source asset (one UnrealMCP/ folder), the descriptor pinned to `<engine>.0` (the binaries load in that engine minor
    only), and only the win-x64 bridge payload (the other RIDs cannot run with these binaries; SHA256SUMS stays).
    """
    if not args.ue or not re.fullmatch(r"\d+\.\d+", args.ue):
        raise StepError("prebuilt-zip needs --ue <major>.<minor> (this runner's engine)")
    rid = PREBUILT_RIDS.get(env("UE_PLATFORM"))
    if not rid:
        raise StepError(f"A prebuilt plugin is built on Windows only (UE_PLATFORM={env('UE_PLATFORM')}).")
    plugin = extract_dist_asset(f"unreal-mcp-plugin-source-{args.version}.zip", "UnrealMCP-Prebuilt-Source")
    # Drop the other RIDs before the build, so BuildPlugin never copies or stages them.
    for other in set(RIDS) - {rid}:
        remove_tree(plugin / "Source/ThirdParty/UnrealMcpBridge" / other)
    package = temp() / "UnrealMCP-Prebuilt-Package"
    build_plugin(package, plugin=plugin)
    require_packaged_bridge(package, plugin / "Source/ThirdParty/UnrealMcpBridge", rids=[rid])
    if not (package / "Source/ThirdParty/UnrealMcpBridge" / BRIDGE_SUMS).is_file():
        raise StepError(f"The prebuilt plugin is missing Source/ThirdParty/UnrealMcpBridge/{BRIDGE_SUMS}.")
    descriptor_path = package / "UnrealMCP.uplugin"
    descriptor = ue_json.read(descriptor_path)
    binaries = package / "Binaries" / env("UE_PLATFORM")
    modules = module_names(descriptor_path)
    missing = [f"UnrealEditor-{name}.dll" for name in modules if not (binaries / f"UnrealEditor-{name}.dll").is_file()]
    if not modules or missing or not (binaries / "UnrealEditor.modules").is_file():
        raise StepError(f"The prebuilt plugin lacks editor binaries in {binaries} (UnrealEditor.modules, missing: {missing}).")
    write_pinned_descriptor(descriptor_path, descriptor, args.ue)
    name = f"unreal-mcp-plugin-{args.version}-ue{args.ue}-win64.zip"
    zip_dir(package, ROOT / "dist" / name, prefix="UnrealMCP/")
    print(f"Prebuilt plugin for UE {args.ue} ({rid}): {count_files(package)} file(s) -> dist/{name}")


def engines(_args) -> None:
    """The supported engines as the step output `engines` (a JSON list: the prebuilt matrix and verify-release)."""
    value = json.dumps(list(ENGINES))
    print(f"engines={value}")
    set_output("engines", value)


COMMANDS = {
    "clean-staged-bridge": clean_staged_bridge,
    "chain-sweep": chain_sweep,
    "build-plugin-dist": build_plugin_dist,
    "suite": suite,
    "teardown": teardown,
    "build-bridge": build_bridge,
    "smoke-host": smoke_host,
    "build-host": build_host,
    "smoke": smoke,
    "fixture-diff": fixture_diff,
    "stage-bridge": stage_bridge,
    "source-zip": source_zip,
    "fab-zip": fab_zip,
    "fab-engine-zips": fab_engine_zips,
    "plugin-zip": plugin_zip,
    "prebuilt-zip": prebuilt_zip,
    "engines": engines,
}


def main(argv: list | None = None) -> int:
    # The runner reads step output as UTF-8; a Windows console code page would mangle (or refuse) the rest.
    for stream in (sys.stdout, sys.stderr):
        stream.reconfigure(encoding="utf-8", errors="replace")
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=sorted(COMMANDS))
    parser.add_argument("--ue", help="the matrix engine version (suite, fixture-diff, prebuilt-zip)")
    parser.add_argument("--mode", default="verification", help="extension_suite.py mode (suite)")
    parser.add_argument("--version", help="release version (source-zip, fab-zip, fab-engine-zips, plugin-zip, prebuilt-zip)")
    args = parser.parse_args(argv)
    try:
        return COMMANDS[args.command](args) or 0
    except (StepError, subprocess.CalledProcessError) as error:
        print(f"::error::{error}", flush=True)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
