// Copyright Foundry Media. Steam sign-in, server half: prove at join that the player owns the SteamID in the
// match token.
//
// Stock OnlineSubsystemSteam never binds the SteamID Steam validated to the identity a player logs in as, so
// this does it: ISteamGameServer::BeginAuthSession for exactly the SteamID in the token's signed subject, and
// the join is held until Steam's ValidateAuthTicketResponse_t says OK.
//
// This file does not initialise the Steam game server API or log it on; OnlineSubsystemSteam and the game's
// session do (README, "Steam sign-in"). Tickets and tokens are never logged.

#include "FoundryFSDKSteamServer.h"
#include "FoundryFSDKServer.h"

#if UE_SERVER

#include "FoundryFSDKSteamUtil.h"

#include "Async/Async.h"
#include "Containers/Ticker.h"
#include "Engine/World.h"
#include "Modules/ModuleManager.h"
#include "OnlineSubsystem.h"
#include "OnlineSubsystemNames.h"

#if WITH_FOUNDRY_STEAM_SERVER
THIRD_PARTY_INCLUDES_START
#include "steam/steam_api.h"
#include "steam/steam_gameserver.h"
THIRD_PARTY_INCLUDES_END
#endif

DEFINE_LOG_CATEGORY_STATIC(LogFoundrySteamServer, Log, All);

#if WITH_FOUNDRY_STEAM_SERVER

class FFoundrySteamSessions;

/** Steam's answer to BeginAuthSession. It arrives on whichever thread pumps the game server callbacks
 *  (OnlineSubsystemSteam's online thread), so it only copies the values and hops to the game thread. */
class FFoundrySteamTicketListener
{
public:
	explicit FFoundrySteamTicketListener(TWeakPtr<FFoundrySteamSessions, ESPMode::ThreadSafe> InOwner)
		: Owner(InOwner)
	{
	}

private:
	STEAM_GAMESERVER_CALLBACK(FFoundrySteamTicketListener, OnTicketResponse, ValidateAuthTicketResponse_t);

	TWeakPtr<FFoundrySteamSessions, ESPMode::ThreadSafe> Owner;
};

#endif // WITH_FOUNDRY_STEAM_SERVER

/** The Steam auth sessions this server holds. Game thread only. */
class FFoundrySteamSessions : public TSharedFromThis<FFoundrySteamSessions, ESPMode::ThreadSafe>
{
public:
	~FFoundrySteamSessions()
	{
		FWorldDelegates::OnWorldCleanup.RemoveAll(this);
		EndAll();
	}

	void WatchWorlds()
	{
		FWorldDelegates::OnWorldCleanup.AddSP(this, &FFoundrySteamSessions::HandleWorldCleanup);
	}

	void Begin(FFoundrySteamJoinResult Result, const FString& TicketHex, float TimeoutSeconds,
	           float JoinTimeoutSeconds, const FFoundrySteamJoinComplete& Completion);
	bool Confirm(uint64 SteamId);
	/** The subject of the session Steam accepted for SteamId and still holds, else empty. */
	FString AcceptedSubject(uint64 SteamId) const;
	void Leave(uint64 SteamId);
	void EndAll();
	void HandleResponse(uint64 SteamId, int32 Response, uint64 OwnerSteamId);

	FFoundrySteamSessionRevoked OnRevoked;

private:
	struct FSession
	{
		bool bPending = true;
		FFoundrySteamJoinResult Result;
		FFoundrySteamJoinComplete Completion;
		float JoinTimeout = 90.0f;
		FTSTicker::FDelegateHandle Timeout; // waiting for Steam, then for the player to arrive
	};

	static void Refuse(FFoundrySteamJoinResult Result, const FString& Error, const FFoundrySteamJoinComplete& Completion)
	{
		Result.bSuccess = false;
		Result.Error = Error;
		UE_LOG(LogFoundrySteamServer, Warning, TEXT("Steam join refused for %llu: %s"), Result.SteamId, *Error);
		Completion.ExecuteIfBound(Result);
	}

	/** Forget SteamId and end Steam's session for it. A still-waiting join is refused with PendingError. */
	void End(uint64 SteamId, const FString& PendingError);
	/** Run End(SteamId) after Seconds unless the ticker is removed first. */
	FTSTicker::FDelegateHandle EndAfter(uint64 SteamId, float Seconds, const FString& Reason);
	void HandleWorldCleanup(UWorld* World, bool bSessionEnded, bool bCleanupResources);

	TMap<uint64, FSession> Sessions;
#if WITH_FOUNDRY_STEAM_SERVER
	TUniquePtr<FFoundrySteamTicketListener> Listener;
#endif
};

#if WITH_FOUNDRY_STEAM_SERVER

void FFoundrySteamTicketListener::OnTicketResponse(ValidateAuthTicketResponse_t* Data)
{
	const uint64 SteamId = Data->m_SteamID.ConvertToUint64();
	const uint64 OwnerSteamId = Data->m_OwnerSteamID.ConvertToUint64();
	const int32 Response = static_cast<int32>(Data->m_eAuthSessionResponse);
	AsyncTask(ENamedThreads::GameThread, [Weak = Owner, SteamId, Response, OwnerSteamId]()
	{
		if (const TSharedPtr<FFoundrySteamSessions, ESPMode::ThreadSafe> Sessions = Weak.Pin())
		{
			Sessions->HandleResponse(SteamId, Response, OwnerSteamId);
		}
	});
}

namespace
{
	FString FoundrySteamBeginError(EBeginAuthSessionResult Result)
	{
		switch (Result)
		{
		case k_EBeginAuthSessionResultInvalidTicket: return TEXT("Steam ticket is not valid");
		case k_EBeginAuthSessionResultDuplicateRequest:
			return TEXT("Steam already holds a session for this player (is the OnlineSubsystemSteam auth handler on?)");
		case k_EBeginAuthSessionResultInvalidVersion: return TEXT("Steam ticket is from an incompatible Steam version");
		case k_EBeginAuthSessionResultGameMismatch: return TEXT("Steam ticket is for a different Steam app");
		case k_EBeginAuthSessionResultExpiredTicket: return TEXT("Steam ticket has expired");
		default: return FString::Printf(TEXT("Steam refused the ticket (%d)"), static_cast<int32>(Result));
		}
	}

	FString FoundrySteamResponseError(int32 Response)
	{
		switch (Response)
		{
		case k_EAuthSessionResponseUserNotConnectedToSteam: return TEXT("Player is not connected to Steam");
		case k_EAuthSessionResponseNoLicenseOrExpired: return TEXT("Player does not own the game on Steam");
		case k_EAuthSessionResponseVACBanned: return TEXT("Player is VAC banned");
		case k_EAuthSessionResponseLoggedInElseWhere: return TEXT("Steam account signed in somewhere else");
		case k_EAuthSessionResponseVACCheckTimedOut: return TEXT("Steam anti-cheat check timed out");
		case k_EAuthSessionResponseAuthTicketCanceled: return TEXT("Steam ticket was cancelled");
		case k_EAuthSessionResponseAuthTicketInvalidAlreadyUsed: return TEXT("Steam ticket was already used");
		case k_EAuthSessionResponseAuthTicketInvalid: return TEXT("Steam ticket is not from a signed-in Steam client");
		case k_EAuthSessionResponsePublisherIssuedBan: return TEXT("Player is banned from this game");
		default: return FString::Printf(TEXT("Steam refused the player (%d)"), Response);
		}
	}

	/** Why the game server API cannot check a ticket right now, or empty when it can. */
	FString FoundrySteamServerUnavailable()
	{
		// Creating the subsystem (when the game enables it) initialises the game server API and pumps its callbacks.
		IOnlineSubsystem::Get(STEAM_SUBSYSTEM);
		// SteamShared loads the Steam library; without it no Steam call is safe.
		if (!FModuleManager::Get().IsModuleLoaded("SteamShared") || SteamGameServer() == nullptr)
		{
			return TEXT("Steam game server API not initialised");
		}
		if (!SteamGameServer()->BLoggedOn())
		{
			return TEXT("Steam game server is not logged on to Steam");
		}
		return FString();
	}
}

#endif // WITH_FOUNDRY_STEAM_SERVER

FTSTicker::FDelegateHandle FFoundrySteamSessions::EndAfter(uint64 SteamId, float Seconds, const FString& Reason)
{
	TWeakPtr<FFoundrySteamSessions, ESPMode::ThreadSafe> Weak = AsShared();
	return FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([Weak, SteamId, Reason](float)
	{
		if (const TSharedPtr<FFoundrySteamSessions, ESPMode::ThreadSafe> Self = Weak.Pin())
		{
			UE_LOG(LogFoundrySteamServer, Warning, TEXT("Ending the Steam session for %llu: %s"), SteamId, *Reason);
			Self->End(SteamId, Reason);
		}
		return false; // one-shot
	}), Seconds);
}

void FFoundrySteamSessions::Begin(FFoundrySteamJoinResult Result, const FString& TicketHex, float TimeoutSeconds,
                                  float JoinTimeoutSeconds, const FFoundrySteamJoinComplete& Completion)
{
#if WITH_FOUNDRY_STEAM_SERVER
	const uint64 SteamId = Result.SteamId;
	const FString Unavailable = FoundrySteamServerUnavailable();
	if (!Unavailable.IsEmpty())
	{
		Refuse(Result, Unavailable, Completion);
		return;
	}
	if (Sessions.Contains(SteamId))
	{
		Refuse(Result, TEXT("This Steam account is already on this server"), Completion);
		return;
	}
	TArray<uint8> Ticket;
	if (!FoundrySteamUtil::DecodeHexTicket(TicketHex, Ticket))
	{
		Refuse(Result, TEXT("Missing or malformed Steam ticket"), Completion);
		return;
	}
	if (!Listener.IsValid())
	{
		Listener = MakeUnique<FFoundrySteamTicketListener>(AsShared());
	}

	// The callback is delivered to the game thread later, so adding the session after this call is safe.
	const EBeginAuthSessionResult Begun = SteamGameServer()->BeginAuthSession(Ticket.GetData(), Ticket.Num(), CSteamID(SteamId));
	if (Begun != k_EBeginAuthSessionResultOK)
	{
		Refuse(Result, FoundrySteamBeginError(Begun), Completion); // no session began: nothing to end
		return;
	}

	FSession& Session = Sessions.Add(SteamId);
	Session.Result = MoveTemp(Result);
	Session.Completion = Completion;
	Session.JoinTimeout = JoinTimeoutSeconds > 0.0f ? JoinTimeoutSeconds : 90.0f;
	const float Timeout = TimeoutSeconds > 0.0f ? TimeoutSeconds : 10.0f;
	Session.Timeout = EndAfter(SteamId, Timeout,
		FString::Printf(TEXT("Steam did not answer within %.0f seconds"), Timeout));
#else
	Refuse(Result, TEXT("Steam support not compiled in"), Completion);
#endif
}

void FFoundrySteamSessions::HandleResponse(uint64 SteamId, int32 Response, uint64 OwnerSteamId)
{
#if WITH_FOUNDRY_STEAM_SERVER
	FSession* Session = Sessions.Find(SteamId);
	if (Session == nullptr)
	{
		return; // not ours (the callback is process-wide)
	}
	const bool bOk = Response == k_EAuthSessionResponseOK;
	if (Session->bPending)
	{
		if (!bOk)
		{
			End(SteamId, FoundrySteamResponseError(Response));
			return;
		}
		FTSTicker::GetCoreTicker().RemoveTicker(Session->Timeout);
		Session->bPending = false;
		Session->Result.bSuccess = true;
		Session->Result.OwnerSteamId = OwnerSteamId;
		// A player who never arrives gets no Logout: the session ends unless Confirm removes this.
		Session->Timeout = EndAfter(SteamId, Session->JoinTimeout,
			TEXT("the player was not confirmed (ConfirmPlayerJoined) in time"));
		// Copy out first: the completion may call back in and change the map.
		const FFoundrySteamJoinResult Result = Session->Result;
		const FFoundrySteamJoinComplete Completion = Session->Completion;
		Session->Completion.Unbind();
		Completion.ExecuteIfBound(Result);
	}
	else if (!bOk)
	{
		const FString Reason = FoundrySteamResponseError(Response);
		UE_LOG(LogFoundrySteamServer, Warning, TEXT("Steam revoked %llu: %s"), SteamId, *Reason);
		End(SteamId, Reason);
		OnRevoked.Broadcast(SteamId, Reason);
	}
#endif
}

void FFoundrySteamSessions::End(uint64 SteamId, const FString& PendingError)
{
	FSession Session;
	if (!Sessions.RemoveAndCopyValue(SteamId, Session))
	{
		return;
	}
#if WITH_FOUNDRY_STEAM_SERVER
	if (FModuleManager::Get().IsModuleLoaded("SteamShared") && SteamGameServer() != nullptr)
	{
		SteamGameServer()->EndAuthSession(CSteamID(SteamId));
	}
#endif
	if (Session.Timeout.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(Session.Timeout);
	}
	if (Session.bPending)
	{
		Refuse(Session.Result, PendingError, Session.Completion);
	}
}

bool FFoundrySteamSessions::Confirm(uint64 SteamId)
{
	FSession* Session = Sessions.Find(SteamId);
	if (Session == nullptr || Session->bPending)
	{
		return false;
	}
	if (Session->Timeout.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(Session->Timeout);
		Session->Timeout.Reset();
	}
	return true;
}

FString FFoundrySteamSessions::AcceptedSubject(uint64 SteamId) const
{
	const FSession* Session = Sessions.Find(SteamId);
	return Session != nullptr && !Session->bPending ? Session->Result.FoundryId : FString();
}

void FFoundrySteamSessions::Leave(uint64 SteamId)
{
	End(SteamId, TEXT("Player left before Steam answered"));
}

void FFoundrySteamSessions::EndAll()
{
	TArray<uint64> Ids;
	Sessions.GetKeys(Ids);
	for (const uint64 SteamId : Ids)
	{
		End(SteamId, TEXT("Server is closing"));
	}
}

void FFoundrySteamSessions::HandleWorldCleanup(UWorld* World, bool bSessionEnded, bool /*bCleanupResources*/)
{
	// Seamless travel keeps players connected (bSessionEnded false): their Steam sessions stay.
	if (bSessionEnded && World != nullptr && World->IsGameWorld())
	{
		EndAll();
	}
}

// -- FFoundryFSDKServer's Steam half -----------------------------------------

FFoundrySteamSessions& FFoundryFSDKServer::EnsureSteamSessions()
{
	if (!SteamSessions.IsValid())
	{
		SteamSessions = MakeShared<FFoundrySteamSessions, ESPMode::ThreadSafe>();
		SteamSessions->WatchWorlds();
	}
	return *SteamSessions;
}

void FFoundryFSDKServer::ValidateSteamPlayer(const FString& MatchToken, const FString& SteamTicketHex,
                                             FFoundrySteamJoinComplete Completion, float TimeoutSeconds,
                                             float JoinTimeoutSeconds)
{
	FFoundrySteamJoinResult Result;
	if (MatchToken.IsEmpty()
		|| !ValidateMatchToken(MatchToken, Result.FoundryId, Result.MatchId, Result.DisplayName, Result.Team))
	{
		Result.Error = TEXT("Invalid match token");
		Completion.ExecuteIfBound(Result);
		return;
	}
	if (!FoundrySteamUtil::IsSteamSubject(Result.FoundryId))
	{
		Result.bSuccess = true; // not a Steam player: the match token is the whole proof
		Completion.ExecuteIfBound(Result);
		return;
	}
	if (!FoundrySteamUtil::ParseSteamId(Result.FoundryId, Result.SteamId))
	{
		Result.Error = TEXT("Match token has a malformed Steam subject");
		Completion.ExecuteIfBound(Result);
		return;
	}
	EnsureSteamSessions().Begin(MoveTemp(Result), SteamTicketHex, TimeoutSeconds, JoinTimeoutSeconds, Completion);
}

FString FFoundryFSDKServer::SteamRefusal(const FString& Subject) const
{
	uint64 SteamId = 0;
	FoundrySteamUtil::ParseSteamId(Subject, SteamId);
	const FString Held = SteamSessions.IsValid() ? SteamSessions->AcceptedSubject(SteamId) : FString();
	if (FoundrySteamUtil::MayAdmitSubject(Subject, Held))
	{
		return FString();
	}
#if WITH_FOUNDRY_STEAM_SERVER
	return TEXT("unproven Steam identity: admit this player with ValidateSteamPlayer in PreLoginAsync (if they "
	            "passed it, the session has since ended: join window or Steam)");
#else
	return TEXT("unproven Steam identity, and Steam support is not compiled into this server (README, Steam sign-in)");
#endif
}

bool FFoundryFSDKServer::ConfirmPlayerJoined(uint64 SteamId)
{
	return SteamSessions.IsValid() && SteamSessions->Confirm(SteamId);
}

void FFoundryFSDKServer::NotifyPlayerLeft(uint64 SteamId)
{
	if (SteamId != 0 && SteamSessions.IsValid())
	{
		SteamSessions->Leave(SteamId);
	}
}

uint64 FFoundryFSDKServer::ParseSteamId(const FString& FoundryId)
{
	uint64 SteamId = 0;
	FoundrySteamUtil::ParseSteamId(FoundryId, SteamId);
	return SteamId;
}

FFoundrySteamSessionRevoked& FFoundryFSDKServer::OnSteamSessionRevoked()
{
	return EnsureSteamSessions().OnRevoked;
}

#endif // UE_SERVER
