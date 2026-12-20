// `close` — terminate the Unreal Editor process running a given project.
// Process discovery + kill are injectable so the matching logic is unit-
// testable without touching real processes. Library-safe.

import * as fs from 'fs';
import * as path from 'path';
import { execFileSync } from 'child_process';
import { platform } from 'os';
import { commandLineFileArgs, commandLineFlagValues } from '@baizor/gamedev-cli-core';
import { findUProjectFile } from '../utils/project.js';
import { asError } from '../utils/error.js';
import { emitProgress } from './progress.js';
import type { ProgressCallback } from './types.js';

/** The user's locale when it is a UTF-8 one (on macOS also the bare `UTF-8` Terminal sets), else a UTF-8 one of ours. */
export function psEnv(env: NodeJS.ProcessEnv, mac: boolean): NodeJS.ProcessEnv {
  const locale = env.LC_ALL || env.LC_CTYPE || env.LANG || '';
  return (mac ? /utf-?8/i : /\.utf-?8/i).test(locale) ? env : { ...env, LC_ALL: mac ? 'en_US.UTF-8' : 'C.UTF-8' };
}
/**
 * Windows PowerShell writes its own code page, which loses the names in another script: ask for UTF-8 first. Always with
 * `windowsHide` (a console of its own): the setting outlives PowerShell in a shared one, so the user's would stay on UTF-8.
 */
const POWERSHELL_UTF8 = '[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false); ';

export interface RunningProcess {
  pid: number;
  commandLine: string;
}

export interface CloseOptions {
  projectDir?: string;
  os?: NodeJS.Platform;
  /** Injectable process list (defaults to a platform-specific query). */
  listProcessesImpl?: () => RunningProcess[];
  /** Injectable kill (defaults to `process.kill`). */
  killImpl?: (pid: number) => void;
  onProgress?: ProgressCallback;
}

export interface CloseSuccess {
  kind: 'success';
  success: true;
  /** PIDs that were signalled. */
  terminated: number[];
  /** `true` when no matching editor was running. */
  wasRunning: boolean;
  warnings: string[];
}

export interface CloseFailure {
  kind: 'failure';
  success: false;
  warnings: string[];
  error: Error;
}

export type CloseResult = CloseSuccess | CloseFailure;

/**
 * Select EVERY `UnrealEditor` process whose command line references the
 * `.uproject` (or its directory): the editor, and also a game (`-game`,
 * `-server`) or a commandlet of the project, which run the same binary and
 * hold the same compiled modules. Asked before those files change; what a
 * person has open is {@link selectOpenEditors}. Pure — exported for tests.
 */
export function selectEditorProcesses(
  processes: RunningProcess[],
  projectDir: string,
  uprojectPath: string | null,
): RunningProcess[] {
  // Normalize separators so a backslash project path matches a command line
  // written with forward slashes (and vice versa) — UE / shells emit either.
  const norm = (s: string): string => s.toLowerCase().replace(/\\/g, '/');
  const dirNeedle = norm(projectDir);
  const fileNeedle = uprojectPath ? norm(uprojectPath) : null;
  return processes.filter((p) => {
    const cmd = norm(p.commandLine);
    if (!cmd.includes('unrealeditor')) return false;
    if (fileNeedle && cmd.includes(fileNeedle)) return true;
    return containsDirBounded(cmd, dirNeedle);
  });
}

/**
 * The program a command line starts. Without quotes (`ps`) a folder may be called `UnrealEditor 5`, so it is the first
 * path segment `UnrealEditor…` that an argument follows.
 */
function unrealProgram(commandLine: string): string {
  const quoted = /^\s*"[^"]*"/.exec(commandLine);
  if (quoted) return quoted[0];
  const candidates = [...commandLine.matchAll(/(?:^|[\\/\s])UnrealEditor[^\s\\/]*(?=\s|$)/gi)].map((m) => commandLine.slice(0, m.index + m[0].length));
  return candidates.find((c) => /^(?:\s+[-/"]|\s*$)/.test(commandLine.slice(c.length))) ?? candidates[0] ?? '';
}

/** The `.uproject` argument as an unquoted command line writes it, when it holds spaces (its words may look like options). */
function spacedProject(args: string): string | undefined {
  const files = commandLineFileArgs(args, '.uproject').filter((file) => path.isAbsolute(file) && !args.includes(`"${file}"`)).sort((a, b) => b.length - a.length);
  const file = files.find((candidate) => fs.existsSync(candidate)) ?? files.at(-1);
  return file !== undefined && /\s/.test(file) ? file : undefined;
}

/**
 * What an `UnrealEditor` command line runs: the editor (a CLI session's windowless one and a plain console `-Cmd` one
 * too), the project's game, or a `commandlet`: any run with a job that ends by itself, so also automation tests and a
 * console run of a script.
 */
export function unrealProcessKind(commandLine: string): 'editor' | 'game' | 'commandlet' {
  const program = unrealProgram(commandLine);
  const line = commandLine.slice(program.length);
  const project = spacedProject(line);
  // A quoted argument counts as one option or none: a path may hold words that look like options ("D:\\My -game stuff",
  // "-ExecCmds=a -game b").
  const args = (project === undefined ? line : line.split(project).join(' '))
    .replace(/"([^"]*)"/g, (_, text: string) => (text.startsWith('-') ? ` ${text.split(/\s/, 1)[0]} ` : ' '));
  if (/(?:^|\s)-(?:game|server)(?=\s|$)/i.test(args)) return 'game';
  // `-ExecCmds=stat fps,Automation RunTests X`, with the quotes around the value, the whole argument or nothing.
  const execCmds = commandLineFlagValues(line, '-ExecCmds')[0]?.split('"', 1)[0] ?? '';
  if (/(?:^|[,;|])\s*Automation\b/i.test(execCmds) || /(?:^|\s)-(?:run=|ReportExportPath=)/i.test(args)) return 'commandlet';
  const consoleRun = /-Cmd(?:\.exe)?"?\s*$/i.test(program) && /(?:^|\s)-(?:ExecCmds|ExecutePythonScript)=/i.test(args);
  return consoleRun ? 'commandlet' : 'editor';
}

/** The project's open EDITORS among {@link selectEditorProcesses} (a CLI session's windowless one included). */
export function selectOpenEditors(
  processes: RunningProcess[],
  projectDir: string,
  uprojectPath: string | null,
): RunningProcess[] {
  return selectEditorProcesses(processes, projectDir, uprojectPath).filter((p) => unrealProcessKind(p.commandLine) === 'editor');
}

/** A process that holds the project, as a message names it. */
export function describeUnrealProcess(p: RunningProcess): string {
  const kind = unrealProcessKind(p.commandLine);
  return `${kind === 'editor' ? 'the Unreal Editor' : kind === 'game' ? "the project's running game" : 'the Unreal commandlet'} (PID ${p.pid})`;
}

/** "the Unreal Editor (PID 1) and the project's running game (PID 2) use". */
export function describeUse(holders: readonly RunningProcess[]): string {
  const names = holders.map(describeUnrealProcess);
  return names.length === 1 ? `${names[0]} uses` : `${names.slice(0, -1).join(', ')} and ${names.at(-1)} use`;
}

/**
 * True when `cmd` references `dirNeedle` at a path-segment boundary — i.e.
 * the needle is followed by a `/` or the end of the string. Prevents a bare
 * substring match where `/work/MyGame` would also match `/work/MyGame2`.
 * Both inputs are already normalized (lowercased, forward slashes).
 */
function containsDirBounded(cmd: string, dirNeedle: string): boolean {
  let from = 0;
  for (;;) {
    const idx = cmd.indexOf(dirNeedle, from);
    if (idx < 0) return false;
    const after = cmd.charAt(idx + dirNeedle.length);
    if (after === '' || after === '/') return true;
    from = idx + 1;
  }
}

export async function close(opts: CloseOptions = {}): Promise<CloseResult> {
  const warnings: string[] = [];
  try {
    const os = opts.os ?? (platform() as NodeJS.Platform);
    const projectDir = path.resolve(opts.projectDir ?? process.cwd());
    const uprojectPath = findUProjectFile(projectDir);
    if (!uprojectPath) {
      // Without a `.uproject` we'd be forced to match editors by directory
      // alone — and running from an ancestor dir would then terminate every
      // editor under it. Refuse instead of guessing.
      throw new Error(
        `No .uproject found in ${projectDir}; refusing to match editors by directory alone.`,
      );
    }

    emitProgress(opts.onProgress, { phase: 'start', message: `Closing Unreal Editor for ${projectDir}` });

    const processes = opts.listProcessesImpl ? opts.listProcessesImpl() : listProcesses(os);
    // Never the project's running game or a cook: closing the editor must not end them.
    const matches = selectOpenEditors(processes, projectDir, uprojectPath);

    if (matches.length === 0) {
      emitProgress(opts.onProgress, { phase: 'done', message: 'No running editor matched this project.' });
      return { kind: 'success', success: true, terminated: [], wasRunning: false, warnings };
    }

    const kill = opts.killImpl ?? ((pid: number) => process.kill(pid));
    const terminated: number[] = [];
    for (const m of matches) {
      try {
        kill(m.pid);
        terminated.push(m.pid);
      } catch (err) {
        warnings.push(`Failed to terminate PID ${m.pid}: ${asError(err).message}`);
      }
    }

    emitProgress(opts.onProgress, { phase: 'done', message: `Terminated ${terminated.length} process(es).` });
    return { kind: 'success', success: true, terminated, wasRunning: true, warnings };
  } catch (err: unknown) {
    return {
      kind: 'failure',
      success: false,
      warnings,
      error: asError(err),
    };
  }
}

/** Best-effort listing of `UnrealEditor*` processes (pid + command line). Never throws — `[]` on failure. */
export function listProcesses(os: NodeJS.Platform = platform() as NodeJS.Platform): RunningProcess[] {
  try {
    if (os === 'win32') {
      // CIM CommandLine via PowerShell — CSV pid|cmdline.
      const out = execFileSync(
        'powershell',
        [
          '-NoProfile',
          '-NonInteractive',
          '-Command',
          // Filtered by the CIM query itself: no per-process objects for the rest of the system.
          POWERSHELL_UTF8 + "Get-CimInstance Win32_Process -Filter \"Name LIKE 'UnrealEditor%'\" -Property ProcessId,CommandLine | ForEach-Object { \"$($_.ProcessId)|$($_.CommandLine)\" }",
        ],
        { encoding: 'utf-8', timeout: 30000, windowsHide: true },
      );
      return parseProcLines(out, '|');
    }
    const out = execFileSync('ps', ['-axo', 'pid=,command='], { env: psEnv(process.env, os === 'darwin'), encoding: 'utf-8', timeout: 30000 });
    return out
      .split(/\r?\n/)
      .map((line) => line.trim())
      .filter((line) => line.length > 0)
      .map((line) => {
        const sp = line.indexOf(' ');
        const pid = parseInt(line.slice(0, sp), 10);
        return { pid, commandLine: line.slice(sp + 1) };
      })
      .filter((p) => !Number.isNaN(p.pid));
  } catch {
    return [];
  }
}

function parseProcLines(out: string, sep: string): RunningProcess[] {
  return out
    .split(/\r?\n/)
    .map((line) => line.trim())
    .filter((line) => line.length > 0)
    .map((line) => {
      const idx = line.indexOf(sep);
      const pid = parseInt(idx >= 0 ? line.slice(0, idx) : line, 10);
      return { pid, commandLine: idx >= 0 ? line.slice(idx + 1) : '' };
    })
    .filter((p) => !Number.isNaN(p.pid));
}
