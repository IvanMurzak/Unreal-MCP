# Releasing Unreal-MCP

> First-party extensions now use independent component releases and an online CLI index.
> See [the monorepo test/release guide](EXTENSION-MONOREPO.md); it supersedes legacy per-repository release instructions below.


This document is the operator runbook for the CI/CD workflows under
`.github/workflows/`. It covers the PR test pipeline, the gated release pipeline,
the self-hosted Unreal runner, the dry-run rehearsal procedure, and the required
secrets / repository variables.

The authoritative design is [`docs/ARCHITECTURE.md`](ARCHITECTURE.md) §9
(repo / versioning / tests / CI). This file is the operational complement —
keep the two in lockstep, and keep the CI command surface 1:1 with the
implement-task profile `test.md` (infra repo).

For the short operator "what do I run?" flow, see
[`docs/GITHUB-RELEASE-RUNBOOK.md`](GITHUB-RELEASE-RUNBOOK.md). The wrapper
script documented there (`commands/release_github.py`) does **not** bypass this
file's contract — it only wraps `commands/bump_version.py` and `release.yml`.

## Release checklist — operator-gated leaves

The following actions are **deliberately operator-gated** and are **not** performed by a normal
merge, by CI on a feature/docs PR, or by any automated task. GitHub Releases and npm publishes are
CI-backed, but only a manual `workflow_dispatch` of `release.yml` on `main` publishes — merging a
version bump publishes nothing. The Fab portal step (File Links, submit for review) remains manual:

- [ ] **GitHub Release + `v<version>` tag.** Land a deliberate `VersionName` bump on `main` (run
      `commands/bump_version.py`, commit, merge), then dispatch `release.yml` on `main` with
      `dry_run=false`. `check-version` FAILS the run if `v<version>` already exists.
- [ ] **`unreal-mcp-cli` publish.** The initial npm bootstrap was manual; subsequent publishes are
      CI-owned through `release.yml`'s OIDC `publish-npm` job. Do **not** hand-publish from a feature
      branch or a normal docs/code PR. The historical one-time bootstrap runbook remains below for
      reference.
- [ ] **Fab (Epic marketplace) submission.** The portal step is manual — the release pipeline produces the
      executable-free Fab asset (`unreal-mcp-plugin-fab-<version>.zip`) and **the per-engine zips to submit**
      (`unreal-mcp-plugin-fab-<version>-ue<engine>.zip`, C5 below), the dedicated source-plugin zip
      (`unreal-mcp-plugin-source-<version>.zip`, the CLI install asset), the packaged
      BuildPlugin zip (`unreal-mcp-plugin-<version>.zip`) and the [prebuilt Win64 plugins](#prebuilt-win64-plugins)
      (`unreal-mcp-plugin-<version>-ue<engine>-win64.zip`), but no job submits to Fab. Fab carries
      its own metadata/screenshot requirements and an Epic review; do it by hand when the listing
      is ready. The `-fab-` zips ship no executable (Epic rejected the bundled sidecar; Fab users
      download it by hand, `docs/ARCHITECTURE.md` §6.8), the distributed `.uplugin` ships no
      test module, and `FilterPlugin.ini` is complete — see [Fab source-submission readiness](#fab-epic-marketplace-source-submission-readiness-139187) below.

A merge to `main` publishes nothing: `release.yml` has no `push` trigger. The safe rehearsal is a
`dry_run=true` dispatch (below), which exercises every test + artifact job and skips every
npm/tag/Release/Discord job.

## Workflows at a glance

| Workflow | Trigger | What it does |
| --- | --- | --- |
| `test_pull_request.yml` | `pull_request` to `main` (+ manual) | Fans out the PR test legs: bridge build+xUnit (ubuntu + windows), cli node 22/24/26, and — when a runner is registered — the UE 5.5–5.9 plugin BuildPlugin + Automation legs. A PR changing only `docs/**` and the root `AGENTS.md` skips the legs and stays green through the `docs-only gate` job (`.github/scripts/docs-only.mjs`); a dispatch or a `train/` label always runs in full. |
| `test_cli.yml` | `workflow_call` (reusable) | Builds + tests `unreal-mcp-cli` on Node 22, 24 & 26. Called by both `test_pull_request.yml` and `release.yml`. |
| `release.yml` | manual `workflow_dispatch` **only** | Dispatch-only release: builds + **code-signs** the self-contained bridge per RID, validates the plugin Automation leg across UE 5.5/5.6/5.7/5.8/5.9, publishes a dedicated **source** plugin asset for CLI installs and an executable-free **Fab** asset, **bundles the signed sidecar into the packaged plugin** (BuildPlugin), builds a **prebuilt Win64 plugin per supported engine**, and (on a real run) publishes `unreal-mcp-cli` to npm, cuts the GitHub Release + tag, verifies both, and announces in Discord. `dry_run=true` rehearses everything without publishing. |

### The signed self-bootstrapping sidecar bundle (release.yml artifact graph)

The packaged plugin ships the **signed, self-contained** `unreal-mcp-bridge` for
all four RIDs (`win-x64`, `osx-arm64`, `osx-x64`, `linux-x64`), so the end user
installs no .NET and performs no first-run download — the plugin is
self-bootstrapping out of the box (`docs/ARCHITECTURE.md` §6 BUNDLE model). The
artifact jobs in `release.yml`:

- **`build-bridge-macos`** (self-hosted `[self-hosted, macOS, ARM64]`, the owner's Mac) — publishes osx-arm64 / osx-x64 /
  linux-x64 self-contained, **codesigns** the two osx apphosts (hardened runtime
  + `build/entitlements.mac.plist`) and **notarizes** them, then uploads the raw
  signed dirs (staging input) + the per-RID release zips. linux-x64 ships
  unsigned (no Linux code-signing standard — matches GameDev-MCP-Server).
- **`build-bridge-windows`** (`windows-latest`) — publishes win-x64
  self-contained and signs the `.exe` via **Azure Trusted Signing**, then uploads
  the raw signed dir + the release zip. (signtool is Windows-only; codesign /
  notarytool are macOS-only — hence the two-runner split.)
- **`build-plugin-zip`** (self-hosted UE 5.8) — downloads the four signed RID
  dirs, **stages them into the Fab-surviving `UnrealMCP/Source/ThirdParty/UnrealMcpBridge/<rid>/`**
  (#139/#187 — the engine-canonical `Source/ThirdParty/` folder declared in `Config/FilterPlugin.ini`
  that survives a Fab strip; the `UnrealMcpRuntime.Build.cs` `RuntimeDependencies` two-arg form then
  stages it into `Binaries/ThirdParty/UnrealMcpBridge/<rid>/` at compile time, the path the C++
  resolver reads — declared on the runtime module in R2 so the bridge bundles into
  packaged GAMES, not just editor packages; see
  [Packaged-game sidecar bundling](#packaged-game-sidecar-bundling-r2) below), then emits
  **the plugin zips**: the dedicated source install asset
  `unreal-mcp-plugin-source-<version>.zip` (CLI source form, no `EngineVersion` pin, no test module),
  the Fab asset `unreal-mcp-plugin-fab-<version>.zip` (the same source with **no executable**: the bridge
  payloads are removed and `ue_ci.py fab-zip` fails on any file it flags by extension, PE/ELF/Mach-O magic
  bytes or shebang; Fab users download the bridge by hand, `docs/ARCHITECTURE.md` §6.8), its per-engine copies
  `unreal-mcp-plugin-fab-<version>-ue<engine>.zip` (C5) and the packaged
  BuildPlugin asset `unreal-mcp-plugin-<version>.zip`. It also downloads the four per-RID release zips and
  `stage-bridge` writes their SHA-256 into `Source/ThirdParty/UnrealMcpBridge/SHA256SUMS`, which ships in all
  of them: the trust anchor the editor verifies a downloaded bridge against (§6.8). Every source and Fab zip gets a
  `.minisig` (`sign-plugin-source`).
  A post-BuildPlugin guard copies the binaries from `Source/ThirdParty/UnrealMcpBridge/<rid>/` into the
  package's `Binaries/ThirdParty/...` output if `RuntimeDependencies` did not stage
  them, and asserts the surviving `Source/ThirdParty/UnrealMcpBridge/<rid>/` payload shipped (the form Epic's
  Fab recompile stages from). The packaged zip job waits for the plugin matrix
  so its UE 5.8 `BuildPlugin` run does not overlap the UE 5.8 validation leg on
  the same machine's AutomationTool lock. Like every self-hosted UE job, it also
  holds the [machine-wide UE lock](#machine-wide-ue-lock) around its UE steps.
- **`build-prebuilt-plugins`** (self-hosted Windows, one leg per supported engine) — BuildPlugins the
  source asset above for that engine into `unreal-mcp-plugin-<version>-ue<engine>-win64.zip`, the
  no-build install for Blueprint-only projects; see [Prebuilt Win64 plugins](#prebuilt-win64-plugins).
- **`sign-plugin-source`** **signs** `unreal-mcp-plugin-source-<version>.zip`,
  `unreal-mcp-plugin-fab-<version>.zip` (and its per-engine copies) and the prebuilt Win64 plugins with
  `minisign`; `publish-release` attaches every `.minisig` file as a sibling release asset (see
  [Plugin-source signing key](#plugin-source-signing-key-d12--cli-verifies-before-install)).

### Prebuilt Win64 plugins

A Blueprint-only (content-only) project has no C++ target, and building the source asset there costs
1–5 minutes and ~1.1 GB of intermediates. So every release also ships the plugin **already built** for
the editor on Windows, one zip per supported engine minor (`ue_ci.py` `ENGINES`, today 5.5, 5.6, 5.7, 5.8, 5.9):

| Asset | What it is |
| --- | --- |
| `unreal-mcp-plugin-<version>-ue<major>.<minor>-win64.zip` | the plugin built for that engine, e.g. `unreal-mcp-plugin-0.34.0-ue5.7-win64.zip` |
| `unreal-mcp-plugin-<version>-ue<major>.<minor>-win64.zip.minisig` | its detached minisign signature |

- **How it is built** — `build-prebuilt-plugins` (matrix from `build-plugin-zip`'s `engines` output, each leg on
  `[self-hosted, windows, unreal-5-x]`) runs `ue_ci.py prebuilt-zip`: `BuildPlugin -Rocket -TargetPlatforms=Win64`
  of the exact `unreal-mcp-plugin-source-<version>.zip` of the same run, with that engine.
- **Layout** — the source asset's: one top-level `UnrealMCP/` folder, so it extracts to
  `<Project>/Plugins/UnrealMCP/` the same way. It carries `Binaries/Win64/UnrealEditor.modules` and an
  `UnrealEditor-<Module>.dll` for every module (the step fails otherwise), the source (`Source/`, so a later C++
  build or a game package build still works), and **only the `win-x64` bridge** (in `Binaries/ThirdParty/` and the
  Fab-surviving `Source/ThirdParty/`; the other RIDs cannot run with Win64 binaries, `SHA256SUMS` stays).
- **Descriptor** — `UnrealMCP.uplugin` pins `"EngineVersion": "<major>.<minor>.0"`: the binaries load only in that
  engine minor (its hotfixes included: Epic keeps them binary-compatible, which Fab's per-minor binaries rely on too). That is why the CLI's source install, which refuses any `EngineVersion`
  pin, never takes this zip.
- **Integrity** — like the source zip: the `.minisig` is a minisign (Ed25519) signature by the same publisher key
  (`cli/src/lib/plugin-signature.ts` `MINISIGN_PUBLIC_KEY`), made by `sign-plugin-source`; verify it before
  extracting (`verifyMinisign`). There is no separate checksum file; GitHub's release-asset API also reports each
  asset's SHA-256 (`assets[].digest`, `sha256:<hex>`). `verify-release` fails the release if a zip or its
  signature is missing.
- **Picking one (the App)** — read the project's `EngineAssociation`; when it is a supported `<major>.<minor>`
  (a launcher install) and the host is Windows, install `…-ue<that minor>-win64.zip` and skip the build. Anything
  else — another OS, a source-built engine (a GUID association), an engine minor not in `ENGINES`, a missing asset
  or signature, a failed verification, or modules the editor reports as incompatible — falls back to the source
  zip + build. The release fails if any supported engine's zip is missing, so a published release always has all.
- **Legacy packaged zip** — `unreal-mcp-plugin-<version>.zip` (UE 5.8, all four RIDs, files at the zip root) is
  still attached unchanged; prefer the per-engine zips.

### Plugin-source signing key (D12 — CLI verifies before install)

`unreal-mcp-plugin-source-<version>.zip` is the C++ plugin source the
`unreal-mcp-cli` `install-plugin` / `update` commands auto-download for a
zero-config install (the npm package does NOT bundle the plugin source). Because
that zip carries the code UE compiles on next open, it is a **supply-chain
surface**: a same-origin SHA256 would be integrity-only (a release-asset attacker
replaces the zip AND its checksum), so — unlike the server binary's `SHA256SUMS`
gate — the CLI verifies a **detached minisign (Ed25519) signature** over a PINNED
publisher key (zero-config-engine-connect D12; the workspace Ed25519 key-mint
precedent).

- **Release side** — `sign-plugin-source` signs the source (and Fab) zip with `minisign` and
  publishes `…-source-<version>.zip.minisig` beside it. The step is **fail-closed**:
  it errors when the `MINISIGN_SECRET_KEY` secret is absent, so a release never
  ships an unsigned source zip the CLI would reject. (This is stricter than the
  OS code-signing secrets below, which skip-if-absent — an unsigned bridge still
  runs, but an unsigned source zip cannot be verified, so it must not ship.)
- **CLI side** — `cli/src/lib/plugin-signature.ts` (`verifyMinisign`) fetches the
  `.minisig` and verifies it against the baked-in `MINISIGN_PUBLIC_KEY` BEFORE the
  zip is extracted. Any failure — missing / tampered / wrong-key / un-provisioned /
  no-digest-available — is a HARD fail; the zip is never installed. A local
  `--plugin-source <dir>` is a trusted source and skips verification (the offline /
  dev / CI path).
- **BLAKE2b-512 availability (why `cli/src/lib/blake2b.ts` exists).** `minisign -S`
  defaults to the **prehashed `ED`** algorithm, so the Ed25519 signature covers
  BLAKE2b-512(zip), not the zip bytes — every asset we have published is `ED`.
  `node:crypto` gets its digests from the runtime's TLS library, and **only OpenSSL
  builds carry BLAKE2**. Measured 2026-08-20: Node 22.18.0 (OpenSSL 3.0.16) offers
  52 digests including `blake2b512`; **Electron 43.0.0 (BoringSSL, `openssl` reports
  `0.0.0`) offers 9 and throws `Digest method not supported`**. The AI Game Dev
  desktop app value-imports this package and runs it in-process under Electron, so
  an unguarded `createHash('blake2b512')` broke Unreal plugin install outright
  there. `verifyMinisign` now hashes **native-first with a vendored pure-JS RFC 7693
  fallback**; if neither works it returns the fail-closed verdict
  `digest-unavailable`. Re-signing old assets with the legacy `Ed` tag was
  deliberately NOT done — it would strand every already-published signature.
  **Do not "simplify" this back to a bare `createHash` call.** To re-check a real
  release asset on any runtime:

  ```bash
  gh release download v0.14.0 --repo IvanMurzak/Unreal-MCP \
    --pattern 'unreal-mcp-plugin-source-*.zip*' --dir /tmp/rel
  cd cli && npm run build
  npm run verify:real-asset -- /tmp/rel 0.14.0                  # Node
  ELECTRON_RUN_AS_NODE=1 <electron> scripts/verify-real-asset.mjs /tmp/rel 0.14.0
  ```

**✅ Provisioned 2026-07-21** — `MINISIGN_PUBLIC_KEY` in
`cli/src/lib/plugin-signature.ts` holds the real publisher key (minisign key id
`194DD8FC6092DA33`; the same 8 bytes read off the wire in order are
`33da9260fcd84d19` — minisign displays the id as a little-endian u64), and
released assets carry a valid `.minisig`; the
`UNPROVISIONED` sentinel remains only as the fail-closed default. (This paragraph
previously said the key was "not yet minted" — stale since the key was provisioned.)
To ROTATE the key:

1. Mint a **passwordless** keypair (no key password, so CI signs non-interactively):
   `minisign -G -W -p unreal-mcp-plugin.pub -s unreal-mcp-plugin.key`. Keep
   `unreal-mcp-plugin.key` in the workspace `.secrets/` store — NEVER in git.
2. Add the secret-key file contents as the repo secret `MINISIGN_SECRET_KEY`:
   `gh secret set MINISIGN_SECRET_KEY --repo IvanMurzak/Unreal-MCP < unreal-mcp-plugin.key`.
3. Replace the `MINISIGN_PUBLIC_KEY` sentinel in `cli/src/lib/plugin-signature.ts`
   with the base64 line of `unreal-mcp-plugin.pub`, and ship it in the next CLI
   release (the public key travels inside the npm package).

The public key is safe to commit (it verifies, it cannot sign); the secret key
lives ONLY in the `.secrets/` store and the CI secret.

### Packaged-game sidecar bundling (R2)

The `RuntimeDependencies.Add(.../UnrealMcpBridge/<rid>/*)` declaration that stages
the sidecar lives in **`UnrealMcpRuntime.Build.cs`** (the `Type: Runtime` module),
NOT the editor module (`docs/ARCHITECTURE.md` §12.5). UBT only stages a module's
RuntimeDependencies into a build whose target includes that module: the runtime
module is part of both the editor target and a packaged Game target, so the bridge
now bundles into packaged **Development/Shipping game** builds — the editor module
is absent from a Game target, so when the declaration lived there a packaged game
shipped without the sidecar.

Conservative staging (adopted defaults, design Open questions 1 & 2):

- **Per-RID, not all four** — only the targeted platform's RID(s) are staged
  (`win-x64`, `linux-x64`, or both macOS slices), since each self-contained slice
  is ~73-80 MB.
- **Desktop-only** — nothing is staged for console/mobile targets (they cannot
  spawn an external .NET process); runtime MCP is Win64/Mac/Linux only.
- **Shipping is NOT bundled by default** — a Shipping game omits the sidecar unless
  the consumer opts in via the `bUnrealMcpAllowShipping` Build flag (the same flag
  that gates runtime `Connect()` in Shipping, §12.8 #3). Development and editor
  builds always stage.

**Staging a packaged game (testbed / consumer build):** the bridge binaries are
gitignored, so a fresh checkout has empty `Source/ThirdParty/UnrealMcpBridge/<rid>/` folders (only the
`README.md` + per-RID `.gitkeep` placeholders are tracked). Before packaging a
**game** (`BuildCookRun -build -cook -stage`, e.g. the `Unreal-Test-Project`
testbed) you must publish the sidecar for the target RID and place it in the
Fab-surviving `Source/ThirdParty/UnrealMcpBridge/<rid>/` folder first (#139/#187) — otherwise the per-RID
`RuntimeDependencies` source wildcard matches nothing and the staged game has no
sidecar:

```bash
# 1. Publish the self-contained sidecar for the target RID (e.g. win-x64):
python bridge/publish.py --platforms win-x64 --no-zip
# 2. Place it in the Fab-surviving source folder (#139/#187) — RuntimeDependencies
#    stages it from here into Binaries/ThirdParty/... at compile time, and the
#    resolver also reads it directly from here:
#    <plugin>/Source/ThirdParty/UnrealMcpBridge/<rid>/unreal-mcp-bridge[.exe]
cp bridge/publish/win-x64/* UnrealMCP/Source/ThirdParty/UnrealMcpBridge/win-x64/
# 3. Package the game (Win64 Development): RunUAT BuildCookRun -build -cook -stage.
#    The staged game then contains the sidecar at
#    <Staged>/<Project>/Plugins/UnrealMCP/Binaries/ThirdParty/UnrealMcpBridge/win-x64/
#    (RuntimeDependencies-staged) AND <...>/Plugins/UnrealMCP/Source/ThirdParty/UnrealMcpBridge/win-x64/
#    (the surviving source) — ResolveBridgeBinaryPath resolves either.
```

In CI this is automatic: `build-plugin-zip` downloads the signed per-RID dirs and
stages them into `Source/ThirdParty/UnrealMcpBridge/<rid>/` before BuildPlugin. The manual sequence above is
for a local packaged-game verification of the bundle (it is not part of a normal
release).

**Binaries are never committed to git.** The `Source/ThirdParty/UnrealMcpBridge/<rid>/` payloads (and
`Binaries/`) are gitignored; the signed binaries exist only transiently on the
runners during a release. A dev source checkout has empty `Source/ThirdParty/UnrealMcpBridge/<rid>/` folders,
so `ResolveBridgeBinaryPath` returns empty and devs use `UNREAL_MCP_BRIDGE_PATH`
(the documented inner loop) — unchanged.

### Fab (Epic marketplace) source-submission readiness (#139/#187)

Fab accepts a **source** plugin and recompiles it per engine version, **stripping
`Binaries/`, `Intermediate/`, `Saved/`** from the submitted zip. In-repo fixes
keep the plugin submittable (`docs/ARCHITECTURE.md` §6.7); submission itself is still
a manual operator step in the Fab portal (no CI job submits — see the checklist at the top):

- **C1 — no executable in the Fab asset.** Epic's review rejected the bundled sidecar, so the `-fab-` zip
  carries none (Fab users download it by hand, C1b). For the CLI and packaged assets the
  prebuilt sidecar lives in the engine-canonical `Source/ThirdParty/UnrealMcpBridge/<rid>/` folder (declared in
  `Config/FilterPlugin.ini`), staged into `Binaries/ThirdParty/UnrealMcpBridge/<rid>/` by
  `RuntimeDependencies`, and resolved from both paths (`ComposeBundledBridgeCandidates`). So an
  Epic-compiled build resolves the sidecar even though `Binaries/` was stripped.
- **C2 — no shipped test module.** The DISTRIBUTED `UnrealMCP.uplugin` omits
  `UnrealMcpEditorTests` (Fab flags shipped test modules). PR/dev CI adds it only
  to the suite's isolated build copy (`scripts/extension_suite.py`; by hand:
  `commands/test_module_uplugin.py`), never to the checkout — so `BuildPlugin -Rocket` on the distributed descriptor is test-free +
  green, while the `UnrealMcp.` specs still run on every PR. **Never commit the
  descriptor with the test module added.**
- **C3 — FilterPlugin hygiene.** `Config/FilterPlugin.ini` ships the
  `Source/ThirdParty/UnrealMcpBridge/...` tree; no source uses hardcoded/absolute paths; all packaged
  paths are ≤140 chars from the plugin root; the zip excludes `Binaries/Intermediate/Saved/.vs` (Fab strips
  them — the surviving `Source/ThirdParty/UnrealMcpBridge/<rid>/` copy is what the recompile uses).
- **C1b — no download, no auto-start.** The `-fab-` zip carries `Config/FabDistribution.ini`, which compiles
  `UNREAL_MCP_FAB_DISTRIBUTION=1`; the downloader sources do not ship. The listing's Technical Information must
  describe the manual bridge download (ARCHITECTURE §6.8).
- **C1c — copyright comment in every code file.** `fab-zip` stamps the vendored RQL and Code-Exec sources (the repo
  keeps them verbatim) and fails on any other code file without one.
- **C5 — one project file per engine, `EngineVersion` set.** Epic's review requires the key in what it compiles,
  while every engine-independent asset (source, Fab) must stay unpinned (UE flags a plugin pinned to another engine version as incompatible). The release builds them
  (`ue_ci.py fab-engine-zips` in `build-plugin-zip`) and attaches `unreal-mcp-plugin-fab-<version>-ue<engine>.zip`
  for every engine in `ENGINES`; `verify-release` checks each one. They also take the checkout's
  `ThirdPartyNotices.txt` and descriptor `Description`. To correct that text for an already released version, download
  the release's `-fab-` zip into `dist/`, run `python .github/scripts/ue_ci.py fab-engine-zips --version <version>`
  (outside CI, set `RUNNER_TEMP` to a scratch folder) and replace the release assets. Keep the listing's third-party box ticked and
  file Epic's Third Party Software form whenever `Source/ThirdParty` or the sidecar's components change.
- **C4 — module `PlatformAllowList` (#187).** Both modules in `UnrealMCP.uplugin` declare
  `"PlatformAllowList": ["Win64","Mac","Linux"]` (desktop-only — console/mobile cannot spawn the .NET
  sidecar), which Fab review expects.

**Fab update (operator):** in the Fab portal, point each engine's File Link at the release's
`unreal-mcp-plugin-fab-<version>-ue<engine>.zip` asset (C5) and submit the listing for review — never the
`-source-` zip. Epic's Fab technical review rejects any executable ("only source files are accepted"), and the
`-source-` zip bundles the four bridge binaries for the CLI path. The Fab zips are the same test-free source with no
executable; Fab users download `unreal-mcp-bridge-<rid>.zip` by hand from the plugin version's GitHub Release
(C1b, `docs/ARCHITECTURE.md` §6.8), so the release must stay published with its bridge zips. Keep the listing text
version-free (it points users at the plugin's "Get bridge" button), so an update changes only the File Links.
**Do not bump `VersionName` for a Fab submission** unless
it is also a coordinated release (the version is release-pipeline-owned).

**Self-hosted runner Live Coding gotcha (UE 5.8+):** the unattended host-project rebuilds inside
`test_pull_request.yml` / `release.yml` run under the Windows service account on `IVANPC-unreal`.
On UE 5.8, UBT can probe the global Live Coding mutex during that host rebuild and fail with
`UnauthorizedAccessException` on the service account. The workflow therefore passes
`-NoLiveCoding` on those `Build.bat ... -project=<HOST_UPROJECT>` calls. Do not remove that flag
unless the runner model changes and the mutex access is re-verified.

**Graceful degradation:** every sign/notarize step is `if: env.X != ''`-guarded.
A run with no signing secrets still produces **unsigned-but-green** artifacts, so
the pipeline merged and runs green before the secrets were provisioned and begins
signing the moment they are mirrored (see [Signing secrets](#signing-secrets-code-signing--notarization-owner-provisioned) below).

## Versioning — the single source of truth

`UnrealMCP/UnrealMCP.uplugin` `VersionName` is the **single source of truth** for
the release version. `release.yml`'s `check-version` job reads it.
`commands/bump_version.py` rewrites the version across all version-bearing
files in one shot (the `.uplugin`, the bridge csproj `<Version>`,
`cli/package.json` + lockfile, and the `cli/src/version.ts` `PACKAGE_VERSION` constant —
enforced equal to `cli/package.json` by `cli/tests/version.test.ts`):

```bash
python commands/bump_version.py --new-version 0.2.0     # add --what-if to preview
```

**Never hand-edit one of them alone.** The NuGet pins
(`com.IvanMurzak.McpPlugin`, `com.IvanMurzak.Rql`) are owned by
the upstream release pipelines — never bump them here.

### The shared MCP server is released separately

The local MCP server is the shared
[GameDev-MCP-Server](https://github.com/IvanMurzak/GameDev-MCP-Server) (binary
`gamedev-mcp-server`, assets `gamedev-mcp-server-<rid>.zip`) — it is **not built or
released by this repo's pipelines**. The CLI downloads the release pinned by the
`SERVER_VERSION` constant in `cli/src/lib/server-version.ts`, which is independent
of the plugin version and deliberately untouched by `bump_version.py`.

**Release-order rule:** a CLI release that bumps `SERVER_VERSION` requires the
corresponding `v<SERVER_VERSION>` GameDev-MCP-Server release (with all 7 RID zips)
to **already exist** — cut/verify the shared release first, then bump the pin here.

## The release gate (why a normal merge never publishes)

`release.yml` is **dispatch-only** (`on: workflow_dispatch`, input `dry_run`,
default `false`). No merge ever starts it; the release train (or an operator)
dispatches it on `main`. `check-version` runs the guards, in its first job:

- **Ref guard** — a real run (`dry_run=false`) on any ref other than
  `refs/heads/main` fails.
- **Dependency guard** — `scripts/release_dependency_guard.py` fails every run (dry runs
  too) while a shipped pin is a pre-release or not on nuget.org: the sidecar's NuGet pins
  (a local restore feed such as `bridge/prerelease-packages/` fails too), the vendored RQL C++
  runtime (its README must name the published `com.IvanMurzak.Rql` release, equal to the
  sidecar pin), the vendored Code-Exec release, the extensions' `minCoreVersion` and the CLI's
  npm dependencies. `release_extensions.yml` runs it first as well.
- **Version files** — `cli/package.json`, `cli/package-lock.json` and the bridge
  csproj must carry the `.uplugin` `VersionName`, else the run fails (partial bump).
- **Version guard** — if `v<version>` already exists a real run **fails**; a dry run
  warns and continues.
- **Runner guard** — a real run with `vars.UNREAL_RUNNER_READY != 'true'` fails
  (otherwise the self-hosted legs, and every publish job, would skip on a green run).

Order: tests (`bridge`, `test-cli`, `plugin`) + builds (`build-bridge-*`,
`build-plugin-zip`) → `sign-plugin-source` → `publish-npm` (skips if the version is
already on npm) → `publish-release` (tag + GitHub Release) → `verify-release` (npm
version live, tag present, all 9 assets attached) → `publish_discord`. Every job from
`publish-npm` on carries a job-level `dry_run != 'true'` guard, so a dry run shows
them skipped. Because the tag is created only after npm, a run that fails before
`publish-release` can simply be re-dispatched.

## Dry-run procedure (rehearse the release without publishing)

> ⚠️ `workflow_dispatch` requires the workflow to exist **on the default branch**.
> Until this PR merges, `release.yml` is not yet dispatchable. Run the dry-run
> **after** the PR lands on `main`.

```bash
# Rehearse: runs the test fan-out + artifact builds, uploads the zips for
# inspection, and HARD-SKIPS every tag/Release/npm-publish job.
gh workflow run release.yml --repo IvanMurzak/Unreal-MCP -f dry_run=true

# Watch it:
gh run watch --repo IvanMurzak/Unreal-MCP "$(gh run list --repo IvanMurzak/Unreal-MCP --workflow release.yml --limit 1 --json databaseId --jq '.[0].databaseId')"
```

Expected: `bridge`, `test-cli`, `build-bridge-macos`, `build-bridge-windows`
succeed (the bridge build + sign jobs run on every rehearsal; with no secrets
they produce unsigned-but-green artifacts); the `plugin` / `build-plugin-zip` / `build-prebuilt-plugins`
legs run only if the self-hosted runner is registered (otherwise skipped);
`sign-plugin-source` runs (it needs `MINISIGN_SECRET_KEY`); `publish-npm`,
`publish-release`, `verify-release` and `publish_discord` are **skipped**. A dry-run is the right way
to confirm the bundle staging works end-to-end: when the runner is ready,
inspect `build-plugin-zip`'s log for the per-RID "Packaged bridge for <rid>: N
file(s)." lines, then download both the `unreal-mcp-plugin-source-zip` artifact
(to confirm `Source/ThirdParty/UnrealMcpBridge/<rid>/` shipped without an
`EngineVersion` pin) and the `unreal-mcp-plugin-packaged-zip` artifact (to
confirm `Binaries/ThirdParty/UnrealMcpBridge/<rid>/` is populated for all four
RIDs).
Verify the `publish-npm`, `publish-release`, `verify-release` and `publish_discord` jobs were skipped. A dry-run should upload artifacts
only; it must not create a new tag, GitHub Release, or npm publish for the current `VersionName`.

## First npm publish (one-time, manual)

> **Why manual?** npm's OIDC Trusted Publishing can only be configured for a
> package that **already exists** on the registry. The very first publish of
> `unreal-mcp-cli` therefore cannot run through `release.yml`'s `publish-npm` job
> (which is OIDC-only, no `NPM_TOKEN`). The owner publishes the first version by
> hand from a clean checkout; afterwards a Trusted Publisher is configured and
> CI handles every subsequent version automatically.

The package name `unreal-mcp-cli` was verified free on the registry (exact
`unreal-mcp-cli`, squashed `unrealmcpcli`, and `unreal-mcpcli` all 404).

> **Why `unreal-mcp-cli` and not `unreal-cli`?** The first manual `npm publish` of
> `unreal-cli` was rejected by npm with E403 — "Package name too similar to
> existing package `unrealcli`" (npm's anti-typosquatting check compares
> punctuation-stripped names and only fires at publish time, so the earlier E404
> availability check could not catch it). The package was renamed to
> `unreal-mcp-cli` (2026-06-11), which also matches the sibling precedent of npm
> `unity-mcp-cli` with bin `unity-mcp-cli`.

The `cli/package.json` is already publish-ready (`private` removed, full metadata,
`publishConfig: { "access": "public" }`). Publish the first
version from a **clean checkout of `main`** (not a dev worktree), authenticated
as the package owner (`baizor`):

```bash
# 1. Authenticate as the npm package owner (interactive; opens a browser).
npm login                       # user: baizor

# 2. From a clean checkout, build and publish the cli package.
cd cli
npm ci
npm run build
npm publish                     # publishConfig sets access=public; no provenance (see note)
```

`npm publish` reads `publishConfig` from `cli/package.json`, so `--access public`
need not be passed explicitly. Confirm with
`npm view unreal-mcp-cli version` (expect `0.1.0`).

> **No provenance on the manual first publish — by design.** npm provenance can
> only be generated from a **cloud-hosted CI runner** (GitHub Actions / GitLab
> CI) with an OIDC identity; a local `npm publish` cannot produce it, and a
> `publishConfig.provenance: true` (or `--provenance`) from a workstation hard-errors.
> So `publishConfig` deliberately does **not** set `provenance`, and this manual
> step publishes without it. Provenance is added automatically for every
> *subsequent* version: `release.yml`'s `publish-npm` job runs
> `npm publish --access public --provenance` over OIDC (npm ≥ 11.5.1). The
> hand-published `0.1.0` simply has no provenance attestation; CI-published
> versions do.

Then, **one-time**, configure the Trusted Publisher so all future versions
publish from CI without a token:

1. On npmjs.com → the `unreal-mcp-cli` package → **Settings → Trusted publishing**.
2. Add a GitHub Actions publisher authorizing:
   - **Repository**: `IvanMurzak/Unreal-MCP`
   - **Workflow**: `release.yml`
   - **Environment**: none (leave blank — `publish-npm` runs without a GitHub
     Environment).
3. See <https://docs.npmjs.com/trusted-publishers>.

After that, every subsequent version is published by `release.yml`'s
`publish-npm` job over OIDC (`id-token: write`, npm ≥ 11.5.1) on a real version
bump — no manual `npm publish` and no stored `NPM_TOKEN`. Do **not** hand-publish
again unless recovering a post-tag failure (see "Re-running a release" below).

> **The first CI release must bump past `0.1.0`.** Because `0.1.0` is
> hand-published above, do not let CI publish `0.1.0` again: `publish-npm` runs
> `npm version <v> --allow-same-version` then `npm publish`, which on the
> already-published `0.1.0` fails with `E403 cannot publish over previously
> published version` (a red `publish-npm` leg). So the **first CI-driven release
> must target a new version** (`0.1.1` / `0.2.0`, via `bump_version.py`), not
> `v0.1.0`. (npm will carry a `0.1.0` with no corresponding `v0.1.0` tag/Release
> — expected, not a bug.)

## Self-hosted Unreal runner

The plugin leg (compile + Automation specs) needs local Unreal Engine installs,
which are not available on GitHub-hosted runners. Every self-hosted job asks for
the engine-versioned label of the engine it builds with — `unreal-<major>-<minor>`,
e.g. `unreal-5-8` for UE 5.8 — so a job only lands on a machine that has that engine
installed. A runner advertises one such label per installed engine. The release
matrix validates UE 5.5/5.6/5.7/5.8/5.9.

**Which OS.** The PR `plugin` job (`test_pull_request.yml`) asks only for `self-hosted`
+ the engine label, so a Windows, macOS or Linux runner can take a leg, whichever is
free. The release workflows are deterministic instead: `release.yml`'s `plugin` runs
every engine on Windows plus UE 5.7/5.8 on macOS (no macOS runner has UE 5.9 yet, so 5.9 is
Windows only, in the PR legs too), and `release_extensions.yml`'s `test`
runs 5.7/5.8 on both plus 5.9 on Windows, each leg pinned by its OS label (`windows`, `macos`).
The `.github/actions/ue-env` action (`.github/scripts/ue_env.py`) resolves
that runner's engine (`UE_ROOT_<major>_<minor>` in the runner's environment, else the
Epic Launcher default: `C:\Program Files\Epic Games\UE_x.y` on Windows,
`/Users/Shared/Epic Games/UE_x.y` on macOS; Linux has no default) and builds for the
host platform (`Win64`, `Mac`, `Linux`). Every step runs as a Python script under the engine's
bundled Python (`CHAIN_PY`), so a runner needs nothing beyond the engines: no Python and no
PowerShell 7. The action's two bootstrap lines use what every OS ships (bash, Windows PowerShell 5.1),
and the steps use the runner's default shell. Do not put a step on `pwsh`: Homebrew's `pwsh` launcher
on macOS overwrites `DOTNET_ROOT`, and the smoke's .NET 10 bridge then cannot start. On macOS each engine accepts only an Xcode range (its
`Engine/Config/Apple/Apple_SDK.json`; UE 5.7 stops at 26.9). Keep the newest Xcode selected
and install older ones side by side (`xcodes install 26.6 --directory /Applications`);
`ue_env.py` hands a job a fitting `/Applications/Xcode*.app` through `DEVELOPER_DIR` when the
selected one is out of range, without touching `xcode-select`. Finish a side-by-side Xcode's
first launch once (`sudo DEVELOPER_DIR=<app>/Contents/Developer xcodebuild -license accept` and
`-runFirstLaunch`): the job's later `/usr/bin` tools (git included) run through it.
`connection-smoke` takes any OS too (its host project comes from the repo, see
*The smoke host project*). `build-plugin-zip` (the Win64 Fab package) stays on the
**Windows runner** (`windows` label). Because a PR 5.7/5.8 leg may land on either OS, an
MSVC-only or clang-only compile error can slip through a PR; the release matrix catches it.

> **Status (2026-06-11): the runner is LIVE.** Self-hosted Windows runners
> (labels `self-hosted`, `Windows`, `X64`, `rm-autoscale-win-x64`, `unreal-5-x`) are registered against
> `IvanMurzak/Unreal-MCP`, and the repository variable `UNREAL_RUNNER_READY` is
> set to `true`. The
> `plugin BuildPlugin + Automation` leg covers UE 5.5–5.9 in `test_pull_request.yml`
> (same-repo PRs) and in `release.yml` (real releases and dry-runs; there per OS, see
> *Which OS*), so an API missing on an older engine fails the PR instead of the
> release. The PR matrix has no `max-parallel`: all legs queue at once and whichever machine
> frees up first takes the next one. Each machine therefore registers exactly **one**
> Unreal-MCP runner (runner-manager `--max-capacity 1`): the [machine-wide UE lock](#machine-wide-ue-lock)
> runs one UE build per machine anyway, and a second runner would only grab a leg and wait on
> the lock while the other machine sits idle. The
> PR smoke job waits for the plugin job so a broken plugin build fails once, in the
> plugin leg. Every self-hosted UE job also holds the
> [machine-wide UE lock](#machine-wide-ue-lock), so only ONE UE job runs on a
> machine at a time. **One runner per machine is a single point of failure:** if it
> wedges (cancelling a running job can do that: never cancel one by hand), every job
> only that machine can run (Windows: UE 5.5/5.6, smoke, `build-plugin-zip`) waits
> until the runner is fixed by hand. The registration steps below are retained for
> re-provisioning the runner.

The host-project `Build.bat` calls pass a per-job `-log=$RUNNER_TEMP\...` path.
Do not remove that when tuning the workflow: runners (and other repos' jobs) share
the same Windows service account, and UBT's default
`%LOCALAPPDATA%\UnrealBuildTool\Log.txt` can fail during log rotation when
multiple engines build host targets at once.

### Machine-wide UE lock

runner-manager registers ephemeral `runner-manager-*` runners on each Unreal
machine: one for Unreal-MCP, plus runners of other repos (the Unreal-AI-* extensions)
and local runs that use the same engines. They share one UE install per engine
(AutomationTool refuses a second instance: `A conflicting instance of AutomationTool
is already running`) and the fixed smoke port 18080. A workflow `concurrency:` group cannot serialize
them: the run-level group is keyed per PR, ref or chain lock, and a job-level group
keeps only ONE pending job and cancels the older one.

So every self-hosted UE job (`plugin` and `connection-smoke` in
`test_pull_request.yml`; `plugin` and `build-plugin-zip` in `release.yml`) takes a
machine-wide lock with `scripts/ue_machine_lock.py`
(`scripts/extension_suite.py` takes the same lock in-process for local runs):

- **Acquire** runs just before the job's first UE step. It holds an exclusive OS lock on
  `C:\ProgramData\UnrealMCP-ci\ue.lock` (a share-none handle; macOS/Linux:
  `/var/tmp/UnrealMCP-ci/ue.lock`, an exclusive `flock()`) through a small detached holder
  process, because the lock must outlive each step's own process. While it waits, it
  logs `waiting for the machine-wide UE lock ... held by: <repo> run <id> ...` once a
  minute. The wait is bounded (60 min in PR jobs, 180 min in release jobs), and a
  PR job's `timeout-minutes` covers that wait, so an expired wait fails the step
  instead of cancelling the job. A cancel can wedge a self-hosted runner.
- **Release** is the job's last step, `if: always()`, and never fails the job.
- **A killed job cannot wedge the lock.** The OS frees the handle when the holder
  exits. The holder exits on Release, when the job's `Runner.Worker` process is gone
  (Acquire prints a `::warning::` when it cannot find that process), or after
  360 min; the runner's orphan-process cleanup at job end is a best-effort extra.
- The cleanup step deletes the host project's `Saved\Logs` and `Saved\Crashes` only
  when this job's Acquire succeeded, so a job that never got the lock cannot delete
  the logs of the job that holds it.
- The first job to create `C:\ProgramData\UnrealMCP-ci\` grants Modify to
  Authenticated Users, LOCAL SERVICE and NETWORK SERVICE (SYSTEM: Full), so runners
  under different accounts can all open the lock. An existing folder is left as-is.
  On macOS/Linux the folder is made `1777` and each holder opens the file to everyone.

The lock spans every engine version, so it also serializes the release matrix
legs on one machine, which `max-parallel` would otherwise run in parallel. It is the
authoritative serialization, and it does not change runner labels.

Waiters retry every 5 s, so the lock is **not first-come-first-served**. With one
Unreal-MCP runner per machine, Unreal-MCP jobs queue on GitHub rather than on the
lock; a wait now comes only from another repo's UE job or a local run on that machine.

**The UE runner shares the owner's dev machine, and the lock does not cover local
builds.** The Windows runner (session 0) builds with the same engine installs as
interactive and agent builds on that machine (UnrealEditor, Build.bat, RunUAT
BuildCookRun), which do not take the lock. Both sides then collide on UBT's own
machine-wide mutex (`Global\UnrealBuildTool_Mutex_<hash>`):

- the CI build fails at once with `A conflicting instance of ... UnrealBuildTool ...
  is already running` (`Result: Failed (ConflictingInstance)`, UAT exit 10 or 6);
- a local build, when the holder is the runner in session 0, fails with
  `UnauthorizedAccessException: Access to the path 'Global\UnrealBuildTool_Mutex_...'
  is denied` instead of waiting (UBT's `-WaitMutex` waits for its own session only).

So the CI builds (`ue_ci.py` BuildPlugin: `build-plugin-dist`, `plugin-zip`,
`prebuilt-zip`; `build-host`; the extension suite's UBT build) wait such a conflict out
(`scripts/ubt_conflict.py`): a build whose output shows one of those messages is
rerun after 30, 60, 120, 180 and 210 s, each wait logged as a `::warning::` naming
the step. All builds of one step share one 10-min wait budget (the suite step runs
several builds), so a plugin job (BuildPlugin step + suite step) waits at most about
20 min in total, well inside its `timeout-minutes`. The
cross-session `Global\AutomationTool_<hash> ... is denied` of a local RunUAT is
retried the same way. A build that also printed a compiler or linker error is never
retried, and when the attempts or the budget run out the step fails with a `::error::`.

A local or agent UE build on that machine can still fail the same way (nothing
retries it for you): wait and rerun it, and never kill a UBT, UAT or editor you did
not start — it may be the CI job's.

**Every editor the suite and the smoke launch gets a private Zen server** (DEV-296).
An installed engine's DDC graph (`InstalledDerivedDataBackendGraph`) needs ZenLocal, the
zenserver the editor auto-launches on the fixed port 8558. When an interactive editor in
the user's session already runs one there, the CI editor in session 0 cannot use or stop
it, its own zenserver cannot bind the port, and the editor dies at startup with
`Unable to use default cache graph 'InstalledDerivedDataBackendGraph' because there are no
writable nodes available` (the other way round, an interactive editor hangs on
`Failed to terminate zenserver process with pid ...`). So `scripts/ue_zen.py` adds
`-ZenDataPath=<dir>` and `-ini:Engine:[Zen.AutoLaunch]:DesiredPort=<port>` to the
`extension_suite.py` and `connection_smoke.py` launches: the store is the checkout's own
(`<suite output>/zen`, so its DDC stays warm between jobs; a local `connection_smoke.py`
without `--zen-data-dir` uses `<project>/DerivedDataCache/Zen`), and the port is derived from
that dir in 28558–28657 (the next free one if it is taken), never 8558. UE 5.5–5.9 read
both the same way. A local run gets the same isolation.

### Never red-by-absence

Both plugin jobs (`plugin` in `test_pull_request.yml`/`release.yml` and
`build-plugin-zip` in `release.yml`) are gated on the repository variable
`UNREAL_RUNNER_READY == 'true'`. That variable is currently **`true`**, so the
plugin jobs run. (If it is ever unset — e.g. while re-provisioning the runner —
the plugin jobs are SKIPPED rather than failing, so an absent runner never reds
the hosted legs; the bridge / cli legs always provide PR signal.)

### Fork-PR safety (untrusted code never runs on the self-hosted runner)

The self-hosted runner executes the checked-out code, so a pull request from a
**fork** must never reach it. The `plugin` leg's `if` condition adds
`github.event.pull_request.head.repo.full_name == github.repository`, so the
self-hosted job runs ONLY for same-repo (branch) PRs and manual dispatches —
fork PRs skip it (the hosted bridge / cli legs still give them full
signal).

Defense in depth at the repository-settings level (operator):

- *Settings → Actions → General → Fork pull request workflows*: require approval
  for **all outside collaborators** (or all fork PRs) so no fork workflow runs
  without a maintainer's explicit click.
- Prefer an **ephemeral / just-in-time** self-hosted runner (re-provisioned per
  job, e.g. registered with `--ephemeral`) so one job can never leave persistent
  state on disk for a later job to read. Never register the `unreal-5-7` runner
  on a machine holding secrets you would not hand to an untrusted PR author.

### Registration steps (operator)

A macOS or Linux runner only needs the engines installed (see *Which OS* above),
and the labels `self-hosted` + one `unreal-<major>-<minor>` per engine; with
runner-manager: `runner-manager repo add IvanMurzak/Unreal-MCP --host-label <host>
--max-capacity 1 --label unreal-5-8 --label unreal-5-7`, then `repo add-label … --label
self-hosted`. The Windows runner, which also serves the Windows-only jobs:

1. On a Windows machine with UE 5.5, 5.6, 5.7, 5.8 and 5.9 installed at the standard
   Epic paths (`C:\Program Files\Epic Games\UE_5.5` through `UE_5.9`, or elsewhere with
   `UE_ROOT_<major>_<minor>` in the runner's environment), register a
   self-hosted runner against `IvanMurzak/Unreal-MCP`:
   *Settings → Actions → Runners → New self-hosted runner* (Windows x64). Follow
   the `./config.cmd` steps GitHub shows.
2. Give the runner the labels `self-hosted`, `windows`, and one
   **`unreal-<major>-<minor>`** label per installed engine (`unreal-5-5` … `unreal-5-9`).
3. Keep the Unreal-MCP policy at `runner-manager repo set-capacity IvanMurzak/Unreal-MCP
   --max-capacity 1` (see *Which OS*).
4. Set the repository variables (below).
5. Open a throwaway PR (or re-run an existing one) and confirm the `plugin` leg
   now runs and is green.

### Repository variables

Set via `gh variable set --repo IvanMurzak/Unreal-MCP <NAME> --body <VALUE>`
(or *Settings → Secrets and variables → Actions → Variables*):

| Variable | Required | Purpose |
| --- | --- | --- |
| `UNREAL_RUNNER_READY` | to enable the plugin legs | **Currently `true`** — a self-hosted Unreal runner is registered (2026-06-11), so the plugin legs run. Unset/anything-else → plugin legs skip. |
| `UNREAL_SMOKE_READY` | to enable the `connection-smoke` leg | Gates the live relay round-trip leg (client → `gamedev-mcp-server` → sidecar → plugin → editor → tool, via `scripts/connection_smoke.py --mode custom`). **Separate from `UNREAL_RUNNER_READY`** so the smoke leg stays SKIPPED — never red-by-absence — until validated once on the runner. The leg builds the bridge (→ `UNREAL_MCP_BRIDGE_PATH`), `BuildPlugin`s into the smoke host project, downloads the public `gamedev-mcp-server` release, and asserts a tool battery. Set to `true` to enable. |

Variables (not secrets) are correct here: none of these values are sensitive. The old
`UNREAL_HOST_PROJECT` and `UNREAL_ENGINE_PATH` variables are no longer read: the smoke host comes from
the repo (see *The smoke host project*), and `build-plugin-zip` finds UE 5.8 like every other job
(`UE_ROOT_5_8` in the runner's environment overrides the default path).

### The smoke host project

`connection-smoke` needs a real host `.uproject`. It is the repo's `tests/smoke-host`
(a copy of the workspace's `engines/unreal/test-project`, `UnrealTestProject`) plus this PR's
`UnrealMCP` plugin source: `ue_ci.py smoke-host` syncs both (changed files only) into
`smoke-host/UE-<ver>-<engine path hash>/` beside `extension_suite.py`'s build caches (Windows
`C:\wt\unreal-tests\<hash>\`, elsewhere `.artifacts/tests/` in the checkout). Like those caches it is
keyed by the engine install (two installs of one UE version sharing an Intermediate fail with C2011).
They survive jobs on the runner slot, so its Binaries,
Intermediate and DerivedDataCache stay warm, and the host editor build recompiles only what changed
(no from-scratch `BuildPlugin` here: the plugin job validates the packaged plugin). The plugin is a real
folder, not a link: UBT's build accelerator does not follow a symlinked plugin on macOS. Nothing is provisioned on the machine; .NET 10 comes from
`actions/setup-dotnet` (runner-manager keeps `DOTNET_INSTALL_DIR` per slot, so it is cached).

## Secrets (least-privilege)

The workflows use **no long-lived publish secrets**:

| Secret | Used by | Notes |
| --- | --- | --- |
| `GITHUB_TOKEN` | `publish-release` | Auto-provided by GitHub Actions. Scoped per-job: the whole workflow defaults to `permissions: contents: read`; only `publish-release` elevates to `contents: write` to create the Release. |
| `MINISIGN_SECRET_KEY` | `publish-release` | **Fail-closed** — the passwordless minisign secret-key file that signs `unreal-mcp-plugin-source-<version>.zip` (the CLI verifies the `.minisig` before install, D12). Not yet provisioned; the release step errors until it is set. See [Plugin-source signing key](#plugin-source-signing-key-d12--cli-verifies-before-install). |
| *(none)* — npm | `publish-npm` | npm publish uses **OIDC Trusted Publishing** (`id-token: write`), not a stored `NPM_TOKEN`. |

**npm first-publish prerequisite (owner action):** OIDC Trusted Publishing
requires a Trusted Publisher for the `unreal-mcp-cli` package configured on
npmjs.com that authorizes this repository + the `release.yml` workflow — and a
Trusted Publisher can only be configured for a package that already exists. The
`cli/package.json` `private` flag has already been removed and the package is
publish-ready; the very first version is therefore published **manually** by the
owner (see [First npm publish](#first-npm-publish-one-time-manual)), and only
afterwards does the Trusted Publisher get configured so CI's `publish-npm`
handles every subsequent version. See <https://docs.npmjs.com/trusted-publishers>.

No secret is ever echoed to logs; the sidecar IPC token (`UNREAL_MCP_TOKEN`)
travels via stdin and is unrelated to CI.

### Signing secrets (code-signing + notarization, owner-provisioned)

The bundled bridge is code-signed in `build-bridge-macos` (Apple codesign +
notarize) and `build-bridge-windows` (Azure Trusted Signing). These are
**owner-provisioned** and identical in shape to the GameDev-MCP-Server secret
set. **The Unreal-MCP repo has none of them yet** — every signing step is
`if: env.X != ''`-guarded, so the pipeline merges and runs green producing
**unsigned** artifacts until the owner mirrors them. Releases are unsigned until
provisioned; signing begins automatically on the next release after they exist.

Provision them via `gh secret set --repo IvanMurzak/Unreal-MCP <NAME>` (or
*Settings → Secrets and variables → Actions → Secrets*) with the **same values
as `IvanMurzak/GameDev-MCP-Server`** (GitHub Actions secrets are per-repo — there
is no org-level inheritance):

| Secret | Used by | Purpose |
| --- | --- | --- |
| `MAC_CSC_LINK` | `build-bridge-macos` | Base64 Developer ID Application `.p12` certificate. |
| `MAC_CSC_KEY_PASSWORD` | `build-bridge-macos` | Password for the `.p12`. |
| `MAC_SIGN_IDENTITY` | `build-bridge-macos` | `codesign --sign` identity (Developer ID Application: …). |
| `APPLE_API_KEY_B64` | `build-bridge-macos` | Base64 App Store Connect API key (`.p8`) for `notarytool`. |
| `APPLE_API_KEY_ID` | `build-bridge-macos` | App Store Connect API key id. |
| `APPLE_API_ISSUER` | `build-bridge-macos` | App Store Connect API issuer id. |
| `AZURE_TENANT_ID` | `build-bridge-windows` | Azure Trusted Signing tenant id. |
| `AZURE_CLIENT_ID` | `build-bridge-windows` | Azure Trusted Signing client id (also the guard for the win sign step). |
| `AZURE_CLIENT_SECRET` | `build-bridge-windows` | Azure Trusted Signing client secret. |

Notes:

- The macOS sign + notarize steps are guarded on **all three** mac signing
  secrets together (and notarize additionally on `APPLE_API_KEY_B64`), so a
  partial-secrets state skips the whole signing path cleanly rather than failing
  mid-way. The Windows sign step is guarded on `AZURE_CLIENT_ID`.
- The Azure Trusted Signing account (`ivan-murzak`) and certificate profile
  (`ai-game-dev-cert`) are hard-coded in the workflow (non-sensitive), matching
  GameDev-MCP-Server.
- Signing only the single-file apphost is sufficient for the shipped form: the
  `disable-library-validation` entitlement makes the runtime-extracted native
  libs legal at exec time. The C++ side additionally strips the macOS
  `com.apple.quarantine` xattr at spawn (T2) for the offline-exec case.

## Re-running a release — full rerun only

If a release run fails partway, **always use a full re-run, never "re-run failed
jobs"**. The artifact-build jobs (`build-bridge-macos`, `build-bridge-windows`, `build-plugin-zip`)
upload artifacts that the `publish-release` job downloads; a
partial re-run does not re-run the succeeded build jobs, so their artifacts are
absent on the new attempt and `publish-release` fails with `Artifact not found`.

```bash
# Correct: full re-run (re-runs every job, regenerating all artifacts)
gh run rerun <run-id> --repo IvanMurzak/Unreal-MCP

# WRONG for this pipeline — leaves artifact-producing jobs un-run:
# gh run rerun <run-id> --failed
```

**Failure before the tag.** `publish-npm` runs before `publish-release`, so any
failure up to and including the npm publish leaves no `v<version>` tag: re-dispatch
(or full re-run). `publish-npm` skips a version already on npm, so this is safe.

**Post-tag failure (a re-run will NOT recover it).** If `publish-release` already
created the `v<version>` tag (e.g. an asset-upload error, or `verify-release` then
failed), `check-version`'s version guard fails every later real run of that version.
Delete the tag + Release, then re-dispatch:

```bash
gh release delete v<version> --repo IvanMurzak/Unreal-MCP --cleanup-tag --yes
gh workflow run release.yml --repo IvanMurzak/Unreal-MCP --ref main -f dry_run=false
```

## Operator gate summary

- A merge to `main` publishes **nothing** (`release.yml` is dispatch-only).
- A real release is a **deliberate version bump** (run `bump_version.py`, commit,
  merge) followed by a `workflow_dispatch` of `release.yml` on `main` with
  `dry_run=false`.
- The dry-run (`dry_run=true`) is the safe rehearsal and the only way the release
  pipeline is exercised before the owner intends to publish.
