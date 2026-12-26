// Ctrl+C and SIGTERM while the CLI renews the ai-game.dev sign-in (DEV-982): the renewed one is saved first.
import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import { spawn } from 'node:child_process';
import { cursorOf, ptyUnavailable, runInPty } from './pty-helper.js';
import { BIN, CLOUD, FRESH, World } from './token-servers.js';

const NO_PTY = ptyUnavailable();
let world: World;
beforeEach(async () => {
  world = await World.create();
  world.configure({ connectionMode: 'Cloud', cloudUrl: CLOUD });
});
afterEach(() => world.dispose());

const pause = (ms: number) => new Promise((r) => setTimeout(r, ms));
const ended = (child: ReturnType<World['start']>) => new Promise<NodeJS.Signals | null>((resolve) => child.on('close', (_code, signal) => resolve(signal)));
const saved = () => {
  expect(world.store.read()?.refreshToken).toBe('refresh-2');
  expect(world.locked).toBe(false);
};

describe.skipIf(process.platform === 'win32')('a signal while a sent renewal is unfinished', () => {
  it.each([
    [['status'], 'SIGINT'], [['status'], 'SIGTERM'], [['status'], 'SIGHUP'], [['wait-for-ready'], 'SIGINT'], [['run-tool', 'x'], 'SIGINT'], [['run-tool', 'x'], 'SIGTERM'],
    [['run-system-tool', 'x'], 'SIGINT'], [['rql', 'actors'], 'SIGINT'], [['tools'], 'SIGINT'], [['exec', '1'], 'SIGINT'],
    [['setup-skills', 'claude-code'], 'SIGINT'],
  ] as [string[], NodeJS.Signals][])('%j: %s waits until it is saved, then ends the command', async (args, signal) => {
    world.signIn();
    world.renewDelayMs = 700;
    const child = world.start(args);
    const end = ended(child);
    await world.renewalSent();
    child.kill(signal);
    expect(await end).toBe(signal);
    saved();
    expect(world.cloud.got).not.toContain(FRESH); // the server is not asked again
  }, 30_000);

  it.each([[['status']], [['run-tool', 'x']], [['setup-mcp', 'claude-code']]])('the renewal of an expired sign-in: %j', async (args) => {
    world.signIn(-60_000);
    world.renewDelayMs = 700;
    const child = world.start(args);
    const end = ended(child);
    await world.renewalSent();
    child.kill('SIGTERM');
    expect(await end).toBe('SIGTERM');
    saved();
  }, 30_000);

  it.each([[['status'], 'INT'], [['wait-for-ready'], 'TERM'], [['run-tool', 'x'], 'INT']])('%j: SIG%s during the save itself is not lost', async (args, signal) => {
    world.signIn();
    expect(await ended(world.start(args as string[], { TEST_SIGNAL_ON_SAVE: signal as string }))).toBe(`SIG${signal}`);
    saved();
    expect(world.cloud.got).not.toContain(FRESH);
  }, 30_000);

  it('the same Ctrl+C forwarded by npx is not a second one, a later one ends it at once', async () => {
    world.signIn();
    world.renewDelayMs = 4000;
    const child = world.start(['status']);
    const end = ended(child);
    await world.renewalSent();
    const started = Date.now();
    child.kill('SIGINT');
    await pause(15);
    child.kill('SIGINT');
    await pause(400);
    expect(child.signalCode).toBeNull();
    child.kill('SIGINT');
    expect(await end).toBe('SIGINT');
    expect(Date.now() - started).toBeLessThan(2500);
    expect(world.store.read()?.refreshToken).toBe('refresh-1');
  }, 30_000);

  it('after SIGHUP nobody is there to press again: a later SIGTERM waits too', async () => {
    world.signIn();
    world.renewDelayMs = 1500;
    const child = world.start(['status']);
    const end = ended(child);
    await world.renewalSent();
    child.kill('SIGHUP');
    await pause(300);
    child.kill('SIGTERM');
    expect(await end).toBe('SIGHUP');
    saved();
  }, 30_000);

  it('after the renewal, during the call, it acts at once', async () => {
    world.signIn();
    let calls = 0;
    world.cloud.server.removeAllListeners('request');
    world.cloud.server.on('request', (req, res) => {
      req.resume();
      if (req.headers.authorization === `Bearer ${FRESH}`) calls++; // never answered
      else res.writeHead(401).end();
    });
    const child = world.start(['run-tool', 'x']);
    const end = ended(child);
    while (calls === 0) await pause(10);
    const started = Date.now();
    child.kill('SIGINT');
    expect(await end).toBe('SIGINT');
    expect(Date.now() - started).toBeLessThan(1000);
  }, 30_000);

  it('a shell sees 130', async () => {
    world.signIn();
    world.renewDelayMs = 700;
    const child = spawn('sh', ['-c', 'trap "" INT; (trap - INT; exec "$@"); exit $?', 'sh', process.execPath, BIN, 'status'], { cwd: world.dir, env: world.env, stdio: 'ignore', detached: true });
    const code = new Promise((resolve) => child.on('close', resolve));
    await world.renewalSent();
    process.kill(-child.pid!, 'SIGINT');
    expect(await code).toBe(130);
    saved();
  }, 30_000);
});

describe.skipIf(NO_PTY)(`in a terminal, where the spinner handles signals too${NO_PTY ? ` (skipped: ${NO_PTY})` : ''}`, () => {
  const inTerminal = (args: string[]) => runInPty([process.execPath, BIN, ...args, '--path', world.dir], world.env);

  it.each([
    [['wait-for-ready'], 'C', 130], [['wait-for-ready'], 'T', 143], [['run-tool', 'x'], 'C', 130], [['run-tool', 'x'], 'T', 143], [['status'], 'C', 130],
  ] as [string[], 'C' | 'T', number][])('%j: a signal (%s) waits until the renewal is saved', async (args, key, code) => {
    world.signIn();
    world.renewDelayMs = 700;
    const run = inTerminal(args);
    await world.renewalSent();
    run.press(key);
    const result = await run.done;
    expect(result.code).toBe(code);
    expect(result.output).toContain('Saving the renewed ai-game.dev sign-in');
    saved();
    if (args[0] !== 'status') expect(cursorOf(result.output)).toEqual({ hidden: true, visibleAtEnd: true });
  }, 30_000);

  it.each([[['wait-for-ready']], [['run-tool', 'x']], [['status']]])('%j: the terminal is closed', async (args) => {
    world.signIn();
    world.renewDelayMs = 1500; // the spinner draws into the closed terminal meanwhile
    const run = inTerminal(args);
    await world.renewalSent();
    run.press('H');
    expect((await run.done).code).toBe(129);
    saved();
  }, 30_000);

  it('a second Ctrl+C ends it at once', async () => {
    world.signIn();
    world.renewDelayMs = 4000;
    const run = inTerminal(['wait-for-ready']);
    await world.renewalSent();
    const started = Date.now();
    run.press('C');
    await pause(300);
    run.press('C');
    const result = await run.done;
    expect(result.code).toBe(130);
    expect(Date.now() - started).toBeLessThan(2500);
    expect(cursorOf(result.output)).toEqual({ hidden: true, visibleAtEnd: true });
  }, 30_000);
});
