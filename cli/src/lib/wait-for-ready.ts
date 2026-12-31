// `wait-for-ready` — poll the project's MCP server `ping` endpoint until the
// editor answers it or the overall timeout elapses. Clock + sleep + fetch are
// injectable so the loop is fully unit-testable without real time or
// sockets. Library-safe.

import { resolveConnection, type ResolvedConnection } from '../utils/config.js';
import { CloudSignIn } from '../utils/cloud-sign-in.js';
import { SIGN_IN_READ_TIMEOUT_MESSAGE } from '../utils/sign-in-store.js';
import { askWithRenewal, describeServer, probePing, probeTimedOut, serverStateText, tokenProblem } from '../utils/probe.js';
import { asError } from '../utils/error.js';
import { emitProgress } from './progress.js';
import { listProcesses } from './close.js';
import { cachedZenHolder, editorsWritingProjectLog, zenPortConflictOfProject } from './editor-zen.js';
import { readUProject } from '../utils/project.js';
import type { McpServerStatus, WaitForReadyOptions, WaitForReadyResult } from './types.js';

const DEFAULT_TIMEOUT_MS = 120_000;
const DEFAULT_INTERVAL_MS = 2_000;
const DEFAULT_PROBE_TIMEOUT_MS = 4_000;

/** The least a probe gets after a renewal of the sign-in that was sent in time but took longer than the timeout. */
const AFTER_RENEWAL_MS = 1_000;

const realSleep = (ms: number): Promise<void> => new Promise((r) => setTimeout(r, ms));

export async function waitForReady(opts: WaitForReadyOptions = {}): Promise<WaitForReadyResult> {
  const now = opts.nowImpl ?? Date.now;
  const sleep = opts.sleepImpl ?? realSleep;
  const timeoutMs = positive(opts.timeoutMs, DEFAULT_TIMEOUT_MS);
  const intervalMs = positive(opts.intervalMs, DEFAULT_INTERVAL_MS);
  const probeTimeoutMs = positive(opts.probeTimeoutMs, DEFAULT_PROBE_TIMEOUT_MS);

  // The timeout covers reading and renewing the sign-in too.
  const start = now();
  const deadline = start + timeoutMs;
  const signIn = new CloudSignIn(opts.machineAuth, () => deadline - now(), () => probeTimeoutMs);

  let conn: ResolvedConnection;
  try {
    conn = await resolveConnection({ projectDir: opts.projectDir, url: opts.url, token: opts.token }, signIn);
  } catch (err) {
    const error = asError(err);
    return { kind: 'failure', success: false, url: '', elapsedMs: 0, attempts: 0, lastReason: error.message, error };
  }
  const { url } = conn;
  const badToken = tokenProblem(conn.token);
  if (badToken) return { kind: 'failure', success: false, url, elapsedMs: 0, attempts: 0, lastReason: badToken, error: new Error(badToken), invalidInput: true };
  // Without the token the server refuses every probe.
  if (conn.signInReadTimedOut) {
    return { kind: 'failure', success: false, url, elapsedMs: now() - start, attempts: 0, lastReason: SIGN_IN_READ_TIMEOUT_MESSAGE, error: new Error(SIGN_IN_READ_TIMEOUT_MESSAGE) };
  }

  // A project's editor that cannot start its Zen server never answers: say why instead of waiting out the timeout.
  const project = opts.projectDir ? readUProject(opts.projectDir) : null;
  // The process list (a PowerShell spawn on Windows) is read only when the log shows a conflict, at most every 10 s.
  let listed: { at: number; editors: ReturnType<typeof editorsWritingProjectLog> } | undefined;
  const listEditors = (p: NonNullable<typeof project>) => {
    if (listed === undefined || now() - listed.at >= 10_000) {
      listed = { at: now(), editors: editorsWritingProjectLog((opts.listProcessesImpl ?? listProcesses)(), p) };
    }
    return listed.editors;
  };
  const holder = cachedZenHolder(opts.zenHolderImpl);
  const zenConflict = () =>
    project ? zenPortConflictOfProject(project, { readTail: opts.readLogTail, holder, listEditors: () => listEditors(project) }) : undefined;
  // An editor launched just before the wait still shows the previous run's log until it opens its own: a conflict
  // counts once two probes in a row (one interval apart) read it.
  let zenSeen = false;

  let attempts = 0;
  let lastReason = 'no attempts made';
  let server: McpServerStatus | undefined;

  emitProgress(opts.onProgress, { phase: 'start', message: `Waiting for ${url} to become ready` });

  while (attempts === 0 || now() < deadline) {
    attempts += 1;
    let remainingMs = deadline - now();
    // Reading the sign-in renewed it for longer than the timeout.
    if (remainingMs <= 0) remainingMs = AFTER_RENEWAL_MS;
    const probe = await askWithRenewal(conn, signIn, (token, renewed) => {
      if (renewed) remainingMs = Math.max(deadline - now(), AFTER_RENEWAL_MS);
      return probePing(url, { token, timeoutMs: Math.min(probeTimeoutMs, remainingMs), fetchImpl: opts.fetchImpl });
    });
    if (probe.ok) {
      const elapsedMs = now() - start;
      emitProgress(opts.onProgress, { phase: 'done', message: `Ready after ${elapsedMs}ms (${attempts} attempt(s))` });
      return { kind: 'success', success: true, url, elapsedMs, attempts };
    }
    // A last probe cut short by the deadline says nothing new: keep what the server answered before.
    if (server === undefined || remainingMs >= probeTimeoutMs || !probeTimedOut(probe)) {
      lastReason = probe.reason;
      server = describeServer(probe, { ...conn, projectDir: opts.projectDir });
    }
    if (probe.state === 'legal-acceptance-required') { // Waiting does not lift it.
      return { kind: 'failure', success: false, url, elapsedMs: now() - start, attempts, lastReason, error: new Error(server.message), server };
    }
    const zenPortConflict = zenConflict();
    const zenConfirmed = zenPortConflict !== undefined && zenSeen;
    zenSeen = zenPortConflict !== undefined;
    if (zenPortConflict && zenConfirmed) {
      const elapsedMs = now() - start;
      return { kind: 'failure', success: false, url, elapsedMs, attempts, lastReason: zenPortConflict.message, error: new Error(zenPortConflict.message), server, zenPortConflict };
    }
    emitProgress(opts.onProgress, { phase: 'info', message: `Not ready (MCP server: ${serverStateText(server)}) — retrying` });

    const remaining = deadline - now();
    if (remaining <= 0) break;
    await sleep(Math.min(intervalMs, remaining));
  }

  const elapsedMs = now() - start;
  return {
    kind: 'failure',
    success: false,
    url,
    elapsedMs,
    attempts,
    lastReason,
    error: new Error(`Timed out after ${elapsedMs}ms waiting for ${url} (last: ${lastReason}).${server?.message ? ` ${server.message}` : ''}`),
    ...(server ? { server } : {}),
  };
}

function positive(v: number | undefined, fallback: number): number {
  return typeof v === 'number' && v > 0 ? v : fallback;
}
