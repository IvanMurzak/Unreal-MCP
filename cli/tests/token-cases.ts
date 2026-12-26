// Which token the server of a project gets, for the commands that call it (DEV-997).
import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import { CLOUD, FRESH, GIVEN, LOCAL, REMOTE, REMOTE_TOKEN, STALE, World } from './token-servers.js';

export const CLOUD_CONFIG = { connectionMode: 'Cloud', cloudUrl: CLOUD };
export const REMOTE_CONFIG = { connectionMode: 'Custom', host: REMOTE, authOption: 'Token', token: REMOTE_TOKEN };
export const LOCAL_CONFIG = { connectionMode: 'Custom', host: 'http://localhost', authOption: 'Token', token: LOCAL };
export type Setup = { config?: object; dotEnv?: Record<string, string>; env?: Record<string, string>; args?: string[] };

export function set(world: World, { config, dotEnv }: Setup): void {
  if (config) world.configure(config);
  if (dotEnv) world.dotEnv(dotEnv);
}

/** Every case for each of the commands; the callers split them, as each case runs the CLI. */
export function describeProjectServer(commands: [string, string[]][]): void {
  let world: World;
  beforeEach(async () => { world = await World.create(); });
  afterEach(() => world.dispose());

  const cases: [string, Setup, Partial<ReturnType<World['got']>>][] = [
    ['Cloud mode: the sign-in', { config: CLOUD_CONFIG }, { cloud: [STALE, FRESH] }],
    ['Cloud mode: a saved cloud token', { config: { ...CLOUD_CONFIG, cloudToken: GIVEN } }, { cloud: [GIVEN] }],
    ['Cloud mode, a .env token without a server', { config: CLOUD_CONFIG, dotEnv: { UNREAL_MCP_TOKEN: GIVEN } }, { cloud: [GIVEN] }],
    ['Cloud mode, a leftover remote token', { config: { ...REMOTE_CONFIG, ...CLOUD_CONFIG } }, { cloud: [STALE, FRESH] }],
    ['Cloud mode, --token', { config: CLOUD_CONFIG, args: ['--token', GIVEN] }, { cloud: [GIVEN] }],
    ['remote host', { config: REMOTE_CONFIG }, { remote: [REMOTE_TOKEN] }],
    ['remote host, a .env token for the cloud (login --path)', {
      config: { ...REMOTE_CONFIG, authOption: 'None' }, dotEnv: { UNREAL_MCP_TOKEN: GIVEN, UNREAL_MCP_CONNECTION_MODE: 'Cloud' },
    }, { remote: ['none'] }],
    ['remote host in .env with its token', { dotEnv: { UNREAL_MCP_HOST: REMOTE, UNREAL_MCP_TOKEN: REMOTE_TOKEN } }, { remote: [REMOTE_TOKEN] }],
    ['remote host in .env, a local token in the config', { config: LOCAL_CONFIG, dotEnv: { UNREAL_MCP_HOST: REMOTE } }, { remote: ['none'] }],
    ['remote host in the environment, a .env token', { dotEnv: { UNREAL_MCP_TOKEN: LOCAL }, env: { UNREAL_MCP_HOST: REMOTE } }, { remote: ['none'] }],
    ['local server', { config: LOCAL_CONFIG }, { local: [LOCAL] }],
    ['local server, a .env token for the cloud (login --path)', { dotEnv: { UNREAL_MCP_TOKEN: GIVEN, UNREAL_MCP_CONNECTION_MODE: 'Cloud' } }, { local: ['none'] }],
    ['local server, a .env token', { dotEnv: { UNREAL_MCP_TOKEN: LOCAL } }, { local: [LOCAL] }],
    ['local server, the environment token', { config: LOCAL_CONFIG, env: { UNREAL_MCP_TOKEN: GIVEN } }, { local: [GIVEN] }],
    ['--url of another server', { config: REMOTE_CONFIG, args: ['--url', CLOUD] }, { cloud: ['none'] }],
    ['--url of the local server, a remote token', { config: REMOTE_CONFIG, args: ['--url', '<local>'] }, { local: ['none'] }],
    ['--url of the configured server', { config: REMOTE_CONFIG, args: ['--url', `${REMOTE}:443/`] }, { remote: [REMOTE_TOKEN] }],
    ['--url of the same host with http', { config: { ...REMOTE_CONFIG, host: 'http://mcp.example.com' }, args: ['--url', REMOTE] }, { remote: ['none'] }],
    ['--url of the local server by another name', { config: LOCAL_CONFIG, args: ['--url', '<local>'] }, { local: [LOCAL] }],
    ['--url with --token', { config: REMOTE_CONFIG, args: ['--url', '<local>', '--token', GIVEN] }, { local: [GIVEN] }],
    ['--url with the environment token', { config: REMOTE_CONFIG, env: { UNREAL_MCP_TOKEN: GIVEN }, args: ['--url', '<local>'] }, { local: [GIVEN] }],
  ];
  describe.each(commands)('%s', (name, command) => {
    it.each(cases)('%s', async (_case, setup, expected) => {
      world.signIn();
      set(world, setup);
      const args = (setup.args ?? []).map((a) => (a === '<local>' ? world.local.url : a));
      const { output } = await world.run([...command, ...args], setup.env);
      expect(world.got(), `${name}: ${output}`).toEqual({ local: [], cloud: [], remote: [], ...expected });
    }, 30_000);
  });
}
