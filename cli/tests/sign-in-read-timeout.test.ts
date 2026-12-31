// PowerShell does not answer, so the saved ai-game.dev sign-in cannot be read: every command ends in its own time and says
// to retry, never to sign in, and no server gets a token.
import { afterEach, beforeEach, expect, it, vi } from 'vitest';
import { MachineCredentialStore } from '@baizor/gamedev-cli-core';
import { CloudSignIn } from '../src/utils/cloud-sign-in.js';
import { readLimits, slowPowerShell } from './slow-powershell.js';
import { CLOUD, FRESH, STALE, World } from './token-servers.js';

const RETRY = 'could not be read in time';
/** The reads of the commands without a time limit of their own end after this, not after 60 s. */
const CAP_MS = 1500;

vi.setConfig({ testTimeout: 30_000 });

let world: World;
beforeEach(async () => { world = await World.create(); world.signIn(); world.configure({ connectionMode: 'Cloud', cloudUrl: CLOUD }); });
afterEach(() => world.dispose());

const runAfter = (working: number, ...args: string[]) => world.run(args, { NODE_OPTIONS: slowPowerShell(world.home, world.env.NODE_OPTIONS, CAP_MS, working) });
const run = (...args: string[]) => runAfter(0, ...args);

const LIMITED: [string, string[]][] = [
  ['wait-for-ready', []],
  ['run-tool', ['ping']],
];

it.each(LIMITED)('%s waits no longer than its --timeout', async (name, args) => {
  const { exitCode, output } = await run(name, ...args, '--timeout', '1000');
  expect(exitCode, output).not.toBe(0);
  expect(output).toContain(RETRY);
  expect(output).not.toMatch(/unreal-mcp-cli login|blocking read/);
  expect(readLimits(output).length).toBeGreaterThan(0);
  expect(Math.max(...readLimits(output))).toBeLessThanOrEqual(1000);
  expect([...world.cloud.tokens, ...world.local.tokens].filter((token) => token !== 'none')).toEqual([]);
});

it('setup-mcp writes the config without a key and says to retry', async () => {
  const { exitCode, output } = await run('setup-mcp', 'claude-code');
  expect(exitCode, output).toBe(0);
  expect(output).toContain('No project key written');
  expect(readLimits(output)).toHaveLength(1);
  expect(output).toContain(RETRY);
  expect(output).not.toMatch(/unreal-mcp-cli login|blocking read/);
});

it.each(['status', 'tools'])('%s, which has no --timeout, waits for a limited time', async (name) => {
  const { output } = await run(name);
  expect(output).toContain(RETRY);
  expect(output).not.toMatch(/unreal-mcp-cli login|blocking read/);
  expect(Math.max(...readLimits(output))).toBeLessThanOrEqual(60_000);
});

it('the reads of one call share its limit', async () => {
  const limits: number[] = [];
  const real = MachineCredentialStore.prototype.readStateAsync;
  const spy = vi.spyOn(MachineCredentialStore.prototype, 'readStateAsync').mockImplementation(async function (this: MachineCredentialStore, options) {
    limits.push(options!.timeoutMs!);
    await new Promise((resolve) => setTimeout(resolve, 100));
    return real.call(this, options);
  });
  try {
    const signIn = new CloudSignIn({ storeBaseDir: world.store.baseDirectory }, () => 10_000);
    expect(await signIn.isFor(CLOUD)).toBe(true);
    expect(await signIn.read(CLOUD)).toBe(STALE);
    expect(limits.length).toBeGreaterThan(1);
    expect(limits.at(-1)).toBeLessThanOrEqual(10_000 - 90 * (limits.length - 1));
  } finally {
    spy.mockRestore();
  }
});

it.each([['status', []], ['run-tool', ['ping']]] as [string, string[]][])('%s: the read that times out is the one before the renewal of a refused sign-in', async (name, args) => {
  const { output } = await runAfter(3, name, ...args);
  expect(output).toContain(RETRY);
  expect(output).not.toMatch(/unreal-mcp-cli login/);
  expect(readLimits(output).length).toBeGreaterThan(0);
});

it('a token renewed after the limit is used', async () => {
  world.signIn(-60_000);
  const renewed = Date.now() + 300;
  const spy = vi.spyOn(MachineCredentialStore.prototype, 'readStateAsync');
  world.renewDelayMs = 400;
  const signIn = new CloudSignIn({ storeBaseDir: world.store.baseDirectory, fetchImpl: (url, init) => fetch(String(url).replace(CLOUD, world.authUrl), init) }, () => renewed - Date.now());
  try {
    expect(await signIn.read(CLOUD)).toBe(FRESH);
    expect(spy.mock.lastCall![0]!.timeoutMs).toBeGreaterThanOrEqual(5000);
  } finally {
    spy.mockRestore();
  }
});
