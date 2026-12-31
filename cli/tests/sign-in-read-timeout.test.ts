// PowerShell does not answer, so the saved ai-game.dev sign-in cannot be read: every command ends in its own time and says
// to retry, never to sign in, and no server gets a token.
import { afterEach, beforeEach, expect, it, vi } from 'vitest';
import { readLimits, slowPowerShell } from './slow-powershell.js';
import { CLOUD, World } from './token-servers.js';

const RETRY = 'could not be read in time';
/** The reads of the commands without a time limit of their own end after this, not after 60 s. */
const CAP_MS = 1500;

vi.setConfig({ testTimeout: 30_000 });

let world: World;
beforeEach(async () => { world = await World.create(); world.signIn(); world.configure({ connectionMode: 'Cloud', cloudUrl: CLOUD }); });
afterEach(() => world.dispose());

const run = (...args: string[]) => world.run(args, { NODE_OPTIONS: slowPowerShell(world.home, world.env.NODE_OPTIONS, CAP_MS) });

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
