import { afterAll, beforeAll, describe, expect, it } from 'vitest';
import { execFile } from 'node:child_process';
import { createServer, type Server } from 'node:http';
import type { AddressInfo } from 'node:net';
import * as path from 'node:path';
import { fileURLToPath } from 'node:url';
import { makeTempDir, rmTempDir } from './helpers.js';

// `status` and `wait-for-ready` as a user meets them: the built CLI against a server without an editor.
const BIN = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..', 'bin', 'unreal-mcp-cli.js');
const NO_EDITOR = '{"error":"No engine plugin is connected to this session, so the request was not sent."}';

let server: Server;
let url: string;
let home: string;
let answer: [number, string] = [503, NO_EDITOR];

beforeAll(async () => {
  home = makeTempDir();
  server = createServer((req, res) => {
    req.resume();
    req.on('end', () => {
      res.writeHead(answer[0]);
      res.end(answer[1]);
    });
  });
  await new Promise<void>((r) => server.listen(0, '127.0.0.1', r));
  url = `http://127.0.0.1:${(server.address() as AddressInfo).port}`;
});
afterAll(async () => {
  await new Promise((r) => server.close(r));
  rmTempDir(home);
});

function runCli(...args: string[]): Promise<{ stdout: string; stderr: string; exitCode: number }> {
  const env: NodeJS.ProcessEnv = { ...process.env, HOME: home, USERPROFILE: home };
  delete env['UNREAL_MCP_TOKEN'];
  return new Promise((resolve) => {
    const child = execFile(process.execPath, [BIN, ...args], { cwd: home, env, timeout: 30_000 }, (_err, stdout, stderr) =>
      resolve({ stdout, stderr, exitCode: child.exitCode ?? 1 }));
  });
}

describe('status / wait-for-ready with a server that answers no ping', () => {
  it.each([
    [503, NO_EDITOR, 'no-editor', 'NO_EDITOR_CONNECTED'],
    [401, '', 'sign-in-refused', 'NOT_AUTHENTICATED'],
    [502, '', 'server-error', 'SERVER_ERROR'],
  ])('status --format json: HTTP %i %s exits 0 with the state in the data', async (status, body, state, code) => {
    answer = [status, body];
    const { stdout, exitCode } = await runCli('status', '--url', url, '--format', 'json');
    expect(exitCode).toBe(0);
    expect(JSON.parse(stdout)).toMatchObject({
      success: true, errors: [],
      data: { reachable: false, probeReason: `HTTP ${status}`, server: { url, reachable: true, state, code, httpStatus: status } },
    });
  }, 40_000);

  it('status in text says the server runs and the editor is missing', async () => {
    answer = [503, NO_EDITOR];
    const { stdout, exitCode } = await runCli('status', '--url', url);
    expect(exitCode).toBe(0);
    expect(stdout).toContain('running, no Unreal Editor connected');
    expect(stdout).toContain('Open the project in Unreal');
    expect(stdout).not.toMatch(/reachable/);
  }, 40_000);

  it('wait-for-ready names the last state on timeout', async () => {
    answer = [503, NO_EDITOR];
    const { stdout, exitCode } = await runCli('wait-for-ready', '--url', url, '--timeout', '600', '--interval', '200', '--format', 'json');
    expect(exitCode).toBe(14);
    const envelope = JSON.parse(stdout);
    expect(envelope.errors).toMatchObject([{ code: 'TIMEOUT', message: expect.stringContaining('no Unreal Editor is connected') }]);
    expect(envelope.data.server).toMatchObject({ reachable: true, state: 'no-editor', code: 'NO_EDITOR_CONNECTED' });
  }, 40_000);

  it('setup-skills says why the editor was not asked, and hints at starting it only when it is missing', async () => {
    answer = [401, ''];
    const refused = await runCli('setup-skills', 'claude-code', home, '--url', url);
    expect(refused.exitCode).toBe(0);
    expect(refused.stdout).toContain('refused the sign-in');
    expect(refused.stdout).not.toContain('needs the editor');
    answer = [503, NO_EDITOR];
    const missing = await runCli('setup-skills', 'claude-code', home, '--url', url);
    expect(missing.stdout).toContain('needs the editor: start it');
    expect(missing.stdout).not.toContain('was not asked');
  }, 40_000);

  it('wait-for-ready with a token HTTP cannot carry is a usage error that does not print it', async () => {
    const { stdout, stderr, exitCode } = await runCli('wait-for-ready', '--url', url, '--token', 'SECRET\nline', '--format', 'json');
    expect(exitCode).toBe(2);
    expect(JSON.parse(stdout).errors).toMatchObject([{ code: 'USAGE', message: expect.stringContaining('the token contains') }]);
    expect(stdout + stderr).not.toContain('SECRET');
  }, 40_000);
});
