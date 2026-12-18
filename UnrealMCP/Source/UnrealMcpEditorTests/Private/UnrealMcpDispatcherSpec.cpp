// Copyright (c) 2026 Ivan Murzak. Licensed under the Apache License, Version 2.0.
// See the LICENSE file in the repository root for more information.

#if WITH_DEV_AUTOMATION_TESTS

#include "CoreMinimal.h"
#include "Misc/AutomationTest.h"
#include "Dispatch/UnrealMcpGameThreadDispatcher.h"
#include "Async/Async.h"
#include "Containers/Ticker.h"
#include "CoreGlobals.h"

/**
 * Game-thread dispatcher specs (docs/ARCHITECTURE.md §4). Proves the load-bearing DoD claim: a tool
 * body always runs on the game thread, even when dispatched from a background thread (marshalled), and
 * a never-finishing body completes the future with a timeout error.
 */
BEGIN_DEFINE_SPEC(FUnrealMcpDispatcherSpec, "UnrealMcp.Dispatch.GameThread",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)
END_DEFINE_SPEC(FUnrealMcpDispatcherSpec)

void FUnrealMcpDispatcherSpec::Define()
{
	Describe("Dispatch", [this]()
	{
		It("runs the body and returns its result (inline on the game thread)", [this]()
		{
			FUnrealMcpGameThreadDispatcher Dispatcher;
			bool bRanOnGameThread = false;
			TFuture<FUnrealMcpToolResult> Future = Dispatcher.Dispatch(
				FUnrealMcpToolCall(),
				[&bRanOnGameThread](const FUnrealMcpToolCall&)
				{
					bRanOnGameThread = IsInGameThread();
					return FUnrealMcpToolResult::Success(TEXT("done"));
				},
				FTimespan::FromSeconds(5));

			const FUnrealMcpToolResult Result = Future.Get();
			TestTrue(TEXT("body ran on game thread"), bRanOnGameThread);
			TestTrue(TEXT("success"), Result.bSuccess);
			TestEqual(TEXT("message"), Result.Message, FString(TEXT("done")));
		});

		// Dispatched from a BACKGROUND thread — the body must still execute on the game thread (§4). The
		// background task blocks on the future until the game thread (pumped by the automation runner)
		// processes the marshalled AsyncTask.
		LatentIt("marshals an off-thread call onto the game thread", FTimespan::FromSeconds(15), [this](const FDoneDelegate& Done)
		{
			Async(EAsyncExecution::Thread, [this, Done]()
			{
				FUnrealMcpGameThreadDispatcher Dispatcher;
				const bool bCalledOffGameThread = !IsInGameThread();
				bool bBodyOnGameThread = false;

				TFuture<FUnrealMcpToolResult> Future = Dispatcher.Dispatch(
					FUnrealMcpToolCall(),
					[&bBodyOnGameThread](const FUnrealMcpToolCall&)
					{
						bBodyOnGameThread = IsInGameThread();
						return FUnrealMcpToolResult::Success(TEXT("marshalled"));
					},
					FTimespan::FromSeconds(10));

				const FUnrealMcpToolResult Result = Future.Get();
				TestTrue(TEXT("dispatched off the game thread"), bCalledOffGameThread);
				TestTrue(TEXT("body ran on the game thread"), bBodyOnGameThread);
				TestTrue(TEXT("success"), Result.bSuccess);
				Done.Execute();
			});
		});

		// A body that waits on game-thread tasks itself (an Interchange import from python-exec) asserted the task
		// graph's recursion guard and crashed the editor when the body ran inside the game thread's task queue.
		LatentIt("runs an off-thread call at the end of a frame: outside the task queue and the ticker, which its body may pump", FTimespan::FromSeconds(15), [this](const FDoneDelegate& Done)
		{
			Async(EAsyncExecution::Thread, [this, Done]()
			{
				FUnrealMcpGameThreadDispatcher Dispatcher;
				// Shared, not a stack bool: a timed-out body could still run after this thread returned.
				TSharedRef<FThreadSafeBool, ESPMode::ThreadSafe> bInsideTaskQueue = MakeShared<FThreadSafeBool, ESPMode::ThreadSafe>(true);
				const FUnrealMcpToolResult Result = Dispatcher.Dispatch(
					FUnrealMcpToolCall(),
					[bInsideTaskQueue](const FUnrealMcpToolCall&)
					{
						*bInsideTaskQueue = FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread);
						// What HLOD builds and material baking do while they wait: neither may be re-entered from here.
						FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
						FTSTicker::GetCoreTicker().Tick(0.f);
						return FUnrealMcpToolResult::Success(TEXT("ok"));
					},
					FTimespan::FromSeconds(10)).Get();
				TestTrue(TEXT("success"), Result.bSuccess);
				TestFalse(TEXT("the body did not run inside the game thread's task processing"), static_cast<bool>(*bInsideTaskQueue));
				Done.Execute();
			});
		});

		LatentIt("completes with a timeout error when the body never finishes", FTimespan::FromSeconds(15), [this](const FDoneDelegate& Done)
		{
			Async(EAsyncExecution::Thread, [this, Done]()
			{
				FUnrealMcpGameThreadDispatcher Dispatcher;
				// A body that blocks far longer than the timeout — dispatched off the game thread so it
				// would occupy the game thread, but the timeout watcher completes the future first.
				TFuture<FUnrealMcpToolResult> Future = Dispatcher.Dispatch(
					FUnrealMcpToolCall(),
					[](const FUnrealMcpToolCall&)
					{
						FPlatformProcess::Sleep(2.0f);
						return FUnrealMcpToolResult::Success(TEXT("late"));
					},
					FTimespan::FromMilliseconds(200));

				const FUnrealMcpToolResult Result = Future.Get();
				TestFalse(TEXT("timed out -> error"), Result.bSuccess);
				Done.Execute();
			});
		});

		// The single-completion guard (§4) must hold even when the slow body finishes AFTER the timeout has
		// already delivered the error — the late body value must never overwrite the timeout result, and the
		// second Complete() must be a no-op (no crash on the shared promise/event).
		LatentIt("keeps the timeout result when the body completes late (single-completion guard)", FTimespan::FromSeconds(15), [this](const FDoneDelegate& Done)
		{
			Async(EAsyncExecution::Thread, [this, Done]()
			{
				FUnrealMcpGameThreadDispatcher Dispatcher;
				TFuture<FUnrealMcpToolResult> Future = Dispatcher.Dispatch(
					FUnrealMcpToolCall(),
					[](const FUnrealMcpToolCall&)
					{
						FPlatformProcess::Sleep(1.0f); // finishes well after the 100 ms timeout
						return FUnrealMcpToolResult::Success(TEXT("late-body-value"));
					},
					FTimespan::FromMilliseconds(100));

				const FUnrealMcpToolResult Result = Future.Get();
				TestFalse(TEXT("timed out -> error"), Result.bSuccess);
				TestNotEqual(TEXT("late body did not overwrite the timeout result"), Result.Message, FString(TEXT("late-body-value")));

				// Give the late body time to run and (attempt to) complete the promise a second time; the
				// guard must absorb it without altering the already-delivered result or faulting.
				FPlatformProcess::Sleep(1.5f);
				Done.Execute();
			});
		});

		// A call the caller already cancelled must not run when the game thread reaches it.
		It("skips a body whose call was cancelled before it ran", [this]()
		{
			FUnrealMcpGameThreadDispatcher Dispatcher;
			FUnrealMcpToolCall Call;
			Call.CancelRequested = MakeShared<FThreadSafeBool, ESPMode::ThreadSafe>(true);
			bool bBodyRan = false;

			const FUnrealMcpToolResult Result = Dispatcher.Dispatch(
				Call,
				[&bBodyRan](const FUnrealMcpToolCall&)
				{
					bBodyRan = true;
					return FUnrealMcpToolResult::Success(TEXT("ran"));
				},
				FTimespan::FromSeconds(5)).Get();

			TestFalse(TEXT("body did not run"), bBodyRan);
			TestFalse(TEXT("error result"), Result.bSuccess);
			TestTrue(TEXT("says it was not run"), Result.Message.Contains(TEXT("not run")));
		});

		// A call that timed out while queued behind a slow body must be dropped, not run late once the
		// game thread frees up (the duplicate / late execution case).
		LatentIt("skips a queued body after its call timed out", FTimespan::FromSeconds(15), [this](const FDoneDelegate& Done)
		{
			Async(EAsyncExecution::Thread, [this, Done]()
			{
				FUnrealMcpGameThreadDispatcher Dispatcher;
				TSharedRef<FThreadSafeBool, ESPMode::ThreadSafe> bLateBodyRan = MakeShared<FThreadSafeBool, ESPMode::ThreadSafe>(false);

				// Occupies the game thread for 1 s.
				TFuture<FUnrealMcpToolResult> Slow = Dispatcher.Dispatch(
					FUnrealMcpToolCall(),
					[](const FUnrealMcpToolCall&)
					{
						FPlatformProcess::Sleep(1.0f);
						return FUnrealMcpToolResult::Success(TEXT("slow"));
					},
					FTimespan::FromSeconds(10));

				// Queued behind it with a 100 ms timeout; the flag mirrors the bridge's per-call cancel flag.
				FUnrealMcpToolCall Queued;
				Queued.CancelRequested = MakeShared<FThreadSafeBool, ESPMode::ThreadSafe>(false);
				TFuture<FUnrealMcpToolResult> Late = Dispatcher.Dispatch(
					Queued,
					[bLateBodyRan](const FUnrealMcpToolCall&)
					{
						bLateBodyRan.Get() = true;
						return FUnrealMcpToolResult::Success(TEXT("late"));
					},
					FTimespan::FromMilliseconds(100));

				const FUnrealMcpToolResult LateResult = Late.Get();
				TestFalse(TEXT("queued call timed out"), LateResult.bSuccess);
				TestTrue(TEXT("slow call succeeded"), Slow.Get().bSuccess);

				// The slow body has finished, so the game thread has (or soon will have) reached the queued one.
				FPlatformProcess::Sleep(0.5f);
				TestFalse(TEXT("timed-out body never ran"), static_cast<bool>(bLateBodyRan.Get()));
				Done.Execute();
			});
		});

		// A body that is not ready yet (RetryLater) is run again on a later tick, never blocking the game thread.
		LatentIt("re-runs a body that asks to retry until it returns a result", FTimespan::FromSeconds(15), [this](const FDoneDelegate& Done)
		{
			Async(EAsyncExecution::Thread, [this, Done]()
			{
				FUnrealMcpGameThreadDispatcher Dispatcher;
				TSharedRef<FThreadSafeCounter, ESPMode::ThreadSafe> Attempts = MakeShared<FThreadSafeCounter, ESPMode::ThreadSafe>();
				const FUnrealMcpToolResult Result = Dispatcher.Dispatch(
					FUnrealMcpToolCall(),
					[Attempts](const FUnrealMcpToolCall&)
					{
						return Attempts->Increment() < 3
							? FUnrealMcpToolResult::RetryLater(TEXT("not yet"))
							: FUnrealMcpToolResult::Success(TEXT("ready"));
					},
					FTimespan::FromSeconds(10)).Get();

				TestTrue(TEXT("success"), Result.bSuccess);
				TestEqual(TEXT("message"), Result.Message, FString(TEXT("ready")));
				TestEqual(TEXT("ran three times"), Attempts->GetValue(), 3);
				Done.Execute();
			});
		});

		LatentIt("times out a body that never stops asking to retry", FTimespan::FromSeconds(15), [this](const FDoneDelegate& Done)
		{
			Async(EAsyncExecution::Thread, [this, Done]()
			{
				FUnrealMcpGameThreadDispatcher Dispatcher;
				FUnrealMcpToolCall Call;
				Call.CancelRequested = MakeShared<FThreadSafeBool, ESPMode::ThreadSafe>(false);
				const FUnrealMcpToolResult Result = Dispatcher.Dispatch(
					Call,
					[](const FUnrealMcpToolCall&) { return FUnrealMcpToolResult::RetryLater(TEXT("never")); },
					FTimespan::FromMilliseconds(500)).Get();

				TestFalse(TEXT("error"), Result.bSuccess);
				TestTrue(TEXT("timed out"), Result.Message.Contains(TEXT("timed out")));
				TestTrue(TEXT("cancel flag set"), Call.IsCancelled());
				Done.Execute();
			});
		});

		// A modal dialog opened by a tool body held the game thread until someone answered it (a Water body spawn opened
		// the landscape "Insert New Landscape Edit Layer" picker; 15 minutes). As an unattended script the engine cancels it.
		It("runs the body as an unattended script, and restores the flag after it", [this]()
		{
			FUnrealMcpGameThreadDispatcher Dispatcher;
			const bool bBefore = GIsRunningUnattendedScript;
			bool bInside = false;
			Dispatcher.Dispatch(FUnrealMcpToolCall(),
				[&bInside](const FUnrealMcpToolCall&)
				{
					bInside = GIsRunningUnattendedScript;
					return FUnrealMcpToolResult::Success(TEXT("ok"));
				},
				FTimespan::FromSeconds(5)).Get();
			TestTrue(TEXT("unattended while the body runs"), bInside);
			TestEqual(TEXT("restored afterwards"), GIsRunningUnattendedScript, bBefore);
		});

		It("ends a waiting call at once with the given reason (FailWaitingCalls), and never runs it again", [this]()
		{
			FUnrealMcpGameThreadDispatcher Dispatcher;
			int32 Runs = 0;
			FUnrealMcpToolCall Call;
			Call.CancelRequested = MakeShared<FThreadSafeBool, ESPMode::ThreadSafe>(false);
			// Runs once inline, then waits for a later frame: a call the game thread has not finished.
			TFuture<FUnrealMcpToolResult> Future = Dispatcher.Dispatch(Call,
				[&Runs](const FUnrealMcpToolCall&) { ++Runs; return FUnrealMcpToolResult::RetryLater(TEXT("waiting")); },
				FTimespan::FromSeconds(30));
			TestFalse(TEXT("still waiting"), Future.IsReady());
			// Process-wide by design (a dialog holds every call); a live MCP session's waiting call would end too.
			TestTrue(TEXT("ended one or more calls"), FUnrealMcpGameThreadDispatcher::FailWaitingCalls(TEXT("A dialog holds the editor.")) >= 1);
			if (!TestTrue(TEXT("completed now"), Future.IsReady()))
				return;
			const FUnrealMcpToolResult Result = Future.Get();
			TestFalse(TEXT("error"), Result.bSuccess);
			TestTrue(TEXT("with the reason"), Result.Message.StartsWith(TEXT("A dialog holds the editor.")));
			TestTrue(TEXT("says it never started (it waits between retries)"), Result.Message.Contains(TEXT("never started")));
			TestTrue(TEXT("cancel flag set"), Call.IsCancelled());
			TestEqual(TEXT("ran once"), Runs, 1);
		});

		// DEV-593: an owner that goes away (the runtime subsystem when Play In Editor stops) ends its own waiting calls,
		// and only those: another dispatcher's call (the editor's, another PIE player's) keeps waiting.
		It("ends only its own waiting calls (EndWaitingCalls)", [this]()
		{
			FUnrealMcpGameThreadDispatcher Leaving;
			FUnrealMcpGameThreadDispatcher Staying;
			const auto Waiting = [](const FUnrealMcpToolCall&) { return FUnrealMcpToolResult::RetryLater(TEXT("waiting")); };
			FUnrealMcpToolCall StayingCall;
			StayingCall.CancelRequested = MakeShared<FThreadSafeBool, ESPMode::ThreadSafe>(false);
			TFuture<FUnrealMcpToolResult> Ends = Leaving.Dispatch(FUnrealMcpToolCall(), Waiting, FTimespan::FromSeconds(30));
			TFuture<FUnrealMcpToolResult> Stays = Staying.Dispatch(StayingCall, Waiting, FTimespan::FromSeconds(30));

			TestTrue(TEXT("ended its call"), Leaving.EndWaitingCalls(TEXT("The bridge shut down.")) >= 1);
			if (!TestTrue(TEXT("its call completed now"), Ends.IsReady()))
				return;
			const FUnrealMcpToolResult Result = Ends.Get();
			TestFalse(TEXT("error"), Result.bSuccess);
			TestTrue(TEXT("with the reason"), Result.Message.StartsWith(TEXT("The bridge shut down.")));
			TestFalse(TEXT("the other dispatcher's call still waits"), Stays.IsReady());
			TestFalse(TEXT("and is not cancelled"), StayingCall.IsCancelled());

			TestTrue(TEXT("the other one ends its own"), Staying.EndWaitingCalls(TEXT("done")) >= 1);
			TestTrue(TEXT("now completed"), Stays.IsReady());
		});

		// HandleToolCancel flips the shared cancel flag that the bridge stores; assert FUnrealMcpToolCall
		// observes that flip (and stays false with no flag / a clear flag).
		It("reflects the shared cancel flag through IsCancelled()", [this]()
		{
			FUnrealMcpToolCall NoFlagCall;
			TestFalse(TEXT("no flag -> not cancelled"), NoFlagCall.IsCancelled());

			TSharedRef<FThreadSafeBool, ESPMode::ThreadSafe> Flag = MakeShared<FThreadSafeBool, ESPMode::ThreadSafe>(false);
			FUnrealMcpToolCall Call;
			Call.CancelRequested = Flag;
			TestFalse(TEXT("flag clear -> not cancelled"), Call.IsCancelled());

			Flag.Get() = true;
			TestTrue(TEXT("flag set -> cancelled"), Call.IsCancelled());
		});
	});
}

#endif // WITH_DEV_AUTOMATION_TESTS
