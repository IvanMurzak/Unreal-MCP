// HTTP readiness probe against a project's local MCP server. Used by
// `status`, `wait-for-ready` and `setup-skills`. The `ping` tool echoes back: its answer means the server and the
// plugin behind it are up. Any other answer says what is missing (`McpServerState`), and `describeServer` puts that
// and the advice in words.

// `ping` is a SYSTEM tool (docs/ARCHITECTURE.md §2.4, owner ruling 2026-07-25):
// it is host plumbing this CLI drives, not a capability an AI agent should see
// in `tools/list`, so it lives at `/api/system-tools/ping` and NO LONGER
// resolves at `/api/tools/ping`.
//
// The legacy endpoint is kept as a FALLBACK, not as the primary: a CLI is
// routinely newer than the plugin a given project has installed, and against a
// pre-§2.4 plugin `ping` is still a standard tool. Probing system-first and
// falling back when it does not answer the ping means both plugin generations
// report reachable, and neither costs a round trip in the steady state. (This mirrors the D17-style
// feature-detect the desktop app uses for the same transition.)

import { asError } from './error.js';
import { classifyHttpFailure, networkFailureReason, serverErrorText, type NetworkFailureReason } from '@baizor/gamedev-cli-core';
import * as path from 'path';
import { DEFAULT_CLOUD_AS_ROOT, type CloudSignIn } from './cloud-sign-in.js';
import type { ResolvedConnection } from './config.js';
import { fetchWithTimeout } from './http.js';
import { LEGAL_REFUSAL, isLegalRefusal } from './legal-refusal.js';
import { SIGN_IN_READ_TIMEOUT_MESSAGE } from './sign-in-store.js';
import { isAbsoluteLoopbackHost } from './port.js';
import type { McpServerErrorCode, McpServerState, McpServerStatus } from '../lib/types.js';

/** The system-tools route `ping` lives on since §2.4. Tried first. */
export const PING_ENDPOINT = '/api/system-tools/ping';

/** The pre-§2.4 standard-tool route. Tried only when {@link PING_ENDPOINT} answers without a ping result. */
export const LEGACY_PING_ENDPOINT = '/api/tools/ping';

export interface ProbeSuccess {
  ok: true;
  baseUrl: string;
  httpStatus: number;
  data: unknown;
}

export interface ProbeFailure {
  ok: false;
  baseUrl: string;
  /** Every state but `unreachable` means the server answered. */
  state: Exclude<McpServerState, 'ready'>;
  /** Short cause: `HTTP 503`, `connection refused`, `timed out`. */
  reason: string;
  /** The status of the server's answer (absent when `unreachable`). */
  httpStatus?: number;
  /** The server's own error text, when it sent one. */
  serverText?: string;
}

export type ProbeResult = ProbeSuccess | ProbeFailure;

export interface ProbeOptions {
  token?: string;
  /** For the whole probe, both routes together. Default {@link DEFAULT_PROBE_TIMEOUT_MS}. */
  timeoutMs?: number;
  /** Injectable fetch (defaults to global `fetch`). */
  fetchImpl?: typeof fetch;
}

export const DEFAULT_PROBE_TIMEOUT_MS = 5000;

const TIMED_OUT = 'timed out';

/** The answer (or its body) did not come within the probe's time. */
export function probeTimedOut(failure: ProbeFailure): boolean {
  return failure.reason.endsWith(TIMED_OUT);
}

/**
 * Why HTTP cannot carry `token`, else `undefined`. Callers check it before {@link probePing}: no server is asked with
 * such a token, waiting does not help, and `fetch` would quote the token in its error.
 */
export function tokenProblem(token: string | undefined): string | undefined {
  try {
    new Headers({ Authorization: `Bearer ${token ?? ''}` });
    return undefined;
  } catch {
    return 'the token contains a line break or another character that is not allowed in an HTTP header';
  }
}

/**
 * POST `{}` to the server's `ping` endpoint — the system-tools route first, the
 * legacy standard-tool route as a fallback for a pre-§2.4 plugin. Never throws:
 * every failure mode (connection refused, timeout, non-2xx, malformed body) is
 * folded into a `{ ok: false }` result with its state and a human-readable reason.
 *
 * Only a server that answered, but not the ping, is asked on the other route. A pre-§2.4 plugin's server answers the
 * system route with a tool error (404 / 500 `not found` / `null result`). It says `no engine plugin is connected` only
 * when no plugin is connected at all, and both routes share one sign-in check, so for `no-editor` and
 * `sign-in-refused` (and new Terms to accept) the legacy route cannot do better. A server that cannot be reached, or
 * stalls, is not asked twice.
 */
export async function probePing(baseUrl: string, opts: ProbeOptions = {}): Promise<ProbeResult> {
  const timeoutMs = typeof opts.timeoutMs === 'number' && opts.timeoutMs > 0 ? opts.timeoutMs : DEFAULT_PROBE_TIMEOUT_MS;
  const deadline = Date.now() + timeoutMs;
  const primary = await probeEndpoint(baseUrl, PING_ENDPOINT, opts, timeoutMs);
  if (primary.ok || primary.state !== 'server-error' || probeTimedOut(primary)) return primary;

  const remainingMs = deadline - Date.now();
  if (remainingMs <= 0) return primary;
  const fallback = await probeEndpoint(baseUrl, LEGACY_PING_ENDPOINT, opts, remainingMs);
  // Surface the SYSTEM route's failure when neither answered: it is the route
  // this CLI expects, so its status is the actionable one.
  return fallback.ok ? fallback : primary;
}

/**
 * {@link ask} the server, and once more with a renewed sign-in when it refuses (401) the machine's ai-game.dev one. The
 * new token stays in `conn`. A token the user set is never renewed.
 */
export async function askWithRenewal<T extends { httpStatus?: number }>(
  conn: ResolvedConnection,
  signIn: CloudSignIn,
  ask: (token: string | undefined, renewed: boolean) => Promise<T>,
): Promise<T> {
  const answer = await ask(conn.token, false);
  if (!conn.signIn || answer.httpStatus !== 401) return answer;
  // No token: the store was busy when it was read.
  const token = await (conn.token === undefined ? signIn.read(conn.url) : signIn.renew(conn.url));
  if (token === undefined) {
    conn.signInReadTimedOut = signIn.readTimedOut;
    return answer;
  }
  conn.token = token;
  return ask(token, true);
}

async function probeEndpoint(baseUrl: string, route: string, opts: ProbeOptions, timeoutMs: number): Promise<ProbeResult> {
  const endpoint = `${baseUrl}${route}`;
  const fetchImpl = opts.fetchImpl ?? globalThis.fetch;

  const headers: Record<string, string> = { 'Content-Type': 'application/json' };
  if (opts.token) headers['Authorization'] = `Bearer ${opts.token}`;

  let httpStatus: number | undefined;
  try {
    // The body is read inside the deadline: a server that stalls after the headers times out instead of hanging.
    const { response, text } = await fetchWithTimeout(
      fetchImpl,
      endpoint,
      { method: 'POST', headers, body: '{}' },
      { timeoutMs },
      async (r) => {
        httpStatus = r.status;
        return { response: r, text: await r.text() };
      },
    );
    const data = parseJsonOrText(text);
    if (!response.ok) return httpFailure(baseUrl, response.status, data);
    // Another web server on this URL also answers 200: only the tool's own answer means an editor. Every server version
    // sends `status: "success"` with it, on both routes.
    if ((data as { status?: unknown } | null)?.status === 'success') {
      return { ok: true, baseUrl, httpStatus: response.status, data };
    }
    return { ok: false, baseUrl, state: 'server-error', reason: `HTTP ${response.status} without a ping answer`, httpStatus: response.status };
  } catch (err) {
    const reason = classifyError(err);
    // The headers came, the body did not: the server did answer.
    if (httpStatus !== undefined) return { ok: false, baseUrl, state: 'server-error', reason: `HTTP ${httpStatus}, ${reason}`, httpStatus };
    return { ok: false, baseUrl, state: 'unreachable', reason };
  }
}

function parseJsonOrText(text: string): unknown {
  try {
    return JSON.parse(text);
  } catch {
    return text;
  }
}

function httpFailure(baseUrl: string, httpStatus: number, data: unknown): ProbeFailure {
  const serverText = serverErrorText(data);
  // By the server's text, not the status: a proxy or an overloaded server also answers 503. The shared contract knows
  // the texts of every server version; it calls each 502 UNREACHABLE too, so the text is classified as a 503.
  const noEditor = httpStatus !== 422 && classifyHttpFailure(503, serverText).code === 'UNREACHABLE';
  const state = noEditor ? 'no-editor'
    : httpStatus === 401 || httpStatus === 403 ? 'sign-in-refused'
    : isLegalRefusal(httpStatus, serverText) ? 'legal-acceptance-required'
    : 'server-error';
  return { ok: false, baseUrl, state, reason: `HTTP ${httpStatus}`, httpStatus, ...(serverText ? { serverText } : {}) };
}

/** Human-readable text for each shared network-failure category. */
const NETWORK_CATEGORY_TEXT: Record<NetworkFailureReason | 'timeout', string> = {
  'connection-refused': 'connection refused',
  'connection-reset': 'connection reset',
  'network-error': 'host not found or unreachable',
  timeout: TIMED_OUT,
};

function classifyError(err: unknown): string {
  if (err instanceof Error && err.name === 'AbortError') return TIMED_OUT;
  const category = networkFailureReason(err);
  if (category) return NETWORK_CATEGORY_TEXT[category];
  return asError(err).message;
}

const CODE_OF: Record<ProbeFailure['state'], McpServerErrorCode> = {
  'no-editor': 'NO_EDITOR_CONNECTED',
  'sign-in-refused': 'NOT_AUTHENTICATED',
  'legal-acceptance-required': LEGAL_REFUSAL.code,
  'server-error': 'SERVER_ERROR',
  unreachable: 'UNREACHABLE',
};

/** The connection that was asked: it decides how the user signs in or starts the server. */
type AskedConnection = Pick<ResolvedConnection, 'url' | 'source' | 'cloud' | 'savedToken' | 'withheld' | 'signInReadTimedOut'> & { projectDir?: string };

/** The probe's result as the public `server` object, with what to do about a failure. */
export function describeServer(result: ProbeResult, conn: AskedConnection): McpServerStatus {
  if (result.ok) return { url: conn.url, reachable: true, state: 'ready' };
  return {
    url: conn.url,
    reachable: result.state !== 'unreachable',
    state: result.state,
    reason: result.reason,
    ...(result.httpStatus !== undefined ? { httpStatus: result.httpStatus } : {}),
    code: CODE_OF[result.state],
    message: failureMessage(result, conn),
  };
}

/** The state in a few words, for a status line. */
export function serverStateText({ state, reason }: Pick<McpServerStatus, 'state' | 'reason'>): string {
  switch (state) {
    case 'ready':
      return 'ready';
    case 'no-editor':
      return 'running, no Unreal Editor connected';
    case 'sign-in-refused':
      return `running, sign-in refused (${reason})`;
    case 'legal-acceptance-required':
      return `running, new Terms to accept (${reason})`;
    case 'server-error':
      return `answered with an error (${reason})`;
    case 'unreachable':
      return `not reachable (${reason})`;
  }
}

/** The server's text as part of a one-line message; an HTML error page or a long body is left out. */
function quotedServerText(text: string | undefined): string {
  if (!text || text.startsWith('<') || text.length > 300) return '';
  return `: ${text.replace(/\s+/g, ' ')}`;
}

function failureMessage(failure: ProbeFailure, conn: AskedConnection): string {
  const { url } = conn;
  const { reason, httpStatus = 0 } = failure;
  const project = projectArgument(conn.projectDir);
  const answer = `${reason}${quotedServerText(failure.serverText)}`;
  switch (failure.state) {
    case 'no-editor':
      return `The MCP server at ${url} is running, but no Unreal Editor is connected to it. Open the project in Unreal; if it is `
        + 'already open, check in the AI Game Developer window (Tools menu) that it is connected to this server. No such window? '
        + `Install the plugin with \`unreal-mcp-cli install-plugin${project}\`.`;
    case 'sign-in-refused':
      return `The MCP server at ${url} is running, but it refused the sign-in (${answer}). `
        + signInAdvice(conn);
    case 'legal-acceptance-required':
      // The server's whole text: it has the link.
      return failure.serverText ?? reason;
    case 'server-error':
      return `The server at ${url} answered with an error (${answer}). `
        + (httpStatus >= 500 || httpStatus === 408 || httpStatus === 429 || probeTimedOut(failure)
          ? 'It may be busy or restarting: try again in a minute.'
          : `Check that this is the URL of the MCP server and that the plugin is up to date (\`unreal-mcp-cli update${project}\`).`);
    case 'unreachable':
      if (reason === TIMED_OUT) {
        return `The MCP server at ${url} did not answer in time. It or the editor may be busy or starting: try again in a minute.`;
      }
      return `The MCP server at ${url} is not reachable (${reason}). `
        + (isAbsoluteLoopbackHost(url)
          ? `Run \`unreal-mcp-cli open --headless${project}${conn.source === 'override' ? ` --url ${url}` : ''}\`: it opens the project and starts this server. `
            + 'Or open the project in Unreal and press Start under MCP server in the AI Game Developer window (Tools menu, Custom mode).'
          : 'Check the URL and your network connection.');
  }
}

/** What to do when the server refused the token, or the lack of one. */
export function signInAdvice({ url, cloud, savedToken, withheld, signInReadTimedOut }: Pick<AskedConnection, 'url' | 'cloud' | 'savedToken' | 'withheld' | 'signInReadTimedOut'>): string {
  const left = withheld ? `The token in ${withheld.from} is for ${withheld.server}, so it was not sent here. ` : '';
  if (signInReadTimedOut) return left + SIGN_IN_READ_TIMEOUT_MESSAGE;
  if (cloud) {
    return left + (savedToken
      ? 'Click Authorize in the editor\'s AI Game Developer window (Tools menu): this project uses the sign-in saved there, '
        + 'which `unreal-mcp-cli login` does not replace.'
      : `Run \`${loginCommand(url)}\`, or click Authorize in the editor's AI Game Developer window. If you set a token yourself `
        + '(--token, UNREAL_MCP_TOKEN or the project\'s .env), check it.');
  }
  return `${left}Pass a valid token of this server: \`--url ${url} --token <token>\` `
    + '(the `unreal-mcp-cli login` sign-in is used only for a project in Cloud mode, without --url).';
}

/** The project as an argument of a suggested command, when that command would not find it in the current folder. */
function projectArgument(projectDir: string | undefined): string {
  return projectDir === undefined || path.resolve(projectDir) === process.cwd() ? '' : ` "${path.resolve(projectDir)}"`;
}

/** The address `login` signs in to, of a Cloud connection's URL. */
export function cloudRoot(cloudUrl: string): string {
  return cloudUrl.replace(/\/mcp$/i, '');
}

function loginCommand(cloudUrl: string): string {
  const root = cloudRoot(cloudUrl);
  return `unreal-mcp-cli login${root === DEFAULT_CLOUD_AS_ROOT ? '' : ` --base-url ${root}`}`;
}
