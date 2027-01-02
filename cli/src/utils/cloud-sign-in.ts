// The machine's ai-game.dev sign-in (`~/.ai-game-dev/credentials.json`, written by `login`), read and renewed through
// cli-core's `MachineCredentialProvider`: the one place that owns the refresh, under the cross-process lock.

import * as fs from 'fs';
import * as path from 'path';
import {
  ACQUIRE_BUDGET,
  CredentialLockBusyError,
  HttpTokenRefresher,
  MachineCredentialLock,
  MachineCredentialProvider,
  MachineCredentialStore,
  describeErrorWithCause,
  unrealAdapter,
  type CredentialCodec,
} from '@baizor/gamedev-cli-core';
import { SIGN_IN_READ_LIMIT_MS, SIGN_IN_READ_TIMEOUT_MESSAGE, SIGN_IN_RECHECK_MS, isReadTimeout } from './sign-in-store.js';
import { renewalSignals } from './signal-hold.js';
import { verbose } from './ui.js';

/** The hosted authorization-server root used when a stored credential carries no `serverTarget`. */
export const DEFAULT_CLOUD_AS_ROOT = 'https://ai-game.dev';

/**
 * Injection seams for the Cloud-mode machine-store token fallback. Production
 * callers leave this unset (real store at `~/.ai-game-dev`, platform codec,
 * global `fetch`). Tests inject a temp store dir / codec / fake-AS fetch — or
 * `readToken` to bypass the provider entirely.
 */
export interface MachineAuthOptions {
  /** Override the machine credential store base dir (default `~/.ai-game-dev`). */
  storeBaseDir?: string;
  /** Override the at-rest codec (default: DPAPI on Windows, 0600 plaintext on POSIX). */
  codec?: CredentialCodec;
  /** Injectable `fetch` for the provider's refresh HTTP (fake AS in tests). */
  fetchImpl?: typeof fetch;
  /** Injectable clock (ms since epoch) for expiry decisions. */
  clock?: () => number;
  /** Full override of the machine-store token read (unit tests of layering). */
  readToken?: () => Promise<string | undefined>;
}

/**
 * A provider over the machine store. Its refresh request holds Ctrl+C back when it is sent in work given to
 * `renewalSignals.run` (in the CLI only).
 */
export function createMachineCredentialProvider(
  auth: MachineAuthOptions = {},
  { lock, onSend }: { lock?: MachineCredentialLock; onSend?: () => void } = {},
): MachineCredentialProvider {
  const send = auth.fetchImpl ?? fetch;
  const refresher = new HttpTokenRefresher({
    defaultServerBaseUrl: DEFAULT_CLOUD_AS_ROOT,
    fetchImpl: renewalSignals.fetch((...request) => {
      onSend?.();
      return send(...request);
    }),
    now: auth.clock,
  });
  return new MachineCredentialProvider(new MachineCredentialStore(auth.storeBaseDir, auth.codec), refresher, {
    ...(lock ? { lock } : {}),
    // Presented ONLY for families that store no clientId (`families.legacy`).
    defaultClientId: unrealAdapter.clientId,
    clock: auth.clock,
    onWarning: (message) => verbose(`[credential-provider] ${message}`),
  });
}

/**
 * The sign-in for one command run. Never throws: a sign-in that cannot be used is "no token", the server then refuses the
 * call and the caller says how to sign in. At most one renewal is sent per instance. A store that cannot be locked (a
 * read-only or full disk) counts as busy: a token that is still valid is then used as it is.
 *
 * A renewal that was sent is always finished, up to 35 s past the limit (two requests of at most 15 s: cli-core repeats a
 * failed one once): the server may have rotated the refresh token already, and leaving before the new one is saved signs
 * the machine out.
 */
export class CloudSignIn {
  private readonly provider: MachineCredentialProvider;
  private deadline = 0;
  /** {@link isFor} was asked: the {@link read} after it has the rest of the same time. */
  private begun = false;
  /** The running call sent the refresh token. */
  private sent = false;
  private sends = 0;
  /** The saved sign-in could not be read in time; it is not read again. */
  readTimedOut = false;

  /**
   * `limitMs`: how long a call may wait for the store to be read (at most 60 s) and for its lock, asked when it starts. No
   * renewal is sent after it. `maxLockWaitMs`: how much of it may go into the wait for the lock.
   */
  constructor(
    private readonly auth: MachineAuthOptions = {},
    private readonly limitMs: () => number = () => ACQUIRE_BUDGET,
    maxLockWaitMs: () => number = () => Infinity,
  ) {
    this.provider = createMachineCredentialProvider(auth, {
      lock: new TimedLock(auth.storeBaseDir, () => this.deadline - Date.now(), () => this.sent, maxLockWaitMs),
      onSend: () => {
        this.sent = true;
        this.sends++;
      },
    });
  }

  /** Whether the sign-in was issued by the server of `cloudUrl`: only that server may get it. */
  async isFor(cloudUrl: string): Promise<boolean> {
    if (this.auth.readToken) return true;
    this.deadline = Date.now() + this.limitMs();
    this.begun = true;
    return this.isIssuedBy(cloudUrl, this.readLimit());
  }

  private async isIssuedBy(cloudUrl: string, timeoutMs: number): Promise<boolean> {
    const state = await this.provider.store.readStateAsync({ timeoutMs });
    if (isReadTimeout(state)) this.noteReadTimeout();
    if (state.status === 'unreadable') return false;
    try {
      const issuer = (state.status === 'ok' && state.credentials.serverTarget?.trim()) || DEFAULT_CLOUD_AS_ROOT;
      return new URL(issuer).origin === new URL(cloudUrl).origin;
    } catch {
      return false;
    }
  }

  /** The stored access token for `cloudUrl`, renewed when it is about to expire; undefined when there is no usable one. */
  async read(cloudUrl?: string): Promise<string | undefined> {
    if (this.auth.readToken) return this.auth.readToken();
    return this.call(() => this.provider.getAccessToken({ family: 'plugin', readTimeoutMs: this.readLimit() }), cloudUrl);
  }

  /** The new access token after the server refused the stored one; undefined when it did not work. */
  async renew(cloudUrl?: string): Promise<string | undefined> {
    if (this.auth.readToken) return undefined;
    return this.call(async () => (await this.provider.refresh({ family: 'plugin', readTimeoutMs: this.readLimit() })).accessToken, cloudUrl);
  }

  /** The time a read of the store may take now. */
  private readLimit(): number {
    return Math.max(0, Math.min(SIGN_IN_READ_LIMIT_MS, this.deadline - Date.now()));
  }

  private noteReadTimeout(): void {
    this.readTimedOut = true;
    verbose(SIGN_IN_READ_TIMEOUT_MESSAGE);
  }

  private async call(run: () => Promise<string | undefined>, cloudUrl: string | undefined): Promise<string | undefined> {
    if (this.sends > 0 || this.readTimedOut) return undefined;
    if (!this.begun) this.deadline = Date.now() + this.limitMs();
    this.begun = false;
    try {
      const token = await renewalSignals.run(run);
      // Asked after the token was read: a `login` to another server may have replaced the sign-in since the command started.
      return cloudUrl === undefined || (await this.isIssuedBy(cloudUrl, Math.max(SIGN_IN_RECHECK_MS, this.readLimit()))) ? token : undefined;
    } catch (err) {
      if (isReadTimeout(err)) this.noteReadTimeout();
      verbose(`The ai-game.dev sign-in cannot be used: ${describeErrorWithCause(err)}`);
      return undefined;
    } finally {
      this.sent = false;
    }
  }
}

/** cli-core takes a folder that is not writable for a lock that another process holds, and would wait for it in vain. */
function isWritable(directory: string): boolean {
  try {
    fs.accessSync(directory, fs.constants.W_OK);
    return true;
  } catch (err) {
    return (err as NodeJS.ErrnoException).code === 'ENOENT'; // created with the lock
  }
}

/**
 * A lock whose `withLock` holds another one. cli-core, which saves a renewed sign-in on `process.exit` too, refreshes and
 * releases the lock it was given: both go to the one that is held, or `credentials.lock` would stay behind for 60 s.
 */
export class ForwardingLock extends MachineCredentialLock {
  private inner: MachineCredentialLock | undefined;

  /** `fn` in the hold of the acquired `lock`, which is released after it. */
  protected async hold<T>(lock: MachineCredentialLock, fn: () => T | Promise<T>): Promise<T> {
    this.inner = lock;
    try {
      return await fn();
    } finally {
      this.inner = undefined;
      lock.release();
    }
  }

  override refresh(): boolean {
    return this.inner ? this.inner.refresh() : super.refresh();
  }

  override release(): void {
    if (this.inner) this.inner.release();
    else super.release();
  }
}

/** The lock of the credential store, waited for no longer than `remainingMs` and `maxWaitMs`. Once `sent`, a repeat is always allowed. */
class TimedLock extends ForwardingLock {
  constructor(
    private readonly directory: string | undefined,
    private readonly remainingMs: () => number,
    private readonly sent: () => boolean,
    private readonly maxWaitMs: () => number,
  ) {
    super(directory);
  }

  override async withLock<T>(fn: () => T | Promise<T>): Promise<T> {
    const lock = new MachineCredentialLock(this.directory, { acquireBudgetMs: Math.max(0, Math.min(this.maxWaitMs(), this.remainingMs())), onWarning: verbose });
    const busy = () => new CredentialLockBusyError(this.lockPath, 0);
    if (!isWritable(path.dirname(this.lockPath))) throw busy();
    try {
      await lock.acquire();
    } catch (err) {
      if (err instanceof CredentialLockBusyError) throw err;
      verbose(`Cannot lock the credential store: ${describeErrorWithCause(err)}`);
      throw busy();
    }
    return this.hold(lock, () => {
      if (!this.sent() && this.remainingMs() <= 0) throw busy();
      return fn();
    });
  }
}
