// How the CLI renews the stored ai-game.dev sign-in, and what a signal does meanwhile (DEV-968, DEV-982).
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { MachineCredentialLock } from '@baizor/gamedev-cli-core';
import { runTool } from '../src/lib/run-tool.js';
import { CloudSignIn } from '../src/utils/cloud-sign-in.js';
import { waitForReady } from '../src/lib/wait-for-ready.js';
import { getStatus } from '../src/lib/status.js';
import { CLOUD, FRESH, GIVEN, REMOTE, STALE, World } from './token-servers.js';

let world: World;
beforeEach(async () => {
  world = await World.create();
  world.configure({ connectionMode: 'Cloud', cloudUrl: CLOUD });
});
afterEach(() => world.dispose());

const status = () => world.json('status');
const wait = (...args: string[]) => world.json('wait-for-ready', '--interval', '200', ...args);

describe('a refused sign-in is renewed once', () => {
  it.each([
    ['status', ['status'], 0],
    ['wait-for-ready', ['wait-for-ready', '--timeout', '8000'], 0],
    ['run-tool', ['run-tool', 'x'], 0],
    ['run-system-tool', ['run-system-tool', 'x'], 0],
    ['exec', ['exec', '1'], 0],
  ] as const)('%s', async (_name, args, exitCode) => {
    world.signIn();
    const result = await world.json(...args);
    expect(result.exitCode).toBe(exitCode);
    expect(result.envelope.success).toBe(true);
    if (args[0] === 'status') expect(result.envelope.data).toMatchObject({ reachable: true, server: { state: 'ready' } });
    expect(world.cloud.tokens).toEqual([STALE, FRESH]);
    expect(world.presented).toEqual(['refresh-1']);
    expect(world.store.read()?.refreshToken).toBe('refresh-2');
    expect(world.locked).toBe(false);
  }, 30_000);

  it('a server that refuses the new one too gets no second renewal', async () => {
    world.signIn();
    world.cloud.accepts = undefined;
    const waited = await wait('--timeout', '1500');
    expect(waited.exitCode).toBe(14);
    expect(waited.envelope.errors[0].message).toContain('unreal-mcp-cli login');
    expect(world.presented).toEqual(['refresh-1']);
  }, 30_000);

  it.each([
    ['--token', ['--token', GIVEN], {}],
    ['the environment token', [], { UNREAL_MCP_TOKEN: GIVEN }],
    ['--url', ['--url', CLOUD, '--token', GIVEN], {}],
  ])('a token of the user is never renewed: %s', async (_name, args, env) => {
    world.signIn();
    for (const command of [['status'], ['wait-for-ready', '--timeout', '400'], ['run-tool', 'x', '--no-start']]) await world.run([...command, ...args], env);
    expect(world.cloud.tokens).toEqual([GIVEN]);
    expect(world.presented).toEqual([]);
  }, 30_000);

  it('wait-for-ready: a renewal sent in time is finished after --timeout, and the server asked once more', async () => {
    world.signIn();
    world.renewDelayMs = 2000;
    const { exitCode, envelope } = await wait('--timeout', '1000');
    expect(exitCode).toBe(0);
    expect(envelope.data.elapsedMs).toBeGreaterThanOrEqual(1900);
    expect(world.store.read()?.refreshToken).toBe('refresh-2');
  }, 30_000);

  it('wait-for-ready: the same when an expired sign-in is renewed before the first check', async () => {
    world.signIn(-60_000);
    world.renewDelayMs = 2000;
    expect((await wait('--timeout', '1000')).exitCode).toBe(0);
    expect(world.cloud.tokens).toEqual([FRESH]);
  }, 30_000);

  it('a locked store ends neither command later than its limit, and is asked again when it is free', async () => {
    world.signIn();
    const lock = new MachineCredentialLock(world.store.baseDirectory);
    await lock.acquire();
    const started = Date.now();
    expect((await wait('--timeout', '1200')).exitCode).toBe(14);
    expect(Date.now() - started).toBeLessThan(5000);
    expect(world.presented).toEqual([]);
    const timer = setTimeout(() => lock.release(), 1000);
    expect((await wait('--timeout', '15000')).exitCode).toBe(0);
    clearTimeout(timer);
  }, 30_000);

  it('two processes at once present the refresh token once and are both ready', async () => {
    world.signIn();
    world.renewDelayMs = 400;
    const [one, two] = await Promise.all([status(), wait('--timeout', '8000')]);
    expect([one.envelope.data.reachable, two.exitCode]).toEqual([true, 0]);
    expect(world.presented).toEqual(['refresh-1']);
  }, 30_000);
});

describe('a store that cannot be written', () => {
  const READ_ONLY = { TEST_READ_ONLY: '1' };

  it.each([['refused', 3_600_000], ['expired', -60_000]])('a sign-in that is %s: a classified refusal, no raw error', async (_name, ttl) => {
    world.signIn(ttl);
    const one = await world.run(['status', '--format', 'json'], READ_ONLY);
    expect(one.envelope.data.server).toMatchObject({ state: 'sign-in-refused', code: 'NOT_AUTHENTICATED', httpStatus: 401 });
    const two = await world.run(['run-tool', 'x', '--format', 'json'], READ_ONLY);
    expect(two.exitCode).toBe(6);
    expect(two.envelope.errors[0].code).toBe('NOT_AUTHENTICATED');
    const three = await world.run(['wait-for-ready', '--timeout', '500', '--format', 'json'], READ_ONLY);
    expect(three.exitCode).toBe(14);
    expect(one.output + two.output + three.output).not.toContain('EROFS');
    expect(world.presented).toEqual([]);
  }, 30_000);

  it('a token in its last minute is still used', async () => {
    world.signIn(30_000);
    world.cloud.accepts = STALE;
    expect((await world.run(['status', '--format', 'json'], READ_ONLY)).envelope.data.reachable).toBe(true);
    expect((await world.run(['run-tool', 'x', '--format', 'json'], READ_ONLY)).exitCode).toBe(0);
  }, 30_000);
});

describe('the library', () => {
  const signals = () => process.listenerCount('SIGINT') + process.listenerCount('SIGTERM');
  const route = (during: () => void): typeof fetch => ((input: string, init?: RequestInit) => {
    const url = String(input);
    if (url.includes('/oauth/')) during();
    return fetch(url.replace(`${CLOUD}/oauth`, `${world.authUrl}/oauth`).replace(CLOUD, world.cloud.url), init);
  }) as typeof fetch;

  it.each(['runTool', 'getStatus', 'waitForReady'])('%s renews too, and touches no signal listener', async (name) => {
    world.signIn();
    const before = signals();
    let during = -1;
    const fetchImpl = route(() => { during = signals(); });
    const options = { projectDir: world.dir, token: undefined, fetchImpl, machineAuth: { storeBaseDir: world.store.baseDirectory, fetchImpl } };
    vi.stubEnv('UNREAL_MCP_TOKEN', undefined);
    if (name === 'runTool') expect((await runTool({ ...options, toolName: 'x' })).kind).toBe('success');
    else if (name === 'getStatus') expect(await getStatus({ ...options, detectEditor: false })).toMatchObject({ reachable: true, connection: { hasToken: true } });
    else expect((await waitForReady({ ...options, timeoutMs: 5000 })).kind).toBe('success');
    vi.unstubAllEnvs();
    expect([during, signals()]).toEqual([before, before]);
  });

  it('CloudSignIn is only for the server that issued it, and sends nothing without time left', async () => {
    world.signIn(3_600_000, 'https://ai-game.dev/');
    const auth = { storeBaseDir: world.store.baseDirectory, fetchImpl: route(() => {}) };
    const signIn = new CloudSignIn(auth, () => 0);
    expect([`${CLOUD}/mcp`, 'http://ai-game.dev/mcp', 'https://ai-game.dev:8443', `${REMOTE}/mcp`, 'https://ai-game.dev.example.com'].map((url) => signIn.isFor(url)))
      .toEqual([true, false, false, false, false]);
    expect(await signIn.renew()).toBeUndefined();
    expect(await signIn.read()).toBe(STALE);
    expect(world.presented).toEqual([]);
  });
});
