// Fake servers that record the token of every request, a fake authorization server, and the built CLI run against them
// with a temporary home. A preload maps https://ai-game.dev and a remote host to loopback servers; any other host throws.
import { execFile, spawn, type ChildProcess } from 'node:child_process';
import * as fs from 'node:fs';
import http from 'node:http';
import type { AddressInfo } from 'node:net';
import * as path from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';
import { expect } from 'vitest';
import { MachineCredentialStore } from '@baizor/gamedev-cli-core';
import { PLUGIN_CONFIG_RELATIVE_PATH } from '../src/utils/config.js';
import { resolveLocalBindPort } from '../src/utils/port.js';
import { makeTempDir, rmTempDir, writeUProject } from './helpers.js';

export const BIN = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..', 'bin', 'unreal-mcp-cli.js');
export const CLOUD = 'https://ai-game.dev';
export const REMOTE = 'https://mcp.example.com';
/** Every token of these tests contains this, so an output that shows one is found. */
const SECRET = 'tok-';
export const STALE = `${SECRET}stale`;
export const FRESH = `${SECRET}fresh`;
export const LOCAL = `${SECRET}local`;
export const REMOTE_TOKEN = `${SECRET}remote`;
export const GIVEN = `${SECRET}given`;

const PONG = '{"status":"success","structured":{"result":"pong"}}';

/** A server that records the token of every request (`none` without one) and answers `accepts`, or anything for `any`. */
export class Fake {
  got: string[] = [];
  accepts: string | undefined;
  refusal: [status: number, body: string] = [401, '{"error":"invalid_token"}'];
  url = '';
  readonly server = http.createServer((req, res) => {
    req.resume();
    req.on('end', () => {
      const token = req.headers.authorization?.replace('Bearer ', '') ?? 'none';
      this.got.push(token);
      const ok = this.accepts === 'any' || token === this.accepts;
      res.writeHead(ok ? 200 : this.refusal[0]);
      res.end(ok ? PONG : this.refusal[1]);
    });
  });

  async listen(port = 0): Promise<this> {
    await new Promise<void>((resolve, reject) => { this.server.once('error', reject); this.server.listen(port, '127.0.0.1', resolve); });
    this.url = `http://127.0.0.1:${(this.server.address() as AddressInfo).port}`;
    return this;
  }

  /** The different tokens it got, in order. */
  get tokens(): string[] {
    return [...new Set(this.got)];
  }
}

export interface CliResult { exitCode: number | null; signal: NodeJS.Signals | null; stdout: string; output: string; envelope: any }

export class World {
  readonly home = makeTempDir();
  readonly dir = path.join(this.home, 'Game');
  readonly store = new MachineCredentialStore(path.join(this.home, '.ai-game-dev'));
  readonly cloud = new Fake();
  readonly remote = new Fake();
  readonly local = new Fake();
  /** The refresh tokens the authorization server got, and the one it accepts: each only once, as the real one. */
  presented: string[] = [];
  private current = 'refresh-1';
  renewDelayMs = 0;
  env: NodeJS.ProcessEnv = {};
  localUrl = '';
  authUrl = '';
  readonly auth = http.createServer((req, res) => {
    let body = '';
    req.on('data', (d: Buffer) => (body += d.toString()));
    req.on('end', () => {
      const token = new URLSearchParams(body).get('refresh_token') ?? '';
      this.presented.push(token);
      const ok = token === this.current;
      if (ok) this.current = `refresh-${this.presented.length + 1}`;
      const answer = ok ? { access_token: FRESH, refresh_token: this.current, expires_in: 3600, token_type: 'Bearer' } : { error: 'invalid_grant' };
      setTimeout(() => {
        res.writeHead(ok ? 200 : 400, { 'Content-Type': 'application/json' });
        res.end(JSON.stringify(answer));
      }, this.renewDelayMs);
    });
  });

  /** The local server's port follows from the folder: another folder when a parallel test (or anything else) has it. */
  static async create(attempts = 5): Promise<World> {
    const world = new World();
    try {
      return await world.listen();
    } catch (err) {
      await world.dispose();
      if (attempts <= 1 || (err as NodeJS.ErrnoException).code !== 'EADDRINUSE') throw err;
      return World.create(attempts - 1);
    }
  }

  private async listen(): Promise<World> {
    const world = this;
    writeUProject(world.dir, 'Game');
    const { port } = resolveLocalBindPort({ projectDir: world.dir });
    world.localUrl = `http://localhost:${port}`;
    await Promise.all([world.cloud.listen(), world.remote.listen(), world.local.listen(port)]);
    world.cloud.accepts = FRESH;
    await new Promise<void>((resolve) => world.auth.listen(0, '127.0.0.1', resolve));
    world.authUrl = `http://127.0.0.1:${(world.auth.address() as AddressInfo).port}`;
    const preload = path.join(world.home, 'preload.mjs');
    fs.writeFileSync(preload, `import fs from 'node:fs'; import { syncBuiltinESMExports } from 'node:module';
      const real = globalThis.fetch;
      const map = [['${CLOUD}/oauth', '${world.authUrl}/oauth'], ['${CLOUD}', '${world.cloud.url}'], ['${REMOTE}', '${world.remote.url}']];
      globalThis.fetch = async (url, init) => {
        const { hostname, href } = new URL(url);
        const to = map.find(([from]) => href.startsWith(from + '/'));
        if (to) return real(href.replace(to[0], to[1]), init);
        if (hostname !== 'localhost' && hostname !== '127.0.0.1') throw new Error('unexpected host in a test: ' + url);
        return real(url, init);
      };
      if (process.env.TEST_SIGNAL_ON_SAVE) {
        const { spawnSync } = await import('node:child_process');
        const rename = fs.renameSync;
        fs.renameSync = (from, to) => { rename(from, to); if (String(to).endsWith('credentials.json')) spawnSync('kill', ['-' + process.env.TEST_SIGNAL_ON_SAVE, String(process.pid)]); };
        syncBuiltinESMExports();
      }
      if (process.env.TEST_READ_ONLY) {
        const open = fs.openSync;
        fs.openSync = (p, ...rest) => { if (String(p).endsWith('credentials.lock')) throw Object.assign(new Error('EROFS: read-only file system'), { code: 'EROFS' }); return open(p, ...rest); };
        syncBuiltinESMExports();
      }`);
    world.env = { ...process.env, HOME: world.home, USERPROFILE: world.home, NODE_OPTIONS: `--import ${pathToFileURL(preload).href}` };
    for (const key of Object.keys(world.env)) if (key.startsWith('UNREAL_MCP_')) delete world.env[key];
    return world;
  }

  async dispose(): Promise<void> {
    await Promise.all([this.cloud.server, this.remote.server, this.local.server, this.auth].map((s) => {
      s.closeAllConnections();
      return new Promise((r) => s.close(r));
    }));
    rmTempDir(this.home);
  }

  /** Sign in with an access token that expires in `ttlMs`. */
  signIn(ttlMs = 3_600_000, serverTarget = CLOUD): void {
    this.store.write({
      version: 1, accessToken: STALE, refreshToken: 'refresh-1', expiresAt: new Date(Date.now() + ttlMs).toISOString(), clientId: 'unreal-mcp-cli', serverTarget,
    });
  }

  configure(config: object): void {
    const file = path.join(this.dir, PLUGIN_CONFIG_RELATIVE_PATH);
    fs.mkdirSync(path.dirname(file), { recursive: true });
    fs.writeFileSync(file, JSON.stringify(config));
  }

  dotEnv(values: Record<string, string>): void {
    fs.writeFileSync(path.join(this.dir, '.env'), Object.entries(values).map(([k, v]) => `${k}=${v}\n`).join(''));
  }

  got(): { local: string[]; cloud: string[]; remote: string[] } {
    return { local: this.local.tokens, cloud: this.cloud.tokens, remote: this.remote.tokens };
  }

  start(args: string[], extra: NodeJS.ProcessEnv = {}): ChildProcess {
    return spawn(process.execPath, [BIN, ...args], { cwd: this.dir, env: { ...this.env, ...extra }, stdio: ['ignore', 'pipe', 'pipe'] });
  }

  /** Runs the built CLI in the project folder; no output may show a token. */
  run(args: string[], extra: NodeJS.ProcessEnv = {}): Promise<CliResult> {
    return new Promise((resolve) => {
      const child = execFile(process.execPath, [BIN, ...args], { cwd: this.dir, env: { ...this.env, ...extra }, timeout: 25_000 }, (_err, stdout, stderr) => {
        const output = stdout + stderr;
        expect(output).not.toContain(SECRET);
        expect(output).not.toContain('refresh-');
        const json = args.includes('json') && stdout.trim().startsWith('{');
        resolve({ exitCode: child.exitCode, signal: child.signalCode, stdout, output, envelope: json ? JSON.parse(stdout) : undefined });
      });
    });
  }

  json(...args: string[]): Promise<CliResult> {
    return this.run([...args, '--format', 'json']);
  }

  async renewalSent(): Promise<void> {
    while (this.presented.length === 0) await new Promise((r) => setTimeout(r, 10));
  }

  get locked(): boolean {
    return fs.existsSync(path.join(this.store.baseDirectory, 'credentials.lock'));
  }
}
