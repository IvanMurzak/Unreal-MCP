// `exec` — run Python in the project's Unreal Editor through `python-exec`, starting a warm headless editor
// (`-RenderOffscreen`) when none is running. Library-safe: never prints, never exits.

import {
  EditorSessionError,
  type EditorSessionErrorReason,
  type EnsureSource,
  type WaitedEditorSource,
} from '@baizor/gamedev-cli-core';
import { runTool } from './run-tool.js';
import { PreLaunchBuildError } from './open.js';
import { isAuthFailure, mustStayInCloud, signInRefusedMessage, type CredentialState } from './cloud-auth.js';
import { toolErrorText } from './tool-outcome.js';
import { readUProject } from '../utils/project.js';
import * as path from 'path';
import { isToolSuccess, openProjectSession, requireSendableToken, sessionCallAuth, sessionFailureMessage, type UnrealSessionOptions } from './session.js';
import { asError } from '../utils/error.js';
import type { RunToolFailure, RunToolOptions, RunToolResult } from './types.js';

export const PYTHON_EXEC_TOOL = 'python-exec';
/**
 * DEPRECATED (DEV-314): the tool's old id, which plugins from before the rename serve instead of `python-exec`. Newer
 * plugins keep it as a hidden alias. Tried once when `python-exec` is unknown; remove together with that alias.
 */
const PYTHON_EXECUTE_DEPRECATED_TOOL = 'python-execute';
/** The plugin's answer while PythonScriptPlugin is not initialized (UnrealMcpPythonTools.cpp). */
const PYTHON_NOT_AVAILABLE_PREFIX = 'NotAvailable: Python is not available';
/** How long a fresh editor (started or joined by this call) gets for Python to come up after MCP answers. */
export const PYTHON_STARTUP_GRACE_MS = 30_000;
const PYTHON_STARTUP_RETRY_MS = 1_000;
/**
 * Client-side tool call timeout: a Python snippet may build or save assets. Stays above the server's wait for the
 * editor's default 300 s tool timeout (`UNREAL_MCP_TOOL_TIMEOUT` + 10 s, passed as `tool-timeout`) so the editor's
 * or the server's own timeout error arrives first.
 */
export const DEFAULT_EXEC_TIMEOUT_MS = 320_000;

export interface ExecPythonOptions {
  /** Project root or `.uproject` path; defaults to `process.cwd()`. */
  projectDir?: string;
  code: string;
  /** Helper `.py` files / folders, relative to `<Project>/.ai-game-dev/snippets` or absolute. */
  include?: string[];
  /** Start the editor with a window instead of headless (only when none is running). */
  window?: boolean;
  /** A started editor quits after this many seconds without tool calls. Default 300; `0` = never. */
  idleSeconds?: number;
  readyTimeoutMs?: number;
  /** Tool call timeout. Default 320000. */
  timeoutMs?: number;
  /** Local server URL / token overrides. */
  url?: string;
  token?: string;
  engineRoot?: string;
  build?: boolean;
  /** Start a headless editor with `-nullrhi` (renders nothing: screenshot tools fail). */
  nullrhi?: boolean;
  onStatus?: (message: string) => void;
  /** A started editor will not become ready for a reason the user must act on (a Zen port conflict). */
  onWarning?: (message: string) => void;
  /** Test seams: session hooks and the tool call. */
  sessionOptions?: Partial<UnrealSessionOptions>;
  invoke?: (options: RunToolOptions) => Promise<RunToolResult>;
  sleep?: (ms: number) => Promise<void>;
  /** The machine's ai-game.dev credential store state (default: cli-core MachineCredentialStore.readState). */
  credentialState?: () => CredentialState;
}

export interface ExecPythonSuccess {
  kind: 'success';
  success: true;
  /** The server that ran the code. */
  baseUrl: string;
  /** How the editor was obtained (`started` = this call launched it). */
  source: EnsureSource;
  /** The raw `python-exec` response. */
  data: unknown;
}

export interface ExecPythonFailure {
  kind: 'failure';
  success: false;
  /**
   * `invalid-input`: bad project / URL; `session`: no ready editor (see `sessionReason`); `tool-failed`: the call
   * failed; `not-authenticated`: Cloud mode on a signed-in machine whose sign-in the cloud rejected.
   */
  reason: 'invalid-input' | 'session' | 'tool-failed' | 'not-authenticated';
  sessionReason?: EditorSessionErrorReason;
  /** Which editor the session waited for (`foreign` = one the user opened). */
  sessionSource?: WaitedEditorSource;
  /** The pre-launch C++ build failed (the message lists the errors and names the build log). */
  buildFailed?: boolean;
  toolFailure?: RunToolFailure;
  message: string;
  error?: Error;
}

export type ExecPythonResult = ExecPythonSuccess | ExecPythonFailure;

/**
 * Run Python in the project's editor. A running editor (the user's GUI or a CLI session) is reused and never closed;
 * otherwise one is started headless (or with a window) that saves and quits after `idleSeconds` without tool calls.
 */
export async function execPython(options: ExecPythonOptions): Promise<ExecPythonResult> {
  const input = { code: options.code, ...(options.include && options.include.length > 0 ? { include: options.include } : {}) };
  const invoke = withDeprecatedToolFallback(options.invoke ?? runTool);

  // A Cloud-mode project on a machine with an ai-game.dev sign-in stays in Cloud mode: run in the editor connected to
  // the cloud, never in a local editor started here (only a machine that never signed in falls back to local).
  const projectRoot = readUProject(path.resolve(options.projectDir ?? process.cwd()))?.projectDir;
  if (projectRoot && mustStayInCloud({ projectDir: projectRoot, url: options.url, token: options.token }, options.credentialState)) {
    options.onStatus?.('Cloud mode: running in the editor connected to ai-game.dev...');
    const result = await invoke({ toolName: PYTHON_EXEC_TOOL, projectDir: projectRoot, input, timeoutMs: options.timeoutMs ?? DEFAULT_EXEC_TIMEOUT_MS });
    if (result.kind === 'success') return { kind: 'success', success: true, baseUrl: new URL(result.endpoint).origin, source: 'running', data: result.data };
    if (isAuthFailure(result)) return { kind: 'failure', success: false, reason: 'not-authenticated', message: await signInRefusedMessage(projectRoot, result) };
    return { kind: 'failure', success: false, reason: 'tool-failed', toolFailure: result, message: toolErrorText(result), error: result.error };
  }

  let opened;
  try {
    opened = await openProjectSession({
      projectDir: options.projectDir,
      url: options.url,
      token: options.token,
      idleSeconds: options.idleSeconds,
      readyTimeoutMs: options.readyTimeoutMs,
      engineRoot: options.engineRoot,
      build: options.build,
      nullrhi: options.nullrhi,
      onStatus: options.onStatus,
      onWarning: options.onWarning,
      ...options.sessionOptions,
    });
    requireSendableToken(opened.connection);
  } catch (err) {
    const error = asError(err);
    return { kind: 'failure', success: false, reason: 'invalid-input', message: error.message, error };
  }
  const { connection, session } = opened;

  let ready: { ready: string; source: EnsureSource };
  try {
    ready = await session.ensure({ mode: options.window ? 'window' : 'headless' });
  } catch (err) {
    const sessionError = err instanceof EditorSessionError ? err : undefined;
    return {
      kind: 'failure',
      success: false,
      reason: 'session',
      ...(sessionError ? { sessionReason: sessionError.reason, sessionSource: sessionError.source } : {}),
      ...(err instanceof PreLaunchBuildError ? { buildFailed: true } : {}),
      message: sessionFailureMessage(err, connection.url, opened.projectDir),
      error: asError(err),
    };
  }

  options.onStatus?.('Running...');
  const call = (): Promise<RunToolResult> => invoke({
    toolName: PYTHON_EXEC_TOOL,
    url: ready.ready,
    ...sessionCallAuth(connection),
    input,
    timeoutMs: options.timeoutMs ?? DEFAULT_EXEC_TIMEOUT_MS,
  });
  let result = await call();
  // A just-started editor serves MCP before PythonScriptPlugin is up: give a fresh editor a short grace period.
  if (ready.source === 'started' || ready.source === 'owned') {
    const sleep = options.sleep ?? ((ms: number) => new Promise<void>((resolve) => setTimeout(resolve, ms)));
    const deadline = Date.now() + PYTHON_STARTUP_GRACE_MS;
    while (pythonNotYetAvailable(result) && Date.now() < deadline) {
      options.onStatus?.('Waiting for Python in the editor...');
      await sleep(PYTHON_STARTUP_RETRY_MS);
      result = await call();
    }
  }
  if (result.kind === 'failure') {
    return { kind: 'failure', success: false, reason: 'tool-failed', toolFailure: result, message: toolErrorText(result), error: result.error };
  }
  return { kind: 'success', success: true, baseUrl: ready.ready, source: ready.source, data: result.data };
}

/**
 * Whether the call failed because the editor has no `python-exec` (a plugin from before the rename): HTTP 404 or the
 * plugin's own "Unknown tool 'python-exec'." Never a failure of the snippet itself, which must not run twice.
 */
function isUnknownPythonExec(result: RunToolResult): boolean {
  return result.kind === 'failure' && (result.httpStatus === 404 || toolErrorText(result).includes(`Unknown tool '${PYTHON_EXEC_TOOL}'`));
}

/** Calls `python-exec`, and `python-execute` once when the editor's plugin predates the rename (DEV-314). */
function withDeprecatedToolFallback(invoke: (options: RunToolOptions) => Promise<RunToolResult>): (options: RunToolOptions) => Promise<RunToolResult> {
  return async (options) => {
    const result = await invoke(options);
    if (options.toolName !== PYTHON_EXEC_TOOL || !isUnknownPythonExec(result)) return result;
    const legacy = await invoke({ ...options, toolName: PYTHON_EXECUTE_DEPRECATED_TOOL });
    return legacy.kind === 'failure' && legacy.httpStatus === 404 ? result : legacy;
  };
}

/** Whether `python-exec` answered that the editor's Python interpreter is not (yet) initialized. */
export function pythonNotYetAvailable(result: RunToolResult): boolean {
  const text = result.kind === 'failure' ? toolErrorText(result) : readPythonResponse(result.data).value;
  return text.startsWith(PYTHON_NOT_AVAILABLE_PREFIX);
}

export { toolErrorText };

export interface PythonLogLine {
  level: string;
  message: string;
}

/**
 * The parts of a `python-exec` answer a terminal shows. Success is answered as `{ status, structured }` where
 * `structured` is the Code-Exec response (`value`, `logs`, ...); an error as `{ status: "error", content: [text] }`.
 */
export function readPythonResponse(data: unknown): { ok: boolean; value: string; logs: PythonLogLine[] } {
  if (typeof data === 'string') return { ok: true, value: data, logs: [] };
  const response = data as {
    status?: string;
    content?: Array<{ type?: string; text?: string }>;
    structured?: { success?: boolean; value?: unknown; logs?: Array<{ level?: unknown; message?: unknown }> } | null;
  } | null;
  const structured = response?.structured;
  if (structured && typeof structured === 'object') {
    const logs = (Array.isArray(structured.logs) ? structured.logs : [])
      .filter((log) => typeof log?.message === 'string')
      .map((log) => ({ level: typeof log.level === 'string' ? log.level : 'info', message: log.message as string }));
    const value = structured.value === undefined ? 'null' : typeof structured.value === 'string' ? structured.value : JSON.stringify(structured.value);
    return { ok: isToolSuccess(data) && structured.success !== false, value, logs };
  }
  const texts = (response?.content ?? []).filter((c) => c?.type === 'text' && typeof c.text === 'string').map((c) => c.text!);
  return {
    ok: isToolSuccess(data),
    value: texts.length > 0 ? texts.join('\n') : data === undefined ? '' : JSON.stringify(data),
    logs: [],
  };
}
