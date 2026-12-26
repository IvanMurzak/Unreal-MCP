// Library entry point for `unreal-mcp-cli` (the `dist/lib.js` export — see
// docs/ARCHITECTURE.md §9.1).
//
// Contract (same as unity-mcp-cli / godot-cli):
// - NO top-level side effects. Importing this file must not open sockets,
//   write to stdout/stderr, or parse argv.
// - NO `commander` import reachable from this file.
// - Every result is a discriminated union keyed on `kind`; errors are never
//   thrown past the public boundary.
//
// Consumers: `import { configure, openProject } from 'unreal-mcp-cli'`.

// --- command logic ---------------------------------------------------------
export { configure } from './lib/configure.js';
export { configureAgent } from './lib/configure-agent.js';
export { enrollPlugin } from './lib/enroll.js';
export { openProject, buildOpenEnv } from './lib/open.js';
export { createUnrealBuildDiagnostics } from './utils/build-diagnostics.js';
export type { UnrealBuildDiagnostics } from './utils/build-diagnostics.js';
export { close, selectEditorProcesses, selectOpenEditors, unrealProcessKind } from './lib/close.js';
export { execPython, readPythonResponse, PYTHON_EXEC_TOOL, DEFAULT_EXEC_TIMEOUT_MS } from './lib/exec.js';
export type { ExecPythonOptions, ExecPythonResult, ExecPythonSuccess, ExecPythonFailure, PythonLogLine } from './lib/exec.js';
export {
  createUnrealSession,
  openProjectSession,
  resolveProject,
  resolveSessionConnection,
  sessionEditorEnv,
  sessionFailureMessage,
  openEditorSession,
  closeOwnedSession,
  prepareGuiOpen,
  readSessionLease,
  EDITOR_QUIT_TOOL,
  UNREAL_SESSION_READY_TIMEOUT_MS,
  UNREAL_SESSION_FOREIGN_READY_TIMEOUT_MS,
  SESSION_CONNECTION_MODE,
  UNREAL_SESSION_CLOSE_TIMEOUT_MS,
} from './lib/session.js';
export type {
  SessionConnection,
  UnrealSessionOptions,
  SessionCommandOptions,
  LeaseSessionOptions,
  SessionCommandResult,
} from './lib/session.js';
export { createProject, renderProjectTemplate, validateModuleName } from './lib/create-project.js';
export { installPlugin, removePlugin } from './lib/install-plugin.js';
export { installExtension } from './lib/install-extension.js';
export {
  EXTENSIONS_CATALOG,
  EXTENSION_CATALOG_SCHEMA_VERSION,
  findExtension,
  hasVersion,
  unknownExtensionMessage,
} from './utils/extensions-catalog.js';
export { runTool, runSystemTool } from './lib/run-tool.js';
export { runToolWithSession } from './lib/run-tool-session.js';
export type { RunToolSessionOptions, RunToolSessionResult } from './lib/run-tool-session.js';
export { compileProject } from './lib/compile.js';
export type { CompileOptions, CompileResult, CompileReport, CompileFailureReason } from './lib/compile.js';
export { runAutomationTests } from './lib/run-tests.js';
export type { RunTestsOptions, RunTestsResult } from './lib/run-tests.js';
export { parseAutomationReport, toJUnitXml, toGitHubAnnotations } from './utils/automation-report.js';
export type { AutomationSummary, AutomationTest, AutomationEntry } from './utils/automation-report.js';
export type { CompilerDiagnostic } from './utils/compiler-diagnostics.js';
export { ExitCode, EXIT_CODE_DESCRIPTIONS } from './utils/exit-codes.js';
export { setupMcp, listAgentIds } from './lib/setup-mcp.js';
export {
  agentRegistry,
  getAgentById,
  getAgentConfigPaths,
  getAgentIds,
  MCP_SERVER_NAME,
} from './utils/agents.js';
export type { AgentDefinition } from './utils/agents.js';
export {
  downloadServer,
  serverDownloadUrl,
  serverExecutableName,
  serverInstallDir,
  resolveServerBinaryPath,
  resolveServerOverride,
  SERVER_BINARY_BASENAME,
  SERVER_PATH_ENV_VAR,
} from './lib/download-server.js';
export {
  serverChecksumsUrl,
  serverZipAssetName,
  parseSha256Sums,
  lookupDigest,
  verifyDigest,
  verifyZip,
  checksumFailureReason,
  SHA256SUMS_ASSET_NAME,
} from './lib/server-checksum.js';
export type { ChecksumVerdict } from './lib/server-checksum.js';
export { SERVER_VERSION } from './lib/server-version.js';
export { login } from './lib/login.js';
export { getStatus } from './lib/status.js';
// The editor cannot start its Zen storage server because another session's zenserver holds the port (DEV-317).
export {
  zenPortConflictInLog,
  zenPortConflictOfProject,
  describeZenPortConflict,
  findZenPortHolder,
  editorsWritingProjectLog,
  ZEN_CONFLICT_LEAD,
  ZEN_DEFAULT_PORT,
} from './lib/editor-zen.js';
export type { ZenLogFinding, ZenPortHolder, ZenPortConflict, ZenConflictOptions, ZenHolderDeps } from './lib/editor-zen.js';
export { waitForReady } from './lib/wait-for-ready.js';
export { bootstrapLocal, planBuildSteps, ridForPlatform } from './lib/bootstrap-local.js';
export { update, updateProject, findUnrealProjectRoot, readPluginVersion } from './lib/update.js';
export type { ProjectUpdateItem, ProjectUpdateStatus, UpdateProjectResult } from './lib/update.js';
export { cleanPluginBuildCache, BUNDLED_BRIDGE_DIRNAME } from './lib/clean-plugin.js';
export { setupSkills } from './lib/setup-skills.js';
export {
  detectInstalledEngines,
  planEngineInstall,
  launcherInstallUrl,
} from './lib/install-engine.js';
export { autoInstallEngine, engineInstallGuidance } from './lib/auto-install-engine.js';

// --- engine resolution -----------------------------------------------------
export {
  listInstalledEngines,
  resolveEngineForProject,
  discoverEngine,
  invalidateCachedEngine,
  engineRootFromEditorPath,
} from './lib/engine.js';
export { resolveEngine, editorBinaryPath } from './utils/engine.js';
export {
  parseLauncherManifest,
  matchEngineForAssociation,
  getDefaultLauncherManifestPath,
} from './utils/launcher.js';
export type { LauncherManifestPathOptions } from './utils/launcher.js';
export {
  readCachedEnginePath,
  writeCachedEnginePath,
  clearCachedEnginePath,
  defaultCacheFilePath,
  keyFor as engineCacheKeyFor,
  AUTO_KEY as ENGINE_CACHE_AUTO_KEY,
} from './utils/engine-cache.js';
export {
  scanCommonLocationEngines,
  commonEngineRoots,
  readEngineAssociationFromBuildVersion,
  readRegistryEngineBuilds,
  parseRegistryBuilds,
  matchRegistryBuild,
  linuxEngineDirCandidates,
  UE_BUILDS_REGISTRY_KEY,
} from './utils/engine-discovery.js';
export { readUProject, readEngineAssociation, findUProjectFile } from './utils/project.js';
export { generatePortFromDirectory, deriveLocalServerPort, deriveProjectPin, PROJECT_PIN_LENGTH } from './utils/port.js';
export {
  readProjectMarker,
  writeProjectMarker,
  serializeProjectMarker,
  upsertServerTarget,
  projectMarkerPath,
  PROJECT_MARKER_DIR,
  PROJECT_MARKER_FILE,
} from './utils/project-marker.js';
export {
  upsertProjectPin,
  pinnedUrl,
  originMatches,
  applyPinToConfigText,
  projectLocalAgentConfigPaths,
} from './utils/pin-upsert.js';
export { resolveConnection, readMachineStoreAccessToken } from './utils/config.js';
export {
  parseEnvContent,
  writeEnvFile,
  ensureEnvGitignored,
  gitignoreAlreadyIgnoresEnv,
  KNOWN_ENV_KEYS,
} from './utils/env-file.js';

export { PACKAGE_NAME, PACKAGE_VERSION } from './version.js';

// --- types -----------------------------------------------------------------
export type {
  ResultKind,
  ProgressEvent,
  ProgressCallback,
  ConnectionMode,
  AuthOption,
  McpTransport,
  ConfigureOptions,
  ConfigureResult,
  ConfigureSuccess,
  ConfigureFailure,
  EditorSpawnImpl,
  OpenProjectOptions,
  OpenProjectResult,
  OpenProjectSuccess,
  OpenProjectFailure,
  CreateProjectOptions,
  CreateProjectResult,
  CreateProjectSuccess,
  CreateProjectFailure,
  InstallPluginOptions,
  InstallPluginResult,
  InstallPluginSuccess,
  InstallPluginFailure,
  RemovePluginOptions,
  RemovePluginResult,
  RemovePluginSuccess,
  RemovePluginFailure,
  InstallExtensionOptions,
  InstallExtensionResult,
  InstallExtensionSuccess,
  InstallExtensionFailure,
  ExtensionInstallOutcome,
  ExtensionVersionSource,
  ExtensionBuildStep,
  InstallSourceKind,
  RunToolOptions,
  RunToolResult,
  RunToolSuccess,
  RunToolFailure,
  RunToolFailureReason,
  SetupMcpOptions,
  SetupMcpResult,
  SetupMcpSuccess,
  SetupMcpFailure,
  DownloadServerOptions,
  DownloadServerResult,
  DownloadServerSuccess,
  DownloadServerFailure,
  DetectEnginesOptions,
  DetectEnginesResult,
  PlanEngineInstallOptions,
  PlanEngineInstallResult,
  AutoInstallEngineOptions,
  AutoInstallEngineResult,
  AutoInstallEngineOutcome,
  WaitForReadyOptions,
  WaitForReadyResult,
  WaitForReadySuccess,
  WaitForReadyFailure,
  StatusOptions,
  StatusReport,
  McpServerState,
  McpServerErrorCode,
  McpServerStatus,
  BootstrapLocalOptions,
  BootstrapLocalResult,
  BootstrapLocalSuccess,
  BootstrapLocalFailure,
  BuildStep,
} from './lib/types.js';
export type { EngineInstallation } from './utils/launcher.js';
export type {
  EngineCacheEntry,
  EngineCache,
  EngineCacheIo,
} from './utils/engine-cache.js';
export type {
  DiscoveryFs,
  RegistryEngineBuild,
  RegistryQueryImpl,
} from './utils/engine-discovery.js';
export type {
  DiscoverEngineInput,
  DiscoverEngineResult,
  EngineDiscoverySource,
} from './lib/engine.js';
export type { UProjectInfo } from './utils/project.js';
export type { ProjectMarker } from './utils/project-marker.js';
export type { UpsertPinOptions, UpsertPinResult } from './utils/pin-upsert.js';
export type { ResolvedConnection, MachineAuthOptions } from './utils/config.js';
export type { LoginOptions, LoginResult } from './lib/login.js';
export type {
  EnrollOptions,
  EnrollResult,
  EnrollSuccess,
  EnrollFailure,
} from './lib/enroll.js';
export type {
  ConfigureAgentOptions,
  ConfigureAgentResult,
  ConfigureAgentSuccess,
  ConfigureAgentFailure,
} from './lib/configure-agent.js';
export type { UpdateOptions, UpdateResult } from './lib/update.js';
export type {
  CleanPluginOptions,
  CleanPluginResult,
  CleanPluginSuccess,
  CleanPluginFailure,
} from './lib/clean-plugin.js';
export type { SetupSkillsOptions, SetupSkillsResult } from './lib/setup-skills.js';
export type { CloseOptions, CloseResult, RunningProcess } from './lib/close.js';
export type { ExtensionDescriptor, ExtensionTool } from './utils/extensions-catalog.js';
export type { InstallSource, LatestReleaseResolution } from './utils/extension-source.js';
export { resolveLatestExtensionVersion } from './utils/extension-source.js';
// Shared online catalog for consumers such as the desktop app. Installation and
// browsing must resolve the same per-component release history.
export { loadExtensionsIndex, EXTENSIONS_INDEX_URL } from './utils/extensions-index.js';
export type { ExtensionsIndex, IndexedExtension, IndexedRelease } from './utils/extensions-index.js';
