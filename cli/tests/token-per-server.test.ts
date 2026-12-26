// Which token each server gets (DEV-997), as the servers saw it: the local fallback, exec, setup-mcp and the editor sessions.
// The commands that call the project's server: token-per-server-*.test.ts.
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import * as fs from 'node:fs';
import * as path from 'node:path';
import type { SessionProcessOps } from '@baizor/gamedev-cli-core';
import { closeOwnedSession, openEditorSession } from '../src/lib/session.js';
import { runToolWithSession } from '../src/lib/run-tool-session.js';
import { runTool } from '../src/lib/run-tool.js';
import { CLOUD_CONFIG, LOCAL_CONFIG, REMOTE_CONFIG, set, type Setup } from './token-cases.js';
import { GIVEN, LOCAL, REMOTE, REMOTE_TOKEN, World } from './token-servers.js';

let world: World;
beforeEach(async () => { world = await World.create(); });
afterEach(async () => {
  vi.unstubAllEnvs();
  await world.dispose();
});

describe('a machine that never signed in, Cloud mode: the local server is the fallback', () => {
  const run = (...args: string[]) => world.json('run-tool', 'x', ...args);

  it.each([
    ['a remote token left in the config', { config: { ...REMOTE_CONFIG, ...CLOUD_CONFIG } }, 'none'],
    ['the project\'s .env token for the cloud', { config: CLOUD_CONFIG, dotEnv: { UNREAL_MCP_TOKEN: GIVEN } }, 'none'],
    ['a remote token in .env', { config: CLOUD_CONFIG, dotEnv: { UNREAL_MCP_TOKEN: GIVEN, UNREAL_MCP_CONNECTION_MODE: 'Custom', UNREAL_MCP_HOST: REMOTE } }, 'none'],
    ['the saved cloud token', { config: { ...CLOUD_CONFIG, cloudToken: GIVEN } }, 'none'],
    ['the local server\'s own token', { config: { ...LOCAL_CONFIG, ...CLOUD_CONFIG } }, LOCAL],
  ] as [string, Setup, string][])('%s', async (_name, setup, expected) => {
    set(world, setup);
    await world.json('exec', '1');
    expect(world.local.tokens).toEqual([expected]);
  }, 30_000);

  it('the refusal names the token that was left out, and the advised command works', async () => {
    world.configure({ ...REMOTE_CONFIG, ...CLOUD_CONFIG });
    const refused = await run();
    expect(world.got()).toEqual({ local: ['none'], cloud: ['none'], remote: [] });
    expect(refused.exitCode).toBe(6);
    const { message } = refused.envelope.errors[0];
    expect(message).toContain(`The token in the project's AI Game Developer settings is for ${REMOTE}`);
    const advice = /`--url (\S+) --token <token>`/.exec(message)!;
    expect(advice[1]).toBe(world.localUrl);
    world.local.accepts = GIVEN;
    expect((await run('--url', advice[1]!, '--token', GIVEN)).exitCode).toBe(0);
  }, 30_000);

  it('a local server started with an explicit token is called with the environment token, no other flag', async () => {
    world.configure(CLOUD_CONFIG);
    world.local.accepts = GIVEN;
    expect((await world.run(['exec', '1', '--format', 'json'], { UNREAL_MCP_TOKEN: GIVEN })).exitCode).toBe(0);
    expect((await world.json('exec', '1', '--token', GIVEN)).exitCode).toBe(0);
    expect(world.local.tokens).toEqual([GIVEN]);
  }, 30_000);
});

describe('exec always runs in the local editor of a Custom project', () => {
  it.each([
    ['remote host and its token', { config: REMOTE_CONFIG }, 'none'],
    ['remote host in the environment with its token', { env: { UNREAL_MCP_HOST: REMOTE, UNREAL_MCP_TOKEN: REMOTE_TOKEN } }, 'none'],
    ['remote host, --token', { config: REMOTE_CONFIG, args: ['--token', GIVEN] }, GIVEN],
    ['local server', { config: LOCAL_CONFIG }, LOCAL],
    ['local server, the environment token', { env: { UNREAL_MCP_TOKEN: GIVEN } }, GIVEN],
  ] as [string, Setup, string][])('%s', async (_name, setup, expected) => {
    world.signIn();
    set(world, setup);
    const { output } = await world.run(['exec', '1', ...(setup.args ?? []), '--format', 'json'], setup.env);
    expect(world.got()).toEqual({ local: [expected], cloud: [], remote: [] });
    if (expected === 'none') expect(output).toContain(`is for ${REMOTE}, so it was not sent here. Pass a valid token of this server: \`--url ${world.localUrl} --token <token>\``);
  }, 30_000);
});

describe('the sign-in goes only to the server that issued it', () => {
  it('a sign-in of another server is not sent to the cloud of the project, and the advice signs in to that one', async () => {
    world.signIn(3_600_000, REMOTE);
    world.configure(CLOUD_CONFIG);
    const { envelope } = await world.json('status');
    expect(world.cloud.tokens).toEqual(['none']);
    expect(envelope.data.server.message).toContain('Run `unreal-mcp-cli login`,');
    expect(world.presented).toEqual([]);
  }, 30_000);

  it('a refused token of the user is not reported as a refused sign-in', async () => {
    world.signIn();
    world.configure({ ...CLOUD_CONFIG, cloudToken: GIVEN });
    const { envelope, exitCode } = await world.json('run-tool', 'x');
    expect(exitCode).toBe(6);
    expect(envelope.errors[0].message).toContain('Click Authorize in the editor');
    expect(envelope.errors[0].message).not.toContain('the sign-in cannot be used');
    expect(world.presented).toEqual([]);
  }, 30_000);
});

describe('setup-mcp --transport stdio starts the local server: its config holds only a local token', () => {
  it.each([
    ['Cloud sign-in', { config: CLOUD_CONFIG }, undefined],
    ['saved cloud token', { config: { ...CLOUD_CONFIG, cloudToken: GIVEN } }, undefined],
    ['remote host', { config: REMOTE_CONFIG }, undefined],
    ['local token', { config: LOCAL_CONFIG }, LOCAL],
    ['--token', { config: REMOTE_CONFIG, args: ['--token', GIVEN] }, GIVEN],
    ['Cloud, the environment token', { config: CLOUD_CONFIG, env: { UNREAL_MCP_TOKEN: GIVEN } }, undefined, 'the environment variable UNREAL_MCP_TOKEN'],
    ['remote host, the environment token', { config: REMOTE_CONFIG, env: { UNREAL_MCP_TOKEN: GIVEN } }, undefined, 'the environment variable UNREAL_MCP_TOKEN'],
    ['Cloud with a local .env token, the environment token', { config: CLOUD_CONFIG, dotEnv: { UNREAL_MCP_CONNECTION_MODE: 'Custom', UNREAL_MCP_TOKEN: LOCAL }, env: { UNREAL_MCP_TOKEN: GIVEN } }, LOCAL, 'the environment variable UNREAL_MCP_TOKEN'],
    ['local server, the environment token', { env: { UNREAL_MCP_TOKEN: GIVEN } }, GIVEN],
  ] as [string, Setup, string | undefined, string?][])('%s', async (_name, setup, expected, left) => {
    world.signIn();
    set(world, setup);
    const { output } = await world.run(['setup-mcp', 'claude-code', '--path', world.dir, '--transport', 'stdio', ...(setup.args ?? [])], { ...setup.env, UNREAL_MCP_SERVER_PATH: process.execPath });
    const written = fs.readFileSync(path.join(world.dir, '.mcp.json'), 'utf-8');
    expect(/tok-\w+/.exec(written)?.[0]).toBe(expected);
    expect(written).toContain(expected ? 'authorization=required' : 'authorization=none');
    if (left) expect(output).toContain(`The token in ${left} is for`);
    else expect(output).not.toContain('was not written');
  }, 30_000);
});

describe('an editor the CLI starts, calls and asks to quit', () => {
  /** A spawned editor is the running local server; it quits when asked, or by the polite quit of the system. */
  function editor() {
    const envs: NodeJS.ProcessEnv[] = [];
    let alive = false;
    const processOps: Partial<SessionProcessOps> = {
      spawnDetached: async (_command, _args, options) => { envs.push(options.env as NodeJS.ProcessEnv); alive = true; return 4_000_000; },
      isAlive: () => alive,
      processStart: async () => (alive ? 'start' : undefined),
      requestClose: async () => { alive = false; return true; },
      forceKill: async () => { alive = false; return true; },
      sleep: async () => {},
    };
    const options = { processOps, editorBinary: 'UnrealEditor', beforeLaunch: async () => {}, listProcessesImpl: () => [], probeReady: async () => (alive ? world.localUrl : undefined) };
    return { envs, options };
  }

  it.each([
    ['remote host and its token', { config: REMOTE_CONFIG }, 'none', undefined],
    ['remote host, the environment token', { config: REMOTE_CONFIG, env: { UNREAL_MCP_TOKEN: REMOTE_TOKEN } }, 'none', ''],
    ['Cloud, a leftover remote token', { config: { ...REMOTE_CONFIG, ...CLOUD_CONFIG } }, 'none', undefined],
    ['local token', { config: LOCAL_CONFIG }, LOCAL, undefined],
    ['environment token', { env: { UNREAL_MCP_TOKEN: GIVEN } }, GIVEN, GIVEN],
  ] as [string, Setup, string, string | undefined][])('%s', async (_name, setup, expected, inherited) => {
    vi.stubEnv('UNREAL_MCP_TOKEN', undefined);
    for (const [key, value] of Object.entries(setup.env ?? {})) vi.stubEnv(key, value);
    set(world, setup);
    const { envs, options } = editor();
    expect((await openEditorSession({ ...options, projectDir: world.dir, mode: 'headless' })).kind).toBe('success');
    expect(envs[0]!['UNREAL_MCP_TOKEN']).toBe(inherited);
    const closed = await closeOwnedSession({ ...options, projectDir: world.dir });
    expect(closed).toMatchObject({ kind: 'success', result: { kind: 'closed' } });
    expect(world.got()).toEqual({ local: [expected], cloud: [], remote: [] });
  });

  it('a token no request can carry stops a start, not a close', async () => {
    const { options } = editor();
    const session = { ...options, projectDir: world.dir };
    world.configure(LOCAL_CONFIG);
    expect((await openEditorSession({ ...session, mode: 'headless' })).kind).toBe('success');
    world.configure({ ...LOCAL_CONFIG, token: 'to\nken' });
    expect(await openEditorSession({ ...session, mode: 'headless' })).toMatchObject({ kind: 'failure', message: expect.stringContaining('token') });
    expect(await closeOwnedSession(session)).toMatchObject({ kind: 'success', result: { kind: 'closed' } });
  });

  it('run-tool: the remote server is down, the call to the started editor does not get its token', async () => {
    vi.stubEnv('UNREAL_MCP_TOKEN', REMOTE_TOKEN);
    world.configure(REMOTE_CONFIG);
    const { options } = editor();
    const down = vi.fn().mockRejectedValue(Object.assign(new TypeError('fetch failed'), { cause: { code: 'ECONNREFUSED' } }));
    const outcome = await runToolWithSession({
      invoke: (o) => runTool(o.url === undefined ? { ...o, fetchImpl: down } : o),
      toolName: 'x', projectDir: world.dir, sessionOptions: options,
    });
    expect(new Headers(down.mock.calls[0]![1].headers).get('authorization')).toBe(`Bearer ${REMOTE_TOKEN}`);
    expect(outcome.source).toBe('started');
    expect(world.local.tokens).toEqual(['none']);
    expect(outcome.result).toMatchObject({ httpStatus: 401, message: expect.stringContaining(`The token in the environment variable UNREAL_MCP_TOKEN is for ${REMOTE}`) });
  });
});
