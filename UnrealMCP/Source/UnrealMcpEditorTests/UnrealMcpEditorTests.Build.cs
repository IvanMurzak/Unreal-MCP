// Copyright (c) 2026 Ivan Murzak. Licensed under the Apache License, Version 2.0.
// See the LICENSE file in the repository root for more information.

using System.IO;
using UnrealBuildTool;

public class UnrealMcpEditorTests : ModuleRules
{
	public UnrealMcpEditorTests(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs;

		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"CoreUObject",
			"Engine",
			"UnrealEd",       // GEditor / editor world for actor-family + blueprint-spawn round-trip specs (§10)
			"Json",
			"UnrealMcpEditor",
			// docs/ARCHITECTURE.md §12.3: the infra the specs drive directly (Ndjson §1.2, dispatcher §4,
			// config §8, sidecar §6, bridge §1, extensions §5, PropertyJson/LogCollector)
			// moved to the runtime module. Depend on it so those UNREALMCPRUNTIME_API symbols link.
			"UnrealMcpRuntime",
			"UnrealMcpRql",   // the RQL data layer specs (UnrealMcpRqlSpec.cpp) drive UnrealMcpRqlTools directly
			"BlueprintGraph", // UK2Node_Event — asserting add-event produced an ENABLED node (§10)
			"HTTPServer",     // the dev-control server header (FUnrealMcpDevControlServer) includes HttpRouteHandle.h
			// The RQL data-model specs: test fixtures (gameplay tag / settings properties), the Settings sections, the
			// assets they create and clean up (EditorScriptingUtilities, AssetRegistry).
			"DeveloperSettings",
			"GameplayTags",
			"Settings",
			"AssetRegistry",
			"InterchangeCore",   // the Fab spec reports imports as Interchange does (DEV-306)
			"InterchangeEngine",
			"EditorScriptingUtilities",
			"UMG",
			"UMGEditor",
			"LevelSequence",
			"MovieScene",
			"MovieSceneTracks", // property / visibility track classes in the Level Sequence specs
			"Slate",          // the Tools-window spec constructs SUnrealMcpToolsWindow and reads its widgets
			"SlateCore",
			"FileUtilities",  // FZipArchiveWriter builds the fixture zips of the bridge-download spec
			"Projects",       // IPluginManager: the sidecar spec checks whether the plugin ships SHA256SUMS
			"InputCore",       // EKeys: the play spec sends hardware mouse events
			"ApplicationCore", // IPlatformInputDeviceMapper: from the default input device
			"RHI",             // GUsingNullRHI: whether the play spec can save frames
			"ImageCore",      // FImage: the screenshot exposure spec decodes the captured PNGs (DEV-269)
			"CinematicCamera", // ACineCameraActor: the screenshot exposure spec captures from one (DEV-269)
			"Sockets",         // the bridge shutdown spec talks to the bridge over loopback as the sidecar does (DEV-593)
		});

		// Reach BOTH modules' PRIVATE headers so the Automation specs can drive their internals directly.
		// The runtime path resolves the moved-down reach-ins (Bridge/, Dispatch/, Config/, Sidecar/,
		// Extensions/, Tools/UnrealMcpPropertyJson.h,
		// Tools/UnrealMcpLogCollector.h); the editor path keeps the editor-staying ones (DevControl/,
		// Server/, UI/, Tools/UnrealMcpSourceTools.h). Each type is *_API-exported, so symbols link via
		// the module dependencies above; these only open the include paths.
		PrivateIncludePaths.Add(Path.Combine(ModuleDirectory, "..", "UnrealMcpEditor", "Private"));
		PrivateIncludePaths.Add(Path.Combine(ModuleDirectory, "..", "UnrealMcpRuntime", "Private"));
	}
}
