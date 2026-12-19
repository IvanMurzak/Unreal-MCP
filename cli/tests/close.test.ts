import { describe, it, expect, afterEach, vi } from 'vitest';
import * as path from 'path';
import { close, describeUnrealProcess, describeUse, psEnv, selectEditorProcesses, selectOpenEditors, unrealProcessKind, type RunningProcess } from '../src/lib/close.js';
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

describe('selectEditorProcesses', () => {
  const projectDir = path.resolve('/work/MyGame');
  const uproject = path.join(projectDir, 'MyGame.uproject');
  const procs: RunningProcess[] = [
    { pid: 1, commandLine: `"C:/UE/UnrealEditor.exe" "${uproject}"` },
    { pid: 2, commandLine: 'chrome.exe --foo' },
    { pid: 3, commandLine: `UnrealEditor.exe "C:/work/MyGame/Other.uproject"` },
    { pid: 4, commandLine: 'notepad.exe MyGame.uproject' },
  ];

  it('matches editor processes referencing the project (.uproject or dir)', () => {
    const matched = selectEditorProcesses(procs, projectDir, uproject);
    const pids = matched.map((p) => p.pid).sort();
    expect(pids).toContain(1);
    expect(pids).toContain(3); // same dir, different uproject
    expect(pids).not.toContain(2);
    expect(pids).not.toContain(4); // not an UnrealEditor process
  });

  it('does not match a sibling directory sharing a prefix', () => {
    const sibling: RunningProcess[] = [
      { pid: 7, commandLine: `UnrealEditor.exe "${path.join(projectDir + '2', 'Other.uproject')}"` },
    ];
    const matched = selectEditorProcesses(sibling, projectDir, uproject);
    expect(matched.map((p) => p.pid)).not.toContain(7);
  });
});

describe('what an UnrealEditor process is', () => {
  it('tells the editor from the project game and a commandlet, whatever the path holds', () => {
    const linux = '/opt/UE/Engine/Binaries/Linux/UnrealEditor', mac = '/Users/Shared/Epic Games/UE_5.7/Engine/Binaries/Mac/UnrealEditor.app/Contents/MacOS/UnrealEditor';
    expect(unrealProcessKind(`${linux} /p/P.uproject`)).toBe('editor');
    expect(unrealProcessKind(`${linux} /p/P.uproject -RenderOffscreen -unattended -notraceserver`)).toBe('editor');
    expect(unrealProcessKind(`${mac} /p/P.uproject -game -windowed`)).toBe('game');
    expect(unrealProcessKind(`${linux} /p/P.uproject -server -log`)).toBe('game');
    expect(unrealProcessKind(`${linux} /p/P.uproject -run=cook`)).toBe('commandlet');
    expect(unrealProcessKind(`${linux}-Cmd /p/P.uproject -ExecCmds=Automation`)).toBe('commandlet');
    expect(unrealProcessKind('"C:\\UE\\UnrealEditor-Cmd.exe" "D:\\p\\P.uproject" -run=cook')).toBe('commandlet');
    expect(unrealProcessKind('"C:\\UE\\UnrealEditor.exe" "D:\\My -game stuff\\P.uproject"')).toBe('editor');
    // Options quoted whole (Node quotes an argument with a space) hide nothing between them.
    expect(unrealProcessKind('"C:\\UE\\UnrealEditor.exe" "D:\\My P\\P.uproject" "-ExecCmds=stat fps" -game "-abslog=C:\\My Logs\\x.log"')).toBe('game');
    expect(unrealProcessKind('"C:\\UE\\UnrealEditor-Win64-DebugGame-Cmd.exe" "D:\\p\\P.uproject" -unattended "-ExecCmds=py x.py"')).toBe('commandlet');
    // `test` runs the plain binary on macOS and Linux.
    expect(unrealProcessKind(`${linux} /p/P.uproject -unattended -nullrhi -ExecCmds=Automation RunTests Project;Quit -ReportExportPath=/r`)).toBe('commandlet');
  });

  it('an automation run is one however its -ExecCmds is quoted and whatever comes before it', () => {
    const exe = '"C:\\UE\\UnrealEditor.exe" "D:\\p\\P.uproject"';
    expect(unrealProcessKind(`${exe} -ExecCmds="Automation RunTests X;Quit"`)).toBe('commandlet');
    expect(unrealProcessKind(`${exe} "-ExecCmds=stat fps,Automation RunTests X;Quit" -log`)).toBe('commandlet');
    expect(unrealProcessKind('/opt/UE/UnrealEditor /p/P.uproject -ExecCmds=stat fps, Automation RunTests X;Quit -log')).toBe('commandlet');
    expect(unrealProcessKind(`${exe} -ExecCmds="stat fps -game"`)).toBe('editor');
    expect(unrealProcessKind(`${exe} -ExecCmds="stat fps" -abslog="D:\\Automation RunTests\\x.log"`)).toBe('editor');
  });

  it('the rows a real Unreal 5.7 gives on Windows, read in a console of its own', async () => {
    const bin = '"C:\\Program Files\\Epic Games\\UE_5.7\\Engine\\Binaries\\Win64\\';
    const rows = [
      `73192|${bin}UnrealEditor.exe" "C:\\Temp\\Игра -game test\\Tiny.uproject" -ExecCmds="Automation List;Quit" -unattended -nullrhi`,
      `80500|${bin}UnrealEditor-Cmd.exe" "C:\\Temp\\My -batchmode -quit game\\Tiny.uproject" -unattended -nullrhi`,
    ];
    const execFileSync = vi.fn((..._args: unknown[]) => rows.join('\r\n'));
    vi.resetModules();
    vi.doMock('child_process', () => ({ execFileSync }));
    try {
      const { listProcesses } = await import('../src/lib/close.js');
      expect(listProcesses('win32').map((p) => [p.pid, unrealProcessKind(p.commandLine)])).toEqual([[73192, 'commandlet'], [80500, 'editor']]);
      // Otherwise the user's own console stays on code page 65001.
      expect(execFileSync.mock.calls[0]![2]).toMatchObject({ windowsHide: true });
    } finally {
      vi.doUnmock('child_process');
      vi.resetModules();
    }
  });

  it('the console binary alone is an editor without a job', () => {
    expect(unrealProcessKind('"C:\\UE\\UnrealEditor-Cmd.exe" "D:\\p\\P.uproject" -unattended -nullrhi')).toBe('editor');
    expect(unrealProcessKind('"C:\\UE\\UnrealEditor-Cmd.exe" "D:\\p\\P.uproject" -ExecutePythonScript="D:\\a b.py"')).toBe('commandlet');
  });

  it('ps prints no quotes: folders with spaces, also ones whose words look like options or the program', () => {
    expect(unrealProcessKind('/opt/UE/UnrealEditor /home/u/My -game stuff/P.uproject')).toBe('editor');
    expect(unrealProcessKind('/opt/UE/UnrealEditor /home/u/My -run=x stuff/P.uproject -game')).toBe('game');
    expect(unrealProcessKind('/opt/UnrealEditor 5/Engine/Binaries/Linux/UnrealEditor-Cmd /p/P.uproject -ExecCmds=py x.py')).toBe('commandlet');
    expect(unrealProcessKind('/opt/UnrealEditor 5/Engine/Binaries/Linux/UnrealEditor /home/UnrealEditor-Cmd files/P.uproject -ExecCmds=py x.py')).toBe('editor');
  });

  it("ps runs in the user's locale when it is UTF-8, in ours otherwise", () => {
    expect(psEnv({ LANG: 'de_DE.UTF-8' }, false)).toEqual({ LANG: 'de_DE.UTF-8' });
    expect(psEnv({ LC_ALL: 'C', LANG: 'de_DE.UTF-8' }, false).LC_ALL).toBe('C.UTF-8');
    expect(psEnv({ LC_CTYPE: 'UTF-8' }, false).LC_ALL).toBe('C.UTF-8'); // a Mac's value forwarded over SSH
    expect(psEnv({ LC_CTYPE: 'UTF-8' }, true)).toEqual({ LC_CTYPE: 'UTF-8' });
    expect(psEnv({}, true).LC_ALL).toBe('en_US.UTF-8');
  });

  it('every process of the project is selected for a file change, only its editors as open', () => {
    const procs: RunningProcess[] = [{ pid: 1, commandLine: '/opt/UnrealEditor /work/G/G.uproject -game' }, { pid: 2, commandLine: '/opt/UnrealEditor /work/G/G.uproject' }];
    expect(selectEditorProcesses(procs, '/work/G', '/work/G/G.uproject').map((p) => p.pid)).toEqual([1, 2]);
    expect(selectOpenEditors(procs, '/work/G', '/work/G/G.uproject').map((p) => p.pid)).toEqual([2]);
    expect(describeUnrealProcess(procs[0]!)).toBe("the project's running game (PID 1)");
    expect(describeUse([procs[0]!])).toBe("the project's running game (PID 1) uses");
    expect(describeUse([procs[1]!, procs[0]!])).toBe("the Unreal Editor (PID 2) and the project's running game (PID 1) use");
  });
});

describe('close', () => {
  it('never ends the running game of the project', async () => {
    const dir = tmp();
    writeUProject(dir, 'MyGame', '5.7');
    const uproject = path.join(dir, 'MyGame.uproject');
    const killed: number[] = [];
    const game = { pid: 98, commandLine: `UnrealEditor.exe "${uproject}" -game` };
    const run = (processes: RunningProcess[]) => close({ projectDir: dir, listProcessesImpl: () => processes, killImpl: (pid) => killed.push(pid) });
    expect(await run([game])).toMatchObject({ kind: 'success', wasRunning: false });
    expect(await run([game, { pid: 99, commandLine: `UnrealEditor.exe "${uproject}"` }])).toMatchObject({ terminated: [99] });
    expect(killed).toEqual([99]);
  });

  it('terminates matched editor processes via injected kill', async () => {
    const dir = tmp();
    writeUProject(dir, 'MyGame', '5.7');
    const killed: number[] = [];
    const r = await close({
      projectDir: dir,
      listProcessesImpl: () => [{ pid: 99, commandLine: `UnrealEditor.exe "${path.join(dir, 'MyGame.uproject')}"` }],
      killImpl: (pid) => killed.push(pid),
    });
    expect(r.kind).toBe('success');
    if (r.kind !== 'success') return;
    expect(r.wasRunning).toBe(true);
    expect(killed).toEqual([99]);
  });

  it('reports wasRunning=false when nothing matches', async () => {
    const dir = tmp();
    writeUProject(dir, 'MyGame', '5.7');
    const r = await close({ projectDir: dir, listProcessesImpl: () => [], killImpl: () => {} });
    expect(r.kind).toBe('success');
    if (r.kind === 'success') expect(r.wasRunning).toBe(false);
  });

  it('refuses (no kill) when the directory has no .uproject', async () => {
    const dir = tmp(); // empty — not an Unreal project
    const killed: number[] = [];
    const r = await close({
      projectDir: dir,
      listProcessesImpl: () => [{ pid: 1, commandLine: `UnrealEditor.exe "${dir}"` }],
      killImpl: (pid) => killed.push(pid),
    });
    expect(r.kind).toBe('failure');
    if (r.kind === 'failure') expect(r.error.message).toContain('.uproject');
    expect(killed).toEqual([]);
  });
});
