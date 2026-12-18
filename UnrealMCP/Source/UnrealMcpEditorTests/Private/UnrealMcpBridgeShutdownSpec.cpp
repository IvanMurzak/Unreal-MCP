// Copyright (c) 2026 Ivan Murzak. Licensed under the Apache License, Version 2.0.
// See the LICENSE file in the repository root for more information.

#if WITH_DEV_AUTOMATION_TESTS

#include "CoreMinimal.h"
#include "Misc/AutomationTest.h"
#include "Misc/Guid.h"
#include "Misc/ScopeExit.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Sockets.h"
#include "SocketSubsystem.h"
#include "IPAddress.h"
#include "Bridge/UnrealMcpBridgeServer.h"
#include "Dispatch/UnrealMcpGameThreadDispatcher.h"
#include "UnrealMcpRuntimeCoreTools.h"
#include "UnrealMcpToolRegistry.h"

/**
 * DEV-593: the bridge's Shutdown runs on the game thread (the runtime subsystem's Deinitialize when Play In Editor
 * stops). A call the sidecar sent just before waited for the game thread, so it could not run during Shutdown's drain:
 * after the 5 s grace the owner freed the bridge and the registry, and on the next frame the queued call ran its
 * continuation on the freed bridge. Shutdown now ends such calls itself: at once, with an error answer to the sidecar.
 */
BEGIN_DEFINE_SPEC(FUnrealMcpBridgeShutdownSpec, "UnrealMcp.Bridge.Shutdown",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

	/** One NDJSON line to the bridge. */
	static bool BridgeShutdownSpecSend(FSocket& Socket, const FString& Line)
	{
		const FTCHARToUTF8 Utf8(*(Line + TEXT("\n")));
		int32 Sent = 0;
		return Socket.Send(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length(), Sent) && Sent == Utf8.Length();
	}

	/** What the bridge wrote until a whole line containing @p Until arrived, it closed the socket, or @p Seconds passed. */
	static FString BridgeShutdownSpecRead(FSocket& Socket, const FString& Until, double Seconds)
	{
		TArray<uint8> Bytes;
		const double Deadline = FPlatformTime::Seconds() + Seconds;
		const auto Text = [&Bytes]()
		{
			const FUTF8ToTCHAR Converted(reinterpret_cast<const ANSICHAR*>(Bytes.GetData()), Bytes.Num());
			return FString(Converted.Length(), Converted.Get());
		};
		while (FPlatformTime::Seconds() < Deadline)
		{
			const FString Received = Text();
			const int32 At = Received.Find(Until);
			if (At != INDEX_NONE && Received.Find(TEXT("\n"), ESearchCase::CaseSensitive, ESearchDir::FromStart, At) != INDEX_NONE)
				break;
			uint32 Pending = 0;
			if (!Socket.HasPendingData(Pending))
			{
				if (Socket.GetConnectionState() != SCS_Connected)
					break;
				FPlatformProcess::Sleep(0.01f);
				continue;
			}
			uint8 Buffer[4096];
			int32 Read = 0;
			if (!Socket.Recv(Buffer, sizeof(Buffer), Read) || Read == 0)
				break;
			Bytes.Append(Buffer, Read);
		}
		return Text();
	}

END_DEFINE_SPEC(FUnrealMcpBridgeShutdownSpec)

void FUnrealMcpBridgeShutdownSpec::Define()
{
	It("ends a call still waiting for the game thread at once, answering it with an error, before the bridge is freed", [this]()
	{
		FUnrealMcpToolRegistry Registry;
		UnrealMcpPingTool::Register(Registry);
		FUnrealMcpGameThreadDispatcher Dispatcher;
		TUniquePtr<FUnrealMcpBridgeServer> Bridge = MakeUnique<FUnrealMcpBridgeServer>(Registry, Dispatcher);

		const FString Token = TEXT("dev593spec");
		// A project path of its own: the deterministic port never collides with the editor's live bridge.
		const FString ProjectPath = FString::Printf(TEXT("UnrealMcpBridgeShutdownSpec/%s"), *FGuid::NewGuid().ToString());
		const int32 Port = Bridge->Start(Token, ProjectPath, TEXT("0.0.0"), TEXT("spec"));
		if (!TestTrue(TEXT("bridge listens"), Port > 0))
			return;

		ISocketSubsystem* Sockets = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
		FSocket* Client = Sockets->CreateSocket(NAME_Stream, TEXT("UnrealMcpBridgeShutdownSpec"), false);
		ON_SCOPE_EXIT
		{
			if (Client != nullptr)
			{
				Client->Close();
				Sockets->DestroySocket(Client);
			}
		};
		TSharedRef<FInternetAddr> Address = Sockets->CreateInternetAddr();
		bool bValidIp = false;
		Address->SetIp(TEXT("127.0.0.1"), bValidIp);
		Address->SetPort(Port);
		if (!TestTrue(TEXT("connects to the bridge"), Client->Connect(*Address)))
			return;

		TestTrue(TEXT("handshake sent"), BridgeShutdownSpecSend(*Client,
			FString::Printf(TEXT("{\"type\":\"handshake\",\"token\":\"%s\",\"ipcVersion\":1}"), *Token)));
		// The bridge's reader thread takes the handshake, then this call, and posts it to the game thread, which this
		// test holds: the call waits, as one does while Play In Editor stops.
		TestTrue(TEXT("tool call sent"), BridgeShutdownSpecSend(*Client,
			TEXT("{\"type\":\"tool-call\",\"requestId\":\"dev593\",\"tool\":\"ping\",\"arguments\":{},\"timeoutMs\":60000}")));
		const double WaitUntil = FPlatformTime::Seconds() + 10.0;
		while (Bridge->GetInFlightCallCount() == 0 && FPlatformTime::Seconds() < WaitUntil)
			FPlatformProcess::Sleep(0.01f);
		if (!TestEqual(TEXT("the call waits for the game thread"), Bridge->GetInFlightCallCount(), 1))
		{
			Bridge->Shutdown();
			return;
		}

		const double Started = FPlatformTime::Seconds();
		Bridge->Shutdown();
		const double Took = FPlatformTime::Seconds() - Started;
		TestEqual(TEXT("no call is left to run on the freed bridge"), Bridge->GetInFlightCallCount(), 0);
		TestTrue(FString::Printf(TEXT("shutdown does not wait out its grace (took %.2f s)"), Took), Took < 3.0);
		Bridge.Reset();

		const FString Wire = BridgeShutdownSpecRead(*Client, TEXT("\"requestId\":\"dev593\""), 5.0);
		TestTrue(TEXT("the sidecar got the call's answer"), Wire.Contains(TEXT("\"requestId\":\"dev593\"")));
		TestTrue(TEXT("as an error"), Wire.Contains(TEXT("\"status\":\"error\"")));
		TestTrue(TEXT("saying the bridge shut down"), Wire.Contains(TEXT("bridge shut down")));
		TestTrue(TEXT("and that the call never ran"), Wire.Contains(TEXT("never started")));
	});
}

#endif // WITH_DEV_AUTOMATION_TESTS
