import { describe, it, expect } from 'vitest';
import { createUnrealBuildDiagnostics } from '../src/utils/build-diagnostics.js';
import { runUnrealBuildStep } from '../src/utils/unreal-build.js';

describe('Unreal build diagnostics', () => {
  it('keeps a compiler error printed early in a large build instead of the last output', async () => {
    const script = [
      'console.log("Log file: /Users/dev/Library/Application Support/Epic/UnrealBuildTool/Log.txt")',
      'console.log("/p/Source/Game/SpinningActor.cpp:11:38: error: use of undeclared identifier \'RotationSped\'; did you mean \'RotationSpeed\'?")',
      'console.log("   11 |     AddActorLocalRotation(FRotator(0.f, RotationSped * DeltaSeconds, 0.f));")',
      'console.log("/p/Source/Game/SpinningActor.h:18:8: note: \'RotationSpeed\' declared here")',
      'for (let i = 3; i <= 160; i++) console.log(`[${i}/160] Compile [Apple] Filler${i}.cpp`)',
      'console.log("Result: Failed (OtherCompilationError)")',
      'process.exit(6)',
    ].join(';');
    const failure = await runUnrealBuildStep({
      ubtPath: process.execPath, editorTarget: 'TestEditor', uprojectPath: 'Test.uproject', args: ['-e', script],
    }).then(() => undefined, (error: Error) => error);
    expect(failure?.message.split('\n').slice(0, 5)).toEqual([
      'Unreal C++ build failed (exit code 6, Failed (OtherCompilationError)).',
      '1 error:',
      "/p/Source/Game/SpinningActor.cpp:11:38: error: use of undeclared identifier 'RotationSped'; did you mean 'RotationSpeed'?",
      '   11 |     AddActorLocalRotation(FRotator(0.f, RotationSped * DeltaSeconds, 0.f));',
      "/p/Source/Game/SpinningActor.h:18:8: note: 'RotationSpeed' declared here",
    ]);
    expect(failure?.message).toContain("Fix the errors in the project's source files, then build again.");
    expect(failure?.message).toContain('Full build log: /Users/dev/Library/Application Support/Epic/UnrealBuildTool/Log.txt');
    expect(failure?.message).not.toContain('Filler');
  });

  it('recognises MSVC, UHT and linker failures, deduplicated and bounded', () => {
    const d = createUnrealBuildDiagnostics();
    for (const line of [
      "D:\\Game\\Source\\Game\\Spin.cpp(11): error C2065: 'RotationSped': undeclared identifier",
      "D:\\Game\\Source\\Game\\Spin.h(18): Error: Unrecognized type 'FFoo' - type must be a UCLASS, USTRUCT, UENUM, or global delegate.",
      'Module.Game.cpp.obj : error LNK2019: unresolved external symbol "void Foo(void)"',
      "D:\\Game\\Source\\Game\\Spin.cpp(11): error C2065: 'RotationSped': undeclared identifier",
      'D:\\Game\\Source\\Game\\Other.cpp(3): warning C4996: deprecated',
    ]) d.line(line);
    const message = d.message(6, 'tail');
    expect(message).toContain('3 errors:');
    expect(message.match(/C2065/g)).toHaveLength(1);
    expect(message).not.toContain('C4996');
    const many = createUnrealBuildDiagnostics();
    for (let i = 0; i < 100; i++) many.line(`/p/F${i}.cpp:1:1: error: broken ${i}`);
    expect(many.message(6, '')).toMatch(/100 errors:[\s\S]*… 60 more errors in the build log\./);
  });

  it("keeps MSVC's notes, so an error in an engine template names the project's line", () => {
    const d = createUnrealBuildDiagnostics();
    const note = "D:\\Game\\Source\\Game\\Spin.cpp(9,33): note: see reference to function template instantiation 'TUniquePtr<FSpin>'";
    for (const line of [
      "C:\\UE_5.7\\Engine\\Source\\Runtime\\Core\\Public\\Templates\\UniquePtr.h(772,30): error C2280: 'FSpin::FSpin(void)': attempting to reference a deleted function",
      'static_assert(sizeof(T));', // MSVC quotes the source as it is written
      '^',
      note,
      '[3/5] Compile [x64] Other.cpp',
      'D:\\Game\\Source\\Game\\Other.cpp(1): note: not under an error',
    ]) d.line(line);
    const message = d.message(6, '');
    expect(message).toContain(`deleted function\n${note}\nFix the errors`);
  });

  it('gives the errors the room first and keeps both ends of a long chain of notes', () => {
    const d = createUnrealBuildDiagnostics();
    for (let i = 0; i < 12; i++) {
      d.line(`D:\\G\\A.cpp(${i + 1},5): error C2665: 'F': no overloaded function`);
      for (let n = 1; n <= 8; n++) d.line(`C:\\UE\\Engine\\T.h(${n}): note: ${i}-${n} ${'T<'.repeat(500)}`);
    }
    const message = d.message(6, '');
    expect(message).toContain('12 errors:');
    expect(message.match(/error C2665/g)).toHaveLength(12);
    expect(message).not.toContain('more error');
    expect(message).toContain('note: 0-5 ');
    expect(message).not.toContain('note: 0-6 ');
    expect(message).toContain('note: 0-8 ');
    expect(message.length).toBeLessThan(6500);
  });

  it('words toolchain failures without blaming the source and falls back to the raw tail', () => {
    const sdk = createUnrealBuildDiagnostics();
    sdk.line('Platform Mac is not a valid platform to build. Check that the SDK is installed properly.');
    expect(sdk.message(6, 'raw tail', 'then open the editor again')).toContain('Fix the build problem above, then open the editor again.');
    expect(sdk.message(6, 'raw tail')).toContain('Last build output:\nraw tail');
    const unknown = createUnrealBuildDiagnostics();
    unknown.line('Something unexpected');
    expect(unknown.message(1, 'Something unexpected')).toBe(
      'Unreal C++ build failed (exit code 1).\nLast build output:\nSomething unexpected');
  });

  it('ignores linker warnings and shortens an over-long diagnostic instead of dropping it', () => {
    const d = createUnrealBuildDiagnostics();
    d.line("ld: warning: ignoring duplicate libraries: '-lc++'");
    d.line(`/p/A.cpp:1:1: error: ${'T<'.repeat(2000)}`);
    const message = d.message(6, '');
    expect(message).toContain('1 error:');
    expect(message).not.toContain('ld: warning');
    expect(message).toMatch(/\/p\/A\.cpp:1:1: error: (T<)+T?…/);
    expect(message).not.toContain('more error');
  });

  it('keeps the start of a diagnostic line longer than the line buffer', async () => {
    const script = `process.stdout.write("/p/B.cpp:2:3: error: " + "x".repeat(20000) + "\\n"); process.exit(6)`;
    const failure = await runUnrealBuildStep({
      ubtPath: process.execPath, editorTarget: 'TestEditor', uprojectPath: 'Test.uproject', args: ['-e', script],
    }).then(() => undefined, (error: Error) => error);
    expect(failure?.message).toContain('1 error:\n/p/B.cpp:2:3: error: xxx');
  });
});
