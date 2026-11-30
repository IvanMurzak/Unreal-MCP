// Copyright (c) 2026 Ivan Murzak. Licensed under the Apache License, Version 2.0.
// See the LICENSE file in the repository root for more information.

#include "UnrealMcpRqlSession.h"
#include "UnrealMcpRqlEditorApi.h"
#include "UnrealMcpRqlSources.h"
#include "UnrealMcpRqlWorldPartition.h"
#include "UnrealMcpRqlGuide.h"
#include "UnrealMcpRqlUtil.h"
#include "IUnrealMcpRqlModule.h"
#include "Tools/UnrealMcpLogCollector.h"
#include "Tools/UnrealMcpObjectRef.h"

#include "AssetRegistry/ARFilter.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Components/ActorComponent.h"
#include "Components/SceneComponent.h"
#include "Editor.h"
#include "Editor/Transactor.h"
#include "EditorLevelUtils.h"
#include "Engine/Blueprint.h"
#include "Engine/Level.h"
#include "Engine/Polys.h"
#include "Engine/SimpleConstructionScript.h"
#include "Engine/Texture.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/Actor.h"
#include "GameFramework/Volume.h"
#include "Layers/LayersSubsystem.h"
#include "MaterialEditingLibrary.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInterface.h"
#include "Misc/PackageName.h"
#include "Model.h"
#include "Modules/ModuleManager.h"
#include "PlayInEditorDataTypes.h"
#include "Selection.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"

#include <algorithm>
#include <string>
#include <vector>

UWorld* UnrealMcpRqlUtil::EditorWorld()
{
	return FUnrealMcpObjectRef::GetEditorWorld();
}

FString UnrealMcpRqlUtil::OpenLevelPath()
{
	const UWorld* World = EditorWorld();
	return World ? World->GetOutermost()->GetName() : FString(TEXT("(none)"));
}

void UnrealMcpRqlUtil::MakeLevelCurrent(ULevel* Level)
{
	if (!Level)
		Throw(TEXT("expected a level"));
	UEditorLevelUtils::MakeLevelCurrent(Level, /*bEvenIfLocked*/ false);
	if (!Level->GetWorld() || Level->GetWorld()->GetCurrentLevel() != Level)
		Throw(TEXT("the level could not be made current (locked?)"));
}

namespace UnrealMcpRqlCoreLocal
{
	using namespace UnrealMcpRqlUtil;

	const rql::TypeDescriptor* StringType() { return rql::builtin::string_type(); }
	const rql::TypeDescriptor* BoolType() { return rql::builtin::bool_type(); }
	const rql::TypeDescriptor* IntType() { return rql::builtin::number_of<int32>(); }

	FString ShortPackageName(const UObject* Object)
	{
		const UPackage* Package = Object ? Object->GetOutermost() : nullptr;
		return Package ? FPackageName::GetShortName(Package->GetName()) : FString();
	}

	TArray<UObject*> SelectedActors()
	{
		TArray<UObject*> Out;
		if (GEditor)
		{
			if (USelection* Selection = GEditor->GetSelectedActors())
			{
				TArray<AActor*> Actors;
				Selection->GetSelectedObjects<AActor>(Actors);
				for (AActor* Actor : Actors)
					Out.Add(Actor);
			}
		}
		return Out;
	}

	// ---------------------------------------------------------------- native host structs

	struct FLogEntry
	{
		int64_t Sequence = 0;
		std::string Time;
		std::string Verbosity;
		std::string Category;
		std::string Message;
	};

	struct FClassInfo
	{
		std::string Name;
		std::string Path;
		std::string Parent;
		bool Abstract = false;
		bool Blueprint = false;
	};

	// ---------------------------------------------------------------- assets

	/** Asset registry hits, loaded when the query reads them (`unreal.assets(...) | first 3` loads three). */
	class FAssetList final : public rql::IListAdapter
	{
	public:
		FAssetList(FUnrealMcpRqlTypes* InTypes, TArray<FAssetData> InAssets, const rql::TypeDescriptor* InType)
			: Types(InTypes), Assets(MoveTemp(InAssets)), Type(InType)
		{
		}
		size_t size() const override { return static_cast<size_t>(Assets.Num()); }
		rql::Value at(size_t Index) const override
		{
			if (static_cast<int32>(Index) >= Assets.Num())
				return rql::Value::missing();
			UObject* Asset = Assets[static_cast<int32>(Index)].GetAsset();
			return Asset ? Types->WrapObject(Asset) : rql::Value::null();
		}
		const rql::TypeDescriptor* type() const override { return Type; }

	private:
		FUnrealMcpRqlTypes* Types;
		TArray<FAssetData> Assets;
		const rql::TypeDescriptor* Type;
	};

	/** The captured log (a snapshot), converted to LogEntry values only as the query reads them. */
	class FConsoleList final : public rql::IListAdapter
	{
	public:
		FConsoleList(TArray<FUnrealMcpLogEntry> InEntries, const rql::TypeDescriptor* InEntryType, const rql::TypeDescriptor* InType)
			: Entries(MoveTemp(InEntries)), EntryType(InEntryType), Type(InType)
		{
		}
		size_t size() const override { return static_cast<size_t>(Entries.Num()); }
		rql::Value at(size_t Index) const override
		{
			if (static_cast<int32>(Index) >= Entries.Num())
				return rql::Value::missing();
			const FUnrealMcpLogEntry& Entry = Entries[static_cast<int32>(Index)];
			auto Item = std::make_shared<FLogEntry>();
			Item->Sequence = Entry.Sequence;
			Item->Time = UnrealMcpRqlToStd(Entry.Timestamp.ToIso8601());
			Item->Verbosity = UnrealMcpRqlToStd(FUnrealMcpLogCollector::VerbosityToString(Entry.Verbosity));
			Item->Category = UnrealMcpRqlToStd(Entry.Category.ToString());
			Item->Message = UnrealMcpRqlToStd(Entry.Message);
			return rql::Value::structure(EntryType, std::static_pointer_cast<void>(Item));
		}
		const rql::TypeDescriptor* type() const override { return Type; }

	private:
		TArray<FUnrealMcpLogEntry> Entries;
		const rql::TypeDescriptor* EntryType;
		const rql::TypeDescriptor* Type;
	};

	// ---------------------------------------------------------------- material parameters

	/** Scalars / Vectors / Textures of a material by parameter name; writable on material instances (constant). */
	class FMaterialParameters final : public rql::IMapAdapter
	{
	public:
		enum class EKind : uint8 { Scalar, Vector, Texture };

		FMaterialParameters(FUnrealMcpRqlTypes* InTypes, UMaterialInterface* InMaterial, EKind InKind, const rql::TypeDescriptor* InType)
			: Types(InTypes), Material(InMaterial), Kind(InKind), Type(InType)
		{
		}

		size_t size() const override { return static_cast<size_t>(Names().Num()); }
		void for_each(const std::function<bool(const rql::Value&, const rql::Value&)>& Fn) const override
		{
			for (const FName& Name : Names())
			{
				if (!Fn(Str(Name.ToString()), Get(Name)))
					return;
			}
		}
		rql::MapLookup find(const rql::Value& Key, rql::Value& Out) const override
		{
			if (!Key.is_string())
				return rql::MapLookup::BadKey;
			FName Name;
			if (!Resolve(Key, Name))
				return rql::MapLookup::NotFound;
			Out = Get(Name);
			return rql::MapLookup::Found;
		}
		const rql::TypeDescriptor* type() const override { return Type; }
		const void* identity() const override { return this; }
		bool writable() const override { return Cast<UMaterialInstanceConstant>(Material) != nullptr; }
		bool fixed_keys() const override { return true; }
		bool accepts_key(const rql::Value& Key) const override { return Key.is_string(); }
		void set(const rql::Value& Key, const rql::Value& Value) override
		{
			UMaterialInstanceConstant* Instance = Cast<UMaterialInstanceConstant>(Material);
			FName Name;
			if (!Instance)
				Throw(TEXT("only material instances can be changed (editor | call CreateMaterialInstance(path, parent))"));
			if (!Resolve(Key, Name))
				Throw(FString::Printf(TEXT("%s has no parameter '%s'"), *Material->GetName(), *TextArg(Key)));
			switch (Kind)
			{
			case EKind::Scalar:
				if (!Value.is_number())
					Throw(TEXT("expected a number"));
				UMaterialEditingLibrary::SetMaterialInstanceScalarParameterValue(Instance, Name, static_cast<float>(Value.as_number()));
				break;
			case EKind::Vector:
				UMaterialEditingLibrary::SetMaterialInstanceVectorParameterValue(Instance, Name, StructArg<FLinearColor>(*Types, Value));
				break;
			case EKind::Texture:
			{
				UTexture* Texture = Value.is_null() ? nullptr : Cast<UTexture>(Types->AsObject(Value));
				if (!Value.is_null() && !Texture)
					Throw(TEXT("expected a Texture"));
				UMaterialEditingLibrary::SetMaterialInstanceTextureParameterValue(Instance, Name, Texture);
				break;
			}
			}
			UMaterialEditingLibrary::UpdateMaterialInstance(Instance);
		}

	private:
		FUnrealMcpRqlTypes* Types;
		UMaterialInterface* Material;
		EKind Kind;
		const rql::TypeDescriptor* Type;

		mutable TOptional<TArray<FName>> CachedNames;

		/** The parameter names, read once per value (a material's parameters do not change during a query). */
		const TArray<FName>& Names() const
		{
			if (!CachedNames.IsSet())
			{
				TArray<FName> Out;
				switch (Kind)
				{
				case EKind::Scalar: UMaterialEditingLibrary::GetScalarParameterNames(Material, Out); break;
				case EKind::Vector: UMaterialEditingLibrary::GetVectorParameterNames(Material, Out); break;
				case EKind::Texture: UMaterialEditingLibrary::GetTextureParameterNames(Material, Out); break;
				}
				CachedNames = MoveTemp(Out);
			}
			return CachedNames.GetValue();
		}

		/** The parameter named by @p Key (FName equality: case-insensitive, no new name entries for unknown keys). */
		bool Resolve(const rql::Value& Key, FName& Out) const
		{
			const FName Wanted(*TextArg(Key), FNAME_Find);
			const FName* Found = Wanted.IsNone() ? nullptr : Names().FindByKey(Wanted);
			if (!Found)
				return false;
			Out = *Found;
			return true;
		}

		rql::Value Get(const FName& Name) const
		{
			const FHashedMaterialParameterInfo Info(Name);
			switch (Kind)
			{
			case EKind::Scalar:
			{
				float Value = 0.0f;
				return Material->GetScalarParameterValue(Info, Value)
					? rql::Value::number(Value, rql::builtin::single_type()) : rql::Value::null();
			}
			case EKind::Vector:
			{
				FLinearColor Value = FLinearColor::Black;
				return Material->GetVectorParameterValue(Info, Value)
					? Types->WrapStruct(TBaseStructure<FLinearColor>::Get(), &Value) : rql::Value::null();
			}
			case EKind::Texture:
			{
				UTexture* Value = nullptr;
				return Material->GetTextureParameterValue(Info, Value) ? Types->WrapObject(Value) : rql::Value::null();
			}
			}
			return rql::Value::null();
		}
	};

	// ---------------------------------------------------------------- class hooks

	void ObjectMembers(FUnrealMcpRqlTypes&, rql::TypeDescriptor& D)
	{
		const rql::TypeDescriptor* Int = rql::builtin::number_type(true, true, 8);
		FUnrealMcpRqlTypes::SetMember(D, Member("Id", Int, [Int](void* Self)
		{
			return rql::Value::number(static_cast<double>(FUnrealMcpRqlTypes::IdOf(static_cast<UObject*>(Self))), Int);
		}, {}, "object id for this editor session: $ref is Type#Id"));
		FUnrealMcpRqlTypes::SetMember(D, Member("Name", StringType(), [](void* Self) { return Str(static_cast<UObject*>(Self)->GetName()); }));
		FUnrealMcpRqlTypes::SetMember(D, Member("Path", StringType(), [](void* Self) { return Str(static_cast<UObject*>(Self)->GetPathName()); },
			{}, "object path (assets: \"/Game/Materials/M_Red.M_Red\")"));
		D.id_name = "Id";
		D.id_explicit = true;
		D.display_name = "Name";
		D.display_explicit = true;
	}

	/** UnrealMcpRql::AddComponent with the failure as text (the actor method throws it, the exported helper Fail()s it). */
	UActorComponent* AddActorComponent(AActor* Actor, UClass* Class, const FString& Requested, const TFunction<void(UActorComponent*)>& Configure,
		FString& OutError)
	{
		if (!Actor)
		{
			OutError = TEXT("no actor");
			return nullptr;
		}
		if (!Class || !Class->IsChildOf(UActorComponent::StaticClass()) || Class->HasAnyClassFlags(CLASS_Abstract))
		{
			OutError = FString::Printf(TEXT("'%s' is not a component class (e.g. \"StaticMeshComponent\")"), Class ? *Class->GetName() : TEXT("None"));
			return nullptr;
		}
		if (!Requested.IsEmpty() && !FName::IsValidXName(Requested, INVALID_OBJECTNAME_CHARACTERS))
		{
			OutError = FString::Printf(TEXT("'%s' is not a valid component name (spaces and characters such as . : / , are not allowed)"), *Requested);
			return nullptr;
		}
		const FName Name = Requested.IsEmpty() ? MakeUniqueObjectName(Actor, Class, Class->GetFName()) : FName(*Requested);
		if (!Requested.IsEmpty() && StaticFindObjectFast(nullptr, Actor, Name))
		{
			OutError = FString::Printf(TEXT("%s already has a component named '%s'"), *Actor->GetActorLabel(), *Requested);
			return nullptr;
		}
		Actor->Modify();
		UActorComponent* Component = NewObject<UActorComponent>(Actor, Class, Name, RF_Transactional);
		if (!Component)
		{
			OutError = FString::Printf(TEXT("could not create %s"), *Class->GetName());
			return nullptr;
		}
		Actor->AddInstanceComponent(Component);
		if (USceneComponent* Scene = Cast<USceneComponent>(Component))
		{
			if (USceneComponent* Root = Actor->GetRootComponent())
				Scene->AttachToComponent(Root, FAttachmentTransformRules::KeepRelativeTransform);
			else
				Actor->SetRootComponent(Scene);
		}
		if (Configure)
			Configure(Component);
		Component->OnComponentCreated();
		Component->RegisterComponent();
		return Component;
	}

	/** A world-transform member of actors (Location / Rotation / Scale): the struct value, written through its root component. */
	template <typename TValue>
	rql::MemberDescriptor TransformMember(FUnrealMcpRqlTypes& T, const char* Name, const char* Description,
		TValue (*Get)(const AActor*), void (*Set)(AActor*, const TValue&))
	{
		FUnrealMcpRqlTypes* Types = &T;
		UScriptStruct* Struct = TBaseStructure<TValue>::Get();
		return Member(Name, T.ForStruct(Struct),
			[Types, Struct, Get](void* Self) { const TValue Value = Get(static_cast<AActor*>(Self)); return Types->WrapStruct(Struct, &Value); },
			[Types, Set](void* Self, const rql::Value& Value)
			{
				AActor* Actor = static_cast<AActor*>(Self);
				if (!Actor->GetRootComponent())
					Throw(FString::Printf(TEXT("%s has no root component (no transform)"), *Actor->GetActorLabel()));
				Set(Actor, StructArg<TValue>(*Types, Value));
			}, Description);
	}

	/** Make @p Actor a member of exactly the named layers (creating missing ones), through the Layers subsystem. */
	void SetActorLayers(AActor* Actor, const rql::Value& Value)
	{
		TArray<FName> Wanted;
		for (const rql::Value& Item : Items(Value))
		{
			if (!Item.is_string())
				ThrowMismatch(TEXT("a layer name"), Item);
			const FString Name = TextArg(Item).TrimStartAndEnd();
			if (Name.IsEmpty())
				Throw(TEXT("a layer name cannot be empty"));
			Wanted.AddUnique(FName(*Name));
		}
		ULayersSubsystem* Layers = GEditor ? GEditor->GetEditorSubsystem<ULayersSubsystem>() : nullptr;
		if (!Layers)
			Throw(TEXT("the editor's Layers subsystem is not available"));
		if (Actor->GetLevel() && Actor->GetLevel()->bIsPartitioned)
			Throw(FString::Printf(TEXT("%s is in a World Partition level: editor layers do not apply there (World Partition uses data layers)"), *Actor->GetActorLabel()));
		if (!Layers->IsActorValidForLayer(Actor))
			Throw(FString::Printf(TEXT("%s cannot be put on a layer (only actors of the editor world's levels can)"), *Actor->GetActorLabel()));
		TArray<FName> Removed;
		for (const FName& Layer : Actor->Layers)
			if (!Wanted.Contains(Layer))
				Removed.Add(Layer);
		if (Removed.Num())
			Layers->RemoveActorFromLayers(Actor, Removed);
		// AddActorToLayers skips names the actor already holds, so a layer named by an earlier raw write would stay missing.
		for (const FName& Layer : Wanted)
			if (!Layers->IsLayer(Layer))
				Layers->CreateLayer(Layer);
		Layers->AddActorToLayers(Actor, Wanted);
	}

	void ActorMembers(FUnrealMcpRqlTypes& T, rql::TypeDescriptor& D)
	{
		FUnrealMcpRqlTypes* Types = &T;
		const rql::TypeDescriptor* Vector = T.ForStruct(TBaseStructure<FVector>::Get());
		const rql::TypeDescriptor* ActorType = T.ForClass(AActor::StaticClass());
		const rql::TypeDescriptor* ComponentType = T.ForClass(UActorComponent::StaticClass());
		const rql::TypeDescriptor* LevelType = T.ForClass(ULevel::StaticClass());

		FUnrealMcpRqlTypes::SetMember(D, Member("Label", StringType(),
			[](void* Self) { return Str(static_cast<AActor*>(Self)->GetActorLabel()); },
			[](void* Self, const rql::Value& Value) { static_cast<AActor*>(Self)->SetActorLabel(TextArg(Value)); },
			"the name shown in the Outliner"));
		FUnrealMcpRqlTypes::SetMember(D, TransformMember<FVector>(T, "Location", "world location",
			[](const AActor* Actor) { return Actor->GetActorLocation(); },
			[](AActor* Actor, const FVector& Value) { Actor->SetActorLocation(Value); }));
		FUnrealMcpRqlTypes::SetMember(D, TransformMember<FRotator>(T, "Rotation", "world rotation (pitch, yaw, roll)",
			[](const AActor* Actor) { return Actor->GetActorRotation(); },
			[](AActor* Actor, const FRotator& Value) { Actor->SetActorRotation(Value); }));
		FUnrealMcpRqlTypes::SetMember(D, TransformMember<FVector>(T, "Scale", "world scale",
			[](const AActor* Actor) { return Actor->GetActorScale3D(); },
			[](AActor* Actor, const FVector& Value) { Actor->SetActorScale3D(Value); }));
		FUnrealMcpRqlTypes::SetMember(D, Member("Components", T.Registry().list_type(ComponentType, true),
			[Types](void* Self)
			{
				TArray<UActorComponent*> Components;
				static_cast<AActor*>(Self)->GetComponents(Components);
				return Types->WrapObjects(TArray<UObject*>(Components));
			}, {}, "", /*bOwning*/ true));
		FUnrealMcpRqlTypes::SetMember(D, Member("Children", T.Registry().list_type(ActorType, true),
			[Types](void* Self)
			{
				TArray<AActor*> Children;
				static_cast<AActor*>(Self)->GetAttachedActors(Children);
				return Types->WrapObjects(TArray<UObject*>(Children));
			}, {}, "actors attached to this one", /*bOwning*/ true));
		FUnrealMcpRqlTypes::SetMember(D, Member("Parent", ActorType,
			[Types](void* Self) { return Types->WrapObject(static_cast<AActor*>(Self)->GetAttachParentActor()); },
			[Types](void* Self, const rql::Value& Value)
			{
				AActor* Actor = static_cast<AActor*>(Self);
				if (Value.is_null())
				{
					Actor->DetachFromActor(FDetachmentTransformRules::KeepWorldTransform);
					return;
				}
				AActor* Parent = Cast<AActor>(Types->AsObject(Value));
				if (!Parent)
					Throw(TEXT("expected an Actor or null"));
				if (Parent == Actor || Parent->IsAttachedTo(Actor))
					Throw(FString::Printf(TEXT("attaching %s to %s would create a cycle"), *Actor->GetActorLabel(), *Parent->GetActorLabel()));
				Actor->AttachToActor(Parent, FAttachmentTransformRules::KeepWorldTransform);
				if (Actor->GetAttachParentActor() != Parent)
					Throw(FString::Printf(TEXT("could not attach %s to %s%s"), *Actor->GetActorLabel(), *Parent->GetActorLabel(),
						*UnrealMcpRqlAttachFailure(Actor, Parent)));
			}, "the actor this one is attached to (keeps the world transform; null detaches)", false, true));
		FUnrealMcpRqlTypes::SetMember(D, Member("Folder", StringType(),
			[](void* Self)
			{
				const FName Folder = static_cast<AActor*>(Self)->GetFolderPath();
				return Folder.IsNone() ? rql::Value::null() : Str(Folder.ToString());
			},
			[](void* Self, const rql::Value& Value)
			{
				static_cast<AActor*>(Self)->SetFolderPath(Value.is_null() ? NAME_None : FName(*TextArg(Value)));
			},
			"Outliner folder (null: none)", /*bOwning*/ false, /*bNullable*/ true));
		// AActor::Layers is the raw name list: writing it as a property leaves the world without the layer (the Layers panel
		// never lists it), so writes go through the Layers subsystem, as the panel's "Add Selected Actors" does.
		FUnrealMcpRqlTypes::SetMember(D, Member("Layers", T.Registry().list_type(StringType(), false),
			[](void* Self)
			{
				TArray<FString> Names;
				for (const FName& Layer : static_cast<AActor*>(Self)->Layers)
					Names.Add(Layer.ToString());
				return StrList(Names);
			},
			[](void* Self, const rql::Value& Value) { SetActorLayers(static_cast<AActor*>(Self), Value); },
			"editor layers (the Layers panel): set Layers = [\"Props\"] creates missing layers and moves the actor into exactly these"));
		FUnrealMcpRqlTypes::SetMember(D, Member("Level", LevelType,
			[Types](void* Self) { return Types->WrapObject(static_cast<AActor*>(Self)->GetLevel()); }, {}, "", false, true));
		FUnrealMcpRqlTypes::SetMember(D, Member("HiddenInEditor", BoolType(),
			[](void* Self) { return rql::Value::boolean(static_cast<AActor*>(Self)->IsTemporarilyHiddenInEditor()); },
			[](void* Self, const rql::Value& Value) { static_cast<AActor*>(Self)->SetIsTemporarilyHiddenInEditor(BoolArg(Value)); },
			"hidden in the editor viewport (the Outliner eye)"));
		FUnrealMcpRqlTypes::SetMember(D, Member("Selected", BoolType(),
			[](void* Self) { return rql::Value::boolean(static_cast<AActor*>(Self)->IsSelected()); },
			[](void* Self, const rql::Value& Value)
			{
				if (!GEditor)
					Throw(TEXT("no editor"));
				AActor* Actor = static_cast<AActor*>(Self);
				if (Actor->GetWorld() != EditorWorld())
					Throw(FString::Printf(TEXT("%s is not in the editor world"), *Actor->GetActorLabel()));
				const bool bSelect = BoolArg(Value);
				GEditor->SelectActor(Actor, bSelect, /*bNotify*/ true, /*bSelectEvenIfHidden*/ true);
				if (Actor->IsSelected() != bSelect)
					Throw(FString::Printf(TEXT("the editor refused to %s %s (a locked actor, or one inside a level instance)"),
						bSelect ? TEXT("select") : TEXT("deselect"), *Actor->GetActorLabel()));
			}, "selected in the editor (set Selected = true adds to the selection; editor | set Selection = [...] replaces it)"));
		D.display_name = "Label";
		D.display_explicit = true;

		FUnrealMcpRqlTypes::AddMethod(D, Method("Destroy", {}, nullptr, [](void* Self, const std::vector<rql::Value>&) -> rql::Value
		{
			AActor* Actor = static_cast<AActor*>(Self);
			UWorld* World = Actor->GetWorld();
			if (!World || !World->EditorDestroyActor(Actor, /*bShouldModifyLevel*/ true))
				Throw(FString::Printf(TEXT("could not destroy %s"), *Actor->GetActorLabel()));
			return rql::Value::null();
		}, "remove the actor from its level (undoable)"));

		rql::Value ZeroOffset = T.WrapStruct(TBaseStructure<FVector>::Get(), &FVector::ZeroVector);
		FUnrealMcpRqlTypes::AddMethod(D, Method("Duplicate", { FUnrealMcpRqlTypes::OptionalParam("Offset", Vector, ZeroOffset) }, ActorType,
			[Types](void* Self, const std::vector<rql::Value>& Args) -> rql::Value
			{
				AActor* Source = static_cast<AActor*>(Self);
				UWorld* World = Source->GetWorld();
				if (!World)
					Throw(TEXT("the actor has no world"));
				const FVector Offset = StructArg<FVector>(*Types, Args[0]);
				FActorSpawnParameters Params;
				Params.Template = Source;
				Params.ObjectFlags |= RF_Transactional;
				const FTransform Transform(Source->GetActorRotation(), Source->GetActorLocation() + Offset, Source->GetActorScale3D());
				AActor* Copy = World->SpawnActor<AActor>(Source->GetClass(), Transform, Params);
				if (!Copy)
					Throw(FString::Printf(TEXT("could not duplicate %s"), *Source->GetActorLabel()));
				// The template's root keeps its relative transform, which SpawnActor composes with Transform: an
				// unattached source would get its transform applied twice. Put the copy where it belongs.
				Copy->SetActorTransform(Transform, /*bSweep*/ false, nullptr, ETeleportType::TeleportPhysics);
				Copy->PostEditMove(/*bFinished*/ true); // construction scripts ran at the composed transform
				FActorLabelUtilities::SetActorLabelUnique(Copy, Source->GetActorLabel());
				return Types->WrapObject(Copy);
			}, "copy the actor, moved by Offset; returns the copy"));

		FUnrealMcpRqlTypes::AddMethod(D, Method("AddComponent",
			{ FUnrealMcpRqlTypes::Param("ClassName", StringType()), FUnrealMcpRqlTypes::OptionalParam("Name", StringType(), rql::Value::string("")) },
			ComponentType,
			[Types](void* Self, const std::vector<rql::Value>& Args) -> rql::Value
			{
				const FString ClassName = TextArg(Args[0]);
				UClass* Class = FUnrealMcpObjectRef::ResolveClass(ClassName);
				if (!Class || !Class->IsChildOf(UActorComponent::StaticClass()))
					Throw(FString::Printf(TEXT("'%s' is not a component class (e.g. \"StaticMeshComponent\")"), *ClassName));
				FString Error;
				UActorComponent* Component = AddActorComponent(static_cast<AActor*>(Self), Class, TextArg(Args[1]), nullptr, Error);
				if (!Component)
					Throw(Error);
				return Types->WrapObject(Component);
			}, "add a component by class name (scene components attach to the root); returns it"));
	}

	void ComponentMembers(FUnrealMcpRqlTypes& T, rql::TypeDescriptor& D)
	{
		FUnrealMcpRqlTypes* Types = &T;
		// A Blueprint's component templates are objects named "<Variable>_GEN_VARIABLE": they read under the variable name,
		// the name the components made from them have in placed actors.
		FUnrealMcpRqlTypes::SetMember(D, Member("Name", StringType(), [](void* Self)
		{
			const UActorComponent* Component = static_cast<UActorComponent*>(Self);
			FString Name = Component->GetName();
			if (Component->HasAnyFlags(RF_ArchetypeObject))
				Name.RemoveFromEnd(USimpleConstructionScript::ComponentTemplateNameSuffix);
			return Str(Name);
		}));
		FUnrealMcpRqlTypes::SetMember(D, Member("Owner", T.ForClass(AActor::StaticClass()),
			[Types](void* Self) { return Types->WrapObject(static_cast<UActorComponent*>(Self)->GetOwner()); }, {}, "the owning actor", false, true));
		FUnrealMcpRqlTypes::AddMethod(D, Method("Destroy", {}, nullptr, [](void* Self, const std::vector<rql::Value>&) -> rql::Value
		{
			UActorComponent* Component = static_cast<UActorComponent*>(Self);
			AActor* Owner = Component->GetOwner();
			if (!Owner || !Owner->GetInstanceComponents().Contains(Component))
				Throw(TEXT("only components added to the actor instance can be destroyed, not the ones of its class or Blueprint"));
			Owner->Modify();
			Owner->RemoveInstanceComponent(Component);
			Component->DestroyComponent();
			return rql::Value::null();
		}, "remove a component added to this actor instance"));
	}

	/** The local-space box of a volume's brush polygons (invalid when it has no brush or no polygons). */
	FBox VolumeBrushBox(const AVolume* Volume)
	{
		FBox Box(ForceInit);
		if (Volume->Brush && Volume->Brush->Polys)
		{
			for (const FPoly& Poly : Volume->Brush->Polys->Element)
				for (const FVector3f& Vertex : Poly.Vertices)
					Box += FVector(Vertex);
		}
		return Box;
	}

	void VolumeMembers(FUnrealMcpRqlTypes& T, rql::TypeDescriptor& D)
	{
		FUnrealMcpRqlTypes* Types = &T;
		UScriptStruct* VectorStruct = TBaseStructure<FVector>::Get();
		// FBox has no TBaseStructure specialization in every supported engine version: its reflected struct by path.
		UScriptStruct* BoxStruct = FindObject<UScriptStruct>(nullptr, TEXT("/Script/CoreUObject.Box"));
		// A volume is its brush: without one (placed from code, or a broken copy) it has no shape, so a NavMeshBoundsVolume
		// builds no navigation and a TriggerVolume never overlaps; null tells that apart from a small box.
		rql::MemberDescriptor Extent = Member("BrushExtent", T.ForStruct(VectorStruct),
			[Types, VectorStruct](void* Self)
			{
				const FBox Box = VolumeBrushBox(static_cast<AVolume*>(Self));
				if (!Box.IsValid)
					return rql::Value::null();
				const FVector Extent = Box.GetExtent();
				return Types->WrapStruct(VectorStruct, &Extent);
			},
			[Types](void* Self, const rql::Value& Value)
			{
				// The engine's rollback writes the old value back through this setter: null (no brush) and the current extent
				// change nothing, so a refused or rolled-back write never turns a cylinder or custom brush into a box.
				if (Value.is_null())
					return;
				AVolume* Volume = static_cast<AVolume*>(Self);
				const FVector Wanted = StructArg<FVector>(*Types, Value);
				const FBox Current = VolumeBrushBox(Volume);
				if (Current.IsValid && Current.GetExtent().Equals(Wanted, UE_KINDA_SMALL_NUMBER))
					return;
				UnrealMcpRqlBuildVolumeBox(Volume, Wanted);
			},
			"half-size of the volume's box brush in local space, cm (null = no brush: the volume has no shape); assigning rebuilds "
			"it as a box of that half-size (Scale still multiplies it; undoable)", false, true);
		// Checked before any write, dry runs included.
		Extent.validate = [Types](void*, const rql::Value& Value) -> std::string
		{
			if (Value.is_null())
				return "a volume needs a brush: give BrushExtent a half-size such as \"(1000, 1000, 500)\"";
			try
			{
				const FVector Wanted = StructArg<FVector>(*Types, Value);
				if (Wanted.X > 0.0 && Wanted.Y > 0.0 && Wanted.Z > 0.0)
					return std::string();
			}
			catch (const std::exception& Error)
			{
				return Error.what();
			}
			return "every half-size of BrushExtent must be > 0, e.g. \"(1000, 1000, 500)\"";
		};
		FUnrealMcpRqlTypes::SetMember(D, MoveTemp(Extent));
		if (!BoxStruct)
			return;
		FUnrealMcpRqlTypes::SetMember(D, Member("BrushBounds", T.ForStruct(BoxStruct),
			[Types, BoxStruct](void* Self)
			{
				const AVolume* Volume = static_cast<AVolume*>(Self);
				const FBox Local = VolumeBrushBox(Volume);
				if (!Local.IsValid)
					return rql::Value::null();
				const FBox World = Local.TransformBy(Volume->GetActorTransform());
				return Types->WrapStruct(BoxStruct, &World);
			}, {}, "world-space box the brush covers (Min, Max; null = no brush)", false, true));
	}

	void LevelMembers(FUnrealMcpRqlTypes& T, rql::TypeDescriptor& D)
	{
		FUnrealMcpRqlTypes* Types = &T;
		FUnrealMcpRqlTypes::SetMember(D, Member("Map", StringType(), [](void* Self) { return Str(ShortPackageName(static_cast<ULevel*>(Self))); },
			{}, "map asset name"));
		FUnrealMcpRqlTypes::SetMember(D, Member("Package", StringType(),
			[](void* Self) { const UPackage* Package = static_cast<ULevel*>(Self)->GetOutermost(); return Str(Package ? Package->GetName() : FString()); }));
		FUnrealMcpRqlTypes::SetMember(D, Member("IsPersistent", BoolType(),
			[](void* Self) { return rql::Value::boolean(static_cast<ULevel*>(Self)->IsPersistentLevel()); }));
		FUnrealMcpRqlTypes::SetMember(D, Member("IsCurrent", BoolType(),
			[](void* Self)
			{
				ULevel* Level = static_cast<ULevel*>(Self);
				return rql::Value::boolean(Level->GetWorld() && Level->GetWorld()->GetCurrentLevel() == Level);
			},
			[](void* Self, const rql::Value& Value)
			{
				if (!BoolArg(Value))
					Throw(TEXT("make another level current instead"));
				MakeLevelCurrent(static_cast<ULevel*>(Self));
			}, "new actors spawn into the current level"));
		FUnrealMcpRqlTypes::SetMember(D, Member("IsVisible", BoolType(), [](void* Self) { return rql::Value::boolean(static_cast<ULevel*>(Self)->bIsVisible); },
			[](void* Self, const rql::Value& Value)
			{
				ULevel* Level = static_cast<ULevel*>(Self);
				const bool bVisible = BoolArg(Value);
				// The Levels panel's eye: shows / hides the level's actors in the editor (recorded for undo, marks the map unsaved).
				UEditorLevelUtils::SetLevelVisibility(Level, bVisible, /*bForceLayersVisible*/ false);
				if (Level->bIsVisible != bVisible)
					Throw(FString::Printf(TEXT("could not %s the level"), bVisible ? TEXT("show") : TEXT("hide")));
			}, "shown in the editor (the Levels panel's eye; set IsVisible = false hides a sublevel's actors)"));
		FUnrealMcpRqlTypes::SetMember(D, Member("Actors", T.Registry().list_type(T.ForClass(AActor::StaticClass()), true),
			[Types](void* Self)
			{
				TArray<UObject*> Actors;
				for (AActor* Actor : static_cast<ULevel*>(Self)->Actors)
				{
					if (IsValid(Actor))
						Actors.Add(Actor);
				}
				return Types->WrapObjects(Actors);
			}, {}, "", /*bOwning*/ true));
		D.display_name = "Map";
		D.display_explicit = true;
	}

	void WorldMembers(FUnrealMcpRqlTypes& T, rql::TypeDescriptor& D)
	{
		FUnrealMcpRqlTypes* Types = &T;
		const rql::TypeDescriptor* LevelType = T.ForClass(ULevel::StaticClass());
		FUnrealMcpRqlTypes::SetMember(D, Member("Map", StringType(), [](void* Self) { return Str(ShortPackageName(static_cast<UWorld*>(Self))); }));
		FUnrealMcpRqlTypes::SetMember(D, Member("Levels", T.Registry().list_type(LevelType, true),
			[Types](void* Self) { return Types->WrapObjects(TArray<UObject*>(static_cast<UWorld*>(Self)->GetLevels())); }, {}, "", /*bOwning*/ true));
		FUnrealMcpRqlTypes::SetMember(D, Member("PersistentLevel", LevelType,
			[Types](void* Self) { return Types->WrapObject(static_cast<UWorld*>(Self)->PersistentLevel); }, {}, "", false, true));
		FUnrealMcpRqlTypes::SetMember(D, Member("CurrentLevel", LevelType,
			[Types](void* Self) { return Types->WrapObject(static_cast<UWorld*>(Self)->GetCurrentLevel()); },
			[Types](void* Self, const rql::Value& Value)
			{
				ULevel* Level = Cast<ULevel>(Types->AsObject(Value));
				if (!Level || Level->GetWorld() != static_cast<UWorld*>(Self))
					Throw(TEXT("expected a level of this world"));
				MakeLevelCurrent(Level);
			}, "", false, true));
		D.display_name = "Map";
		D.display_explicit = true;
	}

	void MaterialMembers(FUnrealMcpRqlTypes& T, rql::TypeDescriptor& D)
	{
		FUnrealMcpRqlTypes* Types = &T;
		using EKind = FMaterialParameters::EKind;
		struct FParameterMap
		{
			const char* Name;
			EKind Kind;
			const rql::TypeDescriptor* Value;
			bool bNullable;
			const char* Description;
		};
		const FParameterMap Maps[] = {
			{ "Scalars", EKind::Scalar, rql::builtin::single_type(), false, "scalar parameters by name (writable on material instances)" },
			{ "Vectors", EKind::Vector, T.ForStruct(TBaseStructure<FLinearColor>::Get()), false, "vector parameters by name (writable on material instances)" },
			{ "Textures", EKind::Texture, T.ForClass(UTexture::StaticClass()), true, "texture parameters by name (writable on material instances)" },
		};
		for (const FParameterMap& Map : Maps)
		{
			const rql::TypeDescriptor* MapType = T.Registry().map_type(StringType(), Map.Value, Map.bNullable);
			const EKind Kind = Map.Kind;
			FUnrealMcpRqlTypes::SetMember(D, Member(Map.Name, MapType, [Types, Kind, MapType](void* Self)
			{
				return rql::Value::map(std::make_shared<FMaterialParameters>(Types, static_cast<UMaterialInterface*>(Self), Kind, MapType));
			}, {}, Map.Description));
		}
	}

	/**
	 * The undoable (@p bRedo false) or redoable (true) transactions as queue indices [First, End). The queue holds the done
	 * ones, then the GetUndoCount() undone ones at its end; an undo barrier stops undo before it. Empty without an editor.
	 */
	void UndoBounds(UTransactor* Trans, bool bRedo, int32& First, int32& End)
	{
		First = End = 0;
		if (!Trans)
			return;
		const int32 Done = Trans->GetQueueLength() - Trans->GetUndoCount();
		First = bRedo ? Done : FMath::Clamp(Trans->GetCurrentUndoBarrier(), 0, Done);
		// Read inside a mutation, the queue ends with that mutation's own open transaction: not a step Undo can take yet.
		End = bRedo ? Trans->GetQueueLength() : FMath::Max(First, Done - (Trans->IsActive() ? 1 : 0));
	}

	UTransactor* Transactor()
	{
		return GEditor ? GEditor->Trans.Get() : nullptr;
	}

	int32 UndoSteps(bool bRedo)
	{
		int32 First, End;
		UndoBounds(Transactor(), bRedo, First, End);
		return End - First;
	}

	/** The titles of the undoable (newest first) or redoable (next redo first) transactions, at most @p Limit. */
	TArray<FString> UndoTitles(bool bRedo, int32 Limit = 100)
	{
		UTransactor* Trans = Transactor();
		int32 First, End;
		UndoBounds(Trans, bRedo, First, End);
		TArray<FString> Titles;
		for (int32 Step = 0; Step < End - First && Titles.Num() < Limit; ++Step)
		{
			const FTransaction* Transaction = Trans->GetTransaction(bRedo ? First + Step : End - 1 - Step);
			Titles.Add(Transaction ? Transaction->GetTitle().ToString() : FString());
		}
		return Titles;
	}

	FString UndoRefusal(bool bRedo, int32 Steps);

	/**
	 * Spawn checks before the first spawn (RQL call validation, dry runs too): range(0, 300) | call editor.SpawnActor("Typo", ...)
	 * fails as a whole instead of after 0 spawns or, worse, failing half-way. One resolution per distinct name and call.
	 */
	void EditorCallChecks(FUnrealMcpRqlTypes&, rql::TypeDescriptor& D)
	{
		for (rql::MethodDescriptor& Method : D.methods)
		{
			// Undo / Redo refuse before anything runs, so a dry run reports the refusal too.
			if (Method.name == "Undo" || Method.name == "Redo")
			{
				const bool bRedo = Method.name == "Redo";
				Method.validate = [bRedo](void*, const std::vector<rql::Value>& Args) -> std::string
				{
					const int32 Steps = !Args.empty() && Args[0].is_number() ? static_cast<int32>(Args[0].as_number()) : 1;
					return UnrealMcpRqlToStd(UndoRefusal(bRedo, Steps));
				};
				continue;
			}
			const bool bAssetOnly = Method.name == "SpawnActorFromAsset";
			if (!bAssetOnly && Method.name != "SpawnActor")
				continue;
			TSharedRef<TMap<FString, FString>> Checked = MakeShared<TMap<FString, FString>>();
			Method.validate = [bAssetOnly, Checked](void*, const std::vector<rql::Value>& Args) -> std::string
			{
				if (Args.empty() || !Args[0].is_string())
					return std::string();
				const FString Name = UnrealMcpRqlFromStd(Args[0].as_string());
				if (const FString* Known = Checked->Find(Name))
					return UnrealMcpRqlToStd(*Known);
				return UnrealMcpRqlToStd(Checked->Add(Name, UnrealMcpRqlSpawnRefusal(Name, bAssetOnly)));
			};
		}
	}

	void EditorMembers(FUnrealMcpRqlTypes& T, rql::TypeDescriptor& D)
	{
		FUnrealMcpRqlTypes* Types = &T;
		const rql::TypeDescriptor* ActorType = T.ForClass(AActor::StaticClass());
		FUnrealMcpRqlTypes::SetMember(D, Member("IsPlaying", BoolType(),
			// A requested stop counts as stopped (RequestEndPlayMap acts on the next tick), so the receipt's read-back
			// value of set IsPlaying = false is false (RQL reads written members back after the write).
			[](void*) { return rql::Value::boolean(GEditor && GEditor->IsPlaySessionInProgress() && !GEditor->ShouldEndPlayMap()); },
			[](void*, const rql::Value& Value)
			{
				if (!GEditor)
					Throw(TEXT("no editor"));
				const bool bPlay = BoolArg(Value);
				if (bPlay && !GEditor->IsPlaySessionInProgress())
					GEditor->RequestPlaySession(FRequestPlaySessionParams());
				else if (!bPlay && GEditor->IsPlaySessionInProgress())
					GEditor->RequestEndPlayMap();
			}, "Play In Editor (starts / stops on the next editor tick)"));
		FUnrealMcpRqlTypes::SetMember(D, Member("IsPaused", BoolType(),
			[](void*) { return rql::Value::boolean(GEditor && GEditor->PlayWorld && GEditor->PlayWorld->bDebugPauseExecution); },
			[](void*, const rql::Value& Value)
			{
				if (!GEditor || !GEditor->PlayWorld)
					Throw(TEXT("not playing"));
				UnrealMcpRql::PausePlay(BoolArg(Value));
			}, "Play In Editor paused"));
		FUnrealMcpRqlTypes::SetMember(D, Member("PlayState", T.ForStruct(FUnrealMcpPlayState::StaticStruct()),
			[Types](void*)
			{
				const FUnrealMcpPlayState State = UnrealMcpRql::ReadPlayState();
				return Types->WrapStruct(FUnrealMcpPlayState::StaticStruct(), &State);
			}, {}, "the running play session: Playing, Paused, Time, Pawn, PawnClass, Location, Velocity, Speed, MovementMode, "
			"Crouching, MaxWalkSpeed, MappingContexts (play test with call StartPlay / AdvancePlay; Moved, MeasuredVelocity and Turned read 0 here: AdvancePlay's own result has them)"));
		FUnrealMcpRqlTypes::SetMember(D, Member("Selection", T.Registry().list_type(ActorType, true),
			[Types](void*) { return Types->WrapObjects(SelectedActors()); },
			[Types](void*, const rql::Value& Value)
			{
				if (!GEditor)
					Throw(TEXT("no editor"));
				if (!Value.is_list())
					Throw(TEXT("expected a list of actors"));
				TArray<AActor*> Actors;
				for (size_t Index = 0, Count = Value.list().size(); Index < Count; ++Index)
				{
					AActor* Actor = Cast<AActor>(Types->AsObject(Value.list().at(Index)));
					if (!Actor)
						Throw(TEXT("expected a list of actors"));
					Actors.Add(Actor);
				}
				GEditor->SelectNone(/*bNoteSelectionChange*/ false, /*bDeselectBSPSurfs*/ true);
				for (AActor* Actor : Actors)
					GEditor->SelectActor(Actor, /*bInSelected*/ true, /*bNotify*/ false);
				GEditor->NoteSelectionChange();
			}, "the selected actors"));
		FUnrealMcpRqlTypes::SetMember(D, Member("World", T.ForClass(UWorld::StaticClass()),
			[Types](void*) { return Types->WrapObject(EditorWorld()); }, {}, "the editor world", false, true));
		FUnrealMcpRqlTypes::SetMember(D, Member("CurrentLevel", T.ForClass(ULevel::StaticClass()),
			[Types](void*) { UWorld* World = EditorWorld(); return Types->WrapObject(World ? World->GetCurrentLevel() : nullptr); },
			[Types](void*, const rql::Value& Value)
			{
				MakeLevelCurrent(Cast<ULevel>(Types->AsObject(Value)));
			}, "the level new actors spawn into", false, true));
		// The editor's transaction buffer (Edit > Undo History), so an agent can tell what Ctrl+Z / Ctrl+Y would revert.
		const rql::TypeDescriptor* Titles = T.Registry().list_type(StringType(), false);
		FUnrealMcpRqlTypes::SetMember(D, Member("UndoHistory", Titles,
			[](void*) { return StrList(UndoTitles(/*bRedo*/ false)); }, {},
			"titles of the transactions Undo would revert, the next one first (RQL mutations are \"RQL: <query>\"); at most 100"));
		FUnrealMcpRqlTypes::SetMember(D, Member("RedoHistory", Titles,
			[](void*) { return StrList(UndoTitles(/*bRedo*/ true)); }, {},
			"titles of the undone transactions Redo would restore, the next one first; at most 100"));
		FUnrealMcpRqlTypes::SetMember(D, Member("UndoCount", IntType(),
			[](void*) { return rql::Value::number(UndoSteps(/*bRedo*/ false)); }, {}, "how many steps can be undone"));
		FUnrealMcpRqlTypes::SetMember(D, Member("RedoCount", IntType(),
			[](void*) { return rql::Value::number(UndoSteps(/*bRedo*/ true)); }, {}, "how many undone steps can be redone"));
		FUnrealMcpRqlTypes::SetMember(D, Member("NextUndo", StringType(),
			[](void*) { const TArray<FString> Next = UndoTitles(/*bRedo*/ false, 1); return Next.Num() ? Str(Next[0]) : rql::Value::null(); }, {},
			"title of the transaction Undo reverts next (null = nothing to undo)", false, true));
		FUnrealMcpRqlTypes::SetMember(D, Member("NextRedo", StringType(),
			[](void*) { const TArray<FString> Next = UndoTitles(/*bRedo*/ true, 1); return Next.Num() ? Str(Next[0]) : rql::Value::null(); }, {},
			"title of the transaction Redo restores next (null = nothing to redo)", false, true));
		// The identity members of every object are noise on the operations object.
		D.id_name.clear();
		D.display_name.clear();
	}

	// ---------------------------------------------------------------- functions

	/** The first @p Limit items of @p Items in @p Less order (a partial sort: only the kept items are ordered). */
	template <typename T, typename TLess>
	void SortAndCap(TArray<T>& Items, int32 Limit, TLess Less)
	{
		if (Items.Num() > Limit)
		{
			std::nth_element(Items.GetData(), Items.GetData() + Limit, Items.GetData() + Items.Num(), Less);
			Items.SetNum(Limit);
		}
		std::sort(Items.GetData(), Items.GetData() + Items.Num(), Less);
	}

	/** A class listings show: not deprecated / replaced / hidden, not a Blueprint compiler's skeleton or leftover. */
	bool IsListedClass(const UClass* Class)
	{
		if (!Class || Class->HasAnyClassFlags(CLASS_Deprecated | CLASS_NewerVersionExists | CLASS_Hidden))
			return false;
		const FString Name = Class->GetName();
		return !Name.StartsWith(TEXT("SKEL_")) && !Name.StartsWith(TEXT("REINST_")) && !Name.StartsWith(TEXT("TRASHCLASS_"));
	}

	/** Class default objects of a base: loaded classes, plus Blueprint classes by path that load as the query reads them. */
	class FClassDefaultsList final : public rql::IListAdapter
	{
	public:
		struct FEntry
		{
			FName Name;               // the class name (sort key)
			UClass* Class = nullptr;  // loaded
			FString Path;             // else the generated class path, loaded on read
		};

		FClassDefaultsList(FUnrealMcpRqlTypes* InTypes, TArray<FEntry> InEntries, const rql::TypeDescriptor* InType)
			: Types(InTypes), Entries(MoveTemp(InEntries)), Type(InType)
		{
		}
		size_t size() const override { return static_cast<size_t>(Entries.Num()); }
		rql::Value at(size_t Index) const override
		{
			if (static_cast<int32>(Index) >= Entries.Num())
				return rql::Value::missing();
			const FEntry& Entry = Entries[static_cast<int32>(Index)];
			UClass* Class = Entry.Class ? Entry.Class : Cast<UClass>(FUnrealMcpObjectRef::LoadObjectQuiet(UClass::StaticClass(), Entry.Path));
			return Class ? Types->WrapObject(Class->GetDefaultObject()) : rql::Value::null();
		}
		const rql::TypeDescriptor* type() const override { return Type; }

	private:
		FUnrealMcpRqlTypes* Types;
		TArray<FEntry> Entries;
		const rql::TypeDescriptor* Type;
	};

	rql::Value ErrorValue(const char* Code, const FString& Message)
	{
		return rql::Value::error(Code, UnrealMcpRqlToStd(Message));
	}

	rql::Value FindActor(const std::vector<rql::Value>& Args, FUnrealMcpRqlTypes& Types)
	{
		if (Args.size() != 1 || !Args[0].is_string() || Args[0].as_string().empty())
			return ErrorValue("type-mismatch", TEXT("unreal.find(label) expects an actor label, name or path"));
		const FString Key = UnrealMcpRqlFromStd(Args[0].as_string());
		AActor* Actor = FUnrealMcpObjectRef::ResolveActor(Key);
		if (Actor)
			return Types.WrapObject(Actor);
		// A World Partition actor that is not loaded has a descriptor, not an actor: name it and how to load it.
		const FString Wanted = Key.TrimStartAndEnd();
		const TArray<FUnrealMcpUnloadedActor>& Unloaded = UnrealMcpRqlWorldPartition::UnloadedForRequest(EditorWorld());
		for (const FUnrealMcpUnloadedActor& Row : Unloaded)
		{
			if (UnrealMcpRqlWorldPartition::Matches(Row, Wanted))
				return ErrorValue("not-loaded", FString::Printf(TEXT("'%s' (%s) is a World Partition actor that is not loaded; load it first: "
					"rql-query editor | call LoadActors([\"%s\"]) (changes nothing saved), then unreal.find(\"%s\") finds it"),
					*Row.Label, *Row.Class, *Row.Label, *Row.Label));
		}
		// The key is matched as given (a trailing space is no typo to forgive silently): the nearest labels are named instead.
		// The suggestions come before the level path: passed on as an argument, RQL shows at most 300 characters of the message.
		const FString Similar = UnrealMcpRqlSimilarActors(Key, nullptr, &Unloaded);
		if (!Similar.IsEmpty())
			return ErrorValue("not-found", FString::Printf(TEXT("no actor with the label, name or path '%s'; %s (in the level open in the editor, \"%s\")"),
				*Key, *Similar, *OpenLevelPath()));
		return ErrorValue("not-found", FString::Printf(TEXT("no actor with the label, name or path '%s' in the level open in the editor, \"%s\"; %s"),
			*Key, *OpenLevelPath(), *UnrealMcpRqlFromStd(UnrealMcpRqlGuide::OpenLevelHint())));
	}

	/**
	 * unreal.asset(path) found nothing: empty stays a valid "does it exist?" answer (`| count` is 0), but an empty table must
	 * not read as "this asset has no such data". Names what happened: the shell that rewrote the path, or similar assets.
	 */
	rql::Diagnostic MissingAssetWarning(const FString& Path)
	{
		const FString Trimmed = Path.TrimStartAndEnd();
		const int32 Game = Trimmed.Find(TEXT("/Game/"));
		const bool bRewritten = Trimmed.Len() > 1 && Trimmed[1] == TEXT(':') && Game != INDEX_NONE;
		const FString Hint = bRewritten
			? FString::Printf(TEXT("the path was rewritten before it got here: Git Bash (MSYS) turns an argument like unreal.asset(\"/Game/...\") into a Windows path; send %s with MSYS_NO_PATHCONV=1 set, or the query in a JSON file"), *Trimmed.RightChop(Game))
			: FString(TEXT("find it: unreal.assets(\"<Class>\") | where Name contains \"...\" | select Name Path"));
		return rql::Diagnostic::warning("asset-not-found",
			UnrealMcpRqlToStd(FString::Printf(TEXT("no asset at '%s'%s: unreal.asset(path) is empty, so nothing after it ran on an asset"), *Path, *UnrealMcpRqlSimilarAssetsOfAnyClass(bRewritten ? Trimmed.RightChop(Game) : Trimmed))),
			UnrealMcpRqlToStd(Hint));
	}

	rql::Value LoadAsset(const std::vector<rql::Value>& Args, FUnrealMcpRqlTypes& Types)
	{
		if (Args.size() != 1 || !Args[0].is_string())
			return ErrorValue("type-mismatch", TEXT("unreal.asset(path) expects an asset path such as \"/Game/Materials/M_Red\""));
		const FString Path = UnrealMcpRqlFromStd(Args[0].as_string());
		UObject* Asset = FUnrealMcpObjectRef::LoadObjectQuiet(UObject::StaticClass(), Path);
		if (!Asset)
			Types.AddWarning(MissingAssetWarning(Path));
		return Types.WrapObject(Asset);
	}

	rql::Value FindAssets(const std::vector<rql::Value>& Args, FUnrealMcpRqlTypes& Types)
	{
		if (Args.empty() || Args.size() > 2 || !Args[0].is_string() || (Args.size() == 2 && !Args[1].is_string()))
			return ErrorValue("type-mismatch", TEXT("unreal.assets(class, path?) expects a class name such as \"Material\" and an optional content path"));
		FString ClassName = UnrealMcpRqlFromStd(Args[0].as_string()).TrimStartAndEnd();
		ClassName.RemoveFromStart(TEXT("t:"));
		UClass* Class = ClassName.IsEmpty() ? UObject::StaticClass() : FUnrealMcpObjectRef::ResolveClass(ClassName);
		if (!Class)
			return ErrorValue("not-found", FString::Printf(TEXT("no class '%s'"), *ClassName));
		// No path in a query: /Game, or engine and plugin content ("/Niagara/...") when the project has no asset of the
		// class, rather than an empty list that reads as "the editor has none". A mutation stays in /Game: engine content
		// is changed only when a path names it.
		const bool bPath = Args.size() == 2;
		return UnrealMcpRqlAssetList(Types, Class, bPath ? UnrealMcpRqlFromStd(Args[1].as_string()) : FString(),
			/*bAllRootsWhenEmpty*/ !bPath && Class != UObject::StaticClass() && !Types.IsMutationRequest());
	}

	rql::Value ListClasses(const std::vector<rql::Value>& Args, const rql::TypeDescriptor* ClassInfoType)
	{
		const FString BaseName = !Args.empty() && Args[0].is_string() ? UnrealMcpRqlFromStd(Args[0].as_string()) : FString(TEXT("Actor"));
		const FString Filter = Args.size() > 1 && Args[1].is_string() ? UnrealMcpRqlFromStd(Args[1].as_string()) : FString();
		UClass* Base = FUnrealMcpObjectRef::ResolveClass(BaseName);
		if (!Base)
			return ErrorValue("not-found", FString::Printf(TEXT("no class '%s'"), *BaseName));
		TArray<UClass*> Candidates;
		GetDerivedClasses(Base, Candidates, /*bRecursive*/ true);
		Candidates.Add(Base);
		TArray<UClass*> Found;
		for (UClass* Class : Candidates)
		{
			if (IsListedClass(Class) && (Filter.IsEmpty() || Class->GetName().Contains(Filter)))
				Found.Add(Class);
		}
		SortAndCap(Found, 500, [](const UClass* A, const UClass* B) { return A->GetFName().LexicalLess(B->GetFName()); });
		std::vector<rql::Value> Items;
		Items.reserve(static_cast<size_t>(Found.Num()));
		for (UClass* Class : Found)
		{
			auto Info = std::make_shared<FClassInfo>();
			Info->Name = UnrealMcpRqlToStd(Class->GetName());
			Info->Path = UnrealMcpRqlToStd(Class->GetPathName());
			Info->Parent = Class->GetSuperClass() ? UnrealMcpRqlToStd(Class->GetSuperClass()->GetName()) : std::string();
			Info->Abstract = Class->HasAnyClassFlags(CLASS_Abstract);
			Info->Blueprint = Class->ClassGeneratedBy != nullptr;
			Items.push_back(rql::Value::structure(ClassInfoType, std::static_pointer_cast<void>(Info)));
		}
		return rql::Value::list_of(std::move(Items));
	}
}

using namespace UnrealMcpRqlCoreLocal;

rql::Value UnrealMcpRqlAssetList(FUnrealMcpRqlTypes& Types, UClass* Class, const FString& Path, bool bAllRootsWhenEmpty)
{
	IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
	FARFilter Filter;
	if (Class && Class != UObject::StaticClass())
	{
		Filter.ClassPaths.Add(Class->GetClassPathName());
		Filter.bRecursiveClasses = true;
	}
	Filter.PackagePaths.Add(FName(*(Path.IsEmpty() ? FString(TEXT("/Game")) : Path)));
	Filter.bRecursivePaths = true;
	TArray<FAssetData> Assets;
	Registry.GetAssets(Filter, Assets);
	if (Assets.Num() == 0 && bAllRootsWhenEmpty)
	{
		Filter.PackagePaths.Reset(); // every mounted content root
		Registry.GetAssets(Filter, Assets);
	}
	// By package, then asset name (FName order: no string building per comparison); only the kept assets are sorted.
	SortAndCap(Assets, UnrealMcpRqlMaxAssets, [](const FAssetData& A, const FAssetData& B)
	{
		return A.PackageName != B.PackageName ? A.PackageName.LexicalLess(B.PackageName) : A.AssetName.LexicalLess(B.AssetName);
	});
	const rql::TypeDescriptor* Element = Types.ForClass(Class ? Class : UObject::StaticClass());
	return rql::Value::list(std::make_shared<FAssetList>(&Types, MoveTemp(Assets), Types.Registry().list_type(Element, true)));
}

/** " (did you mean ...?)" for the asset name @p Text means, among @p Assets: its exact matches, else partial ones. */
static FString SimilarAssetsAmong(const TArray<FAssetData>& Assets, const FString& Text)
{
	// The asset name the text means: the last path part, without an object suffix ("/Game/A/SM_Rock.SM_Rock").
	FString Name = Text.TrimStartAndEnd();
	Name.Split(TEXT("/"), nullptr, &Name, ESearchCase::CaseSensitive, ESearchDir::FromEnd);
	Name.Split(TEXT("."), &Name, nullptr);
	if (Name.IsEmpty())
		return FString();
	TArray<FString> Exact, Partial;
	for (const FAssetData& Data : Assets)
	{
		const FString AssetName = Data.AssetName.ToString();
		if (AssetName.Equals(Name, ESearchCase::IgnoreCase))
			Exact.Add(Data.PackageName.ToString());
		else if ((Name.Len() >= 3 && AssetName.Contains(Name)) || (AssetName.Len() >= 4 && Name.Contains(AssetName)))
			Partial.Add(Data.PackageName.ToString());
	}
	TArray<FString>& Hits = Exact.Num() > 0 ? Exact : Partial;
	if (Hits.Num() == 0)
		return FString();
	Hits.Sort([](const FString& A, const FString& B)
	{
		// The project's assets first: the cap must not leave only engine content.
		const bool bGameA = A.StartsWith(TEXT("/Game/"));
		return bGameA != B.StartsWith(TEXT("/Game/")) ? bGameA : A < B;
	});
	if (Hits.Num() > 3)
		Hits.SetNum(3);
	return FString::Printf(TEXT(" (did you mean %s?)"), *FString::Join(Hits, TEXT(", ")));
}

FString UnrealMcpRqlSimilarAssets(UClass* Class, const FString& Text)
{
	if (Class && Class->IsChildOf(AActor::StaticClass()))
	{
		const FString Actors = UnrealMcpRqlSimilarActors(Text, Class);
		return Actors.IsEmpty() ? Actors : TEXT(" (") + Actors + TEXT(")");
	}
	if (!Class || Class == UObject::StaticClass() || Class->IsChildOf(UClass::StaticClass()))
		return FString();
	IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
	TArray<FAssetData> Assets;
	Registry.GetAssetsByClass(Class->GetClassPathName(), Assets, /*bSearchSubClasses*/ true);
	return SimilarAssetsAmong(Assets, Text);
}

FString UnrealMcpRqlSimilarAssetsOfAnyClass(const FString& Text)
{
	IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
	TArray<FAssetData> Assets;
	Registry.GetAllAssets(Assets);
	return SimilarAssetsAmong(Assets, Text);
}

rql::Value UnrealMcpRqlClassDefaultsList(FUnrealMcpRqlTypes& Types, UClass* Base)
{
	TArray<FClassDefaultsList::FEntry> Entries;
	// Keyed by the full class path: Blueprints of the same name in different folders are different classes.
	TSet<FTopLevelAssetPath> Seen;
	if (Base)
	{
		TArray<UClass*> Loaded;
		GetDerivedClasses(Base, Loaded, /*bRecursive*/ true);
		for (UClass* Class : Loaded)
		{
			Seen.Add(Class->GetClassPathName());
			if (IsListedClass(Class) && !Class->HasAnyClassFlags(CLASS_Abstract))
				Entries.Add({ Class->GetFName(), Class, FString() });
		}
		// The project's Blueprint classes that are not loaded yet (the asset registry knows them without loading).
		IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
		TSet<FTopLevelAssetPath> Derived;
		Registry.GetDerivedClassNames({ Base->GetClassPathName() }, TSet<FTopLevelAssetPath>(), Derived);
		for (const FTopLevelAssetPath& Path : Derived)
		{
			if (Seen.Contains(Path) || !Path.GetPackageName().ToString().StartsWith(TEXT("/Game")))
				continue;
			if (UClass* Class = FindObject<UClass>(Path)) // loaded after all (e.g. under another name)
			{
				if (IsListedClass(Class) && !Class->HasAnyClassFlags(CLASS_Abstract))
					Entries.Add({ Class->GetFName(), Class, FString() });
				continue;
			}
			Entries.Add({ Path.GetAssetName(), nullptr, Path.ToString() });
		}
	}
	SortAndCap(Entries, UnrealMcpRqlMaxAssets, [](const FClassDefaultsList::FEntry& A, const FClassDefaultsList::FEntry& B)
	{
		return A.Name.LexicalLess(B.Name);
	});
	const rql::TypeDescriptor* Element = Types.ForClass(Base ? Base : UObject::StaticClass());
	return rql::Value::list(std::make_shared<FClassDefaultsList>(&Types, MoveTemp(Entries), Types.Registry().list_type(Element, true)));
}

void UnrealMcpRqlConfigureCore(FUnrealMcpRqlSession& Session)
{
	FUnrealMcpRqlTypes& T = Session.Types();
	FUnrealMcpRqlTypes* Types = &T;

	T.AddApiClass(UUnrealMcpRqlEditorApi::StaticClass(), TEXT("Editor"));
	T.AddClassHook(UObject::StaticClass(), &ObjectMembers);
	T.AddClassHook(AActor::StaticClass(), &ActorMembers);
	T.AddClassHook(UActorComponent::StaticClass(), &ComponentMembers);
	T.AddClassHook(AVolume::StaticClass(), &VolumeMembers);
	T.AddClassHook(ULevel::StaticClass(), &LevelMembers);
	T.AddClassHook(UWorld::StaticClass(), &WorldMembers);
	T.AddClassHook(UMaterialInterface::StaticClass(), &MaterialMembers);
	T.AddClassHook(UUnrealMcpRqlEditorApi::StaticClass(), &EditorMembers);
	T.AddClassHook(UUnrealMcpRqlEditorApi::StaticClass(), &EditorCallChecks);

	rql::TypeRegistry& Registry = T.Registry();
	Registry.structure<FLogEntry>("LogEntry")
		.member("Sequence", &FLogEntry::Sequence)
		.member("Time", &FLogEntry::Time)
		.member("Verbosity", &FLogEntry::Verbosity)
		.member("Category", &FLogEntry::Category)
		.member("Message", &FLogEntry::Message)
		.no_identity();
	Registry.structure<FClassInfo>("ClassInfo")
		.member("Name", &FClassInfo::Name)
		.member("Path", &FClassInfo::Path)
		.member("Parent", &FClassInfo::Parent)
		.member("Abstract", &FClassInfo::Abstract)
		.member("Blueprint", &FClassInfo::Blueprint)
		.no_identity();
	const rql::TypeDescriptor* LogEntryType = Registry.descriptor<FLogEntry>();
	const rql::TypeDescriptor* ClassInfoType = Registry.descriptor<FClassInfo>();
	T.AddNativeType(LogEntryType);
	T.AddNativeType(ClassInfoType);

	UnrealMcpRqlAddStructAdapters(Session);
	UnrealMcpRqlAddGameplayTags(Session);
	UnrealMcpRqlAddDataTables(Session);
	UnrealMcpRqlAddUserStructs(Session);
	UnrealMcpRqlAddSettings(Session);
	UnrealMcpRqlAddBlueprints(Session);
	UnrealMcpRqlAddWidgets(Session);
	UnrealMcpRqlAddCollision(Session);
	UnrealMcpRqlAddMaterials(Session);
	UnrealMcpRqlAddSequences(Session);
	UnrealMcpRqlAddDiagnostics(Session);
	UnrealMcpRqlAddWorldPartition(Session);

	// Actor.Destroy() deletes as the editor's Delete does, so it refuses what Delete refuses (AActor::CanDeleteSelectedActor):
	// a World Partition landscape with streaming proxies left (its delete would orphan them), and the like. Checked for
	// every planned Destroy before the first runs (a call cannot be rolled back).
	Session.AddBatchValidator([Types](const std::vector<rql::MutationRecord>& Records) -> FString
	{
		for (const rql::MutationRecord& Record : Records)
		{
			if (!Record.method || Record.method->name != "Destroy")
				continue;
			const AActor* Actor = Cast<AActor>(Types->AsObject(Record.item));
			FText Reason;
			if (Actor && !Actor->CanDeleteSelectedActor(Reason))
				return FString::Printf(TEXT("%s cannot be deleted: %s (the editor's Delete refuses it too). Delete what it still depends on "
					"first, e.g. a landscape's LandscapeStreamingProxy actors; World Partition actors that are not loaded are in unloadedActors "
					"(editor | call LoadActors([...]) loads them)"), *Actor->GetActorNameOrLabel(),
					Reason.IsEmpty() ? TEXT("the actor refuses it") : *Reason.ToString());
		}
		return FString();
	});

	// Object references from text, as an edit field accepts them: an asset path ("/Game/Meshes/SM_Cube"), a class name
	// for class references ("PointLight"), an actor label / name / path for actors. Only coerce: the adapter shapes no
	// members, so UObject descriptors stay unadapted (their members fill lazily).
	{
		rql::TypeAdapter References;
		References.name = "UObject references";
		References.target = T.ForClass(UObject::StaticClass());
		References.coerce = [Types](const rql::Value& Value, const rql::TypeDescriptor& Target, rql::Value& Result, std::string& Reason) -> rql::AdapterOutcome
		{
			UClass* Wanted = Types->ClassOf(&Target);
			if (!Value.is_string() || !Wanted)
				return rql::AdapterOutcome::NotHandled;
			const FString Text = UnrealMcpRqlFromStd(Value.as_string()).TrimStartAndEnd();
			UObject* Found = FUnrealMcpObjectRef::ResolveReference(Wanted, Text);
			if (!Found)
			{
				Reason = UnrealMcpRqlToStd(FString::Printf(TEXT("no %s '%s'%s"), *Wanted->GetName(), *Text, *UnrealMcpRqlSimilarAssets(Wanted, Text)));
				return rql::AdapterOutcome::Failed;
			}
			Result = Types->WrapObject(Found);
			return rql::AdapterOutcome::Ok;
		};
		Session.AddAdapter(std::move(References));
	}

	const rql::TypeDescriptor* ActorType = T.ForClass(AActor::StaticClass());
	Session.AddSource(TEXT("actors"), ActorType, /*bList*/ true, TEXT("every actor of the level open in the editor and its loaded sublevels, hidden ones included (another map: editor | call OpenLevel first)"), [Types]()
	{
		TArray<UObject*> Actors;
		if (UWorld* World = EditorWorld())
		{
			for (TActorIterator<AActor> It(World); It; ++It)
			{
				if (IsValid(*It))
					Actors.Add(*It);
			}
		}
		return Types->WrapObjects(Actors);
	});
	Session.AddSource(TEXT("playActors"), ActorType, /*bList*/ true, TEXT("every actor of the running Play In Editor world (empty when not playing): "
		"read the game while play testing, playActors | where Label == \"Car\" | select Location"), [Types]()
	{
		TArray<UObject*> Actors;
		if (UWorld* World = UnrealMcpRql::PlayWorld())
		{
			for (TActorIterator<AActor> It(World); It; ++It)
			{
				if (IsValid(*It))
					Actors.Add(*It);
			}
		}
		return Types->WrapObjects(Actors);
	});
	Session.AddSource(TEXT("levels"), T.ForClass(ULevel::StaticClass()), /*bList*/ true, TEXT("the loaded levels of the editor world (Map, IsPersistent, IsCurrent, IsVisible, Actors)"), [Types]()
	{
		UWorld* World = EditorWorld();
		return Types->WrapObjects(World ? TArray<UObject*>(World->GetLevels()) : TArray<UObject*>());
	});
	Session.AddSource(TEXT("world"), T.ForClass(UWorld::StaticClass()), /*bList*/ false, TEXT("the editor world (Levels, PersistentLevel, CurrentLevel)"), [Types]()
	{
		return Types->WrapObject(EditorWorld());
	});
	Session.AddSource(TEXT("selection"), ActorType, /*bList*/ true, TEXT("the actors selected in the editor (write it: editor | set Selection = [...])"), [Types]()
	{
		return Types->WrapObjects(SelectedActors());
	});
	Session.AddSource(TEXT("editor"), T.ForClass(UUnrealMcpRqlEditorApi::StaticClass()), /*bList*/ false,
		TEXT("editor state (IsPlaying, IsPaused, PlayState, Selection, World, CurrentLevel, NextUndo / UndoHistory / RedoHistory) and operations: play test with call StartPlay / AdvancePlay(seconds, frames, keys, saveEvery) / StopPlay; call SpawnActor / SpawnActorFromAsset / OpenLevel / NewLevel / "
			"SaveLevel / SaveAll / AddSublevel / UnloadSublevel / CreateAsset / CreateBlueprint / CopyAsset / MoveAsset / DeleteAsset / CreateFolder / RefreshAssets / "
			"CreateMaterialInstance / ImportAsset / SaveAsset / ClearConsole / CreateDataTable / AddGameplayTag / RemoveGameplayTag / "
			"RenameGameplayTag / AddCollisionChannel / Undo(steps) / Redo(steps); World Partition: LoadActors / LoadRegion"), [Types]()
	{
		return Types->WrapObject(GetMutableDefault<UUnrealMcpRqlEditorApi>());
	});
	const rql::TypeDescriptor* ConsoleType = Registry.list_type(LogEntryType, false);
	Session.AddSource(TEXT("console"), LogEntryType, /*bList*/ true, TEXT("editor log entries captured since startup, oldest first (Sequence, Time, Verbosity, Category, Message)"), [LogEntryType, ConsoleType]()
	{
		return rql::Value::list(std::make_shared<FConsoleList>(FUnrealMcpLogCollector::Get().Snapshot(), LogEntryType, ConsoleType));
	});

	Session.AddFunction(TEXT("unreal.find"), TEXT("the actor with this label, name or path in the editor world"),
		[Types](const std::vector<rql::Value>& Args) { return FindActor(Args, *Types); });
	Session.AddFunction(TEXT("unreal.asset"), TEXT("the asset at a path (\"/Game/Materials/M_Red\"), loaded; null when there is none"),
		[Types](const std::vector<rql::Value>& Args) { return LoadAsset(Args, *Types); });
	Session.AddFunction(TEXT("unreal.assets"), TEXT("assets of a class (\"Material\", \"StaticMesh\", \"Blueprint\") under a content path (default /Game), at most 200, loaded as the query reads them"),
		[Types](const std::vector<rql::Value>& Args) { return FindAssets(Args, *Types); });
	Session.AddFunction(TEXT("unreal.classes"), TEXT("classes deriving from a base (default \"Actor\") whose name contains a filter: Name Path Parent Abstract Blueprint (at most 500)"),
		[ClassInfoType](const std::vector<rql::Value>& Args) { return ListClasses(Args, ClassInfoType); });
}

UActorComponent* UnrealMcpRql::AddComponent(AActor* Actor, UClass* Class, const FString& Name, TFunction<void(UActorComponent*)> Configure)
{
	FString Error;
	UActorComponent* Component = UnrealMcpRqlCoreLocal::AddActorComponent(Actor, Class, Name, Configure, Error);
	if (!Component)
		Fail(Error);
	return Component;
}

namespace UnrealMcpRqlCoreLocal
{
	/** Why Undo (@p bRedo false) / Redo cannot take @p Steps steps now ("" when it can): run before the call, dry runs too. */
	FString UndoRefusal(bool bRedo, int32 Steps)
	{
		const TCHAR* Verb = bRedo ? TEXT("redo") : TEXT("undo");
		const TCHAR* Done = bRedo ? TEXT("redone") : TEXT("undone");
		if (!GEditor || !Transactor())
			return TEXT("no editor");
		if (Steps < 1)
			return FString::Printf(TEXT("Steps must be at least 1 (got %d)"), Steps);
		if (GEditor->IsTransactionActive())
			return FString::Printf(TEXT("cannot %s while an editor transaction is open (run it in its own query)"), Verb);
		// A partial undo would leave the editor somewhere the caller did not ask for.
		const int32 Available = UndoSteps(bRedo);
		if (Steps > Available)
			return FString::Printf(TEXT("only %d step(s) can be %s now%s; nothing was %s"), Available, Done,
				Available > 0 ? *(TEXT(": ") + FString::Join(UndoTitles(bRedo, Available), TEXT(", "))) : TEXT(""), Done);
		return FString();
	}

	/** Undo (@p bRedo false) or redo @p Steps transactions as Ctrl+Z / Ctrl+Y do; their titles, or empty after Fail. */
	TArray<FString> UndoOrRedo(bool bRedo, int32 Steps)
	{
		const TCHAR* Verb = bRedo ? TEXT("redo") : TEXT("undo");
		const FString Refusal = UndoRefusal(bRedo, Steps);
		if (!Refusal.IsEmpty())
			return UnrealMcpRql::Failed<TArray<FString>>(Refusal);
		TArray<FString> Titles = UndoTitles(bRedo, Steps);
		for (int32 Step = 0; Step < Steps; ++Step)
		{
			if (!(bRedo ? GEditor->RedoTransaction() : GEditor->UndoTransaction()))
			{
				const FString Refused = Titles[Step];
				Titles.SetNum(Step);
				UnrealMcpRql::Fail(FString::Printf(TEXT("the editor refused to %s \"%s\" after %d step(s)"), Verb, *Refused, Step));
				return Titles;
			}
		}
		return Titles;
	}
}

TArray<FString> UUnrealMcpRqlEditorApi::Undo(int32 Steps)
{
	return UnrealMcpRqlCoreLocal::UndoOrRedo(/*bRedo*/ false, Steps);
}

TArray<FString> UUnrealMcpRqlEditorApi::Redo(int32 Steps)
{
	return UnrealMcpRqlCoreLocal::UndoOrRedo(/*bRedo*/ true, Steps);
}
