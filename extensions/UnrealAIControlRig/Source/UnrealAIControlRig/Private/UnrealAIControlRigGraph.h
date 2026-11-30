// Copyright (c) 2026 IvanMurzak/Unreal-AI-ControlRig. Licensed under the Apache License, Version 2.0.
// See the LICENSE file in the repository root for more information.

#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonValue.h"
#include "Rigs/RigHierarchyDefines.h"

class UControlRigBlueprint;
class URigVMController;
class URigVMGraph;
class URigVMNode;
class URigVMPin;
class UScriptStruct;
struct FRigVMGraphVariableDescription;

/**
 * The Control Rig graph (the RigVM model of a Control Rig blueprint's Rig graph) as the `controlRig` operations author it:
 * nodes by name or title, pins by path ("Aim.Primary.Target"), values from text with links ("@LookAtTarget" a rig
 * variable, "@FromWorld.Global" another node's output), the Forwards Solve execution chain, and the read-backs (Nodes,
 * Variables). Every function that fails calls UnrealMcpRql::Fail and returns null / false.
 */
namespace UnrealAIControlRigGraph
{
	/** The first element named @p Name among @p Types, in that order of preference; an invalid key after Fail. */
	FRigElementKey Element(UControlRigBlueprint* Rig, const FString& Name, std::initializer_list<ERigElementType> Types, const TCHAR* What);

	/** The pin default text of an element key, as the Control Rig editor writes it: (Type=Bone,Name="Hand"). */
	FString KeyText(const FRigElementKey& Key);

	/** A link of the rig graph as its two pin paths, with what its source was: a bound variable's getter goes with its link. */
	struct FLinkPaths
	{
		FString From;
		FString To;
		FString FromTitle;
		FString Variable; // the variable when the source is the whole value of a getter
	};

	/** The links that setting or linking @p Pin can break: into it, its parent pins and its member pins; out of it for an execute pin. */
	TArray<FLinkPaths> LinksAround(const URigVMPin* Pin);

	/**
	 * Warn (UnrealMcpRql::Warn) about each link of @p Before the rig graph no longer has: what it was, and the call that
	 * restores it when one can: Connect while both pins exist, SetPin "@Variable" when a variable's getter went with the link.
	 */
	void WarnReplacedLinks(UControlRigBlueprint* Rig, const TArray<FLinkPaths>& Before);

	/** The rig's graph controller (null after Fail when the rig has no graph). */
	URigVMController* Controller(UControlRigBlueprint* Rig);

	/** The node named @p Name, or titled so ("Forwards Solve", "Aim" when one node has the title); null after Fail listing the nodes. */
	URigVMNode* FindNode(UControlRigBlueprint* Rig, const FString& Name);

	/** The pin at @p Path ("Aim.Weight", "Aim.Primary.Target"; names or display names); null after Fail listing the node's pins. */
	URigVMPin* FindPin(UControlRigBlueprint* Rig, const FString& Path);

	/** The Forwards Solve event node of the graph; null when it has none. */
	URigVMNode* FindForwardsSolve(const URigVMGraph* Graph);

	/** The Forwards Solve event node of the rig's graph, added when it has none. */
	URigVMNode* ForwardsSolve(URigVMController* Controller);

	/** The execute output pin at the end of the straight chain that starts at @p Start (null when it branches). */
	URigVMPin* EndOfChain(URigVMNode* Start);

	/** The node's only execute output pin (null for none, or for a Sequence / branch with several). */
	URigVMPin* ExecuteOutput(URigVMNode* Node);

	/** The output what runs after the node continues from: its only execute output, else Completed, else the first. */
	URigVMPin* ContinueOutput(URigVMNode* Node);

	/** The node's execute input pin (null for a pure node or an event). */
	URigVMPin* ExecuteInput(URigVMNode* Node);

	/**
	 * Set @p Pin from text, recording each node it adds in @p OutAdded: "@Variable" links a getter of that rig variable,
	 * "@Node.Pin" links another node's output; an element key pin takes an element name ("head", "Bone:head"); a struct of
	 * numbers takes "(0, 1, 0)"; anything else is the pin's own text form ("(X=0,Y=1,Z=0)", "Direction", "True"). Returns
	 * the value as the pin now holds it in @p OutValue ("@LookAtTarget" for a link); false after Fail. Each link the new
	 * value replaced is a warning of the call (WarnReplacedLinks).
	 */
	bool SetPin(UControlRigBlueprint* Rig, URigVMPin* Pin, const FString& Value, TArray<URigVMNode*>& OutAdded, FString& OutValue);

	/** Split "A=1, B.C=(X=0,Y=1,Z=0), D=@Var" at its top-level commas into (pin, value) pairs; false after Fail. */
	bool ParseSettings(const FString& Settings, TArray<TPair<FString, FString>>& OutPairs);

	/** Remove @p Nodes from the graph (the nodes a failing operation added). */
	void RemoveNodes(URigVMController* Controller, const TArray<URigVMNode*>& Nodes);

	/**
	 * Add a node of the rig unit @p Unit, set @p Settings (ParseSettings form) on it and, when it has an execute pin, link it
	 * into the execution chain after @p After ("" = the end of Forwards Solve; a node name or "Node.Pin" of an execute
	 * output, such as a Sequence's "Sequence.B"). Returns the node, and appends it and the getter nodes its settings added to
	 * @p OutAdded; null after Fail with nothing added.
	 */
	URigVMNode* AddUnit(UControlRigBlueprint* Rig, UScriptStruct* Unit, const FString& Settings, const FString& After, const FString& Name,
		TArray<URigVMNode*>* OutAdded = nullptr);

	/**
	 * Add a setter of the rig variable @p Variable taking @p Value (SetPin form), in the execution chain after @p After ("" = the
	 * end of Forwards Solve). Returns the node; null after Fail with no setter added.
	 */
	URigVMNode* AddSetVariable(UControlRigBlueprint* Rig, const FString& Variable, const FString& Value, const FString& After, const FString& Name);

	/**
	 * The CPP type path AddMemberVariable takes for an agent's type name ("Vector", "float", "bool", "Transform", ...), with
	 * the struct or enum it names in @p OutTypeObject (null for a scalar); empty after Fail.
	 */
	FString VariableType(const FString& Type, UObject*& OutTypeObject);

	/** The rig variable named @p Name (case-insensitive); false when the rig has none. */
	bool FindVariable(UControlRigBlueprint* Rig, const FString& Name, FRigVMGraphVariableDescription& OutVariable);

	/** @p Value in the text form of @p CPPType / @p TypeObject ("(0, 0, 100)" -> "(X=0,Y=0,Z=100)" for a vector). */
	FString ValueText(const FString& Value, const FString& CPPType, UObject* TypeObject);

	/** The Nodes member: every node of the rig graph with its unit, execution order and pin values / links. */
	TSharedPtr<FJsonValue> NodesJson(UObject* Object);

	/** The Variables member: the rig's variables (Name, Type, Public, Default). */
	TSharedPtr<FJsonValue> VariablesJson(UObject* Object);
}
