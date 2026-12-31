// The sign-in rule for the local-server fallback (shared with unity-mcp-cli / godot-cli): a Cloud-mode project on a
// machine that has signed in to ai-game.dev is never switched to a local server. Only a machine that NEVER signed in
// (cli-core MachineCredentialStore state `missing`) may serve the project from a locally started editor; a sign-in
// that cannot be used is reported (NOT_AUTHENTICATED), and an explicit --url / --token is used as is. Library-safe.

import { decideLocalFallback, signedInButUnusableMessage, type CredentialStatus } from '@baizor/gamedev-cli-core';
import { connectsInCloudMode, DEFAULT_CLOUD_AS_ROOT, resolveConnection } from '../utils/config.js';
import { cloudRoot } from '../utils/probe.js';
import { SIGN_IN_READ_TIMEOUT_MESSAGE, savedSignInStatus } from '../utils/sign-in-store.js';
import { liveOwnedEditorPid } from './session.js';
import type { RunToolFailure } from './types.js';

export type CredentialState = CredentialStatus;

export const SIGNED_IN_BUT_UNUSABLE_MESSAGE = signedInButUnusableMessage('unreal-mcp-cli');

/** The note shown when a never-signed-in machine uses the project's local server instead of the cloud. */
export const LOCAL_FALLBACK_NOTE = 'Not signed in to ai-game.dev, so the project\'s local MCP server is used: an editor started now serves it. '
  + 'Run `unreal-mcp-cli login` to use Cloud mode.';

/**
 * What to do when the cloud refused a Cloud-mode call of the project on a signed-in machine. "Sign in again" helps only
 * when the machine's own sign-in to ai-game.dev was refused, not a token of the user or a sign-in for another server:
 * then the call's message says it.
 */
export async function signInRefusedMessage(projectDir: string, failure: RunToolFailure): Promise<string> {
  if (failure.signInReadTimedOut) return SIGN_IN_READ_TIMEOUT_MESSAGE;
  const { url, token } = await resolveConnection({ projectDir, machineAuth: { readToken: async () => undefined } });
  return token === undefined && cloudRoot(url) === DEFAULT_CLOUD_AS_ROOT ? SIGNED_IN_BUT_UNUSABLE_MESSAGE : failure.message;
}

/** The cloud rejected the sign-in. 401 only: a 403 can mean a plan, quota or forbidden tool. */
export function isAuthFailure(failure: RunToolFailure): boolean {
  return failure.reason === 'http-error' && failure.httpStatus === 401;
}

/** A call that uses the project's own Cloud-mode connection: no explicit --url / --token, plugin config in Cloud mode. */
export function usesProjectCloudMode(call: { projectDir?: string; url?: string; token?: string }): boolean {
  return call.url === undefined && call.token === undefined && call.projectDir !== undefined && connectsInCloudMode(call.projectDir);
}

/**
 * Cloud mode on a machine with a sign-in (usable or not): it must stay in Cloud mode — unless the CLI already runs its
 * own editor for the project (`open --headless`, an earlier `exec`), which serves the project's local server.
 */
export function mustStayInCloud(
  call: { projectDir?: string; url?: string; token?: string },
  // `missing` = never signed in; a store that cannot be read counts as a sign-in (fail safe).
  state: () => CredentialState = savedSignInStatus,
  cliEditorPid: (projectDir: string) => number | undefined = liveOwnedEditorPid,
): boolean {
  return usesProjectCloudMode(call) && cliEditorPid(call.projectDir!) === undefined
    && decideLocalFallback({ cloudSignInMissing: true, credentialStatus: state }) === 'refuse-signed-in';
}
