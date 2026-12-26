import { afterEach, describe, expect, it, vi } from 'vitest';
import { openCommand } from '../src/commands/open.js';

const { prepareGuiOpen } = vi.hoisted(() => ({
  prepareGuiOpen: vi.fn(async (_options: { projectDir?: string; token?: string }) => ({
    kind: 'success' as const, success: true as const, projectDir: '/p', result: { kind: 'already-open' as const, pid: 1 },
  })),
}));
vi.mock('../src/lib/session.js', async (original) => ({ ...(await original<object>()), prepareGuiOpen }));

describe('open --token: what the headless editor it replaces is asked with', () => {
  afterEach(() => vi.clearAllMocks());

  it.each([
    [[], 't'],
    [['--host', 'http://localhost:5220'], 't'],
    [['--host', 'https://mcp.example.com'], undefined],
    [['--connection-mode', 'Cloud'], undefined],
  ])('%j', async (args, token) => {
    await openCommand.parseAsync(['/p', '--token', 't', ...args], { from: 'user' });
    expect(prepareGuiOpen).toHaveBeenCalledWith({ projectDir: '/p', token });
    // Commander keeps the options of the previous parse.
    for (const name of ['host', 'connectionMode']) openCommand.setOptionValue(name, undefined);
  });
});
