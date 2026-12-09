//--------------------------------------------------------------------------------------
// Copyright (C) Microsoft Corporation. All rights reserved.
//--------------------------------------------------------------------------------------

#include "OnlineIdentityInterfacePlayFab.h"
#include "OnlineSubsystemPlayFab.h"
#include "PlayFabLobby.h"
#include "PlayFabHelpers.h"

#include "Serialization/JsonWriter.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonTypes.h"
#include "Serialization/JsonSerializer.h"

#include "HttpModule.h"
#include "OnlineSubsystem.h"
#include "SocketSubsystem.h"
#include "Misc/CommandLine.h"
#include "Async/Async.h"

#include "PFCore.h"
#include "PFAuthentication.h"

#if defined(OSS_PLAYFAB_PLAYSTATION)
THIRD_PARTY_INCLUDES_START
#include <playfab/core/PFCorePS.h>
THIRD_PARTY_INCLUDES_END
#endif
#include "PFEntity.h"
#include "PFServiceConfig.h"
#include "PFLocalUser.h"
#include "Generated/PFAuthentication.h"

#define OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE IOnlineSubsystem* NativeSubsystem = GetNativeOnlineSubsystem(OSSPlayFab);  IOnlineIdentityPtr NativeIdentityInterface = NativeSubsystem ? NativeSubsystem->GetIdentityInterface() : nullptr; if (NativeIdentityInterface)

static constexpr float AuthCoolDownTime = 3.0f;
static constexpr float MaxAuthCoolDownTime = 60.0f;
static constexpr int32 MaxAuthFailuresBeforeGivingUp = 5;
// Deadline for deferred AutoLogin fallback when no auth callback arrives.
static constexpr double PendingAutoLoginTimeout = 30.0;

static bool IsNativePlatformAuthenticationSupported()
{
#if defined(OSS_PLAYFAB_WIN64)
	if (IsNativePlatformSubsystemSteam())
	{
		return true;
	}

#if defined(OSS_PLAYFAB_GDK_SUPPORT)
	return IsNativePlatformSubsystemGDK();
#else
	return false;
#endif // OSS_PLAYFAB_GDK_SUPPORT
#else
	return true;
#endif // OSS_PLAYFAB_WIN64
}

FOnlineIdentityPlayFab::FOnlineIdentityPlayFab(class FOnlineSubsystemPlayFab* InSubsystem) : 
	OSSPlayFab(InSubsystem),
	TimeSinceLastAuth(AuthCoolDownTime), // Don't wait on the cool down to auth on the very first go
	CurrentAuthCoolDownTime(AuthCoolDownTime)
{
	check(OSSPlayFab);
}

FOnlineIdentityPlayFab::~FOnlineIdentityPlayFab()
{
	OSSPlayFab = nullptr;

	CleanUpAuthDelegates();
	CleanUpLocalUsers();
}

bool FOnlineIdentityPlayFab::Login(int32 LocalUserNum, const FOnlineAccountCredentials& AccountCredentials)
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::Login"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->Login(LocalUserNum, AccountCredentials);
	}
	
	return false;
}

bool FOnlineIdentityPlayFab::Logout(int32 LocalUserNum)
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::Logout"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->Logout(LocalUserNum);
	}

	return false;
}

bool FOnlineIdentityPlayFab::AutoLogin(int32 LocalUserNum)
{
	TArray<FString> PlatformUserIdCandidates;
	GetPlatformUserIdCandidates(LocalUserNum, PlatformUserIdCandidates);

	// LocalPlayFabUsers is insertion-ordered, so resolve by platform id.
	const bool bAlreadyAuthenticated = IsPlayFabAuthenticated(PlatformUserIdCandidates);

	// Defer only when this local user's auth is queued or in flight.
	bool bThisUserAuthPending = false;
	for (const FString& Candidate : PlatformUserIdCandidates)
	{
		if (UsersToAuth.Contains(Candidate) || UserAuthRequestsInFlight.Contains(Candidate))
		{
			bThisUserAuthPending = true;
			break;
		}
	}

	// If native sign-in already exists but queueing has not happened yet, queue now.
	if (!bAlreadyAuthenticated
		&& !bThisUserAuthPending
		&& !IsRunningDedicatedServer()
		&& PlatformUserIdCandidates.Num() > 0
		&& IsNativePlatformAuthenticationSupported())
	{
		OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
		{
			if (NativeIdentityInterface->GetLoginStatus(LocalUserNum) == ELoginStatus::LoggedIn)
			{
				UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::AutoLogin: LocalUserNum=%d is signed in natively but not queued for PlayFab authentication yet; queueing '%s'."), LocalUserNum, *PlatformUserIdCandidates[0]);
				QueueUserForAuthentication(PlatformUserIdCandidates[0]);
				bThisUserAuthPending = true;
			}
		}
	}

	if (const FPendingAutoLogin* ExistingPending = PendingAutoLoginHandles.Find(LocalUserNum))
	{
		if (ExistingPending->Handle.IsValid())
		{
			return true;
		}
	}

	if (bAlreadyAuthenticated || !bThisUserAuthPending)
	{
		return Login(LocalUserNum, FOnlineAccountCredentials());
	}

	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::AutoLogin: deferring native login until PlayFab authentication completes (LocalUserNum=%d)."), LocalUserNum);

	const FDelegateHandle AuthHandle = AddOnAuthenticateUserCompleteDelegate_Handle(
		LocalUserNum,
		FOnAuthenticateUserCompleteDelegate::CreateLambda(
			[this, LocalUserNum](int32 /*InLocalUserNum*/, bool bWasSuccessful, const FString& /*PlatformUserIdStr*/, const FString& /*ErrorStr*/)
			{
				// Copy captured values before unregistering this delegate.
				FOnlineIdentityPlayFab* const Self = this;
				const int32 AutoLoginUserNum = LocalUserNum;

				FDelegateHandle HandleToClear;
				if (const FPendingAutoLogin* Found = Self->PendingAutoLoginHandles.Find(AutoLoginUserNum))
				{
					HandleToClear = Found->Handle;
				}

				Self->PendingAutoLoginHandles.Remove(AutoLoginUserNum);
				if (HandleToClear.IsValid())
				{
					Self->ClearOnAuthenticateUserCompleteDelegate_Handle(AutoLoginUserNum, HandleToClear);
				}

				// Complete the login either way. On failure the caller sees NotLoggedIn and can fall back, rather than waiting forever.
				UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::AutoLogin: PlayFab authentication %s for LocalUserNum=%d; completing native login."),
					bWasSuccessful ? TEXT("succeeded") : TEXT("failed"), AutoLoginUserNum);

				Self->Login(AutoLoginUserNum, FOnlineAccountCredentials());
			}));

	if (!AuthHandle.IsValid())
	{
		return Login(LocalUserNum, FOnlineAccountCredentials());
	}

	FPendingAutoLogin Pending;
	Pending.Handle = AuthHandle;
	Pending.PlatformUserIdCandidates = PlatformUserIdCandidates;
	Pending.DeadlineSeconds = FPlatformTime::Seconds() + PendingAutoLoginTimeout;
	PendingAutoLoginHandles.Add(LocalUserNum, Pending);

	return true;
}

TSharedPtr<FUserOnlineAccount> FOnlineIdentityPlayFab::GetUserAccount(const FUniqueNetId& UserId) const
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::GetUserAccount"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->GetUserAccount(UserId);
	}

	return nullptr;
}

TArray<TSharedPtr<FUserOnlineAccount> > FOnlineIdentityPlayFab::GetAllUserAccounts() const
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::GetAllUserAccounts"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->GetAllUserAccounts();
	}

	return TArray<TSharedPtr<FUserOnlineAccount>>();
}

TSharedPtr<const FUniqueNetId> FOnlineIdentityPlayFab::GetUniquePlayerId(int32 LocalUserNum) const
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::GetUniquePlayerId"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->GetUniquePlayerId(LocalUserNum);
	}

	return nullptr;
}

TSharedPtr<const FUniqueNetId> FOnlineIdentityPlayFab::GetSponsorUniquePlayerId(int32 LocalUserNum) const
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::GetSponsorUniquePlayerId"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->GetSponsorUniquePlayerId(LocalUserNum);
	}

	return nullptr;
}

TSharedPtr<const FUniqueNetId> FOnlineIdentityPlayFab::CreateUniquePlayerId(uint8* Bytes, int32 Size)
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::CreateUniquePlayerId"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->CreateUniquePlayerId(Bytes, Size);
	}

	return nullptr;
}

TSharedPtr<const FUniqueNetId> FOnlineIdentityPlayFab::CreateUniquePlayerId(const FString& Str)
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::CreateUniquePlayerId"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->CreateUniquePlayerId(Str);
	}

	return nullptr;
}

ELoginStatus::Type FOnlineIdentityPlayFab::GetLoginStatus(int32 LocalUserNum) const
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::GetLoginStatus"));

	if (IsRunningDedicatedServer())
	{
		if (ServerEntity.IsValid())
		{
			return ELoginStatus::LoggedIn;
		}
	}
	else
	{
		TArray<FString> PlatformUserIdCandidates;
		GetPlatformUserIdCandidates(LocalUserNum, PlatformUserIdCandidates);
		if (IsPlayFabAuthenticated(PlatformUserIdCandidates))
		{
			return ELoginStatus::LoggedIn;
		}
	}

	return ELoginStatus::NotLoggedIn;
}

ELoginStatus::Type FOnlineIdentityPlayFab::GetLoginStatus(const FUniqueNetId& UserId) const
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::GetLoginStatus"));

	TSharedPtr<FPlayFabUser> LocalUser = const_cast<FOnlineIdentityPlayFab*>(this)->GetPartyLocalUserFromPlatformIdString(UserId.ToString());
	if (LocalUser.IsValid())
	{
		return ELoginStatus::LoggedIn;
	}

	return ELoginStatus::NotLoggedIn;
}

FString FOnlineIdentityPlayFab::GetPlayerNickname(int32 LocalUserNum) const
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::GetPlayerNickname"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->GetPlayerNickname(LocalUserNum);
	}

	return TEXT("");
}

FString FOnlineIdentityPlayFab::GetPlayerNickname(const FUniqueNetId& UserId) const
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::GetPlayerNickname"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		// Don't forward PlayFab-type IDs to native interface (causes GDK type assertion)
		if (UserId.GetType() != PLAYFAB_SUBSYSTEM)
		{
			return NativeIdentityInterface->GetPlayerNickname(UserId);
		}
	}

	return TEXT("");
}

FString FOnlineIdentityPlayFab::GetAuthToken(int32 LocalUserNum) const
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::GetAuthToken"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->GetAuthToken(LocalUserNum);
	}

	return TEXT("");
}

void FOnlineIdentityPlayFab::RevokeAuthToken(const FUniqueNetId& UserId, const FOnRevokeAuthTokenCompleteDelegate& Delegate)
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::RevokeAuthToken"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		NativeIdentityInterface->RevokeAuthToken(UserId, Delegate);
	}
}

void FOnlineIdentityPlayFab::GetUserPrivilege(const FUniqueNetId& LocalUserId, EUserPrivileges::Type Privilege, const FOnGetUserPrivilegeCompleteDelegate& Delegate, EShowPrivilegeResolveUI ShowResolveUI)
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::GetUserPrivilege"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		NativeIdentityInterface->GetUserPrivilege(LocalUserId, Privilege, Delegate, ShowResolveUI);
	}
}

FPlatformUserId FOnlineIdentityPlayFab::GetPlatformUserIdFromUniqueNetId(const FUniqueNetId& UniqueNetId) const
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::GetPlatformUserIdFromUniqueNetId"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->GetPlatformUserIdFromUniqueNetId(UniqueNetId);
	}

	return PLATFORMUSERID_NONE;
}

FString FOnlineIdentityPlayFab::GetAuthType() const
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::GetAuthType"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->GetAuthType();
	}

	return TEXT("PlayFabParty");
}

void FOnlineIdentityPlayFab::Tick(float DeltaTime)
{
	TimeSinceLastAuth += DeltaTime;
	
	// Auth all players once at start or after resume
	if (bAuthAllUsers == true)
	{
		// The native identity interface may not be constructed yet
		OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
		{
			UE_LOG_ONLINE(Verbose, TEXT("FOnlineIdentityPlayFab::Tick: Native identity interface initialized, registering auth delegates and doing initial user auth"));

			if (bRegisterAuthDelegates)
			{
				RegisterAuthDelegates();
			}

			// Dedicated servers authenticate separately via TryAuthenticateUsers()
			if (!IsRunningDedicatedServer())
			{
				if (IsNativePlatformAuthenticationSupported())
				{
					for (const auto& User : NativeIdentityInterface->GetAllUserAccounts())
					{
						FString PlatformUserIdStr;
						User->GetUserAttribute(USER_ATTR_ID, PlatformUserIdStr);
						if (!PlatformUserIdStr.IsEmpty())
						{
							QueueUserForAuthentication(PlatformUserIdStr);
						}
					}
#if defined(OSS_PLAYFAB_WIN64) || defined(OSS_PLAYFAB_PLAYSTATION)
					if (OSSPlayFab->bForceAutoLogin && !IsNativePlatformSubsystemGDK())
					{
						UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("AutoLogin"));
						AutoLogin(0);
					}
#endif
				}
				else
				{
					UE_LOG_ONLINE(Warning, TEXT("FOnlineIdentityPlayFab::Tick: Native platform subsystem '%s' does not support PlayFab authentication; skipping initial user authentication"), *GetNativePlatformSubsystemName().ToString());
					UsersToAuth.Empty();
				}
			}

			bAuthAllUsers = false;
		}
	}

	// Don't bother trying to auth users while PlayFab is not initialized and ready
	if (OSSPlayFab && OSSPlayFab->bPartyInitialized)
	{
		TryAuthenticateUsers();
	}

	// Handle deferred AutoLogin timeout even when Party never initializes.
	ResolveTimedOutPendingAutoLogins();
}

void FOnlineIdentityPlayFab::OnAppSuspend()
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::OnAppSuspend"));

	// Win64 may invoke suspend off the game thread.
#if defined(OSS_PLAYFAB_WIN64)
	if (!IsInGameThread())
	{
		TWeakPtr<FOnlineIdentityPlayFab, ESPMode::ThreadSafe> WeakThis = AsShared();
		AsyncTask(ENamedThreads::GameThread, [WeakThis]()
		{
			TSharedPtr<FOnlineIdentityPlayFab, ESPMode::ThreadSafe> PinnedThis = WeakThis.Pin();
			if (PinnedThis.IsValid())
			{
				PinnedThis->OnAppSuspend();
			}
		});
		return;
	}
#endif // OSS_PLAYFAB_WIN64

	ResolveAllPendingAutoLogins();

	CleanUpLocalUsers();
}

void FOnlineIdentityPlayFab::OnAppResume()
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::OnAppResume"));

	bAuthAllUsers = true;
}

void FOnlineIdentityPlayFab::RegisterAuthDelegates()
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::RegisterAuthDelegates"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		for (int32 i = 0; i < MAX_LOCAL_PLAYERS; ++i)
		{
			FDelegateHandle NewHandle = NativeIdentityInterface->AddOnLoginStatusChangedDelegate_Handle(i, FOnLoginStatusChangedDelegate::CreateRaw(this, &FOnlineIdentityPlayFab::OnLoginStatusChanged));
			LoginStatusChangedDelegateHandles.Add(NewHandle);
		}

		for (int32 i = 0; i < MAX_LOCAL_PLAYERS; ++i)
		{
			FDelegateHandle NewHandle = NativeIdentityInterface->AddOnLoginCompleteDelegate_Handle(i, FOnLoginCompleteDelegate::CreateRaw(this, &FOnlineIdentityPlayFab::OnLoginComplete));
			LoginCompleteDelegateHandles.Add(NewHandle);
		}

		for (int32 i = 0; i < MAX_LOCAL_PLAYERS; ++i)
		{
			FDelegateHandle NewHandle = NativeIdentityInterface->AddOnLogoutCompleteDelegate_Handle(i, FOnLogoutCompleteDelegate::CreateRaw(this, &FOnlineIdentityPlayFab::OnLogoutComplete));
			LogoutCompleteDelegateHandles.Add(NewHandle);
		}
	}

	bRegisterAuthDelegates = false;
}

void FOnlineIdentityPlayFab::CleanUpAuthDelegates()
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::CleanUpAuthDelegates"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		for (int32 i = 0; i < LoginStatusChangedDelegateHandles.Num(); ++i)
		{
			NativeIdentityInterface->ClearOnLoginStatusChangedDelegate_Handle(i, LoginStatusChangedDelegateHandles[i]);
		}

		for (int32 i = 0; i < LoginCompleteDelegateHandles.Num(); ++i)
		{
			NativeIdentityInterface->ClearOnLoginCompleteDelegate_Handle(i, LoginCompleteDelegateHandles[i]);
		}

		for (int32 i = 0; i < LogoutCompleteDelegateHandles.Num(); ++i)
		{
			NativeIdentityInterface->ClearOnLogoutCompleteDelegate_Handle(i, LogoutCompleteDelegateHandles[i]);
		}

		LoginStatusChangedDelegateHandles.Empty();
		LoginCompleteDelegateHandles.Empty();
		LogoutCompleteDelegateHandles.Empty();
	}

	bRegisterAuthDelegates = true;
}

void FOnlineIdentityPlayFab::OnLoginStatusChanged(int32 LocalUserNum, ELoginStatus::Type OldStatus, ELoginStatus::Type NewStatus, const FUniqueNetId& NewId)
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::OnLoginStatusChanged"));

	// Skip if this was triggered by our own re-auth notification to avoid re-queuing
	if (bFiringReAuthLoginStatusChanged)
	{
		return;
	}

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		if (NewId.IsValid())
		{
			FString PlatformUserIdStr = NewId.ToString();
			if (NewStatus == ELoginStatus::LoggedIn &&
				IsNativePlatformAuthenticationSupported() &&
				!PlatformUserIdStr.IsEmpty())
			{
				QueueUserForAuthentication(PlatformUserIdStr);
			}
			else if (NewStatus == ELoginStatus::NotLoggedIn)
			{
				// Clean up the PlayFab local user
				RemoveLocalUser(PlatformUserIdStr);
			}
		}
	}
}

void FOnlineIdentityPlayFab::OnLoginComplete(int32 LocalUserNum, bool bWasSuccessful, const FUniqueNetId& UserId, const FString& Error)
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::OnLoginComplete"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		if (bWasSuccessful &&
			UserId.IsValid() &&
			IsNativePlatformAuthenticationSupported() &&
			!UserId.ToString().IsEmpty())
		{
			QueueUserForAuthentication(UserId.ToString());
		}
	}
}

void FOnlineIdentityPlayFab::OnLogoutComplete(int32 LocalUserNum, bool bWasSuccessful)
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::OnLogoutComplete"));

	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		// Clean up the PlayFab local user
		if (bWasSuccessful)
		{
			TSharedPtr<const FUniqueNetId> UserId = NativeIdentityInterface->GetUniquePlayerId(LocalUserNum);
			if (UserId.IsValid())
			{
				FString PlatformUserIdStr = UserId->ToString();
				RemoveLocalUser(PlatformUserIdStr);
			}
		}
	}
}

void FOnlineIdentityPlayFab::QueueUserForAuthentication(const FString& PlatformUserIdStr)
{
	AuthFailureCountsByUser.Remove(PlatformUserIdStr);
	UsersToAuth.Add(PlatformUserIdStr);
}

void FOnlineIdentityPlayFab::QueueUserForTokenRefresh(const FString& PlatformUserIdStr)
{
	// Token expiry must not restart an exhausted authentication retry budget.
	if (AuthFailureCountsByUser.FindRef(PlatformUserIdStr) < MaxAuthFailuresBeforeGivingUp)
	{
		UsersToAuth.Add(PlatformUserIdStr);
	}
}

int32 FOnlineIdentityPlayFab::RecordAuthenticationFailure(const FString& PlatformUserIdStr)
{
	TimeSinceLastAuth = 0.0f;
	int32& FailureCountForUser = AuthFailureCountsByUser.FindOrAdd(PlatformUserIdStr);
	++FailureCountForUser;
	CurrentAuthCoolDownTime = FMath::Min(AuthCoolDownTime * FMath::Pow(2.0f, static_cast<float>(FailureCountForUser - 1)), MaxAuthCoolDownTime);
	if (FailureCountForUser >= MaxAuthFailuresBeforeGivingUp)
	{
		UsersToAuth.Remove(PlatformUserIdStr);
		CurrentAuthCoolDownTime = AuthCoolDownTime;
	}
	return FailureCountForUser;
}

void FOnlineIdentityPlayFab::TryAuthenticateUsers()
{
	// Dedicated server auth is handled separately from player auth
	if (IsRunningDedicatedServer())
	{
		if (!bServerAuthInFlight && !bServerAuthenticated && !bServerAuthFailed)
		{
			if (!AuthenticateServerWithSecretKey())
			{
				bServerAuthFailed = true;
			}
		}
		return;
	}

	if (!IsNativePlatformAuthenticationSupported())
	{
		UsersToAuth.Empty();
		return;
	}

	// Update any users that need to update their tokens
	for (TSharedPtr<FPlayFabUser> LocalUser : LocalPlayFabUsers)
	{
		if (FDateTime::Now() > LocalUser->GetEntityTokenUpdateTime())
		{
			QueueUserForTokenRefresh(LocalUser->GetPlatformUserId());
		}
	}
	
	// Only try to auth if we have waited long enough and have users that need it.
	// CurrentAuthCoolDownTime grows after failures (see Auth_PFAuthRequestComplete) so a rejected
	// login backs off instead of re-firing every tick.
	if (TimeSinceLastAuth > CurrentAuthCoolDownTime && UsersToAuth.Num() != 0)
	{
		TArray<FString> UsersPendingAuth = UsersToAuth.Array();
		for (const FString& PlatformUserIdStr : UsersPendingAuth)
		{
			if (UserAuthRequestsInFlight.Contains(PlatformUserIdStr))
			{
				continue;
			}

			if (!AuthenticateUser(PlatformUserIdStr))
			{
				// Keep queued and retry with backoff when startup fails.
				const int32 FailureCountForUser = RecordAuthenticationFailure(PlatformUserIdStr);

				if (FailureCountForUser >= MaxAuthFailuresBeforeGivingUp)
				{
					UE_LOG_ONLINE(Warning, TEXT("FOnlineIdentityPlayFab::TryAuthenticateUsers: could not start authentication %d times for user %s; pausing until explicit sign-in or resume"), FailureCountForUser, *PlatformUserIdStr);

					const int32 ResolvedUserNum = ResolveLocalUserNumForPlatformUserId(PlatformUserIdStr);
					if (ResolvedUserNum != INDEX_NONE)
					{
						TriggerOnAuthenticateUserCompleteDelegates(ResolvedUserNum, false, PlatformUserIdStr, TEXT("Failed to start PlayFab authentication"));
						ResolvePendingAutoLogin(ResolvedUserNum);
					}
					else
					{
						ResolvePendingAutoLoginForPlatformUserId(PlatformUserIdStr);
					}
				}
				else
				{
					UE_LOG_ONLINE(Warning, TEXT("FOnlineIdentityPlayFab::TryAuthenticateUsers: could not start authentication for user %s (attempt %d); retrying in %.1fs"), *PlatformUserIdStr, FailureCountForUser, CurrentAuthCoolDownTime);
				}
			}
		}
	}
}

void FOnlineIdentityPlayFab::CleanUpLocalUsers()
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::CleanUpLocalUsers"));

	// Close the PlayFab local user handle to release the C SDK's internal XUserHandle reference
	if (LocalUserHandle)
	{
		FPFLocalUserCloseHandle(LocalUserHandle);
		LocalUserHandle.Reset();
	}

	LocalPlayFabUsers.Empty();
	ServerEntity.Reset();

	UsersToAuth.Empty();
	AuthFailureCountsByUser.Empty();
	UserAuthRequestsInFlight.Empty();
	bServerAuthFailed = false;

	// Teardown only: clear pending delegate handles without starting new login work.
	for (const TPair<int32, FPendingAutoLogin>& Pending : PendingAutoLoginHandles)
	{
		if (Pending.Value.Handle.IsValid())
		{
			FDelegateHandle HandleToClear = Pending.Value.Handle;
			ClearOnAuthenticateUserCompleteDelegate_Handle(Pending.Key, HandleToClear);
		}
	}
	PendingAutoLoginHandles.Empty();

}

bool FOnlineIdentityPlayFab::AuthenticateUser(const FString& PlatformUserIdStr)
{
	// Only if not already in flight for this user
	if (UserAuthRequestsInFlight.Contains(PlatformUserIdStr))
	{
		return false;
	}

	bool bAuthStarted = AuthenticateUserByPlatform(PlatformUserIdStr);

	if (bAuthStarted && !UserAuthRequestsInFlight.Contains(PlatformUserIdStr))
	{
		UserAuthRequestData MetaData;
		UserAuthRequestsInFlight.Add(PlatformUserIdStr, MetaData);
	}

	return bAuthStarted;
}

#if defined(OSS_PLAYFAB_WIN64)
bool FOnlineIdentityPlayFab::AuthenticateUserSteam(const FString& PlatformUserIdStr, FPFServiceConfigHandle ServiceConfigHandle)
{
	// Close any prior handle before creating a new one (handles re-auth scenarios)
	if (LocalUserHandle)
	{
		FPFLocalUserCloseHandle(LocalUserHandle);
		LocalUserHandle.Reset();
	}

	if (!FPFLocalUserCreateHandleWithSteamUser(ServiceConfigHandle, nullptr, LocalUserHandle))
	{
		UE_LOG_ONLINE(Error, TEXT("FOnlineIdentityPlayFab:FPFLocalUserCreateHandleWithSteamUser was unable to create PlayFab LocalUser"));
		return false;
	}

	return FPFLocalUserLoginAsync(
		LocalUserHandle,
		true,
		FOnPFAuthenticationLoginCompleteDelegate::CreateLambda([this, PlatformUserIdStr](const FPFAuthenticationLoginResult* lognResults, FPFEntityHandle* entityHandle, const FString& ErrorMessage, bool bWasSuccessful)
			{
				const FPFEntityHandle EntityHandle = entityHandle ? *entityHandle : nullptr;
				Auth_PFAuthRequestComplete(bWasSuccessful, PlatformUserIdStr, EntityHandle);
				UE_LOG(LogTemp, Display, TEXT("LoginWithSteam Complete"));
			})
	);
}

#endif // OSS_PLAYFAB_WIN64

#if defined(OSS_PLAYFAB_GDK_SUPPORT)
bool FOnlineIdentityPlayFab::AuthenticateUserGDK(const FString& PlatformUserIdStr, FPFServiceConfigHandle ServiceConfigHandle)
{
	int64 xuid = FCString::Atoi64(*PlatformUserIdStr);
	FGDKUserHandle XboxUser = IGDKRuntimeModule::Get().GetUserHandleByXUserId(xuid);

	// Close any prior handle before creating a new one (handles re-auth scenarios)
	if (LocalUserHandle)
	{
		FPFLocalUserCloseHandle(LocalUserHandle);
		LocalUserHandle.Reset();
	}

	if (!FPFLocalUserCreateHandleWithXboxUser(ServiceConfigHandle, XboxUser, nullptr, LocalUserHandle))
	{
		UE_LOG_ONLINE(Error, TEXT("FOnlineIdentityPlayFab:FPFLocalUserCreateHandleWithXboxUser was unable to create PlayFab LocalUser"));
		return false;
	}

	return FPFLocalUserLoginAsync(
		LocalUserHandle,
		true,
		FOnPFAuthenticationLoginCompleteDelegate::CreateLambda([this, PlatformUserIdStr](const FPFAuthenticationLoginResult* lognResults, FPFEntityHandle* entityHandle, const FString& ErrorMessage, bool bWasSuccessful)
			{
				const FPFEntityHandle EntityHandle = entityHandle ? *entityHandle : nullptr;
				Auth_PFAuthRequestComplete(bWasSuccessful, PlatformUserIdStr, EntityHandle);
				UE_LOG(LogTemp, Display, TEXT("LoginWithXbox Complete"));
			})
	);
}
#endif // OSS_PLAYFAB_GDK_SUPPORT

bool FOnlineIdentityPlayFab::AuthenticateServerWithSecretKey()
{
#if defined(OSS_PLAYFAB_PLAYSTATION) || defined(OSS_PLAYFAB_SWITCH)
	// Server auth with secret key not supported on PlayStation/Switch.
	UE_LOG_ONLINE(Error, TEXT("FOnlineIdentityPlayFab::AuthenticateServerWithSecretKey: Not supported on this platform"));
	return false;
#else // OSS_PLAYFAB_PLAYSTATION || OSS_PLAYFAB_SWITCH
	FPFServiceConfigHandle ServiceConfigHandle;

	FString TitleIdStr = OSSPlayFab->GetAppId();
	FString PlayFabEndpoint = TEXT("https://");
	PlayFabEndpoint.Append(TitleIdStr);
	PlayFabEndpoint.Append(TEXT(".playfabapi.com"));

	if (!FPFServiceConfigCreateHandle(PlayFabEndpoint, TitleIdStr, ServiceConfigHandle))
	{
		UE_LOG_ONLINE(Error, TEXT("FOnlineIdentityPlayFab::AuthenticateServerWithSecretKey: FPFServiceConfigCreateHandle failed"));
		return false;
	}

	// TODO: Replace config/env-var secret key retrieval with a secure key store (e.g. Azure Key Vault, MPS) to avoid embedding secrets in config files or environment variables.
	FString TitleSecretKey;
	if (!GConfig->GetString(TEXT("OnlineSubsystemPlayFab"), TEXT("TitleSecretKey"), TitleSecretKey, GEngineIni) || TitleSecretKey.IsEmpty())
	{
		// Fallback to environment variable for cases where embedding the key in config is undesirable
		TitleSecretKey = FPlatformMisc::GetEnvironmentVariable(TEXT("PF_TITLE_SECRET_KEY"));
	}
	if (TitleSecretKey.IsEmpty())
	{
		UE_LOG_ONLINE(Error, TEXT("FOnlineIdentityPlayFab::AuthenticateServerWithSecretKey: TitleSecretKey not found in [OnlineSubsystemPlayFab] config or PF_TITLE_SECRET_KEY environment variable"));
		return false;
	}

	// Build a unique server address hash as a postfix for the custom ID
	FString AddressPostfix;
	{
		FString HostAddr = TEXT("unknown");
		bool bCanBindAll = false;
		if (ISocketSubsystem* SocketSub = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM))
		{
			TSharedRef<FInternetAddr> LocalAddr = SocketSub->GetLocalHostAddr(*GLog, bCanBindAll);
			HostAddr = LocalAddr->ToString(false);
		}
		int32 ServerPort = 7777; // UE default
		FParse::Value(FCommandLine::Get(), TEXT("Port="), ServerPort);
		FString RawAddress = FString::Printf(TEXT("%s:%d"), *HostAddr, ServerPort);
		uint32 AddrHash = GetTypeHash(RawAddress);
		AddressPostfix = FString::Printf(TEXT("%08X"), AddrHash);
	}

	FString ServerCustomIdPrefix;
	FString ServerCustomId;
	if (GConfig->GetString(TEXT("OnlineSubsystemPlayFab"), TEXT("ServerCustomId"), ServerCustomIdPrefix, GEngineIni) && !ServerCustomIdPrefix.IsEmpty())
	{
		ServerCustomId = FString::Printf(TEXT("%s_%s"), *ServerCustomIdPrefix, *AddressPostfix);
	}
	else
	{
		ServerCustomId = FString::Printf(TEXT("PlayFabServer_%s_%s"), *OSSPlayFab->GetAppId(), *AddressPostfix);
	}
	// customId must be 32-100 characters; pad if needed
	while (ServerCustomId.Len() < 32)
	{
		ServerCustomId.Append(TEXT("_pad"));
	}
	if (ServerCustomId.Len() > 100)
	{
		ServerCustomId.LeftInline(100);
	}

	bServerAuthInFlight = true;

    FPFAuthenticationGetEntityRequest Request{};
    Request.customTagsCount = 0;
	
	UE_LOG(LogTemp, Display, TEXT("FOnlineIdentityPlayFab: Step 1 - Getting title entity with secret key..."));

	return FPFAuthenticationGetEntityWithSecretKeyAsync(
		ServiceConfigHandle,
		TitleSecretKey,
		Request,
		FOnGetEntityWithSecretKeyDelegate::CreateLambda([this, ServerCustomId](FPFEntityHandle* EntityHandle, bool bWasSuccessful)
			{
				if (!bWasSuccessful || !EntityHandle)
				{
					bServerAuthInFlight = false;
					UE_LOG(LogTemp, Error, TEXT("FOnlineIdentityPlayFab: Step 1 FAILED - GetEntityWithSecretKey returned failure"));
					return;
				}

				// Diagnostic: log the entity type returned
				SIZE_T* KeySizePtr = static_cast<SIZE_T*>(FMemory::Malloc(sizeof(SIZE_T)));
				*KeySizePtr = 0;
				TSharedPtr<SIZE_T> KeySize = MakeShareable(KeySizePtr, [](SIZE_T* P) { FMemory::Free(P); });
				HRESULT hr = FPFEntityGetEntityKeySize(*EntityHandle, KeySize);
				if (SUCCEEDED(hr))
				{
					TSharedPtr<void> KeyBuffer = MakeShareable(FMemory::Malloc(*KeySize.Get()), [](void* P) { FMemory::Free(P); });
					TSharedPtr<const FPFEntityKey> EntityKey = MakeShareable(new FPFEntityKey);
					hr = FPFEntityGetEntityKey(*EntityHandle, *KeySize.Get(), KeyBuffer, EntityKey, nullptr);
					if (SUCCEEDED(hr))
					{
						UE_LOG(LogTemp, Display, TEXT("FOnlineIdentityPlayFab: Step 1 SUCCESS - Entity type='%s', id='%s'"),
							*EntityKey->type, *EntityKey->id);
					}
				}

				// Step 2: Use the title entity to create a game_server entity
				UE_LOG(LogTemp, Display, TEXT("FOnlineIdentityPlayFab: Step 2 - AuthenticateGameServerWithCustomId (customId='%s')..."), *ServerCustomId);

				FPFAuthenticationAuthenticateCustomIdRequest GameServerRequest;
				// Use const_cast + placement to set the const FString member
				const_cast<FString&>(GameServerRequest.customId) = ServerCustomId;
				GameServerRequest.customTagsCount = 0;

				bool bStarted = FPFAuthenticationAuthenticateGameServerWithCustomIdAsync(
					*EntityHandle,
					GameServerRequest,
					FOnAuthenticateGameServerWithCustomIdDelegate::CreateLambda([this](FPFEntityHandle* GameServerEntityHandle, bool* bNewlyCreated, bool bGameServerSuccess)
						{
							bServerAuthInFlight = false;
							if (bGameServerSuccess && GameServerEntityHandle)
							{
								bServerAuthenticated = true;
								UE_LOG(LogTemp, Display, TEXT("FOnlineIdentityPlayFab: Step 2 SUCCESS - game_server entity created (newlyCreated=%s)"),
									bNewlyCreated ? (*bNewlyCreated ? TEXT("true") : TEXT("false")) : TEXT("null"));

								// Diagnostic: log game_server entity type
								SIZE_T* GsKeySizePtr = static_cast<SIZE_T*>(FMemory::Malloc(sizeof(SIZE_T)));
								*GsKeySizePtr = 0;
								TSharedPtr<SIZE_T> GsKeySize = MakeShareable(GsKeySizePtr, [](SIZE_T* P) { FMemory::Free(P); });
								HRESULT gsHr = FPFEntityGetEntityKeySize(*GameServerEntityHandle, GsKeySize);
								if (SUCCEEDED(gsHr))
								{
									TSharedPtr<void> GsKeyBuffer = MakeShareable(FMemory::Malloc(*GsKeySize.Get()), [](void* P) { FMemory::Free(P); });
									TSharedPtr<const FPFEntityKey> GsEntityKey = MakeShareable(new FPFEntityKey);
									gsHr = FPFEntityGetEntityKey(*GameServerEntityHandle, *GsKeySize.Get(), GsKeyBuffer, GsEntityKey, nullptr);
									if (SUCCEEDED(gsHr))
									{
										UE_LOG(LogTemp, Display, TEXT("FOnlineIdentityPlayFab: game_server entity type='%s', id='%s'"),
											*GsEntityKey->type, *GsEntityKey->id);
									}
								}

								// Step 3: Get entity token and register with Multiplayer subsystem for lobby APIs
								FPFEntityHandle CapturedHandle = *GameServerEntityHandle;
								FPFEntityGetEntityTokenAsync(
									*GameServerEntityHandle,
									FOnEntityGetEntityTokenDelegate::CreateLambda([this, CapturedHandle](bool bTokenSuccess, FPFEntityToken const* EntityToken)
										{
											if (bTokenSuccess && EntityToken && !EntityToken->token.IsEmpty())
											{
												// Extract entity key for PFMultiplayerSetEntityToken
												SIZE_T* KeySizePtr = static_cast<SIZE_T*>(FMemory::Malloc(sizeof(SIZE_T)));
												*KeySizePtr = 0;
												TSharedPtr<SIZE_T> KeySize = MakeShareable(KeySizePtr, [](SIZE_T* P) { FMemory::Free(P); });
												HRESULT hr = FPFEntityGetEntityKeySize(CapturedHandle, KeySize);
												if (SUCCEEDED(hr))
												{
													TSharedPtr<void> KeyBuffer = MakeShareable(FMemory::Malloc(*KeySize.Get()), [](void* P) { FMemory::Free(P); });
													TSharedPtr<const FPFEntityKey> EntityKey = MakeShareable(new FPFEntityKey);
													hr = FPFEntityGetEntityKey(CapturedHandle, *KeySize.Get(), KeyBuffer, EntityKey, nullptr);
													if (SUCCEEDED(hr))
													{
														std::string entityIdStr = TCHAR_TO_UTF8(*EntityKey->id);
														std::string entityTypeStr = TCHAR_TO_UTF8(*EntityKey->type);
														PFEntityKey RawEntityKey{ entityIdStr.c_str(), entityTypeStr.c_str() };
														std::string tokenStr = TCHAR_TO_UTF8(*EntityToken->token);
														HRESULT setHr = PFMultiplayerSetEntityToken(
															OSSPlayFab->GetMultiplayerHandle(),
															&RawEntityKey,
															tokenStr.c_str()
														);
														if (SUCCEEDED(setHr))
														{
															UE_LOG(LogTemp, Display, TEXT("FOnlineIdentityPlayFab: Step 3 SUCCESS - Entity token registered with Multiplayer subsystem"));
														}
														else
														{
															UE_LOG(LogTemp, Error, TEXT("FOnlineIdentityPlayFab: Step 3 FAILED - PFMultiplayerSetEntityToken error: 0x%08x"), setHr);
														}
													}
												}
											}
											else
											{
												UE_LOG(LogTemp, Warning, TEXT("FOnlineIdentityPlayFab: Step 3 - Could not get entity token (success=%s, token=%s)"),
													bTokenSuccess ? TEXT("true") : TEXT("false"),
													(EntityToken && !EntityToken->token.IsEmpty()) ? TEXT("present") : TEXT("empty"));
											}

											Auth_PFAuthRequestComplete(true, TEXT("DedicatedServer"), CapturedHandle);
											UE_LOG(LogTemp, Display, TEXT("FOnlineIdentityPlayFab: Server authentication complete"));
										})
								);
							}
							else
							{
								UE_LOG(LogTemp, Error, TEXT("FOnlineIdentityPlayFab: Step 2 FAILED - AuthenticateGameServerWithCustomId returned failure"));
							}
						})
				);

				if (!bStarted)
				{
					bServerAuthInFlight = false;
					UE_LOG(LogTemp, Error, TEXT("FOnlineIdentityPlayFab: Step 2 FAILED - Could not start AuthenticateGameServerWithCustomId"));
				}
			})
	);
#endif // !OSS_PLAYFAB_PLAYSTATION && !OSS_PLAYFAB_SWITCH
}

// Called after platform has appended its headers/body
bool FOnlineIdentityPlayFab::AuthenticateUserByPlatform(const FString& PlatformUserIdStr)
{
#if defined(OSS_PLAYFAB_WIN64)
	const FName NativePlatformSubsystem = GetNativePlatformSubsystemName();
	if (!IsNativePlatformAuthenticationSupported())
	{
		UE_LOG_ONLINE(Error, TEXT("[FOnlineIdentityPlayFab::AuthenticateUserByPlatform] Native platform subsystem '%s' is not supported. Win64 authentication requires Steam or GDK."), *NativePlatformSubsystem.ToString());
		return false;
	}
#endif // OSS_PLAYFAB_WIN64

	FPFServiceConfigHandle m_serviceConfigHandle;

	FString TitleIdStr = OSSPlayFab->GetAppId();
	std::string titleId(TCHAR_TO_UTF8(*TitleIdStr));

	FString PlayFabEndpoint = TEXT("https://");
	PlayFabEndpoint.Append(TitleIdStr);
	PlayFabEndpoint.Append(TEXT(".playfabapi.com"));

	if (!FPFServiceConfigCreateHandle(PlayFabEndpoint,
		TitleIdStr,
		m_serviceConfigHandle))
	{
		UE_LOG_ONLINE(Error, TEXT("[FOnlineIdentityPlayFab::FPFServiceConfigCreateHandle] failed"));
		return false;
	}

#ifdef OSS_PLAYFAB_SWITCH
	return AuthenticateUserSwitch(PlatformUserIdStr, m_serviceConfigHandle);
#elif defined(OSS_PLAYFAB_WIN64)
#if defined(OSS_PLAYFAB_GDK_SUPPORT)
	if (IsNativePlatformSubsystemGDK())
	{
		return AuthenticateUserGDK(PlatformUserIdStr, m_serviceConfigHandle);
	}

	return AuthenticateUserSteam(PlatformUserIdStr, m_serviceConfigHandle);
#else
	return AuthenticateUserSteam(PlatformUserIdStr, m_serviceConfigHandle);
#endif // OSS_PLAYFAB_GDK_SUPPORT
#elif defined(OSS_PLAYFAB_PLAYSTATION)
	return AuthenticateUserPlayStation(PlatformUserIdStr, m_serviceConfigHandle);
#elif defined(OSS_PLAYFAB_GDK)
	return AuthenticateUserGDK(PlatformUserIdStr, m_serviceConfigHandle);
#endif // OSS_PLAYFAB_SWITCH
}

void FOnlineIdentityPlayFab::GetPlatformUserIdCandidates(int32 LocalUserNum, TArray<FString>& OutPlatformUserIds) const
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		TSharedPtr<const FUniqueNetId> UserId = NativeIdentityInterface->GetUniquePlayerId(LocalUserNum);
		if (!UserId.IsValid())
		{
			return;
		}

		// Match both queue key forms used by auth flow.
		TSharedPtr<FUserOnlineAccount> UserAccount = NativeIdentityInterface->GetUserAccount(*UserId);
		FString UserAttributeIdStr;
		if (UserAccount.IsValid() && UserAccount->GetUserAttribute(USER_ATTR_ID, UserAttributeIdStr) && !UserAttributeIdStr.IsEmpty())
		{
			OutPlatformUserIds.AddUnique(UserAttributeIdStr);
		}

		const FString NetIdStr = UserId->ToString();
		if (!NetIdStr.IsEmpty())
		{
			OutPlatformUserIds.AddUnique(NetIdStr);
		}
	}
}

bool FOnlineIdentityPlayFab::IsPlayFabAuthenticated(const TArray<FString>& PlatformUserIdCandidates) const
{
	for (const FString& Candidate : PlatformUserIdCandidates)
	{
		if (ServerEntity.IsValid() && ServerEntity->GetPlatformUserId().Equals(Candidate, ESearchCase::IgnoreCase))
		{
			return true;
		}

		for (const TSharedPtr<FPlayFabUser>& LocalUser : LocalPlayFabUsers)
		{
			if (LocalUser.IsValid() && LocalUser->GetPlatformUserId().Equals(Candidate, ESearchCase::IgnoreCase))
			{
				return true;
			}
		}
	}

	return false;
}

int32 FOnlineIdentityPlayFab::ResolveLocalUserNumForPlatformUserId(const FString& UserPlatformIdStr)
{
	if (IsRunningDedicatedServer() && UserPlatformIdStr == TEXT("DedicatedServer"))
	{
		return 0;
	}

	// Delegate maps are keyed by native local user num.
	for (int32 i = 0; i < MAX_LOCAL_PLAYERS; ++i)
	{
		TArray<FString> PlatformUserIdCandidates;
		GetPlatformUserIdCandidates(i, PlatformUserIdCandidates);

		for (const FString& Candidate : PlatformUserIdCandidates)
		{
			if (Candidate.Equals(UserPlatformIdStr, ESearchCase::IgnoreCase))
			{
				return i;
			}
		}
	}

	// No fallback to insertion index; wrong index can resolve the wrong pending login.
	return INDEX_NONE;
}

void FOnlineIdentityPlayFab::ResolvePendingAutoLoginForPlatformUserId(const FString& UserPlatformIdStr)
{
	if (UserPlatformIdStr.IsEmpty())
	{
		return;
	}

	const int32 ResolvedUserNum = ResolveLocalUserNumForPlatformUserId(UserPlatformIdStr);
	if (ResolvedUserNum != INDEX_NONE)
	{
		ResolvePendingAutoLogin(ResolvedUserNum);
		return;
	}

	// Native mapping may already be gone; fall back to cached candidates.
	int32 PendingUserNumToResolve = INDEX_NONE;
	for (const TPair<int32, FPendingAutoLogin>& Pending : PendingAutoLoginHandles)
	{
		for (const FString& Candidate : Pending.Value.PlatformUserIdCandidates)
		{
			if (Candidate.Equals(UserPlatformIdStr, ESearchCase::IgnoreCase))
			{
				PendingUserNumToResolve = Pending.Key;
				break;
			}
		}

		if (PendingUserNumToResolve != INDEX_NONE)
		{
			break;
		}
	}

	if (PendingUserNumToResolve != INDEX_NONE)
	{
		ResolvePendingAutoLogin(PendingUserNumToResolve);
	}
}

void FOnlineIdentityPlayFab::ResolvePendingAutoLogin(int32 LocalUserNum)
{
	FDelegateHandle HandleToClear;
	if (const FPendingAutoLogin* Found = PendingAutoLoginHandles.Find(LocalUserNum))
	{
		HandleToClear = Found->Handle;
	}

	if (!HandleToClear.IsValid())
	{
		return;
	}

	PendingAutoLoginHandles.Remove(LocalUserNum);
	ClearOnAuthenticateUserCompleteDelegate_Handle(LocalUserNum, HandleToClear);

	UE_LOG_ONLINE_IDENTITY(Warning, TEXT("FOnlineIdentityPlayFab::ResolvePendingAutoLogin: PlayFab authentication ended without a completion event; completing native login for LocalUserNum=%d so the caller is not left waiting."), LocalUserNum);

	Login(LocalUserNum, FOnlineAccountCredentials());
}

void FOnlineIdentityPlayFab::ResolveAllPendingAutoLogins()
{
	TArray<int32> PendingUserNums;
	PendingAutoLoginHandles.GetKeys(PendingUserNums);

	for (int32 PendingUserNum : PendingUserNums)
	{
		ResolvePendingAutoLogin(PendingUserNum);
	}
}

void FOnlineIdentityPlayFab::ResolveTimedOutPendingAutoLogins()
{
	if (PendingAutoLoginHandles.Num() == 0)
	{
		return;
	}

	const double Now = FPlatformTime::Seconds();

	TArray<int32> TimedOutUserNums;
	for (const TPair<int32, FPendingAutoLogin>& Pending : PendingAutoLoginHandles)
	{
		if (Now >= Pending.Value.DeadlineSeconds)
		{
			TimedOutUserNums.Add(Pending.Key);
		}
	}

	for (int32 TimedOutUserNum : TimedOutUserNums)
	{
		UE_LOG_ONLINE_IDENTITY(Warning, TEXT("FOnlineIdentityPlayFab::ResolveTimedOutPendingAutoLogins: no PlayFab authentication result for LocalUserNum=%d after %.0fs; completing the native login so the caller can fall back to its own sign-in flow."), TimedOutUserNum, PendingAutoLoginTimeout);
		ResolvePendingAutoLogin(TimedOutUserNum);
	}
}

void FOnlineIdentityPlayFab::Auth_PFAuthRequestComplete(bool bSucceeded, const FString& UserPlatformIdStr, FPFEntityHandle handle)
{
	UE_LOG(LogTemp, Display, TEXT("Auth_PFAuthRequestComplete In"));

	// Callback can arrive off-thread; auth/delegate state must be updated on the game thread.
	if (!IsInGameThread())
	{
		TWeakPtr<FOnlineIdentityPlayFab, ESPMode::ThreadSafe> WeakThis = AsShared();
		AsyncTask(ENamedThreads::GameThread, [WeakThis, bSucceeded, UserPlatformIdStr, handle]()
		{
			TSharedPtr<FOnlineIdentityPlayFab, ESPMode::ThreadSafe> PinnedThis = WeakThis.Pin();
			if (PinnedThis.IsValid())
			{
				PinnedThis->Auth_PFAuthRequestComplete(bSucceeded, UserPlatformIdStr, handle);
			}
		});
		return;
	}

	if (bSucceeded)
	{
		int32 Index;
		TSharedPtr<FPlayFabUser> LocalUser = GetPartyLocalUserFromPlatformIdString(UserPlatformIdStr, &Index);
		if (LocalUser)
		{
			LocalUser->SetEntityHandle(handle);
			LocalUser->SetNewEntityTokenUpdateTime();

			const int32 ResolvedUserNum = ResolveLocalUserNumForPlatformUserId(UserPlatformIdStr);
			const int32 NotifyUserNum = ResolvedUserNum != INDEX_NONE ? ResolvedUserNum : Index;

			TriggerOnAuthenticateUserCompleteDelegates(NotifyUserNum, true, UserPlatformIdStr, TEXT(""));

			// Re-auth notification for listeners that track login-status events.
			TSharedPtr<const FUniqueNetId> UserId = GetUniquePlayerId(NotifyUserNum);
			if (UserId.IsValid())
			{
				bFiringReAuthLoginStatusChanged = true;
				TriggerOnLoginStatusChangedDelegates(NotifyUserNum, ELoginStatus::LoggedIn, ELoginStatus::LoggedIn, *UserId);
				bFiringReAuthLoginStatusChanged = false;
			}
			UE_LOG(LogTemp, Display, TEXT("TriggerOnAuthenticateUserCompleteDelegates true"));
		}
		else
		{
			CreateLocalUser(UserPlatformIdStr, handle);
		}

		TimeSinceLastAuth = 0.0f;
		// Successful auth clears the backoff state for this user.
		AuthFailureCountsByUser.Remove(UserPlatformIdStr);
		CurrentAuthCoolDownTime = AuthCoolDownTime;
		UsersToAuth.Remove(UserPlatformIdStr);
	}
	else
	{
		const int32 FailureCountForUser = RecordAuthenticationFailure(UserPlatformIdStr);

		if (FailureCountForUser >= MaxAuthFailuresBeforeGivingUp)
		{
			UE_LOG_ONLINE(Warning, TEXT("FOnlineIdentityPlayFab::Auth_PFAuthRequestComplete: authentication failed %d times for user %s; pausing until explicit sign-in or resume"), FailureCountForUser, *UserPlatformIdStr);
		}
		else
		{
			UE_LOG_ONLINE(Warning, TEXT("FOnlineIdentityPlayFab::Auth_PFAuthRequestComplete: authentication failed for user %s (attempt %d); retrying in %.1fs"), *UserPlatformIdStr, FailureCountForUser, CurrentAuthCoolDownTime);
		}

		// Broadcast failures per attempt so deferred AutoLogin callers do not hang.
		UserAuthRequestsInFlight.Remove(UserPlatformIdStr);

		const int32 FailedUserNum = ResolveLocalUserNumForPlatformUserId(UserPlatformIdStr);
		if (FailedUserNum != INDEX_NONE)
		{
			TriggerOnAuthenticateUserCompleteDelegates(FailedUserNum, false, UserPlatformIdStr, TEXT("PlayFab authentication failed"));
		}
		else
		{
			UE_LOG_ONLINE(Warning, TEXT("FOnlineIdentityPlayFab::Auth_PFAuthRequestComplete: could not resolve a local user num for '%s'; resolving matching deferred AutoLogin if present"), *UserPlatformIdStr);
			ResolvePendingAutoLoginForPlatformUserId(UserPlatformIdStr);
		}
	}

	// Remove the in flight data
	UserAuthRequestsInFlight.Remove(UserPlatformIdStr);
}

void FOnlineIdentityPlayFab::CreateLocalUser(const FString& UserPlatformIdStr, const FPFEntityHandle EntityHandle)
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::CreateLocalUser"));
	UE_LOG(LogTemp, Display, TEXT("FOnlineIdentityPlayFab::CreateLocalUser"));

	auto ResolveDeferredAutoLoginOnFailure = [this, &UserPlatformIdStr]()
	{
		ResolvePendingAutoLoginForPlatformUserId(UserPlatformIdStr);
	};

	PartyLocalUser* NewPartyLocalUser = nullptr;
	PartyError Err;

	// Create a local user object
	Err = PartyManager::GetSingleton().CreateLocalUser(
		EntityHandle.Get(),				// User id
		&NewPartyLocalUser				// OUT local user object
	);

	if (PARTY_FAILED(Err))
	{
		UE_LOG_ONLINE(Warning, TEXT("FOnlineSubsystemPlayFab PartyManager::CreateLocalUser failed: %s"), *GetPartyErrorMessage(Err));
		UE_LOG(LogTemp, Display, TEXT("FOnlineIdentityPlayFab::CreateLocalUser failed"));
		ResolveDeferredAutoLoginOnFailure();
		return;
	}

	// To make FPlayFabUser we need EntityKey for future mapping
	SIZE_T* bufferSizePtr = static_cast<SIZE_T*>(FMemory::Malloc(sizeof(SIZE_T)));
	*bufferSizePtr = 0;
	TSharedPtr<SIZE_T> bufferSize = MakeShareable(bufferSizePtr, [](SIZE_T* P) { FMemory::Free(P); });
	HRESULT hr = FPFEntityGetEntityKeySize(EntityHandle, bufferSize);
	if (FAILED(hr))
	{
		UE_LOG_ONLINE(Warning, TEXT("FOnlineSubsystemPlayFab::CreateLocalUser FPFEntityGetEntityKeySize failed: 0x%x"), hr);
		ResolveDeferredAutoLoginOnFailure();
		return;
	}

	TSharedPtr<void> entityKeyBuffer = MakeShareable(FMemory::Malloc(*bufferSize.Get()), [](void* P) { FMemory::Free(P); });
	TSharedPtr<const FPFEntityKey> EntityKeyptr = MakeShareable(new FPFEntityKey);

	hr = FPFEntityGetEntityKey(EntityHandle, *bufferSize.Get(), entityKeyBuffer, EntityKeyptr, nullptr);
	if (FAILED(hr))
	{
		UE_LOG_ONLINE(Warning, TEXT("FOnlineSubsystemPlayFab::CreateLocalUser FPFEntityGetEntityKey failed: 0x%x"), hr);
		ResolveDeferredAutoLoginOnFailure();
		return;
	}

	TSharedPtr<FPlayFabUser> NewLocalUser = MakeShared<FPlayFabUser>(UserPlatformIdStr, EntityHandle, EntityKeyptr, NewPartyLocalUser);
	NewLocalUser->SetNewEntityTokenUpdateTime();

	// Store server entity separately from player entities
	if (IsRunningDedicatedServer() && UserPlatformIdStr == TEXT("DedicatedServer"))
	{
		ServerEntity = NewLocalUser;
		UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::CreateLocalUser: Stored server entity (type=%s, id=%s)"), *EntityKeyptr->type, *EntityKeyptr->id);
	}
	else
	{
		LocalPlayFabUsers.Add(NewLocalUser);
	}

	int32 LocalUserNum = ResolveLocalUserNumForPlatformUserId(UserPlatformIdStr);
	if (LocalUserNum == INDEX_NONE)
	{
		LocalUserNum = IsRunningDedicatedServer() && UserPlatformIdStr == TEXT("DedicatedServer") ? 0 : LocalPlayFabUsers.Num() - 1;
	}

	TriggerOnAuthenticateUserCompleteDelegates(LocalUserNum, true, UserPlatformIdStr, TEXT(""));
	UE_LOG(LogTemp, Display, TEXT("TriggerOnAuthenticateUserCompleteDelegates:true"));

	if (!(IsRunningDedicatedServer() && UserPlatformIdStr == TEXT("DedicatedServer")))
	{
		TSharedPtr<const FUniqueNetId> UserId = GetUniquePlayerId(LocalUserNum);
		if (UserId.IsValid())
		{
			bFiringReAuthLoginStatusChanged = true;
			TriggerOnLoginStatusChangedDelegates(LocalUserNum, ELoginStatus::NotLoggedIn, ELoginStatus::LoggedIn, *UserId);
			bFiringReAuthLoginStatusChanged = false;
		}
	}

	// Listening to invite is best effort TODO
	OSSPlayFab->GetPlayFabLobbyInterface()->RegisterForInvites_PlayFabMultiplayer(EntityHandle.Get());
}

void FOnlineIdentityPlayFab::GetLocalUserXTokenAsync(const FString& PlatformUserIdStr, TFunction<void(bool, FString)> OnComplete)
{
#if defined(OSS_PLAYFAB_GDK_SUPPORT)
	if (!IsNativePlatformSubsystemGDK() || IsRunningDedicatedServer())
	{
		// Always deliver the callback on the game thread, matching the success path below.
		AsyncTask(ENamedThreads::GameThread, [OnComplete = MoveTemp(OnComplete)]() mutable
		{
			OnComplete(false, FString());
		});
		return;
	}

	int64 Xuid = FCString::Atoi64(*PlatformUserIdStr);
	FGDKUserHandle XboxUser = IGDKRuntimeModule::Get().GetUserHandleByXUserId(Xuid);
	if (!XboxUser)
	{
		UE_LOG_ONLINE_IDENTITY(Warning, TEXT("FOnlineIdentityPlayFab::GetLocalUserXTokenAsync: could not get GDK user handle for XUID %s"), *PlatformUserIdStr);
		// Always deliver the callback on the game thread, matching the success path below.
		AsyncTask(ENamedThreads::GameThread, [OnComplete = MoveTemp(OnComplete)]() mutable
		{
			OnComplete(false, FString());
		});
		return;
	}

	// The user callback is forwarded to the C-style XAsync callback via the heap-allocated context.
	TFunction<void(bool, FString)>* CallbackPtr = new TFunction<void(bool, FString)>(MoveTemp(OnComplete));

	XAsyncBlock* AsyncBlock = new XAsyncBlock{};
	AsyncBlock->context = CallbackPtr;
	AsyncBlock->callback = [](XAsyncBlock* Async)
	{
		TUniquePtr<XAsyncBlock> AsyncBlockPtr{ Async };
		TUniquePtr<TFunction<void(bool, FString)>> Callback{ static_cast<TFunction<void(bool, FString)>*>(Async->context) };

		bool bSuccess = false;
		FString XToken;
		size_t BufferSize = 0;
		HRESULT Hr = XUserGetTokenAndSignatureResultSize(Async, &BufferSize);
		if (SUCCEEDED(Hr) && BufferSize > 0)
		{
			std::vector<uint8_t> Buffer(BufferSize);
			XUserGetTokenAndSignatureData* Data = nullptr;
			Hr = XUserGetTokenAndSignatureResult(Async, Buffer.size(), Buffer.data(), &Data, nullptr);
			if (SUCCEEDED(Hr) && Data && Data->token)
			{
				XToken = FString(UTF8_TO_TCHAR(Data->token));
				bSuccess = true;
			}
			else
			{
				UE_LOG_ONLINE_IDENTITY(Warning, TEXT("FOnlineIdentityPlayFab::GetLocalUserXTokenAsync: XUserGetTokenAndSignatureResult failed: 0x%08x"), Hr);
			}
		}
		else
		{
			UE_LOG_ONLINE_IDENTITY(Warning, TEXT("FOnlineIdentityPlayFab::GetLocalUserXTokenAsync: XUserGetTokenAndSignatureResultSize failed: 0x%08x"), Hr);
		}

		// Marshal back to the game thread before invoking the caller, so that any PFMultiplayer
		// operation issued from the callback runs on the game thread.
		TFunction<void(bool, FString)> CallbackCopy = MoveTemp(*Callback);
		AsyncTask(ENamedThreads::GameThread, [CallbackCopy = MoveTemp(CallbackCopy), bSuccess, XToken = MoveTemp(XToken)]() mutable
		{
			CallbackCopy(bSuccess, MoveTemp(XToken));
		});
	};

	HRESULT Hr = XUserGetTokenAndSignatureAsync(
		XboxUser,
		XUserGetTokenAndSignatureOptions::None,
		"GET",
		"https://playfabapi.com/",
		0, nullptr,    // no headers
		0, nullptr,    // no body
		AsyncBlock
	);
	if (FAILED(Hr))
	{
		UE_LOG_ONLINE_IDENTITY(Warning, TEXT("FOnlineIdentityPlayFab::GetLocalUserXTokenAsync: XUserGetTokenAndSignatureAsync failed: 0x%08x"), Hr);
		TFunction<void(bool, FString)> Callback = MoveTemp(*CallbackPtr);
		delete CallbackPtr;
		delete AsyncBlock;
		// Always deliver the callback on the game thread, matching the success path above.
		AsyncTask(ENamedThreads::GameThread, [Callback = MoveTemp(Callback)]() mutable
		{
			Callback(false, FString());
		});
	}
#else // OSS_PLAYFAB_GDK_SUPPORT
	// No Xbox Live token exists outside of GDK platforms. Deliver on the game thread for a
	// consistent callback contract across platforms and failure modes.
	AsyncTask(ENamedThreads::GameThread, [OnComplete = MoveTemp(OnComplete)]() mutable
	{
		OnComplete(false, FString());
	});
#endif // OSS_PLAYFAB_GDK_SUPPORT
}

void FOnlineIdentityPlayFab::RemoveLocalUser(const FString& PlatformUserIdStr)
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::RemoveLocalUser"));

	if (PlatformUserIdStr.IsEmpty() == false)
	{
		// Resolve only this user's deferred AutoLogin.
		ResolvePendingAutoLoginForPlatformUserId(PlatformUserIdStr);

		UserAuthRequestsInFlight.Remove(PlatformUserIdStr);
		UsersToAuth.Remove(PlatformUserIdStr);
		AuthFailureCountsByUser.Remove(PlatformUserIdStr);

		// Check if this is the server entity
		if (ServerEntity.IsValid() && ServerEntity->GetPlatformUserId().Compare(PlatformUserIdStr, ESearchCase::IgnoreCase) == 0)
		{
			PartyError Err = PartyManager::GetSingleton().DestroyLocalUser(ServerEntity->GetPartyLocalUser(), nullptr);
			if (PARTY_FAILED(Err))
			{
				UE_LOG_ONLINE(Warning, TEXT("FOnlineSubsystemPlayFab::DestroyLocalUser (server) failed: %s"), *GetPartyErrorMessage(Err));
			}
			OSSPlayFab->GetPlayFabLobbyInterface()->UnregisterForInvites_PlayFabMultiplayer(ServerEntity->GetEntityHandle().Get());
			ServerEntity.Reset();
			bServerAuthenticated = false;
			return;
		}

		for (int32 i = 0; i < LocalPlayFabUsers.Num(); ++i)
		{
			TSharedPtr<FPlayFabUser> LocalUser = LocalPlayFabUsers[i];
			if (LocalUser->GetPlatformUserId().Compare(PlatformUserIdStr, ESearchCase::IgnoreCase) == 0)
			{
				PartyError Err = PartyManager::GetSingleton().DestroyLocalUser(LocalUser->GetPartyLocalUser(), nullptr);
				if (PARTY_FAILED(Err))
				{
					UE_LOG_ONLINE(Warning, TEXT("FOnlineSubsystemPlayFab::DestroyLocalUser failed: %s"), *GetPartyErrorMessage(Err));
				}
				else
				{
					LocalPlayFabUsers.Remove(LocalUser);
				}

				// Stop Listening to invite is best effort
				OSSPlayFab->GetPlayFabLobbyInterface()->UnregisterForInvites_PlayFabMultiplayer(LocalUser->GetEntityHandle().Get());

				break;
			}
		}
	}
}

TSharedPtr<FPlayFabUser> FOnlineIdentityPlayFab::GetPartyLocalUserFromPlatformId(const FUniqueNetId& PlatformNetId)
{
	return GetPartyLocalUserFromPlatformIdString(PlatformNetId.ToString());
}

TSharedPtr<FPlayFabUser> FOnlineIdentityPlayFab::GetPartyLocalUserFromPlatformIdString(const FString& PlatformNetIdStr, int32* Index)
{
	int32 UserIndex = 0;
	if (!PlatformNetIdStr.IsEmpty())
	{
		// Check server entity
		if (ServerEntity.IsValid() && ServerEntity->GetPlatformUserId().Compare(PlatformNetIdStr, ESearchCase::IgnoreCase) == 0)
		{
			if (Index)
			{
				*Index = 0;
			}
			return ServerEntity;
		}

		for (TSharedPtr<FPlayFabUser> LocalUser : LocalPlayFabUsers)
		{
			if (LocalUser->GetPlatformUserId().Compare(PlatformNetIdStr, ESearchCase::IgnoreCase) == 0)
			{
				if (Index)
				{
					*Index = UserIndex;
				}
				return LocalUser;
			}
			++UserIndex;
		}
	}

	if (Index)
	{
		*Index = INDEX_NONE;
	}

	return nullptr;
}

TSharedPtr<FPlayFabUser> FOnlineIdentityPlayFab::GetPartyLocalUserFromEntityIdString(const FString& EntityIdString)
{
	if (EntityIdString.IsEmpty() == false)
	{
		// Check server entity
		if (ServerEntity.IsValid() && ServerEntity->GetEntityId().Compare(EntityIdString, ESearchCase::IgnoreCase) == 0)
		{
			return ServerEntity;
		}

		for (TSharedPtr<FPlayFabUser> LocalUser : LocalPlayFabUsers)
		{
			if (LocalUser->GetEntityId().Compare(EntityIdString, ESearchCase::IgnoreCase) == 0)
			{
				return LocalUser;
			}
		}
	}

	return nullptr;
}

bool FOnlineIdentityPlayFab::IsUserLocal(const PFEntityKey& UserEntityKey)
{
	// Check server entity first
	if (ServerEntity.IsValid())
	{
		const PFEntityKey ServerKey = ServerEntity->GetEntityKey();
		if (FCString::Strcmp(UTF8_TO_TCHAR(ServerKey.id), UTF8_TO_TCHAR(UserEntityKey.id)) == 0 &&
			FCString::Strcmp(UTF8_TO_TCHAR(ServerKey.type), UTF8_TO_TCHAR(UserEntityKey.type)) == 0)
		{
			return true;
		}
	}

	for (TSharedPtr<FPlayFabUser> LocalUser : LocalPlayFabUsers)
	{
		if ((FCString::Strcmp(UTF8_TO_TCHAR(LocalUser->GetEntityKey().id), UTF8_TO_TCHAR(UserEntityKey.id)) == 0) && 
			(FCString::Strcmp(UTF8_TO_TCHAR(LocalUser->GetEntityKey().type), UTF8_TO_TCHAR(UserEntityKey.type)) == 0))
		{
			return true;
		}
	}
	return false;
}

const TArray<PFEntityKey> FOnlineIdentityPlayFab::GetLocalUserEntityKeys() const
{
	TArray<PFEntityKey> EntityKeys;

	for (TSharedPtr<FPlayFabUser> LocalUser : LocalPlayFabUsers)
	{
		if (LocalUser.IsValid())
		{
			EntityKeys.Emplace(LocalUser->GetEntityKey());
		}
	}

	return EntityKeys;
}

PFEntityHandle FOnlineIdentityPlayFab::GetLocalUserEntityHandleFromEntityKey(const PFEntityKey* EntityKey)
{
	PFEntityHandle EntityHandle = nullptr;

	if (EntityKey != nullptr)
	{
		// Check server entity first
		if (ServerEntity.IsValid())
		{
			const PFEntityKey ServerKey = ServerEntity->GetEntityKey();
			if (FCStringAnsi::Strcmp(ServerKey.id, EntityKey->id) == 0 &&
				FCStringAnsi::Strcmp(ServerKey.type, EntityKey->type) == 0)
			{
				return ServerEntity->GetEntityHandle().Get();
			}
		}

		for (const TSharedPtr<FPlayFabUser>& LocalUser : LocalPlayFabUsers)
		{
			if (!LocalUser.IsValid())
			{
				continue;
			}

			const PFEntityKey UserKey = LocalUser->GetEntityKey();
			if (FCStringAnsi::Strcmp(UserKey.id, EntityKey->id) == 0 &&
				FCStringAnsi::Strcmp(UserKey.type, EntityKey->type) == 0)
			{
				EntityHandle = LocalUser->GetEntityHandle().Get();
			}
		}
	}

    return EntityHandle;
}

TSharedPtr<FPlayFabUser> FOnlineIdentityPlayFab::GetPartyLocalUserFromEntityHandle(const PFEntityHandle EntityHandle)
{
	if (EntityHandle != nullptr)
	{
		// Check server entity
		if (ServerEntity.IsValid() && ServerEntity->GetEntityHandle().Get() == EntityHandle)
		{
			return ServerEntity;
		}

		for (const TSharedPtr<FPlayFabUser>& LocalUser : LocalPlayFabUsers)
		{
			if (!LocalUser.IsValid())
			{
				continue;
			}

			const PFEntityHandle UserEntityHandle = LocalUser->GetEntityHandle().Get();
			if (UserEntityHandle == EntityHandle)
			{
				return LocalUser;
			}
		}
	}

	return nullptr;
}

FDelegateHandle FOnlineIdentityPlayFab::AddOnLoginChangedDelegate_Handle(const FOnLoginChangedDelegate& Delegate)
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->AddOnLoginChangedDelegate_Handle(Delegate);
	}

	return FDelegateHandle();
}

void FOnlineIdentityPlayFab::ClearOnLoginChangedDelegate_Handle(FDelegateHandle& Handle)
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->ClearOnLoginChangedDelegate_Handle(Handle);
	}
}

void FOnlineIdentityPlayFab::TriggerOnLoginChangedDelegates(int32 LocalUserNum)
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->TriggerOnLoginChangedDelegates(LocalUserNum);
	}
}

FDelegateHandle FOnlineIdentityPlayFab::AddOnLoginStatusChangedDelegate_Handle(int32 LocalUserNum, const FOnLoginStatusChangedDelegate& Delegate)
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->AddOnLoginStatusChangedDelegate_Handle(LocalUserNum, Delegate);
	}

	return FDelegateHandle();
}

void FOnlineIdentityPlayFab::ClearOnLoginStatusChangedDelegate_Handle(int32 LocalUserNum, FDelegateHandle& Handle)
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->ClearOnLoginStatusChangedDelegate_Handle(LocalUserNum, Handle);
	}
}

void FOnlineIdentityPlayFab::TriggerOnLoginStatusChangedDelegates(int32 LocalUserNum, ELoginStatus::Type OldStatus, ELoginStatus::Type NewStatus, const FUniqueNetId& NewId)
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->TriggerOnLoginStatusChangedDelegates(LocalUserNum, OldStatus, NewStatus, NewId);
	}
}

FDelegateHandle FOnlineIdentityPlayFab::AddOnControllerPairingChangedDelegate_Handle(const FOnControllerPairingChangedDelegate& Delegate)
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->AddOnControllerPairingChangedDelegate_Handle(Delegate);
	}

	return FDelegateHandle();
}

void FOnlineIdentityPlayFab::ClearOnControllerPairingChangedDelegate_Handle(FDelegateHandle& Handle)
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->ClearOnControllerPairingChangedDelegate_Handle(Handle);
	}
}

void FOnlineIdentityPlayFab::TriggerOnControllerPairingChangedDelegates(int LocalUserNum, FControllerPairingChangedUserInfo PreviousUser, FControllerPairingChangedUserInfo NewUser)
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->TriggerOnControllerPairingChangedDelegates(LocalUserNum, PreviousUser, NewUser);
	}
}

FDelegateHandle FOnlineIdentityPlayFab::AddOnLoginCompleteDelegate_Handle(int32 LocalUserNum, const FOnLoginCompleteDelegate& Delegate)
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->AddOnLoginCompleteDelegate_Handle(LocalUserNum, Delegate);
	}

	return FDelegateHandle();
}

void FOnlineIdentityPlayFab::ClearOnLoginCompleteDelegate_Handle(int32 LocalUserNum, FDelegateHandle& Handle)
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->ClearOnLoginCompleteDelegate_Handle(LocalUserNum, Handle);
	}
}

void FOnlineIdentityPlayFab::TriggerOnLoginCompleteDelegates(int32 LocalUserNum, bool bWasSuccessful, const FUniqueNetId& UserId, const FString& Error)
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->TriggerOnLoginCompleteDelegates(LocalUserNum, bWasSuccessful, UserId, Error);
	}
}

FDelegateHandle FOnlineIdentityPlayFab::AddOnLogoutCompleteDelegate_Handle(int32 LocalUserNum, const FOnLogoutCompleteDelegate& Delegate)
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->AddOnLogoutCompleteDelegate_Handle(LocalUserNum, Delegate);
	}

	return FDelegateHandle();
}

void FOnlineIdentityPlayFab::ClearOnLogoutCompleteDelegate_Handle(int32 LocalUserNum, FDelegateHandle& Handle)
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->ClearOnLogoutCompleteDelegate_Handle(LocalUserNum, Handle);
	}
}

void FOnlineIdentityPlayFab::TriggerOnLogoutCompleteDelegates(int32 LocalUserNum, bool bWasSuccessful)
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->TriggerOnLogoutCompleteDelegates(LocalUserNum, bWasSuccessful);
	}
}

FDelegateHandle FOnlineIdentityPlayFab::AddOnLoginFlowLogoutDelegate_Handle(const FOnLoginFlowLogoutDelegate& Delegate)
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->AddOnLoginFlowLogoutDelegate_Handle(Delegate);
	}

	return FDelegateHandle();
}

void FOnlineIdentityPlayFab::ClearOnLoginFlowLogoutDelegate_Handle(FDelegateHandle& Handle)
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->ClearOnLoginFlowLogoutDelegate_Handle(Handle);
	}
}

void FOnlineIdentityPlayFab::TriggerOnLoginFlowLogoutDelegates(const TArray<FString>& LoginDomains)
{
	OSS_PLAYFAB_GET_NATIVE_IDENTITY_INTERFACE
	{
		return NativeIdentityInterface->TriggerOnLoginFlowLogoutDelegates(LoginDomains);
	}
}

PartyLocalUser* FOnlineIdentityPlayFab::GetFirstPartyLocalUser()
{
	if (LocalPlayFabUsers.Num() > 0)
	{
		return LocalPlayFabUsers[0]->GetPartyLocalUser();
	}

	return nullptr;
}

void FPlayFabUser::UpdateEntityToken(const FString& NewEntityToken)
{
	UE_LOG_ONLINE_IDENTITY(Verbose, TEXT("FOnlineIdentityPlayFab::UpdateEntityToken"));

	if (NewEntityToken.IsEmpty() == false)
	{
		if (LocalUser)
		{
			PartyError Err = LocalUser->UpdateEntityToken(TCHAR_TO_UTF8(*NewEntityToken));
			if (PARTY_FAILED(Err))
			{
				UE_LOG_ONLINE(Warning, TEXT("FPlayFabPartyUser::UpdateEntityToken failed: %s"), *GetPartyErrorMessage(Err));
			}
			else
			{
				EntityToken = NewEntityToken;
				SetNewEntityTokenUpdateTime();
			}
		}
	}
}

void FPlayFabUser::SetNewEntityTokenUpdateTime()
{
	EntityTokenUpdateTime = FDateTime::Now() + FTimespan::FromHours(12.0f);
}