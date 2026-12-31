// `setup-mcp` — write an MCP client config snippet for a supported AI agent so
// it can reach the project's local/cloud Unreal MCP server. Library-safe.
//
// The per-agent knowledge (config path, body key, config format, and the
// stdio/http server-entry shapes) lives in the shared `utils/agents.ts`
// registry — the same design the Unity and Godot CLIs use, so all three stay
// consistent. This module is the orchestrator: it resolves the connection,
// acquires the local `gamedev-mcp-server` binary for stdio transport (via the
// §6 `download-server.ts` resolver), and merges the chosen agent's entry into
// its config file (JSON or TOML), preserving any existing servers.

import * as path from 'path';
import { platform } from 'os';
// cli-core owns the T4 pinned-routing policy: `pinUrl` appends the `/p/<pin>`
// routing segment and `derivePinV2` (via `deriveProjectRoutingPin`, of the
// project's real path) is the shared v2 ProjectIdentity pin (`\`→`/`-normalized),
// so the CLI writes the SAME pinned URL the sidecar registers under.
import {
  pinUrl,
  isCloudUrl,
  toAuthServerRoot,
  ProjectKeyStore,
  type ProjectKeyResult,
  type SetupMcpCredential,
  NO_KEY_READ_TIMEOUT_WARNING,
  SIGN_IN_READ_TIMEOUT_MESSAGE,
  createProjectKeyResolver,
  unrealAdapter,
  isSignInReadTimeout,
} from '@baizor/gamedev-cli-core';
import { createMachineCredentialProvider } from '../utils/cloud-sign-in.js';
import { PLUGIN_SETTINGS, resolveConnection, resolveLocalConnection, appendMcp } from '../utils/config.js';
import { renewalSignals } from '../utils/signal-hold.js';
import { asError } from '../utils/error.js';
import { deriveProjectRoutingPin, resolveLocalBindPort } from '../utils/port.js';
import { readProjectMarker } from '../utils/project-marker.js';
import {
  getAgentById,
  getAgentConfigPaths,
  getAgentIds,
  rewriteProjectKeyInAgentConfigs,
  writeJsonAgentConfig,
  writeTomlAgentConfig,
  MCP_SERVER_NAME,
} from '../utils/agents.js';
import {
  downloadServer,
  resolveServerBinaryPath,
  resolveServerOverride,
  SERVER_PATH_ENV_VAR,
} from './download-server.js';
import { emitProgress } from './progress.js';
import type { McpTransport, SetupMcpOptions, SetupMcpResult } from './types.js';

// Re-exported for compatibility: the §6 install-path resolver lives in
// `download-server.ts` (single owner of the server-binary layout).
export { resolveServerBinaryPath } from './download-server.js';

/** Valid agent ids accepted by `setupMcp`. Pure. */
export function listAgentIds(): string[] {
  return getAgentIds();
}

/**
 * Decide whether `setup-mcp` should write a static `Authorization: Bearer` header
 * into an http client config. Pure — exported for unit tests.
 *
 * Design decision D11 / Flow A: an OAuth-capable interactive client (Claude Code,
 * Cursor, Codex, Copilot, …) must receive a CREDENTIAL-FREE, URL-only config so it
 * performs its own native RFC 9728 OAuth against the endpoint. A static Bearer
 * header (a) is rejected by the hosted OAuth server (401) and (b) SUPPRESSES the
 * client's own OAuth handshake ("OAuth fallback is disabled when headers.
 * Authorization is set"). So a header is written ONLY when a credential is present
 * AND either the client is NOT OAuth-capable (`supportsOAuth:false`) OR the caller
 * EXPLICITLY opted into a PAT (passed `--token`) — Flow C, the recommended path for
 * headless CI / self-hosted required-auth against a non-OAuth endpoint. An ambient
 * token (resolved from the project `.env` / process env) never forces a header onto
 * an OAuth-capable client. Mirrors the shared b6 C# configurators / `configure --agent`.
 */
export function shouldWriteAuthHeader(args: {
  /** The resolved credential (`''` when none). */
  token: string;
  /** The agent's OAuth capability (`AgentDefinition.supportsOAuth`). */
  supportsOAuth: boolean;
  /** `true` when the user EXPLICITLY supplied a token (PAT opt-in), not an ambient one. */
  explicitPatOptIn: boolean;
}): boolean {
  if (args.token.length === 0) return false;
  return !args.supportsOAuth || args.explicitPatOptIn;
}

export async function setupMcp(opts: SetupMcpOptions): Promise<SetupMcpResult> {
  const warnings: string[] = [];
  const nextSteps: string[] = [];
  try {
    const agent = getAgentById(opts.agentId);
    if (!agent) {
      throw new Error(
        `Unknown agent "${opts.agentId}". Valid agents: ${getAgentIds().join(', ')}.`,
      );
    }
    const transport: McpTransport = opts.transport ?? 'http';
    const projectDir = path.resolve(opts.projectDir ?? process.cwd());

    // A stdio entry starts the project's own local server: it never gets the ai-game.dev sign-in or a remote server's token.
    const conn = transport === 'stdio'
      ? await resolveLocalConnection(projectDir, opts.token, { envTokenInCloudMode: false })
      : await resolveConnection({ projectDir, url: opts.url, token: opts.token, machineAuth: opts.machineAuth });

    // Build the agent's server-entry props for the chosen transport.
    let props: Record<string, unknown>;
    let removeKeys: string[];
    let credential: SetupMcpCredential = 'none';
    let key: Extract<ProjectKeyResult, { kind: 'ok' }> | undefined;
    // Regenerate: the key being replaced, read BEFORE the resolver overwrites the cache entry, so the
    // project's other agent configs still holding it can be carried over to the new key (see below).
    let previousKey: string | undefined;

    // Validated before the transport branch so a stdio run refuses `--regenerate-key` instead of
    // silently succeeding without regenerating anything.
    const explicitPatOptIn = (opts.token ?? '').trim().length > 0;
    const cloud = transport === 'http' && isCloudUrl(appendMcp(conn.url));
    if (opts.regenerateKey && (opts.oauth || explicitPatOptIn || !cloud || opts.dryRun)) {
      throw new Error(
        '--regenerate-key applies only to a Cloud http config without --oauth / --token / --dry-run ' +
          '(project keys are not used for stdio or a local server).',
      );
    }

    if (transport === 'stdio') {
      // stdio needs a LOCAL server binary. Resolution: the UNREAL_MCP_SERVER_PATH
      // override wins (no download, no version check — §6 dev-override semantics,
      // mirroring UNREAL_MCP_BRIDGE_PATH); otherwise download/refresh the pinned
      // gamedev-mcp-server release into the §6 install path. A failed download
      // degrades to a warning (the config is still written and works once the
      // binary is provided), never a hard failure.
      const env = opts.env ?? process.env;
      const osPlatform = platform() as NodeJS.Platform;
      let serverPath: string | null = resolveServerOverride(env);
      if (!serverPath && opts.dryRun) {
        // Dry run must stay side-effect-free: report the would-be path.
        serverPath = resolveServerBinaryPath(projectDir, osPlatform);
      } else if (!serverPath) {
        const download = opts.downloadServerImpl ?? downloadServer;
        const dl = await download({ projectDir, env, onProgress: opts.onProgress });
        if (dl.kind === 'success') {
          warnings.push(...dl.warnings);
          serverPath = dl.serverPath;
        } else {
          serverPath = resolveServerBinaryPath(projectDir, osPlatform);
          warnings.push(`Could not download the gamedev-mcp-server binary: ${dl.error.message}`);
          nextSteps.push(
            `Provide the server binary manually: set ${SERVER_PATH_ENV_VAR} to a local gamedev-mcp-server build, or re-run this command once the download can succeed.`,
          );
        }
      }
      // The port the sidecar binds: a marker portOverride, else the derived one (the editor's Configure does the same).
      const { port } = resolveLocalBindPort({ projectDir, markerPortOverride: readProjectMarker(projectDir)?.portOverride });
      const auth = conn.token ? 'required' : 'none';
      // The cloud token of the editor's own settings is no news to its user.
      if (conn.withheld && conn.withheld.from !== PLUGIN_SETTINGS) {
        warnings.push(`The token in ${conn.withheld.from} is for ${conn.withheld.server}, so it was not written: `
          + `this config starts the local server ${conn.token ? 'with its own token' : 'without a token'}. To use another one, pass --token <token>.`);
      }
      props = agent.getStdioProps(serverPath, port, auth, conn.token ?? '');
      // A stdio entry never carries a static http header: drop one a previous Cloud http run wrote,
      // or a live project key would linger in the file.
      removeKeys = [...agent.stdioRemoveKeys, 'headers'];
    } else {
      // http — point the agent at the resolved `<host>/mcp` client URL. The
      // `/mcp` segment is appended ONCE here (idempotently, tolerating a URL
      // that already ends in `/mcp`) so the agent closures use `url` verbatim;
      // this avoids the historical `/mcp` double-append.
      //
      // T4 (defect B4/B8): the URL is PINNED by default —
      // `<base>/mcp/p/<pin-v2>` — so the config routes strictly to THIS
      // project's engine instance even when the account has several, exactly as
      // the Editor Configure does. `--no-pin` is the escape hatch (unpinned).
      // M8: the pin is a routing path segment, not part of the OAuth resource;
      // the canonical resource stays `<base>/mcp`.
      const canonicalUrl = appendMcp(conn.url);
      const pin = deriveProjectRoutingPin(projectDir);
      const httpUrl = opts.noPin ? canonicalUrl : pinUrl(canonicalUrl, pin);
      const token = conn.token ?? '';

      // Project keys (contract §7): a Cloud http config carries `Authorization: Bearer agd_pk_…` for
      // EVERY client — a non-expiring key bound to this project's pin, reused from the machine cache or
      // minted with the machine login. `--oauth` opts out; an explicit `--token` wins; no login / a
      // refused mint (e.g. 404 while the server feature is off) falls back to the URL-only config.
      if (cloud && !explicitPatOptIn && !opts.oauth) {
        if (opts.dryRun) {
          warnings.push('Dry run: the project key is not resolved, so the snippet is URL-only; a real run writes the project key when this machine is signed in.');
        } else {
          const issuer = toAuthServerRoot(canonicalUrl);
          if (opts.regenerateKey) {
            const lookup = opts.previousProjectKey ?? ((i: string, p: string) => new ProjectKeyStore().get(i, p)?.key);
            previousKey = lookup(issuer, pin);
          }
          const resolver = opts.projectKeyResolver ?? createProjectKeyResolver(unrealAdapter, createMachineCredentialProvider(opts.machineAuth));
          // Read in vain for the connection already: do not wait for PowerShell a second time.
          const outcome: ProjectKeyResult = 'signInReadTimedOut' in conn && conn.signInReadTimedOut
            ? { kind: 'no-login', reason: SIGN_IN_READ_TIMEOUT_MESSAGE, codecFailure: 'timeout' }
            : await renewalSignals.run(() => resolver({
              issuer,
              pin,
              engine: 'unreal',
              label: projectDir,
              machineName: opts.machineName,
              regenerate: opts.regenerateKey === true,
            }));
          if (outcome.kind === 'ok') {
            key = outcome;
            warnings.push(...outcome.warnings);
          } else if (opts.regenerateKey) {
            throw new Error(`Could not regenerate the project key: ${outcome.reason}`);
          } else if (isSignInReadTimeout(outcome)) {
            warnings.push(NO_KEY_READ_TIMEOUT_WARNING);
          } else {
            warnings.push(
              `No project key written (${outcome.reason}) — the config is URL-only and the agent signs in with its own OAuth. ` +
                'Sign in on this machine (`unreal-mcp-cli login`) and run setup-mcp again to write a project key.',
            );
          }
        }
      }

      // D11 / Flow A: without a project key, OAuth-capable clients get a CREDENTIAL-FREE,
      // URL-only config so they run their own native OAuth; a static Bearer header is emitted
      // only for a non-OAuth client (`supportsOAuth:false`) or an EXPLICIT PAT opt-in (the
      // caller passed `--token`) — Flow C. An ambient token (from the project `.env` / process
      // env) never forces a header. See `shouldWriteAuthHeader`.
      // A project key is only resolved without an explicit `--token`, so it never competes with one.
      const writeAuthHeader =
        !!key ||
        (agent.patInHeader !== false && shouldWriteAuthHeader({ token, supportsOAuth: agent.supportsOAuth, explicitPatOptIn }));
      credential = key ? 'project-key' : writeAuthHeader ? 'token' : 'none';
      props = agent.getHttpProps(httpUrl, key?.key ?? token, writeAuthHeader);
      removeKeys = agent.httpRemoveKeys;
    }

    const configPaths = getAgentConfigPaths(agent, projectDir);
    emitProgress(opts.onProgress, {
      phase: 'start',
      message: `Configuring ${agent.name} MCP for ${transport} transport`,
    });

    // Write EVERY config file of the agent (Antigravity has two). One failing must not pass silently,
    // and must not stop the others: each is attempted, then the failures are reported by path.
    const write = agent.configFormat === 'toml' ? writeTomlAgentConfig : writeJsonAgentConfig;
    const snippets: { path: string; content: string }[] = [];
    const failedWrites: string[] = [];
    for (const configPath of configPaths) {
      try {
        const content = write(configPath, agent.bodyPath, MCP_SERVER_NAME, props, removeKeys, opts.dryRun);
        snippets.push({ path: configPath, content });
        if (!opts.dryRun) {
          emitProgress(opts.onProgress, { phase: 'file-written', message: `Wrote ${configPath}`, filePath: configPath });
        }
      } catch (err) {
        failedWrites.push(`${configPath} (${asError(err).message})`);
      }
    }
    const written = snippets.map((s) => s.path);
    if (failedWrites.length > 0) {
      // The previous key (on a regenerate) is NOT revoked: a config still holds it.
      throw new Error(
        `Could not write ${agent.name} config: ${failedWrites.join('; ')}.` +
          (written.length > 0 ? ` Written: ${written.join(', ')}.` : '') +
          // The new key is already cached, so a later --regenerate-key replaces IT, never this one.
          (key?.revokePrevious
            ? ' The previous project key was NOT revoked; once the config is fixed, re-run setup-mcp ' +
              'without --regenerate-key and revoke the previous key from your account page.'
            : ''),
      );
    }

    // Regenerate: the other agent configs that still carry the previous key (pinned or `--no-pin` URL —
    // the key is this project's, whatever URL it sits next to) would break the moment it is revoked (only
    // a regenerate that replaced this account's cached key revokes — `revokePrevious`) — carry the new
    // key into them first. Revoke only when every one of them was rewritten; otherwise keep the old key
    // alive and say which failed.
    const rewrite =
      key?.revokePrevious && previousKey && previousKey !== key.key
        ? rewriteProjectKeyInAgentConfigs({
            projectPath: projectDir,
            oldKey: previousKey,
            newKey: key.key,
            skipPaths: written,
          })
        : undefined;
    const revokeBlocked = (rewrite?.failed.length ?? 0) > 0;
    if (rewrite && revokeBlocked) {
      // Not "run --regenerate-key again": the new key is already cached, so a second regenerate would
      // treat IT as the previous key and never revoke (or rewrite configs still holding) this one.
      warnings.push(
        'These agent configs may still carry the previous project key and could not be rewritten, so the previous key ' +
          'was NOT revoked (fix them, re-run setup-mcp for their agent to write the new key, then revoke the ' +
          `previous key from your account page): ${rewrite.failed.map((f) => `${f.path} (${f.reason})`).join('; ')}.`,
      );
    }

    // Regenerate (§7): the new key is cached and the configs rewritten — only now revoke the old
    // key. A revoke failure is reported, never fatal.
    if (key?.revokePrevious && !opts.dryRun && !revokeBlocked) {
      try {
        const revokeWarning = await key.revokePrevious();
        if (revokeWarning) warnings.push(revokeWarning);
      } catch (err) {
        warnings.push(`Revoking the previous project key failed (${asError(err).message}).`);
      }
    }

    if (opts.dryRun) {
      emitProgress(opts.onProgress, { phase: 'done', message: 'Dry run — config not written.' });
    }

    nextSteps.push(`Restart ${agent.name} to pick up the new MCP server.`);
    if (transport === 'http') {
      nextSteps.push('Ensure the Unreal Editor (and its MCP server) is running — see `unreal-mcp-cli status`.');
    }

    return {
      kind: 'success',
      success: true,
      agentId: agent.id,
      configPath: written[0],
      configPaths: written,
      rewrittenConfigPaths: rewrite?.rewritten ?? [],
      transport,
      snippet: snippets[0].content,
      snippets,
      credential,
      projectKeyId: key?.keyId,
      projectKeySource: key?.source,
      warnings,
      nextSteps,
    };
  } catch (err: unknown) {
    return {
      kind: 'failure',
      success: false,
      warnings,
      nextSteps,
      error: asError(err),
    };
  }
}
