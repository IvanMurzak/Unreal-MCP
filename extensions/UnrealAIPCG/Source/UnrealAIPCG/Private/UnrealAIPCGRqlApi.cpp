// Copyright (c) 2026 IvanMurzak/Unreal-AI-PCG. Licensed under the Apache License, Version 2.0.
// See the LICENSE file in the repository root for more information.

#include "UnrealAIPCGRqlApi.h"

#include "IUnrealMcpRqlModule.h"
#include "UnrealAIPCGCatalog.h"
#include "UnrealAIPCGGraphEdit.h"

#include "Algo/AnyOf.h"
#include "AssetToolsModule.h"
#include "Async/TaskGraphInterfaces.h"
#include "Data/Registry/PCGDataType.h"
#include "Data/Registry/PCGDataTypeRegistry.h"
#include "Elements/PCGFilterByType.h"
#include "Elements/PCGUserParameterGet.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "IAssetTools.h"
#include "Misc/EngineVersionComparison.h"
#include "Misc/PackageName.h"
#include "Misc/ITransaction.h"
#include "PCGComponent.h"
#include "PCGEdge.h"
#include "PCGGraph.h"
#include "PCGModule.h"
#include "PCGNode.h"
#include "PCGPin.h"
#include "PCGSettings.h"
#include "PCGVolume.h"
#include "StructUtils/PropertyBag.h"
#include "Subsystems/PCGSubsystem.h"
#include "UObject/UObjectGlobals.h"
#include "Utils/PCGPreconfiguration.h"

namespace UnrealAIPCGRqlApiLocal
{
	using namespace UnrealAIPCG;

	/** Collects the PCG errors and warnings logged while a generation runs (PCG logs from worker threads too). */
	class FPCGLogCapture : public FOutputDevice
	{
	public:
		FPCGLogCapture() { GLog->AddOutputDevice(this); }
		virtual ~FPCGLogCapture() override { GLog->RemoveOutputDevice(this); }

		virtual bool CanBeUsedOnAnyThread() const override { return true; }
		virtual bool CanBeUsedOnMultipleThreads() const override { return true; }

		virtual void Serialize(const TCHAR* Message, ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			if (Verbosity > ELogVerbosity::Warning || !Category.ToString().StartsWith(TEXT("LogPCG")))
				return;
			FScopeLock Lock(&Mutex);
			TArray<FString>& Lines = Verbosity <= ELogVerbosity::Error ? Errors : Warnings;
			if (Lines.Num() < 20)
				Lines.AddUnique(FString(Message).TrimStartAndEnd());
		}

		void TakeInto(FUnrealAIPCGGenerateResult& Result)
		{
			FScopeLock Lock(&Mutex);
			Result.Errors.Append(Errors);
			Result.Warnings.Append(Warnings);
		}

	private:
		FCriticalSection Mutex;
		TArray<FString> Errors;
		TArray<FString> Warnings;
	};

	/** The longest Generate blocks the game thread: within the 60 s MCP clients commonly give a tool call, so the reply arrives. */
	constexpr double GenerateMaxWaitSeconds = 45.0;

	/** Sets a console variable for a scope, at the priority it was set with (a lower one is ignored), then restores it. */
	class FScopedConsoleValue
	{
	public:
		FScopedConsoleValue(const TCHAR* Name, int32 Value)
			: Variable(IConsoleManager::Get().FindConsoleVariable(Name))
		{
			if (Variable && Variable->GetInt() != Value)
			{
				Previous = Variable->GetInt();
				PreviousFlags = Variable->GetFlags();
				Priority = static_cast<EConsoleVariableFlags>(FMath::Max<uint32>(PreviousFlags & ECVF_SetByMask, ECVF_SetByCode));
				Variable->Set(Value, Priority);
				bRefused = Variable->GetInt() != Value;
			}
		}

		~FScopedConsoleValue()
		{
			if (Previous.IsSet())
			{
				Variable->Set(*Previous, Priority);
				Variable->SetFlags(PreviousFlags); // a raised priority would drop a later, lower-priority setting
			}
		}

		/** The variable exists and could not be set. */
		bool Refused() const { return bRefused; }

	private:
		IConsoleVariable* Variable;
		EConsoleVariableFlags Priority = ECVF_SetByCode;
		EConsoleVariableFlags PreviousFlags = ECVF_Default;
		TOptional<int32> Previous;
		bool bRefused = false;
	};

	TArray<UPCGComponent*> Components(AActor& Actor)
	{
		TArray<UPCGComponent*> Out;
		Actor.GetComponents(Out);
		return Out;
	}

	/** Object names may not hold spaces or path characters: "Tree Scatter" becomes Tree_Scatter. */
	FString ObjectName(const FString& Name)
	{
		FString Out;
		for (const TCHAR Char : Name.TrimStartAndEnd())
			Out.AppendChar(FChar::IsAlnum(Char) ? Char : TEXT('_'));
		return Out;
	}

	/** Lay a new node out right of the rightmost node, so the graph editor shows the chain left to right. */
	void Place(UPCGGraph& Graph, UPCGNode& Node)
	{
		int32 MaxX = 0, X = 0, Y = 0;
		bool bAny = false;
		for (const UPCGNode* Other : Graph.GetNodes())
		{
			if (Other && Other != &Node)
			{
				Other->GetNodePosition(X, Y);
				MaxX = bAny ? FMath::Max(MaxX, X) : X;
				bAny = true;
			}
		}
		Node.SetNodePosition(bAny ? MaxX + 300 : 0, 0);
	}

	/**
	 * Whether @p Name is free in @p Graph for @p Self (a node being named, or null): no other object of that name (removed
	 * nodes stay for undo) and no other node FindNode would confuse with it.
	 */
	bool IsFreeNodeName(UPCGGraph& Graph, const FString& Name, const UPCGNode* Self = nullptr)
	{
		const UObject* Existing = StaticFindObjectFast(nullptr, &Graph, FName(*Name));
		return (!Existing || Existing == Self) && !Algo::AnyOf(AllNodes(Graph), [&Name, Self](const UPCGNode* Node)
		{
			return Node != Self && (Normalize(Node->GetName()) == Normalize(Name) || Normalize(NodeTitle(*Node)) == Normalize(Name));
		});
	}

	/** @p Base when free for @p Self, else Base_1, Base_2, ... */
	FString FreeNodeName(UPCGGraph& Graph, const FString& Base, const UPCGNode* Self)
	{
		FString Name = Base;
		for (int32 Index = 1; !IsFreeNodeName(Graph, Name, Self); ++Index)
			Name = FString::Printf(TEXT("%s_%d"), *Base, Index);
		return Name;
	}

	const FPropertyBagPropertyDesc* FindParameter(const UPCGGraph& Graph, const FString& Name)
	{
		const FInstancedPropertyBag* Bag = Graph.GetUserParametersStruct();
		const UPropertyBag* Struct = Bag ? Bag->GetPropertyBagStruct() : nullptr;
		if (!Struct)
			return nullptr;
		for (const FPropertyBagPropertyDesc& Desc : Struct->GetPropertyDescs())
		{
			if (Normalize(Desc.Name.ToString()) == Normalize(Name))
				return &Desc;
		}
		return nullptr;
	}

	FString ParameterNames(const UPCGGraph& Graph)
	{
		TArray<FString> Names;
		const FInstancedPropertyBag* Bag = Graph.GetUserParametersStruct();
		if (const UPropertyBag* Struct = Bag ? Bag->GetPropertyBagStruct() : nullptr)
		{
			for (const FPropertyBagPropertyDesc& Desc : Struct->GetPropertyDescs())
				Names.Add(Desc.Name.ToString());
		}
		return Names.Num() ? FString::Join(Names, TEXT(", ")) : FString(TEXT("none: SetParameter adds one"));
	}

	/** The property bag type of a new parameter: from Type, else from the value. */
	bool ParameterType(const FString& TypeName, const FString& Value, FPropertyBagPropertyDesc& Out, FString& Error)
	{
		const FString Wanted = Normalize(TypeName);
		const FName Name = Out.Name;
		if (Wanted.IsEmpty())
		{
			const FString Text = Value.TrimStartAndEnd();
			const FString Lower = Text.ToLower();
			TArray<FString> Parts;
			Text.Replace(TEXT("("), TEXT("")).Replace(TEXT(")"), TEXT("")).ParseIntoArray(Parts, TEXT(","));
			double Number = 0.0;
			if (Lower == TEXT("true") || Lower == TEXT("false"))
				Out = FPropertyBagPropertyDesc(Name, EPropertyBagPropertyType::Bool);
			else if (Text.StartsWith(TEXT("(")) && Parts.Num() == 3)
				Out = FPropertyBagPropertyDesc(Name, EPropertyBagPropertyType::Struct, TBaseStructure<FVector>::Get());
			else if (Text.StartsWith(TEXT("(")) && Parts.Num() == 2)
				Out = FPropertyBagPropertyDesc(Name, EPropertyBagPropertyType::Struct, TBaseStructure<FVector2D>::Get());
			else if (Text.StartsWith(TEXT("(")) && Parts.Num() == 4)
				Out = FPropertyBagPropertyDesc(Name, EPropertyBagPropertyType::Struct, TBaseStructure<FVector4>::Get());
			else if (LexTryParseString(Number, *Text))
				Out = FPropertyBagPropertyDesc(Name, Text.Contains(TEXT(".")) || Text.Contains(TEXT("e")) ? EPropertyBagPropertyType::Double : EPropertyBagPropertyType::Int32);
			else
			{
				Error = FString::Printf(TEXT("cannot tell the type of '%s': pass Type (double, int, bool, string, name, Vector, Vector2, Vector4, Rotator, Transform, or an asset class such as StaticMesh)"), *Text);
				return false;
			}
			return true;
		}
		const TPair<const TCHAR*, EPropertyBagPropertyType> Scalars[] = {
			{ TEXT("double"), EPropertyBagPropertyType::Double }, { TEXT("float"), EPropertyBagPropertyType::Double },
			{ TEXT("number"), EPropertyBagPropertyType::Double }, { TEXT("int"), EPropertyBagPropertyType::Int32 },
			{ TEXT("int32"), EPropertyBagPropertyType::Int32 }, { TEXT("integer"), EPropertyBagPropertyType::Int32 },
			{ TEXT("int64"), EPropertyBagPropertyType::Int64 }, { TEXT("bool"), EPropertyBagPropertyType::Bool },
			{ TEXT("boolean"), EPropertyBagPropertyType::Bool }, { TEXT("string"), EPropertyBagPropertyType::String },
			{ TEXT("name"), EPropertyBagPropertyType::Name },
		};
		for (const TPair<const TCHAR*, EPropertyBagPropertyType>& Scalar : Scalars)
		{
			if (Wanted == Scalar.Key)
				return (Out = FPropertyBagPropertyDesc(Name, Scalar.Value)), true;
		}
		const TPair<const TCHAR*, UScriptStruct*> Structs[] = {
			{ TEXT("vector"), TBaseStructure<FVector>::Get() }, { TEXT("vector3"), TBaseStructure<FVector>::Get() },
			{ TEXT("vector2"), TBaseStructure<FVector2D>::Get() }, { TEXT("vector2d"), TBaseStructure<FVector2D>::Get() },
			{ TEXT("vector4"), TBaseStructure<FVector4>::Get() }, { TEXT("rotator"), TBaseStructure<FRotator>::Get() },
			{ TEXT("transform"), TBaseStructure<FTransform>::Get() },
		};
		for (const TPair<const TCHAR*, UScriptStruct*>& Struct : Structs)
		{
			if (Wanted == Struct.Key)
				return (Out = FPropertyBagPropertyDesc(Name, EPropertyBagPropertyType::Struct, Struct.Value)), true;
		}
		UClass* Class = UnrealMcpRql::ResolveClass(TypeName);
		if (!Class)
		{
			Error = FString::Printf(TEXT("unknown type '%s' (double, int, int64, bool, string, name, Vector, Vector2, Vector4, Rotator, Transform, or an asset class such as StaticMesh)"), *TypeName);
			return false;
		}
		Out = FPropertyBagPropertyDesc(Name, EPropertyBagPropertyType::SoftObject, Class);
		return true;
	}

	/** Parse @p Value for the parameter @p Desc into a scratch bag: a bad value changes nothing. */
	bool CheckParameterValue(const FPropertyBagPropertyDesc& Desc, const FString& Value, FString& Error)
	{
		FInstancedPropertyBag Scratch;
		Scratch.AddProperties({ Desc });
		const UPropertyBag* Struct = Scratch.GetPropertyBagStruct();
		const FPropertyBagPropertyDesc* Added = Struct ? Struct->FindPropertyDescByName(Desc.Name) : nullptr;
		uint8* Memory = Scratch.GetMutableValue().GetMemory();
		if (!Added || !Added->CachedProperty || !Memory)
		{
			Error = TEXT("cannot hold that type");
			return false;
		}
		return ParseValue(*Added->CachedProperty, Added->CachedProperty->ContainerPtrToValuePtr<void>(Memory), Value, Error);
	}

	UPCGNode* GraphNode(UPCGGraph* Graph, const FString& Node, const TCHAR* Operation)
	{
		if (!Graph)
			return UnrealMcpRql::Failed<UPCGNode*>(FString::Printf(TEXT("%s needs a PCG graph (an asset path, e.g. /Game/PCG/PCG_Forest)"), Operation));
		return FindNode(*Graph, Node);
	}

	/** Name a node nobody named after its type ("SurfaceSampler"), as the agent would call it; later ones SurfaceSampler_1, _2, ... */
	void NameAfterType(UPCGGraph& Graph, UPCGNode& Node)
	{
		const UPCGSettings* Settings = Node.GetSettings();
		const FName Base = Settings ? Settings->GetDefaultNodeName() : NAME_None;
		if (Base == NAME_None)
			return;
		const FString Free = FreeNodeName(Graph, Base.ToString(), &Node);
		if (Node.GetName() != Free)
			Node.Rename(*Free, nullptr, REN_DontCreateRedirectors);
	}

	/** Whether @p Upstream (an output pin) has an edge to @p Downstream (an input pin). */
	bool Feeds(const UPCGPin& Upstream, const UPCGPin& Downstream)
	{
		return Algo::AnyOf(Upstream.Edges, [&Downstream](const UPCGEdge* Edge) { return Edge && Edge->OutputPin == &Downstream; });
	}

	/** "A.Out gives Spatial data, B.In takes Point<Detail>; <Advice>" for pins Connect cannot link. */
	FString TypeMismatch(const UPCGPin& Output, const UPCGPin& Input, const FString& Detail, const TCHAR* Advice)
	{
		return FString::Printf(TEXT("%s gives %s data, %s takes %s%s; %s (a sampler turns surfaces and splines into points)"),
			*PinPath(Output), *PinType(Output), *PinPath(Input), *PinType(Input), *Detail, Advice);
	}

	/** How PCG links two pins whose types meet only through a node: the type info that adds it, or the one node class that does. */
	struct FConversion
	{
		const FPCGDataTypeInfo* Info = nullptr;
		bool bUpstreamInfo = false; // Info converts To its type (the upstream type), else From the upstream type
		TSubclassOf<UPCGSettings> Class;

		bool IsSet() const { return Info || Class; }
	};

	/**
	 * The conversion @p Compatibility asks for between @p Output and @p Input (RequireFilter or RequireConversion), as
	 * the graph editor finds it when such a wire is dropped: a Filter Data By Type node, or the conversion the data types
	 * name (To Point for spatial data into a point pin). Unset when there is none: a composition (a pin taking several
	 * types) has no single type info to ask, since GetId() is only for single types.
	 */
	FConversion FindConversion(const UPCGPin& Output, const UPCGPin& Input, EPCGDataTypeCompatibilityResult Compatibility)
	{
		FConversion Out;
		if (Compatibility == EPCGDataTypeCompatibilityResult::RequireFilter)
			Out.Class = UPCGFilterByTypeSettings::StaticClass();
		const FPCGDataTypeIdentifier From = Output.GetCurrentTypesID();
		const FPCGDataTypeIdentifier To = Input.GetCurrentTypesID();
		if (Compatibility != EPCGDataTypeCompatibilityResult::RequireConversion || From.IsComposition() || To.IsComposition())
			return Out;
		const FPCGDataTypeRegistry& Registry = FPCGModule::GetConstDataTypeRegistry();
		if (const FPCGDataTypeInfo* FromInfo = Registry.GetTypeInfo(From.GetId()); FromInfo && FromInfo->SupportsConversionTo(From, To, &Out.Class))
		{
			Out.Info = FromInfo;
			Out.bUpstreamInfo = true;
		}
		else if (const FPCGDataTypeInfo* ToInfo = Registry.GetTypeInfo(To.GetId()); ToInfo && ToInfo->SupportsConversionFrom(From, To, &Out.Class))
			Out.Info = ToInfo;
		return Out;
	}

	/** The conversion node between @p Output and @p Input: a @p Class node that @p Output feeds and that feeds @p Input (one Connect added); else null. */
	UPCGNode* ConverterBetween(const UPCGPin& Output, const UPCGPin& Input, const TSubclassOf<UPCGSettings>& Class)
	{
		for (const UPCGEdge* Edge : Input.Edges)
		{
			UPCGNode* Node = Class && Edge && Edge->InputPin ? Edge->InputPin->Node.Get() : nullptr;
			const UPCGSettings* Settings = Node ? Node->GetSettings() : nullptr;
			if (Settings && Settings->IsA(Class) && Algo::AnyOf(Node->GetInputPins(), [&Output](const UPCGPin* Pin) { return Pin && Feeds(Output, *Pin); }))
				return Node;
		}
		return nullptr;
	}

	/**
	 * Add and wire the nodes of @p Conversion between @p Output and @p Input. Connect adds them on every engine, so a
	 * graph comes out the same everywhere; UE 5.9's UPCGGraph::AddEdge also refuses the direct edge
	 * (EPCGGraphConnectionResult::RequiresFilter / RequiresConversion), where earlier engines linked such pins as they
	 * were. Empty after Fail(), with nothing left added.
	 */
	TArray<UPCGNode*> AddConverter(UPCGGraph& Graph, UPCGPin& Output, UPCGPin& Input, const FConversion& Conversion)
	{
		const FPCGDataTypeIdentifier From = Output.GetCurrentTypesID();
		const FPCGDataTypeIdentifier To = Input.GetCurrentTypesID();
		// A type may add (and wire) its own conversion nodes; otherwise it names the one node class that converts.
		TArray<UPCGNode*> Added;
		if (Conversion.Info)
		{
			Added = (Conversion.bUpstreamInfo ? Conversion.Info->AddConversionNodesTo(From, To, &Graph, &Output, &Input)
				: Conversion.Info->AddConversionNodesFrom(From, To, &Graph, &Output, &Input)).Get({});
			Added.Remove(nullptr);
		}
		if (Added.IsEmpty() && Conversion.Class)
		{
			UPCGSettings* Settings = nullptr;
			if (UPCGNode* Node = Graph.AddNodeOfType(Conversion.Class, Settings))
			{
				Added.Add(Node);
				if (UPCGFilterByTypeSettings* Filter = Cast<UPCGFilterByTypeSettings>(Settings))
				{
					Filter->TargetType = To;
					Node->UpdateAfterSettingsChangeDuringCreation();
				}
				int32 FromX = 0, FromY = 0, ToX = 0, ToY = 0;
				Output.Node->GetNodePosition(FromX, FromY);
				Input.Node->GetNodePosition(ToX, ToY);
				Node->SetNodePosition((FromX + ToX) / 2, (FromY + ToY) / 2 + 150);
				// Its data pins come first (override pins follow): To Point and Filter Data By Type take In, give Out / InsideFilter.
				const UPCGPin* NodeInput = Node->GetInputPins().Num() ? Node->GetInputPins()[0].Get() : nullptr;
				const UPCGPin* NodeOutput = Node->GetOutputPins().Num() ? Node->GetOutputPins()[0].Get() : nullptr;
				if (Settings && NodeInput && NodeOutput)
				{
					Graph.AddEdge(Output.Node, Output.Properties.Label, Node, NodeInput->Properties.Label);
					Graph.AddEdge(Node, NodeOutput->Properties.Label, Input.Node, Input.Properties.Label);
				}
			}
		}
		// Wired when Output feeds one of them and one of them feeds Input (a type's own conversion may chain several).
		const auto Linked = [&Added](const auto& Test) { return Algo::AnyOf(Added, [&Test](const UPCGNode* Node) { return Test(*Node); }); };
		if (Linked([&Output](const UPCGNode& Node) { return Algo::AnyOf(Node.GetInputPins(), [&Output](const UPCGPin* Pin) { return Pin && Feeds(Output, *Pin); }); })
			&& Linked([&Input](const UPCGNode& Node) { return Algo::AnyOf(Node.GetOutputPins(), [&Input](const UPCGPin* Pin) { return Pin && Feeds(*Pin, Input); }); }))
		{
			// Named as AddNode names nodes ("ToPoint", not the engine's "ToPoint_0"), so the agent can address them.
			for (UPCGNode* Node : Added)
				NameAfterType(Graph, *Node);
			return Added;
		}
		const FString What = Conversion.Class ? UnrealAIPCGCatalog::TypeName(Conversion.Class) : FString(TEXT("the conversion nodes"));
		Graph.RemoveNodes(Added);
		return UnrealMcpRql::Failed<TArray<UPCGNode*>>(FString::Printf(TEXT("PCG refused %s -> %s through %s"), *PinPath(Output), *PinPath(Input), *What));
	}
}

UPCGGraph* UUnrealAIPCGRqlApi::CreateGraph(const FString& Path, const FString& Template)
{
	if (Template.IsEmpty())
		return Cast<UPCGGraph>(UnrealMcpRql::CreateAsset(UPCGGraph::StaticClass(), Path));
	UPCGGraph* Source = Cast<UPCGGraph>(UnrealMcpRql::LoadObject(UPCGGraph::StaticClass(), Template));
	if (!Source)
		return UnrealMcpRql::Failed<UPCGGraph*>(FString::Printf(TEXT("no PCG graph at '%s' (pcgTemplates | select Name Path Description lists the templates)"), *Template));
	FString Folder, Name;
	if (!FPackageName::IsValidLongPackageName(Path) || !Path.Split(TEXT("/"), &Folder, &Name, ESearchCase::CaseSensitive, ESearchDir::FromEnd) || Folder.IsEmpty())
		return UnrealMcpRql::Failed<UPCGGraph*>(FString::Printf(TEXT("'%s' is not an asset path such as /Game/PCG/PCG_Forest"), *Path));
	if (FindPackage(nullptr, *Path) || FPackageName::DoesPackageExist(Path))
		return UnrealMcpRql::Failed<UPCGGraph*>(FString::Printf(TEXT("an asset already exists at '%s' (pick another path, or editor | call DeleteAsset(\"%s\"))"), *Path, *Path));
	// As the graph factory's "from template": a copy that is not a template itself.
	IAssetTools& AssetTools = FModuleManager::LoadModuleChecked<FAssetToolsModule>(TEXT("AssetTools")).Get();
	UPCGGraph* Created = Cast<UPCGGraph>(AssetTools.DuplicateAsset(Name, Folder, Source));
	if (!Created)
		return UnrealMcpRql::Failed<UPCGGraph*>(FString::Printf(TEXT("could not create '%s' from %s"), *Path, *Source->GetPathName()));
	Created->bIsTemplate = false;
	Created->MarkPackageDirty();
	return Created;
}

FString UUnrealAIPCGRqlApi::AddNode(UPCGGraph* Graph, const FString& Type, const FString& Name)
{
	using namespace UnrealAIPCGRqlApiLocal;
	if (!Graph)
		return UnrealMcpRql::Failed<FString>(TEXT("AddNode needs a PCG graph (an asset path, e.g. /Game/PCG/PCG_Forest)"));
	UnrealAIPCGCatalog::FNodeType NodeType;
	if (!UnrealAIPCGCatalog::FindNodeType(Type, NodeType))
		return FString();
	const FString Wanted = ObjectName(Name);
	if (!Name.IsEmpty() && Wanted.IsEmpty())
		return UnrealMcpRql::Failed<FString>(FString::Printf(TEXT("'%s' is not a node name (letters, digits and _)"), *Name));
	if (!Wanted.IsEmpty() && !IsFreeNodeName(*Graph, Wanted))
		return UnrealMcpRql::Failed<FString>(FString::Printf(TEXT("%s already has a node named %s (or one that name would be confused with): pick another name"), *Graph->GetName(), *Wanted));
	Graph->Modify();
	UPCGSettings* Settings = nullptr;
	UPCGNode* Node = Graph->AddNodeOfType(NodeType.Class, Settings);
	if (!Node || !Settings)
		return UnrealMcpRql::Failed<FString>(FString::Printf(TEXT("could not add a %s node"), *UnrealAIPCGCatalog::TypeName(NodeType.Class)));
	if (NodeType.Preset)
	{
		// A preconfigured variant (as the palette entry does): e.g. a typed Get Graph Parameter, an attribute operation.
		Settings->ApplyPreconfiguredSettings(*NodeType.Preset);
		Node->UpdateAfterSettingsChangeDuringCreation();
	}
	if (!Wanted.IsEmpty())
	{
		Node->Rename(*Wanted, nullptr, REN_DontCreateRedirectors);
		Node->SetNodeTitle(FName(*Name.TrimStartAndEnd()));
	}
	else
		NameAfterType(*Graph, *Node);
	Place(*Graph, *Node);
	Changed(*Graph);
	return Node->GetName();
}

void UUnrealAIPCGRqlApi::RemoveNode(UPCGGraph* Graph, const FString& Node)
{
	using namespace UnrealAIPCGRqlApiLocal;
	UPCGNode* Found = GraphNode(Graph, Node, TEXT("RemoveNode"));
	if (!Found)
		return;
	if (Found == Graph->GetInputNode() || Found == Graph->GetOutputNode())
		return UnrealMcpRql::Fail(TEXT("the graph's Input and Output nodes cannot be removed"));
	Graph->RemoveNode(Found);
	Changed(*Graph);
}

FString UUnrealAIPCGRqlApi::Connect(UPCGGraph* Graph, const FString& From, const FString& To, const FString& FromPin, const FString& ToPin)
{
	using namespace UnrealAIPCGRqlApiLocal;
	UPCGNode* FromNode = GraphNode(Graph, From, TEXT("Connect"));
	UPCGNode* ToNode = FromNode ? FindNode(*Graph, To) : nullptr;
	if (!ToNode)
		return FString();
	if (FromNode == ToNode)
		return UnrealMcpRql::Failed<FString>(TEXT("a node cannot feed itself"));
	UPCGPin* Output = FindPin(*FromNode, FromPin, true);
	UPCGPin* Input = Output ? FindPin(*ToNode, ToPin, false) : nullptr;
	if (!Input)
		return FString();
	const FString Edge = PinPath(*Output) + TEXT(" -> ") + PinPath(*Input);
	if (Feeds(*Output, *Input))
		return Edge + TEXT(" (already connected)");
	FText Why;
	const EPCGDataTypeCompatibilityResult Compatibility = Output->GetCompatibilityWithOtherPin(Input, &Why);
	if (!PCGDataTypeCompatibilityResult::IsValid(Compatibility))
		return UnrealMcpRql::Failed<FString>(TypeMismatch(*Output, *Input, Why.IsEmpty() ? FString() : TEXT(": ") + Why.ToString(), TEXT("put a node between that converts it")));
	const FString Replaced = Input->IsConnected() && !Input->AllowsMultipleConnections() ? TEXT(" (replaced the pin's previous connection: it takes one)") : TEXT("");
	const bool bNeedsNode = Compatibility == EPCGDataTypeCompatibilityResult::RequireFilter || Compatibility == EPCGDataTypeCompatibilityResult::RequireConversion;
	const FConversion Conversion = bNeedsNode ? FindConversion(*Output, *Input, Compatibility) : FConversion();
	if (Conversion.IsSet())
	{
		if (const UPCGNode* Between = ConverterBetween(*Output, *Input, Conversion.Class))
			return FString::Printf(TEXT("%s (already connected through %s)"), *Edge, *Between->GetName());
		const FString Types = PinType(*Output) + TEXT(" and ") + PinType(*Input);
		Graph->Modify();
		const TArray<UPCGNode*> Added = AddConverter(*Graph, *Output, *Input, Conversion);
		if (Added.IsEmpty())
			return FString();
		TArray<FString> Names;
		for (const UPCGNode* Node : Added)
			Names.Add(Node->GetName());
		Changed(*Graph);
		return FString::Printf(TEXT("%s (through %s, which PCG needs between %s data)%s"), *Edge, *FString::Join(Names, TEXT(", ")), *Types, *Replaced);
	}
#if UE_VERSION_NEWER_THAN_OR_EQUAL(5, 9, 0)
	// 5.9 refuses the direct edge such pins would need; earlier engines link it as it is (below).
	if (bNeedsNode)
		return UnrealMcpRql::Failed<FString>(TypeMismatch(*Output, *Input, TEXT(", and PCG names no node that converts it"), TEXT("put one between")));
#endif
	Graph->Modify();
#if UE_VERSION_NEWER_THAN_OR_EQUAL(5, 9, 0)
	FText Refusal;
	Graph->TryAddEdge(FromNode, Output->Properties.Label, ToNode, Input->Properties.Label, Refusal);
#else
	const FText Refusal;
	Graph->AddEdge(FromNode, Output->Properties.Label, ToNode, Input->Properties.Label);
#endif
	if (!Feeds(*Output, *Input))
		return UnrealMcpRql::Failed<FString>(FString::Printf(TEXT("PCG refused %s%s"), *Edge, Refusal.IsEmpty() ? TEXT("") : *(TEXT(": ") + Refusal.ToString())));
	Changed(*Graph);
	return Edge + Replaced;
}

int32 UUnrealAIPCGRqlApi::Disconnect(UPCGGraph* Graph, const FString& From, const FString& To, const FString& FromPin, const FString& ToPin)
{
	using namespace UnrealAIPCGRqlApiLocal;
	UPCGNode* FromNode = GraphNode(Graph, From, TEXT("Disconnect"));
	UPCGNode* ToNode = FromNode ? FindNode(*Graph, To) : nullptr;
	if (!ToNode)
		return 0;
	const UPCGPin* OnlyOutput = FromPin.IsEmpty() ? nullptr : FindPin(*FromNode, FromPin, true);
	const UPCGPin* OnlyInput = ToPin.IsEmpty() ? nullptr : FindPin(*ToNode, ToPin, false);
	if ((!FromPin.IsEmpty() && !OnlyOutput) || (!ToPin.IsEmpty() && !OnlyInput))
		return 0;
	TArray<TPair<FName, FName>> Edges;
	for (const UPCGPin* Output : FromNode->GetOutputPins())
	{
		if (!Output || (OnlyOutput && Output != OnlyOutput))
			continue;
		for (const UPCGEdge* Edge : Output->Edges)
		{
			const UPCGPin* Input = Edge ? Edge->OutputPin.Get() : nullptr;
			if (Input && Input->Node == ToNode && (!OnlyInput || Input == OnlyInput))
				Edges.Add({ Output->Properties.Label, Input->Properties.Label });
		}
	}
	// A connection Connect made through a conversion node goes with that node.
	TArray<UPCGNode*> Converters;
	for (const UPCGPin* Output : Edges.Num() ? TArray<TObjectPtr<UPCGPin>>() : FromNode->GetOutputPins())
	{
		if (!Output || (OnlyOutput && Output != OnlyOutput))
			continue;
		for (const UPCGPin* Input : ToNode->GetInputPins())
		{
			if (Input && (!OnlyInput || Input == OnlyInput))
			{
				if (UPCGNode* Converter = ConverterBetween(*Output, *Input, FindConversion(*Output, *Input, Output->GetCompatibilityWithOtherPin(Input)).Class))
					Converters.AddUnique(Converter);
			}
		}
	}
	if (Edges.Num() == 0 && Converters.Num() == 0)
		return UnrealMcpRql::Failed<int32>(FString::Printf(TEXT("%s does not feed %s%s (the graph's Edges member lists the connections)"), *From, *To,
			OnlyOutput || OnlyInput ? TEXT(" through those pins") : TEXT("")));
	Graph->Modify();
	for (const TPair<FName, FName>& Edge : Edges)
		Graph->RemoveEdge(FromNode, Edge.Key, ToNode, Edge.Value);
	Graph->RemoveNodes(Converters);
	Changed(*Graph);
	return Edges.Num() + Converters.Num();
}

FString UUnrealAIPCGRqlApi::SetNodeSetting(UPCGGraph* Graph, const FString& Node, const FString& Setting, const FString& Value)
{
	using namespace UnrealAIPCGRqlApiLocal;
	UPCGNode* Found = GraphNode(Graph, Node, TEXT("SetNodeSetting"));
	return Found ? SetSetting(*Found, Setting, Value) : FString();
}

FString UUnrealAIPCGRqlApi::SetParameter(UPCGGraph* Graph, const FString& Name, const FString& Value, const FString& Type)
{
	using namespace UnrealAIPCGRqlApiLocal;
	if (!Graph)
		return UnrealMcpRql::Failed<FString>(TEXT("SetParameter needs a PCG graph"));
	const FString Trimmed = ObjectName(Name);
	if (Trimmed.IsEmpty())
		return UnrealMcpRql::Failed<FString>(TEXT("the parameter name is empty"));
	FString Error;
	const FPropertyBagPropertyDesc* Existing = FindParameter(*Graph, Name);
	FPropertyBagPropertyDesc Desc = Existing ? *Existing : FPropertyBagPropertyDesc(FName(*Trimmed), EPropertyBagPropertyType::Double);
	if (!Existing && !ParameterType(Type, Value, Desc, Error))
		return UnrealMcpRql::Failed<FString>(Error);
	// Check the value first: a bad one adds no parameter and changes nothing.
	if (!CheckParameterValue(Desc, Value, Error))
		return UnrealMcpRql::Failed<FString>(FString::Printf(TEXT("parameter %s: %s"), *Desc.Name.ToString(), *Error));
	Graph->Modify();
	if (!Existing && Graph->AddUserParameters({ Desc }) != EPropertyBagAlterationResult::Success)
		return UnrealMcpRql::Failed<FString>(FString::Printf(TEXT("PCG graphs cannot hold a parameter of that type (%s)"), *Type));
	const FName ParameterName = Desc.Name;
	FString New;
	bool bSet = false;
	Graph->UpdateUserParametersStruct([&](FInstancedPropertyBag& Bag)
	{
		const UPropertyBag* Struct = Bag.GetPropertyBagStruct();
		const FPropertyBagPropertyDesc* Stored = Struct ? Struct->FindPropertyDescByName(ParameterName) : nullptr;
		uint8* Memory = Bag.GetMutableValue().GetMemory();
		if (!Stored || !Stored->CachedProperty || !Memory)
			return;
		void* Address = Stored->CachedProperty->ContainerPtrToValuePtr<void>(Memory);
		FString Ignored;
		bSet = ParseValue(*Stored->CachedProperty, Address, Value, Ignored);
		if (bSet)
			New = FormatValue(*Stored->CachedProperty, Address);
	});
	Changed(*Graph);
	return !bSet ? UnrealMcpRql::Failed<FString>(FString::Printf(TEXT("could not set parameter %s"), *ParameterName.ToString())) : New;
}

void UUnrealAIPCGRqlApi::RemoveParameter(UPCGGraph* Graph, const FString& Name)
{
	using namespace UnrealAIPCGRqlApiLocal;
	if (!Graph)
		return UnrealMcpRql::Fail(TEXT("RemoveParameter needs a PCG graph"));
	const FPropertyBagPropertyDesc* Desc = FindParameter(*Graph, Name);
	if (!Desc)
		return UnrealMcpRql::Fail(FString::Printf(TEXT("%s has no parameter '%s' (parameters: %s)"), *Graph->GetName(), *Name, *ParameterNames(*Graph)));
	const FName ParameterName = Desc->Name;
	Graph->Modify();
	Graph->UpdateUserParametersStruct([ParameterName](FInstancedPropertyBag& Bag) { Bag.RemovePropertyByName(ParameterName); });
	Changed(*Graph);
}

FString UUnrealAIPCGRqlApi::BindParameter(UPCGGraph* Graph, const FString& Parameter, const FString& Node, const FString& Setting)
{
	using namespace UnrealAIPCGRqlApiLocal;
	UPCGNode* Target = GraphNode(Graph, Node, TEXT("BindParameter"));
	if (!Target)
		return FString();
	const FPropertyBagPropertyDesc* Desc = FindParameter(*Graph, Parameter);
	if (!Desc)
		return UnrealMcpRql::Failed<FString>(FString::Printf(TEXT("%s has no parameter '%s' (parameters: %s)"), *Graph->GetName(), *Parameter, *ParameterNames(*Graph)));
	UPCGPin* Pin = FindOverridePin(*Target, Setting);
	if (!Pin)
	{
		TArray<FString> Labels;
		if (const UPCGSettings* Settings = Target->GetSettings())
		{
			for (const FPCGSettingsOverridableParam& Param : Settings->OverridableParams())
				Labels.Add(SettingPath(Param));
		}
		return UnrealMcpRql::Failed<FString>(FString::Printf(TEXT("%s cannot take '%s' from a parameter (settings a parameter can drive: %s)"), *NodeTitle(*Target), *Setting,
			Labels.Num() ? *FString::Join(Labels, TEXT(", ")) : TEXT("none")));
	}
	const FName ParameterName = Desc->Name;
	const FGuid ParameterId = Desc->ID;
	Graph->Modify();
	// One Get Graph Parameter node per parameter: reuse it for every setting the parameter drives.
	UPCGNode* Getter = nullptr;
	for (UPCGNode* Candidate : Graph->GetNodes())
	{
		const UPCGUserParameterGetSettings* Get = Candidate ? Cast<UPCGUserParameterGetSettings>(Candidate->GetSettings()) : nullptr;
		if (Get && Get->PropertyName == ParameterName)
			Getter = Candidate;
	}
	const bool bNewGetter = !Getter;
	if (!Getter)
	{
		UPCGSettings* Settings = nullptr;
		Getter = Graph->AddNodeOfType(UPCGUserParameterGetSettings::StaticClass(), Settings);
		UPCGUserParameterGetSettings* Get = Cast<UPCGUserParameterGetSettings>(Settings);
		if (!Getter || !Get)
			return UnrealMcpRql::Failed<FString>(TEXT("could not add a Get Graph Parameter node"));
		// As dragging a parameter onto the graph does: the node reads that parameter, titled by it.
		Get->PropertyGuid = ParameterId;
		Get->PropertyName = ParameterName;
		Getter->SetNodeTitle(ParameterName, /*bApplySanitization*/ false);
		// The Edges member then reads "Density.Density -> ...".
		const FString Free = FreeNodeName(*Graph, ObjectName(ParameterName.ToString()), Getter);
		if (Getter->GetName() != Free)
			Getter->Rename(*Free, nullptr, REN_DontCreateRedirectors);
		Getter->SetSettingsInterface(Get);
		int32 X = 0, Y = 0;
		Target->GetNodePosition(X, Y);
		Getter->SetNodePosition(X - 250, Y + 200);
	}
	UPCGPin* Output = Getter->GetOutputPin(ParameterName);
	if (!Output && bNewGetter)
		Graph->RemoveNode(Getter);
	if (!Output)
		return UnrealMcpRql::Failed<FString>(FString::Printf(TEXT("the Get Graph Parameter node of %s has no output pin"), *ParameterName.ToString()));
	Graph->AddEdge(Getter, Output->Properties.Label, Target, Pin->Properties.Label);
	Changed(*Graph);
	return FString::Printf(TEXT("%s -> %s"), *ParameterName.ToString(), *PinPath(*Pin));
}

UPCGComponent* UUnrealAIPCGRqlApi::AddComponent(AActor* Actor, UPCGGraph* Graph)
{
	// The core AddComponent (instance component, transactional); the graph is bound before the component registers.
	return Cast<UPCGComponent>(UnrealMcpRql::AddComponent(Actor, UPCGComponent::StaticClass(), FString(),
		[Graph](UActorComponent* Component)
		{
			if (Graph)
				CastChecked<UPCGComponent>(Component)->SetGraphLocal(Graph);
		}));
}

UPCGComponent* UUnrealAIPCGRqlApi::SetGraph(AActor* Actor, UPCGGraph* Graph)
{
	if (!Actor || !Graph)
		return UnrealMcpRql::Failed<UPCGComponent*>(TEXT("SetGraph needs an actor (label, name or ref) and a PCG graph"));
	UPCGComponent* Component = Actor->FindComponentByClass<UPCGComponent>();
	if (!Component)
		return AddComponent(Actor, Graph);
	// The graph lives on the component's graph instance: record both for undo.
	Component->Modify();
	if (UPCGGraphInstance* Instance = Component->GetGraphInstance())
		Instance->Modify();
	Component->SetGraphLocal(Graph);
	return Component;
}

AActor* UUnrealAIPCGRqlApi::SpawnVolume(UPCGGraph* Graph, FVector Location, FVector Size, const FString& Label)
{
	if (!Graph)
		return UnrealMcpRql::Failed<AActor*>(TEXT("SpawnVolume needs a PCG graph (an asset path)"));
	if (Size.X <= 0.0 || Size.Y <= 0.0 || Size.Z <= 0.0)
		return UnrealMcpRql::Failed<AActor*>(TEXT("every Size component must be > 0 (cm, the full box: \"(50000, 50000, 20000)\" = 500 x 500 m, 200 m tall)"));
	// The core spawn gives a volume the editor's 200 cm box brush; the scale sizes it (as the PCG Volume factory does).
	APCGVolume* Volume = Cast<APCGVolume>(UnrealMcpRql::SpawnActor(APCGVolume::StaticClass(), Location, FRotator::ZeroRotator, Label));
	if (!Volume)
		return nullptr;
	Volume->SetActorScale3D(Size / 200.0);
	if (!Volume->PCGComponent)
	{
		Volume->GetWorld()->EditorDestroyActor(Volume, /*bShouldModifyLevel*/ true);
		return UnrealMcpRql::Failed<AActor*>(TEXT("the PCG Volume has no PCG component"));
	}
	Volume->PCGComponent->SetGraphLocal(Graph);
	return Volume;
}

FUnrealAIPCGGenerateResult UUnrealAIPCGRqlApi::Generate(AActor* Actor, int32 Seed, double TimeoutSeconds)
{
	using namespace UnrealAIPCGRqlApiLocal;
	FUnrealAIPCGGenerateResult Result;
	if (!Actor)
		return UnrealMcpRql::Failed<FUnrealAIPCGGenerateResult>(TEXT("Generate needs an actor (label, name or ref)"));
	TArray<UPCGComponent*> Targets = Components(*Actor);
	if (Targets.Num() == 0)
		return UnrealMcpRql::Failed<FUnrealAIPCGGenerateResult>(FString::Printf(TEXT("%s has no PCG component (pcg | call SetGraph(actor, graph) adds one, or SpawnVolume places a PCG Volume)"),
			*Actor->GetActorNameOrLabel()));
	for (const UPCGComponent* Component : Targets)
	{
		if (!Component->GetGraph())
			return UnrealMcpRql::Failed<FUnrealAIPCGGenerateResult>(FString::Printf(TEXT("the PCG component of %s has no graph (pcg | call SetGraph(actor, graph))"), *Actor->GetActorNameOrLabel()));
		// PCG skips these without a word: say why instead of reporting an empty result.
		if (!Component->bActivated)
			return UnrealMcpRql::Failed<FUnrealAIPCGGenerateResult>(FString::Printf(TEXT("the PCG component of %s is deactivated (set its bActivated = true)"), *Actor->GetActorNameOrLabel()));
		if (Component->IsManagedByRuntimeGenSystem())
			return UnrealMcpRql::Failed<FUnrealAIPCGGenerateResult>(FString::Printf(TEXT("the PCG component of %s generates at runtime (GenerationTrigger GenerateAtRuntime): set GenerationTrigger = GenerateOnDemand to generate it in the editor"), *Actor->GetActorNameOrLabel()));
	}
	UWorld* World = Actor->GetWorld();
	UPCGSubsystem* Subsystem = World ? UPCGSubsystem::GetInstance(World) : nullptr;
	if (!Subsystem)
		return UnrealMcpRql::Failed<FUnrealAIPCGGenerateResult>(TEXT("the world of that actor has no PCG subsystem"));
	if (Seed != -1)
	{
		for (UPCGComponent* Component : Targets)
		{
			Component->Modify();
			Component->Seed = Seed;
		}
	}
	FPCGLogCapture Log;
	const auto AnyGenerating = [&Targets]() { return Algo::AnyOf(Targets, [](const UPCGComponent* Component) { return Component->IsGenerating(); }); };
	const double Start = FPlatformTime::Seconds();
	// PCG pauses while an editor transaction is open (pcg.PauseExecutionWhileTransactionActive): this call runs inside
	// the RQL mutation's transaction, so let PCG run while it waits.
	const FScopedConsoleValue PauseInTransaction(TEXT("pcg.PauseExecutionWhileTransactionActive"), 0);
	if (PauseInTransaction.Refused())
		return UnrealMcpRql::Failed<FUnrealAIPCGGenerateResult>(TEXT("PCG is paused during editor transactions (pcg.PauseExecutionWhileTransactionActive) and the setting could not be lifted"));
	// A Static Mesh Spawner loads a mesh not yet in memory asynchronously, and the streamable manager delays the callback
	// that resumes the node to the next frame. This wait runs no frames: without this, the first generation after the
	// editor started stalls until the wait ends, whatever the size of the volume.
	const FScopedConsoleValue NoDelayedLoadCallbacks(TEXT("s.StreamableDelegateDelayFrames"), 0);
	{
		// What generation spawns is PCG's (managed resources), not part of the undo step: as generating in the editor.
		TGuardValue<ITransaction*> NoUndo(GUndo, nullptr);
		for (UPCGComponent* Component : Targets)
			Component->GenerateLocal(/*bForce*/ true);
		// The editor ticks PCG every frame; a tool call waits for the result instead.
		const double Deadline = Start + FMath::Clamp(TimeoutSeconds, 1.0, GenerateMaxWaitSeconds);
		double Last = Start;
		while (AnyGenerating() && FPlatformTime::Seconds() < Deadline)
		{
			const double Now = FPlatformTime::Seconds();
			Subsystem->Tick(static_cast<float>(FMath::Max(Now - Last, 0.001)));
			Last = Now;
			// Not from inside a game-thread task: the task graph refuses to process the game thread recursively.
			if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread))
				FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
			if (IsAsyncLoading())
				ProcessAsyncLoading(/*bUseTimeLimit*/ true, /*bUseFullTimeLimit*/ false, /*TimeLimit*/ 0.01f);
			FPlatformProcess::SleepNoStats(0.005f);
		}
	}
	Result.Seconds = FPlatformTime::Seconds() - Start;
	Result.Generated = !AnyGenerating();
	Result.Seed = Targets[0]->Seed;
	FGenerated Total;
	for (UPCGComponent* Component : Targets)
		Total += CountGenerated(*Component);
	Result.Instances = Total.Instances;
	Result.Points = Total.Points;
	Result.Components = Total.Components;
	Result.Actors = Total.Actors;
	Result.Meshes = Total.MeshLines();
	Log.TakeInto(Result);
	if (!Result.Generated)
		Result.Errors.Add(FString::Printf(TEXT("still generating after %.0f s (a call waits up to TimeoutSeconds, at most %.0f s, so the reply arrives): it goes on in the editor; read the Generated member of its PCG component until IsGenerating is false, without calling Generate again"), Result.Seconds, GenerateMaxWaitSeconds));
	return Result;
}

int32 UUnrealAIPCGRqlApi::Cleanup(AActor* Actor)
{
	using namespace UnrealAIPCGRqlApiLocal;
	if (!Actor)
		return UnrealMcpRql::Failed<int32>(TEXT("Cleanup needs an actor (label, name or ref)"));
	TArray<UPCGComponent*> Targets = Components(*Actor);
	if (Targets.Num() == 0)
		return UnrealMcpRql::Failed<int32>(FString::Printf(TEXT("%s has no PCG component"), *Actor->GetActorNameOrLabel()));
	int32 Removed = 0;
	TGuardValue<ITransaction*> NoUndo(GUndo, nullptr);
	for (UPCGComponent* Component : Targets)
	{
		Removed += CountGenerated(*Component).Instances;
		Component->CleanupLocalImmediate(/*bRemoveComponents*/ true, /*bCleanupLocalComponents*/ true);
	}
	return Removed;
}
