// Copyright (c) 2026 Ivan Murzak. Licensed under the Apache License, Version 2.0.
// See the LICENSE file in the repository root for more information.

#pragma once

#include "CoreMinimal.h"

class FUnrealMcpToolRegistry;

/**
 * The C++ source / script tool family (docs/ARCHITECTURE.md §10 "source family", issue #18).
 *
 * Six kebab-case CORE tools that let an AI scaffold, read, edit, list and compile project C++ and
 * receive a machine-readable build report — the static-compile reinterpretation of Unity-MCP's
 * `Script.*` family. Every file operation is JAILED to the loaded project's `Source/` directory.
 *
 * The jail helper and the compiler-diagnostic parser are exported here (separate from the family's
 * Register entry point in UnrealMcpCoreTools.h) so the Automation specs in the sibling
 * UnrealMcpEditorTests module can exercise them directly, fast and deterministically, without a
 * live editor or a real UBT invoke.
 */
namespace UnrealMcpSourceTools
{
	/** One parsed compiler diagnostic — a single row of the §3 structured build report. */
	struct UNREALMCPEDITOR_API FSourceDiagnostic
	{
		FString File;        // absolute or build-relative source path the compiler reported
		int32 Line = 0;      // 1-based line, 0 when the format carried none
		FString Severity;    // "error" | "warning"
		FString Message;     // the compiler text (code + description), trimmed
	};

	/** Outcome of resolving a caller-supplied path against the project Source/ jail. */
	struct UNREALMCPEDITOR_API FJailedPath
	{
		bool bOk = false;
		FString FullPath;    // canonicalized absolute path (valid only when bOk)
		FString RelPath;     // path relative to the jail root, '/'-separated (valid only when bOk)
		FString Error;       // human-readable reason (valid only when !bOk)
	};

	/** Absolute, normalized jail root = <Project>/Source for the currently loaded project. */
	UNREALMCPEDITOR_API FString GetProjectSourceRoot();

	/**
	 * Canonicalize @p InPath (relative to the jail root, or absolute) and confirm it stays inside the
	 * jail. Rejects `..` traversal and absolute paths that escape, a segment ending in a dot or a space
	 * (Windows drops those when it opens a file), and — best effort — a junction / symlink whose on-disk
	 * target escapes the jail. @p JailRoot lets specs supply a temp root.
	 */
	UNREALMCPEDITOR_API FJailedPath ResolveJailedPath(const FString& JailRoot, const FString& InPath);

	/** Compute the MODULE_API export macro token for a module name (e.g. "MyGame" -> "MYGAME_API"). */
	UNREALMCPEDITOR_API FString ModuleApiMacro(const FString& ModuleName);

	/**
	 * Parse compiler diagnostics out of raw build output (MSVC `file(line): error Cxxxx: msg` and
	 * clang `file:line:col: error: msg` forms). Pure + deterministic: link-stage failures
	 * (`LINK : fatal error LNK....`, which carry no `file(line)`) are intentionally NOT reported as
	 * compiler diagnostics, so a "compiler-clean but the loaded editor DLL is locked" build still
	 * reports zero errors. Duplicate rows are collapsed.
	 */
	UNREALMCPEDITOR_API void ParseDiagnostics(const FString& BuildOutput, TArray<FSourceDiagnostic>& OutDiagnostics);

	/**
	 * Whether this UBT run compiled the code: it succeeded, a compiler reported errors, or it got as far as linking. Otherwise
	 * (UBT did not start, refused the build, or failed before the compiler) zero errors does not mean clean code.
	 */
	UNREALMCPEDITOR_API bool UbtCompiled(int32 ReturnCode, int32 ErrorCount, const FString& Output);

#if PLATFORM_WINDOWS
	/**
	 * While alive, child processes get the .NET runtime the engine ships, as Epic's Build.bat (GetDotnetPath.bat) sets it up;
	 * the editor's own environment is restored after. UnrealBuildTool.exe started directly looks only for a .NET installed on
	 * the machine and exits at once ("You must install .NET to run this application") without one. Does nothing with
	 * UE_USE_SYSTEM_DOTNET=1 (as Build.bat) or an engine without a runtime. The CLI's twin: unrealBuildEnvironment.
	 */
	class UNREALMCPEDITOR_API FScopedEngineDotnet
	{
	public:
		explicit FScopedEngineDotnet(const FString& EngineDir);
		~FScopedEngineDotnet();
		FScopedEngineDotnet(const FScopedEngineDotnet&) = delete;
		FScopedEngineDotnet& operator=(const FScopedEngineDotnet&) = delete;

	private:
		TArray<TPair<FString, FString>> Previous; // name -> value before, empty when it was not set
	};
#endif

	/**
	 * The one-line source-compile (UBT path) summary the agent reads: counts, return code and, when UBT failed, the
	 * line saying why and, for a compiler-clean build, that the running editor does not load the new code. With
	 * @p bReflectionChanged (FindReflectionChangesSince found headers) it does not suggest Live Coding for the change.
	 */
	UNREALMCPEDITOR_API FString DescribeUbtResult(const FString& Target, int32 ErrorCount, int32 WarningCount, int32 ReturnCode,
		double Seconds, const FString& Output, bool bReflectionChanged = false);

	/**
	 * The source-compile sentence for @p Files (FindReflectionChangesSince): Live Coding was skipped because it cannot apply
	 * them, then the rebuild + restart advice unless @p bAdviceGiven (the UBT summary already carries it).
	 */
	UNREALMCPEDITOR_API FString DescribeReflectionChanges(const FString& Target, const TArray<FString>& Files, bool bAdviceGiven);

	/** When this editor process started (UTC). */
	UNREALMCPEDITOR_API FDateTime EditorStartUtc();

	/**
	 * Reflected headers (they include their .generated.h: UCLASS, USTRUCT, UENUM, UPROPERTY, UFUNCTION ...) under
	 * @p SourceRoot changed after @p SinceUtc, relative to the root and sorted: Live Coding cannot apply them, a full build
	 * and an editor restart can.
	 */
	UNREALMCPEDITOR_API TArray<FString> FindReflectionChangesSince(const FString& SourceRoot, const FDateTime& SinceUtc);

	/**
	 * The compiler diagnostics as text lines for the summary (one "<file>(<line>): error: <message>" line each), errors first, at most
	 * @p MaxRows (then "... N more"); empty when there are none. The agent reads the text block, so every error must be
	 * in it, not only in the structured report.
	 */
	UNREALMCPEDITOR_API FString DescribeDiagnostics(const TArray<FSourceDiagnostic>& Diagnostics, int32 MaxRows = 20);

	/** Register the source family into @p Registry (docs/ARCHITECTURE.md §3.3). */
	UNREALMCPEDITOR_API void Register(FUnrealMcpToolRegistry& Registry);
}
