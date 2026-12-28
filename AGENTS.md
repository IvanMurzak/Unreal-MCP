# AGENTS.md — Unreal-MCP

Unreal-MCP connects MCP clients (Claude, Cursor, Copilot, …) to [Unreal Engine](https://www.unrealengine.com/)
— the Unreal sibling of Unity-MCP and Godot-MCP. **Editor mode** (default) drives the Unreal Editor;
opt-in **runtime mode** drives a running PIE / Standalone / packaged Development build.
The MCP server is the shared [GameDev-MCP-Server](https://github.com/IvanMurzak/GameDev-MCP-Server)
(`gamedev-mcp-server`); **no server code lives here** — server changes go to that repo.

**[`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) is authoritative** (defer to it on conflict; read the
relevant section before non-trivial work): IPC §1, tool registration §2, schema §3, dispatcher §4,
extensions §5, sidecar §6, UI §7, config §8, repo/CI §9, roadmap §10, risks §11, runtime §12, prompts &
resources §A. Other docs: [`README.md`](README.md) (users), [`docs/TOOLS.md`](docs/TOOLS.md) (canonical tool inventory),
[`docs/RELEASING.md`](docs/RELEASING.md), [`docs/EXTENSIONS.md`](docs/EXTENSIONS.md) (extension
authors), [`docs/RUNTIME-E2E.md`](docs/RUNTIME-E2E.md) (in-game walkthrough).

## Architecture

Unreal is C++ and cannot host the .NET McpPlugin/SignalR stack in-process, so it runs in an
auto-managed **.NET 10 sidecar** (`unreal-mcp-bridge`, `bridge/`), a local child of whatever loads the
plugin (Editor, or the game in an opt-in packaged build). The C++ plugin **listens** on loopback TCP; the
sidecar **dials** it with a one-shot token sent over **stdin** (never argv, never logged — §1.4) and
relays IPC ⇄ SignalR to the MCP server (cloud `ai-game.dev` by default, or a local `gamedev-mcp-server`).

Do not conflate the two child processes: `unreal-mcp-bridge` (always, when connected) and
`gamedev-mcp-server` (Custom/local mode only; downloaded by the CLI, pinned by
`cli/src/lib/server-version.ts` `SERVER_VERSION`, overridden by `UNREAL_MCP_SERVER_PATH`; the editor can
Start/Stop it via `FUnrealMcpServerManager`, Custom + http only).

**Runtime mode (§12).** Locked decisions: reuse the sidecar (no in-process C++ server); runtime infra +
`ping` live in `UnrealMcpRuntime`; a shipped game **never auto-connects**. `UUnrealMcpRuntimeSubsystem`
(a `UGameInstanceSubsystem`) only arms the listener; a connection is an explicit
`Connect(Host, Token, Mode, bAllowRemoteHost)` (C++, Blueprint, or `UnrealMcp.Connect` console command).
The runtime built-in surface is **`ping` only** (a system tool, so `tools/list` is legitimately empty;
the `UnrealMcp.RuntimeSubsystem` spec asserts the registry is exactly `{ping}`); all engine-development
tools are editor-only, and games bring their own via `IUnrealMcpToolProvider`. Security gates, all in
`Connect()` (§12.8): opt-in only; kill switch `UUnrealMcpRuntimeSettings::bRuntimeMcpEnabled`
(Project Settings → Plugins → Unreal MCP (Runtime), `DefaultGame.ini`, default false); Shipping gate `bUnrealMcpAllowShipping` in `*.Build.cs`
(default false → `UNREAL_MCP_ALLOW_SHIPPING=0`, also controls staging the sidecar into Shipping);
loopback host unless `bAllowRemoteHost=true`; loopback IPC + stdin token. Desktop only (Win64/Mac/Linux).
Consumers exclude the plugin from packaged games with a `TargetDenyList: ["Game","Client","Server"]` in
**their own `.uproject`** plugin reference (not our `.uplugin`); any game-module dependency on an
`UnrealMcp*` module overrides that.

## Layout

| Path | What lives there / where new files go |
| --- | --- |
| `UnrealMCP/` | The UE plugin (modules, conventions, UE build/test: [`UnrealMCP/AGENTS.md`](UnrealMCP/AGENTS.md)) |
| `extensions/` | Optional first-party plugins (eight), independent versions/releases ([guide](docs/EXTENSION-MONOREPO.md)) |
| `bridge/` | .NET 10 sidecar + xUnit tests ([`bridge/AGENTS.md`](bridge/AGENTS.md)) |
| `cli/` | `unreal-mcp-cli` npm package (TypeScript, commander, vitest): commands in `cli/src/commands/`, logic in `cli/src/lib/`, tests in `cli/tests/`. Published on npm; CI owns releases |
| `samples/` | Example extension plugins: `UnrealAITemplate/` (editor RQL module, docs/rql.md) and `UnrealAIRuntimeSample/` (runtime tools, §12.9) |
| `commands/` | Repo Python tooling (stdlib, Python 3.9+; tests in `scripts/test_commands.py`): `bump_version.py`, `release_github.py`, `test_module_uplugin.py` |
| `scripts/` | Python run by CI and locally: smokes (`connection_smoke.py`, `server_smoke.py`, `window_smoke.py`), the extension suite and its E2E runner, the machine-wide UE lock (`ue_machine_lock.py`), the UBT-mutex conflict retry (`ubt_conflict.py`), the private Zen server of the editors the suite and `connection_smoke.py` launch (`ue_zen.py`), the crashed-editor watch both share (`editor_watch.py`), the engine JSONC reader (`ue_json.py`); `test_*.py` unit tests |
| `tests/chain-fixtures/` | Byte-compared T2 chain fixtures (LF-pinned in `.gitattributes`) |
| `.github/` | Workflows, the `actions/ue-env` bootstrap and CI step scripts (`.github/scripts/ue_ci.py`, `ue_env.py`; `chain_*.py` are vendored). Every self-hosted UE step is Python, never `pwsh` (only the vendored chain resolver on hosted `windows-latest` uses it) |
| `docs/` | Design, release and operator docs; images in `docs/img/` |
| `build/` | macOS signing entitlements |

## Build / test (run only the legs you touch)

- **UE plugin** (`UnrealMCP/**`): see [`UnrealMCP/AGENTS.md`](UnrealMCP/AGENTS.md).
- **bridge** (`bridge/**`): `dotnet restore|build|test bridge/Unreal-MCP-Bridge.sln` (Debug; `--no-restore` / `--no-build`).
- **cli** (`cli/**`, Node 22.14+): `cd cli && npm install && npm run build && npm test`.
- **Live bridge e2e** (any tool-family change): server ⇄ bridge ⇄ headless editor over HTTP. Boot the
  editor with `UNREAL_MCP_BRIDGE_PATH`, `UNREAL_MCP_HOST=http://localhost:<port>` **and**
  `UNREAL_MCP_CONNECTION_MODE=Custom` (without it the sidecar dials Cloud and the server returns HTTP 500
  `No connected clients`). Assert tool sets via MCP `tools/list` on `POST /mcp`, not
  `/api/tools/<name>` (one tool only; drops `content[]` images). `/api/tools/<name>` needs
  `-H "Content-Type: application/json"`.

## Tool / prompt / resource surface

Built-in editor tools come in 8 families (Fab: `fab-search` / `fab-library` / `fab-add` / `fab-sign-in` reach the engine Fab plugin only by reflection, never link it; Python: `python-exec`, PythonScriptPlugin + the Code-Exec runtime vendored in
`UnrealMCP/Content/Python/Lib/site-packages/code_exec` — copy it from IvanMurzak/Code-Exec, never edit it here); [`docs/TOOLS.md`](docs/TOOLS.md) holds the canonical tool inventory (hand-maintained: update it and its translations when a registration changes). The editor
data layer is RQL ([`docs/rql.md`](docs/rql.md)): `rql-query` / `rql-mutate` / `rql-schema` (module `UnrealMcpRql`;
the sidecar parses the query text, the vendored C++ runtime executes the plan) — add editor data access as RQL members,
sources or operations (or an extension's `IUnrealMcpRqlModule`), not as new per-operation tools.
Tool ids are kebab-case, validated `^[a-z0-9]+(-[a-z0-9]+)*$`. Each tool is `Standard` (`tools/list` +
`/api/tools/<name>`) or `System` (`/api/system-tools/<name>` only, never shown to the AI — §2.4), declared
with `FUnrealMcpToolBuilder::ToolType(EUnrealMcpToolType::System)` and routed by the sidecar's
`SurfaceRoutingToolSink`. System tools: `ping`, `unreal-skill-create` (writes a C++ tool file into
`UnrealMcpEditor/Private/Tools/Skills/`; live only after a rebuild), `unreal-skill-generate`
(sidecar-side, `bridge/src/Tools/SkillGenerateTool.cs`), `editor-quit` (CLI sessions, below). Core prompt `level-design-brief`; core resources
`unreal://project/levels`, `unreal://project/icon` (fixed URIs only).

## Versioning

Extensions have independent semvers and component-prefixed release tags; use `scripts/extension_release.py`.
Core retains one semver for plugin / bridge / cli; `UnrealMCP/UnrealMCP.uplugin` `VersionName` is the source of truth.
`commands/bump_version.py` rewrites it plus the bridge csproj `<Version>`, `cli/package.json` (+ lock) and
the `cli/src/version.ts` `PACKAGE_VERSION` constant (no runtime `package.json` read — it breaks bundled binaries).
**Never bump from a feature task or hand-edit one alone** — the release flow owns versions
([`docs/RELEASING.md`](docs/RELEASING.md)). The consumed server version (`SERVER_VERSION`) is pinned
separately and diverges on purpose; bump it only after that shared release exists. The plugin↔sidecar
handshake is independent of it. NuGet pins: see `bridge/AGENTS.md`.

## Conventions

- **Naming:** plugin `UnrealMCP`; .NET namespace `com.IvanMurzak.Unreal.MCP.Bridge`; C++ rules in
  `UnrealMCP/AGENTS.md`.
- **Secrets:** `.env` stays gitignored (may hold `UNREAL_MCP_TOKEN`).
- **Commits:** conventional `<type>(<scope>): <description>` (scopes: plugin, bridge, cli, ipc, tools,
  dispatcher, schema, ui, sidecar, config, runtime, samples, ci, docs); `Closes #N`. Never `git add -A`.
  Never commit `Binaries/`, `Intermediate/`, `Saved/`, `bin/`, `obj/`, `node_modules/`, `dist/`, the
  `Source/ThirdParty/UnrealMcpBridge/<rid>/` payloads, or a generated `.sln` at a `.uproject` root
  (`bridge/Unreal-MCP-Bridge.sln` is the tracked exception).

## CI

`test_pull_request.yml` (`test-pull-request`) on PRs into `main`: bridge build + xUnit (ubuntu + windows),
`test-cli` on Node 22, 24 and 26 (`test_cli.yml`), and two UE jobs — `plugin BuildPlugin + Automation` and
`connection + tool smoke` (matrix `ue`: plugin `['5.5', '5.6', '5.7', '5.8', '5.9']` like `release.yml`, smoke
`['5.8']`; `UE_ROOT` resolved per runner by the `.github/actions/ue-env` action). UE jobs run on self-hosted
runners that carry the engine's label (e.g. `unreal-5-8`): PR `plugin` and `connection-smoke` on any OS
(Windows, macOS, Linux; the smoke host project is `tests/smoke-host`), release `plugin` / extension `test`
on a fixed Windows + macOS matrix (extension `test`: UE 5.7/5.8 on both, 5.9 on Windows only), release `build-plugin-zip` and `build-prebuilt-plugins` (one prebuilt Win64 plugin per engine, [RELEASING](docs/RELEASING.md#prebuilt-win64-plugins)) on Windows only. They are serialized by the machine-wide lock
`scripts/ue_machine_lock.py` ([RELEASING](docs/RELEASING.md#machine-wide-ue-lock)), and are
gated on `vars.UNREAL_RUNNER_READY` / `vars.UNREAL_SMOKE_READY == 'true'` and same-repo PRs — otherwise
SKIPPED, never red. `release.yml` is `workflow_dispatch`-only (`dry_run` input; validates UE 5.5–5.9; 5.9 on Windows only) and
publishes nothing on merge. A PR changing only `docs/**` and the root `AGENTS.md` skips all four legs and stays
green through the `docs-only gate` job (the list, and what it leaves out on purpose: `.github/scripts/docs-only.mjs`);
a dispatch or a `train/` label always runs in full. Keep this file and `docs/RELEASING.md` in sync with the workflows.

Shared suite: `scripts/extension_suite.py --engine <UE> --mode full` builds in isolation, then runs all Automation/E2E in one editor per engine.
