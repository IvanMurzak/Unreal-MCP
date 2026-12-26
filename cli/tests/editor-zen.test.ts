import { afterEach, describe, expect, it } from 'vitest';
import * as fs from 'fs';
import * as path from 'path';
import {
  describeZenPortConflict,
  findZenPortHolder,
  lsofListener,
  windowsTasks,
  windowsListener,
  zenPortConflictInLog,
  zenPortConflictOfProject,
} from '../src/lib/editor-zen.js';
import { editorLogPath } from '../src/lib/editor-modal.js';
import { getStatus } from '../src/lib/status.js';
import { waitForReady } from '../src/lib/wait-for-ready.js';
import { sessionFailureMessage } from '../src/lib/session.js';
import { EditorSessionError } from '@baizor/gamedev-cli-core';
import { makeTempDir, rmTempDir, writeUProject } from './helpers.js';

const dirs: string[] = [];
afterEach(() => {
  while (dirs.length) rmTempDir(dirs.pop()!);
});
function tmp(): string {
  const d = makeTempDir();
  dirs.push(d);
  return d;
}

// The engine's wording (ZenServerInterface.cpp, UE 5.5 to 5.9), as an editor log writes it.
const FOUND = '[2026.11.27-09.00.01:000][  0]LogZenServiceInstance: Display: Found existing instance running on port 8558 with different data directory, will attempt shutdown';
const TERMINATE = '[2026.11.27-09.00.01:100][  0]LogZenServiceInstance: Warning: Failed to terminate zenserver process with pid 32088: access denied';
const LAUNCH = "[2026.11.27-09.00.02:000][  0]LogZenServiceInstance: Warning: Failed launch service using executable 'C:/Users/u/AppData/Local/UnrealEngine/Common/Zen/Install/zenserver.exe' on port 8558";
const READINESS = '[2026.11.27-09.00.12:000][  0]LogDerivedDataCache: Warning: ZenLocal: Readiness check failed. It will be deactivated.';
const NO_NODES = "[2026.11.27-09.00.12:100][  0]LogDerivedDataCache: Fatal error: Unable to use default cache graph 'InstalledDerivedDataBackendGraph' because there are no writable nodes available.";
const OK = '[2026.11.27-09.05.00:000][  0]LogDerivedDataCache: Display: ZenLocal: Using ZenServer HTTP service at http://[::1]:8558/ with namespace ue.ddc status: OK!.';

const NETSTAT = [
  'Active Connections',
  '  Proto  Local Address          Foreign Address        State           PID',
  '  TCP    0.0.0.0:135            0.0.0.0:0              LISTENING       1024',
  '  TCP    127.0.0.1:18558        0.0.0.0:0              LISTENING       7',
  '  TCP    127.0.0.1:8558         0.0.0.0:0              LISTENING       32088',
].join('\r\n');
const TASK_OTHER = '"zenserver.exe","32088","Services","0","24,120 K","Unknown","NT AUTHORITY\\NETWORK SERVICE","0:00:00","N/A"';
const TASK_SELF = '"node.exe","100","Console","1","50,000 K","Running","PC\\Ivan","0:00:01","N/A"';

/** A fake `run` for the Windows holder lookup. */
function windowsRun(task: string, netstat = NETSTAT) {
  return (command: string, args: string[]): string | undefined => {
    if (command === 'netstat') return args.includes('TCP') ? netstat : '';
    if (command === 'tasklist') return args[1] === 'PID eq 100' ? TASK_SELF : task;
    return undefined;
  };
}

// Recorded on ivanpc (UE 5.7, editor as NETWORK SERVICE, port 8558 held by another account's zenserver): the editor
// retries every half second.
const REAL_57 = [
  '[2026.11.28-16.26.08:868][  0]LogZenServiceInstance: Found existing instance running on port 8558 with different data directory, will attempt shutdown',
  '[2026.11.28-16.26.08:868][  0]LogZenServiceInstance: Display: Requesting shut down of zenserver process 39204 runnning on effective port 8558',
  "[2026.11.28-16.26.08:868][  0]LogZenServiceState: Warning: Failed opening named event 'Local\\Zen_8558_Shutdown' (err: 5)",
  '[2026.11.28-16.26.08:868][  0]LogZenServiceInstance: Display: Attempting termination of zenserver process with pid 39204',
  '[2026.11.28-16.26.08:868][  0]LogZenServiceState: Warning: Failed to open running process for terminate 39204: 5',
  '[2026.11.28-16.26.08:868][  0]LogZenServiceInstance: Warning: Failed to terminate zenserver process with pid 39204',
  '[2026.11.28-16.26.08:868][  0]LogZenServiceInstance: Warning: Unreal Zen Storage Server Failed to auto launch, failed to shut down currently running service using port 8558',
  '[2026.11.28-16.26.08:868][  0]LogZenServiceInstance: Awaiting ZenServer readiness, waited for 0.000 seconds',
];
const REAL_57_RETRY = REAL_57.map((l) => l.replace('16.26.08:868', '16.26.09:370').replace('0.000 seconds', '0.502 seconds'));

describe('Zen port conflict in the editor log', () => {
  it('reads a real UE 5.7 editor log, each retried line once', () => {
    const finding = zenPortConflictInLog([...REAL_57, ...REAL_57_RETRY].join('\r\n'));
    expect(finding).toEqual({ port: 8558, pid: 39204, fatal: false, accessDenied: true, evidence: [REAL_57[0], REAL_57[4], REAL_57[5], REAL_57[6]] });
    expect(describeZenPortConflict(finding!)).toContain('held by a zenserver (pid 39204), which this editor may not shut down (access denied).');
  });

  it('finds the conflict, its port and the zenserver pid', () => {
    expect(zenPortConflictInLog(['LogInit: Display: start', FOUND, TERMINATE, LAUNCH, READINESS, NO_NODES].join('\n'))).toEqual({
      port: 8558,
      pid: 32088,
      fatal: true,
      evidence: [FOUND, TERMINATE, LAUNCH, READINESS].map((l) => l.trim()),
    });
    // While the editor still waits on its readiness check: not fatal yet.
    expect(zenPortConflictInLog(`${FOUND}\r\n${TERMINATE}`)).toMatchObject({ port: 8558, pid: 32088, fatal: false });
    // The "failed to auto launch" message box names the port.
    expect(zenPortConflictInLog("Unreal Zen Storage Server Failed to auto launch, failed to shut down currently running service using port '8600'"))
      .toMatchObject({ port: 8600, fatal: false });
    expect(zenPortConflictInLog(LAUNCH.replace('8558', '28601'))).toMatchObject({ port: 28601 });
  });

  it('ignores a normal take-over, other Zen failures and a recovered Zen', () => {
    expect(zenPortConflictInLog('LogInit: Display: Engine is initialized.')).toBeUndefined();
    // A stale zenserver the editor shut down: only the "found" line, then Zen works.
    expect(zenPortConflictInLog(`${FOUND}\n${OK}`)).toBeUndefined();
    expect(zenPortConflictInLog(FOUND)).toBeUndefined();
    // A readiness failure without port trouble is some other Zen failure.
    expect(zenPortConflictInLog(`${READINESS}\n${NO_NODES}`)).toBeUndefined();
    expect(zenPortConflictInLog(`${TERMINATE}\n${LAUNCH}\n${OK}`)).toBeUndefined();
    // A later failure after a recovery counts again.
    expect(zenPortConflictInLog(`${OK}\n${TERMINATE}`)).toMatchObject({ pid: 32088 });
    // The engine finished its init past the failure (message dismissed, another DDC node): no conflict.
    const INITIALIZED = '[2026.11.27-09.01.00:000][  0]LogInit: Display: Engine is initialized. Leaving FEngineLoop::Init()';
    expect(zenPortConflictInLog(`${TERMINATE}\n${LAUNCH}\n${INITIALIZED}`)).toBeUndefined();
  });
});

describe('Zen port holder', () => {
  it('parses netstat, tasklist and lsof output', () => {
    expect(windowsListener(NETSTAT, 8558)).toBe(32088);
    expect(windowsListener(NETSTAT, 18558 + 1)).toBeUndefined();
    expect(windowsListener('  TCP    [::1]:8558    [::]:0    LISTENING    55', 8558)).toBe(55);
    // A German Windows: the state column is localized; an established connection is no listener.
    expect(windowsListener('  TCP    127.0.0.1:8558    0.0.0.0:0    ABHÖREN    66', 8558)).toBe(66);
    expect(windowsListener('  TCP    127.0.0.1:8558    127.0.0.1:50000    HERGESTELLT    67', 8558)).toBeUndefined();
    // http.sys listens for a zenserver started with --http httpsys: that pid names no zenserver.
    expect(windowsListener('  TCP    0.0.0.0:8558    0.0.0.0:0    LISTENING    4', 8558)).toBeUndefined();
    expect(windowsTasks(TASK_OTHER)).toEqual([{ pid: 32088, name: 'zenserver.exe', sessionId: 0, user: 'NT AUTHORITY\\NETWORK SERVICE' }]);
    expect(windowsTasks(TASK_OTHER.replace('NT AUTHORITY\\NETWORK SERVICE', 'N/A'))).toEqual([{ pid: 32088, name: 'zenserver.exe', sessionId: 0 }]);
    // A German Windows writes its "N/A" localized: still no account name.
    expect(windowsTasks(TASK_OTHER.replace('NT AUTHORITY\\NETWORK SERVICE', 'Nicht zutreffend'))).toEqual([{ pid: 32088, name: 'zenserver.exe', sessionId: 0 }]);
    // A localized state of two words: the pid is the last column.
    expect(windowsListener('  TCP    127.0.0.1:8558    0.0.0.0:0    EN ESCUCHA    68', 8558)).toBe(68);
    expect(windowsTasks('INFO: No tasks are running which match the specified criteria.')).toEqual([]);
    expect(lsofListener('p4242\nczenserver\nu501\n')).toEqual({ pid: 4242, name: 'zenserver', uid: 501 });
    expect(lsofListener('')).toBeUndefined();
  });

  it('tells another Windows session and account from this one', () => {
    expect(findZenPortHolder(8558, 32088, { os: 'win32', run: windowsRun(TASK_OTHER), selfPid: 100 })).toEqual({
      pid: 32088,
      name: 'zenserver.exe',
      sessionId: 0,
      user: 'NT AUTHORITY\\NETWORK SERVICE',
      otherSession: true,
      otherUser: true,
    });
    // Another account's process, seen without elevation: user hidden.
    const hidden = findZenPortHolder(8558, undefined, { os: 'win32', run: windowsRun(TASK_OTHER.replace('NT AUTHORITY\\NETWORK SERVICE', 'N/A')), selfPid: 100 });
    expect(hidden).toMatchObject({ pid: 32088, otherSession: true, otherUser: true });
    expect(hidden?.user).toBeUndefined();
    // http.sys listens for it and the log names no pid: the one zenserver of another session.
    const httpSys = '  TCP    0.0.0.0:8558    0.0.0.0:0    LISTENING    4';
    expect(findZenPortHolder(8558, undefined, { os: 'win32', run: windowsRun(TASK_OTHER, httpSys), selfPid: 100 })).toMatchObject({ pid: 32088, otherUser: true });
    expect(findZenPortHolder(8558, undefined, { os: 'win32', run: windowsRun(`${TASK_OTHER}\r\n${TASK_OTHER.replace('32088', '32089')}`, httpSys), selfPid: 100 })).toBeUndefined();
    // Nobody listens any more: the log's pid is all there is.
    expect(findZenPortHolder(8558, 32088, { os: 'win32', run: () => undefined })).toEqual({ pid: 32088 });
    expect(findZenPortHolder(8558, undefined, { os: 'linux', run: () => undefined })).toBeUndefined();
    expect(findZenPortHolder(8558, undefined, { os: 'darwin', run: () => 'p77\nczenserver\nu0\n' })).toMatchObject({ pid: 77, name: 'zenserver' });
  });

  it('says what holds the port, what happens and what to do', () => {
    const finding = zenPortConflictInLog(`${TERMINATE}\n${READINESS}`)!;
    const message = describeZenPortConflict(finding, { pid: 32088, name: 'zenserver.exe', sessionId: 0, user: 'NT AUTHORITY\\NETWORK SERVICE', otherSession: true, otherUser: true });
    expect(message).toContain('port 8558 is held by zenserver.exe (pid 32088) of another Windows session (session 0), the account NT AUTHORITY\\NETWORK SERVICE');
    expect(message).toContain('no writable nodes');
    expect(message).toContain('close the other editor or job');
    expect(message).toContain('-ZenDataPath=<dir> -ini:Engine:[Zen.AutoLaunch]:DesiredPort=<free port, not 8558>');
    // No holder found: the log's pid.
    expect(describeZenPortConflict({ ...finding, fatal: false })).toContain('held by a zenserver (pid 32088), which');
    expect(describeZenPortConflict({ ...finding, fatal: false })).toContain('waits on startup');
  });
});

describe('Zen port conflict of a project', () => {
  const holder = () => ({ pid: 32088, name: 'zenserver.exe', otherUser: true });

  function project(log: string) {
    const dir = tmp();
    const uprojectPath = writeUProject(dir, 'Game');
    const info = { projectDir: dir, projectName: 'Game', uprojectPath };
    fs.mkdirSync(path.dirname(editorLogPath(info)), { recursive: true });
    fs.writeFileSync(editorLogPath(info), log);
    return info;
  }

  it('counts the log only while an editor that writes it runs, and only since the CLI launch', () => {
    const p = project(`${TERMINATE}\n${LAUNCH}\n`);
    const running = [{ pid: 9, commandLine: `UnrealEditor.exe "${p.uprojectPath}"` }];
    expect(zenPortConflictOfProject(p, { holder, listEditors: () => running })).toMatchObject({ port: 8558, holder: { pid: 32088 } });
    expect(zenPortConflictOfProject(p, { holder, listEditors: () => [] })).toBeUndefined();
    // Without editors to check (the editor just exited): the log is the last editor's.
    expect(zenPortConflictOfProject(p, { holder })?.message).toContain('pid 32088');
    // The CLI's lease names the running editor, launched after the log was last written: the log is an older run's.
    fs.mkdirSync(path.join(p.projectDir, '.ai-game-dev'), { recursive: true });
    const lease = { pid: 9, nonce: 'n', engine: 'unreal', mode: 'headless', startedAt: new Date(Date.now() + 60_000).toISOString(), ownedBy: 'cli', hostId: 'h' };
    const leaseFile = path.join(p.projectDir, '.ai-game-dev', 'session.json');
    fs.writeFileSync(leaseFile, JSON.stringify(lease));
    expect(zenPortConflictOfProject(p, { holder, listEditors: () => running, logMtime: () => Date.now() })).toBeUndefined();
    expect(zenPortConflictOfProject(p, { holder, listEditors: () => running, logMtime: () => Date.now() + 120_000 })).toBeDefined();
    // Only a failed launch, no zenserver named and none on the port: zenserver would not start, no port conflict.
    const launchOnly = project(`${LAUNCH}\n${READINESS}\n`);
    expect(zenPortConflictOfProject(launchOnly, { holder: () => undefined })).toBeUndefined();
    expect(zenPortConflictOfProject(launchOnly, { holder })).toBeDefined();
    // The holder is looked up only for a conflict.
    let asked = 0;
    const clean = project('LogInit: Display: Engine is initialized.\n');
    expect(zenPortConflictOfProject(clean, { holder: () => (asked++, undefined), listEditors: () => running })).toBeUndefined();
    expect(asked).toBe(0);
  });

  it('status reports it for a running editor', async () => {
    const p = project(`${FOUND}\n${TERMINATE}\n`);
    const running = [{ pid: 9, commandLine: `UnrealEditor.exe "${p.uprojectPath}"` }];
    const r = await getStatus({ projectDir: p.projectDir, noProbe: true, listProcessesImpl: () => running, zenHolderImpl: holder });
    expect(r.editor?.zenPortConflict).toMatchObject({ port: 8558, pid: 32088, holder: { pid: 32088 } });
    expect(r.editor?.zenPortConflict?.message).toContain('The Unreal Editor cannot start its Zen storage server');
    // An editor that answers got past it.
    const ok = (async () => ({ ok: true, status: 200, text: async () => '{"status":"success","structured":{"result":"pong"}}', json: async () => ({}) })) as unknown as typeof fetch;
    const answering = await getStatus({ projectDir: p.projectDir, fetchImpl: ok, listProcessesImpl: () => running, zenHolderImpl: holder });
    expect(answering.reachable).toBe(true);
    expect(answering.editor?.zenPortConflict).toBeUndefined();
    const closed = await getStatus({ projectDir: p.projectDir, noProbe: true, listProcessesImpl: () => [], zenHolderImpl: holder });
    expect(closed.editor?.zenPortConflict).toBeUndefined();
    // A -abslog run writes elsewhere: the project log is not its own.
    const testRun = [{ pid: 10, commandLine: `UnrealEditor-Cmd.exe "${p.uprojectPath}" -abslog=C:/R/editor.log` }];
    const other = await getStatus({ projectDir: p.projectDir, noProbe: true, listProcessesImpl: () => testRun, zenHolderImpl: holder });
    expect(other.editor?.zenPortConflict).toBeUndefined();
  });

  it('wait-for-ready stops at once with the reason', async () => {
    const p = project(`${TERMINATE}\n`);
    const running = [{ pid: 9, commandLine: `UnrealEditor.exe "${p.uprojectPath}"` }];
    const refused = (async () => {
      throw Object.assign(new Error('refused'), { cause: { code: 'ECONNREFUSED' } });
    }) as unknown as typeof fetch;
    let clock = 0;
    const r = await waitForReady({
      projectDir: p.projectDir,
      url: 'http://localhost:5220',
      timeoutMs: 100_000,
      fetchImpl: refused,
      nowImpl: () => clock,
      sleepImpl: async (ms) => {
        clock += ms;
      },
      listProcessesImpl: () => running,
      zenHolderImpl: holder,
    });
    expect(r.kind).toBe('failure');
    if (r.kind !== 'failure') return;
    // Two probes in a row read it (an editor launched just before the wait still shows the previous run's log).
    expect(r.attempts).toBe(2);
    expect(r.zenPortConflict?.pid).toBe(32088);
    expect(r.lastReason).toContain('port 8558 is held by zenserver.exe (pid 32088)');
  });

  it('wait-for-ready ignores a previous run\'s log the new editor replaces, and looks the holder up once', async () => {
    const p = project('');
    const running = [{ pid: 9, commandLine: `UnrealEditor.exe "${p.uprojectPath}"` }];
    const refused = (async () => {
      throw Object.assign(new Error('refused'), { cause: { code: 'ECONNREFUSED' } });
    }) as unknown as typeof fetch;
    let clock = 0;
    const timing = { nowImpl: () => clock, sleepImpl: async (ms: number) => void (clock += ms) };
    // First read: the previous run's conflict; then the new editor's own (healthy) log.
    const logs = [`${TERMINATE}\n`, 'LogInit: Display: starting\n'];
    const replaced = await waitForReady({
      projectDir: p.projectDir, url: 'http://localhost:5220', timeoutMs: 10_000, fetchImpl: refused, ...timing,
      listProcessesImpl: () => running, zenHolderImpl: holder, readLogTail: () => logs.shift() ?? 'LogInit: Display: starting\n',
    });
    expect(replaced.kind).toBe('failure');
    if (replaced.kind !== 'failure') return;
    expect(replaced.zenPortConflict).toBeUndefined();
    expect(replaced.attempts).toBeGreaterThan(2);
    // A failed launch with no zenserver named and none on the port: no conflict, and one lookup for the whole wait.
    let asked = 0;
    clock = 0;
    const launchOnly = await waitForReady({
      projectDir: p.projectDir, url: 'http://localhost:5220', timeoutMs: 10_000, fetchImpl: refused, ...timing,
      listProcessesImpl: () => running, zenHolderImpl: () => (asked++, undefined), readLogTail: () => `${LAUNCH}\n`,
    });
    expect(launchOnly.kind === 'failure' && launchOnly.zenPortConflict).toBeFalsy();
    expect(launchOnly.attempts).toBeGreaterThan(2);
    expect(asked).toBe(1);
  });

  it('status looks the holder up only for an editor that does not answer', async () => {
    const p = project(`${FOUND}\n${TERMINATE}\n`);
    const running = [{ pid: 9, commandLine: `UnrealEditor.exe "${p.uprojectPath}"` }];
    const ok = (async () => ({ ok: true, status: 200, text: async () => '{"status":"success","structured":{"result":"pong"}}', json: async () => ({}) })) as unknown as typeof fetch;
    let asked = 0;
    const r = await getStatus({ projectDir: p.projectDir, fetchImpl: ok, listProcessesImpl: () => running, zenHolderImpl: () => (asked++, holder()) });
    expect(r.reachable).toBe(true);
    expect(asked).toBe(0);
  });

  it('a session failure names the Zen conflict of the editor that exited', () => {
    const p = project(`${TERMINATE}\n${NO_NODES}\n`);
    const err = new EditorSessionError('exited', 'the editor exited before it was ready', { source: 'started' });
    const message = sessionFailureMessage(err, 'http://localhost:5220', p.projectDir, { holder });
    expect(message).toContain('the editor exited before it was ready (local MCP server: http://localhost:5220). The Unreal Editor cannot start its Zen storage server');
    expect(message).toContain(`Editor log: ${editorLogPath(p)}`);
    // Already named by the error: not twice.
    const named = new EditorSessionError('not-ready', describeZenPortConflict(zenPortConflictInLog(TERMINATE)!, holder()), { source: 'started' });
    let asked = 0;
    const once = sessionFailureMessage(named, 'http://localhost:5220', p.projectDir, { holder: () => (asked++, holder()) });
    expect(once.split('cannot start its Zen storage server').length).toBe(2);
    expect(asked).toBe(0);
  });
});

describe('Zen port conflict in an editor session', () => {
  it('fails at once on an editor stuck on its Zen server, and warns once', async () => {
    const { createUnrealSession } = await import('../src/lib/session.js');
    const dir = tmp();
    const uprojectPath = writeUProject(dir, 'Game');
    const info = { projectDir: dir, projectName: 'Game' };
    fs.mkdirSync(path.dirname(editorLogPath(info)), { recursive: true });
    fs.writeFileSync(editorLogPath(info), [...REAL_57, ...REAL_57_RETRY].join('\r\n'));
    const refused = (async () => {
      throw Object.assign(new Error('refused'), { cause: { code: 'ECONNREFUSED' } });
    }) as unknown as typeof fetch;
    const warnings: string[] = [];
    const session = createUnrealSession({
      projectDir: dir,
      connection: { url: 'http://localhost:5199', connectionMode: 'Custom' },
      fetchImpl: refused,
      // An editor the user opened has the project: its log is the current one.
      listProcessesImpl: () => [{ pid: 4242, commandLine: `UnrealEditor.exe "${uprojectPath}"` }],
      processOps: { isAlive: (pid) => pid === 4242, sleep: async () => {} },
      editorBinary: 'UnrealEditor.exe',
      beforeLaunch: async () => {},
      zenHolderImpl: () => ({ pid: 39204, name: 'zenserver.exe', sessionId: 0, otherSession: false, otherUser: true }),
      onWarning: (message) => warnings.push(message),
      readyTimeoutMs: 1000,
    });
    await expect(session.ensure({ mode: 'headless' })).rejects.toThrow('port 8558 is held by zenserver.exe (pid 39204) of another account');
    // The failure says it: no warning besides.
    expect(warnings).toEqual([]);
  });

  it('warns once while it waits for the editor it started, and the failure names it', async () => {
    const { createUnrealSession } = await import('../src/lib/session.js');
    const dir = tmp();
    const uprojectPath = writeUProject(dir, 'Game');
    const info = { projectDir: dir, projectName: 'Game' };
    const refused = (async () => {
      throw Object.assign(new Error('refused'), { cause: { code: 'ECONNREFUSED' } });
    }) as unknown as typeof fetch;
    const alive = new Set<number>();
    const warnings: string[] = [];
    const session = createUnrealSession({
      projectDir: dir,
      connection: { url: 'http://localhost:5199', connectionMode: 'Custom' },
      fetchImpl: refused,
      listProcessesImpl: () => [...alive].map((pid) => ({ pid, commandLine: `UnrealEditor.exe "${uprojectPath}"` })),
      processOps: {
        // The started editor writes a new log that hits the Zen conflict.
        spawnDetached: async () => {
          fs.mkdirSync(path.dirname(editorLogPath(info)), { recursive: true });
          setTimeout(() => fs.writeFileSync(editorLogPath(info), REAL_57.join('\r\n')), 20);
          alive.add(777);
          return 777;
        },
        isAlive: (pid) => alive.has(pid),
        processStart: async (pid) => (alive.has(pid) ? 'start' : undefined),
        sleep: (ms) => new Promise((r) => setTimeout(r, Math.min(ms, 10))),
      },
      editorBinary: 'UnrealEditor.exe',
      beforeLaunch: async () => {},
      zenHolderImpl: () => ({ pid: 39204, name: 'zenserver.exe', otherUser: true }),
      onWarning: (message) => warnings.push(message),
      // The session's process list is reused for 5 s: the started editor shows up after that.
      readyTimeoutMs: 6_500,
    });
    const failure = await session.ensure({ mode: 'headless' }).then(() => undefined, (err: unknown) => err);
    expect(failure).toBeInstanceOf(EditorSessionError);
    expect(warnings).toHaveLength(1);
    expect(warnings[0]).toContain('may not shut down (access denied)');
    expect(sessionFailureMessage(failure, 'http://localhost:5199', dir, { holder: () => ({ pid: 39204 }) })).toContain('cannot start its Zen storage server');
  }, 20_000);
});
