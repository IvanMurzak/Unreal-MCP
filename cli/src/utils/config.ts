// Connection resolution for the HTTP commands (`run-tool`,
// `run-system-tool`, `status`, `wait-for-ready`).
//
// Precedence mirrors docs/ARCHITECTURE.md §8 (highest wins):
//   explicit override -> process env -> project `.env` -> plugin JSON
//   config -> deterministic localhost port.
//
// The plugin owns the on-disk JSON config under `Saved/Config/UnrealMcp/`
// (FUnrealMcpConfig::DefaultConfigFilePath). It is the ONLY place a Cloud-mode
// project records its connection — Cloud mode writes no `.env`, so without
// reading this file the CLI falls through to the deterministic localhost port
// where no server runs (issue #71). We mirror Unity's CLI, which reads its own
// plugin config in the same precedence slot.
//
// Tokens (DEV-997). An EXPLICIT token (`--token`, the process env's
// UNREAL_MCP_TOKEN) goes to the server of the call. A STORED one (`.env`, plugin
// config) goes only to the server it is stored for, `StoredToken.server`; for any
// other server it is `ResolvedConnection.withheld`, so a refusal can name it.
// In Cloud mode without a token, the machine's ai-game.dev sign-in
// (`cloud-sign-in.ts`) is used, and only for the server that issued it.
// Order in cloud mode: explicit > `.env` > plugin-config `cloudToken` > sign-in.

import * as fs from 'fs';
import * as path from 'path';
import { CloudSignIn, DEFAULT_CLOUD_AS_ROOT, type MachineAuthOptions } from './cloud-sign-in.js';
import { readEnvFile, stripMatchingQuotes } from './env-file.js';
import { isAbsoluteLoopbackHost, resolveLocalBindPort } from './port.js';
import { readProjectMarker } from './project-marker.js';

export { DEFAULT_CLOUD_AS_ROOT, type MachineAuthOptions };

/** `WithheldToken.from` of a token in the plugin config. */
export const PLUGIN_SETTINGS = "the project's AI Game Developer settings";

/** A token that was not sent, as it belongs to another server. */
export interface WithheldToken {
  /** Where it is set, for a message: `the project's .env`. */
  from: string;
  /** The server it is for. */
  server: string;
}

export interface ResolvedConnection {
  /** Base URL with no trailing slash. */
  url: string;
  /** Bearer token, when one is configured. */
  token: string | undefined;
  /** Where the URL came from — for diagnostics / `status`. */
  source: 'override' | 'process-env' | 'env-file' | 'plugin-config' | 'deterministic-port';
  /** The project's own Cloud mode: only there the ai-game.dev sign-in (`login`) is used. */
  cloud?: boolean;
  /** `token` is the one saved in the plugin config: it wins over the machine's sign-in, so `login` does not replace it. */
  savedToken?: boolean;
  /** The machine's ai-game.dev sign-in is what this server takes: `token` is it, or undefined when it cannot be used. */
  signIn?: boolean;
  /** `token` is undefined because the saved sign-in could not be read in time: retry, do not sign in again. */
  signInReadTimedOut?: boolean;
  /** One is set for another server and was not sent there; `token` is another one, or undefined. */
  withheld?: WithheldToken;
}

export interface ResolveConnectionOptions {
  /** Absolute project dir — used for `.env` read + deterministic port. */
  projectDir?: string;
  /** Explicit URL override (wins over everything). */
  url?: string;
  /** Explicit token override (wins over everything). */
  token?: string;
  /** Injectable env source (defaults to `process.env`). */
  processEnv?: NodeJS.ProcessEnv;
  /** Machine-store fallback injection (tests). See {@link MachineAuthOptions}. */
  machineAuth?: MachineAuthOptions;
}

/**
 * Read the plugin-plane access token from the shared machine credential store
 * (lock-guarded proactive refresh included). Returns `undefined` when the machine
 * is signed out or the sign-in cannot be used: connection resolution must DEGRADE
 * to "no token" (the server answers 401 and the caller surfaces sign-in), never
 * crash a tool call.
 */
export async function readMachineStoreAccessToken(auth: MachineAuthOptions = {}): Promise<string | undefined> {
  return new CloudSignIn(auth).read();
}

/** A token of the project's own configuration, and the server it is for (`undefined`: the project's local server). */
interface StoredToken {
  token: string;
  from: string;
  server: string | undefined;
  /** From the plugin config. */
  saved?: boolean;
}

/** The project's stored tokens, highest precedence first. */
function storedTokens(fileEnv: Record<string, string>, config: PluginConnectionConfig | undefined): StoredToken[] {
  const tokens: StoredToken[] = [];
  const customHost = nonEmpty(config?.host);
  const envToken = nonEmpty(fileEnv['UNREAL_MCP_TOKEN']);
  if (envToken) {
    // The mode settles first, then says which server the token is for. Unlike in the plugin, a host without a mode means
    // that host, and a project without any configuration means the local server: the CLI resolves its URL the same way.
    const mode = nonEmpty(fileEnv['UNREAL_MCP_CONNECTION_MODE'])?.toLowerCase();
    const host = nonEmpty(fileEnv['UNREAL_MCP_HOST']);
    const cloud = mode === undefined ? host === undefined && config !== undefined && isCloudMode(config) : mode === 'cloud';
    const cloudUrl = nonEmpty(fileEnv['UNREAL_MCP_CLOUD_URL']) ?? nonEmpty(config?.cloudUrl) ?? DEFAULT_CLOUD_AS_ROOT;
    tokens.push({ token: envToken, from: "the project's .env", server: cloud ? cloudUrl : host ?? customHost });
  }
  const from = PLUGIN_SETTINGS;
  const cloudToken = nonEmpty(config?.cloudToken);
  if (cloudToken) tokens.push({ token: cloudToken, from, server: nonEmpty(config?.cloudUrl) ?? DEFAULT_CLOUD_AS_ROOT, saved: true });
  const customToken = nonEmpty(config?.token);
  if (customToken && parseCustomAuthMode(config?.authOption) === 'token') tokens.push({ token: customToken, from, server: customHost, saved: true });
  return tokens;
}

/** Whether a token stored for `server` may be sent to `url`: the same scheme, host and port, or both on this machine. */
function isTokenFor(url: string, server: string | undefined): boolean {
  if (server === undefined || isAbsoluteLoopbackHost(server)) return isAbsoluteLoopbackHost(url);
  const [asked, owner] = [url, server].map(httpOrigin);
  return asked !== undefined && asked === owner;
}

function httpOrigin(url: string): string | undefined {
  try {
    const { protocol, origin } = new URL(url);
    return protocol === 'http:' || protocol === 'https:' ? origin : undefined;
  } catch {
    return undefined;
  }
}

/** The stored token for `url`, or which one was left out. */
function tokenFor(url: string, stored: StoredToken[]): Pick<ResolvedConnection, 'token' | 'savedToken' | 'withheld'> {
  const own = stored.find(({ server }) => isTokenFor(url, server));
  if (own) return { token: own.token, ...(own.saved ? { savedToken: true } : {}) };
  const other = stored[0];
  return { token: undefined, ...(other ? { withheld: { from: other.from, server: other.server ?? "the project's local MCP server" } } : {}) };
}

/**
 * Resolve the MCP server URL + token to use for a project. Pure given an
 * injected `processEnv`; reads the project `.env` via the filesystem, and — in
 * Cloud mode with no other token — the machine's sign-in (`signIn`: pass one to
 * renew it after a refusal).
 *
 * Throws only when neither a `projectDir` nor a `url` override is supplied
 * — every other path degrades to the deterministic localhost port.
 */
export async function resolveConnection(
  opts: ResolveConnectionOptions,
  signIn: CloudSignIn = new CloudSignIn(opts.machineAuth),
): Promise<ResolvedConnection> {
  const env = opts.processEnv ?? process.env;
  const explicit = opts.token ?? nonEmpty(env['UNREAL_MCP_TOKEN']);
  const urlOverride = nonEmpty(opts.url);
  const projectDir = opts.projectDir ? path.resolve(opts.projectDir) : undefined;
  if (urlOverride === undefined && projectDir === undefined) {
    throw new Error('Either url or projectDir must be provided to resolve a connection.');
  }

  const fileEnv = projectDir === undefined ? {} : readEnvFile(path.join(projectDir, '.env'));
  const pluginConfig = projectDir === undefined ? undefined : readPluginConfig(projectDir);
  const withToken = (rawUrl: string, source: ResolvedConnection['source']): ResolvedConnection => {
    const url = stripTrailingSlash(rawUrl);
    return { url, source, ...(explicit !== undefined ? { token: explicit } : tokenFor(url, storedTokens(fileEnv, pluginConfig))) };
  };

  if (urlOverride !== undefined || projectDir === undefined) return withToken(urlOverride!, 'override');

  // Process env beats the file (live override, never persisted — §8).
  const envHost = nonEmpty(env['UNREAL_MCP_HOST']);
  if (envHost) return withToken(envHost, 'process-env');

  const fileHost = nonEmpty(fileEnv['UNREAL_MCP_HOST']);
  if (fileHost) return withToken(fileHost, 'env-file');

  // Plugin JSON config — the only record of a Cloud-mode connection (issue #71).
  const configUrl = pluginConfig && resolveConnectionFromPluginConfig(pluginConfig).url;
  if (pluginConfig && configUrl) {
    const conn = withToken(resolveCustomHostUrl(configUrl, projectDir), 'plugin-config');
    if (!isCloudMode(pluginConfig)) return conn;
    // The sign-in is consulted ONLY in Cloud mode — a Custom-mode host authenticates with its own
    // `token`/`authOption` gate and never a cloud credential — and only for the server that issued it.
    if (conn.token !== undefined) return { ...conn, cloud: true };
    if (!(await signIn.isFor(conn.url))) return { ...conn, cloud: true, ...(signIn.readTimedOut ? { signInReadTimedOut: true } : {}) };
    const token = await signIn.read(conn.url);
    return { ...conn, token, cloud: true, signIn: true, ...(signIn.readTimedOut ? { signInReadTimedOut: true } : {}), withheld: token === undefined ? conn.withheld : undefined };
  }

  // No host anywhere → deterministic localhost fallback, still honoring a marker
  // portOverride (level 1) over the derivation (level 3); there is no host so the
  // typed-host level 2 is N/A. Mirrors the binder's default-host resolution.
  return withToken(projectLocalUrl(projectDir), 'deterministic-port');
}

function projectLocalUrl(projectDir: string): string {
  const { port } = resolveLocalBindPort({ projectDir, markerPortOverride: readProjectMarker(projectDir)?.portOverride });
  return `http://localhost:${port}`;
}

export interface LocalConnection extends Pick<ResolvedConnection, 'url' | 'token' | 'withheld'> {
  /** The process env's token is for the remote server the project uses: an editor started here must not inherit it. */
  envTokenIsRemote?: boolean;
}

/**
 * The project's LOCAL server, on the port its sidecar binds, whatever server the project is set to use. A loopback URL
 * from the usual chain (env, `.env`, plugin config) keeps its host. Its token is `token`, else the process env's, else a
 * stored one for this machine: never the ai-game.dev sign-in, nor a token of a remote server. The process env's token
 * is a remote server's when the project uses one in Custom mode. In Cloud mode it may be for either: `envTokenInCloudMode`
 * false leaves it out there too.
 */
export async function resolveLocalConnection(
  projectDir: string,
  token?: string,
  { envTokenInCloudMode = true }: { envTokenInCloudMode?: boolean } = {},
): Promise<LocalConnection> {
  // The sign-in is never for this server: keep Cloud mode off the machine store (no token refresh).
  const configured = await resolveConnection({ projectDir, token, machineAuth: { readToken: async () => undefined } });
  if (isAbsoluteLoopbackHost(configured.url)) {
    return { url: resolveCustomHostUrl(configured.url, projectDir), token: configured.token, withheld: configured.withheld };
  }
  const url = projectLocalUrl(projectDir);
  if (token !== undefined) return { url, token };
  const envToken = nonEmpty(process.env['UNREAL_MCP_TOKEN']);
  if (envToken !== undefined && configured.cloud && envTokenInCloudMode) return { url, token: envToken };
  const local = { url, ...tokenFor(url, storedTokens(readEnvFile(path.join(projectDir, '.env')), readPluginConfig(projectDir))) };
  if (envToken === undefined) return local;
  local.withheld = { from: 'the environment variable UNREAL_MCP_TOKEN', server: configured.url };
  return { ...local, envTokenIsRemote: true };
}

/**
 * Whether an editor opened with a window connects to a server on this machine, as the plugin decides it: the first mode
 * set of the flags (a host alone means Custom), the process env and `.env`; when that is no mode, the plugin config's; else
 * Cloud.
 */
export function opensOnLocalServer(
  projectDir: string,
  flags: { host?: string; connectionMode?: string } = {},
  env: NodeJS.ProcessEnv = process.env,
): boolean {
  const dir = path.resolve(projectDir);
  const fileEnv = readEnvFile(path.join(dir, '.env'));
  const config = readPluginConfig(dir);
  const flagHost = nonEmpty(flags.host);
  const inEnv = (name: 'UNREAL_MCP_CONNECTION_MODE' | 'UNREAL_MCP_HOST') => nonEmpty(stripMatchingQuotes(nonEmpty(env[name]) ?? '')) ?? nonEmpty(fileEnv[name]);
  const setMode = nonEmpty(flags.connectionMode) ?? (flagHost ? 'Custom' : inEnv('UNREAL_MCP_CONNECTION_MODE'));
  const mode = [setMode, config?.connectionMode].map((m) => m?.trim().toLowerCase()).find((m) => m === 'cloud' || m === 'custom');
  if (mode !== 'custom') return false;
  const host = flagHost ?? inEnv('UNREAL_MCP_HOST') ?? config?.host;
  return host === undefined || isAbsoluteLoopbackHost(host);
}

/**
 * Whether the project's connection (no `--url`) is the plugin config's Cloud mode: no process-env or `.env`
 * `UNREAL_MCP_HOST` overrides it (those name a Custom server).
 */
export function connectsInCloudMode(projectDir: string, env: NodeJS.ProcessEnv = process.env): boolean {
  const dir = path.resolve(projectDir);
  if (nonEmpty(env['UNREAL_MCP_HOST'])) return false;
  if (nonEmpty(readEnvFile(path.join(dir, '.env'))['UNREAL_MCP_HOST'])) return false;
  const config = readPluginConfig(dir);
  return config !== undefined && isCloudMode(config) && nonEmpty(config.cloudUrl) !== undefined;
}

/** Trim a value and return `undefined` when it is absent or blank. */
function nonEmpty(value: string | undefined): string | undefined {
  if (value === undefined) return undefined;
  const trimmed = value.trim();
  return trimmed.length > 0 ? trimmed : undefined;
}

export function stripTrailingSlash(url: string): string {
  return url.trim().replace(/\/+$/, '');
}

/**
 * Resolve the effective connection URL for a Custom-mode plugin-config `host` (defect D
 * / D21). A LOOPBACK host is pointed at the port the sidecar actually binds via the
 * three-level precedence (marker `portOverride` → typed loopback port → v1 derivation),
 * so a port-less `http://localhost` (or a legacy default `:8080`) no longer connects to
 * the wrong port. A NON-loopback host (a LAN IP / remote target) is used verbatim — the
 * local `gamedev-mcp-server` binds no such authority, mirroring the bridge binder's
 * deliberate levels-1+3-only divergence for non-loopback hosts. Pure given the marker on
 * disk.
 */
export function resolveCustomHostUrl(host: string, projectDir: string): string {
  const stripped = stripTrailingSlash(host);
  if (!isAbsoluteLoopbackHost(stripped)) return stripped;

  const marker = readProjectMarker(projectDir);
  const { port } = resolveLocalBindPort({ projectDir, host: stripped, markerPortOverride: marker?.portOverride });

  // Rebuild <scheme>://<host>:<port>, preserving any path/query the host carried. Building
  // the authority by hand (rather than URL.port =) keeps the resolved port explicit even
  // when it equals a scheme default that WHATWG would otherwise elide.
  const url = new URL(stripped);
  const authoritativePath = url.pathname === '/' ? '' : url.pathname;
  return stripTrailingSlash(`${url.protocol}//${url.hostname}:${port}${authoritativePath}${url.search}`);
}

// --- Plugin on-disk JSON config (issue #71) -------------------------------
//
// Path + field names mirror the plugin's FUnrealMcpConfig
// (UnrealMCP/Source/UnrealMcpEditor/Private/Config/UnrealMcpConfig.cpp): the
// file lives at `<project>/Saved/Config/UnrealMcp/ai-game-developer-config.json`
// and uses camelCase keys. We read only the connection-relevant subset.

/** Project-relative path to the plugin's persisted JSON config. */
export const PLUGIN_CONFIG_RELATIVE_PATH = path.join(
  'Saved',
  'Config',
  'UnrealMcp',
  'ai-game-developer-config.json',
);

/** The connection-relevant subset of the plugin's JSON config. */
export interface PluginConnectionConfig {
  /** "Cloud" | "Custom" (case-insensitive; anything else is treated as Custom). */
  connectionMode?: string;
  /** Cloud base URL (e.g. `https://ai-game.dev`); the `/mcp` prefix is appended. */
  cloudUrl?: string;
  /** Bearer token for Cloud mode. */
  cloudToken?: string;
  /** Custom-mode host (full base URL). */
  host?: string;
  /** Bearer token for Custom mode (only on the wire when authOption resolves to Token). */
  token?: string;
  /** "None" | "Token" | "Oauth" (legacy "Required" → Token) — Custom-mode auth gate for `token`. */
  authOption?: string;
}

/**
 * Read `<projectDir>/Saved/Config/UnrealMcp/ai-game-developer-config.json`.
 * Returns `undefined` when the file is absent, unreadable, or not valid JSON —
 * never throws (library-safe). Tolerates a UTF-8 BOM.
 */
export function readPluginConfig(projectDir: string): PluginConnectionConfig | undefined {
  const configPath = path.join(path.resolve(projectDir), PLUGIN_CONFIG_RELATIVE_PATH);
  let raw: string;
  try {
    if (!fs.existsSync(configPath)) return undefined;
    raw = fs.readFileSync(configPath, 'utf-8');
  } catch {
    return undefined;
  }
  // Strip a leading UTF-8 BOM (FFileHelper::SaveStringToFile may emit one).
  if (raw.charCodeAt(0) === 0xfeff) raw = raw.slice(1);
  let parsed: unknown;
  try {
    parsed = JSON.parse(raw);
  } catch {
    return undefined;
  }
  if (parsed === null || typeof parsed !== 'object') return undefined;
  const obj = parsed as Record<string, unknown>;
  return {
    connectionMode: asString(obj.connectionMode),
    cloudUrl: asString(obj.cloudUrl),
    cloudToken: asString(obj.cloudToken),
    host: asString(obj.host),
    token: asString(obj.token),
    authOption: asString(obj.authOption),
  };
}

/** True when the config selects Cloud mode (case-insensitive). */
export function isCloudMode(config: PluginConnectionConfig): boolean {
  return (config.connectionMode ?? '').trim().toLowerCase() === 'cloud';
}

/**
 * Resolve a `{ url, token }` from a plugin config, mirroring the plugin's
 * routing (FUnrealMcpConfig):
 *   - Cloud  -> url = appendMcp(cloudUrl), token = cloudToken
 *   - Custom -> url = host,                token = (authOption resolves to Token ? token : undefined)
 * `url` may be undefined when the relevant field is blank. The Custom `url` here is the RAW
 * host; loopback port resolution (defect D) happens in `resolveConnection`, which has the
 * project dir + marker to apply the three-level bind-port precedence.
 */
export function resolveConnectionFromPluginConfig(config: PluginConnectionConfig): {
  url: string | undefined;
  token: string | undefined;
} {
  if (isCloudMode(config)) {
    const cloudUrl = nonEmpty(config.cloudUrl);
    return {
      url: cloudUrl ? appendMcp(cloudUrl) : undefined,
      token: nonEmpty(config.cloudToken),
    };
  }
  // Custom mode: the token only goes on the wire in `Token` auth mode — `None`
  // (anonymous/loopback) and `Oauth` (native OAuth, no static bearer) send NOTHING,
  // regardless of any stored token (mirrors FUnrealMcpConfig::ResolveEffectiveToken).
  return {
    url: nonEmpty(config.host),
    token: parseCustomAuthMode(config.authOption) === 'token' ? nonEmpty(config.token) : undefined,
  };
}

/** The Custom-mode auth modes the plugin persists (PascalCase on disk, matched case-insensitively). */
export type CustomAuthMode = 'none' | 'token' | 'oauth';

/**
 * Map a persisted `authOption` string to the Custom-mode auth mode, mirroring the plugin's
 * `FUnrealMcpConfig::TryParseAuthOption` (`UnrealMcpConfig.cpp:625-651`): `None`/`Token`/`Oauth`
 * plus the g5 migration `Required` → `Token` (the retired shared-secret gate). Anything absent
 * or unrecognized resolves to `none` — so no bearer is ever sent for a config the plugin did not
 * mark as Token. Replaces the retired `authOption === 'required'` gate (defect C). Pure.
 */
export function parseCustomAuthMode(raw: string | undefined): CustomAuthMode {
  const v = (raw ?? '').trim().toLowerCase();
  if (v === 'token' || v === 'required') return 'token'; // 'required' is the legacy alias for Token (g5 migration)
  if (v === 'oauth') return 'oauth';
  return 'none';
}

/**
 * Idempotently ensure a URL ends with exactly one `/mcp` segment: strip a
 * trailing `/mcp` (case-insensitive, trailing-slash tolerant) then re-append
 * `/mcp`. `https://ai-game.dev` -> `https://ai-game.dev/mcp`;
 * `https://ai-game.dev/mcp/` -> `https://ai-game.dev/mcp` (never `/mcp/mcp`).
 */
export function appendMcp(url: string): string {
  const base = stripTrailingSlash(url).replace(/\/mcp$/i, '');
  return `${base}/mcp`;
}

/** Coerce an unknown JSON field to a trimmed non-empty string, else undefined. */
function asString(value: unknown): string | undefined {
  return typeof value === 'string' ? nonEmpty(value) : undefined;
}
