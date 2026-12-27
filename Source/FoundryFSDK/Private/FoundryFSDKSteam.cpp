// Copyright Foundry Media. Steam sign-in, client half (UFoundryFSDKSubsystem::LoginWithSteam).
//
// Exchanges the local Steam identity for a Foundry matchmaking token at {ApiBase}/v1/fsdk/steam/session, keeps
// it fresh, and supplies the auth session ticket the dedicated server checks at join. Steam is reached only
// through the engine's OnlineSubsystem interface: nothing here links Steamworks, and a game without
// OnlineSubsystemSteam just gets an error from LoginWithSteam.
//
// The player token and Steam tickets are credentials: never log them, or a URL that carries them.

#include "FoundryFSDKSubsystem.h"

#include "FoundryFSDKSteamUtil.h"
#include "FoundrySocialSubsystem.h"

#include "Engine/GameInstance.h"
#include "HttpModule.h"
#include "Interfaces/IHttpRequest.h"
#include "Interfaces/IHttpResponse.h"
#include "Interfaces/OnlineIdentityInterface.h"
#include "Misc/ConfigCacheIni.h"
#include "OnlineSubsystem.h"
#include "OnlineSubsystemNames.h"
#include "Serialization/JsonWriter.h"

DEFINE_LOG_CATEGORY_STATIC(LogFoundrySteam, Log, All);

namespace
{
	const TCHAR* const FoundrySteamUnavailable = TEXT("Steam is not running or OnlineSubsystemSteam is not enabled");

	/** The Steam identity interface with a signed-in local user, else null. */
	IOnlineIdentityPtr FoundrySteamIdentity()
	{
		IOnlineSubsystem* Steam = IOnlineSubsystem::Get(STEAM_SUBSYSTEM);
		IOnlineIdentityPtr Identity = Steam != nullptr ? Steam->GetIdentityInterface() : IOnlineIdentityPtr();
		if (!Identity.IsValid() || Identity->GetLoginStatus(0) != ELoginStatus::LoggedIn)
		{
			return IOnlineIdentityPtr();
		}
		return Identity;
	}

	/** The first message of the platform's error envelope {"errors":[{"code","message"}]}. */
	FString FoundrySteamErrorMessage(const TSharedPtr<FJsonObject>& Json)
	{
		const TArray<TSharedPtr<FJsonValue>>* Errors = nullptr;
		FString Message;
		if (Json.IsValid() && Json->TryGetArrayField(TEXT("errors"), Errors) && Errors->Num() > 0)
		{
			const TSharedPtr<FJsonObject>* First = nullptr;
			if ((*Errors)[0]->TryGetObject(First))
			{
				(*First)->TryGetStringField(TEXT("message"), Message);
			}
		}
		return Message;
	}
}

void UFoundryFSDKSubsystem::LoginWithSteam(const FFoundrySteamLoginDelegate& OnComplete)
{
	const FFoundrySteamLoginDelegate Callback = OnComplete;
	LoginWithSteam([Callback](bool bSuccess, const FString& Error)
	{
		Callback.ExecuteIfBound(bSuccess, Error);
	});
}

void UFoundryFSDKSubsystem::LoginWithSteam(TFunction<void(bool bSuccess, const FString& Error)> OnComplete)
{
	// A Steam start has no launcher: drop the queued startup sign-in so it cannot report "not signed in"
	// (or, in a dev build, resume a developer's Foundry session) over this one.
	if (StartupAutoLoginTickHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(StartupAutoLoginTickHandle);
		StartupAutoLoginTickHandle.Reset();
	}
	// An automatic sign-in still in flight must not overwrite this one: its result is dropped.
	++SteamLoginSerial;
	bAutoLoginInFlight = false;
	bStartupAutoLoginInFlight = false;
	if (OnComplete)
	{
		SteamLoginWaiters.Add(MoveTemp(OnComplete));
	}
	StartSteamExchange();
}

FString UFoundryFSDKSubsystem::GetSteamTravelOption(const FString& MatchToken) const
{
	if (!FoundrySteamUtil::IsSteamSubject(FoundrySteamUtil::JwtSubject(MatchToken)))
	{
		return FString();
	}
	const IOnlineIdentityPtr Identity = FoundrySteamIdentity();
	if (!Identity.IsValid())
	{
		UE_LOG(LogFoundrySteam, Warning, TEXT("No Steam ticket for this join: %s"), FoundrySteamUnavailable);
		return FString();
	}
	// The engine calls ISteamUser::GetAuthSessionTicket and hex-encodes it: a fresh single-use ticket.
	const FString Option = FoundrySteamUtil::TravelOption(Identity->GetAuthToken(0));
	if (Option.IsEmpty())
	{
		UE_LOG(LogFoundrySteam, Warning, TEXT("Steam returned no auth session ticket; the server will refuse the join"));
	}
	return Option;
}

void UFoundryFSDKSubsystem::StartSteamExchange()
{
	if (bSteamExchangeInFlight)
	{
		return; // the in-flight exchange answers every waiter
	}
	bSteamExchangeInFlight = true;

	// The game's catalog slug: SetGameSlug / the queue key, else Project Settings > Foundry UI > Game Slug
	// (read from config so the core module needs no dependency on the UI module).
	FString Slug;
	const UGameInstance* GI = GetGameInstance();
	if (const UFoundrySocialSubsystem* Social = GI ? GI->GetSubsystem<UFoundrySocialSubsystem>() : nullptr)
	{
		Slug = Social->GameSlug();
	}
	if (Slug.IsEmpty() && GConfig != nullptr)
	{
		GConfig->GetString(TEXT("/Script/FoundryFSDKUI.FoundryUISettings"), TEXT("GameSlug"), Slug, GGameIni);
	}
	Slug = Slug.TrimStartAndEnd().ToLower();
	if (Slug.IsEmpty())
	{
		FinishSteamExchange(false, TEXT("No game slug: set Project Settings > Foundry UI > Game Slug"));
		return;
	}

	const IOnlineIdentityPtr Identity = FoundrySteamIdentity();
	const FUniqueNetIdPtr SteamId = Identity.IsValid() ? Identity->GetUniquePlayerId(0) : FUniqueNetIdPtr();
	if (!SteamId.IsValid())
	{
		FinishSteamExchange(false, FoundrySteamUnavailable);
		return;
	}

	// SERVER_JOIN games (the default) claim the SteamID; a WEB_API game answers that it wants a ticket.
	const TSharedRef<FJsonObject> Body = MakeShared<FJsonObject>();
	Body->SetStringField(TEXT("game"), Slug);
	Body->SetStringField(TEXT("steamId"), SteamId->ToString());
	Body->SetStringField(TEXT("personaName"), Identity->GetPlayerNickname(0));
	FString Json;
	FJsonSerializer::Serialize(Body, TJsonWriterFactory<>::Create(&Json));
	PostSteamSession(Json, Slug, false);
}

void UFoundryFSDKSubsystem::PostSteamSession(const FString& Body, const FString& Slug, bool bSentTicket)
{
	FString Base = ClientApiBaseUrl.IsEmpty() ? FString(TEXT("https://api.foundryplatform.app")) : ClientApiBaseUrl;
	Base.RemoveFromEnd(TEXT("/"));

	const TSharedRef<IHttpRequest, ESPMode::ThreadSafe> Request = FHttpModule::Get().CreateRequest();
	Request->SetURL(Base + TEXT("/v1/fsdk/steam/session"));
	Request->SetVerb(TEXT("POST"));
	Request->SetHeader(TEXT("Content-Type"), TEXT("application/json"));
	Request->SetContentAsString(Body);
	Request->SetTimeout(10.0f);
	// Renewal: with the current token the platform keeps the same player subject, so queued tickets survive.
	if (!SteamPlayerToken.IsEmpty())
	{
		Request->SetHeader(TEXT("Authorization"), TEXT("Bearer ") + SteamPlayerToken);
	}

	const int32 Epoch = SteamEpoch->GetValue();
	Request->OnProcessRequestComplete().BindWeakLambda(this,
		[this, Slug, bSentTicket, Epoch](FHttpRequestPtr /*Req*/, FHttpResponsePtr Response, bool bSucceeded)
		{
			if (Epoch != SteamEpoch->GetValue())
			{
				FinishSteamExchange(false, TEXT("Another sign-in replaced the Steam sign-in"));
				return;
			}
			const int32 Status = bSucceeded && Response.IsValid() ? Response->GetResponseCode() : 0;
			TSharedPtr<FJsonObject> Json;
			if (Status != 0)
			{
				FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Response->GetContentAsString()), Json);
			}

			if (Status == 200)
			{
				FString Token, PlayerId, DisplayName;
				int32 ExpiresIn = 900;
				const TSharedPtr<FJsonObject>* Player = nullptr;
				if (!Json.IsValid() || !Json->TryGetStringField(TEXT("playerToken"), Token) || Token.IsEmpty())
				{
					FinishSteamExchange(false, TEXT("Steam sign-in answered without a player token"));
					return;
				}
				Json->TryGetNumberField(TEXT("expiresIn"), ExpiresIn);
				if (Json->TryGetObjectField(TEXT("player"), Player))
				{
					(*Player)->TryGetStringField(TEXT("id"), PlayerId);
					(*Player)->TryGetStringField(TEXT("displayName"), DisplayName);
				}
				ApplySteamSession(Token, ExpiresIn, PlayerId, DisplayName);
				return;
			}

			FString Error = FoundrySteamErrorMessage(Json);
			if (Status == 400 && !bSentTicket && Error.Contains(TEXT("ticket")))
			{
				RequestSteamWebApiTicket(Slug); // a WEB_API game: retry once, with a ticket
				return;
			}
			if (Error.IsEmpty())
			{
				Error = Status == 0 ? FString(TEXT("Could not reach Foundry"))
					: FString::Printf(TEXT("Steam sign-in failed (HTTP %d)"), Status);
			}
			FinishSteamExchange(false, Error);
		});
	Request->ProcessRequest();
}

void UFoundryFSDKSubsystem::RequestSteamWebApiTicket(const FString& Slug)
{
	const IOnlineIdentityPtr Identity = FoundrySteamIdentity();
	if (!Identity.IsValid())
	{
		FinishSteamExchange(false, FoundrySteamUnavailable);
		return;
	}

	const uint32 Serial = ++SteamTicketSerial;
	const int32 Epoch = SteamEpoch->GetValue();

	// Steam's callback is not guaranteed to arrive: never leave the sign-in hanging.
	FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateWeakLambda(this, [this, Serial](float)
	{
		if (Serial == SteamTicketSerial)
		{
			++SteamTicketSerial; // a late ticket is ignored
			FinishSteamExchange(false, TEXT("Steam did not return a sign-in ticket"));
		}
		return false;
	}), 15.0f);

	Identity->GetLinkedAccountAuthToken(0, TEXT("WebAPI:foundry:") + Slug,
		IOnlineIdentity::FOnGetLinkedAccountAuthTokenCompleteDelegate::CreateWeakLambda(this,
			[this, Serial, Epoch, Slug](int32 /*LocalUserNum*/, bool bSuccess, const FExternalAuthToken& Token)
			{
				if (Serial != SteamTicketSerial)
				{
					return;
				}
				++SteamTicketSerial;
				if (Epoch != SteamEpoch->GetValue())
				{
					FinishSteamExchange(false, TEXT("Another sign-in replaced the Steam sign-in"));
					return;
				}
				if (!bSuccess || Token.TokenString.IsEmpty())
				{
					FinishSteamExchange(false, TEXT("Steam refused a sign-in ticket"));
					return;
				}
				const TSharedRef<FJsonObject> Body = MakeShared<FJsonObject>();
				Body->SetStringField(TEXT("game"), Slug);
				Body->SetStringField(TEXT("ticket"), Token.TokenString);
				FString Json;
				FJsonSerializer::Serialize(Body, TJsonWriterFactory<>::Create(&Json));
				PostSteamSession(Json, Slug, true);
			}));
}

void UFoundryFSDKSubsystem::ApplySteamSession(const FString& Token, int32 ExpiresIn, const FString& PlayerId,
                                              const FString& DisplayName)
{
	const int32 Epoch = SteamEpoch->GetValue();
	bLauncherSession = false; // a 401 must not re-read the launcher handoff over a Steam identity
	SetSteamPlayerToken(Token, [this, Epoch, Token, ExpiresIn, PlayerId, DisplayName](bool bSet)
	{
		if (Epoch != SteamEpoch->GetValue())
		{
			FinishSteamExchange(false, TEXT("Another sign-in replaced the Steam sign-in"));
			return;
		}
		if (!bSet)
		{
			FinishSteamExchange(false, TEXT("The Foundry SDK client did not take the player token"));
			return;
		}
		const bool bRenewal = bSteamSession;
		// The match identity is the token's subject (player.id has no nonce).
		const FString PreviousSubject = FoundrySteamUtil::JwtSubject(SteamPlayerToken);

		bSteamSession = true;
		SteamPlayerToken = Token;
		SteamRefreshStrikes = 0;
		SteamRetryNotBefore = FPlatformTime::Seconds() + 30.0; // a 401 on a token this fresh is not expiry
		bIsLoggedIn = true;
		CachedDisplayName = DisplayName;
		CachedFoundryId = PlayerId;
		CachedUsername.Empty();

		// Matchmaking calls report a 401 through their completion delegates: re-exchange from there.
		OnRequestMatchComplete.AddUniqueDynamic(this, &UFoundryFSDKSubsystem::HandleSteamRequestMatch);
		OnPollMatchComplete.AddUniqueDynamic(this, &UFoundryFSDKSubsystem::HandleSteamPollMatch);
		OnGetConnectionComplete.AddUniqueDynamic(this, &UFoundryFSDKSubsystem::HandleSteamConnection);
		OnLoggedOut.AddUniqueDynamic(this, &UFoundryFSDKSubsystem::HandleSteamLoggedOut);

		ScheduleSteamRefresh(static_cast<float>(FMath::Max(ExpiresIn - 60, 30)));
		FinishSteamExchange(true, FString());

		if (!bRenewal)
		{
			OnLoginComplete.Broadcast(EFoundryFsdkResult::Ok, DisplayName); // a renewal is not a new sign-in
		}
		else if (FoundrySteamUtil::JwtSubject(Token) != PreviousSubject)
		{
			UE_LOG(LogFoundrySteam, Warning,
				TEXT("The Steam player token was not renewed in time: new match identity, queued tickets are gone"));
			OnSteamSessionChanged.Broadcast();
		}
	});
}

void UFoundryFSDKSubsystem::FinishSteamExchange(bool bSuccess, const FString& Error)
{
	bSteamExchangeInFlight = false;
	if (!bSuccess)
	{
		UE_LOG(LogFoundrySteam, Warning, TEXT("Steam sign-in failed: %s"), *Error);
		// The one back-off for a live session, whatever failed: 30 s doubling to 5 min.
		if (bSteamSession)
		{
			const float Delay = FMath::Min(30.0f * static_cast<float>(1 << FMath::Min(SteamRefreshStrikes, 4)), 300.0f);
			++SteamRefreshStrikes;
			SteamRetryNotBefore = FPlatformTime::Seconds() + Delay;
			ScheduleSteamRefresh(Delay);
		}
	}
	const FString ErrorCopy = Error;
	const TArray<TFunction<void(bool, const FString&)>> Waiters = MoveTemp(SteamLoginWaiters);
	SteamLoginWaiters.Reset();
	for (const TFunction<void(bool, const FString&)>& Waiter : Waiters)
	{
		Waiter(bSuccess, ErrorCopy);
	}
}

void UFoundryFSDKSubsystem::ScheduleSteamRefresh(float DelaySeconds)
{
	if (SteamRefreshTickHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(SteamRefreshTickHandle);
	}
	SteamRefreshTickHandle = FTSTicker::GetCoreTicker().AddTicker(
		FTickerDelegate::CreateWeakLambda(this, [this](float)
		{
			SteamRefreshTickHandle.Reset();
			StartSteamExchange();
			return false; // one-shot
		}),
		DelaySeconds);
}

void UFoundryFSDKSubsystem::StopSteamSession()
{
	bSteamSession = false;
	SteamPlayerToken.Empty();
	SteamEpoch->Increment();
	SteamRefreshStrikes = 0;
	SteamRetryNotBefore = 0.0;
	if (SteamRefreshTickHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(SteamRefreshTickHandle);
		SteamRefreshTickHandle.Reset();
	}
}

void UFoundryFSDKSubsystem::RefreshSteamOnUnauthorized(EFoundryFsdkResult Result)
{
	// One exchange at a time (StartSteamExchange), and a polled 401 never outruns a pending retry.
	if (bSteamSession && Result == EFoundryFsdkResult::Unauthorized && FPlatformTime::Seconds() >= SteamRetryNotBefore)
	{
		StartSteamExchange();
	}
}

void UFoundryFSDKSubsystem::HandleSteamRequestMatch(EFoundryFsdkResult Result)
{
	RefreshSteamOnUnauthorized(Result);
}

void UFoundryFSDKSubsystem::HandleSteamPollMatch(EFoundryFsdkResult Result, EFoundryMatchStatus /*Status*/,
                                                 FFoundryTicketWait /*Wait*/)
{
	RefreshSteamOnUnauthorized(Result);
}

void UFoundryFSDKSubsystem::HandleSteamConnection(EFoundryFsdkResult Result, FFoundryConnection /*Connection*/)
{
	RefreshSteamOnUnauthorized(Result);
}

void UFoundryFSDKSubsystem::HandleSteamLoggedOut()
{
	StopSteamSession();
}
