import { createServer, type Server } from 'node:http';
import type { AddressInfo } from 'node:net';
import * as path from 'node:path';
import { afterAll, beforeAll, describe, expect, it } from 'vitest';

import {
  LEGACY_PING_ENDPOINT,
  PING_ENDPOINT,
  describeServer,
  probePing,
  tokenProblem,
  type ProbeFailure,
} from '../src/utils/probe.js';

function response(status: number, body = '{}'): Response {
  return {
    ok: status >= 200 && status < 300,
    status,
    text: async () => body,
  } as unknown as Response;
}

/** Records every URL the probe asks for, answering each from `answers` (default: 404). */
function recordingFetch(answers: Record<string, Response>) {
  const calls: string[] = [];
  const impl = (async (url: string) => {
    calls.push(url);
    return answers[url] ?? response(404);
  }) as unknown as typeof fetch;
  return { calls, impl };
}

describe('probePing endpoint routing (§2.4 system-tool surface)', () => {
  const base = 'http://localhost:5220';

  it('exposes the system-tools route as the primary endpoint', () => {
    // `ping` became a SYSTEM tool (owner ruling 2026-07-25); this constant is what
    // moved, and a regression here means the CLI probes a route that no longer resolves.
    expect(PING_ENDPOINT).toBe('/api/system-tools/ping');
    expect(LEGACY_PING_ENDPOINT).toBe('/api/tools/ping');
  });

  it('probes the system-tools route first and stops there on success', async () => {
    const { calls, impl } = recordingFetch({
      [`${base}${PING_ENDPOINT}`]: response(200, '{"status":"success","structured":{"result":"pong"}}'),
    });

    const result = await probePing(base, { fetchImpl: impl });

    expect(result.ok).toBe(true);
    expect(calls).toEqual([`${base}${PING_ENDPOINT}`]);
  });

  it('falls back to the legacy route for a pre-§2.4 plugin', async () => {
    // A newer CLI against an older plugin: `ping` is still a standard tool there.
    const { calls, impl } = recordingFetch({
      [`${base}${PING_ENDPOINT}`]: response(500),
      [`${base}${LEGACY_PING_ENDPOINT}`]: response(200, '{"status":"success","structured":{"result":"pong"}}'),
    });

    const result = await probePing(base, { fetchImpl: impl });

    expect(result.ok).toBe(true);
    expect(calls).toEqual([`${base}${PING_ENDPOINT}`, `${base}${LEGACY_PING_ENDPOINT}`]);
  });

  it('reports the system route status when neither route answers', async () => {
    const { calls, impl } = recordingFetch({
      [`${base}${PING_ENDPOINT}`]: response(503),
      [`${base}${LEGACY_PING_ENDPOINT}`]: response(404),
    });

    const result = await probePing(base, { fetchImpl: impl });

    expect(result.ok).toBe(false);
    expect(result.ok === false && result.reason).toBe('HTTP 503');
    expect(calls).toHaveLength(2);
  });

  it('does not retry the fallback when the server is unreachable', async () => {
    // A refused connection is the server being down, not a route mismatch — a second
    // identical round trip would only double the wait for the same answer.
    const calls: string[] = [];
    const impl = (async (url: string) => {
      calls.push(url);
      const err = new Error('connect ECONNREFUSED') as NodeJS.ErrnoException;
      err.code = 'ECONNREFUSED';
      throw err;
    }) as unknown as typeof fetch;

    const result = await probePing(base, { fetchImpl: impl });

    expect(result.ok).toBe(false);
    expect(calls).toEqual([`${base}${PING_ENDPOINT}`]);
  });

  it('sends the bearer token and a JSON body on the probed route', async () => {
    let seen: RequestInit | undefined;
    const impl = (async (_url: string, init: RequestInit) => {
      seen = init;
      return response(200, '{"status":"success","structured":{"result":"pong"}}');
    }) as unknown as typeof fetch;

    await probePing(base, { token: 'abc123', fetchImpl: impl });

    const headers = seen?.headers as Record<string, string>;
    expect(headers['Authorization']).toBe('Bearer abc123');
    expect(headers['Content-Type']).toBe('application/json');
    expect(seen?.method).toBe('POST');
    expect(seen?.body).toBe('{}');
  });
});

const NO_EDITOR = 'No engine plugin is connected to this session, so the request was not sent. Open the project in its engine editor.';
const json = (error: string): string => JSON.stringify({ error });

describe('probePing: what the answer means', () => {
  const base = 'http://localhost:5220';
  const LOCAL = { url: base, source: 'deterministic-port' } as const;

  /** Both routes answer the same. */
  async function probe(status: number, body: string) {
    const { calls, impl } = recordingFetch({
      [`${base}${PING_ENDPOINT}`]: response(status, body),
      [`${base}${LEGACY_PING_ENDPOINT}`]: response(status, body),
    });
    return { result: await probePing(base, { fetchImpl: impl }), calls };
  }
  async function failure(status: number, body: string): Promise<ProbeFailure> {
    const { result } = await probe(status, body);
    if (result.ok) throw new Error('expected a failure');
    return result;
  }
  const unreachable = (reason: string): ProbeFailure => ({ ok: false, baseUrl: base, state: 'unreachable', reason });

  it.each([
    [503, json(NO_EDITOR)],
    [503, json('No game engine is connected for your account. To set up: call enroll_engine_plugin.')],
    [503, json('The engine for this project is not connected — open the project in your editor.')],
    [500, json('No connected clients')],
  ])('HTTP %i %s: no editor, and the legacy route is not asked', async (status, body) => {
    const { result, calls } = await probe(status, body);
    expect(result).toMatchObject({ ok: false, state: 'no-editor', reason: `HTTP ${status}`, httpStatus: status });
    expect(calls).toHaveLength(1);
  });

  it.each([401, 403])('HTTP %i: sign-in refused, and the legacy route is not asked', async (status) => {
    const { result, calls } = await probe(status, '');
    expect(result).toMatchObject({ ok: false, state: 'sign-in-refused', httpStatus: status });
    expect(calls).toHaveLength(1);
  });

  it.each([
    ['an empty body', 503, ''],
    ['a proxy page', 503, '<html><body>No engine plugin is connected</body></html>'],
    ['a reconnecting plugin', 503, json('The engine plugin is reconnecting or offline, so the request was not sent.')],
    ['a bad gateway', 502, 'Bad Gateway'],
    ['another web server', 404, 'Not Found'],
  ])('%s is a server error, not a missing editor', async (_name, status, body) => {
    expect(await failure(status, body)).toMatchObject({ state: 'server-error', reason: `HTTP ${status}` });
  });

  it.each([['a web page', '<html></html>'], ['an empty body', ''], ['an error status', '{"status":"error"}'],
    ['another JSON service', '{"ok":true}'], ['a JSON error', '{"error":"x"}'], ['null', 'null']])(
    'HTTP 200 with %s is not a connected editor', async (_name, body) => {
      expect(await failure(200, body)).toMatchObject({ state: 'server-error', reason: 'HTTP 200 without a ping answer', httpStatus: 200 });
    });

  // What the servers of a pre-§2.4 plugin answer on the system route: the plugin is connected, its `ping` is a standard tool.
  it.each([
    [404, json("System tool 'ping' not found.")],
    [500, json("Invoke 'ping' returned null result.")],
  ])('an old plugin (system route HTTP %i) still passes through the legacy route', async (status, body) => {
    const { impl } = recordingFetch({
      [`${base}${PING_ENDPOINT}`]: response(status, body),
      [`${base}${LEGACY_PING_ENDPOINT}`]: response(200, '{"status":"success","structured":{"result":"pong"}}'),
    });
    expect((await probePing(base, { fetchImpl: impl })).ok).toBe(true);
  });

  it('a token HTTP cannot carry is named without printing it', () => {
    expect(tokenProblem('SECRET\nline')).toContain('the token contains');
    expect(tokenProblem('SECRET\nline')).not.toContain('SECRET');
    expect(tokenProblem('abc123')).toBeUndefined();
    expect(tokenProblem(undefined)).toBeUndefined();
  });

  it('server data: reachable is true whenever the server answered', async () => {
    expect(describeServer(await failure(503, json(NO_EDITOR)), LOCAL)).toEqual({
      url: base, reachable: true, state: 'no-editor', reason: 'HTTP 503', httpStatus: 503, code: 'NO_EDITOR_CONNECTED',
      message: expect.stringContaining('is running, but no Unreal Editor is connected'),
    });
    expect(describeServer(unreachable('connection refused'), LOCAL)).toEqual({
      url: base, reachable: false, state: 'unreachable', reason: 'connection refused', code: 'UNREACHABLE',
      message: expect.stringContaining('is not reachable (connection refused). Run `unreal-mcp-cli open --headless`'),
    });
    expect(describeServer((await probe(200, '{"status":"success"}')).result, LOCAL)).toEqual({ url: base, reachable: true, state: 'ready' });
  });

  it('a refused sign-in: login only in Cloud mode', async () => {
    const refused = await failure(401, json('invalid_token'));
    const cloud = describeServer(refused, { url: 'https://ai-game.dev/mcp', source: 'plugin-config', cloud: true });
    expect(cloud.code).toBe('NOT_AUTHENTICATED');
    expect(cloud.message).toContain('(HTTP 401: invalid_token). Run `unreal-mcp-cli login`,');
    expect(describeServer(refused, { url: 'https://dev.example/mcp', source: 'plugin-config', cloud: true }).message)
      .toContain('`unreal-mcp-cli login --base-url https://dev.example`');
    // The token saved in the plugin config wins over the machine's sign-in: `login` would not help.
    const saved = describeServer(refused, { url: 'https://ai-game.dev/mcp', source: 'plugin-config', cloud: true, savedToken: true }).message;
    expect(saved).toContain('Click Authorize');
    expect(saved).not.toContain('Run `');
    expect(describeServer(refused, LOCAL).message).toContain('Pass a valid token of this server with --token');
  });

  it('a suggested command names a project that is not the current folder', () => {
    const open = (projectDir?: string) => describeServer(unreachable('connection refused'), { ...LOCAL, projectDir }).message;
    const other = path.resolve('My Game');
    expect(open(other)).toContain(`\`unreal-mcp-cli open --headless "${other}"\``);
    expect(open(process.cwd())).toContain('`unreal-mcp-cli open --headless`');
    expect(open()).toContain('`unreal-mcp-cli open --headless`');
  });

  it('the advice fits the failure', async () => {
    const message = (f: ProbeFailure, source: 'override' | 'deterministic-port' = 'deterministic-port', url: string = base) =>
      describeServer(f, { url, source }).message;
    expect(message(await failure(503, json('Reloading\r\nC++')))).toContain('(HTTP 503: Reloading C++). It may be busy');
    expect(message(await failure(503, '<html>x</html>'))).toContain('(HTTP 503). It may be busy');
    expect(message(await failure(404, ''))).toContain('Check that this is the URL');
    expect(message(unreachable('timed out'))).toContain('did not answer in time');
    expect(message(unreachable('connection refused'), 'override')).toContain(`open --headless --url ${base}\``);
    expect(message(unreachable('connection refused'), 'override', 'https://mcp.example')).toContain('Check the URL and your network');
  });
});

it('both routes share one time budget', async () => {
  const slow = createServer((req, res) => {
    // The system route answers an error after 300 ms; the legacy route never answers.
    if (req.url === PING_ENDPOINT) setTimeout(() => { res.writeHead(500); res.end(); }, 300);
  });
  await new Promise<void>((r) => slow.listen(0, '127.0.0.1', r));
  try {
    const started = Date.now();
    const url = `http://127.0.0.1:${(slow.address() as AddressInfo).port}`;
    expect(await probePing(url, { timeoutMs: 1000 })).toMatchObject({ state: 'server-error', reason: 'HTTP 500' });
    expect(Date.now() - started).toBeLessThan(1250);
  } finally {
    slow.closeAllConnections();
    await new Promise((r) => slow.close(r));
  }
});

describe('probePing: a body that never comes', () => {
  let server: Server;
  let asked = 0;
  beforeAll(async () => {
    server = createServer((_req, res) => {
      asked++;
      res.writeHead(503, { 'Content-Length': '10' });
      res.write('{');
    });
    await new Promise<void>((r) => server.listen(0, '127.0.0.1', r));
  });
  afterAll(async () => {
    server.closeAllConnections();
    await new Promise((r) => server.close(r));
  });

  it('the server answered; it is not asked twice', async () => {
    const url = `http://127.0.0.1:${(server.address() as AddressInfo).port}`;
    expect(await probePing(url, { timeoutMs: 500 })).toMatchObject({ state: 'server-error', reason: 'HTTP 503, timed out', httpStatus: 503 });
    expect(asked).toBe(1);
  });
});
