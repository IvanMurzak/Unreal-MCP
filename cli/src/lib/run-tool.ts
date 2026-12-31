// `run-tool` / `run-system-tool` — POST a tool invocation to a project's
// local MCP server over HTTP. URL/token resolution: explicit override ->
// process env -> project `.env` -> deterministic localhost port.
// A refused (401) ai-game.dev sign-in is renewed once and the call repeated: a refused call did not run.
// Library-safe: errors are returned, never thrown.

import { CloudSignIn } from '../utils/cloud-sign-in.js';
import { resolveConnection, type ResolvedConnection } from '../utils/config.js';
import { asError } from '../utils/error.js';
import { networkFailureReason } from '@baizor/gamedev-cli-core';
import { fetchWithTimeout } from '../utils/http.js';
import { CALLER_DEADLINE_ONLY } from '../utils/long-call.js';
import { askWithRenewal, signInAdvice, tokenProblem } from '../utils/probe.js';
import type {
  RunToolFailure,
  RunToolFailureReason,
  RunToolOptions,
  RunToolResult,
} from './types.js';

const DEFAULT_TIMEOUT_MS = 60_000;

/** The longest wait for the credential store's lock: longer than another process renews the sign-in (two requests of at most 15 s). */
const MAX_LOCK_WAIT_MS = 40_000;

export async function runTool(opts: RunToolOptions): Promise<RunToolResult> {
  return invokeTool('/api/tools', opts);
}

export async function runSystemTool(opts: RunToolOptions): Promise<RunToolResult> {
  return invokeTool('/api/system-tools', opts);
}

async function invokeTool(routePrefix: string, opts: RunToolOptions): Promise<RunToolResult> {
  const invalid = validateOptions(opts);
  if (invalid) return invalid;

  let conn: ResolvedConnection | undefined;
  // Waited for once: when the sign-in could not be read before the call, a refused call does not wait again.
  const signIn = new CloudSignIn(opts.machineAuth, () => timeoutOf(opts), () => (conn?.signIn && conn.token === undefined ? 0 : MAX_LOCK_WAIT_MS));
  try {
    conn = await resolveConnection({ projectDir: opts.projectDir, url: opts.url, token: opts.token }, signIn);
  } catch (err) {
    return makeFailure({
      endpoint: '',
      reason: 'invalid-input',
      message: asError(err).message,
      error: err instanceof Error ? err : undefined,
    });
  }

  const badToken = tokenProblem(conn.token);
  if (badToken) return makeFailure({ endpoint: '', reason: 'invalid-input', message: badToken });

  const body = serializeInput(opts.input);
  if ('error' in body) {
    return makeFailure({ endpoint: '', reason: 'invalid-input', message: body.error.message, error: body.error });
  }

  const endpoint = `${conn.url}${routePrefix}/${encodeURIComponent(opts.toolName)}`;
  const result = await askWithRenewal(conn, signIn, (token) => post(endpoint, token, body.json, opts));
  if (result.kind === 'success' || result.httpStatus !== 401) return result;
  const text = result.message.replace(/[.\s]+$/, '');
  return { ...result, ...(conn.signInReadTimedOut ? { signInReadTimedOut: true } : {}), message: `${text}. ${signInAdvice({ ...conn, withheld: conn.withheld ?? opts.withheld })}` };
}

function timeoutOf({ timeoutMs }: RunToolOptions): number {
  return typeof timeoutMs === 'number' && timeoutMs > 0 ? timeoutMs : DEFAULT_TIMEOUT_MS;
}

async function post(endpoint: string, token: string | undefined, json: string, opts: RunToolOptions): Promise<RunToolResult> {
  const fetchImpl = opts.fetchImpl ?? globalThis.fetch;
  const timeoutMs = timeoutOf(opts);

  // `timedOut` lets `classifyFetchError` tell OUR timeout's AbortError apart
  // from a caller-supplied `opts.signal` cancellation: `fetchWithTimeout`
  // invokes `onTimeout` only when its own deadline fires, never on an external
  // abort.
  let timedOut = false;

  const headers: Record<string, string> = { 'Content-Type': 'application/json' };
  if (token) headers['Authorization'] = `Bearer ${token}`;

  try {
    // The body is read inside the deadline: a server that sends the headers and then stalls is still cut off
    // (timeout or caller abort). A connection dropped mid-body throws and is classified as such, never read as an
    // empty answer.
    const { response, text } = await fetchWithTimeout(
      fetchImpl,
      endpoint,
      { method: 'POST', headers, body: json, ...CALLER_DEADLINE_ONLY },
      { timeoutMs, externalSignal: opts.signal, onTimeout: () => { timedOut = true; } },
      async (r) => ({ response: r, text: await r.text() }),
    );
    const data = parseJsonOrText(text);
    if (!response.ok) {
      return makeFailure({
        endpoint,
        reason: 'http-error',
        httpStatus: response.status,
        data,
        message: serverErrorText(data) ?? (response.statusText || `HTTP ${response.status}`),
      });
    }
    return { kind: 'success', success: true, endpoint, httpStatus: response.status, data };
  } catch (err) {
    return classifyFetchError(err, endpoint, timeoutMs, timedOut);
  }
}

/**
 * The server's own error text (`{"error": "[tool_timeout] ..."}`): the bracketed code says what happened
 * (`[plugin_reloading]`, `[invalid_params]`, ...), which the bare HTTP status text does not.
 */
function serverErrorText(data: unknown): string | undefined {
  if (data && typeof data === 'object' && !Array.isArray(data)) {
    const error = (data as Record<string, unknown>).error;
    if (typeof error === 'string' && error.trim().length > 0) return error;
  }
  return undefined;
}

function validateOptions(opts: RunToolOptions): RunToolFailure | null {
  if (!opts || typeof opts !== 'object') {
    return makeFailure({ endpoint: '', reason: 'invalid-input', message: 'options object is required.' });
  }
  if (typeof opts.toolName !== 'string' || opts.toolName.trim().length === 0) {
    return makeFailure({ endpoint: '', reason: 'invalid-input', message: 'toolName is required and must be a non-empty string.' });
  }
  const hasUrl = typeof opts.url === 'string' && opts.url.length > 0;
  const hasProjectDir = typeof opts.projectDir === 'string' && opts.projectDir.trim().length > 0;
  if (!hasUrl && !hasProjectDir) {
    return makeFailure({ endpoint: '', reason: 'invalid-input', message: 'Either projectDir or url must be provided.' });
  }
  return null;
}

function serializeInput(input: unknown): { json: string } | { error: Error } {
  if (input === undefined || input === null) return { json: '{}' };
  if (typeof input === 'string') {
    try {
      JSON.parse(input);
      return { json: input };
    } catch (err) {
      return { error: new Error(`input string is not valid JSON: ${asError(err).message}`) };
    }
  }
  if (typeof input !== 'object') {
    return { error: new Error('input must be a plain object, JSON string, undefined, or null.') };
  }
  try {
    return { json: JSON.stringify(input) };
  } catch (err) {
    return { error: new Error(`input could not be serialized to JSON: ${asError(err).message}`) };
  }
}

function parseJsonOrText(text: string): unknown {
  if (text.length === 0) return undefined;
  try {
    return JSON.parse(text);
  } catch {
    return text;
  }
}

function classifyFetchError(err: unknown, endpoint: string, timeoutMs: number, timedOut: boolean): RunToolFailure {
  if (err instanceof Error && err.name === 'AbortError') {
    // An AbortError from our own timer is a timeout; one from a caller-
    // supplied signal is a deliberate cancellation — don't conflate them.
    return timedOut
      ? makeFailure({ endpoint, reason: 'timeout', message: `Tool call timed out after ${timeoutMs}ms.`, error: err })
      : makeFailure({ endpoint, reason: 'aborted', message: 'Tool call was aborted by the caller.', error: err });
  }
  const error = asError(err);
  // The transport cause through the error's cause chain (shared with the other engine CLIs): a socket the server
  // closed before or during the answer is `connection-reset` (exit 7), not `unknown`.
  const reason: RunToolFailureReason = networkFailureReason(err) ?? 'unknown';
  return makeFailure({ endpoint, reason, message: error.message, error });
}

function makeFailure(fields: Omit<RunToolFailure, 'kind' | 'success'>): RunToolFailure {
  return { kind: 'failure', success: false, ...fields };
}
