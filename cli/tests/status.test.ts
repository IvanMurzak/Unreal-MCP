import { describe, it, expect, afterEach } from 'vitest';
import * as fs from 'fs';
import * as path from 'path';
import { getStatus } from '../src/lib/status.js';
import { makeTempDir, rmTempDir, writeUProject, fakeResponse } from './helpers.js';

const dirs: string[] = [];
afterEach(() => {
  while (dirs.length) rmTempDir(dirs.pop()!);
});
function tmp(): string {
  const d = makeTempDir();
  dirs.push(d);
  return d;
}

describe('getStatus', () => {
  it('returns package identity with no project', async () => {
    const r = await getStatus({ noProbe: true });
    expect(r.name).toBe('unreal-mcp-cli');
    expect(r.version).toMatch(/^\d+\.\d+\.\d+$/);
    expect(r.project).toBeUndefined();
  });

  it('reports project + plugin state and resolves a deterministic-port connection', async () => {
    const dir = tmp();
    writeUProject(dir, 'MyGame', '5.7');
    fs.mkdirSync(path.join(dir, 'Plugins', 'UnrealMCP'), { recursive: true });
    fs.writeFileSync(path.join(dir, 'Plugins', 'UnrealMCP', 'UnrealMCP.uplugin'), '{}', 'utf-8');

    const r = await getStatus({ projectDir: dir, noProbe: true });
    expect(r.project?.projectName).toBe('MyGame');
    expect(r.project?.engineAssociation).toBe('5.7');
    expect(r.project?.pluginInstalled).toBe(true);
    expect(r.connection.source).toBe('deterministic-port');
    expect(r.connection.url).toMatch(/^http:\/\/localhost:\d+$/);
  });

  it('probes reachability when not disabled', async () => {
    const dir = tmp();
    writeUProject(dir, 'MyGame', '5.7');
    const fetchImpl = (async () => fakeResponse({ ok: true, status: 200, body: '{"status":"success","structured":{"result":"pong"}}' })) as unknown as typeof fetch;
    const r = await getStatus({ projectDir: dir, fetchImpl, probeTimeoutMs: 1000 });
    expect(r.reachable).toBe(true);
    expect(r.server).toEqual({ url: r.connection.url, reachable: true, state: 'ready' });
  });

  it('reports unreachable on connection refused', async () => {
    const dir = tmp();
    writeUProject(dir, 'MyGame', '5.7');
    const fetchImpl = (async () => {
      const err = new Error('refused');
      (err as Error & { cause?: unknown }).cause = { code: 'ECONNREFUSED' };
      throw err;
    }) as unknown as typeof fetch;
    const r = await getStatus({ projectDir: dir, fetchImpl, probeTimeoutMs: 1000 });
    expect(r.reachable).toBe(false);
    expect(r.probeReason).toBe('connection refused');
    expect(r.server).toMatchObject({ reachable: false, state: 'unreachable' });
  });

  it('a server without an editor: `reachable` stays false (no pong), `server` says it runs', async () => {
    const body = '{"error":"No engine plugin is connected."}';
    const fetchImpl = (async () => fakeResponse({ ok: false, status: 503, body })) as unknown as typeof fetch;
    const r = await getStatus({ url: 'http://localhost:5220', fetchImpl });
    expect(r).toMatchObject({ reachable: false, probeReason: 'HTTP 503', server: { reachable: true, state: 'no-editor', httpStatus: 503 } });
  });

  it('a Cloud project whose sign-in is refused is told to log in', async () => {
    const dir = tmp();
    writeUProject(dir, 'MyGame', '5.7');
    const config = path.join(dir, 'Saved', 'Config', 'UnrealMcp');
    fs.mkdirSync(config, { recursive: true });
    fs.writeFileSync(path.join(config, 'ai-game-developer-config.json'), '{"connectionMode":"Cloud","cloudUrl":"https://ai-game.dev"}');
    const fetchImpl = (async () => fakeResponse({ ok: false, status: 401 })) as unknown as typeof fetch;
    const r = await getStatus({ projectDir: dir, fetchImpl, detectEditor: false, machineAuth: { readToken: async () => undefined } });
    expect(r.server).toMatchObject({ state: 'sign-in-refused', code: 'NOT_AUTHENTICATED' });
    expect(r.server?.message).toContain('Run `unreal-mcp-cli login`');
    fs.writeFileSync(path.join(config, 'ai-game-developer-config.json'), '{"connectionMode":"Cloud","cloudUrl":"https://ai-game.dev","cloudToken":"old"}');
    const saved = await getStatus({ projectDir: dir, fetchImpl, detectEditor: false, machineAuth: { readToken: async () => 'fresh' } });
    expect(saved.server?.message).toContain('Click Authorize');
  });

  it('an unusable token: no server is asked and the token is not shown', async () => {
    const r = await getStatus({ url: 'http://localhost:5220', token: 'SECRET\nline', fetchImpl: (() => { throw new Error('asked'); }) as unknown as typeof fetch });
    expect(r).toMatchObject({ reachable: false, probeReason: expect.stringContaining('the token contains') });
    expect(r.server).toBeUndefined();
    expect(JSON.stringify(r)).not.toContain('SECRET');
  });
});
