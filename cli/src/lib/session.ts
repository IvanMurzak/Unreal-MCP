// Editor sessions for `exec`, `open --headless` and `close --owned-only` (Code-Exec plan §4.6): cli-core's
// `EditorSession` plus the Unreal pieces — the editor binary (engine discovery), the pre-launch UBT build (run under
// the session's startup lock), the local connection a started editor serves, the `editor-quit` close request a
// windowless editor needs, and the scan for an editor the user opened. Library-safe: never prints, never exits.

import * as path from 'path';
import { platform } from 'os';
import {
  EditorSession,
  EditorSessionError,
  defaultSessionProcessOps,
  mcpReadinessProbe,
  readSessionLease,
  unrealAdapter,
  type CloseOwnedResult,
  type EditorLaunchSpec,
  type EditorSessionErrorReason,
  type EditorSessionMode,
  type EngineAdapter,
  type EnsureSource,
  type PrepareWindowResult,
  type SessionLease,
  type SessionProcessOps,
  type WaitedEditorSource,
} from '@baizor/gamedev-cli-core';
import { discoverEngine } from './engine.js';
import { awaitingInputMessage, publishedDialogs } from './editor-dialogs.js';
import { cachedZenHolder, editorsWritingProjectLog, zenPortConflictOfProject, ZEN_CONFLICT_LEAD, type ZenConflictOptions, type ZenPortHolder } from './editor-zen.js';
import { editorLogPath } from './editor-modal.js';
import { listProcesses, selectOpenEditors, type RunningProcess } from './close.js';
import { buildOpenEnv, maybeBuildBeforeOpen } from './open.js';
import { runSystemTool } from './run-tool.js';
import { resolveConnection, resolveCustomHostUrl, resolveLocalConnection, stripTrailingSlash, type LocalConnection } from '../utils/config.js';
import { tokenProblem } from '../utils/probe.js';
import { asError } from '../utils/error.js';
import { isAbsoluteLoopbackHost, tryGetExplicitPort } from '../utils/port.js';
import { readUProject, type UProjectInfo } from '../utils/project.js';
import type { RunToolOptions, RunToolResult } from './types.js';

export { readSessionLease };

/** The plugin's system tool that saves and quits an editor a CLI session started. */
export const EDITOR_QUIT_TOOL = 'editor-quit';
/** A cold start compiles shaders on a fresh project: wait longer than cli-core's 5-minute default. */
export const UNREAL_SESSION_READY_TIMEOUT_MS = 600_000;
/**
 * How long to wait for an editor the user opened (not started by the CLI) to answer on the local server. One in
 * Cloud mode, or connected elsewhere, never does: fail fast instead of waiting out the cold-start timeout.
 */
export const UNREAL_SESSION_FOREIGN_READY_TIMEOUT_MS = 60_000;
/** How long `close --owned-only` waits for the editor to save and exit. */
export const UNREAL_SESSION_CLOSE_TIMEOUT_MS = 60_000;
/** Connection mode of a session: a CLI-started editor always serves the project's local server. */
export const SESSION_CONNECTION_MODE = 'Custom';

/** The project's LOCAL MCP server: the one a CLI-started editor serves and the only one readiness may probe. */
export interface SessionConnection extends Omit<LocalConnection, 'token'> {
  /** Bearer for that server (never a cloud token). */
  token?: string;
  /** The plugin connection mode a started editor gets. Default {@link SESSION_CONNECTION_MODE}. */
  connectionMode?: string;
}

/**
 * Resolve the local server of a project, on the port its sidecar binds (marker `portOverride` → port typed into the
 * host → the deterministic port). A loopback URL from the usual chain (`--url`, env, `.env`, plugin config) keeps its
 * host; otherwise (Cloud mode, a remote host) the project's local port is used: a cloud relay answers whether or not
 * this editor runs, so it can never stand in for readiness. Throws on a non-loopback `--url`, and on a `--url` whose
 * port the project's `portOverride` overrules (the editor would serve another port than the one probed).
 */
export async function resolveSessionConnection(
  projectDir: string,
  overrides: { url?: string; token?: string } = {},
): Promise<SessionConnection> {
  const url = overrides.url?.trim();
  if (url) {
    if (!isAbsoluteLoopbackHost(url)) {
      throw new Error(`--url must be a local (loopback) server for an editor session: ${url}`);
    }
    const bound = resolveCustomHostUrl(url, projectDir);
    const typed = tryGetExplicitPort(url);
    const pinned = tryGetExplicitPort(bound);
    if (typed !== undefined && typed !== pinned) {
      throw new Error(
        `--url ${url} names port ${typed}, but the project pins port ${pinned} ` +
          '(portOverride in .ai-game-dev/project.json), which the editor serves: drop --url or change the portOverride.',
      );
    }
    const resolved = await resolveConnection({ projectDir, url: bound, token: overrides.token });
    return { url: resolved.url, token: resolved.token, withheld: resolved.withheld, connectionMode: SESSION_CONNECTION_MODE };
  }
  return { ...(await resolveLocalConnection(projectDir, overrides.token)), connectionMode: SESSION_CONNECTION_MODE };
}

/** Before an editor is started or called. Closing one needs no token: without it the system asks the editor to quit. */
export function requireSendableToken({ token }: SessionConnection): void {
  const problem = tokenProblem(token);
  if (problem) throw new Error(problem);
}

/**
 * The connection a started editor gets: Custom mode on the local server, which its plugin starts itself
 * (`UNREAL_MCP_START_SERVER`) and stops on exit. An explicit token is passed on; a stored one is already in the
 * project config the plugin reads.
 */
export function sessionEditorEnv(connection: SessionConnection, explicitToken?: string): Record<string, string> {
  // buildOpenEnv returns undefined only under `noConnect`.
  return buildOpenEnv({
    host: stripTrailingSlash(connection.url),
    connectionMode: connection.connectionMode ?? SESSION_CONNECTION_MODE,
    transport: 'http',
    startServer: true,
    keepConnected: true,
    // The plugin takes an empty variable for no override.
    ...(explicitToken ? { token: explicitToken } : connection.envTokenIsRemote ? { token: '' } : {}),
  })!;
}

export interface UnrealSessionOptions {
  /** The project root (the directory holding the `.uproject`). */
  projectDir: string;
  connection: SessionConnection;
  /** An explicit token (`--token`): handed to a started editor as UNREAL_MCP_TOKEN. */
  token?: string;
  /** Extra environment for a started editor (on top of {@link sessionEditorEnv}). */
  env?: Record<string, string>;
  /** Idle seconds before a started editor quits; `0` = never. Default 300. */
  idleSeconds?: number;
  readyTimeoutMs?: number;
  /** Wait for an editor the user opened. Default {@link UNREAL_SESSION_FOREIGN_READY_TIMEOUT_MS} (capped by `readyTimeoutMs`). */
  foreignReadyTimeoutMs?: number;
  /** Engine root override (source builds). */
  engineRoot?: string;
  /** Compile native modules before a launch when needed. Default `true`. */
  build?: boolean;
  /** Start a headless editor with `-nullrhi` (renders nothing: screenshot tools fail). See {@link NULLRHI_OPTION_HELP}. */
  nullrhi?: boolean;
  noCache?: boolean;
  onStatus?: (message: string) => void;
  /** A reason the editor will not become ready that the user must act on (a Zen port conflict); default {@link onStatus}. */
  onWarning?: (message: string) => void;
  // --- Test seams (defaults wire to the real system) ---
  probeReady?: () => Promise<string | undefined>;
  /** HTTP for the default readiness probe. */
  fetchImpl?: typeof fetch;
  editorBinary?: string | (() => string | Promise<string>);
  /** Replaces the pre-launch build (runs under the startup lock, only when this call launches). */
  beforeLaunch?: (projectRoot: string) => Promise<void>;
  processOps?: Partial<SessionProcessOps>;
  listProcessesImpl?: () => RunningProcess[];
  invokeSystemTool?: (options: RunToolOptions) => Promise<RunToolResult>;
  /** Who listens on the Zen port (default: `netstat`/`tasklist`, `lsof`). */
  zenHolderImpl?: (port: number, pidHint: number | undefined) => ZenPortHolder | undefined;
}

/** The token of a call to a session's server: an empty one keeps `runTool` from adding the process env's. */
export function sessionCallAuth(connection: SessionConnection): Pick<RunToolOptions, 'token' | 'withheld'> {
  return { token: connection.token ?? '', ...(connection.withheld ? { withheld: connection.withheld } : {}) };
}

/** Whether a direct tool response reports success (`{ status: "success" | "error", ... }`). */
export function isToolSuccess(data: unknown): boolean {
  const status = (data as { status?: unknown } | null)?.status;
  return status === undefined || status === 'success';
}

/** A cli-core session for an Unreal project: the generic lease / lock / reuse policy with the Unreal hooks. */
export function createUnrealSession(options: UnrealSessionOptions): EditorSession<string> {
  const projectRoot = path.resolve(options.projectDir);
  const ops: SessionProcessOps = { ...defaultSessionProcessOps, ...options.processOps };
  const invoke = options.invokeSystemTool ?? runSystemTool;
  const { connection } = options;

  // A cold `ensure` asks "is an editor running?" in each locked round (before and after resolving the binary); each
  // real listing spawns PowerShell, so share one for a few seconds.
  const listProcessesImpl = options.listProcessesImpl ?? (() => listProcesses());
  let listed: { at: number; processes: RunningProcess[] } | undefined;
  const listEditors = (): RunningProcess[] => {
    if (listed === undefined || Date.now() - listed.at > 5_000) listed = { at: Date.now(), processes: listProcessesImpl() };
    return listed.processes;
  };

  // The pid lets the session notice cheaply when that editor quits while it waits for it.
  const findRunningEditor = async (root: string): Promise<number | false> => {
    const project = readUProject(root);
    if (project === null) return false;
    // The listing may be a few seconds old: skip an editor that quit since.
    const live = selectOpenEditors(listEditors(), project.projectDir, project.uprojectPath).find((p) => ops.isAlive(p.pid));
    return live?.pid ?? false;
  };

  // A windowless editor never sees WM_CLOSE: ask our plugin, on the server it was started against, to save and quit.
  // The lease nonce proves to the plugin that the caller owns the session. Fall back to the OS polite quit (enough
  // for a window).
  const requestClose = async (pid: number, _root: string, lease?: SessionLease): Promise<boolean> => {
    if (lease?.pid === pid) {
      const result = await invoke({
        toolName: EDITOR_QUIT_TOOL,
        url: lease.serverUrl ?? connection.url,
        ...sessionCallAuth(connection),
        input: { nonce: lease.nonce },
        timeoutMs: 15_000,
      });
      if (result.kind === 'success' && isToolSuccess(result.data)) return true;
    }
    return ops.requestClose(pid);
  };

  const baseArgs = unrealAdapter.editor!.args;
  const args = (root: string, mode: EditorSessionMode): string[] => [
    ...baseArgs(root, mode),
    ...(options.nullrhi && mode === 'headless' ? ['-nullrhi'] : []),
    // A headless editor needs no Unreal Insights trace hub. Launching it copies UnrealTraceServer.exe under
    // %LOCALAPPDATA%, and every new copy path makes Windows ask the user for firewall access.
    ...(mode === 'headless' ? ['-notraceserver'] : []),
  ];
  const editor: EditorLaunchSpec = { ...unrealAdapter.editor!, args, requestClose, findRunningEditor };
  const adapter: EngineAdapter = { ...unrealAdapter, editor };

  let engine: Promise<UnrealEngine> | undefined;
  const resolveEngine = (): Promise<UnrealEngine> => (engine ??= resolveUnrealEngine(options, projectRoot));
  const beforeLaunch =
    options.build === false
      ? undefined
      : (options.beforeLaunch ?? (async () => buildBeforeLaunch(await resolveEngine(), options.onStatus)));

  // An editor started earlier with another --url answers on the server its lease names, but only a lease cli-core
  // verifies live is ours: a stale one's URL may belong to another project's editor now. Verified once per lease.
  const probeLocal = mcpReadinessProbe({ urls: [connection.url], token: connection.token, fetchImpl: options.fetchImpl });
  let verified: { nonce: string; probe?: () => Promise<string | undefined> } | undefined;
  const probeLeased = async (): Promise<(() => Promise<string | undefined>) | undefined> => {
    const lease = readSessionLease(projectRoot);
    if (lease?.serverUrl === undefined || lease.serverUrl === connection.url) return undefined;
    if (verified?.nonce !== lease.nonce) {
      const live = (await session.ownedSession())?.nonce === lease.nonce;
      verified = {
        nonce: lease.nonce,
        ...(live ? { probe: mcpReadinessProbe({ urls: [connection.url, lease.serverUrl], token: connection.token, fetchImpl: options.fetchImpl }) } : {}),
      };
    }
    return verified.probe;
  };
  // An editor held by a modal dialog never answers (its readiness ping ends with the dialog's title). When the first
  // probe (before any wait or launch) finds a published dialog, fail at once so the caller reports it (AWAITING_INPUT).
  // A dialog that appears later, while waiting, is not caught here: cli-core's wait ignores a probe's error.
  // An editor that cannot start its Zen storage server (another session's zenserver holds the port) never answers
  // either: the first probe fails at once with the reason (the failure says it); while waiting (cli-core ignores the
  // error, and the editor may still recover once the port is free), the reason is a warning, once.
  let probes = 0;
  let zenReported = false;
  // The holder lookup spawns netstat/tasklist (lsof): once per port and pid, not on every probe.
  const holder = cachedZenHolder(options.zenHolderImpl);
  const probeReady = async (): Promise<string | undefined> => {
    probes += 1;
    const ready = await ((await probeLeased()) ?? probeLocal)();
    if (ready !== undefined) return ready;
    const dialogs = publishedDialogs(projectRoot, { listProcessesImpl: listEditors });
    if (dialogs.length > 0) throw new EditorSessionError('not-ready', awaitingInputMessage(dialogs));
    const project = readUProject(projectRoot);
    const zen = project ? zenPortConflictOfProject(project, { holder, listEditors: () => editorsWritingProjectLog(listEditors(), project) }) : undefined;
    if (zen) {
      if (probes > 1 && !zenReported) {
        (options.onWarning ?? options.onStatus)?.(zen.message);
        zenReported = true;
      }
      throw new EditorSessionError('not-ready', zen.message);
    }
    return undefined;
  };
  const readyTimeoutMs = options.readyTimeoutMs ?? UNREAL_SESSION_READY_TIMEOUT_MS;

  const session: EditorSession<string> = new EditorSession<string>({
    adapter,
    projectRoot,
    probeReady: options.probeReady ?? probeReady,
    editorBinary: options.editorBinary ?? (async () => (await resolveEngine()).editorPath),
    ...(beforeLaunch ? { beforeLaunch } : {}),
    env: { ...sessionEditorEnv(connection, options.token), ...options.env },
    serverUrl: connection.url,
    connectionMode: connection.connectionMode ?? SESSION_CONNECTION_MODE,
    ...(options.idleSeconds !== undefined ? { idleSeconds: options.idleSeconds } : {}),
    readyTimeoutMs,
    foreignReadyTimeoutMs: Math.min(options.foreignReadyTimeoutMs ?? UNREAL_SESSION_FOREIGN_READY_TIMEOUT_MS, readyTimeoutMs),
    ...(options.onStatus ? { onStatus: options.onStatus } : {}),
    ...(options.processOps ? { processOps: options.processOps } : {}),
  });
  return session;
}

/** The project and the engine that opens it (resolved once a launch is decided). */
interface UnrealEngine {
  project: UProjectInfo;
  engineRoot: string;
  editorPath: string;
}

async function resolveUnrealEngine(options: UnrealSessionOptions, projectRoot: string): Promise<UnrealEngine> {
  const project = readUProject(projectRoot);
  if (!project) throw new Error(`No .uproject found at ${projectRoot}`);
  const resolution = discoverEngine({
    engineAssociation: project.engineAssociation,
    engineRootOverride: options.engineRoot,
    os: platform() as NodeJS.Platform,
    noCache: options.noCache,
  });
  if (resolution.kind === 'unresolved') throw new Error(resolution.message);
  return { project, engineRoot: resolution.engineRoot, editorPath: resolution.editorPath };
}

/** The UBT build of the editor modules, when needed. Runs under the startup lock: parallel callers never build twice. */
async function buildBeforeLaunch({ project, engineRoot }: UnrealEngine, onStatus?: (message: string) => void): Promise<void> {
  const warnings: string[] = [];
  await maybeBuildBeforeOpen(
    {
      projectDir: project.projectDir,
      projectName: project.projectName,
      uprojectPath: project.uprojectPath,
      engineRoot,
      onProgress: (event) => onStatus?.(event.message),
    },
    warnings,
  );
  for (const warning of warnings) onStatus?.(warning);
}

export interface SessionCommandOptions extends Partial<Omit<UnrealSessionOptions, 'projectDir' | 'connection'>> {
  /** Project root or `.uproject` path; defaults to `process.cwd()`. */
  projectDir?: string;
  /** Local server URL override (loopback only). */
  url?: string;
}

/** Options of a command that reaches the CLI-owned editor through its lease (no `--url`). */
export type LeaseSessionOptions = Omit<SessionCommandOptions, 'url'>;

export type SessionCommandResult<T> =
  | ({ kind: 'success'; success: true; projectDir: string } & T)
  | {
      kind: 'failure';
      success: false;
      message: string;
      reason?: EditorSessionErrorReason;
      /** Which editor the session waited for (`foreign` = one the user opened). */
      source?: WaitedEditorSource;
      error: Error;
    };

/** The project (root or `.uproject` path, default cwd); throws naming the path when there is none. */
export function resolveProject(projectDir: string | undefined): UProjectInfo {
  const input = path.resolve(projectDir ?? process.cwd());
  const project = readUProject(input);
  if (!project) throw new Error(`No .uproject found at ${input}`);
  return project;
}

/** Resolve the project and its local connection, and build its session. Throws on a bad project or `--url`. */
export async function openProjectSession(
  options: SessionCommandOptions,
): Promise<{ projectDir: string; connection: SessionConnection; session: EditorSession<string> }> {
  const { projectDir } = resolveProject(options.projectDir);
  const connection = await resolveSessionConnection(projectDir, { url: options.url, token: options.token });
  return { projectDir, connection, session: createUnrealSession({ ...options, projectDir, connection }) };
}

/** Unreal hint for an editor the user opened that never answers on the local server. */
const FOREIGN_NOT_READY_HINT =
  'An Unreal Editor in Cloud mode never answers there: switch its AI Game Developer connection to Custom (local).';

/**
 * The message for a session that could not provide a ready editor: cli-core's message plus the local URL that was
 * probed, and for an editor the user opened that never answered, the Unreal Cloud-mode hint.
 */
export function sessionFailureMessage(err: unknown, url: string, projectDir?: string, zenOptions?: ZenConflictOptions): string {
  const { message } = asError(err);
  if (!(err instanceof EditorSessionError)) return message;
  const foreign = err.reason === 'not-ready' && err.source === 'foreign';
  // An editor that died or never answered says why in its log: name it (a started editor writes the project log).
  const project = projectDir ? readUProject(projectDir) : null;
  const logged = project && (err.reason === 'exited' || err.reason === 'not-ready' || err.reason === 'launch-failed');
  const log = logged ? `. Editor log: ${editorLogPath(project)}` : '';
  // The editor that exited or never answered may have stopped on its Zen server: say so (unless the message already
  // does). An editor that never launched wrote no log: the one there is an older run's.
  const zen = logged && err.reason !== 'launch-failed' && !message.includes(ZEN_CONFLICT_LEAD)
    ? zenPortConflictOfProject(project, zenOptions)
    : undefined;
  const zenHint = zen ? `. ${zen.message}` : '';
  return `${message} (local MCP server: ${url})${foreign ? `. ${FOREIGN_NOT_READY_HINT}` : ''}${zenHint}${log}`;
}

async function withSession<T>(
  options: SessionCommandOptions,
  run: (session: EditorSession<string>, connection: SessionConnection) => Promise<T>,
): Promise<SessionCommandResult<T>> {
  let url: string | undefined;
  let root: string | undefined;
  try {
    const { projectDir, connection, session } = await openProjectSession(options);
    url = connection.url;
    root = projectDir;
    return { kind: 'success', success: true, projectDir, ...(await run(session, connection)) };
  } catch (err) {
    return {
      kind: 'failure',
      success: false,
      message: url === undefined ? asError(err).message : sessionFailureMessage(err, url, root),
      ...(err instanceof EditorSessionError ? { reason: err.reason, source: err.source } : {}),
      error: asError(err),
    };
  }
}

/**
 * Help text of every `--nullrhi` option. A headless editor renders offscreen (`-RenderOffscreen`), screenshots included;
 * `-nullrhi` renders nothing at all, so the screenshot tools return an error instead of an image.
 */
export const NULLRHI_OPTION_HELP =
  'A started headless editor runs with -nullrhi: nothing renders, so screenshot tools fail (without it a headless editor renders offscreen, -RenderOffscreen, screenshots included)';

/** `open --headless` / `open --idle`: reuse a running editor or start a CLI-owned one, and wait until it is ready. */
export function openEditorSession(
  options: SessionCommandOptions & { mode: EditorSessionMode },
): Promise<SessionCommandResult<{ url: string; source: EnsureSource; pid?: number }>> {
  return withSession(options, async (session, connection) => {
    requireSendableToken(connection);
    const ensured = await session.ensure({ mode: options.mode });
    return { url: ensured.ready, source: ensured.source, ...(ensured.lease ? { pid: ensured.lease.pid } : {}) };
  });
}

/**
 * `close --owned-only`: save and quit the editor only when this project's CLI lease names it, through the server the
 * lease records. `url` is only a fallback for a lease without one (written by CLI 0.23 / cli-core 0.7.0).
 */
export function closeOwnedSession(
  options: SessionCommandOptions & { timeoutMs?: number; force?: boolean },
): Promise<SessionCommandResult<{ result: CloseOwnedResult }>> {
  return withSession(options, async (session) => ({
    result: await session.closeOwned({ timeoutMs: options.timeoutMs ?? UNREAL_SESSION_CLOSE_TIMEOUT_MS, force: options.force }),
  }));
}

/**
 * Save and quit the editor the CLI started for the project, if its lease names a live one (killed when the save times
 * out). Returns its pid, else `undefined`. An editor the user opened is never touched.
 */
export async function closeOwnedEditor(projectDir: string, options: { headlessOnly?: boolean } = {}): Promise<number | undefined> {
  const lease = readSessionLease(projectRootOf(projectDir));
  if (lease === undefined) return undefined;
  // A window (`open --idle`, `exec --window`) may be the user's workspace now: only `close` itself closes one.
  if (options.headlessOnly && lease.mode !== 'headless') return undefined;
  const outcome = await closeOwnedSession({ projectDir, force: true });
  return outcome.kind === 'success' && outcome.result.kind === 'closed' ? outcome.result.pid : undefined;
}

/** The pid of a live editor the CLI started for the project (its lease names a running process), else `undefined`. */
export function liveOwnedEditorPid(projectDir: string): number | undefined {
  const lease = readSessionLease(projectRootOf(projectDir));
  if (lease === undefined) return undefined;
  try {
    process.kill(lease.pid, 0);
    return lease.pid;
  } catch {
    return undefined;
  }
}

/** The project root of a path (a `.uproject` or a folder; default cwd); the path itself when it holds no project. */
export function projectRootOf(projectDir: string | undefined): string {
  const input = path.resolve(projectDir ?? process.cwd());
  return readUProject(input)?.projectDir ?? input;
}

/** A GUI `open`: close our headless editor first, if one holds the project. No lease → nothing to do. */
export async function prepareGuiOpen(
  options: LeaseSessionOptions & { timeoutMs?: number },
): Promise<SessionCommandResult<{ result: PrepareWindowResult }>> {
  const projectDir = projectRootOf(options.projectDir);
  // Before any session exists: no lease means nothing of ours to stop (and no connection to resolve).
  if (readSessionLease(projectDir) === undefined) {
    return { kind: 'success', success: true, projectDir, result: { kind: 'proceed' } };
  }
  return withSession(options, async (session) => ({
    result: await session.prepareWindowOpen({ timeoutMs: options.timeoutMs ?? UNREAL_SESSION_CLOSE_TIMEOUT_MS }),
  }));
}
