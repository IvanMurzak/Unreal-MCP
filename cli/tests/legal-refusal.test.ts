// The account must accept the new Terms (HTTP 451, LEGAL_ACCEPTANCE_REQUIRED): each command prints the server's text and
// exits 4, without a renewal of the sign-in, a wait or a new editor. Passes with a cli-core that knows the code or not.
import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import { classifyToolFailure } from '../src/lib/tool-outcome.js';
import type { RunToolFailure } from '../src/lib/types.js';
import { CLOUD, STALE, World } from './token-servers.js';

const LINK = 'https://ai-game.dev/legal/accept';
// Longer than the 300 characters that the other states quote of a server's text.
const TEXT = `The Terms have changed. ${'An owner of the account must accept them. '.repeat(8)}Open ${LINK} (LEGAL_ACCEPTANCE_REQUIRED)`;
const BODY = JSON.stringify({ error: TEXT, code: 'LEGAL_ACCEPTANCE_REQUIRED', url: LINK });

let w: World;
beforeEach(async () => {
  w = await World.create();
  w.cloud.accepts = undefined;
  w.cloud.refusal = w.local.refusal = [451, BODY];
  w.configure({ connectionMode: 'Cloud', cloudUrl: CLOUD });
  w.signIn();
});
afterEach(() => w.dispose());

const TOOL_COMMANDS: [string, string[]][] = [
  ['run-tool', ['run-tool', 'actor-find']],
  ['run-system-tool', ['run-system-tool', 'ping']],
  ['rql', ['rql', 'actors']],
  ['exec', ['exec', 'print(1)']],
  ['tools', ['tools']],
];

describe('Cloud mode, signed in, new Terms not accepted', () => {
  it.each([...TOOL_COMMANDS, ['wait-for-ready', ['wait-for-ready', '--timeout', '20000']] as [string, string[]]])(
    '%s: the text of the server, exit 4, no renewal, no wait', async (_name, args) => {
      const before = w.store.read();
      const started = Date.now();
      const text = await w.run(args);
      const json = await w.json(...args);

      expect(text.exitCode).toBe(4);
      expect(text.output).toContain(TEXT);
      expect(text.output).not.toMatch(/\blogin\b/);
      expect(json.exitCode).toBe(4);
      expect(json.envelope.errors).toMatchObject([{ code: 'LEGAL_ACCEPTANCE_REQUIRED', message: expect.stringContaining(TEXT), httpStatus: 451 }]);

      // One request per run, and the project's local server is not tried instead.
      expect(w.cloud.got).toEqual([STALE, STALE]);
      expect(w.got()).toEqual({ cloud: [STALE], local: [], remote: [] });
      expect(w.presented).toEqual([]);
      expect(w.store.read()).toEqual(before);
      expect(Date.now() - started).toBeLessThan(15_000);
    }, 40_000);

  // As in every state of the server, `status` itself succeeds.
  it('status names the state', async () => {
    const text = await w.run(['status']);
    expect(text).toMatchObject({ exitCode: 0, output: expect.stringContaining(TEXT) });
    expect(text.output).toContain('new Terms to accept (HTTP 451)');
    expect((await w.json('status')).envelope.data.server)
      .toMatchObject({ reachable: true, state: 'legal-acceptance-required', httpStatus: 451, code: 'LEGAL_ACCEPTANCE_REQUIRED', message: TEXT });
    expect(w.presented).toEqual([]);
  }, 40_000);

  it('setup-skills passes the text on', async () => {
    const { exitCode, output } = await w.run(['setup-skills', 'claude-code', w.dir]);
    expect(exitCode).toBe(0);
    expect(output).toContain(TEXT);
    expect(output).not.toContain('needs the editor');
  }, 40_000);

  it('any other 451 is an ordinary error', async () => {
    w.cloud.refusal = [451, '{"error":"Not available in your country"}'];
    expect((await w.run(['run-tool', 'actor-find'])).exitCode).toBe(2);
    expect((await w.json('status')).envelope.data.server).toMatchObject({ state: 'server-error', code: 'SERVER_ERROR' });
  }, 40_000);
});

it('run-tool on a local server starts no editor', async () => {
  const { exitCode, output } = await w.run(['run-tool', 'actor-find', '--url', w.localUrl]);
  expect(exitCode).toBe(4);
  expect(output).not.toMatch(/starting/i);
}, 40_000);

it('the refusal is a 451 with the code in the text of the server', () => {
  const failure = (httpStatus: number, error: string): RunToolFailure =>
    ({ kind: 'failure', success: false, endpoint: 'e', reason: 'http-error', httpStatus, message: 'm', data: { error } }) as RunToolFailure;
  expect(classifyToolFailure(failure(451, TEXT))).toEqual({ exit: 4, code: 'LEGAL_ACCEPTANCE_REQUIRED', httpStatus: 451 });
  expect(classifyToolFailure(failure(451, 'other'))).toEqual({ exit: 2, code: 'USAGE', httpStatus: 451 });
  expect(classifyToolFailure(failure(401, TEXT))).toEqual({ exit: 6, code: 'NOT_AUTHENTICATED', httpStatus: 401 });
});
