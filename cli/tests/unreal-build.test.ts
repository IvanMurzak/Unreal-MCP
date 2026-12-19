import { afterEach, beforeEach, describe, it, expect } from 'vitest';
import {
  corePluginNeedsBuild,
  lastBuildOpens,
  projectHasNativeCode,
  resolveDesktopBuildStep,
  unrealBuildEnvironment,
} from '../src/utils/unreal-build.js';
import { makeTempDir, rmTempDir } from './helpers.js';
import * as fs from 'fs';
import * as path from 'path';

describe('unreal-build', () => {
  it('resolves the Windows desktop build step of a C++ project to its <Project>Editor target', () => {
    const dir = makeTempDir();
    try {
      fs.mkdirSync(path.join(dir, 'Source'), { recursive: true });
      fs.writeFileSync(path.join(dir, 'Source', 'MyGameEditor.Target.cs'), '// target', 'utf-8');
      const uprojectPath = path.join(dir, 'MyGame.uproject');
      const step = resolveDesktopBuildStep({ platform: 'win32', engineRoot: 'C:/UE', projectName: 'MyGame', uprojectPath });
      expect(step.ubtPath.replace(/\\/g, '/')).toContain('C:/UE/Engine/Binaries/DotNET/UnrealBuildTool/UnrealBuildTool.exe');
      expect(step.editorTarget).toBe('MyGameEditor');
      expect(step.args).toEqual(['MyGameEditor', 'Win64', 'Development', `-project=${uprojectPath}`, '-WaitMutex', `-log=${path.win32.join(dir, 'Saved', 'UnrealBuildTool', 'Log.txt')}`]);
    } finally {
      rmTempDir(dir);
    }
  });

  it('builds a content-only (Blueprint-only) project with the engine UnrealEditor target and -project=', () => {
    const dir = makeTempDir();
    try {
      // A Source/ folder without target rules (e.g. leftovers) is still content-only.
      fs.mkdirSync(path.join(dir, 'Source'), { recursive: true });
      const uprojectPath = path.join(dir, 'MyGame.uproject');
      const step = resolveDesktopBuildStep({ platform: 'win32', engineRoot: 'C:/UE', projectName: 'MyGame', uprojectPath });
      expect(step.editorTarget).toBe('UnrealEditor');
      expect(step.args).toEqual(['UnrealEditor', 'Win64', 'Development', `-project=${uprojectPath}`, '-WaitMutex', `-log=${path.win32.join(dir, 'Saved', 'UnrealBuildTool', 'Log.txt')}`]);
    } finally {
      rmTempDir(dir);
    }
  });

  it('resolves the macOS desktop build step', () => {
    const step = resolveDesktopBuildStep({
      platform: 'darwin',
      engineRoot: '/UE',
      projectName: 'MyGame',
      uprojectPath: '/Proj/MyGame.uproject',
    });
    expect(step.ubtPath).toBe('/UE/Engine/Build/BatchFiles/Mac/Build.sh');
    expect(step.args[1]).toBe('Mac');
    expect(step.args).toContain('-log=/Proj/Saved/UnrealBuildTool/Log.txt');
  });

  it('resolves the Linux desktop build step', () => {
    const step = resolveDesktopBuildStep({
      platform: 'linux',
      engineRoot: '/UE',
      projectName: 'MyGame',
      uprojectPath: '/Proj/MyGame.uproject',
    });
    expect(step.ubtPath).toBe('/UE/Engine/Build/BatchFiles/Linux/Build.sh');
    expect(step.args[1]).toBe('Linux');
  });

  it('detects native source layout from Build.cs / Target.cs files', () => {
    const dir = makeTempDir();
    try {
      fs.mkdirSync(path.join(dir, 'Source', 'MyGame'), { recursive: true });
      fs.writeFileSync(path.join(dir, 'Source', 'MyGame', 'MyGame.Build.cs'), '// build', 'utf-8');
      expect(projectHasNativeCode(dir)).toBe(true);
    } finally {
      rmTempDir(dir);
    }
  });

  it('detects missing core plugin binaries on macOS and Linux separately', () => {
    const dir = makeTempDir();
    try {
      const pluginDir = path.join(dir, 'Plugins', 'UnrealMCP');
      fs.mkdirSync(pluginDir, { recursive: true });
      fs.writeFileSync(path.join(pluginDir, 'UnrealMCP.uplugin'), '{}', 'utf-8');

      fs.mkdirSync(path.join(pluginDir, 'Binaries', 'Mac'), { recursive: true });
      fs.writeFileSync(path.join(pluginDir, 'Binaries', 'Mac', 'UnrealEditor.modules'), '{}', 'utf-8');
      fs.writeFileSync(path.join(pluginDir, 'Binaries', 'Mac', 'UnrealEditor-UnrealMcpRuntime.dylib'), '', 'utf-8');
      fs.writeFileSync(path.join(pluginDir, 'Binaries', 'Mac', 'UnrealEditor-UnrealMcpEditor.dylib'), '', 'utf-8');
      expect(corePluginNeedsBuild(dir, 'darwin')).toBe(false);

      fs.mkdirSync(path.join(pluginDir, 'Binaries', 'Linux'), { recursive: true });
      fs.writeFileSync(path.join(pluginDir, 'Binaries', 'Linux', 'UnrealEditor.modules'), '{}', 'utf-8');
      expect(corePluginNeedsBuild(dir, 'linux')).toBe(true);
      fs.writeFileSync(path.join(pluginDir, 'Binaries', 'Linux', 'UnrealEditor-UnrealMcpRuntime.so'), '', 'utf-8');
      fs.writeFileSync(path.join(pluginDir, 'Binaries', 'Linux', 'UnrealEditor-UnrealMcpEditor.so'), '', 'utf-8');
      expect(corePluginNeedsBuild(dir, 'linux')).toBe(false);
    } finally {
      rmTempDir(dir);
    }
  });

  describe('the .NET runtime of UnrealBuildTool.exe', () => {
    let root: string;
    beforeEach(() => { root = makeTempDir(); });
    afterEach(() => rmTempDir(root));
    const ubt = (name = 'UnrealBuildTool.exe') => path.join(root, 'Engine', 'Binaries', 'DotNET', 'UnrealBuildTool', name);
    const runtime = (version: string) => path.join(root, 'Engine', 'Binaries', 'ThirdParty', 'DotNet', version, 'win-x64');
    const ship = (version: string) => {
      fs.mkdirSync(runtime(version), { recursive: true });
      fs.writeFileSync(path.join(runtime(version), 'dotnet.exe'), '');
    };

    it('is the newest one the engine ships, whatever the machine has', () => {
      ship('8.0.412');
      ship('10.0');
      fs.mkdirSync(runtime('11.0'), { recursive: true }); // no dotnet.exe in it
      fs.writeFileSync(path.join(path.dirname(path.dirname(runtime('10.0'))), 'NET SDK.tps'), '');
      expect(unrealBuildEnvironment(ubt(), { Path: 'C:\\Windows', DOTNET_ROOT: 'C:\\nothing', KEEP: '1' })).toEqual({
        Path: `${runtime('10.0')};C:\\Windows`,
        DOTNET_ROOT: runtime('10.0'),
        DOTNET_ROOT_X64: runtime('10.0'),
        DOTNET_MULTILEVEL_LOOKUP: '0',
        DOTNET_ROLL_FORWARD: 'LatestMajor',
        KEEP: '1',
      });
    });

    it('is left alone for Build.sh, for UE_USE_SYSTEM_DOTNET=1 and for an engine without one', () => {
      expect(unrealBuildEnvironment(ubt(), {})).toBeUndefined();
      ship('8.0.300');
      expect(unrealBuildEnvironment(ubt(), { UE_USE_SYSTEM_DOTNET: '1' })).toBeUndefined();
      expect(unrealBuildEnvironment(ubt('Build.sh'), {})).toBeUndefined();
      expect(unrealBuildEnvironment(ubt(), {})).toBeDefined();
    });
  });

  describe('lastBuildOpens', () => {
    let dir: string;
    const write = (root: string, buildId: string) => {
      const bin = path.join(dir, root, 'Binaries', 'Win64');
      fs.mkdirSync(bin, { recursive: true });
      fs.writeFileSync(path.join(bin, 'UnrealEditor.modules'), JSON.stringify({ BuildId: buildId, Modules: { M: 'UnrealEditor-M.dll' } }));
      fs.writeFileSync(path.join(bin, 'UnrealEditor-M.dll'), '');
    };
    const opens = () => lastBuildOpens(path.join(dir, 'Game'), path.join(dir, 'UE'), 'win32');
    beforeEach(() => {
      dir = makeTempDir();
      for (const root of ['UE/Engine', 'Game', 'Game/Plugins/UnrealMCP', 'Game/Plugins/Marketplace/Other']) write(root, '47537391');
      fs.mkdirSync(path.join(dir, 'Game/Plugins/Marketplace/Other/Source'));
      fs.mkdirSync(path.join(dir, 'Game/Plugins/ContentOnly'));
      for (const name of ['Marketplace/Other/Other', 'ContentOnly/ContentOnly']) fs.writeFileSync(path.join(dir, 'Game/Plugins', `${name}.uplugin`), '{}');
    });
    afterEach(() => rmTempDir(dir));

    it('is true when every library is there and built for this engine', () => expect(opens()).toBe(true));

    it.each(['Game', 'Game/Plugins/UnrealMCP', 'Game/Plugins/Marketplace/Other'])('is false when %s does not fit', (root) => {
      fs.rmSync(path.join(dir, root, 'Binaries/Win64/UnrealEditor-M.dll'));
      expect(opens()).toBe(false);
      write(root, '43139311'); // another engine
      expect(opens()).toBe(false);
      fs.rmSync(path.join(dir, root, 'Binaries'), { recursive: true }); // never built
      expect(opens()).toBe(false);
    });

    it('is false without the plugin', () => {
      fs.rmSync(path.join(dir, 'Game/Plugins'), { recursive: true });
      expect(opens()).toBe(false);
    });
  });
});
