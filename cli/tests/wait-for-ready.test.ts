import { describe, it, expect } from 'vitest';
import { waitForReady } from '../src/lib/wait-for-ready.js';
import { fakeResponse } from './helpers.js';

describe('waitForReady', () => {
  it('succeeds once the probe returns 2xx', async () => {
    let calls = 0;
    const fetchImpl = (async () => {
      calls += 1;
      if (calls < 3) {
        const err = new Error('refused');
        (err as Error & { cause?: unknown }).cause = { code: 'ECONNREFUSED' };
        throw err;
      }
      return fakeResponse({ ok: true, status: 200, body: '{"status":"success","structured":{"result":"pong"}}' });
    }) as unknown as typeof fetch;

    let clock = 0;
    const r = await waitForReady({
      url: 'http://localhost:5220',
      timeoutMs: 100000,
      intervalMs: 1000,
      fetchImpl,
      nowImpl: () => clock,
      sleepImpl: async (ms) => {
        clock += ms;
      },
    });
    expect(r.kind).toBe('success');
    if (r.kind === 'success') expect(r.attempts).toBe(3);
  });

  it('fails on timeout with the last reason', async () => {
    const fetchImpl = (async () => {
      const err = new Error('refused');
      (err as Error & { cause?: unknown }).cause = { code: 'ECONNREFUSED' };
      throw err;
    }) as unknown as typeof fetch;

    let clock = 0;
    const r = await waitForReady({
      url: 'http://localhost:5220',
      timeoutMs: 5000,
      intervalMs: 1000,
      fetchImpl,
      nowImpl: () => clock,
      sleepImpl: async (ms) => {
        clock += ms;
      },
    });
    expect(r.kind).toBe('failure');
    if (r.kind === 'failure') {
      expect(r.lastReason).toBe('connection refused');
      expect(r.attempts).toBeGreaterThan(0);
    }
  });

  it.each([
    [401, '', 'sign-in-refused', 'refused the sign-in'],
    [403, '', 'sign-in-refused', 'refused the sign-in'],
    [503, '{"error":"No engine plugin is connected."}', 'no-editor', 'no Unreal Editor is connected'],
    [200, '<html></html>', 'server-error', 'without a ping answer'],
  ])('HTTP %i %s is never ready; the timeout says why', async (status, body, state, text) => {
    let clock = 0;
    const r = await waitForReady({
      url: 'http://localhost:5220',
      timeoutMs: 3000,
      intervalMs: 1000,
      fetchImpl: (async () => fakeResponse({ ok: status === 200, status, body })) as unknown as typeof fetch,
      nowImpl: () => clock,
      sleepImpl: async (ms) => void (clock += ms),
    });
    if (r.kind !== 'failure') throw new Error('expected a failure');
    expect(r.server).toMatchObject({ reachable: true, state });
    expect(r.error.message).toContain(text);
  });

  it('an unusable token fails at once: waiting does not help', async () => {
    const r = await waitForReady({ url: 'http://localhost:5220', token: 'SECRET\nline' });
    expect(r).toMatchObject({ kind: 'failure', invalidInput: true, attempts: 0, lastReason: expect.stringContaining('the token contains') });
  });

  /** A server that never answers: the call ends only when the probe's own deadline aborts it. */
  const stalled = (init: RequestInit): Promise<Response> => new Promise((_resolve, reject) => {
    init.signal!.addEventListener('abort', () => reject(Object.assign(new Error('aborted'), { name: 'AbortError' })));
  });

  it('a stalled server does not hold the wait past its timeout', async () => {
    const started = Date.now();
    const r = await waitForReady({
      url: 'http://localhost:5220', timeoutMs: 300, fetchImpl: ((_url: string, init: RequestInit) => stalled(init)) as unknown as typeof fetch,
    });
    expect(Date.now() - started).toBeLessThan(2000);
    expect(r).toMatchObject({ kind: 'failure', lastReason: 'timed out', server: { state: 'unreachable' } });
  });

  it('a last probe cut short by the deadline keeps the earlier reason', async () => {
    let calls = 0;
    const r = await waitForReady({
      url: 'http://localhost:5220', timeoutMs: 400, intervalMs: 100,
      fetchImpl: ((_url: string, init: RequestInit) => ++calls === 1
        ? Promise.resolve(fakeResponse({ ok: false, status: 503, body: '{"error":"No engine plugin is connected."}' }))
        : stalled(init)) as unknown as typeof fetch,
    });
    expect(calls).toBe(2);
    expect(r).toMatchObject({ kind: 'failure', lastReason: 'HTTP 503', server: { state: 'no-editor' } });
  });
});
