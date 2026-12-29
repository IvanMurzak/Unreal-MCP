# unreal-mcp-cli command reference

Every command, option, exit code and machine-output format of [`unreal-mcp-cli`](../README.md). `unreal-mcp-cli <command> --help` and `unreal-mcp-cli commands --format json` print the same from the installed version.

## Commands

| Command | What it does |
| --- | --- |
| `create-project <path>` | Scaffold a minimal Unreal Engine C++ project |
| `open [path]` | Launch the Unreal Editor, wiring `UNREAL_MCP_*` env vars (engine resolved via `EngineAssociation` + `LauncherInstalled.dat`). On desktop platforms it auto-runs a pre-launch build when the project/plugin still needs native editor binaries, then auto-dismisses the known startup blocker dialogs; pass `--no-build` or `--no-auto-dismiss-startup-dialogs` to skip either behavior. A headless editor the CLI started is closed first. `--headless` instead starts a CLI-owned windowless editor (like `exec`) and waits until it is ready; `--idle <seconds>` sets its idle shutdown (also for a CLI-owned window without `--headless`) |
| `close [path]` | Close the editor running a project: an editor the CLI started saves and quits first (as with `--owned-only`), any other is terminated. `--owned-only` closes only an editor the CLI started (`exec` / `open --headless`): the plugin saves dirty packages that have a path and quits; an editor you opened is never touched (`--force` kills a CLI-owned editor that does not quit in time). No `--url` needed: the lease records the server the editor was started against |
| `exec [code]` | Run Python in the editor through `python-exec` (code from the argument, `-f <file>` or stdin; `--include` helper files). Reuses any running editor of the project; otherwise starts a headless one (`-RenderOffscreen`, so cameras and screenshots still render; `--window` for a GUI) that serves the project's local MCP server and saves + quits after `--idle <seconds>` without tool calls (default 300). Parallel cold calls start one editor and run one pre-launch UBT build (`.ai-game-dev/session.json` lease + startup lock; `.ai-game-dev/.gitignore` keeps both out of git). An editor you opened that does not answer on the local server (e.g. Cloud mode) fails fast after 60 s with a hint instead of waiting out `--ready-timeout`. A `--url` port that the project's `portOverride` overrules is rejected. Prints the result on stdout and `print()` / `unreal.log*()` lines on stderr; `--raw` prints the response JSON |
| `install-plugin [path]` | Copy (or `--junction`) the UnrealMCP plugin into `<project>/Plugins` — default source = local repo checkout when present, else the version-matched GitHub source asset |
| `remove-plugin [path]` | Remove the installed plugin |
| `install-extension <id> [path]` | Install a third-party Unreal-MCP **extension** plugin into `<project>/Plugins/<name>`, enable it + its gating engine plugins (e.g. `Niagara`) in the `.uproject`, and (re)compile (on next editor open, or now with `--build`). `--source <dir>` installs from a local copy (offline/CI); by default the **newest GitHub release** is installed (catalog version = offline fallback); `--version <x.y.z>` installs an exact version. Idempotent. Never downgrades implicitly. See [Extensions](#extensions) |
| `configure` | Write `UNREAL_MCP_*` into `<project>/.env` and gitignore `.env` (§8) |
| `setup-mcp <agent>` | Write an MCP client config snippet for any agent in [Supported AI agents](#supported-ai-agents) (e.g. claude-code, codex, cursor). Over the default `http` transport it points the agent at the **project-pinned** cloud URL `<base>/mcp/p/<pin>` (so the agent routes to *this* project's editor); pass `--no-pin` for the bare `<base>/mcp` URL. When this machine is signed in, a Cloud config carries `Authorization: Bearer agd_pk_…` (this project's key, reused or minted) for every agent; `--oauth` writes a URL-only config instead (the agent runs its own login), `--regenerate-key` mints a new key and revokes the old one, and an explicit `--token` wins over both. With `--transport stdio` it instead downloads the pinned shared [`gamedev-mcp-server`](https://github.com/IvanMurzak/GameDev-MCP-Server) release into `<project>/Intermediate/UnrealMCP/server/<rid>/` (skipped when `UNREAL_MCP_SERVER_PATH` points at a local build) |
| `login` | OAuth device-code auth against ai-game.dev. Signs in once per machine into the shared machine credential store (`~/.ai-game-dev/credentials.json`): the default mints the account (agent) credential and derives the tool credential from it. `--tools-only` mints a tool credential only (CI/automation runners — the desktop App cannot pick it up); `--yes` confirms switching the machine to a different account; `--path <dir>` writes a project-local `.env` instead |
| `status` | Report project + plugin + running editor + connection + what the MCP server answers ([MCP server states](#mcp-server-states)). It is a report: it exits **0** whatever the server answers. With a project (`--path`, or the current folder when it holds a `.uproject`), exits **18** while a modal dialog blocks the editor, listing it with its buttons (see `dialog`); with an older plugin, when the editor log shows its `Editor blocked by modal dialog` line (written once a tool call waited on it). Exits **7** `UNREACHABLE` when the editor cannot start its Zen storage server because another session's or account's zenserver holds the Zen port (8558), read from the editor log: `data.editor.zenPortConflict` names the port, the holder (pid, session, account when readable) and what to do |
| `dialog [path]` | List the modal dialogs blocking the project's editor (title, text, buttons, id), or press a button: `--press <button>` (case-insensitive; `--id <id>` picks the dialog). Exit 6 `NOT_FOUND` when no open dialog has that button, 7 when no editor runs, 14 when the editor does not take the request within 5 s. Slate dialogs are invisible to Windows UI Automation, so the plugin serves the dialog on top from its modal loop through files in `<Project>/Saved/UnrealMCP/Dialogs/`: any OS, any connection mode (Cloud too), no server needed. A dialog shown before the plugin loaded (or a native message box) is not served: answer it in the editor |
| `wait-for-ready` | Block until the project's editor answers a ping through its MCP server (exit 14 on timeout, 2 `USAGE` at once with a token HTTP cannot carry; the message and `data.server` name the last [MCP server state](#mcp-server-states) and what to do). With a project, stops early (once two probes in a row read it from the editor log) with exit 7 `UNREACHABLE` when its editor cannot start its Zen storage server (the Zen port held by another session, see `status`); `data.zenPortConflict` carries the details. Commands that start or wait for an editor (`open --headless`, `exec`, `run-tool`, `run-system-tool`, `rql`, `tools`) print that reason once as a warning while they wait and add it to their failure (exit 7) |
| `rql [query]` | One RQL query from the command line, no JSON: `rql 'actors \| where Label starts-with "Tree" \| count'`. A query whose last stage is `set` or `call` goes to `rql-mutate` (`--dry-run`, `--max-targets <n>`), any other to `rql-query`; several queries separated by `;` (at most 10) run in order in one call (one ending in `set` / `call` sends the text to `rql-mutate`, where every query must end so); `--schema [type]` runs `rql-schema`; `-f <file>` (`-f -`: stdin) reads the query when a shell strips its quotes. Starts a headless editor like `run-tool`; text mode prints the answer's text (`--raw`: the response JSON). After a save (`SaveLevel()`, `SaveAll()`, `SaveAsset(...)`, `NewLevel(...)`) it prints the package files written (`Saved to disk: Content/Maps/Forest.umap`); a camelCase or SQL operator (`startsWith`, `like`) gets a hint with RQL's spelling. `rql --help` lists recipes |
| `run-tool <tool>` | Invoke an MCP tool over the local HTTP path. When no editor answers, starts a headless one like `exec` (a running editor, yours or the CLI's, is reused and never closed); `--no-start` disables that, `--once` closes the editor afterwards **only** if this call started it, `--nullrhi` starts it with `-nullrhi` (nothing renders, screenshot tools fail). A response with `status: "error"` exits 6. A call held by a modal dialog exits 18 `AWAITING_INPUT` with the dialogs (`data.dialogs`; `exec` and `run-system-tool` too) |
| `run-system-tool <tool>` | Invoke a system tool over the local HTTP path (same options as `run-tool`) |
| `tools [path]` | List the plugin's AI tools — hidden ones included — with their inputs, read from the editor (`unreal-tool-list`) and cached in `<project>/.ai-game-dev/tools.json` per installed plugin set, so it answers while the editor is closed (`--refresh` asks again; with no current cache it starts a headless editor like `run-tool`). Each tool is marked `[read-only]`, `[modifies]` or `[destructive]` from its MCP behaviour hints (as `unity-mcp-cli` and `godot-cli`; a tool that is not read-only and does not say `destructiveHint: false` counts as destructive); `--format json` and the cache carry them as `annotations`, and the details view prints them (`behaviour:`); a plugin older than the hints gives no marks. `--filter <regex>` (an exact tool name shows just that tool, with its description), `--details`, `--format json` |
| `compile [path]` | Build the editor target (`<Project>Editor`, or the engine `UnrealEditor` target with `-project=` for a content-only project) with UnrealBuildTool, without an editor, and print `file:line:col` diagnostics (structured errors and warnings with `--format json`). `--strict` fails on warnings. Refuses (exit 6, `PROJECT_OPEN`) while an editor has the project open, so it never fights Live Coding / hot reload |
| `test [path]` | Run Automation tests headless (`UnrealEditor-Cmd -nullrhi -unattended -ExecCmds="Automation RunTests <filter>;Quit" -ReportExportPath=<dir>`), building the editor target first when needed. The verdict comes from the report's `index.json`, never the editor's exit code: exit 0 pass, 8 failures, 6 no verdict (crash, build failure, no report), 14 `--timeout <seconds>` (the editor tree is stopped). `--filter` (default `Project`), `--output <dir>`, `--junit-output <file>`, `--format text\|json\|ndjson\|github` (`github` = `::error file=..,line=..::` annotations). A filter that matches no test exits 6 with `NO_TESTS_RAN` (nothing was verified; the message echoes the filter). Refuses while an editor has the project open (use `run-tool` there) |
| `commands` | Print a manifest of every command (arguments, options, defaults) and the exit codes, generated from the command tree (`--format json` for agents) |
| `bootstrap-local [path]` | Build the bridge from source into `Intermediate/UnrealMCP/` (§6) — the MCP server is downloaded from GameDev-MCP-Server releases, not built here |
| `update [path]` | Re-sync the installed plugin from a local source or the version-matched GitHub source asset. On a version change it **auto-cleans** the stale UE C++ build cache (`Intermediate/` + C++ `Binaries/`) so the editor recompiles cleanly — the bundled sidecar bridge under `Binaries/ThirdParty/` is refreshed from `Source/ThirdParty/` when the release source asset ships it, otherwise preserved, junction (dev) installs are never cleaned, and `--no-clean` opts out |
| `install-engine [version]` | Detect installed engines from `LauncherInstalled.dat`; link to the Epic launcher for missing versions (never installs directly) |
| `setup-skills [agent] [path]` | Write the agent skills into an agent's skills folder (default `claude-code`; `--list` shows all): `unreal-mcp-cli` (cold-start workflow, RQL recipes, compile / test, exit codes; `references/` for depth; rendered from the same source as `--help`) and `ai-game-dev-app`, offline; plus, when the project's editor answers, its `unreal-rql` skill (RQL and the installed extensions' guides) and one skill per tool, generated in a staging folder under the editor's `Saved/` and copied into `<path>`. `--offline` skips the editor, `--url` / `--token` pick it; a same-named skill unreal-mcp did not write is kept unless `--force`. |

## Exit codes and machine output

Shared with `unity-mcp-cli` and `godot-cli` (`unreal-mcp-cli commands` prints the table):

| Code | Meaning |
| --- | --- |
| 0 | Success |
| 1 | Generic or unclassified error |
| 2 | Usage error: bad flag or argument, an unknown tool or no project at the path (`NOT_FOUND`) (`--help` / `--version` exit 0). `update --check` keeps its own 2 = outdated |
| 4 | The account must accept the new Terms first (HTTP 451); nothing ran, the message has the link |
| 6 | The command ran and failed (tool error, compilation errors, test run without a verdict, project open, refused credentials) |
| 7 | The editor or MCP server could not be started or reached |
| 8 | The test run completed with failing tests |
| 14 | Timed out (also HTTP 408 / 504) |
| 17 | Busy: the server answered 503 / 429 (or another CLI holds the editor startup lock) |
| 18 | The editor is blocked by a modal dialog |

`--format text|json|ndjson` (default `text`) on `run-tool`, `run-system-tool`, `exec`, `status`, `wait-for-ready`, `compile`, `test` and `commands`. `json`: stdout carries exactly one envelope `{"success","command","data","errors":[{"code","message","httpStatus"}],"warnings"}`; `ndjson`: progress lines `{"type":"progress",...}` on stderr and the envelope as one line on stdout. In both, logs go to stderr. Error codes: `USAGE`, `TOOL_FAILED`, `UNREACHABLE`, `TIMEOUT`, `BUSY`, `AWAITING_INPUT`, `TESTS_FAILED`, `NO_TESTS_RAN`, `TEST_RUN_ERROR`, `COMPILATION_FAILED`, `PROJECT_OPEN`, `NOT_FOUND`, `NOT_AUTHENTICATED`, `LEGAL_ACCEPTANCE_REQUIRED`, `INTERRUPTED`, `ERROR`.

### MCP server states

`status` and a `wait-for-ready` that failed describe the MCP server in `data.server`: `{url, reachable, state, reason, httpStatus, code, message}`. `reachable` there says that the **server** answered; `message` says what to do. The states are the same in all three engine CLIs.

| `state` | Meaning | `reachable` | `code` |
|---|---|---|---|
| `ready` | The editor answered: tools can be called | `true` | — |
| `no-editor` | The server is fine, no Unreal Editor is connected to it: open the project, or check the AI Game Developer window | `true` | `NO_EDITOR_CONNECTED` |
| `sign-in-refused` | HTTP 401 / 403: sign in with `login`, or check the token (`message` names a [token that was left out](#which-token-goes-to-which-server)) | `true` | `NOT_AUTHENTICATED` |
| `legal-acceptance-required` | HTTP 451: the account must accept the new Terms first; `message` has the link. `wait-for-ready` ends at once (exit 4) | `true` | `LEGAL_ACCEPTANCE_REQUIRED` |
| `server-error` | Any other answer that is no ping result: a busy server, a proxy, a URL that is not the MCP server (also when it answers 200) | `true` | `SERVER_ERROR` |
| `unreachable` | No answer: connection refused, timed out, unknown host | `false` | `UNREACHABLE` |

The older top-level fields of `status` keep their meaning: `data.reachable` is true only when the **editor** answered (`state` is `ready`), and `data.probeReason` is the short cause. `data.server` is absent when the server was not asked (`--no-probe`, no connection, a token HTTP cannot carry: `probeReason` says so). Unlike `unity-mcp-cli status` and `godot-cli status`, which exit 4, 6 or 7 in these states, `unreal-mcp-cli status` exits 0: read `data.server.state`, or use `wait-for-ready`.

**A tool call that did not succeed** (`run-tool`, `run-system-tool`, `exec`, `rql`, `tools`) maps to the same exit code and error code in all three CLIs (the table lives in `@baizor/gamedev-cli-core`; `commands --format json` lists it as `errorCodes`). When the MCP server answered, its HTTP status decides, and the envelope error carries it: `errors[{code, message, httpStatus}]`.

| Condition | HTTP status | Exit | `errors[].code` |
|---|---|---|---|
| Bad arguments: a bad flag, tool arguments the CLI or the server rejected (any 4xx not listed here) | 400 (a 422 `[invalid_params]`) | `2` | `USAGE` |
| No tool by that name (list them with `tools`), or no project at the path | 404 | `2` | `NOT_FOUND` |
| No usable credentials, or the server refused them: sign in with `login` | 401, 403 | `6` | `NOT_AUTHENTICATED` |
| The account must accept the new Terms first: open the link in the message (a retry or a new sign-in does not help) | 451 | `4` | `LEGAL_ACCEPTANCE_REQUIRED` |
| The tool ran and reported an error (`status: "error"`, any 5xx not listed here) | 409, 422, 500 | `6` | `TOOL_FAILED` |
| The project's code did not build, so no editor was started | — | `6` | `COMPILATION_FAILED` |
| Connection refused or reset, no engine plugin connected to the server, plugin lost after the call was sent | 502 | `7` | `UNREACHABLE` |
| No answer in time: `--timeout`, or the server's own tool timeout | 408, 504 | `14` | `TIMEOUT` |
| Busy and did not run the call (reloading, rate-limited, another CLI call holds the editor); retry later | 503, 429 | `17` | `BUSY` |
| A modal dialog blocks the editor | — | `18` | `AWAITING_INPUT` |
| Anything else (the call was aborted, an unexpected error) | — | `1` | `ERROR` |

When `exec` / `run-tool` / `tools` must start an editor and the project's C++ does not compile, nothing is started: they exit 6 (`COMPILATION_FAILED`) with the `file(line,col)` errors and the build log path. An editor that started but never became ready names its log (`Saved/Logs/<Project>.log`).

**Cloud mode and the local server.** A Cloud-mode project on a machine that has signed in to ai-game.dev stays in Cloud mode: `exec` / `run-tool` call the editor connected to the cloud and never start a local one; a sign-in that cannot be used (expired, revoked, unreadable) fails with `NOT_AUTHENTICATED` (exit 6). Only a machine that never signed in falls back to the project's local server (an editor started by the CLI serves it; the project config is not changed). An explicit `--url` / `--token` is used as is ([which token goes to which server](#which-token-goes-to-which-server)). `exec --raw` is unchanged. `--nullrhi` (on `open --headless`, `exec`, `run-tool`, `run-system-tool`, `tools`) starts a headless editor with `-nullrhi`, which renders nothing: the screenshot tools return an error instead of an image. Without it a headless editor renders offscreen (`-RenderOffscreen`), screenshots included.

### Which token goes to which server

Every command sends a server only its own token: the readiness check, the tool call, and the request that asks an editor to quit.

| Token | Sent to |
|---|---|
| `--token`, or `UNREAL_MCP_TOKEN` in the environment of the command | The server of the call, `--url` included. Exception: when the project uses a remote server in Custom mode, the environment token is that server's and does not go to the project's local editor (`exec`, a started editor) without `--url`. `open --token` is for the server the new editor connects to: a local headless editor it replaces gets it only when that server is local too (Custom mode; without any setting the plugin uses the cloud) |
| `UNREAL_MCP_TOKEN` in the project's `.env` | The server `.env` names: the cloud with `UNREAL_MCP_CONNECTION_MODE=Cloud`, else `UNREAL_MCP_HOST`; without either, the server the project is set to use. An `UNREAL_MCP_HOST` in the environment that names another server does not get it: set `UNREAL_MCP_TOKEN` there too |
| The token saved in the AI Game Developer window | The server it is saved for: the cloud, or the Custom host |
| The ai-game.dev sign-in of this machine (`login`) | Only the server that issued it, for a project in Cloud mode without `--url` |

A token of the project (`.env`, the window) goes with `--url` only when scheme, host and port are those of its server, or both are on this machine. When a server refuses a call and a token was left out, the error names it and the server it is for; pass that server's own token with `--url <url> --token <token>`.

`setup-mcp --transport stdio` starts the project's local server, so it writes only a local token or `--token`, and warns when it leaves out an `UNREAL_MCP_TOKEN` of the environment or `.env`.

A sign-in that the server refuses (401) is renewed once and the server asked again. A tool call waits at most 40 seconds (less with a shorter `--timeout`) while another command renews the sign-in. `wait-for-ready` sends no renewal after `--timeout`, but finishes one that was sent. A token you set is never renewed. Ctrl+C, SIGTERM or closing the terminal after a renewal was sent waits until the new sign-in is saved, then ends the command; press Ctrl+C again to end it at once.

## Engine resolution

`open` reads the project's `.uproject` `EngineAssociation` and resolves it against the Epic launcher manifest (`LauncherInstalled.dat`): a version association (`"5.7"`) maps to the matching install; an empty association falls back to the highest installed engine; a GUID (source build) requires `--engine-root`. `install-engine` enumerates the same manifest and, for a not-yet-installed version, hands back a `com.epicgames.launcher://` deep link rather than performing the multi-GB download.

## Connection mode

`open` (and the `openProject` library call) select the editor's MCP target via `UNREAL_MCP_CONNECTION_MODE`: `Custom` points the plugin's sidecar at a local/self-hosted server (`--host`), `Cloud` at ai-game.dev. Set it explicitly with `--connection-mode <Custom|Cloud>`. When you omit it, supplying a `--host` **infers `Custom`** — a host implies a non-Cloud target, and the plugin otherwise defaults to `Cloud` and ignores the host (silently dialing the cloud). An explicit `--connection-mode` always wins over that inference; with neither a host nor a mode the variable is left unset and the plugin default applies. Under `--no-connect` no `UNREAL_MCP_*` variables (the mode included) are wired onto the editor at all.

## Library export

```ts
import { configure, openProject, runTool, detectInstalledEngines } from 'unreal-mcp-cli';
```

`dist/lib.js` exposes the command logic as a side-effect-free library: no argv parsing, no stdout, no process exit. Every function returns a `{ kind: 'success' | 'failure' }` discriminated union and never throws past the boundary — the same contract as the Unity/Godot CLIs.

## Extensions

An **extension** is a third-party UE C++ Editor (or Runtime) plugin that implements `IUnrealMcpToolProvider` (see [`docs/EXTENSIONS.md`](https://github.com/IvanMurzak/Unreal-MCP/blob/main/docs/EXTENSIONS.md)) and contributes MCP tools to the core Unreal-MCP plugin. `install-extension` is the install channel for them:

```bash
# The newest GitHub release of the extension (the default channel):
unreal-mcp-cli install-extension com.acme.niagara ./MyGame

# An exact release version (may downgrade):
unreal-mcp-cli install-extension com.acme.niagara ./MyGame --version 1.2.0

# From a local copy (offline / CI / dev — mirrors godot-cli install-plugin --source):
unreal-mcp-cli install-extension com.acme.niagara ./MyGame --source ../Unreal-AI-Niagara/MyNiagaraExt

# Compile immediately instead of on next editor open:
unreal-mcp-cli install-extension com.acme.niagara ./MyGame --source <dir> --build
```

It (1) resolves `<id>` against the **shared extension catalog**, then resolves the **newest release online** (the `https://github.com/<repo>/releases/latest` redirect — no API rate limit, never a draft or prerelease; the tag must be a plain `vX.Y.Z` and the release must carry `<pluginName>-<X.Y.Z>.zip`). The catalog `version` is only the **last known release**, used when that resolution fails (offline, no matching asset). An explicit `--version` skips resolution and wins; an installed copy newer than the resolved version is kept, never downgraded implicitly. (2) places the plugin into `<project>/Plugins/<pluginName>/`, (3) enables the extension **and its gating engine plugins** (e.g. `Niagara`, read from the extension's own `.uplugin` `Plugins[]` ∪ the catalog hint) in the `.uproject`, and (4) compiles it. It is **idempotent** — a re-run that finds the same version already installed and enabled writes nothing.

**Catalog / manifest format.** The installable extensions are listed in a shared, **engine-agnostic** catalog (`src/utils/extensions-catalog.ts`, the typed mirror of the source-of-truth `extensions.catalog.json` — `{ schemaVersion, extensions[] }`, the same shape as Godot's `addons/godot_mcp/extensions.catalog.json`; a parity test keeps the two in lockstep). Each `ExtensionDescriptor` carries `extensionId` (reverse-DNS resolve key), `name`, `pluginName` (the `Plugins/<pluginName>` folder), `repo` (GitHub release source), `version` (last known release — offline fallback only), **`minCoreVersion`** (the minimum core Unreal-MCP version — surfaced as a warning when unmet), `enginePlugins` (gating plugins), and `tools`. The catalog currently lists **Niagara Tools** (`com.ivanmurzak.unreal-ai-niagara`); `--source <dir>` installs an unpublished or off-catalog extension regardless (the descriptor is then synthesized from the source `.uplugin`).

**Pluggable install source (Fab-ready).** `resolveInstallSource` (`src/utils/extension-source.ts`) is the single decision point for *where* the files come from — `--source` (local) or the GitHub release (github.com-only, fail-closed). A future **Fab** (Epic marketplace) channel is added as one new `kind` there plus a materializer branch, **without touching callers**.

**Compile-on-install strategy (chosen + documented).** Extensions ship as **source** and are compiled by Unreal's desktop build tooling. The default is **source-ship + compile-on-next-editor-open** (the install reports `rebuildRequired: true`); `--build` opts into an **eager** compile against the resolved engine on **Windows / macOS / Linux**. Source-ship is chosen over shipping precompiled-per-UE-version binaries because UE plugin binaries are version/config/platform-specific and ABI-unstable across engine minors — exactly why the core `install-plugin` also ships source and excludes the stale build cache.

**Engine-agnostic API.** `installExtension(opts)` and its `ExtensionDescriptor` / `InstallExtensionResult` shapes are deliberately engine-neutral (no Unreal-only types in the signature) so `unity-mcp-cli` / `godot-cli` can adopt the identical surface — the Unreal-specific bits (plugin placement, `.uproject` enable, UBT) live behind it.

## Develop

```bash
npm install
npm run build   # tsc -> dist/ (ESM)
npm test        # vitest (unit tests; fixtures under tests/fixtures/)
node bin/unreal-mcp-cli.js status

# Optional end-to-end integration test (NOT part of the default run):
UNREAL_MCP_CLI_INTEGRATION=1 npm test
```

## Supported AI agents

`unreal-mcp-cli setup-mcp <agent>` writes a ready-to-use MCP client config so your favorite AI coding agent can drive the Unreal Editor: Claude Code, Claude Desktop, Cursor, VS Code / Visual Studio Copilot, Rider (Junie), GitHub Copilot CLI, Gemini, Antigravity, Cline, OpenCode, Codex, Kilo Code, or a custom config. `setup-mcp --list` shows each agent's id and config path.

```bash
unreal-mcp-cli setup-mcp claude-code -p ./MyGame    # pinned <base>/mcp/p/<pin> URL (routes to this project)
unreal-mcp-cli setup-mcp claude-code -p ./MyGame --no-pin   # bare, unpinned <base>/mcp URL instead
unreal-mcp-cli setup-mcp claude-code -p ./MyGame --oauth           # URL-only; the agent signs in itself
unreal-mcp-cli setup-mcp claude-code -p ./MyGame --regenerate-key  # new project key; the old one is revoked
unreal-mcp-cli setup-mcp cursor -p ./MyGame --transport stdio
```
