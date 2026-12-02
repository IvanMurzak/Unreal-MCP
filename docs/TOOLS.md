<b>[English](TOOLS.md) | [中文](TOOLS.zh-CN.md) | [日本語](TOOLS.ja.md) | [Español](TOOLS.es.md) | [فارسی](TOOLS.fa.md) | [हिन्दी](TOOLS.hi.md) | [العربية](TOOLS.ar.md)</b>

# Unreal-MCP tools

The canonical inventory of the tools the **UnrealMCP** editor plugin registers. Unreal-MCP ships **built-in tools, grouped in families,** that your AI agent can call, plus **system tools** it cannot (host plumbing for the CLI and the desktop app). Tool ids are kebab-case (`rql-query`, `blueprint-compile`), the same convention as Unity-MCP and Godot-MCP. [Extensions](#extensions) and [your own plugins](EXTENSIONS.md) add more.

| Family | Tools |
| --- | --- |
| RQL data layer | `rql-query`, `rql-mutate`, `rql-schema` |
| Blueprint | `blueprint-*`: create, get, add-component, remove-component, add-variable, modify-variable, set-default, add-function, add-event, compile, spawn |
| Source / C++ | `source-*`: read, create-class, update, delete, list, compile |
| Screenshot | `screenshot-*`: viewport, game-view, camera, isolated |
| Fab | `fab-search`, `fab-library`, `fab-add`, `fab-sign-in` |
| Console | `console-run-command` |
| Python | `python-exec` |
| Tool list | `unreal-tool-list` |
| **System** (not shown to the AI) | `ping`, `unreal-skill-create`, `unreal-skill-generate`, `editor-quit` |

> **Source of truth.** Standard tools: `UnrealMcp*Tools.cpp` in `UnrealMCP/Source/UnrealMcpEditor/Private/Tools/` (except `UnrealMcpSkillTools.cpp`) and `UnrealMcpRqlTools.cpp` in `UnrealMcpRql`. System tools: `UnrealMcpPingTool.cpp`, `UnrealMcpSkillTools.cpp`, `UnrealMcpEditorSession.cpp` and the sidecar's `SkillGenerateTool.cs`. Update this page when a registration changes.

All standard tools are **editor-only**. A runtime (in-game) connection serves only `ping` plus the tools your game registers: see [RUNTIME.md](RUNTIME.md).

## Families in detail

<details>
  <summary><b>RQL — the data layer</b></summary>

One query language for the whole editor instead of one tool per operation ([`docs/rql.md`](rql.md)): find actors, components and assets, read members, filter, aggregate, and change them in one call. It replaces the former actor, object, asset, level, editor-state, selection, console-log and reflection tools.

| Tool id | What it does |
| --- | --- |
| `rql-query` | Read-only RQL query over the live editor (`actors | where $ is PointLight | select $ref Label Intensity`); compact table results; several queries separated by `;` in one call |
| `rql-mutate` | RQL query ending with `set` / `call` (`... | set Location = "(0, 0, 100)"`, `editor | call SpawnActor("PointLight")`): all-or-nothing, one undo step, `dry_run` previews; several separated by `;` are one change each |
| `rql-schema` | Sources, functions, the installed extensions and the classes in the editor world; `type` lists one type's members and methods; `guide` returns an installed extension's guide (`{"guide": "landscape"}`) |

Beyond reflected properties, RQL reaches DataTable rows (`dataTables`, `Rows["Sword"].Damage`), gameplay tags as text (`gameplayTags`, `set Tags = ["Ability.Fire"]`), Project Settings saved to their ini (`unreal.settings("Maps & Modes")`) Blueprint graphs (`EventGraph | call AddCallFunction("PrintString")`, pin connections, `call Compile()`), Widget Blueprint trees (`call AddWidget("Button", "Ok", parent)`) and Level Sequences (bindings, tracks, `call AddKey("Location.X", 30, 100)`). Materials report their compile errors per feature level and shader platform and the usage flags the meshes using them need (`unreal.asset("/Game/M_Rock") | call Compile()`, `CompileErrors`, `MissingUsages`), which `python-exec`'s `recompile_material` does not; a material that fails to compile also shows in the editor diagnostics note.

The `unreal-rql` skill (written by `unreal-skill-generate`) teaches the language and lists what installed extensions add.

</details>

<details>
  <summary><b>Blueprint family — Unreal's flagship surface</b></summary>

| Tool id | What it does |
| --- | --- |
| `blueprint-create` | Create a new Blueprint class from a parent `UClass` path |
| `blueprint-get` | Graph summary for LLM inspection (variables, components, functions/events, parent chain) |
| `blueprint-add-component` | Add a component via the Simple Construction Script |
| `blueprint-remove-component` | Remove an SCS component |
| `blueprint-add-variable` | Add a typed member variable |
| `blueprint-modify-variable` | Modify a member variable |
| `blueprint-set-default` | Edit a CDO (class-default) property |
| `blueprint-add-function` | Add a function stub (entry/result nodes wired) |
| `blueprint-add-event` | Add/bind an event stub (BeginPlay, Tick, input, …) |
| `blueprint-compile` | Compile the Blueprint and return a **structured error/warning list** (the AI feedback loop) |
| `blueprint-spawn` | Instance the Blueprint into the current level |

</details>

<details>
  <summary><b>Console family</b></summary>

| Tool id | What it does |
| --- | --- |
| `console-run-command` | Run a console command / CVar |

Logs, PIE state and the selection are RQL: `console | where Verbosity == "Error"`, `editor | set IsPlaying = true`, `editor | set Selection = [...]`. Play testing simulates the game inside the call (deterministic, independent of the editor ticking between calls): `editor | call StartPlay()`, `editor | call AdvancePlay(1.5, 0, "W, LeftShift")` (holds keys for 1.5 s, returns the pawn's location, velocity, how far the call moved it, movement mode and applied mapping contexts; a fourth argument saves the game view every that many frames), `editor | call StopPlay()`; the Enhanced Input extension adds `enhancedInput | call InjectInput(action, value, seconds)` ([docs/rql.md](rql.md#play-testing)).

</details>

<details>
  <summary><b>Tool list family</b></summary>

| Tool id | What it does |
| --- | --- |
| `unreal-tool-list` | List every tool, including the ones hidden from `tools/list` (marked hidden; they still run when called by name); regex `filter`, `includeDescription`, `includeInputs`; each row carries the tool's MCP behaviour hints (`annotations`: `readOnlyHint` / `destructiveHint` only when the tool declared them) |

</details>

<details>
  <summary><b>Python family</b></summary>

| Tool id | What it does |
| --- | --- |
| `python-exec` | Run Python in the editor (full `unreal` API, pre-imported): plain statements, the last expression is the result, `print` comes back as logs, errors point at `snippet.py` lines; `include` adds helpers from `<Project>/.ai-game-dev/snippets`: a `.py` file runs into the snippet's namespace before the code (not importable), a folder goes on `sys.path` (its modules are importable); `timeout` (seconds, default 30) stops a runaway snippet |

Uses the engine's PythonScriptPlugin (enabled by Unreal-MCP; editor-only, never in a packaged game) and the [Code-Exec](https://github.com/IvanMurzak/Code-Exec) runtime vendored in `UnrealMCP/Content/Python`. Blueprint graph wiring is not exposed to Python: use the Blueprint tools for that.

`python-execute`, the tool's old name, still runs as a hidden alias of `python-exec` for the next releases (calls by the old name keep working, and an `enabledTools` / `hiddenTools` entry with it is read as `python-exec`; an agent's permission rule for the old name does not cover `python-exec`); it is not in `tools/list`, has no skill file, and will be removed. Use `python-exec`.

</details>

<details>
  <summary><b>Fab family — search and add Fab content</b></summary>

| Tool id | What it does |
| --- | --- |
| `fab-search` | Search the [Fab](https://www.fab.com) marketplace (`query`, `listingType`, `freeOnly`, `sort`, paging); returns each listing's uid, title, type, price, formats and the Unreal Engine versions Fab lists |
| `fab-library` | List the Fab assets the signed-in user owns, with where each is already imported; `filter` searches the whole library |
| `fab-add` | Download a listing the user owns and import it like the Fab panel's *Add to Project* (Unreal Engine packs, Megascans with `quality`, glTF/FBX); returns the content folder, skips listings already in the project; saves the packages the import created and left only in memory (Megascans / glTF), with their in-memory dependencies, then reports any still unsaved under the folder (`requirements.savedPackages`, `requirements.unsavedPackages`; a check that found no package file says why in `requirements.packagesNotChecked`); checks the import against this editor (packages saved by a newer engine make it an error; unreadable or too old files are warnings) and returns `requirements`: plugins its content needs and whether they are enabled, startup cvars (Nanite Assemblies) and their values, unresolved references; reparents the instances this call imports of a read-only engine base material (M_MS_Base) to fab-add's own copy for this engine version (`localBaseMaterial`; never a listing already in the project or instances with unsaved changes) |
| `fab-sign-in` | Sign the user in to Fab in this editor: opens Epic's sign-in page in the browser and waits for the user (answers at once when already signed in, and at once with the reason when Epic's sign-in service did not start in this editor). The only Fab tool that opens a browser |

They drive the engine's own Fab plugin (on by default since UE 5.5): its Epic sign-in and its import workflows. `fab-library` / `fab-add` without a sign-in answer at once and never open a browser: they tell the agent to ask the user in the chat (`AskUserQuestion`, a blocking card in the AI Game Dev App's desktop and CLI chats) and to call `fab-sign-in` only when the user agreed, so an unattended run never leaves a sign-in tab open on its own; `fab-search` says whether adding will need a sign-in. To sign in ahead of a run, ask the agent to run `fab-sign-in`, or open Fab from the editor's toolbar. Epic remembers the sign-in on the computer, and the editor restores it by itself when it starts (no panel, no browser), so it lasts across editor restarts. Buying, or adding a free listing to the library, stays on fab.com. Complete projects and engine code plugins are installed from the Epic Games Launcher, not added to a project.

</details>

<details>
  <summary><b>Source / C++ family</b></summary>

| Tool id | What it does |
| --- | --- |
| `source-read` | Read a project C++ source file (sliced) |
| `source-create-class` | Scaffold a new C++ class (header + cpp from templates) |
| `source-update` | Edit a source file |
| `source-delete` | Delete a source file |
| `source-list` | List module source files |
| `source-compile` | Compile project C++ (Live Coding when active, else UBT) with a structured error report; new classes or changed reflected declarations (`restartRequired`) say how to rebuild and restart the editor |

All file operations are jailed to `<Project>/Source/`.

</details>

<details>
  <summary><b>Screenshot / viewport-capture family</b></summary>

| Tool id | What it does |
| --- | --- |
| `screenshot-viewport` | Capture the active editor viewport; optional `savePath` also writes the PNG inside the project |
| `screenshot-game-view` | Capture the PIE / game view; optional `savePath` as above |
| `screenshot-camera` | Render from a resolved camera actor via `USceneCaptureComponent2D`; optional `savePath` as above |
| `screenshot-isolated` | Render an actor in isolation (transient SceneCapture2D + show-only list); optional `savePath` as above |

Captures return a base64 **PNG as MCP image content** so the LLM can inspect the render directly. Each capture renders a new frame at call time, also while the editor window is in the background or minimized, and its text says whether the frame is fresh and whether effects and animation were ticking. While an AI agent is connected, the plugin keeps the editor ticking and rendering at full rate in the background (also when minimized) ("Use Less CPU when in Background" is overridden for that session only; your saved preference is unchanged). Dimensions are clamped (default 1024, hard cap 2048 per side). Pixel capture needs an editor that renders: windowed, or headless with `-RenderOffscreen` (the `unreal-mcp-cli` default). Under `-nullrhi` nothing renders, so these tools return an error that names `-nullrhi` and the fix.

</details>

<details>
  <summary><b>System tools — NOT exposed to your AI</b></summary>

These are **system tools**: host plumbing the `unreal-mcp-cli` and the desktop app drive directly over `POST /api/system-tools/<name>`. They are deliberately absent from MCP `tools/list`, so they never appear to (or spend tokens in) an AI session — the same split Unity and Godot use for their system tools.

| Tool id | What it does |
| --- | --- |
| `ping` | Liveness probe — round-trips the plugin ⇄ sidecar ⇄ server chain |
| `unreal-skill-create` | Generate a new MCP tool as a C++ file in the plugin's editor module. **Requires an editor rebuild** before the new tool is callable (Live Coding, or rebuild the project) — the result says so explicitly. Needs a source install of the plugin |
| `unreal-skill-generate` | Regenerate every `SKILL.md` from the registered tools into a project-relative skills folder (default `.claude/skills`) |
| `editor-quit` | Save dirty packages that have a path and quit an editor a CLI session started (`unreal-mcp-cli close --owned-only`). Refuses unless `nonce` matches the session lease, so it never closes an editor you opened |

</details>

## Extensions

Install an extension when your project uses one of the engine systems below, or [create your own](EXTENSIONS.md). Each extension is an RQL module: it extends the core `rql-query` / `rql-mutate` / `rql-schema` tools and adds its guide to the `unreal-rql` skill, so no separate MCP tools appear in `tools/list`.

```bash
unreal-mcp-cli install-extension com.ivanmurzak.unreal-ai-gas "<UEProject>"
```

Extensions need Unreal Engine 5.7+ (Mesh Terrain, Mesh Terrain Water 5.8+), Unreal MCP 0.26.0+ (ControlRig, Landscape, MeshTerrain, MeshTerrainWater 0.34.0+, EnhancedInput 0.29.0+) in the same project, and a C++ toolchain: releases ship as source and compile for your project (on next editor open, or now with `--build`). The install id is `com.ivanmurzak.unreal-ai-<id>` with the id from the table below. Install options (`--version`, `--build`, offline `--source`): [Installing an extension into a project](EXTENSIONS.md#installing-an-extension-into-a-project).

| Extension (id) | Description |
| --- | --- |
| **[AI&nbsp;Control&nbsp;Rig](../extensions/UnrealAIControlRig/README.md)**<br>`control-rig` | Create rigs with bones, controls and a two-bone IK solver; query Control Rig blueprints and components |
| **[AI&nbsp;Enhanced&nbsp;Input](../extensions/UnrealAIEnhancedInput/README.md)**<br>`enhanced-input` | Query Input Actions and Mapping Contexts, create actions and contexts, map keys |
| **[AI GAS](../extensions/UnrealAIGAS/README.md)**<br>`gas` | Gameplay Ability System authoring without C++: effects (cost, cooldown, damage, regeneration), ability Blueprints, ability system components with a ready-made Health / Mana / Stamina attribute set, input bindings, Play In Editor checks |
| **[AI Landscape](../extensions/UnrealAILandscape/README.md)**<br>`landscape` | Landscape and Water: create, sculpt and paint landscapes; create oceans, lakes and rivers; query landscapes, water bodies and water zones |
| **[AI Mesh&nbsp;Terrain](../extensions/UnrealAIMeshTerrain/README.md)**<br>`mesh-terrain` | Experimental, UE 5.8+: Mesh Terrain (Mesh Partition): create terrains (flat or from a heightmap); query, add, edit, reorder and remove modifiers; sculpt and paint; surface height, slope and paint channels; rebuild and wait for the build |
| **[AI Mesh&nbsp;Terrain&nbsp;Water](../extensions/UnrealAIMeshTerrainWater/README.md)**<br>`mesh-terrain-water` | Experimental, UE 5.8+: Water plugin bodies on a Mesh Terrain (MeshPartitionWater): lakes and rivers whose water modifiers carve the terrain, the ocean; attach, detach and delete; the water zone; each body's readiness and problems |
| **[AI Niagara](../extensions/UnrealAINiagara/README.md)**<br>`niagara` | Niagara VFX: query systems and their emitters, place systems in the level |
| **[AI PCG](../extensions/UnrealAIPCG/README.md)**<br>`pcg` | Procedural Content Generation: author PCG graphs (nodes, connections, settings, parameters), place them on volumes, generate scatters (forests, rocks, props) and read the counts |

## Per-tool visibility

Every tool has a **Visible** checkbox in the **MCP Tools** window — the standalone **MCP Tools** tab (registered under the editor's **Tools** menu). The window shows each tool's title, family, and description, plus an "N / M tools visible" summary line. **Visible** only decides whether the tool is **listed in the MCP `tools/list`**, i.e. whether AI agents see it. It is not an access control: a hidden tool still runs when a client calls it by name (`tools/call`), and `unreal-tool-list` lists hidden tools too (marked hidden) so an agent can find them.

Two settings apply (see [ARCHITECTURE](ARCHITECTURE.md) §7/§8):

- the **`enabledTools` whitelist** (overridable via `UNREAL_MCP_TOOLS`) decides whether a tool is **served at all** — when non-empty, only listed tools are served, and any other tool is neither listed nor callable (`Execute()` refuses it); empty means "no filter";
- the **`hiddenTools` list** — the Visible checkboxes you flip in the UI — hides a served tool from `tools/list`.

Both are persisted across editor sessions and survive an extension hot-reload (a re-registered tool inherits the retained setting, so a rebuild never shows a tool you hid). A config file from an older plugin version keeps working: its `disabledTools` list is read as `hiddenTools`, and the next save writes `hiddenTools`.

All connection settings live in the single **AI Game Developer** main window's Connection section (there is no separate Settings tab or Project-Settings page — Unity-MCP parity). The **MCP Prompts** and **MCP Resources** windows are wired but ship empty in this release — each renders a subdued empty-state message (the "N / M visible" summary is unique to the Tools window).
