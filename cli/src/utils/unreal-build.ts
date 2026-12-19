import * as fs from 'fs';
import * as path from 'path';
import { spawn } from 'child_process';
import type { Readable } from 'stream';
import type { UbtBuildStep } from '../lib/types.js';
import { createUnrealBuildDiagnostics } from './build-diagnostics.js';

export type DesktopBuildPlatform = 'win32' | 'darwin' | 'linux';

interface DesktopBuildConfig {
  buildEntrySegments: readonly string[];
  targetPlatform: 'Win64' | 'Mac' | 'Linux';
  pluginBinariesDir: 'Win64' | 'Mac' | 'Linux';
  moduleLibraryPattern: RegExp;
}

const BUILD_CONFIG: Record<DesktopBuildPlatform, DesktopBuildConfig> = {
  win32: {
    buildEntrySegments: ['Engine', 'Binaries', 'DotNET', 'UnrealBuildTool', 'UnrealBuildTool.exe'],
    targetPlatform: 'Win64',
    pluginBinariesDir: 'Win64',
    moduleLibraryPattern: /^UnrealEditor-(?:UnrealMcpRuntime|UnrealMcpEditor)\.dll$/i,
  },
  darwin: {
    buildEntrySegments: ['Engine', 'Build', 'BatchFiles', 'Mac', 'Build.sh'],
    targetPlatform: 'Mac',
    pluginBinariesDir: 'Mac',
    moduleLibraryPattern: /^UnrealEditor-(?:UnrealMcpRuntime|UnrealMcpEditor)\.dylib$/i,
  },
  linux: {
    buildEntrySegments: ['Engine', 'Build', 'BatchFiles', 'Linux', 'Build.sh'],
    targetPlatform: 'Linux',
    pluginBinariesDir: 'Linux',
    moduleLibraryPattern: /^UnrealEditor-(?:UnrealMcpRuntime|UnrealMcpEditor)\.so$/i,
  },
};

export function isDesktopBuildPlatform(value: string): value is DesktopBuildPlatform {
  return value === 'win32' || value === 'darwin' || value === 'linux';
}

/**
 * The UBT step that builds the project's editor binaries. A project with C++ builds its own `<Project>Editor` target;
 * a content-only (Blueprint-only) project has no target rules, so UBT fails at once on `<Project>Editor` ("Couldn't
 * find target rules file", exit 8). It builds the engine's `UnrealEditor` target in the project's context
 * (`-project=`) instead, as the editor's own "rebuild the missing modules" does, which builds its project plugins.
 *
 * `-log=` keeps the build off UBT's default log, one file per user for every installed engine: UBT moves the old one
 * away before it takes its per-engine lock, so despite `-WaitMutex` a build fails at once with an `IOException` while
 * another engine version builds any project. (Two builds of one project at once still share its log.)
 * Not in `Saved/Logs`: UBT names its backups like the editor's, whose purge counts them.
 */
export function resolveDesktopBuildStep(input: {
  platform: DesktopBuildPlatform;
  engineRoot: string;
  projectName: string;
  uprojectPath: string;
}): UbtBuildStep {
  const config = BUILD_CONFIG[input.platform];
  const pathApi = input.platform === 'win32' ? path.win32 : path.posix;
  const editorTarget = projectHasNativeCode(path.dirname(input.uprojectPath))
    ? `${input.projectName}Editor`
    : 'UnrealEditor';
  return {
    ubtPath: pathApi.join(input.engineRoot, ...config.buildEntrySegments),
    editorTarget,
    uprojectPath: input.uprojectPath,
    args: [
      editorTarget,
      config.targetPlatform,
      'Development',
      `-project=${input.uprojectPath}`,
      '-WaitMutex',
      `-log=${pathApi.join(pathApi.dirname(input.uprojectPath), 'Saved', 'UnrealBuildTool', 'Log.txt')}`,
    ],
  };
}

export function corePluginNeedsBuild(
  projectDir: string,
  platform: DesktopBuildPlatform,
): boolean {
  const pluginRoot = path.join(projectDir, 'Plugins', 'UnrealMCP');
  if (!fs.existsSync(path.join(pluginRoot, 'UnrealMCP.uplugin'))) return false;
  const config = BUILD_CONFIG[platform];
  const binariesDir = path.join(pluginRoot, 'Binaries', config.pluginBinariesDir);
  if (!fs.existsSync(path.join(binariesDir, 'UnrealEditor.modules'))) return true;
  return !treeHasFileMatching(binariesDir, (name) => config.moduleLibraryPattern.test(name));
}

/**
 * `open --no-build` can start on an earlier build: every editor library of the project, of the core plugin and of the
 * project's other C++ plugins is there and was built for this engine. Otherwise the editor asks to rebuild them, which
 * is the build that just failed. (A disabled plugin that was never built only costs the hint.) Never throws.
 */
export function lastBuildOpens(projectDir: string, engineRoot: string, platform: DesktopBuildPlatform): boolean {
  const plugins = path.join(projectDir, 'Plugins');
  try {
    const engine = readEditorModules(path.join(engineRoot, 'Engine'), platform).buildId;
    return [projectDir, path.join(plugins, 'UnrealMCP'), ...nativePluginDirs(plugins)].every((root) => {
      const { buildId, libraries } = readEditorModules(root, platform);
      return buildId !== undefined && buildId === engine && libraries.every((library) => fs.existsSync(library));
    });
  } catch {
    return false;
  }
}

/** The C++ plugins below a `Plugins` folder, at any depth, as the engine looks for them (through links too). */
function nativePluginDirs(dir: string): string[] {
  const names = fs.readdirSync(dir);
  if (names.some((name) => name.toLowerCase().endsWith('.uplugin'))) return names.includes('Source') ? [dir] : [];
  return names
    .map((name) => path.join(dir, name))
    .filter((child) => fs.statSync(child).isDirectory())
    .flatMap(nativePluginDirs);
}

/** `<root>/Binaries/<platform>/UnrealEditor.modules`: the editor loads only libraries whose `BuildId` is its own. */
function readEditorModules(root: string, platform: DesktopBuildPlatform): { buildId?: string; libraries: string[] } {
  const dir = path.join(root, 'Binaries', BUILD_CONFIG[platform].pluginBinariesDir);
  const text = fs.readFileSync(path.join(dir, 'UnrealEditor.modules'), 'utf-8').replace(/^\uFEFF/, '');
  const { BuildId, Modules } = JSON.parse(text) as { BuildId?: string; Modules?: Record<string, string> };
  return { buildId: BuildId, libraries: Object.values(Modules ?? {}).map((file) => path.join(dir, file)) };
}

export function projectHasNativeCode(projectDir: string): boolean {
  const sourceRoot = path.join(projectDir, 'Source');
  return treeHasFileMatching(
    sourceRoot,
    (name) => name.endsWith('.Build.cs') || name.endsWith('.Target.cs'),
  );
}

export function runUnrealBuildStep(step: UbtBuildStep): Promise<void> {
  const diagnostics = createUnrealBuildDiagnostics();
  return spawnUnrealBuild(step, (line) => diagnostics.line(line)).then(({ code, tail }) => {
    if (code !== 0) throw new Error(diagnostics.message(code, tail));
  });
}

/** How a UBT run ended: its exit code and the last 8 KB of output. */
export interface UnrealBuildExit {
  code: number | null;
  tail: string;
}

/**
 * Hand every line of a child's output stream (without the line break, decoded as UTF-8 across chunk boundaries) to
 * `onLine`; `onText` sees the raw text. The START of an over-long line is kept: a diagnostic's `file:line: error:`
 * prefix comes first.
 */
export function forEachLine(stream: Readable | null | undefined, onLine: (line: string) => void, onText?: (text: string) => void): void {
  if (!stream) return;
  let pending = '';
  stream.setEncoding('utf8');
  stream.on('data', (text: string) => {
    onText?.(text);
    const lines = (pending + text).split(/[\r\n]/);
    pending = (lines.pop() ?? '').slice(0, 8192);
    for (const line of lines) onLine(line);
  });
  stream.on('end', () => {
    if (pending) onLine(pending);
    pending = '';
  });
}

/**
 * The environment Epic's `Build.bat` (`GetDotnetPath.bat`) gives UBT: the .NET runtime the engine ships. We start
 * `UnrealBuildTool.exe` directly (a `.bat` needs `cmd.exe`, whose quoting breaks project paths with `&` or `%`), which
 * looks only for a .NET installed on the machine: without the version it needs (.NET 8 up to UE 5.7, .NET 10 since
 * 5.8) it exits at once with "You must install .NET to run this application".
 * `undefined` when there is nothing to add: `Build.sh` does it itself, the user chose the system's .NET
 * (`UE_USE_SYSTEM_DOTNET=1`, as `Build.bat` allows), or the engine has no runtime of its own.
 */
export function unrealBuildEnvironment(ubtPath: string, env: NodeJS.ProcessEnv = process.env): NodeJS.ProcessEnv | undefined {
  if (!/[\\/]UnrealBuildTool\.exe$/i.test(ubtPath) || env['UE_USE_SYSTEM_DOTNET'] === '1') return undefined;
  // <root>/Engine/Binaries/DotNET/UnrealBuildTool/UnrealBuildTool.exe
  const bundled = path.join(path.dirname(ubtPath), '..', '..', 'ThirdParty', 'DotNet');
  const dotnetRoot = (fs.existsSync(bundled) ? fs.readdirSync(bundled) : [])
    .sort((a, b) => b.localeCompare(a, 'en', { numeric: true }))
    .map((version) => path.join(bundled, version, 'win-x64')) // UnrealBuildTool.exe is an x64 program, on ARM64 too
    .find((dir) => fs.existsSync(path.join(dir, 'dotnet.exe')));
  if (dotnetRoot === undefined) return undefined;
  const pathKey = Object.keys(env).find((key) => key.toUpperCase() === 'PATH') ?? 'PATH';
  return {
    ...env,
    [pathKey]: `${dotnetRoot};${env[pathKey] ?? ''}`,
    DOTNET_ROOT: dotnetRoot,
    DOTNET_ROOT_X64: dotnetRoot,
    DOTNET_MULTILEVEL_LOOKUP: '0',
    DOTNET_ROLL_FORWARD: 'LatestMajor',
  };
}

/**
 * Run UBT and hand every output line (stdout and stderr, without the line break) to `onLine`. Resolves with the exit
 * code (never rejects on a non-zero one); rejects when UBT cannot be started.
 */
export function spawnUnrealBuild(step: UbtBuildStep, onLine: (line: string) => void): Promise<UnrealBuildExit> {
  return new Promise<UnrealBuildExit>((resolve, reject) => {
    const child = spawn(step.ubtPath, step.args, { stdio: ['ignore', 'pipe', 'pipe'], env: unrealBuildEnvironment(step.ubtPath) });
    let tail = '';
    const keepTail = (text: string): void => { tail = (tail + text).slice(-8192); };
    forEachLine(child.stdout, onLine, keepTail);
    forEachLine(child.stderr, onLine, keepTail);
    child.on('error', reject);
    child.on('close', (code) => resolve({ code, tail }));
  });
}

function treeHasFileMatching(
  root: string,
  matches: (fileName: string, fullPath: string) => boolean,
): boolean {
  if (!fs.existsSync(root)) return false;
  const stack: string[] = [root];
  while (stack.length > 0) {
    const dir = stack.pop()!;
    let entries: fs.Dirent[];
    try {
      entries = fs.readdirSync(dir, { withFileTypes: true });
    } catch {
      continue;
    }
    for (const entry of entries) {
      const fullPath = path.join(dir, entry.name);
      if (entry.isDirectory()) {
        stack.push(fullPath);
        continue;
      }
      if (entry.isFile() && matches(entry.name, fullPath)) return true;
    }
  }
  return false;
}
