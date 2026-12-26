import * as fs from 'node:fs';
import * as path from 'node:path';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { openCommand } from '../src/commands/open.js';
import { PLUGIN_CONFIG_RELATIVE_PATH } from '../src/utils/config.js';
import { makeTempDir, rmTempDir } from './helpers.js';

const { prepareGuiOpen } = vi.hoisted(() => ({
  prepareGuiOpen: vi.fn(async (_options: { projectDir?: string; token?: string }) => ({
    kind: 'success' as const, success: true as const, projectDir: '/p', result: { kind: 'already-open' as const, pid: 1 },
  })),
}));
vi.mock('../src/lib/session.js', async (original) => ({ ...(await original<object>()), prepareGuiOpen }));

const REMOTE = 'https://mcp.example.com';
const LOCAL = 'http://localhost:5220';
const CLOUD_CONFIG = { connectionMode: 'Cloud', cloudUrl: 'https://ai-game.dev' };

describe('open --token: what the headless editor it replaces is asked with', () => {
  let dir: string;
  beforeEach(() => {
    dir = makeTempDir();
    for (const name of ['HOST', 'CONNECTION_MODE']) vi.stubEnv(`UNREAL_MCP_${name}`, undefined);
  });
  afterEach(() => {
    vi.clearAllMocks();
    vi.unstubAllEnvs();
    rmTempDir(dir);
  });

  type Setup = { config?: object; dotEnv?: string; env?: Record<string, string> };
  it.each([
    [[], {}, undefined], // the plugin's default is the cloud
    [['--host', LOCAL], {}, 't'],
    [['--connection-mode', 'Custom'], {}, 't'],
    [['--connection-mode', 'Custom', '--no-connect'], {}, undefined],
    [['--host', REMOTE], {}, undefined],
    [['--connection-mode', 'Cloud'], {}, undefined],
    [['--host', LOCAL, '--connection-mode', 'Cloud'], {}, undefined],
    // The project's own configuration says where the new editor connects.
    [[], { config: CLOUD_CONFIG }, undefined],
    [['--idle', '60'], { config: CLOUD_CONFIG }, 't'], // a session editor always serves the local server
    [[], { config: { connectionMode: 'Custom', host: REMOTE } }, undefined],
    [[], { config: { connectionMode: 'Custom', host: LOCAL } }, 't'],
    [['--host', LOCAL], { config: CLOUD_CONFIG }, 't'],
    [['--connection-mode', 'Custom'], { config: CLOUD_CONFIG }, 't'],
    [[], { dotEnv: 'UNREAL_MCP_CONNECTION_MODE=Cloud' }, undefined],
    [[], { dotEnv: `UNREAL_MCP_HOST=${LOCAL}` }, undefined], // a host without a mode does not change it
    [[], { dotEnv: `UNREAL_MCP_CONNECTION_MODE=Custom\nUNREAL_MCP_HOST=${LOCAL}` }, 't'],
    // Not a mode: the plugin uses the one of its settings.
    [['--connection-mode', 'Clod'], { config: CLOUD_CONFIG }, undefined],
    [['--connection-mode', 'Clod'], { config: { connectionMode: 'Custom' } }, 't'],
    [[], { config: { connectionMode: 'Custom' }, env: { UNREAL_MCP_CONNECTION_MODE: '"Cloud"' } }, undefined],
    [[], { dotEnv: `UNREAL_MCP_HOST=${REMOTE}` }, undefined],
    [[], { env: { UNREAL_MCP_CONNECTION_MODE: 'cloud' } }, undefined],
    [[], { env: { UNREAL_MCP_HOST: REMOTE } }, undefined],
  ] as [string[], Setup, string | undefined][])('%j, %j', async (args, { config, dotEnv, env = {} }, token) => {
    if (config) {
      const file = path.join(dir, PLUGIN_CONFIG_RELATIVE_PATH);
      fs.mkdirSync(path.dirname(file), { recursive: true });
      fs.writeFileSync(file, JSON.stringify(config));
    }
    if (dotEnv) fs.writeFileSync(path.join(dir, '.env'), `${dotEnv}\n`);
    for (const [name, value] of Object.entries(env)) vi.stubEnv(name, value);
    await openCommand.parseAsync([dir, '--token', 't', ...args], { from: 'user' });
    expect(prepareGuiOpen).toHaveBeenCalledWith({ projectDir: dir, token });
    // Commander keeps the options of the previous parse.
    for (const name of ['host', 'connectionMode', 'idle', 'connect']) openCommand.setOptionValue(name, undefined);
  });
});
