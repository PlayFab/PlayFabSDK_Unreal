//--------------------------------------------------------------------------------------
// Copyright (C) Microsoft Corporation. All rights reserved.
//--------------------------------------------------------------------------------------

#pragma once

#include "Interfaces/OnlineSessionInterface.h"
#include "Interfaces/IHttpRequest.h"
#include "OnlineDelegateMacros.h"
#include "OnlineSubsystemPlayFabPackage.h"
#include "OnlineSubsystemPlayFabTypes.h"
#include "OnlineSubsystemPlayFabPrivate.h"
#include "PlayFabSearchKeyAllocator.h"
#include "PlayFabLobbyCompletion.h"

class FPlayFabUser;
DECLARE_MULTICAST_DELEGATE_TwoParams(FOnLobbyCreatedAndJoinCompleted, bool, FName);
typedef FOnLobbyCreatedAndJoinCompleted::FDelegate FOnLobbyCreatedAndJoinCompletedDelegate;

DECLARE_MULTICAST_DELEGATE_TwoParams(FOnJoinLobbyCompleted, FName, EOnJoinSessionCompleteResult::Type JoinSessionResult);
typedef FOnJoinLobbyCompleted::FDelegate FOnJoinLobbyCompletedDelegate;

DECLARE_MULTICAST_DELEGATE_TwoParams(FOnJoinArrangedLobbyCompleted, FName, bool);
typedef FOnJoinArrangedLobbyCompleted::FDelegate FOnJoinArrangedLobbyCompletedDelegate;

DECLARE_MULTICAST_DELEGATE_TwoParams(FOnUpdateLobbyCompleted, FName, bool);
typedef FOnUpdateLobbyCompleted::FDelegate FOnUpdateLobbyCompletedDelegate;

DECLARE_MULTICAST_DELEGATE_TwoParams(FOnLobbyUpdate, FName, const PFLobbyUpdatedStateChange&);
typedef FOnLobbyUpdate::FDelegate FOnLobbyUpdateDelegate;

DECLARE_MULTICAST_DELEGATE_TwoParams(FOnLobbyMemberAdded, FName, const PFLobbyMemberAddedStateChange&);
typedef FOnLobbyMemberAdded::FDelegate FOnLobbyMemberAddedDelegate;

DECLARE_MULTICAST_DELEGATE_TwoParams(FOnLobbyMemberRemoved, FName, const PFLobbyMemberRemovedStateChange&);
typedef FOnLobbyMemberRemoved::FDelegate FOnLobbyMemberRemovedDelegate;

DECLARE_MULTICAST_DELEGATE_TwoParams(FOnLeaveLobbyCompleted, FName, bool);
typedef FOnLeaveLobbyCompleted::FDelegate FOnLeaveLobbyCompletedDelegate;

DECLARE_MULTICAST_DELEGATE_ThreeParams(FOnFindLobbiesCompleted, int32, bool, TSharedPtr<FOnlineSessionSearch>);
typedef FOnFindLobbiesCompleted::FDelegate FOnFindLobbiesCompletedDelegate;

DECLARE_MULTICAST_DELEGATE_OneParam(FOnInvitationReceived, const PFLobbyInviteReceivedStateChange&);
typedef FOnInvitationReceived::FDelegate FOnInvitationReceivedDelegate;

DECLARE_MULTICAST_DELEGATE_OneParam(FOnLobbyDisconnected, FName);
typedef FOnLobbyDisconnected::FDelegate FOnLobbyDisconnectedDelegate;

class FPlayFabLobby
{
PACKAGE_SCOPE:
	class FOnlineSubsystemPlayFab* OSSPlayFab = nullptr;
public:
	FPlayFabLobby(FOnlineSubsystemPlayFab* InOSSPlayFab);
	virtual ~FPlayFabLobby() = default;

	bool CreatePlayFabLobby(const FUniqueNetId& HostingPlayerId, FName SessionName, const FOnlineSessionSettings& NewSessionSettings);
	bool CreateLobbyWithUser(const FUniqueNetId& HostingPlayerId, FName SessionName, const FOnlineSessionSettings& NewSessionSettings);
	bool CreateServerLobby(const FUniqueNetId& HostingPlayerId, FName SessionName, const FOnlineSessionSettings& NewSessionSettings);
	bool JoinLobby(const FUniqueNetId& UserId, FName SessionName, const FOnlineSessionSearchResult& DesiredSession);
	bool JoinLobbyWithUser(const FUniqueNetId& HostingPlayerId, FName SessionName, const FOnlineSessionSettings& SessionSettings);
	bool JoinArrangedLobby(FName SessionName, const FOnlineMatchmakingTicketInfoPtr MatchTicket);
	bool UpdateLobby(FName SessionName, const FOnlineSessionSettings& SessionSettings, FOnUpdateLobbyCompletedDelegate CompletionDelegate = {});
	bool AddLocalPlayer(const FUniqueNetId& PlayerId, FName SessionName, const FOnRegisterLocalPlayerCompleteDelegate& Delegate);
	bool LeaveLobby(const FUniqueNetId& PlayerId, FName SessionName, const FOnDestroySessionCompleteDelegate& CompletionDelegate, const FOnUnregisterLocalPlayerCompleteDelegate& UnregisterLocalPlayerCompleteDelegate, bool bDestroyingSession);
	bool CleanupFailedCreateLobby(FName SessionName);
    void AbandonLobbyJoins(const TSharedPtr<FPlayFabSessionState>& SessionState);
	bool FindLobbies(const FUniqueNetId& UserId, TSharedPtr<FOnlineSessionSearch> SearchSettings);
	bool FindFriendLobbies(const FUniqueNetId& UserId);
	const FDynamicSearchKeyAllocator::FSettingKeyType* FindSearchKey(const FString& SearchKey) const;

	void RegisterForInvites_PlayFabMultiplayer(const PFEntityHandle ListenerEntityHandle);
	void UnregisterForInvites_PlayFabMultiplayer(const PFEntityHandle ListenerEntityHandle);

	void DoWork();

	void HandleCreateAndJoinLobbyCompleted(const PFLobbyCreateAndJoinLobbyCompletedStateChange& StateChange);
	void HandleCreateAndClaimServerLobbyCompleted(const PFLobbyCreateAndClaimServerLobbyCompletedStateChange& StateChange);
	void HandleJoinLobbyCompleted(const PFLobbyJoinLobbyCompletedStateChange& StateChange);
	void HandleJoinArrangedLobbyCompleted(const PFLobbyJoinArrangedLobbyCompletedStateChange& StateChange);
	void HandleLobbyUpdate(const PFLobbyUpdatedStateChange& StateChange);
	void HandleOnMemberAdded(const PFLobbyMemberAddedStateChange& StateChange);
	void HandleOnAddMemberCompleted(const PFLobbyAddMemberCompletedStateChange& StateChange);
	void HandleOnMemberRemoved(const PFLobbyMemberRemovedStateChange& StateChange);
	void HandleLeaveLobbyCompleted(const PFLobbyLeaveLobbyCompletedStateChange& StateChange);
	void HandleServerDeleteLobbyCompleted(const PFLobbyServerDeleteLobbyCompletedStateChange& StateChange);
	void HandleFindLobbiesCompleted(const PFLobbyFindLobbiesCompletedStateChange& StateChange);
	void HandleSendInviteCompleted(const PFLobbySendInviteCompletedStateChange& StateChange);
	void HandleInviteListenerStatusChanged(const PFLobbyInviteListenerStatusChangedStateChange& StateChange);
	void HandleInvitationReceived(const PFLobbyInviteReceivedStateChange& StateChange);
	void HandleLobbyDisconnected(const PFLobbyDisconnectedStateChange& StateChange);
	void HandleLobbyDisconnecting(const PFLobbyDisconnectingStateChange& StateChange);
	void HandleForceRemoveMember(const PFLobbyForceRemoveMemberCompletedStateChange& StateChange);

PACKAGE_SCOPE:
	DEFINE_ONLINE_DELEGATE_TWO_PARAM(OnLobbyCreatedAndJoinCompleted, bool, FName);
	DEFINE_ONLINE_DELEGATE_TWO_PARAM(OnJoinLobbyCompleted, FName, EOnJoinSessionCompleteResult::Type);
	DEFINE_ONLINE_DELEGATE_TWO_PARAM(OnJoinArrangedLobbyCompleted, FName, bool);
	DEFINE_ONLINE_DELEGATE_TWO_PARAM(OnUpdateLobbyCompleted, FName, bool);
	DEFINE_ONLINE_DELEGATE_TWO_PARAM(OnLobbyUpdate, FName, const PFLobbyUpdatedStateChange&);
	DEFINE_ONLINE_DELEGATE_TWO_PARAM(OnLobbyMemberAdded, FName, const PFLobbyMemberAddedStateChange&);
	DEFINE_ONLINE_DELEGATE_TWO_PARAM(OnLobbyMemberRemoved, FName, const PFLobbyMemberRemovedStateChange&);
	DEFINE_ONLINE_DELEGATE_TWO_PARAM(OnLeaveLobbyCompleted, FName, bool);
	DEFINE_ONLINE_DELEGATE_THREE_PARAM(OnFindLobbiesCompleted, int32, bool, TSharedPtr<FOnlineSessionSearch>);
	DEFINE_ONLINE_DELEGATE_ONE_PARAM(OnLobbyDisconnected, FName);

	/** Current search object */
	TSharedPtr<FOnlineSessionSearch> CurrentSessionSearch;
	int32 SearchingUserNum;

protected:
    virtual HRESULT RequestLobbyLeave(PFLobbyHandle LobbyHandle);

private:
	friend class FPlayFabMatchmakingTestAccessor;
    friend class FPlayFabLobbyJoinTestAccessor;
	bool CleanupDetachedLobby(PFLobbyHandle LobbyHandle);
    void ProcessAbandonedLobbyJoins();
	void CompleteLobbyUpdate(int OperationId, PFLobbyHandle LobbyHandle);
	void ProcessPendingCreateAndJoinLobbyCompletions();
	void CompleteCreateAndJoinLobby(
		PFLobbyHandle Lobby,
		FName SessionName,
		const PlayFabLobbyCompletion::FReadResult& ReadResult);
	void FailCreateAndJoinLobby(
		PFLobbyHandle Lobby,
		FName SessionName,
		HRESULT Error,
		const TCHAR* FailureContext,
		bool bLeaveCreatedLobby = false);
	bool CancelPendingCreateAndJoinLobbyCompletion(PFLobbyHandle Lobby, HRESULT Error, const TCHAR* FailureContext);
	bool GetLobbyFromSession(const FName SessionName, PFLobbyHandle& LobbyHandle);
	bool ValidateSessionForInvite(const FName SessionName);
	FOnlineSessionSearchResult CreateSearchResultFromLobby(const PFLobbySearchResult& Lobby);
	bool IsSearchKey(const FString& Name);
	FString ComposeLobbySearchQueryFilter(const FSearchParams& SearchParams);
	void BuildSearchKeyMappingTable();
	EOnJoinSessionCompleteResult::Type ConvertMultiplayerErrorToJoinSessionResult(HRESULT result);

	// we can eliminate this map if we pass SessionName as asyncIdentifier to lobby calls
	TMap<PFLobbyHandle, FName> LobbySessionMap;
    struct FJoinLobbyOperation
    {
        FName SessionName;
        TWeakPtr<FPlayFabSessionState> SessionState;
        bool bCompleted = false;
        bool bJoined = false;
        bool bAbandoned = false;
        bool bLeavePending = false;
        int32 CleanupAttempts = 0;
        double NextCleanupAttemptSeconds = 0.0;
    };
    TMap<PFLobbyHandle, FJoinLobbyOperation> JoinLobbyOperations;
	struct FPendingArrangedLobby
	{
		FOnlineMatchmakingTicketInfoPtr Ticket;
		FString PlayerNickname;
	};
	TMap<PFLobbyHandle, FPendingArrangedLobby> PendingArrangedLobbies;

	struct FPendingCreateAndJoinLobbyCompletion
	{
		FName SessionName;
		double DeadlineSeconds = 0.0;
		double NextRetrySeconds = 0.0;
		int32 RetryCount = 0;
	};

	TMap<PFLobbyHandle, FPendingCreateAndJoinLobbyCompletion> PendingCreateAndJoinLobbyCompletions;
	TSet<PFLobbyHandle> FailedCreateLobbyCleanupHandles;

	struct FPendingSendInviteData
	{
		FName SessionName;
		TSharedPtr<FPlayFabUser> PlayFabSendingUser;
		TArray<FString> FriendUniqueIdStrings;
	};

	struct FAddLocalPlayerData
	{
		FString PlayerPlatformId;
		FOnRegisterLocalPlayerCompleteDelegate RegisterLocalPlayerCompleteDelegate;
	};
	FAddLocalPlayerData AddLocalPlayerData;

	struct FRemoveLocalPlayerData
	{
		FString PlayerPlatformId;
		FOnUnregisterLocalPlayerCompleteDelegate UnregisterLocalPlayerCompleteDelegate;
	};
	FRemoveLocalPlayerData RemoveLocalPlayerData;

	FDynamicSearchKeyAllocator SearchKeyAllocator;
	
	struct FUpdateLobbyCompletionState
	{
		int LobbyPostUpdateCount;
		bool MergedCompletionResult;
		FOnUpdateLobbyCompletedDelegate CompletionDelegate;
		TWeakPtr<FPlayFabSessionState> SessionState;
	};

	TMap<int, FUpdateLobbyCompletionState> UpdateLobbyOperations;

	std::atomic<int> NextUpdateLobbyOperationId {0};

public:
	void OnGetPlayFabIDsFromPlatformIDsCompleted(FHttpRequestPtr HttpRequest, FHttpResponsePtr HttpResponse, bool bSucceeded, FPendingSendInviteData PendingSendInvite);
	void OnGetTitleAccountIDsFromPlatformIDsCompleted(FHttpRequestPtr HttpRequest, FHttpResponsePtr HttpResponse, bool bSucceeded, FPendingSendInviteData PendingSendInvite);
	void InviteTitleAccountIDsToLobby(FPendingSendInviteData PendingSendInvite, const FString& TitleAccountInviteeId);
};