// Copyright (c) 2026 Ivan Murzak. Licensed under the Apache License, Version 2.0.
// See the LICENSE file in the repository root for more information.

#pragma once

#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "UnrealMcpRqlPlay.h"

#include "UnrealMcpRqlEditorApi.generated.h"

class AActor;
class AVolume;
class ULevel;
class UDataTable;
class UBlueprint;
class UMaterialInstanceConstant;
class UMaterialInterface;
class UWorld;

/** One World Partition actor of the editor world that is not loaded (the `unloadedActors` source): its actor descriptor. */
USTRUCT()
struct FUnrealMcpUnloadedActor
{
	GENERATED_BODY()

	/** the actor's label (its name when it has none) */
	UPROPERTY(VisibleAnywhere, Category = "World Partition")
	FString Label;

	/** the actor's object name */
	UPROPERTY(VisibleAnywhere, Category = "World Partition")
	FString Name;

	/** its class as the outliner shows it ("WaterBodyLake", "BP_Door_C") */
	UPROPERTY(VisibleAnywhere, Category = "World Partition")
	FString Class;

	/** the actor GUID (editor | call LoadActors accepts it) */
	UPROPERTY(VisibleAnywhere, Category = "World Partition")
	FString Guid;

	/** the external actor package it is saved in */
	UPROPERTY(VisibleAnywhere, Category = "World Partition")
	FString Package;

	/** its outliner folder */
	UPROPERTY(VisibleAnywhere, Category = "World Partition")
	FString Folder;

	/** its location (cm) */
	UPROPERTY(VisibleAnywhere, Category = "World Partition")
	FVector Location = FVector::ZeroVector;

	/** its editor bounds (cm): Bounds.Min, Bounds.Max */
	UPROPERTY(VisibleAnywhere, Category = "World Partition")
	FBox Bounds = FBox(ForceInit);

	/** false: it loads with the level, not by region (a data layer may keep it unloaded) */
	UPROPERTY(VisibleAnywhere, Category = "World Partition")
	bool SpatiallyLoaded = true;

	/** the data layers it belongs to */
	UPROPERTY(VisibleAnywhere, Category = "World Partition")
	TArray<FString> DataLayers;
};

/**
 * The `editor` RQL source (type "Editor"): editor operations that have no owner object, e.g.
 * `editor | call SpawnActor("PointLight", "Lamp", "(0, 0, 300)")`. Every UFUNCTION here is callable from rql-mutate
 * (the comment above it is the description agents see). They are BlueprintCallable only because UHT records C++ default
 * arguments for BlueprintCallable functions alone; BlueprintInternalUseOnly keeps them out of Blueprint menus. The
 * members IsPlaying, IsPaused, PlayState, Selection, World and
 * CurrentLevel are added by the core RQL module. Failures go through UnrealMcpRql::Fail, so the call reports them.
 */
UCLASS(Transient)
class UUnrealMcpRqlEditorApi : public UObject
{
	GENERATED_BODY()

public:
	/** spawn an actor in the current level from a class name ("PointLight"), class path, Blueprint name or path, or an asset to place (a StaticMesh path gives a StaticMeshActor showing it); Label, Location, Rotation (final; omitted keeps the class default, a SpotLight points down), Parent and Scale are optional; returns the actor. Many at once: range(0, 100) | call editor.SpawnActor("/Engine/BasicShapes/Cube", "Cube_" + $, [($ % 10) * 150, floor($ / 10) * 150, 0]) */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	AActor* SpawnActor(const FString& ClassName, const FString& Label = TEXT(""), FVector Location = FVector::ZeroVector,
		FRotator Rotation = FRotator::ZeroRotator, AActor* Parent = nullptr, FVector Scale = FVector(1.0));

	/** place an asset in the current level as the editor's drag and drop does (a StaticMesh gives a StaticMeshActor showing it, a Blueprint its actor, a sound an AmbientSound); Label, Location, Rotation, Parent and Scale are optional; returns the actor */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	AActor* SpawnActorFromAsset(const FString& AssetPath, const FString& Label = TEXT(""), FVector Location = FVector::ZeroVector,
		FRotator Rotation = FRotator::ZeroRotator, AActor* Parent = nullptr, FVector Scale = FVector(1.0));

	/** open a level by asset path ("/Game/Maps/Arena"), replacing the editor world (unsaved edits of the current level are lost); returns the world */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	UWorld* OpenLevel(const FString& Path);

	/** create a new empty level (or a copy of Template) and make it the editor world; saved to Path when given; returns the world */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	UWorld* NewLevel(const FString& Path = TEXT(""), const FString& Template = TEXT(""));

	/** save the current level in place, or the persistent level to Path ("/Game/Maps/Copy") */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	void SaveLevel(const FString& Path = TEXT(""));

	/** save every unsaved level and asset */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	void SaveAll();

	/** add a saved level ("/Game/Maps/Sub_A") to the editor world as a streaming sublevel (Streaming: "Dynamic", or "AlwaysLoaded"); returns the loaded level (not undoable: UnloadSublevel removes it; the current level stays) */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	ULevel* AddSublevel(const FString& Path, const FString& Streaming = TEXT("Dynamic"));

	/** remove a loaded streaming sublevel from the world (its map name "Sub_A", or levels | where Map == "Sub_A") */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	void UnloadSublevel(ULevel* Level);

	/** copy an asset ("/Game/A" to "/Game/B"); returns the copy */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	UObject* CopyAsset(const FString& Source, const FString& Destination);

	/** move or rename an asset */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	void MoveAsset(const FString& Source, const FString& Destination);

	/** delete an asset; refuses when other packages reference it unless bForce */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	void DeleteAsset(const FString& Path, bool bForce = false);

	/** create a content folder ("/Game/Props") */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	void CreateFolder(const FString& Path);

	/** rescan a content path so files added on disk appear (bForce: full rescan) */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	void RefreshAssets(const FString& Path = TEXT("/Game"), bool bForce = false);

	/** create an asset of a class ("InputAction", "Material", "DataAsset subclass", ...) at Path ("/Game/Input/IA_Jump") with the class's editor factory when it has one; returns it */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	UObject* CreateAsset(const FString& Path, const FString& ClassName);

	/** create a Blueprint class at Path ("/Game/BP_Door") deriving from ParentClass ("Actor", "Character", a C++ class, a Blueprint path); a Widget Blueprint when the parent is a User Widget class ("UserWidget", "MyHUDWidget"); returns it, unsaved */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	UBlueprint* CreateBlueprint(const FString& Path, const FString& ParentClass = TEXT("Actor"));

	/** Project Settings > Collision: add a project collision channel Name, an object type (or a trace channel when bTraceChannel) whose default response is DefaultResponse (Block, Overlap, Ignore); saved to DefaultEngine.ini at once, not undoable; returns its engine channel ("ECC_GameTraceChannel1"). Components then use the name: set ObjectType = "Debris", Responses["Debris"] = "Ignore" */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	FString AddCollisionChannel(const FString& Name, const FString& DefaultResponse = TEXT("Block"), bool bTraceChannel = false);

	/** create a material instance at Path from a parent material (unreal.asset(path) or its path); returns it */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	UMaterialInstanceConstant* CreateMaterialInstance(const FString& Path, UMaterialInterface* Parent);

	/** import a file (FBX, PNG, …) from disk into a content folder; Name renames the asset; returns the imported asset first, then every other asset the import created in the folder (materials, textures, skeleton …) */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	TArray<UObject*> ImportAsset(const FString& File, const FString& Destination, const FString& Name = TEXT(""),
		bool bReplaceExisting = false);

	/** save one asset (or level) package to disk */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	void SaveAsset(UObject* Asset);

	/** clear the captured editor log (the console source); returns how many entries were removed */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	int32 ClearConsole();

	/** add a gameplay tag ("Ability.Fire") to the project's tag list (Config/DefaultGameplayTags.ini, or Source: another tag ini such as "Abilities.ini"); written to disk at once, not undoable */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	void AddGameplayTag(const FString& Name, const FString& Comment = TEXT(""), const FString& Source = TEXT(""));

	/** remove a gameplay tag from its tag ini (refused while assets reference it, or when C++ / a DataTable declares it); written at once, not undoable */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	void RemoveGameplayTag(const FString& Name);

	/** rename a gameplay tag (and its children) in its tag ini, leaving a redirector from the old name; written at once, not undoable */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	void RenameGameplayTag(const FString& Name, const FString& NewName);

	/** create a DataTable at Path whose rows are RowStruct (a struct name such as "GameplayTagTableRow", or a user-defined struct asset path); returns it, unsaved */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	UDataTable* CreateDataTable(const FString& Path, const FString& RowStruct);

	/** World Partition: load actors of the open level that are not loaded (unloadedActors lists them; actors lists only loaded ones) by label, name, GUID or package, as the World Partition window's load does; returns them. Changes nothing saved and adds no undo step (rql-query may call it); they stay loaded until the level closes */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true", RqlReadOnly))
	TArray<AActor*> LoadActors(const TArray<FString>& Actors);

	/** World Partition: load every actor of the open level whose bounds overlap the XY rectangle Min .. Max (cm; Z ignored), as loading a region in the World Partition window does; returns the actors it loaded. Changes nothing saved and adds no undo step (rql-query may call it) */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true", RqlReadOnly))
	TArray<AActor*> LoadRegion(FVector2D Min, FVector2D Max);

	/** undo the editor's last Steps undoable changes (RQL mutations, Details panel edits, ...), as Ctrl+Z does; returns their titles, newest first. Refused, with nothing undone, when fewer steps can be undone (editor | select UndoHistory lists them) */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true", RqlOwnUndo))
	TArray<FString> Undo(int32 Steps = 1);

	/** redo the last Steps undone changes, as Ctrl+Y does; returns their titles, in redo order. Refused, with nothing redone, when fewer can be redone (editor | select RedoHistory) */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true", RqlOwnUndo))
	TArray<FString> Redo(int32 Steps = 1);

	/** play test: start Play In Editor NOW (inside this call) and return the play state (player pawn, location, movement); bPaused (default true) keeps the game still between calls, so it moves only inside AdvancePlay / InjectInput (deterministic) and ignores the hardware mouse; a running session is kept. Then: editor | call AdvancePlay(1.0, 0, "W") */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	FUnrealMcpPlayState StartPlay(bool bPaused = true);

	/** play test: end the Play In Editor session now */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	void StopPlay();

	/** play test: simulate the running Play In Editor session INSIDE this call for Seconds and / or Frames (fixed 1/60 s steps; at most 60 s per call) while holding Keys as the player would press them ("W, LeftShift", "SpaceBar", an axis with a value: "Gamepad_LeftY=1"; key names as FKey: W, SpaceBar, LeftMouseButton, Gamepad_FaceButton_Bottom), released on one extra frame at the end; then return the play state (pawn, Location, Velocity, Moved, MeasuredVelocity, Turned, MovementMode, Crouching, MappingContexts); a pawn that moves itself, with no movement component, reads Velocity 0, so use Moved / MeasuredVelocity. Keys go through the mapping contexts like real input. A paused session stays paused and gets no hardware mouse input meanwhile. SaveEvery = N also draws the game view every frame and saves each Nth one as a PNG (1: every frame, an image sequence at 60 fps; the files are named in Notes; without UMG widgets, as screenshot-game-view) */
	UFUNCTION(BlueprintCallable, Category = "Unreal MCP|RQL", meta = (BlueprintInternalUseOnly = "true"))
	FUnrealMcpPlayState AdvancePlay(double Seconds = 0.0, int32 Frames = 0, const FString& Keys = TEXT(""), int32 SaveEvery = 0);
};

/**
 * Why SpawnActor (bAssetOnly: SpawnActorFromAsset) cannot place @p Name: "" when it resolves to a spawnable actor class or
 * a placeable asset. The `call` validator runs it for every planned spawn before the first one.
 */
FString UnrealMcpRqlSpawnRefusal(const FString& Name, bool bAssetOnly);

/** Why AttachToActor left @p Actor unattached from @p Parent, as an agent-facing ": reason" suffix ("" when unknown). */
FString UnrealMcpRqlAttachFailure(const AActor* Actor, const AActor* Parent);

/** Give @p Volume a box brush of @p HalfExtent (cm, local space), replacing its brush; undoable inside a transaction. */
void UnrealMcpRqlBuildVolumeBox(AVolume* Volume, const FVector& HalfExtent);
