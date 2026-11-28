// An editor that cannot start its Zen storage server because another session's zenserver holds the Zen port (DEV-317).
// An installed engine's DDC needs ZenLocal, the zenserver the editor auto-launches on port 8558 ([Zen.AutoLaunch]).
// When a zenserver of another data dir already listens there, the editor shuts it down; when it may not (another
// Windows session or account: "Failed to terminate zenserver process with pid ..."), ZenLocal stays down and the editor
// waits on a "failed to auto launch" message box or dies with "no writable nodes" — before the plugin loads, so the
// only trace is the editor log. Read from that log (wording of the engine's ZenServerInterface.cpp, UE 5.5 to 5.8),
// plus who holds the port. Library-safe: never prints, never throws.

import { execFileSync } from 'child_process';
import { readSessionLease } from '@baizor/gamedev-cli-core';
import * as fs from 'fs';
import { platform, userInfo } from 'os';
import { editorLogPath, readFileTail } from './editor-modal.js';
import { selectEditorProcesses, type RunningProcess } from './close.js';
import type { UProjectInfo } from '../utils/project.js';

/** The engine's own Zen port (BaseEngine.ini `[Zen.AutoLaunch] DesiredPort`). */
export const ZEN_DEFAULT_PORT = 8558;

/** What the editor log says about a failed Zen start. */
export interface ZenLogFinding {
  /** The Zen port the editor wanted (from the log; {@link ZEN_DEFAULT_PORT} when no line names one). */
  port: number;
  /** The zenserver the editor could not shut down, when the log names it. */
  pid?: number;
  /** The editor gave up: ZenLocal was deactivated or the DDC has no writable nodes (it exits, or waits on a box). */
  fatal: boolean;
  /** Windows refused this editor the right to end that zenserver (`Failed to open running process for terminate <pid>: 5`). */
  accessDenied?: boolean;
  /** The log lines that show it (at most 4, trimmed). */
  evidence: string[];
}

/** The process that listens on the Zen port. */
export interface ZenPortHolder {
  pid: number;
  /** Executable name (e.g. `zenserver.exe`), when readable. */
  name?: string;
  /** The account it runs as, when readable (`undefined`: hidden, e.g. another user's process on Windows without elevation). */
  user?: string;
  /** Windows session number of the holder. */
  sessionId?: number;
  /** It runs in another Windows session than this process, or as another user: this editor may not stop it. */
  otherSession?: boolean;
  otherUser?: boolean;
}

export interface ZenPortConflict extends ZenLogFinding {
  holder?: ZenPortHolder;
  /** One paragraph for the user: what holds the port, what happens to the editor, what to do. */
  message: string;
}

// `port` capture group, when the line has one. Line order follows the editor's attempt.
const PORT_LINES: RegExp[] = [
  /Found existing instance running on port (\d+) with different (?:data directory|run context)/,
  /Failed launch service using executable '[^']*' on port (\d+)/,
  /failed to shut down currently running service using port '?(\d+)/i,
];
const TERMINATE = /Failed to terminate zenserver process with pid (\d+)/;
/** Error 5: ERROR_ACCESS_DENIED (another account's process, or another session's). */
const ACCESS_DENIED = /Failed to open running process for terminate (\d+): 5\b/;
/** The `[2026.11.28-16.26.08:868][  0]` prefix of an editor log line. */
const LOG_PREFIX = /^\[[^\]]*\]\[[^\]]*\]/;
const FATAL = [/ZenLocal: Readiness check failed/, /no writable nodes/];
/**
 * ZenLocal came up after all (e.g. the other zenserver went away), or the engine finished its init past it (the message
 * was dismissed, another DDC node served): no conflict from here on.
 */
const RECOVERED = /ZenLocal: Using ZenServer HTTP service at .*status: OK|LogInit: Display: Engine is initialized/;

/** The Zen start failure in an editor log (the text of one editor run), or `undefined` when Zen is fine or unmentioned. */
export function zenPortConflictInLog(text: string): ZenLogFinding | undefined {
  const lines = text.split(/\r?\n/);
  let start = 0;
  for (let i = lines.length - 1; i >= 0; i--) {
    if (RECOVERED.test(lines[i]!)) {
      start = i + 1;
      break;
    }
  }
  let port: number | undefined;
  let pid: number | undefined;
  let blocked = false;
  let fatal = false;
  let accessDenied = false;
  // The editor retries every half second: each distinct line once.
  const evidence = new Map<string, string>();
  for (const line of lines.slice(start)) {
    const denied = ACCESS_DENIED.exec(line);
    if (denied) {
      accessDenied = true;
      pid ??= Number(denied[1]);
    }
    const terminate = TERMINATE.exec(line);
    const portLine = PORT_LINES.map((re) => re.exec(line)).find((m) => m !== null);
    const isFatal = FATAL.some((re) => re.test(line));
    if (!terminate && !portLine && !isFatal && !denied) continue;
    if (terminate) pid = Number(terminate[1]);
    if (portLine) port ??= Number(portLine[1]);
    // "Found existing instance" alone is the normal take-over of a stale zenserver; a failure line makes it a conflict.
    if (terminate || (portLine && !/Found existing instance/.test(line))) blocked = true;
    if (isFatal) fatal = true;
    const key = line.replace(LOG_PREFIX, '').trim();
    if (evidence.size < 4 && !evidence.has(key)) evidence.set(key, line.trim().slice(0, 240));
  }
  // A readiness failure without any port trouble is some other Zen failure, not this one.
  if (!blocked) return undefined;
  return {
    port: port ?? ZEN_DEFAULT_PORT,
    ...(pid !== undefined ? { pid } : {}),
    fatal,
    ...(accessDenied ? { accessDenied } : {}),
    evidence: [...evidence.values()],
  };
}

export interface ZenHolderDeps {
  os?: NodeJS.Platform;
  /** Runs a command, returns its stdout (`undefined` on failure). */
  run?: (command: string, args: string[]) => string | undefined;
  /** This process (the reference for "another session"). Default `process.pid`. */
  selfPid?: number;
}

function runCommand(command: string, args: string[]): string | undefined {
  try {
    return execFileSync(command, args, { encoding: 'utf-8', timeout: 15_000, windowsHide: true, stdio: ['ignore', 'pipe', 'ignore'] });
  } catch {
    return undefined;
  }
}

/** The process listening on `port` (Windows: `netstat` + `tasklist`; elsewhere `lsof`), or the log's `pidHint`. */
export function findZenPortHolder(port: number, pidHint: number | undefined, deps: ZenHolderDeps = {}): ZenPortHolder | undefined {
  const os = deps.os ?? (platform() as NodeJS.Platform);
  const run = deps.run ?? runCommand;
  const selfPid = deps.selfPid ?? process.pid;
  if (os === 'win32') {
    const self = windowsTasks(run('tasklist', ['/FI', `PID eq ${selfPid}`, '/V', '/FO', 'CSV', '/NH']))[0];
    const pid = windowsListener(run('netstat', ['-ano', '-p', 'TCP']), port)
      ?? windowsListener(run('netstat', ['-ano', '-p', 'TCPv6']), port)
      ?? pidHint;
    let holder: ZenPortHolder | undefined;
    if (pid !== undefined) {
      holder = windowsTasks(run('tasklist', ['/FI', `PID eq ${pid}`, '/V', '/FO', 'CSV', '/NH']))[0] ?? { pid };
    } else {
      // No listener with a pid (http.sys holds the port for it) and none in the log: the one zenserver of another
      // session or account, if there is exactly one.
      const others = windowsTasks(run('tasklist', ['/FI', 'IMAGENAME eq zenserver.exe', '/V', '/FO', 'CSV', '/NH']))
        .filter((t) => self !== undefined && (t.sessionId !== self.sessionId || t.user?.toLowerCase() !== self.user?.toLowerCase()));
      if (others.length === 1) holder = others[0];
    }
    if (holder === undefined) return undefined;
    if (holder.sessionId !== undefined && self?.sessionId !== undefined) holder.otherSession = holder.sessionId !== self.sessionId;
    // A process of another account shows "N/A" to a non-elevated caller: another user, name unknown.
    if (holder.user === undefined && holder.name !== undefined) holder.otherUser = true;
    else if (holder.user !== undefined && self?.user !== undefined) holder.otherUser = holder.user.toLowerCase() !== self.user.toLowerCase();
    return holder;
  }
  const out = run('lsof', ['-nP', `-iTCP:${port}`, '-sTCP:LISTEN', '-Fpcu']);
  const holder = out === undefined ? undefined : lsofListener(out);
  if (holder === undefined) return pidHint === undefined ? undefined : { pid: pidHint };
  const result: ZenPortHolder = { pid: holder.pid, ...(holder.name ? { name: holder.name } : {}) };
  if (holder.uid !== undefined) {
    result.user = uidName(holder.uid);
    const self = currentUid();
    if (self !== undefined) result.otherUser = holder.uid !== self;
  }
  return result;
}

/** {@link findZenPortHolder} (it spawns netstat/tasklist or lsof) looked up once per port and pid. */
export function cachedZenHolder(
  lookup: (port: number, pidHint: number | undefined) => ZenPortHolder | undefined = findZenPortHolder,
): (port: number, pidHint: number | undefined) => ZenPortHolder | undefined {
  const holders = new Map<string, ZenPortHolder | undefined>();
  return (port, pid) => {
    const key = `${port}:${pid ?? ''}`;
    if (!holders.has(key)) holders.set(key, lookup(port, pid));
    return holders.get(key);
  };
}

/** The pid listening on `port` in `netstat -ano` output (not http.sys, which listens for another process). */
export function windowsListener(out: string | undefined, port: number): number | undefined {
  for (const line of out?.split(/\r?\n/) ?? []) {
    const cols = line.trim().split(/\s+/);
    // Proto  Local Address  Foreign Address  State  PID
    // The state column is localized (LISTENING, ABHÖREN, ...): a listener is the row with no foreign end (`*:0`).
    if (cols.length >= 5 && /^TCP/i.test(cols[0]!) && cols[1]!.endsWith(`:${port}`) && /:0$/.test(cols[2]!)) {
      const pid = Number(cols[cols.length - 1]);
      // pid 4 is the kernel's HTTP service (http.sys), which listens for a zenserver started with `--http httpsys`.
      if (Number.isInteger(pid) && pid > 0 && pid !== 4) return pid;
    }
  }
  return undefined;
}

/** The rows of `tasklist /V /FO CSV /NH`: "Image","PID","Session Name","Session#","Mem","Status","User Name",... */
export function windowsTasks(out: string | undefined): ZenPortHolder[] {
  const tasks: ZenPortHolder[] = [];
  for (const line of out?.split(/\r?\n/) ?? []) {
    const cols = [...line.matchAll(/"((?:[^"]|"")*)"/g)].map((m) => m[1]!.replace(/""/g, '"'));
    const pid = Number(cols[1]);
    if (cols.length < 7 || !Number.isInteger(pid) || pid <= 0) continue;
    const session = Number(cols[3]);
    const user = cols[6]!.trim();
    tasks.push({
      pid,
      name: cols[0],
      ...(cols[3] !== '' && Number.isInteger(session) ? { sessionId: session } : {}),
      // `DOMAIN\user`; anything else is the (localized) "N/A" of a process this caller may not inspect.
      ...(user.includes('\\') ? { user } : {}),
    });
  }
  return tasks;
}

/** The first listener in `lsof -F pcu` output. */
export function lsofListener(out: string): { pid: number; name?: string; uid?: number } | undefined {
  let found: { pid: number; name?: string; uid?: number } | undefined;
  for (const line of out.split(/\r?\n/)) {
    const value = line.slice(1);
    if (line.startsWith('p')) {
      if (found) break;
      found = { pid: Number(value) };
    } else if (found && line.startsWith('c')) found.name = value;
    else if (found && line.startsWith('u')) found.uid = Number(value);
  }
  return found && Number.isInteger(found.pid) ? found : undefined;
}

function currentUid(): number | undefined {
  return typeof process.getuid === 'function' ? process.getuid() : undefined;
}

function uidName(uid: number): string {
  try {
    if (uid === userInfo().uid) return userInfo().username;
  } catch {
    /* no user info */
  }
  return `uid ${uid}`;
}

/** The opening of every {@link describeZenPortConflict} message (to tell a text that already carries one). */
export const ZEN_CONFLICT_LEAD = 'The Unreal Editor cannot start its Zen storage server';

/** The user-facing explanation of a Zen port conflict. Pure. */
export function describeZenPortConflict(finding: ZenLogFinding, holder?: ZenPortHolder): string {
  const pid = holder?.pid ?? finding.pid;
  const what = `${holder?.name ?? 'a zenserver'}${pid !== undefined ? ` (pid ${pid})` : ''}`;
  const whose: string[] = [];
  if (holder?.otherSession) whose.push(`another Windows session${holder.sessionId !== undefined ? ` (session ${holder.sessionId})` : ''}`);
  if (holder?.user && holder.otherUser) whose.push(`the account ${holder.user}`);
  else if (holder?.otherUser) whose.push('another account');
  const owner = whose.length > 0 ? ` of ${whose.join(', ')}` : '';
  const state = finding.fatal
    ? 'Without it the editor cannot open its derived data cache: it shows a "failed to auto launch" message or stops with "no writable nodes", and never connects.'
    : 'The editor waits on startup (it may show a "failed to auto launch" message) and never connects.';
  return (
    `${ZEN_CONFLICT_LEAD}: port ${finding.port} is held by ${what}${owner}, ` +
    `which this editor may not shut down${finding.accessDenied ? ' (access denied)' : ''}. ${state} ` +
    'To fix: close the other editor or job that uses that zenserver (or end it as its owner or an administrator), then restart ' +
    `this editor. Or start this editor with its own Zen server: -ZenDataPath=<dir> -ini:Engine:[Zen.AutoLaunch]:DesiredPort=<free port, not ${finding.port}>.`
  );
}

export interface ZenConflictOptions {
  /**
   * The project's running editors that write the project log. Given: the log counts only while one runs (a new editor
   * starts a new log), and for the editor the CLI started (its session lease) only when written since its launch.
   * Omitted: the log is taken as the last editor's (e.g. one that just exited). Asked for only when the log shows a conflict.
   */
  listEditors?: () => readonly RunningProcess[];
  readTail?: (file: string) => string | undefined;
  /** Log mtime (epoch ms); `undefined` when unknown. */
  logMtime?: (file: string) => number | undefined;
  holder?: (port: number, pidHint: number | undefined) => ZenPortHolder | undefined;
}

function fileMtime(file: string): number | undefined {
  try {
    return fs.statSync(file).mtimeMs;
  } catch {
    return undefined;
  }
}

/**
 * The Zen port conflict an editor of `project` reports in the project log (`Saved/Logs/<Project>.log`, where an editor
 * started without `-abslog` writes), with the port's holder (looked up only when the log shows a conflict).
 */
export function zenPortConflictOfProject(
  project: Pick<UProjectInfo, 'projectDir' | 'projectName'>,
  options: ZenConflictOptions = {},
): ZenPortConflict | undefined {
  const file = editorLogPath(project);
  const text = (options.readTail ?? readFileTail)(file);
  const finding = text === undefined ? undefined : zenPortConflictInLog(text);
  if (!finding) return undefined;
  if (options.listEditors) {
    const editors = options.listEditors();
    if (editors.length === 0) return undefined;
    const lease = readSessionLease(project.projectDir);
    if (lease && editors.some((p) => p.pid === lease.pid)) {
      const mtime = (options.logMtime ?? fileMtime)(file);
      if (mtime !== undefined && mtime < Date.parse(lease.startedAt)) return undefined;
    }
  }
  const holder = (options.holder ?? findZenPortHolder)(finding.port, finding.pid);
  // Only a failed launch, no zenserver named in the log and none on the port: zenserver itself would not start
  // (missing, blocked), not a port conflict.
  if (holder === undefined && finding.pid === undefined) return undefined;
  return { ...finding, ...(holder ? { holder } : {}), message: describeZenPortConflict(finding, holder) };
}

/** The project's running editors that write the project log (not a `-abslog` run, e.g. `test`). */
export function editorsWritingProjectLog(
  processes: readonly RunningProcess[],
  project: Pick<UProjectInfo, 'projectDir' | 'uprojectPath'>,
): RunningProcess[] {
  return selectEditorProcesses([...processes], project.projectDir, project.uprojectPath).filter((p) => !/-abslog=/i.test(p.commandLine));
}
