// Copyright (c) 2026 Ivan Murzak. Licensed under the Apache License, Version 2.0.
// See the LICENSE file in the repository root for more information.

#include "Tools/UnrealMcpSourceTools.h"
#include "UnrealMcpCoreTools.h"
#include "UnrealMcpToolRegistry.h"
#include "UnrealMcpLog.h"

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Misc/Paths.h"
#include "Misc/App.h"
#include "Misc/FileHelper.h"
#include "Internationalization/Regex.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Interfaces/IPluginManager.h"
#include "Interfaces/IProjectManager.h"
#include "Modules/ModuleManager.h"
#include "ProjectDescriptor.h"

#if WITH_UNREAL_MCP_LIVE_CODING
#include "ILiveCodingModule.h"
#include "Modules/ModuleManager.h"
#endif

/**
 * The C++ source / script tool family (docs/ARCHITECTURE.md §10 "source family", issue #18).
 *
 * Six native CORE tools — source-read / source-create-class / source-update / source-delete /
 * source-list / source-compile — declared via the §3.3 builder and run on the game-thread dispatcher
 * (§4). The defining value of the family is source-compile's structured `{file,line,severity,message}`
 * build report (§3): the machine-readable feedback loop an AI iterates against until the code builds.
 *
 * Every file operation is JAILED to the loaded project's `Source/` directory: ResolveJailedPath
 * canonicalizes the caller path, collapses `..`, and rejects anything that escapes (plus a best-effort
 * junction/symlink check). `Plugins/`, `Config/` and engine paths are never reachable.
 *
 * source-compile runs synchronously inside the handler (ARCHITECTURE §4 envisions async-chaining once
 * the registry grows a TFuture handler surface; until then a compile blocks the game thread for its
 * duration — fine for the headless test gate, and a no-op "up to date" build returns in seconds). It
 * prefers Live Coding when the editor is interactive and Live Coding is live, else invokes UBT on the
 * project's Editor target. A loaded editor holds its module DLL, so a plain UBT relink fails to write
 * it — therefore `success` (process return code 0) is reported SEPARATELY from `compileClean`
 * (zero compiler-error diagnostics): the AI feedback loop keys off compiler diagnostics, which are
 * emitted before the link stage and are unaffected by the DLL lock.
 */
namespace UnrealMcpSourceTools
{
	// --- Jail + path helpers --------------------------------------------------------------------

	FString GetProjectSourceRoot()
	{
		FString Root = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / TEXT("Source"));
		FPaths::NormalizeDirectoryName(Root);
		return Root;
	}

	/**
	 * The agent's next step when new C++ cannot go live in this editor session (Live Coding cannot apply it, or the editor
	 * holds the module DLL). The UBT summary carries it; source-compile checks for its "restart required".
	 */
	FString SourceRestartAdvice(const FString& Target)
	{
		return FString::Printf(TEXT("Full build + editor restart required: the editor must close, the project build, and the "
			"editor reopen. With the AI Game Dev app, ask it to restart the editor (editor_connection.connect with restart:true), "
			"which builds the project before opening it; with another client, close the editor, build %s, and reopen it."), *Target);
	}

	bool UbtCompiled(int32 ReturnCode, int32 ErrorCount, const FString& Output)
	{
		// UBT links only what compiled, so a link error (the running editor locks its DLL) still proves a compile.
		return ReturnCode == 0 || ErrorCount > 0 || Output.Contains(TEXT("error LNK"), ESearchCase::CaseSensitive)
			|| Output.Contains(TEXT("linker command failed"), ESearchCase::CaseSensitive);
	}

#if PLATFORM_WINDOWS
	/** The .NET runtime the engine ships for its x64 tools (UnrealBuildTool.exe is x64 on ARM64 too), newest first; empty when it has none. */
	static FString FindEngineDotnetRoot(const FString& EngineDir)
	{
		const FString Bundled = FPaths::ConvertRelativePathToFull(EngineDir / TEXT("Binaries/ThirdParty/DotNet"));
		TArray<FString> Versions;
		IFileManager::Get().FindFiles(Versions, *(Bundled / TEXT("*")), /*Files*/ false, /*Directories*/ true);
		Versions.Sort([](const FString& A, const FString& B)
		{
			TArray<FString> PartsA, PartsB;
			A.ParseIntoArray(PartsA, TEXT("."));
			B.ParseIntoArray(PartsB, TEXT("."));
			for (int32 Index = 0; Index < FMath::Min(PartsA.Num(), PartsB.Num()); ++Index)
			{
				const int32 NumberA = FCString::Atoi(*PartsA[Index]), NumberB = FCString::Atoi(*PartsB[Index]);
				if (NumberA != NumberB)
					return NumberA > NumberB;
			}
			return PartsA.Num() > PartsB.Num();
		});
		for (const FString& Version : Versions)
		{
			FString Root = Bundled / Version / TEXT("win-x64");
			if (FPaths::FileExists(Root / TEXT("dotnet.exe")))
			{
				FPaths::MakePlatformFilename(Root);
				return Root;
			}
		}
		return FString();
	}

	FScopedEngineDotnet::FScopedEngineDotnet(const FString& EngineDir)
	{
		if (FPlatformMisc::GetEnvironmentVariable(TEXT("UE_USE_SYSTEM_DOTNET")) == TEXT("1"))
			return;
		const FString Root = FindEngineDotnetRoot(EngineDir);
		if (Root.IsEmpty())
			return;
		auto Set = [this](const TCHAR* Name, const FString& Value)
		{
			Previous.Emplace(Name, FPlatformMisc::GetEnvironmentVariable(Name));
			FPlatformMisc::SetEnvironmentVar(Name, *Value);
		};
		Set(TEXT("PATH"), Root + TEXT(";") + FPlatformMisc::GetEnvironmentVariable(TEXT("PATH")));
		Set(TEXT("DOTNET_ROOT"), Root);
		Set(TEXT("DOTNET_ROOT_X64"), Root);
		Set(TEXT("DOTNET_MULTILEVEL_LOOKUP"), TEXT("0"));
		Set(TEXT("DOTNET_ROLL_FORWARD"), TEXT("LatestMajor"));
	}

	FScopedEngineDotnet::~FScopedEngineDotnet()
	{
		// A null value removes the variable: one set to an empty string is not the same as none.
		for (const TPair<FString, FString>& Variable : Previous)
			FPlatformMisc::SetEnvironmentVar(*Variable.Key, Variable.Value.IsEmpty() ? nullptr : *Variable.Value);
	}
#endif

	FString DescribeUbtResult(const FString& Target, int32 ErrorCount, int32 WarningCount, int32 ReturnCode, double Seconds, const FString& Output,
		bool bReflectionChanged)
	{
		FString Text = FString::Printf(TEXT("Compile (%s, UBT): %d error(s), %d warning(s); return code %d in %.0fs."),
			*Target, ErrorCount, WarningCount, ReturnCode, Seconds);
		if (ReturnCode == 0)
			return Text;
		// The agent reads this line, not the structured fields: say why UBT stopped and what it means. The most telling
		// line first (UBT's refusal, a fatal or link error), else the last error-looking line that is not a warning.
		TArray<FString> Lines;
		Output.ParseIntoArrayLines(Lines);
		const TCHAR* const DotnetMissing = TEXT(".NET to run this application"); // "You must install [or update] .NET ..."
		const TCHAR* const Telling[] = { TEXT("Unable to build"), DotnetMissing, TEXT("fatal error"), TEXT(": error LNK"), TEXT(": error"), TEXT("ERROR:"), TEXT("Couldn't find target rules"),
			TEXT("Result: Failed") };
		FString Reason;
		for (const TCHAR* Pattern : Telling)
		{
			for (const FString& Raw : Lines)
			{
				const FString Line = Raw.TrimStartAndEnd();
				if (Line.Contains(Pattern) && !Line.Contains(TEXT("warning"), ESearchCase::IgnoreCase))
				{
					Reason = Line.Left(300);
					break;
				}
			}
			if (!Reason.IsEmpty())
				break;
		}
		if (!Reason.IsEmpty())
			Text += FString::Printf(TEXT(" UBT: %s"), *Reason);
		// What a failed build in a running editor means for the code the agent waits for.
		if (Reason.Contains(TEXT("Live Coding is active")))
			Text += FString(TEXT(" Nothing was compiled (UHT checked the headers): UBT cannot build while this editor runs Live Coding. "))
				+ (bReflectionChanged ? TEXT("") : TEXT("A change inside function bodies compiles with source-compile (useLiveCoding true); "))
				+ TEXT("new classes or files and changed UCLASS / USTRUCT / UENUM / UPROPERTY / UFUNCTION declarations need a full build. ")
				+ SourceRestartAdvice(Target);
		else if (Reason.Contains(TEXT("LNK1104")) || Reason.Contains(TEXT("cannot open file")))
			Text += TEXT(" Nothing new is loaded: this running editor holds its module DLL, so new or changed C++ is NOT live "
				"(a Blueprint is live after blueprint-compile). ") + SourceRestartAdvice(Target);
		else if (!UbtCompiled(ReturnCode, ErrorCount, Output))
		{
			Text += TEXT(" The code was NOT compiled, so this says nothing about its errors.");
			if (Reason.Contains(DotnetMissing))
				Text += TEXT(" UnrealBuildTool did not start: it found no .NET it can run on. Use the engine's own (unset UE_USE_SYSTEM_DOTNET; "
					"if it is not set, verify the engine installation in the Epic Games Launcher).");
		}
		return Text;
	}

	/**
	 * The modules of the project's own code this editor has loaded: the .uproject's modules and those of the project's
	 * code plugins, without Unreal-MCP's (UnrealMCP and its UnrealAI* extensions are not the user's code). Their DLLs are
	 * locked, so a plain UBT build of the Editor target compiles them and then fails to link. Built with a hot-reload suffix
	 * (UnrealEditor-<Module>-<n>.dll, -ModuleWithSuffix) they link beside the locked DLLs, so the check (compile and link)
	 * completes in one call; the next normal build cleans the suffixed files up (UBT deletes hot-reload leftovers).
	 * Not -Module: with a suffix UBT then finds the module's unsuffixed outputs up to date and compiles nothing.
	 */
	TArray<FString> LoadedProjectModules()
	{
		TArray<FString> Out;
		auto AddLoaded = [&Out](const TArray<FModuleDescriptor>& Modules)
		{
			for (const FModuleDescriptor& Module : Modules)
			{
				if (FModuleManager::Get().IsModuleLoaded(Module.Name))
					Out.AddUnique(Module.Name.ToString());
			}
		};
		if (const FProjectDescriptor* Project = IProjectManager::Get().GetCurrentProject())
			AddLoaded(Project->Modules);
		for (const TSharedRef<IPlugin>& Plugin : IPluginManager::Get().GetEnabledPlugins())
		{
			const FString& Name = Plugin->GetName();
			if (Plugin->GetLoadedFrom() == EPluginLoadedFrom::Project && Name != TEXT("UnrealMCP") && !Name.StartsWith(TEXT("UnrealAI")))
				AddLoaded(Plugin->GetDescriptor().Modules);
		}
		return Out;
	}

	FString DescribeReflectionChanges(const FString& Target, const TArray<FString>& Files, bool bAdviceGiven)
	{
		constexpr int32 MaxNamed = 5;
		const TArray<FString> Named(Files.GetData(), FMath::Min(Files.Num(), MaxNamed));
		FString Text = FString::Printf(TEXT(" %s changed since the editor started and declare%s reflected types or members "
			"(UCLASS / USTRUCT / UENUM / UPROPERTY / UFUNCTION), which Live Coding cannot add to a running editor"),
			*FString::Join(Named, TEXT(", ")), Files.Num() == 1 ? TEXT("s") : TEXT(""));
		if (Files.Num() > MaxNamed)
			Text += FString::Printf(TEXT(" (and %d more)"), Files.Num() - MaxNamed);
		Text += TEXT(".");
		if (!bAdviceGiven)
			Text += TEXT(" ") + SourceRestartAdvice(Target);
		return Text;
	}

	/**
	 * Wall clock when this module loaded, with the editor: a monotonic-clock difference (FPlatformTime since GStartTime)
	 * stops while macOS / Linux sleep, which would move the start later than it was.
	 */
	static const FDateTime GUnrealMcpSourceToolsLoadUtc = FDateTime::UtcNow();

	FDateTime EditorStartUtc()
	{
		return GUnrealMcpSourceToolsLoadUtc;
	}

	TArray<FString> FindReflectionChangesSince(const FString& SourceRoot, const FDateTime& SinceUtc)
	{
		// Live Coding patches function bodies only: it cannot register a new class or change a reflected type's layout,
		// so a reflected header (UHT makes every one include its .generated.h) changed since the editor started needs a
		// full build.
		TArray<FString> Headers;
		IFileManager::Get().FindFilesRecursive(Headers, *SourceRoot, TEXT("*.h"), /*Files*/ true, /*Directories*/ false);
		TArray<FString> Changed;
		for (const FString& Header : Headers)
		{
			FString Text;
			if (IFileManager::Get().GetTimeStamp(*Header) > SinceUtc && FFileHelper::LoadFileToString(Text, *Header)
				&& Text.Contains(TEXT(".generated.h\""), ESearchCase::CaseSensitive))
			{
				FString Relative = Header;
				FPaths::MakePathRelativeTo(Relative, *(SourceRoot / TEXT("")));
				Changed.Add(Relative);
			}
		}
		Changed.Sort();
		return Changed;
	}

	FString DescribeDiagnostics(const TArray<FSourceDiagnostic>& Diagnostics, int32 MaxRows)
	{
		TArray<const FSourceDiagnostic*> Ordered;
		for (const FSourceDiagnostic& Diag : Diagnostics)
			if (Diag.Severity == TEXT("error"))
				Ordered.Add(&Diag);
		for (const FSourceDiagnostic& Diag : Diagnostics)
			if (Diag.Severity != TEXT("error"))
				Ordered.Add(&Diag);
		FString Text;
		for (int32 Index = 0; Index < Ordered.Num() && Index < MaxRows; ++Index)
		{
			const FSourceDiagnostic& Diag = *Ordered[Index];
			Text += Diag.Line > 0
				? FString::Printf(TEXT("\n%s(%d): %s: %s"), *Diag.File, Diag.Line, *Diag.Severity, *Diag.Message)
				: FString::Printf(TEXT("\n%s: %s: %s"), *Diag.File, *Diag.Severity, *Diag.Message);
		}
		if (Ordered.Num() > MaxRows)
			Text += FString::Printf(TEXT("\n... %d more diagnostic(s)"), Ordered.Num() - MaxRows);
		return Text;
	}

	FString ModuleApiMacro(const FString& ModuleName)
	{
		return ModuleName.ToUpper() + TEXT("_API");
	}

	FJailedPath ResolveJailedPath(const FString& JailRoot, const FString& InPath)
	{
		FJailedPath Out;

		FString Root = FPaths::ConvertRelativePathToFull(JailRoot);
		FPaths::NormalizeDirectoryName(Root);

		FString Cleaned = InPath;
		Cleaned.TrimStartAndEndInline();
		if (Cleaned.IsEmpty())
		{
			Out.Error = TEXT("path is empty.");
			return Out;
		}
		FPaths::NormalizeFilename(Cleaned); // backslashes -> forward slashes

		// Windows drops a trailing dot or space from a path segment when it opens a file, so ".. /x" climbs out although it
		// reads as an ordinary folder name below. Checked before collapsing: UE 5.5/5.6 also strip "./" from the end of a
		// segment there ("Foo./x" becomes "Foox"). The jail root's own segments are not this path's to answer for.
		FString Requested = Cleaned;
		Requested.RemoveFromStart(Root + TEXT("/"));
		TArray<FString> Segments;
		Requested.ParseIntoArray(Segments, TEXT("/"));
		for (const FString& Segment : Segments)
		{
			if (Segment != TEXT("..") && Segment != TEXT(".") && (Segment.EndsWith(TEXT(".")) || Segment.EndsWith(TEXT(" "))))
			{
				Out.Error = FString::Printf(TEXT("'%s' has a path segment ending in a dot or a space."), *InPath);
				return Out;
			}
		}

		const FString Combined = FPaths::IsRelative(Cleaned) ? (Root / Cleaned) : Cleaned;
		FString Full = FPaths::ConvertRelativePathToFull(Combined); // collapses '.' and '..'
		FPaths::NormalizeFilename(Full);

		// Path-level jail: after collapsing traversal, the result must be the root itself or under it.
		if (!Full.Equals(Root, ESearchCase::IgnoreCase) && !FPaths::IsUnderDirectory(Full, Root))
		{
			Out.Error = FString::Printf(TEXT("'%s' escapes the project Source/ jail."), *InPath);
			return Out;
		}

		// Best-effort junction/symlink jail: resolve the deepest EXISTING ancestor's real on-disk path
		// (fixes case and, where the platform supports it, follows reparse points) and re-check
		// containment, so a junction placed INSIDE Source/ that targets outside is still rejected.
		// NOTE: this is a PATH-level check, so a TOCTOU window exists between it and the later file op
		// (a junction could be swapped in after we validate). UE's file API offers no handle-based
		// re-verify, and the documented threat model (a local AI editing project source) accepts it.
		{
			IFileManager& FM = IFileManager::Get();
			FString Existing = Full;
			while (!Existing.Equals(Root, ESearchCase::IgnoreCase)
				&& !FM.FileExists(*Existing) && !FM.DirectoryExists(*Existing))
			{
				const FString Parent = FPaths::GetPath(Existing);
				if (Parent.IsEmpty() || Parent.Equals(Existing, ESearchCase::IgnoreCase))
				{
					break;
				}
				Existing = Parent;
			}
			if (FM.FileExists(*Existing) || FM.DirectoryExists(*Existing))
			{
				FString OnDisk = FPaths::ConvertRelativePathToFull(FM.GetFilenameOnDisk(*Existing));
				FPaths::NormalizeFilename(OnDisk);
				FString RootOnDisk = FPaths::ConvertRelativePathToFull(FM.GetFilenameOnDisk(*Root));
				FPaths::NormalizeFilename(RootOnDisk);
				FPaths::NormalizeDirectoryName(RootOnDisk);
				if (!OnDisk.Equals(RootOnDisk, ESearchCase::IgnoreCase) && !FPaths::IsUnderDirectory(OnDisk, RootOnDisk))
				{
					Out.Error = FString::Printf(TEXT("'%s' resolves through a link that escapes the project Source/ jail."), *InPath);
					return Out;
				}
			}
		}

		Out.FullPath = Full;
		Out.RelPath = Full;
		FPaths::MakePathRelativeTo(Out.RelPath, *(Root + TEXT("/")));

		// Reject NTFS alternate-data-stream syntax ("Foo.cpp:stream"): a ':' in the path RELATIVE to the
		// jail root would otherwise let a write create/read an ADS that survives canonicalization. The
		// drive-letter colon lives in the jail root, not the remainder, so checking RelPath is safe.
		if (Out.RelPath.Contains(TEXT(":")))
		{
			Out.FullPath.Reset();
			Out.RelPath.Reset();
			Out.Error = FString::Printf(TEXT("'%s' contains an illegal ':' (alternate data stream)."), *InPath);
			return Out;
		}

		Out.bOk = true;
		return Out;
	}

	// --- Compiler-diagnostic parser -------------------------------------------------------------

	void ParseDiagnostics(const FString& BuildOutput, TArray<FSourceDiagnostic>& OutDiagnostics)
	{
		OutDiagnostics.Reset();

		TArray<FString> Lines;
		BuildOutput.ParseIntoArrayLines(Lines, /*InCullEmpty*/ false);

		// MSVC:  C:\path\File.cpp(42): error C2065: 'Foo': undeclared identifier
		//        File.cpp(42,5): warning C4101: ...   (newer toolchains may add a column)
		//        File.cpp(1): fatal error C1083: ...   (a missing/typo'd #include — the optional
		//        "fatal " prefix is consumed and the severity normalized to "error")
		// UHT:   File.h(10): Error: Unable to find 'class', ...   (a capital letter and a colon)
		const FRegexPattern MsvcPattern(TEXT("^\\s*(.+?)\\((\\d+)(?:,\\d+)?\\)\\s*:\\s*(?:fatal\\s+)?([Ee]rror|[Ww]arning)(?:\\s+|:\\s*)(.+?)\\s*$"));
		// clang: File.cpp:42:5: error: ...   (also "File.cpp:1:10: fatal error: 'X.h' file not found")
		const FRegexPattern ClangPattern(TEXT("^\\s*(.+?):(\\d+):(?:\\d+:)?\\s*(?:fatal\\s+)?(error|warning):\\s*(.+?)\\s*$"));

		TSet<FString> Seen;
		auto AddMatch = [&OutDiagnostics, &Seen](const FString& File, const FString& LineStr, const FString& Sev, const FString& Msg)
		{
			FSourceDiagnostic D;
			D.File = File;
			D.File.TrimStartAndEndInline();
			D.Line = FCString::Atoi(*LineStr);
			D.Severity = Sev.ToLower();
			D.Message = Msg;
			D.Message.TrimStartAndEndInline();
			const FString Key = FString::Printf(TEXT("%s|%d|%s|%s"), *D.File, D.Line, *D.Severity, *D.Message);
			if (!Seen.Contains(Key))
			{
				Seen.Add(Key);
				OutDiagnostics.Add(MoveTemp(D));
			}
		};

		for (const FString& Line : Lines)
		{
			if (Line.IsEmpty())
			{
				continue;
			}
			FRegexMatcher Msvc(MsvcPattern, Line);
			if (Msvc.FindNext())
			{
				AddMatch(Msvc.GetCaptureGroup(1), Msvc.GetCaptureGroup(2), Msvc.GetCaptureGroup(3), Msvc.GetCaptureGroup(4));
				continue;
			}
			FRegexMatcher Clang(ClangPattern, Line);
			if (Clang.FindNext())
			{
				AddMatch(Clang.GetCaptureGroup(1), Clang.GetCaptureGroup(2), Clang.GetCaptureGroup(3), Clang.GetCaptureGroup(4));
			}
		}
	}

	// --- Local file-op helpers ------------------------------------------------------------------

	static const TCHAR* FileHeaderComment()
	{
		return TEXT("// Copyright (c) 2026 Ivan Murzak. Licensed under the Apache License, Version 2.0.\n")
		       TEXT("// See the LICENSE file in the repository root for more information.\n");
	}

	/** True if @p Name is a legal C++ identifier (so a generated class name can never inject syntax). */
	static bool IsValidIdentifier(const FString& Name)
	{
		if (Name.IsEmpty())
		{
			return false;
		}
		for (int32 Index = 0; Index < Name.Len(); ++Index)
		{
			const TCHAR Ch = Name[Index];
			const bool bAlpha = (Ch >= TEXT('A') && Ch <= TEXT('Z')) || (Ch >= TEXT('a') && Ch <= TEXT('z')) || Ch == TEXT('_');
			const bool bDigit = (Ch >= TEXT('0') && Ch <= TEXT('9'));
			if (!bAlpha && !(bDigit && Index > 0))
			{
				return false;
			}
		}
		return true;
	}

	/** Resolved class-scaffold parameters for one of the supported parent kinds. */
	struct FClassTemplate
	{
		FString Prefix;        // "U" / "A" / "F"
		FString ParentSymbol;  // "UObject" / "AActor" / "UActorComponent" / "" (plain)
		FString ParentHeader;  // include path, empty for plain
		bool bUClass = false;
	};

	static bool ResolveClassTemplate(const FString& InParent, FClassTemplate& Out, FString& OutError)
	{
		const FString P = InParent.TrimStartAndEnd();
		if (P.IsEmpty() || P.Equals(TEXT("UObject"), ESearchCase::IgnoreCase) || P.Equals(TEXT("Object"), ESearchCase::IgnoreCase))
		{
			Out = { TEXT("U"), TEXT("UObject"), TEXT("UObject/NoExportTypes.h"), true };
			return true;
		}
		if (P.Equals(TEXT("AActor"), ESearchCase::IgnoreCase) || P.Equals(TEXT("Actor"), ESearchCase::IgnoreCase))
		{
			Out = { TEXT("A"), TEXT("AActor"), TEXT("GameFramework/Actor.h"), true };
			return true;
		}
		if (P.Equals(TEXT("UActorComponent"), ESearchCase::IgnoreCase) || P.Equals(TEXT("ActorComponent"), ESearchCase::IgnoreCase))
		{
			Out = { TEXT("U"), TEXT("UActorComponent"), TEXT("Components/ActorComponent.h"), true };
			return true;
		}
		if (P.Equals(TEXT("None"), ESearchCase::IgnoreCase) || P.Equals(TEXT("Empty"), ESearchCase::IgnoreCase) || P.Equals(TEXT("Plain"), ESearchCase::IgnoreCase))
		{
			Out = { TEXT("F"), FString(), FString(), false };
			return true;
		}
		OutError = FString::Printf(
			TEXT("Unsupported parentClass '%s'. Supported: UObject, Actor, ActorComponent, None (plain class)."), *InParent);
		return false;
	}

	static FString BuildHeader(const FClassTemplate& Tpl, const FString& ClassName, const FString& ApiMacro)
	{
		const FString Symbol = Tpl.Prefix + ClassName;
		if (Tpl.bUClass)
		{
			return FString::Printf(
				TEXT("%s\n#pragma once\n\n#include \"CoreMinimal.h\"\n#include \"%s\"\n#include \"%s.generated.h\"\n\n")
				TEXT("UCLASS()\nclass %s %s : public %s\n{\n\tGENERATED_BODY()\n};\n"),
				FileHeaderComment(), *Tpl.ParentHeader, *ClassName, *ApiMacro, *Symbol, *Tpl.ParentSymbol);
		}
		return FString::Printf(
			TEXT("%s\n#pragma once\n\n#include \"CoreMinimal.h\"\n\nclass %s %s\n{\n};\n"),
			FileHeaderComment(), *ApiMacro, *Symbol);
	}

	static FString BuildCpp(const FString& ClassName)
	{
		return FString::Printf(TEXT("%s\n#include \"%s.h\"\n"), FileHeaderComment(), *ClassName);
	}

	// --- Tool registration ----------------------------------------------------------------------

	void Register(FUnrealMcpToolRegistry& Registry)
	{
		// source-read ------------------------------------------------------------------------------
		Registry.Tool(TEXT("source-read"))
			.Title(TEXT("Read Source File"))
			.Description(TEXT("Read a project C++/C# source file. 'path' is relative to the project Source/ "
			                  "directory (e.g. 'MyGame/MyActor.cpp') or an absolute path inside it; all access is "
			                  "JAILED to <Project>/Source. Optionally window the result by 1-based 'startLine'/"
			                  "'endLine' (inclusive). The returned text is byte-capped by 'maxBytes' (default "
			                  "262144, hard cap 4194304); 'truncated' reports whether the cap clipped it."))
			.ParamString(TEXT("path"), TEXT("Source file path relative to <Project>/Source (or absolute, inside it)."), EUnrealMcpParamRequirement::Required)
			.ParamInt(TEXT("startLine"), TEXT("1-based first line to return (inclusive). Default 1."))
			.ParamInt(TEXT("endLine"), TEXT("1-based last line to return (inclusive). Default: end of file."))
			.ParamInt(TEXT("maxBytes"), TEXT("Maximum bytes of content to return (1..4194304). Default 262144."))
			.ReadOnlyHint(true).DestructiveHint(false).IdempotentHint(true).OpenWorldHint(false)
			.Handle([](const FUnrealMcpToolCall& Call) -> FUnrealMcpToolResult
			{
				const FString Path = Call.GetString(TEXT("path"));
				if (Path.IsEmpty())
				{
					return FUnrealMcpToolResult::Error(TEXT("'path' is required."));
				}
				const FJailedPath Jailed = ResolveJailedPath(GetProjectSourceRoot(), Path);
				if (!Jailed.bOk)
				{
					return FUnrealMcpToolResult::Error(Jailed.Error);
				}
				if (!FPaths::FileExists(Jailed.FullPath))
				{
					return FUnrealMcpToolResult::Error(FString::Printf(TEXT("No source file at '%s'."), *Jailed.RelPath));
				}

				// Refuse absurdly large files BEFORE reading the whole thing into memory — the byte cap only
				// bounds the RETURNED slice, not the read. 64 MiB is far above any sane source file.
				static constexpr int64 MaxReadableBytes = 64ll * 1024 * 1024;
				const int64 OnDiskSize = IFileManager::Get().FileSize(*Jailed.FullPath);
				if (OnDiskSize > MaxReadableBytes)
				{
					return FUnrealMcpToolResult::Error(FString::Printf(
						TEXT("'%s' is %lld bytes; refusing to read files larger than %lld bytes."),
						*Jailed.RelPath, OnDiskSize, MaxReadableBytes));
				}

				FString Content;
				if (!FFileHelper::LoadFileToString(Content, *Jailed.FullPath))
				{
					return FUnrealMcpToolResult::Error(FString::Printf(TEXT("Failed to read '%s'."), *Jailed.RelPath));
				}

				TArray<FString> AllLines;
				Content.ParseIntoArrayLines(AllLines, /*InCullEmpty*/ false);
				// ParseIntoArrayLines appends a phantom trailing empty element for a newline-terminated
				// file ("A\nB\n" -> ["A","B",""]); drop it so totalLines counts real lines (not lines+1)
				// and the 1-based window below addresses only real lines.
				if (Content.EndsWith(TEXT("\n")) && AllLines.Num() > 0 && AllLines.Last().IsEmpty())
				{
					AllLines.Pop();
				}
				const int32 TotalLines = AllLines.Num();

				const bool bWindowed = Call.Has(TEXT("startLine")) || Call.Has(TEXT("endLine"));
				int32 StartLine = 1;
				int32 EndLine = TotalLines;
				if (bWindowed)
				{
					// Clamp in int64 BEFORE narrowing — a huge value (e.g. 4294967297) would otherwise wrap
					// to a small in-range int32 before the clamp ever ran.
					StartLine = (int32)FMath::Clamp<int64>(Call.GetInt(TEXT("startLine"), 1), 1, FMath::Max(1, TotalLines));
					EndLine = (int32)FMath::Clamp<int64>(Call.GetInt(TEXT("endLine"), TotalLines), StartLine, FMath::Max(1, TotalLines));

					TArray<FString> Window;
					for (int32 Index = StartLine - 1; Index < EndLine && Index < TotalLines; ++Index)
					{
						Window.Add(AllLines[Index]);
					}
					// Rejoin on the file's dominant line ending so a windowed read of a CRLF file returns
					// CRLF (matching an unwindowed read, which returns the raw bytes) instead of silently
					// normalizing to LF. Same detection source-update uses to preserve EOL on a splice.
					const TCHAR* Eol = Content.Contains(TEXT("\r\n")) ? TEXT("\r\n") : TEXT("\n");
					Content = FString::Join(Window, Eol);
				}

				// Byte-cap on the UTF-8 encoding (binary-search the longest prefix that fits).
				const int32 MaxBytes = (int32)FMath::Clamp<int64>(Call.GetInt(TEXT("maxBytes"), 262144), 1, 4194304);
				auto Utf8Len = [](const FString& S) { return FTCHARToUTF8(*S).Length(); };
				bool bTruncated = false;
				if (Utf8Len(Content) > MaxBytes)
				{
					int32 Lo = 0;
					// Every UTF-16 code unit encodes to >=1 UTF-8 byte, so a prefix that fits in MaxBytes
					// bytes can be at most MaxBytes code units long — cap Hi there to avoid converting huge
					// prefixes of a near-cap file to UTF-8 on the game thread during the search.
					int32 Hi = FMath::Min(Content.Len(), MaxBytes);
					while (Lo < Hi)
					{
						const int32 Mid = (Lo + Hi + 1) / 2;
						if (Utf8Len(Content.Left(Mid)) <= MaxBytes) { Lo = Mid; } else { Hi = Mid - 1; }
					}
					// Don't slice between a UTF-16 surrogate pair: if the last kept code unit is a high
					// surrogate (U+D800..U+DBFF) its low half is at index Lo (excluded), so drop it too.
					if (Lo > 0 && Lo < Content.Len())
					{
						const TCHAR Prev = Content[Lo - 1];
						if (Prev >= (TCHAR)0xD800 && Prev <= (TCHAR)0xDBFF) { --Lo; }
					}
					Content = Content.Left(Lo);
					bTruncated = true;
				}

				TSharedPtr<FJsonObject> Structured = MakeShared<FJsonObject>();
				Structured->SetStringField(TEXT("path"), Jailed.RelPath);
				Structured->SetStringField(TEXT("content"), Content);
				Structured->SetNumberField(TEXT("totalLines"), TotalLines);
				Structured->SetNumberField(TEXT("startLine"), StartLine);
				Structured->SetNumberField(TEXT("endLine"), bWindowed ? EndLine : TotalLines);
				Structured->SetNumberField(TEXT("returnedBytes"), Utf8Len(Content));
				Structured->SetBoolField(TEXT("truncated"), bTruncated);
				// The file text itself goes in the text block (raw, not JSON-escaped): it is what the agent asked for.
				const FString Range = bWindowed ? FString::Printf(TEXT(", lines %d-%d"), StartLine, EndLine) : FString();
				FUnrealMcpToolResult Result = FUnrealMcpToolResult::Success(
					FString::Printf(TEXT("Read '%s' (%d line(s)%s%s):\n%s"), *Jailed.RelPath, TotalLines, *Range,
						bTruncated ? TEXT(", truncated") : TEXT(""), *Content),
					Structured);
				Result.bMessageCoversStructured = true;
				return Result;
			});

		// source-create-class ----------------------------------------------------------------------
		Registry.Tool(TEXT("source-create-class"))
			.Title(TEXT("Create C++ Class"))
			.Description(TEXT("Scaffold a new C++ class — header + cpp generated from templates into "
			                  "Source/<module>/, mirroring the editor's 'New C++ Class'. 'className' is the bare "
			                  "name WITHOUT the U/A/F prefix (the prefix is derived from the parent). 'parentClass' "
			                  "is one of: UObject (default), Actor, ActorComponent, None (a plain non-UCLASS class). "
			                  "'module' defaults to the project's primary module. Refuses to overwrite existing "
			                  "files unless 'force':true. All writes are JAILED to <Project>/Source."))
			.ParamString(TEXT("className"), TEXT("Bare class name (no U/A/F prefix), e.g. 'MyActor'."), EUnrealMcpParamRequirement::Required)
			.ParamString(TEXT("parentClass"), TEXT("Parent kind: UObject (default), Actor, ActorComponent, or None."))
			.ParamString(TEXT("module"), TEXT("Target module folder under Source/. Defaults to the project's primary module."))
			.ParamBool(TEXT("force"), TEXT("Overwrite existing header/cpp at the destination. Default false."))
			.ReadOnlyHint(false).DestructiveHint(true).IdempotentHint(false).OpenWorldHint(false)
			.Handle([](const FUnrealMcpToolCall& Call) -> FUnrealMcpToolResult
			{
				const FString ClassName = Call.GetString(TEXT("className"));
				if (!IsValidIdentifier(ClassName))
				{
					return FUnrealMcpToolResult::Error(
						FString::Printf(TEXT("'%s' is not a valid C++ class name (letters/digits/underscore, not leading digit; no prefix)."), *ClassName));
				}
				FString Module = Call.GetString(TEXT("module"));
				if (Module.IsEmpty())
				{
					Module = FApp::GetProjectName();
				}
				if (!IsValidIdentifier(Module))
				{
					return FUnrealMcpToolResult::Error(FString::Printf(TEXT("'%s' is not a valid module name."), *Module));
				}

				FClassTemplate Tpl;
				FString TemplateError;
				if (!ResolveClassTemplate(Call.GetString(TEXT("parentClass")), Tpl, TemplateError))
				{
					return FUnrealMcpToolResult::Error(TemplateError);
				}

				const FString Root = GetProjectSourceRoot();
				const FJailedPath ModuleDir = ResolveJailedPath(Root, Module);
				if (!ModuleDir.bOk)
				{
					return FUnrealMcpToolResult::Error(ModuleDir.Error);
				}
				if (!FPaths::DirectoryExists(ModuleDir.FullPath))
				{
					return FUnrealMcpToolResult::Error(
						FString::Printf(TEXT("Module folder '%s' does not exist under Source/. Create the module first."), *Module));
				}

				const FJailedPath HeaderPath = ResolveJailedPath(Root, Module / (ClassName + TEXT(".h")));
				const FJailedPath CppPath = ResolveJailedPath(Root, Module / (ClassName + TEXT(".cpp")));
				if (!HeaderPath.bOk || !CppPath.bOk)
				{
					return FUnrealMcpToolResult::Error(HeaderPath.bOk ? CppPath.Error : HeaderPath.Error);
				}

				const bool bForce = Call.GetBool(TEXT("force"), false);
				if (!bForce && (FPaths::FileExists(HeaderPath.FullPath) || FPaths::FileExists(CppPath.FullPath)))
				{
					return FUnrealMcpToolResult::Error(
						FString::Printf(TEXT("'%s.h'/'%s.cpp' already exist in module '%s'. Pass 'force':true to overwrite."), *ClassName, *ClassName, *Module));
				}

				const FString ApiMacro = ModuleApiMacro(Module);
				const FString HeaderText = BuildHeader(Tpl, ClassName, ApiMacro);
				const FString CppText = BuildCpp(ClassName);
				if (!FFileHelper::SaveStringToFile(HeaderText, *HeaderPath.FullPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
				{
					return FUnrealMcpToolResult::Error(FString::Printf(TEXT("Failed to write header '%s'."), *HeaderPath.RelPath));
				}
				if (!FFileHelper::SaveStringToFile(CppText, *CppPath.FullPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
				{
					// Roll back the just-written header so the scaffold is effectively atomic — a stranded
					// half-scaffold (header on disk, cpp missing) would otherwise block a clean retry without
					// 'force':true.
					IFileManager::Get().Delete(*HeaderPath.FullPath, /*RequireExists*/ false, /*EvenReadOnly*/ true);
					return FUnrealMcpToolResult::Error(FString::Printf(TEXT("Failed to write cpp '%s'."), *CppPath.RelPath));
				}

				TSharedPtr<FJsonObject> Structured = MakeShared<FJsonObject>();
				Structured->SetStringField(TEXT("className"), Tpl.Prefix + ClassName);
				Structured->SetStringField(TEXT("module"), Module);
				Structured->SetStringField(TEXT("parentClass"), Tpl.bUClass ? Tpl.ParentSymbol : TEXT("(none)"));
				Structured->SetStringField(TEXT("header"), HeaderPath.RelPath);
				Structured->SetStringField(TEXT("cpp"), CppPath.RelPath);
				Structured->SetBoolField(TEXT("isUClass"), Tpl.bUClass);
				return FUnrealMcpToolResult::Success(
					FString::Printf(TEXT("Created %s%s (%s.h + %s.cpp) in module '%s'. Run source-compile (UHT checks the header; while Live Coding is active nothing is compiled); a running editor cannot load a new C++ class (Live Coding cannot add one): it needs a full build with the editor closed (the AI Game Dev app: ask it to restart the editor, editor_connection.connect with restart:true, which builds first). A Blueprint class is usable at once."),
						*Tpl.Prefix, *ClassName, *ClassName, *ClassName, *Module),
					Structured);
			});

		// source-update ----------------------------------------------------------------------------
		Registry.Tool(TEXT("source-update"))
			.Title(TEXT("Update Source File"))
			.Description(TEXT("Replace an existing source file's full contents, or a 1-based inclusive line range. "
			                  "Pass 'content' (the replacement text). Omit 'startLine'/'endLine' to replace the "
			                  "whole file; pass both to splice 'content' over that line range. The file must already "
			                  "exist (use source-create-class for new files). JAILED to <Project>/Source."))
			.ParamString(TEXT("path"), TEXT("Source file path relative to <Project>/Source (or absolute, inside it)."), EUnrealMcpParamRequirement::Required)
			.ParamString(TEXT("content"), TEXT("Replacement text."), EUnrealMcpParamRequirement::Required)
			.ParamInt(TEXT("startLine"), TEXT("1-based first line to replace (inclusive). Requires 'endLine'."))
			.ParamInt(TEXT("endLine"), TEXT("1-based last line to replace (inclusive). Requires 'startLine'."))
			.ReadOnlyHint(false).DestructiveHint(true).IdempotentHint(false).OpenWorldHint(false)
			.Handle([](const FUnrealMcpToolCall& Call) -> FUnrealMcpToolResult
			{
				const FString Path = Call.GetString(TEXT("path"));
				if (Path.IsEmpty())
				{
					return FUnrealMcpToolResult::Error(TEXT("'path' is required."));
				}
				if (!Call.Has(TEXT("content")))
				{
					return FUnrealMcpToolResult::Error(TEXT("'content' is required."));
				}
				const FString NewContent = Call.GetString(TEXT("content"));

				const FJailedPath Jailed = ResolveJailedPath(GetProjectSourceRoot(), Path);
				if (!Jailed.bOk)
				{
					return FUnrealMcpToolResult::Error(Jailed.Error);
				}
				if (!FPaths::FileExists(Jailed.FullPath))
				{
					return FUnrealMcpToolResult::Error(
						FString::Printf(TEXT("No source file at '%s' (use source-create-class to create new files)."), *Jailed.RelPath));
				}

				const bool bRange = Call.Has(TEXT("startLine")) || Call.Has(TEXT("endLine"));
				FString Final;
				FString Mode;
				if (bRange)
				{
					if (!Call.Has(TEXT("startLine")) || !Call.Has(TEXT("endLine")))
					{
						return FUnrealMcpToolResult::Error(TEXT("A line-range update requires BOTH 'startLine' and 'endLine'."));
					}
					FString Existing;
					if (!FFileHelper::LoadFileToString(Existing, *Jailed.FullPath))
					{
						return FUnrealMcpToolResult::Error(FString::Printf(TEXT("Failed to read '%s'."), *Jailed.RelPath));
					}
					// Note: a range splice on a UTF-8-BOM file drops the BOM (LoadFileToString consumes it and
					// the write below forces ForceUTF8WithoutBOM). This is intentional — BOM-less UTF-8 is the
					// project source convention — and consistent with full-file writes, which also emit no BOM.
					// Preserve the file's dominant line ending and trailing newline so a one-line splice
					// produces a one-line diff, not a whole-file CRLF->LF rewrite that drops the final EOL.
					const TCHAR* Eol = Existing.Contains(TEXT("\r\n")) ? TEXT("\r\n") : TEXT("\n");
					const bool bTrailingNewline = Existing.EndsWith(TEXT("\n"));
					TArray<FString> Lines;
					Existing.ParseIntoArrayLines(Lines, /*InCullEmpty*/ false);
					// ParseIntoArrayLines appends a phantom trailing empty element for a newline-terminated
					// file ("A\nB\n" -> ["A","B",""]). Drop it so (a) the addressable range is the real line
					// count and (b) the trailing-EOL re-add below does not double the file's final newline
					// (the phantom would otherwise contribute one EOL via the Join, plus another from bTrailingNewline).
					if (bTrailingNewline && Lines.Num() > 0 && Lines.Last().IsEmpty())
					{
						Lines.Pop();
					}
					// Validate the range in int64 BEFORE narrowing — a huge value (e.g. 4294967297) would
					// otherwise wrap to a small in-range int32 and silently splice the WRONG lines. A silent
					// mis-edit on the write path is worse than the read path's over-read, so reject here.
					const int64 StartLine64 = Call.GetInt(TEXT("startLine"), 1);
					const int64 EndLine64 = Call.GetInt(TEXT("endLine"), 1);
					if (StartLine64 < 1 || EndLine64 < StartLine64 || StartLine64 > Lines.Num() || EndLine64 > Lines.Num())
					{
						return FUnrealMcpToolResult::Error(FString::Printf(
							TEXT("Invalid line range [%lld..%lld] for '%s' (%d line(s))."), StartLine64, EndLine64, *Jailed.RelPath, Lines.Num()));
					}
					const int32 StartLine = (int32)StartLine64;
					const int32 EndLine = (int32)EndLine64;
					TArray<FString> Replacement;
					NewContent.ParseIntoArrayLines(Replacement, /*InCullEmpty*/ false);
					// Mirror the phantom-trailing-empty drop on the REPLACEMENT side: a newline-terminated
					// 'content' ("X2\n" -> ["X2",""]) would otherwise contribute its own EOL via the Join
					// below AND re-add the file's trailing EOL, splicing a spurious blank line per edit (the
					// same accumulation bug fixed above for the existing file's lines). AI callers very
					// commonly send newline-terminated content, so guard the write path symmetrically.
					if (NewContent.EndsWith(TEXT("\n")) && Replacement.Num() > 0 && Replacement.Last().IsEmpty())
					{
						Replacement.Pop();
					}
					TArray<FString> Result;
					Result.Append(Lines.GetData(), StartLine - 1);
					Result.Append(Replacement);
					for (int32 Index = EndLine; Index < Lines.Num(); ++Index)
					{
						Result.Add(Lines[Index]);
					}
					Final = FString::Join(Result, Eol);
					if (bTrailingNewline)
					{
						Final += Eol;
					}
					Mode = FString::Printf(TEXT("range [%d..%d]"), StartLine, EndLine);
				}
				else
				{
					Final = NewContent;
					Mode = TEXT("full");
				}

				if (!FFileHelper::SaveStringToFile(Final, *Jailed.FullPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
				{
					return FUnrealMcpToolResult::Error(FString::Printf(TEXT("Failed to write '%s'."), *Jailed.RelPath));
				}

				TSharedPtr<FJsonObject> Structured = MakeShared<FJsonObject>();
				Structured->SetStringField(TEXT("path"), Jailed.RelPath);
				Structured->SetStringField(TEXT("mode"), bRange ? TEXT("range") : TEXT("full"));
				Structured->SetNumberField(TEXT("bytesWritten"), FTCHARToUTF8(*Final).Length());
				return FUnrealMcpToolResult::Success(
					FString::Printf(TEXT("Updated '%s' (%s)."), *Jailed.RelPath, *Mode), Structured);
			});

		// source-delete ----------------------------------------------------------------------------
		Registry.Tool(TEXT("source-delete"))
			.Title(TEXT("Delete Source File"))
			.Description(TEXT("Delete a source file. JAILED to <Project>/Source — refuses directories and any path "
			                  "outside the jail. Destructive and not undoable from MCP."))
			.ParamString(TEXT("path"), TEXT("Source file path relative to <Project>/Source (or absolute, inside it)."), EUnrealMcpParamRequirement::Required)
			.ReadOnlyHint(false).DestructiveHint(true).IdempotentHint(true).OpenWorldHint(false)
			.Handle([](const FUnrealMcpToolCall& Call) -> FUnrealMcpToolResult
			{
				const FString Path = Call.GetString(TEXT("path"));
				if (Path.IsEmpty())
				{
					return FUnrealMcpToolResult::Error(TEXT("'path' is required."));
				}
				const FJailedPath Jailed = ResolveJailedPath(GetProjectSourceRoot(), Path);
				if (!Jailed.bOk)
				{
					return FUnrealMcpToolResult::Error(Jailed.Error);
				}
				if (FPaths::DirectoryExists(Jailed.FullPath))
				{
					return FUnrealMcpToolResult::Error(
						FString::Printf(TEXT("'%s' is a directory; source-delete only removes files."), *Jailed.RelPath));
				}
				if (!FPaths::FileExists(Jailed.FullPath))
				{
					return FUnrealMcpToolResult::Error(FString::Printf(TEXT("No source file at '%s'."), *Jailed.RelPath));
				}
				if (!IFileManager::Get().Delete(*Jailed.FullPath, /*RequireExists*/ false, /*EvenReadOnly*/ true))
				{
					return FUnrealMcpToolResult::Error(FString::Printf(TEXT("Failed to delete '%s'."), *Jailed.RelPath));
				}
				TSharedPtr<FJsonObject> Structured = MakeShared<FJsonObject>();
				Structured->SetStringField(TEXT("path"), Jailed.RelPath);
				Structured->SetBoolField(TEXT("deleted"), true);
				return FUnrealMcpToolResult::Success(FString::Printf(TEXT("Deleted '%s'."), *Jailed.RelPath), Structured);
			});

		// source-list ------------------------------------------------------------------------------
		Registry.Tool(TEXT("source-list"))
			.Title(TEXT("List Source Files"))
			.Description(TEXT("Enumerate source files with their byte sizes. Scoped to 'module' (a folder under "
			                  "Source/) when given, else the whole <Project>/Source tree. 'recursive' (default true) "
			                  "walks sub-folders. By default lists .h/.cpp/.cs; pass 'extensions' (array of extensions "
			                  "without the dot) to override. JAILED to <Project>/Source."))
			.ParamString(TEXT("module"), TEXT("Module folder under Source/ to scope the listing. Omit for the whole tree."))
			.ParamBool(TEXT("recursive"), TEXT("Recurse sub-folders. Default true."))
			.Param(TEXT("extensions"), TEXT("array"), TEXT("Extensions to include (without the dot). Default ['h','cpp','cs']."),
				EUnrealMcpParamRequirement::Optional, nullptr)
			.ReadOnlyHint(true).DestructiveHint(false).IdempotentHint(true).OpenWorldHint(false)
			.Handle([](const FUnrealMcpToolCall& Call) -> FUnrealMcpToolResult
			{
				const FString Root = GetProjectSourceRoot();
				FString BaseDir = Root;
				FString BaseRel;
				const FString Module = Call.GetString(TEXT("module"));
				if (!Module.IsEmpty())
				{
					const FJailedPath Jailed = ResolveJailedPath(Root, Module);
					if (!Jailed.bOk)
					{
						return FUnrealMcpToolResult::Error(Jailed.Error);
					}
					if (!FPaths::DirectoryExists(Jailed.FullPath))
					{
						return FUnrealMcpToolResult::Error(FString::Printf(TEXT("Module folder '%s' does not exist under Source/."), *Module));
					}
					BaseDir = Jailed.FullPath;
					BaseRel = Jailed.RelPath;
				}

				TArray<FString> Extensions;
				const TArray<TSharedPtr<FJsonValue>>* ExtArray = nullptr;
				if (Call.Arguments.IsValid() && Call.Arguments->TryGetArrayField(TEXT("extensions"), ExtArray))
				{
					for (const TSharedPtr<FJsonValue>& Value : *ExtArray)
					{
						FString Ext;
						if (Value.IsValid() && Value->TryGetString(Ext) && !Ext.IsEmpty())
						{
							Extensions.AddUnique(Ext.Replace(TEXT("."), TEXT("")).ToLower());
						}
					}
				}
				if (Extensions.Num() == 0)
				{
					Extensions = { TEXT("h"), TEXT("cpp"), TEXT("cs") };
				}

				const bool bRecursive = Call.GetBool(TEXT("recursive"), true);
				IFileManager& FM = IFileManager::Get();
				TArray<FString> Found;
				for (const FString& Ext : Extensions)
				{
					TArray<FString> Matches;
					const FString Wildcard = FString::Printf(TEXT("*.%s"), *Ext);
					if (bRecursive)
					{
						FM.FindFilesRecursive(Matches, *BaseDir, *Wildcard, /*Files*/ true, /*Dirs*/ false, /*bClearFileNames*/ false);
					}
					else
					{
						TArray<FString> Names;
						FM.FindFiles(Names, *(BaseDir / Wildcard), /*Files*/ true, /*Dirs*/ false);
						for (const FString& Name : Names)
						{
							Matches.Add(BaseDir / Name);
						}
					}
					Found.Append(Matches);
				}

				Found.Sort();
				int64 TotalBytes = 0;
				TArray<TSharedPtr<FJsonValue>> Files;
				for (const FString& Full : Found)
				{
					FString Rel = FPaths::ConvertRelativePathToFull(Full);
					FPaths::NormalizeFilename(Rel);
					FPaths::MakePathRelativeTo(Rel, *(Root + TEXT("/")));
					const int64 Bytes = FM.FileSize(*Full);
					if (Bytes >= 0)
					{
						TotalBytes += Bytes;
					}
					TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
					Entry->SetStringField(TEXT("path"), Rel);
					Entry->SetNumberField(TEXT("bytes"), (double)Bytes);
					Files.Add(MakeShared<FJsonValueObject>(Entry));
				}

				TSharedPtr<FJsonObject> Structured = MakeShared<FJsonObject>();
				Structured->SetStringField(TEXT("root"), Module.IsEmpty() ? TEXT("Source") : (TEXT("Source/") + BaseRel));
				Structured->SetNumberField(TEXT("count"), Files.Num());
				Structured->SetNumberField(TEXT("totalBytes"), (double)TotalBytes);
				Structured->SetArrayField(TEXT("files"), Files);
				return FUnrealMcpToolResult::Success(
					FString::Printf(TEXT("Listed %d source file(s) (%lld bytes)."), Files.Num(), TotalBytes), Structured);
			});

		// source-compile ---------------------------------------------------------------------------
		Registry.Tool(TEXT("source-compile"))
			.Title(TEXT("Compile Project C++"))
			.Description(TEXT("Compile the project's C++ and return a STRUCTURED diagnostic report — the AI feedback "
			                  "loop. Prefers Live Coding when the editor is interactive and Live Coding is active, "
			                  "otherwise invokes UnrealBuildTool on the project's Editor target ('target' overrides; "
			                  "default '<Project>Editor'). The result carries 'diagnostics' (an array of "
			                  "{file,line,severity,message}), 'errorCount'/'warningCount', the process 'returnCode', "
			                  "'success' (returnCode==0) and 'compileClean' (zero compiler errors — true even when a "
			                  "running editor holds the module DLL so the link stage cannot relink it). Set "
			                  "'useLiveCoding':false to force the UBT path. New classes or changed UCLASS / USTRUCT / UENUM / UPROPERTY / "
			                  "UFUNCTION declarations (headers changed since the editor started) cannot go live in a running editor: Live "
			                  "Coding is then skipped unless 'useLiveCoding':true is passed explicitly, and the result has "
			                  "'restartRequired':true, 'reflectionChanges' (the headers) and how to rebuild and restart the editor; "
			                  "'compiled':false means UBT stopped before compiling (it did not start, or Live Coding is active): the code was not checked."))
			.ParamString(TEXT("target"), TEXT("Build target name. Default '<Project>Editor'."))
			.ParamString(TEXT("configuration"), TEXT("Build configuration. Default 'Development'."))
			.ParamString(TEXT("platform"), TEXT("Build platform. Default the host platform (e.g. 'Win64')."))
			.ParamBool(TEXT("useLiveCoding"), TEXT("Prefer Live Coding when available (interactive editor only). Default true."))
			.ReadOnlyHint(false).DestructiveHint(false).IdempotentHint(true).OpenWorldHint(false)
			.Handle([](const FUnrealMcpToolCall& Call) -> FUnrealMcpToolResult
			{
				const bool bUseLiveCoding = Call.GetBool(TEXT("useLiveCoding"), true);

				const FString ProjectName = FApp::GetProjectName();
				const FString DefaultEditorTarget = ProjectName + TEXT("Editor");
				FString TargetName = Call.GetString(TEXT("target"));
				if (TargetName.IsEmpty())
				{
					TargetName = DefaultEditorTarget;
				}

				// Reflected headers changed since the editor started (a new UCLASS, a UPROPERTY added): Live Coding cannot
				// apply them (it answered NoChanges for new classes), so by default it is skipped and the result says a full
				// build + editor restart is needed; UBT still runs (UHT checks the headers; with Live Coding active UBT
				// compiles nothing). An explicit useLiveCoding:true still tries Live Coding (a header touched without a
				// reflected change).
				const TArray<FString> ReflectionChanges = FindReflectionChangesSince(GetProjectSourceRoot(), EditorStartUtc());
				const bool bTryLiveCoding = bUseLiveCoding && (ReflectionChanges.Num() == 0 || Call.Has(TEXT("useLiveCoding")));
				TArray<TSharedPtr<FJsonValue>> ReflectionJson;
				for (const FString& File : ReflectionChanges)
					ReflectionJson.Add(MakeShared<FJsonValueString>(File));

#if WITH_UNREAL_MCP_LIVE_CODING
				// Live Coding patches the RUNNING editor in place — the only way to apply C++ changes
				// without relinking the locked module DLL. Only viable interactively (the console must be
				// up); headless/unattended runs fall through to UBT.
				if (bTryLiveCoding && !FApp::IsUnattended())
				{
					ILiveCodingModule* LiveCoding = FModuleManager::GetModulePtr<ILiveCodingModule>(FName(LIVE_CODING_MODULE_NAME));
					if (LiveCoding && LiveCoding->IsEnabledForSession() && LiveCoding->HasStarted() && !LiveCoding->IsCompiling())
					{
						ELiveCodingCompileResult Result = ELiveCodingCompileResult::NotStarted;
						const bool bStarted = LiveCoding->Compile(ELiveCodingCompileFlags::WaitForCompletion, &Result);
						const bool bLcSuccess = bStarted
							&& (Result == ELiveCodingCompileResult::Success || Result == ELiveCodingCompileResult::NoChanges);

						const TCHAR* ResultText = TEXT("Unknown");
						switch (Result)
						{
							case ELiveCodingCompileResult::Success: ResultText = TEXT("Success"); break;
							case ELiveCodingCompileResult::NoChanges: ResultText = TEXT("NoChanges"); break;
							case ELiveCodingCompileResult::InProgress: ResultText = TEXT("InProgress"); break;
							case ELiveCodingCompileResult::CompileStillActive: ResultText = TEXT("CompileStillActive"); break;
							case ELiveCodingCompileResult::NotStarted: ResultText = TEXT("NotStarted"); break;
							case ELiveCodingCompileResult::Failure: ResultText = TEXT("Failure"); break;
							case ELiveCodingCompileResult::Cancelled: ResultText = TEXT("Cancelled"); break;
						}

						TSharedPtr<FJsonObject> Structured = MakeShared<FJsonObject>();
						Structured->SetStringField(TEXT("method"), TEXT("live-coding"));
						Structured->SetBoolField(TEXT("restartRequired"), ReflectionChanges.Num() > 0);
						Structured->SetArrayField(TEXT("reflectionChanges"), ReflectionJson);
						Structured->SetStringField(TEXT("result"), ResultText);
						Structured->SetBoolField(TEXT("success"), bLcSuccess);
						Structured->SetBoolField(TEXT("compileClean"), bLcSuccess);
						Structured->SetNumberField(TEXT("errorCount"), bLcSuccess ? 0 : 1);
						Structured->SetNumberField(TEXT("warningCount"), 0);
						// Live Coding surfaces a coarse enum, not per-diagnostic rows; the UBT path carries
						// the full {file,line,severity,message} report.
						Structured->SetArrayField(TEXT("diagnostics"), {});
						// Fall through to the UBT path below — for the full structured report — on a hard
						// Failure OR when Compile() never started (bStarted == false, leaving Result at its
						// NotStarted init): in both cases the coarse enum carries no actionable diagnostics,
						// and success/compileClean already model the locked-DLL relink failure UBT will hit.
						if (bStarted && Result != ELiveCodingCompileResult::Failure)
						{
							return FUnrealMcpToolResult::Success(
								FString::Printf(TEXT("Live Coding compile: %s."), ResultText)
									+ (ReflectionChanges.Num() > 0 ? DescribeReflectionChanges(TargetName, ReflectionChanges, false) : FString()),
								Structured);
						}
					}
				}
#endif

				// UBT path -------------------------------------------------------------------------
				FString Platform = Call.GetString(TEXT("platform"));
				if (Platform.IsEmpty())
				{
					Platform = FPlatformProcess::GetBinariesSubdirectory();
				}
				FString Configuration = Call.GetString(TEXT("configuration"));
				if (Configuration.IsEmpty())
				{
					Configuration = TEXT("Development");
				}

				// target/platform/configuration are pasted verbatim into the UBT command line, so each must
				// be a single identifier-like token (no whitespace, quotes, or dash-prefixed flags) — else a
				// value like "UnrealTestProjectEditor Win64 Development -Clean" would inject arbitrary UBT
				// arguments (e.g. -Clean wipes Binaries/Intermediate). Mirrors IsValidIdentifier used for
				// generated class/module names. All real targets/platforms/configs are bare identifiers.
				if (!IsValidIdentifier(TargetName))
				{
					return FUnrealMcpToolResult::Error(FString::Printf(TEXT("'%s' is not a valid build target name."), *TargetName));
				}
				if (!IsValidIdentifier(Platform))
				{
					return FUnrealMcpToolResult::Error(FString::Printf(TEXT("'%s' is not a valid build platform."), *Platform));
				}
				if (!IsValidIdentifier(Configuration))
				{
					return FUnrealMcpToolResult::Error(FString::Printf(TEXT("'%s' is not a valid build configuration."), *Configuration));
				}

				FString UProject;
				if (FPaths::IsProjectFilePathSet())
				{
					UProject = FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath());
				}
				else
				{
					UProject = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / (ProjectName + TEXT(".uproject")));
				}

#if PLATFORM_WINDOWS
				const FString Ubt = FPaths::ConvertRelativePathToFull(
					FPaths::EngineDir() / TEXT("Binaries/DotNET/UnrealBuildTool/UnrealBuildTool.exe"));
#else
				const FString Ubt = FPaths::ConvertRelativePathToFull(
					FPaths::EngineDir() / TEXT("Build/BatchFiles/RunUBT.sh"));
#endif
				if (!FPaths::FileExists(Ubt))
				{
					return FUnrealMcpToolResult::Error(FString::Printf(TEXT("UnrealBuildTool not found at '%s'."), *Ubt));
				}

				// UBT moves its default log (one per user, shared by every installed engine) away before it takes its
				// per-engine lock, so without a log of its own this build fails while another engine version builds.
				const FString UbtLog = FPaths::ConvertRelativePathToFull(
					FPaths::ProjectSavedDir() / TEXT("UnrealBuildTool/Log-source-compile.txt"));
				FString Params = FString::Printf(TEXT("%s %s %s -project=\"%s\" -WaitMutex -log=\"%s\""),
					*TargetName, *Platform, *Configuration, *UProject, *UbtLog);
				// The default Editor target in a running editor: link the loaded project modules under a suffix (see
				// LoadedProjectModules) instead of failing on their locked DLLs. Other targets (the game) are not locked.
				TArray<FString> SuffixedModules;
				if (TargetName == DefaultEditorTarget)
				{
					SuffixedModules = LoadedProjectModules();
					const int32 Suffix = FMath::RandRange(1000, 9999);
					for (const FString& Module : SuffixedModules)
						Params += FString::Printf(TEXT(" -ModuleWithSuffix=%s,%d"), *Module, Suffix);
				}

				int32 ReturnCode = -1;
				FString StdOut;
				FString StdErr;
				const double Start = FPlatformTime::Seconds();
				bool bLaunched = false;
				{
#if PLATFORM_WINDOWS
					const FScopedEngineDotnet EngineDotnet(FPaths::EngineDir()); // RunUBT.sh does this itself
#endif
					bLaunched = FPlatformProcess::ExecProcess(*Ubt, *Params, &ReturnCode, &StdOut, &StdErr);
				}
				const double Elapsed = FPlatformTime::Seconds() - Start;
				if (!bLaunched)
				{
					return FUnrealMcpToolResult::Error(FString::Printf(TEXT("Failed to launch UnrealBuildTool '%s'."), *Ubt));
				}

				const FString Combined = StdOut + TEXT("\n") + StdErr;
				TArray<FSourceDiagnostic> Diagnostics;
				ParseDiagnostics(Combined, Diagnostics);

				int32 ErrorCount = 0;
				int32 WarningCount = 0;
				TArray<TSharedPtr<FJsonValue>> DiagJson;
				for (const FSourceDiagnostic& Diag : Diagnostics)
				{
					if (Diag.Severity == TEXT("error")) { ++ErrorCount; }
					else if (Diag.Severity == TEXT("warning")) { ++WarningCount; }
					TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
					Entry->SetStringField(TEXT("file"), Diag.File);
					Entry->SetNumberField(TEXT("line"), Diag.Line);
					Entry->SetStringField(TEXT("severity"), Diag.Severity);
					Entry->SetStringField(TEXT("message"), Diag.Message);
					DiagJson.Add(MakeShared<FJsonValueObject>(Entry));
				}

				const bool bSuccess = (ReturnCode == 0);
				// UBT can stop before it compiles (it did not start, a wrong target, Live Coding is active): zero compiler errors
				// then means nothing was checked, not clean code.
				const bool bCompiled = UbtCompiled(ReturnCode, ErrorCount, Combined);
				const bool bCompileClean = bCompiled && (ErrorCount == 0);

				TSharedPtr<FJsonObject> Structured = MakeShared<FJsonObject>();
				Structured->SetStringField(TEXT("method"), TEXT("ubt"));
				Structured->SetStringField(TEXT("target"), TargetName);
				Structured->SetStringField(TEXT("configuration"), Configuration);
				Structured->SetStringField(TEXT("platform"), Platform);
				Structured->SetNumberField(TEXT("returnCode"), ReturnCode);
				Structured->SetBoolField(TEXT("success"), bSuccess);
				Structured->SetBoolField(TEXT("compileClean"), bCompileClean);
				Structured->SetBoolField(TEXT("compiled"), bCompiled);
				Structured->SetNumberField(TEXT("errorCount"), ErrorCount);
				Structured->SetNumberField(TEXT("warningCount"), WarningCount);
				Structured->SetNumberField(TEXT("durationSeconds"), Elapsed);
				Structured->SetArrayField(TEXT("diagnostics"), DiagJson);
				// A bounded tail of the raw output aids debugging a failure the diagnostics may not cover (a link error, a UBT
				// configuration error) without flooding the response; a success needs none.
				if (!bSuccess)
					Structured->SetStringField(TEXT("outputTail"), Combined.Right(2000));
				if (bSuccess && SuffixedModules.Num() > 0)
					Structured->SetBoolField(TEXT("linkedBesideRunningEditor"), true);

				// The diagnostics are in the text. Past the cap the structured report (with the raw output tail) is appended
				// too, so a client that reads only the text still sees every row.
				FString Summary = DescribeUbtResult(TargetName, ErrorCount, WarningCount, ReturnCode, Elapsed, Combined, ReflectionChanges.Num() > 0);
				if (bSuccess && SuffixedModules.Num() > 0)
					Summary += TEXT(" The project builds; this editor keeps running the code it started with (the new build loads when the editor restarts).");
				// The summary already carries SourceRestartAdvice for a Live Coding refusal or a locked module DLL.
				const bool bUbtAdvisedRestart = Summary.Contains(TEXT("restart required"));
				// A build linked beside the running editor is not loaded by it either.
				const bool bRestartRequired = ReflectionChanges.Num() > 0 || bUbtAdvisedRestart || (bSuccess && SuffixedModules.Num() > 0);
				Structured->SetBoolField(TEXT("restartRequired"), bRestartRequired);
				Structured->SetArrayField(TEXT("reflectionChanges"), ReflectionJson);
				if (ReflectionChanges.Num() > 0)
					Summary += DescribeReflectionChanges(TargetName, ReflectionChanges, bUbtAdvisedRestart);

				constexpr int32 MaxDiagnosticRows = 20;
				FUnrealMcpToolResult Result = FUnrealMcpToolResult::Success(
					Summary + DescribeDiagnostics(Diagnostics, MaxDiagnosticRows), Structured);
				Result.bMessageCoversStructured = Diagnostics.Num() <= MaxDiagnosticRows;
				return Result;
			});
	}
}
