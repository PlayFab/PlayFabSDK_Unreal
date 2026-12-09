//--------------------------------------------------------------------------------------
// Copyright (C) Microsoft Corporation. All rights reserved.
//--------------------------------------------------------------------------------------

#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"
#include "OnlineIdentityInterfacePlayFab.h"
#include "OnlineSubsystemPlayFab.h"

class FPlayFabIdentityRetryTestAccessor
{
public:
	static void Queue(FOnlineIdentityPlayFab& Identity, const FString& User)
	{
		Identity.QueueUserForAuthentication(User);
	}

	static void Refresh(FOnlineIdentityPlayFab& Identity, const FString& User)
	{
		Identity.QueueUserForTokenRefresh(User);
	}

	static int32 Fail(FOnlineIdentityPlayFab& Identity, const FString& User)
	{
		return Identity.RecordAuthenticationFailure(User);
	}

	static bool IsQueued(const FOnlineIdentityPlayFab& Identity, const FString& User)
	{
		return Identity.UsersToAuth.Contains(User);
	}

	static void Remove(FOnlineIdentityPlayFab& Identity, const FString& User)
	{
		Identity.RemoveLocalUser(User);
	}

	static void Exhaust(FOnlineIdentityPlayFab& Identity, const FString& User)
	{
		Queue(Identity, User);
		for (int32 Attempt = 0; Attempt < 5; ++Attempt)
		{
			Fail(Identity, User);
		}
	}
};

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPlayFabIdentityRefreshRetryLimitTest,
	"PlayFab.OSS.Identity.AuthenticationRetry.RefreshLimit",
	EAutomationTestFlags::ClientContext | EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPlayFabIdentityRefreshRetryLimitTest::RunTest(const FString& Parameters)
{
	FOnlineSubsystemPlayFab Subsystem(FName(TEXT("IdentityRefreshRetryTest")));
	FOnlineIdentityPlayFab Identity(&Subsystem);
	const FString User(TEXT("expired-user"));

	FPlayFabIdentityRetryTestAccessor::Queue(Identity, User);
	for (int32 Attempt = 1; Attempt < 5; ++Attempt)
	{
		FPlayFabIdentityRetryTestAccessor::Fail(Identity, User);
		FPlayFabIdentityRetryTestAccessor::Refresh(Identity, User);
		TestTrue(TEXT("Automatic refresh preserves the remaining retry budget"),
			FPlayFabIdentityRetryTestAccessor::IsQueued(Identity, User));
	}
	FPlayFabIdentityRetryTestAccessor::Fail(Identity, User);
	TestFalse(TEXT("The fifth failure stops authentication attempts"),
		FPlayFabIdentityRetryTestAccessor::IsQueued(Identity, User));

	for (int32 Tick = 0; Tick < 120; ++Tick)
	{
		FPlayFabIdentityRetryTestAccessor::Refresh(Identity, User);
	}
	TestFalse(TEXT("Repeated expiry checks cannot restart exhausted retries"),
		FPlayFabIdentityRetryTestAccessor::IsQueued(Identity, User));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPlayFabIdentityExplicitRetryTest,
	"PlayFab.OSS.Identity.AuthenticationRetry.ExplicitRetry",
	EAutomationTestFlags::ClientContext | EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPlayFabIdentityExplicitRetryTest::RunTest(const FString& Parameters)
{
	FOnlineSubsystemPlayFab Subsystem(FName(TEXT("IdentityExplicitRetryTest")));
	FOnlineIdentityPlayFab Identity(&Subsystem);
	const FString User(TEXT("retrying-user"));
	const FString OtherUser(TEXT("other-expired-user"));

	FPlayFabIdentityRetryTestAccessor::Exhaust(Identity, User);
	FPlayFabIdentityRetryTestAccessor::Exhaust(Identity, OtherUser);
	FPlayFabIdentityRetryTestAccessor::Queue(Identity, User);
	TestTrue(TEXT("Explicit sign-in or resume can requeue the user"),
		FPlayFabIdentityRetryTestAccessor::IsQueued(Identity, User));
	TestEqual(TEXT("An explicit retry starts a fresh failure budget"),
		FPlayFabIdentityRetryTestAccessor::Fail(Identity, User), 1);
	TestTrue(TEXT("One failure does not exhaust the fresh budget"),
		FPlayFabIdentityRetryTestAccessor::IsQueued(Identity, User));

	FPlayFabIdentityRetryTestAccessor::Refresh(Identity, OtherUser);
	TestFalse(TEXT("Retrying one user does not reset another user's limit"),
		FPlayFabIdentityRetryTestAccessor::IsQueued(Identity, OtherUser));
	for (int32 Attempt = 1; Attempt < 5; ++Attempt)
	{
		FPlayFabIdentityRetryTestAccessor::Fail(Identity, User);
	}
	FPlayFabIdentityRetryTestAccessor::Refresh(Identity, User);
	TestFalse(TEXT("The explicitly restarted budget is still bounded"),
		FPlayFabIdentityRetryTestAccessor::IsQueued(Identity, User));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPlayFabIdentityRetryCleanupTest,
	"PlayFab.OSS.Identity.AuthenticationRetry.Cleanup",
	EAutomationTestFlags::ClientContext | EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FPlayFabIdentityRetryCleanupTest::RunTest(const FString& Parameters)
{
	FOnlineSubsystemPlayFab Subsystem(FName(TEXT("IdentityRetryCleanupTest")));
	FOnlineIdentityPlayFab Identity(&Subsystem);
	const FString User(TEXT("removed-user"));
	const FString OtherUser(TEXT("suspended-user"));

	FPlayFabIdentityRetryTestAccessor::Exhaust(Identity, User);
	FPlayFabIdentityRetryTestAccessor::Exhaust(Identity, OtherUser);
	FPlayFabIdentityRetryTestAccessor::Remove(Identity, User);
	FPlayFabIdentityRetryTestAccessor::Refresh(Identity, User);
	TestTrue(TEXT("Removing a user clears that user's exhausted state"),
		FPlayFabIdentityRetryTestAccessor::IsQueued(Identity, User));
	FPlayFabIdentityRetryTestAccessor::Refresh(Identity, OtherUser);
	TestFalse(TEXT("Removing a user preserves other users' exhausted state"),
		FPlayFabIdentityRetryTestAccessor::IsQueued(Identity, OtherUser));

	Identity.CleanUpLocalUsers();
	TestFalse(TEXT("Full cleanup removes queued authentication"),
		FPlayFabIdentityRetryTestAccessor::IsQueued(Identity, User));
	FPlayFabIdentityRetryTestAccessor::Refresh(Identity, OtherUser);
	TestTrue(TEXT("Suspend cleanup does not retain exhausted state for the next lifecycle"),
		FPlayFabIdentityRetryTestAccessor::IsQueued(Identity, OtherUser));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
