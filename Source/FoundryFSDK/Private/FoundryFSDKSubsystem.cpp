// Copyright Foundry Media. FoundryFSDK Unreal subsystem facade (implementation).
//
// Idiomatic-UE wrapper over the fsdk-core CLIENT C ABI (vendored + compiled
// in-module under Private/FsdkCore). The core performs the real player-scoped
// HTTPS conversation via the host transport installed at module startup (engine
// HTTP module - see FoundryFSDKModule.cpp / FoundryFSDKTransport.cpp).
//
// The core ABI is synchronous and blocks on the network, so each public method
// runs its core call on a WORKER THREAD and broadcasts an On...Complete delegate
// back on the GAME THREAD - the game thread never blocks. The core is not
// thread-safe, so access is serialized by a per-state critical section, and the
// core handles live behind a ref-counted FFsdkCoreState so an in-flight worker
// can never touch a freed client (e.g. if the subsystem is torn down mid-call).
//
// SECURITY: the player token is forwarded to the core and never persisted or
// logged here. See ../../fsdk-core/SECURITY.md.

#include "FoundryFSDKSubsystem.h"

#include "foundry/fsdk.h"
#include "FoundryFSDKLauncherHandoff.h"
#include "FoundryFSDKTransport.h"
#include "FoundrySocialConvert.h"

#include "Async/Async.h"
#include "HAL/CriticalSection.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HAL/ThreadSafeCounter.h"
#include "Misc/CommandLine.h"
#include "Misc/CoreMisc.h"
#include "Misc/Parse.h"
#include "Misc/ScopeLock.h"

DEFINE_LOG_CATEGORY_STATIC(LogFoundryFSDK, Log, All);

/**
 * Ref-counted owner of the fsdk-core handles + the lock that serializes core
 * access. Shared (by value) into every worker, so the handles outlive any
 * in-flight call even if the subsystem is destroyed. The destructor runs only
 * when the last owner releases - no other thread can be mid-call - so it frees
 * without locking.
 */
struct FFsdkCoreState
{
	fsdk_client* Client = nullptr;
	fsdk_ticket* ActiveTicket = nullptr;
	fsdk_chat* Chat = nullptr;
	fsdk_textchat* TextChat = nullptr;
	FCriticalSection CS;

	/** Match-ended reports queued or in flight. ReportMatchEnded raises it on the CALLER's thread (so the
	 *  order of the two calls is the order it sees), the worker lowers it after the report returns, and
	 *  CancelMatch's worker waits for zero before cancelling - the two run on separate threads, and a
	 *  cancel that wins the race removes the seat the report needs ("no seat" -> match never closed). */
	FThreadSafeCounter PendingEndedReports;

	// ── Chat WS handoff ──
	// The WS sink (game thread) appends here under this LIGHT lock (never held
	// across any network call - the driver tick must never stall behind a worker's
	// blocking join); the driver tick drains it into the chat handle.
	FCriticalSection ChatQueueCS;
	TArray<FString> ChatInbound;
	bool bChatClosed = false;

	/** Message copies staged by the C message callback. GAME-THREAD-ONLY: the
	 *  callback fires only inside the driver tick's fsdk_chat_on_ws_text drain,
	 *  and the tick broadcasts + clears these AFTER releasing the core lock
	 *  (broadcasting into Blueprint while holding it invites re-entry). */
	struct FChatMsgCopy
	{
		EFoundryChatChannel Channel = EFoundryChatChannel::Global;
		FString DisplayName;
		FString FoundryId;
		FString Body;
	};
	TArray<FChatMsgCopy> ChatMessages;

	/** Text-chat lines copied by FoundryFSDKTextChatLineThunk. GAME-THREAD-ONLY
	 *  drain rule mirrors ChatMessages above: staged under CS (from whichever
	 *  worker/thread produced the line), broadcast + cleared by the driver tick
	 *  AFTER releasing the lock. */
	struct FTextChatLineCopy
	{
		FFoundryChatLine Line;
	};
	TArray<FTextChatLineCopy> TextChatLines;

	/** One pending chat slash-command invocation, staged by
	 *  FoundryFSDKChatCommandThunk (fires on whatever thread called
	 *  fsdk_textchat_submit - a worker, while CS is already held by that same
	 *  call) for the game thread to execute the Blueprint handler on
	 *  (SubmitChatLine's completion drains this - see
	 *  UFoundryFSDKSubsystem::DrainPendingChatCommands). */
	struct FStagedChatCommand
	{
		FString Name;
		TArray<FString> Args;
	};
	TArray<FStagedChatCommand> PendingChatCommands;

	~FFsdkCoreState()
	{
		if (TextChat != nullptr)
		{
			fsdk_textchat_destroy(TextChat); // detaches Chat's message callback first
		}
		if (Chat != nullptr)
		{
			fsdk_chat_destroy(Chat); // borrows Client - must go first
		}
		if (ActiveTicket != nullptr)
		{
			fsdk_ticket_destroy(ActiveTicket);
		}
		if (Client != nullptr)
		{
			fsdk_client_destroy(Client);
		}
	}
};

/** Map a core chat channel to the Blueprint enum (values mirror 1:1). */
static EFoundryChatChannel ToBlueprintChatChannel(fsdk_chat_channel Channel)
{
	switch (Channel)
	{
	case FSDK_CHAT_CHANNEL_PARTY: return EFoundryChatChannel::Party;
	case FSDK_CHAT_CHANNEL_MATCH: return EFoundryChatChannel::Match;
	case FSDK_CHAT_CHANNEL_TEAM:  return EFoundryChatChannel::Team;
	default:                      return EFoundryChatChannel::Global;
	}
}

/** Map the Blueprint chat channel to the core enum. */
static fsdk_chat_channel ToCoreChatChannel(EFoundryChatChannel Channel)
{
	switch (Channel)
	{
	case EFoundryChatChannel::Party: return FSDK_CHAT_CHANNEL_PARTY;
	case EFoundryChatChannel::Match: return FSDK_CHAT_CHANNEL_MATCH;
	case EFoundryChatChannel::Team:  return FSDK_CHAT_CHANNEL_TEAM;
	default:                         return FSDK_CHAT_CHANNEL_GLOBAL;
	}
}

extern "C"
{
	/** fsdk_chat_message_fn: stage a POD-copy for the driver tick to broadcast
	 *  once it releases the core lock. UserData is the owning FFsdkCoreState -
	 *  guaranteed alive: this only ever fires inside the tick's drain, which
	 *  holds a ref.
	 *
	 *  NOTE: once ConfigureTextChat has created a text-chat handle bound to
	 *  this fsdk_chat (the default Platform preset), fsdk_textchat_create takes
	 *  over this callback slot (fsdk_chat_set_message_callback is single-
	 *  owner) - ConfigureTextChat immediately re-installs this SAME thunk as
	 *  fsdk-core's room PASS-THROUGH (fsdk_textchat_set_room_passthrough), so
	 *  it keeps firing for every raw room message (all four channels) exactly
	 *  as before; FoundryFSDKTextChatLineThunk below is a SEPARATE slot on the
	 *  same handle that records text chat's own Party history/OnChatLine. */
	static void FoundryFSDKChatMessageThunk(const fsdk_chat_message* Message, void* UserData)
	{
		FFsdkCoreState* State = static_cast<FFsdkCoreState*>(UserData);
		if (State == nullptr || Message == nullptr)
		{
			return;
		}
		FFsdkCoreState::FChatMsgCopy Copy;
		Copy.Channel = ToBlueprintChatChannel(Message->channel);
		Copy.DisplayName = UTF8_TO_TCHAR(Message->display_name);
		Copy.FoundryId = UTF8_TO_TCHAR(Message->from_foundry_id);
		Copy.Body = UTF8_TO_TCHAR(Message->body);
		State->ChatMessages.Add(MoveTemp(Copy));
	}
}

/** Map a core text-chat channel to the Blueprint enum (values mirror 1:1). */
static EFoundryTextChatChannel ToBlueprintTextChatChannel(fsdk_textchat_channel Channel)
{
	switch (Channel)
	{
	case FSDK_TEXTCHAT_WHISPER: return EFoundryTextChatChannel::Whisper;
	case FSDK_TEXTCHAT_SYSTEM:  return EFoundryTextChatChannel::System;
	default:                    return EFoundryTextChatChannel::Party;
	}
}

/** Map the Blueprint text-chat channel to the core enum. */
static fsdk_textchat_channel ToCoreTextChatChannel(EFoundryTextChatChannel Channel)
{
	switch (Channel)
	{
	case EFoundryTextChatChannel::Whisper: return FSDK_TEXTCHAT_WHISPER;
	case EFoundryTextChatChannel::System:  return FSDK_TEXTCHAT_SYSTEM;
	default:                               return FSDK_TEXTCHAT_PARTY;
	}
}

/** Map a core text-chat line kind to the Blueprint enum (values mirror 1:1). */
static EFoundryChatLineKind ToBlueprintChatLineKind(fsdk_textchat_line_kind Kind)
{
	switch (Kind)
	{
	case FSDK_TEXTCHAT_LINE_WHISPER_IN:  return EFoundryChatLineKind::WhisperIn;
	case FSDK_TEXTCHAT_LINE_WHISPER_OUT: return EFoundryChatLineKind::WhisperOut;
	case FSDK_TEXTCHAT_LINE_SYSTEM:      return EFoundryChatLineKind::System;
	case FSDK_TEXTCHAT_LINE_ERROR:       return EFoundryChatLineKind::Error;
	default:                             return EFoundryChatLineKind::Chat;
	}
}

extern "C"
{
	/** fsdk_textchat_line_fn: stage a POD-copy of every recorded line for the
	 *  driver tick to broadcast (OnChatLine) once it releases the core lock.
	 *  UserData is the owning FFsdkCoreState (same contract as
	 *  FoundryFSDKChatMessageThunk above - only ever fires inside a call this
	 *  binding made under the lock, which holds a ref).
	 *
	 *  NOTE: this used to ALSO bridge Party/Chat lines back into OnChatMessage
	 *  (fsdk_textchat_create takes over the fsdk_chat message-callback slot, so
	 *  OnChatMessage would otherwise go silent for Party). That bridge is GONE
	 *  now that ConfigureTextChat installs FoundryFSDKChatMessageThunk itself as
	 *  fsdk-core's new room pass-through (fsdk_textchat_set_room_passthrough) -
	 *  it already receives every raw room message (all four channels,
	 *  including Party) directly from the core, so bridging from here too would
	 *  double-fire OnChatMessage for Party. */
	static void FoundryFSDKTextChatLineThunk(const fsdk_textchat_line* Line, void* UserData)
	{
		FFsdkCoreState* State = static_cast<FFsdkCoreState*>(UserData);
		if (State == nullptr || Line == nullptr)
		{
			return;
		}
		FFsdkCoreState::FTextChatLineCopy Copy;
		Copy.Line.Id = Line->id;
		Copy.Line.Channel = ToBlueprintTextChatChannel(Line->channel);
		Copy.Line.Kind = ToBlueprintChatLineKind(Line->kind);
		Copy.Line.FromFoundryId = UTF8_TO_TCHAR(Line->from_foundry_id);
		Copy.Line.FromName = UTF8_TO_TCHAR(Line->from_name);
		Copy.Line.PeerFoundryId = UTF8_TO_TCHAR(Line->peer_foundry_id);
		Copy.Line.PeerName = UTF8_TO_TCHAR(Line->peer_name);
		Copy.Line.Body = UTF8_TO_TCHAR(Line->body);
		Copy.Line.TimestampMs = static_cast<int64>(Line->ts_ms);
		State->TextChatLines.Add(MoveTemp(Copy));
	}

	/** fsdk_textchat_command_fn: ONE native thunk backs EVERY Blueprint chat
	 *  command (fsdk_textchat_register_command keeps a single fn + user_data
	 *  per name; UserData is the owning FFsdkCoreState). Fires SYNCHRONOUSLY
	 *  from inside fsdk_textchat_submit's dispatch, on whatever thread called
	 *  submit (a worker, with CS already held by that call) - a Blueprint
	 *  delegate can only run on the game thread, so this only STAGES the
	 *  invocation; UFoundryFSDKSubsystem::DrainPendingChatCommands executes it
	 *  from SubmitChatLine's game-thread completion and records the handler's
	 *  response itself. */
	static void FoundryFSDKChatCommandThunk(fsdk_textchat* /*Tc*/, int Argc, const char** Argv,
		const char* /*Rest*/, void* UserData)
	{
		FFsdkCoreState* State = static_cast<FFsdkCoreState*>(UserData);
		if (State == nullptr || Argc <= 0 || Argv == nullptr || Argv[0] == nullptr)
		{
			return;
		}
		FFsdkCoreState::FStagedChatCommand Cmd;
		Cmd.Name = UTF8_TO_TCHAR(Argv[0]);
		for (int i = 1; i < Argc; i++)
		{
			if (Argv[i] != nullptr)
			{
				Cmd.Args.Add(UTF8_TO_TCHAR(Argv[i]));
			}
		}
		State->PendingChatCommands.Add(MoveTemp(Cmd));
	}
}

namespace
{
	/** Map an fsdk_match_status (C ABI) to the Blueprint enum. */
	EFoundryMatchStatus ToBlueprintStatus(fsdk_match_status Status)
	{
		switch (Status)
		{
			case FSDK_MATCH_PENDING:   return EFoundryMatchStatus::Pending;
			case FSDK_MATCH_SEARCHING: return EFoundryMatchStatus::Searching;
			case FSDK_MATCH_FOUND:     return EFoundryMatchStatus::Found;
			case FSDK_MATCH_CANCELLED: return EFoundryMatchStatus::Cancelled;
			case FSDK_MATCH_FAILED:    return EFoundryMatchStatus::Failed;
			case FSDK_MATCH_EXPIRED:   return EFoundryMatchStatus::Expired;
			default:                   return EFoundryMatchStatus::Unknown;
		}
	}

	/** Map an fsdk_result (C ABI) to the Blueprint result enum. */
	EFoundryFsdkResult ToBlueprintResult(fsdk_result Result)
	{
		switch (Result)
		{
			case FSDK_OK:                    return EFoundryFsdkResult::Ok;
			case FSDK_NOT_IMPLEMENTED:       return EFoundryFsdkResult::NotImplemented;
			case FSDK_ERR_INVALID_ARG:       return EFoundryFsdkResult::InvalidArg;
			case FSDK_ERR_NOT_AUTHENTICATED: return EFoundryFsdkResult::NotAuthenticated;
			case FSDK_ERR_UNAUTHORIZED:      return EFoundryFsdkResult::Unauthorized;
			case FSDK_ERR_NETWORK:           return EFoundryFsdkResult::Network;
			case FSDK_ERR_TIMEOUT:           return EFoundryFsdkResult::Timeout;
			case FSDK_ERR_PROTOCOL:          return EFoundryFsdkResult::Protocol;
			case FSDK_ERR_TOKEN_INVALID:     return EFoundryFsdkResult::Protocol;
			case FSDK_ERR_TOKEN_EXPIRED:     return EFoundryFsdkResult::Unauthorized;
			case FSDK_ERR_NO_MATCH:          return EFoundryFsdkResult::NoMatch;
			case FSDK_ERR_UNAVAILABLE:       return EFoundryFsdkResult::Unavailable;
			case FSDK_ERR_RATE_LIMITED:      return EFoundryFsdkResult::RateLimited;
			case FSDK_ERR_AGONES:            return EFoundryFsdkResult::Internal;
			case FSDK_ERR_INTERNAL:          return EFoundryFsdkResult::Internal;
			default:                         return EFoundryFsdkResult::Unknown;
		}
	}

	/** Map an fsdk_wait_reason (int, C ABI) to the Blueprint enum (S5). An unrecognized value (a
	 *  future reason an older binding doesn't know about) degrades to Searching - never a harsher
	 *  wait than the server actually said. */
	EFoundryWaitReason ToBlueprintWaitReason(int32 Reason)
	{
		switch (Reason)
		{
			case FSDK_WAIT_SEARCHING:         return EFoundryWaitReason::Searching;
			case FSDK_WAIT_CAPACITY_STARTING: return EFoundryWaitReason::CapacityStarting;
			case FSDK_WAIT_NO_CAPACITY:       return EFoundryWaitReason::NoCapacity;
			case FSDK_WAIT_NO_FLEET:          return EFoundryWaitReason::NoFleet;
			default:                          return EFoundryWaitReason::Searching;
		}
	}

	/** Map an fsdk_ticket_wait (C ABI) to the Blueprint struct (S5). */
	FFoundryTicketWait ToBlueprintWait(const fsdk_ticket_wait& Wait)
	{
		FFoundryTicketWait Out;
		Out.Reason = ToBlueprintWaitReason(Wait.reason);
		Out.EstimateSeconds = Wait.estimate_seconds;
		Out.RetryAfterSeconds = Wait.retry_after_seconds;
		Out.ExpiresAtUnix = Wait.expires_at_unix;
		return Out;
	}
}

void UFoundryFSDKSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);
	UE_LOG(LogFoundryFSDK, Log, TEXT("FoundryFSDK subsystem initialized (fsdk-core %s)"),
		UTF8_TO_TCHAR(fsdk_version()));

	// Sign in with NO game code: the launcher handoff, or (dev builds) the session
	// `foundry login` remembered. Deferred to the first frame so everything that binds
	// OnLoginComplete in its own Initialize (the dev console) sees the result.
	// -NoFoundryAutoLogin hands the timing to the game (it calls AutoLoginFromLauncher).
	if (!IsRunningDedicatedServer() && !IsRunningCommandlet()
		&& !FParse::Param(FCommandLine::Get(), TEXT("NoFoundryAutoLogin")))
	{
		StartupAutoLoginRetriesLeft = 2;
		ScheduleStartupAutoLogin(0.0f);
	}
}

void UFoundryFSDKSubsystem::Deinitialize()
{
	if (StartupAutoLoginTickHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(StartupAutoLoginTickHandle);
		StartupAutoLoginTickHandle.Reset();
	}
	StopSteamSession();
	// Chat first: stop the driver tick + detach the WS sink BEFORE the core state
	// can go away (the sink holds only a weak ref, but a live tick must not race
	// the teardown).
	if (ChatTickHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(ChatTickHandle);
		ChatTickHandle.Reset();
	}
	FoundryFSDKClearWsSink();
	// The aux log sink (ConfigureTextChat's bRouteSdkLogToSystem) holds only a
	// weak ref to the core state, but drop it too - no reason for a torn-down
	// subsystem's diagnostics to keep dispatching workers.
	FoundryFSDKClearAuxLogSink();
	// Drop the subsystem's reference. Any worker mid-call holds its own ref, so
	// the handles stay alive until that call returns, then free on the last release.
	Core.Reset();
	Super::Deinitialize();
}

bool UFoundryFSDKSubsystem::InitializeClient(const FString& BaseUrl)
{
	TSharedRef<FFsdkCoreState, ESPMode::ThreadSafe> NewState =
		MakeShared<FFsdkCoreState, ESPMode::ThreadSafe>();

	fsdk_client* NewClient = nullptr;
	const fsdk_result Result = fsdk_client_create(TCHAR_TO_UTF8(*BaseUrl), &NewClient);
	if (Result != FSDK_OK)
	{
		UE_LOG(LogFoundryFSDK, Error, TEXT("fsdk_client_create failed: %s"),
			UTF8_TO_TCHAR(fsdk_result_str(Result)));
		return false;
	}
	NewState->Client = NewClient;
	if (Core.IsValid())
	{
		StopSteamSession(); // the replaced client takes its token with it
	}
	ClientApiBaseUrl = BaseUrl;

	// Replace any prior state; its handles free once no worker still holds a ref.
	Core = NewState;
	return true;
}

void UFoundryFSDKSubsystem::Authenticate(const FString& PlayerToken)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		UE_LOG(LogFoundryFSDK, Error, TEXT("Authenticate called before InitializeClient"));
		OnAuthenticateComplete.Broadcast(EFoundryFsdkResult::NotAuthenticated);
		return;
	}

	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	const FString Token = PlayerToken; // deep copy for the worker

	// SECURITY: the token is the player's own FID session token; forwarded to the
	// core (bearer) and never persisted or logged here.
	Async(EAsyncExecution::Thread, [CoreRef, WeakThis, Token]()
	{
		fsdk_result R;
		{
			FScopeLock Lock(&CoreRef->CS);
			const FTCHARToUTF8 TokenUtf8(*Token);
			R = fsdk_authenticate(CoreRef->Client, TokenUtf8.Get());
		}
		const EFoundryFsdkResult Result = ToBlueprintResult(R);
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->OnAuthenticateComplete.Broadcast(Result);
			}
		});
	});
}

void UFoundryFSDKSubsystem::RequestMatch(const FString& Queue, const FString& AttributesJson, bool bAutoRegion)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		UE_LOG(LogFoundryFSDK, Error, TEXT("RequestMatch called before InitializeClient"));
		OnRequestMatchComplete.Broadcast(EFoundryFsdkResult::NotAuthenticated);
		return;
	}

	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	const FString QueueCopy = Queue;
	const FString AttrsCopy = AttributesJson;

	Async(EAsyncExecution::Thread, [CoreRef, WeakThis, QueueCopy, AttrsCopy, bAutoRegion]()
	{
		fsdk_result R;
		FString ServerMessage;
		{
			// The auto path may ping each region's probe URL on a cache miss (~once per
			// 5 min): a few hundred ms holding the core lock, on this worker - other SDK
			// calls briefly queue behind it, the game thread never blocks.
			FScopeLock Lock(&CoreRef->CS);
			// Drop any previous ticket.
			if (CoreRef->ActiveTicket != nullptr)
			{
				fsdk_ticket_destroy(CoreRef->ActiveTicket);
				CoreRef->ActiveTicket = nullptr;
			}
			const FTCHARToUTF8 QueueUtf8(*QueueCopy);
			const FTCHARToUTF8 AttrsUtf8(*AttrsCopy);
			const char* Attrs = AttrsCopy.IsEmpty() ? nullptr : AttrsUtf8.Get();
			fsdk_ticket* Ticket = nullptr;
			R = bAutoRegion
				? fsdk_request_match_auto(CoreRef->Client, QueueUtf8.Get(), Attrs, &Ticket)
				: fsdk_request_match(CoreRef->Client, QueueUtf8.Get(), Attrs, &Ticket);
			if (R == FSDK_OK)
			{
				CoreRef->ActiveTicket = Ticket;
			}
			else
			{
				// fid's sentence for the refusal (a party search the caller does not lead, or one whose
				// members are not all ready) - read under the same lock, shown verbatim by FMMS.
				ServerMessage = UTF8_TO_TCHAR(fsdk_last_error_message(CoreRef->Client));
			}
		}
		const EFoundryFsdkResult Result = ToBlueprintResult(R);
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result, ServerMessage]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->CachedLastMatchRequestError = ServerMessage;
				Self->OnRequestMatchComplete.Broadcast(Result);
			}
		});
	});
}

void UFoundryFSDKSubsystem::PollMatch()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnPollMatchComplete.Broadcast(EFoundryFsdkResult::NotAuthenticated, EFoundryMatchStatus::Unknown, FFoundryTicketWait());
		return;
	}

	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, WeakThis]()
	{
		fsdk_result R;
		fsdk_match_status S = FSDK_MATCH_PENDING;
		fsdk_ticket_wait W;
		FMemory::Memzero(&W, sizeof(W));
		{
			FScopeLock Lock(&CoreRef->CS);
			if (CoreRef->ActiveTicket == nullptr)
			{
				R = FSDK_ERR_NO_MATCH;
			}
			else
			{
				R = fsdk_poll_match(CoreRef->Client, CoreRef->ActiveTicket, &S);
				// Read the ticket's cached wait regardless of R: a RateLimited (429) poll leaves the
				// status untouched but still refreshes retry_after_seconds (S5) - the one field the
				// caller needs from that response. No I/O here (a local struct copy), so it is safe
				// to read inside the same lock hold as the poll above.
				fsdk_ticket_wait_info(CoreRef->ActiveTicket, &W);
			}
		}
		const EFoundryFsdkResult Result = ToBlueprintResult(R);
		const EFoundryMatchStatus Status =
			(R == FSDK_OK) ? ToBlueprintStatus(S) : EFoundryMatchStatus::Unknown;
		const FFoundryTicketWait Wait = ToBlueprintWait(W);
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result, Status, Wait]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->OnPollMatchComplete.Broadcast(Result, Status, Wait);
			}
		});
	});
}

void UFoundryFSDKSubsystem::GetConnection()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnGetConnectionComplete.Broadcast(EFoundryFsdkResult::NotAuthenticated, FFoundryConnection());
		return;
	}

	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, WeakThis]()
	{
		fsdk_result R;
		fsdk_connection Conn;
		FMemory::Memzero(&Conn, sizeof(Conn));
		{
			FScopeLock Lock(&CoreRef->CS);
			if (CoreRef->ActiveTicket == nullptr)
			{
				R = FSDK_ERR_NO_MATCH;
			}
			else
			{
				R = fsdk_get_connection(CoreRef->Client, CoreRef->ActiveTicket, &Conn);
			}
		}
		FFoundryConnection Out;
		if (R == FSDK_OK)
		{
			// ip:port is an opaque rendezvous (box today, relay later) - see SECURITY.md.
			Out.Ip = UTF8_TO_TCHAR(Conn.ip);
			Out.Port = static_cast<int32>(Conn.port);
			Out.MatchToken = UTF8_TO_TCHAR(Conn.match_token);
		}
		const EFoundryFsdkResult Result = ToBlueprintResult(R);
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result, Out]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->OnGetConnectionComplete.Broadcast(Result, Out);
			}
		});
	});
}

void UFoundryFSDKSubsystem::CancelMatch()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		return;
	}

	// Fire-and-forget; cancel + drop the ticket under the serialization lock.
	Async(EAsyncExecution::Thread, [CoreRef]()
	{
		// A match-ended report issued BEFORE this cancel goes first (bounded: the report's own HTTP timeout
		// is the ceiling; a stuck one must never wedge the cancel forever).
		for (int32 Waited = 0; CoreRef->PendingEndedReports.GetValue() > 0 && Waited < 6000; ++Waited)
		{
			FPlatformProcess::Sleep(0.005f);
		}
		FScopeLock Lock(&CoreRef->CS);
		if (CoreRef->ActiveTicket != nullptr)
		{
			const fsdk_result CancelResult = fsdk_cancel_match(CoreRef->Client, CoreRef->ActiveTicket);
			if (CancelResult != FSDK_OK)
			{
				// Fail-soft: the handle is dropped regardless (a zombie local ticket is worse); the server-side
				// ticket then ends via its TTL / the allocation reaper, and FMMS's ended-match belt declines it.
				UE_LOG(LogFoundryFSDK, Warning, TEXT("CancelMatch: server-side cancel failed (result %d) - local ticket dropped anyway."), static_cast<int32>(CancelResult));
			}
			fsdk_ticket_destroy(CoreRef->ActiveTicket);
			CoreRef->ActiveTicket = nullptr;
		}
	});
}

void UFoundryFSDKSubsystem::QueryMySession()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnMySessionComplete.Broadcast(EFoundryFsdkResult::NotAuthenticated, FFoundrySessionSeat());
		return;
	}

	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, WeakThis]()
	{
		fsdk_result R;
		fsdk_session_seat Seat;
		FMemory::Memzero(&Seat, sizeof(Seat));
		{
			FScopeLock Lock(&CoreRef->CS);
			R = fsdk_my_session(CoreRef->Client, &Seat);
		}
		FFoundrySessionSeat Out;
		if (R == FSDK_OK && Seat.active)
		{
			Out.bActive = true;
			Out.TicketId = UTF8_TO_TCHAR(Seat.ticket_id);
			Out.MatchId = UTF8_TO_TCHAR(Seat.match_id);
			Out.QueueKey = UTF8_TO_TCHAR(Seat.queue_key);
		}
		const EFoundryFsdkResult Result = ToBlueprintResult(R);
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result, Out]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->OnMySessionComplete.Broadcast(Result, Out);
			}
		});
	});
}

void UFoundryFSDKSubsystem::ReconnectMatch(const FString& TicketId)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnGetConnectionComplete.Broadcast(EFoundryFsdkResult::NotAuthenticated, FFoundryConnection());
		return;
	}

	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	const FString TicketCopy = TicketId;
	Async(EAsyncExecution::Thread, [CoreRef, WeakThis, TicketCopy]()
	{
		fsdk_result R;
		fsdk_connection Conn;
		FMemory::Memzero(&Conn, sizeof(Conn));
		{
			// Resume + resolve in ONE worker (one lock hold) so the connection read can
			// never race a half-swapped active ticket.
			FScopeLock Lock(&CoreRef->CS);
			const FTCHARToUTF8 TicketUtf8(*TicketCopy);
			fsdk_ticket* Ticket = nullptr;
			R = fsdk_resume_ticket(CoreRef->Client, TicketUtf8.Get(), &Ticket);
			if (R == FSDK_OK)
			{
				if (CoreRef->ActiveTicket != nullptr)
				{
					fsdk_ticket_destroy(CoreRef->ActiveTicket);
				}
				CoreRef->ActiveTicket = Ticket;
				R = fsdk_get_connection(CoreRef->Client, CoreRef->ActiveTicket, &Conn);
			}
		}
		FFoundryConnection Out;
		if (R == FSDK_OK)
		{
			Out.Ip = UTF8_TO_TCHAR(Conn.ip);
			Out.Port = static_cast<int32>(Conn.port);
			Out.MatchToken = UTF8_TO_TCHAR(Conn.match_token);
		}
		const EFoundryFsdkResult Result = ToBlueprintResult(R);
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result, Out]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->OnGetConnectionComplete.Broadcast(Result, Out);
			}
		});
	});
}

void UFoundryFSDKSubsystem::QueryMyTicket()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnMyTicketComplete.Broadcast(EFoundryFsdkResult::NotAuthenticated, FFoundryMyTicket());
		return;
	}

	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, WeakThis]()
	{
		fsdk_result R;
		char TicketId[128] = {};
		char QueueKey[128] = {};
		char Leader[64] = {};
		{
			// One short GET under the core lock, on this worker - the game thread never waits on it
			// (fsdk-core-lock-ui.md). Polled every ~2 s while a party member sits Idle, so a 404 is the
			// expected answer and is not logged.
			FScopeLock Lock(&CoreRef->CS);
			R = fsdk_fmms_my_ticket(CoreRef->Client, TicketId, sizeof(TicketId), QueueKey, sizeof(QueueKey),
				Leader, sizeof(Leader));
		}
		FFoundryMyTicket Out;
		if (R == FSDK_OK)
		{
			Out.TicketId = UTF8_TO_TCHAR(TicketId);
			Out.QueueKey = UTF8_TO_TCHAR(QueueKey);
			Out.LeaderFoundryId = UTF8_TO_TCHAR(Leader);
		}
		const EFoundryFsdkResult Result = ToBlueprintResult(R);
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result, Out]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->OnMyTicketComplete.Broadcast(Result, Out);
			}
		});
	});
}

void UFoundryFSDKSubsystem::ResumeFollowedTicket(const FString& TicketId)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr || TicketId.IsEmpty())
	{
		OnRequestMatchComplete.Broadcast(EFoundryFsdkResult::NotAuthenticated);
		return;
	}

	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	const FString TicketCopy = TicketId;
	Async(EAsyncExecution::Thread, [CoreRef, WeakThis, TicketCopy]()
	{
		fsdk_result R;
		{
			// Adopt the ticket as the ACTIVE one under the lock (the core is not thread-safe, and a poll
			// worker may be holding it): from here PollMatch / GetConnection / CancelMatch drive it.
			FScopeLock Lock(&CoreRef->CS);
			const FTCHARToUTF8 TicketUtf8(*TicketCopy);
			fsdk_ticket* Ticket = nullptr;
			R = fsdk_resume_ticket(CoreRef->Client, TicketUtf8.Get(), &Ticket);
			if (R == FSDK_OK)
			{
				if (CoreRef->ActiveTicket != nullptr)
				{
					fsdk_ticket_destroy(CoreRef->ActiveTicket);
				}
				CoreRef->ActiveTicket = Ticket;
			}
		}
		const EFoundryFsdkResult Result = ToBlueprintResult(R);
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->CachedLastMatchRequestError.Reset();
				Self->OnRequestMatchComplete.Broadcast(Result);
			}
		});
	});
}

void UFoundryFSDKSubsystem::AbandonMatch(const FString& TicketId)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr || TicketId.IsEmpty())
	{
		return;
	}

	// Fire-and-forget decline: cancel the seat's ticket server-side via a
	// transient handle (never touches the active ticket).
	const FString TicketCopy = TicketId;
	Async(EAsyncExecution::Thread, [CoreRef, TicketCopy]()
	{
		FScopeLock Lock(&CoreRef->CS);
		const FTCHARToUTF8 TicketUtf8(*TicketCopy);
		fsdk_ticket* Ticket = nullptr;
		if (fsdk_resume_ticket(CoreRef->Client, TicketUtf8.Get(), &Ticket) == FSDK_OK)
		{
			fsdk_cancel_match(CoreRef->Client, Ticket);
			fsdk_ticket_destroy(Ticket);
		}
	});
}

void UFoundryFSDKSubsystem::ReportMatchEnded()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		return;
	}

	// Fire-and-forget, exactly like CancelMatch(): the ACTIVE ticket is read under the serialization lock on
	// the worker. The counter is raised here, on the caller's thread, so a CancelMatch() issued right after
	// this call is guaranteed to see it and wait its turn.
	CoreRef->PendingEndedReports.Increment();
	Async(EAsyncExecution::Thread, [CoreRef]()
	{
		{
			FScopeLock Lock(&CoreRef->CS);
			if (CoreRef->ActiveTicket == nullptr)
			{
				UE_LOG(LogFoundryFSDK, Log, TEXT("ReportMatchEnded: no active ticket - nothing to report"));
			}
			else
			{
				const fsdk_result R = fsdk_report_match_ended(CoreRef->Client, CoreRef->ActiveTicket);
				if (R == FSDK_OK)
				{
					UE_LOG(LogFoundryFSDK, Log, TEXT("ReportMatchEnded: matchmaking closed the match to new seats."));
				}
				else
				{
					// Fail-soft: the ticket is cancelled right after and the match ends via the allocation
					// reaper regardless - this only costs the early close.
					const FString ServerMessage = UTF8_TO_TCHAR(fsdk_last_error_message(CoreRef->Client));
					UE_LOG(LogFoundryFSDK, Warning, TEXT("ReportMatchEnded: report failed (result %d): %s"),
						static_cast<int32>(R), *ServerMessage);
				}
			}
		}
		CoreRef->PendingEndedReports.Decrement(); // after the lock: CancelMatch waits on this, then takes it
	});
}

// ── FRC chat ────────────────────────────────────────────────────────────────
//
// One chat session per game instance, driven from the GAME THREAD by a 0.25s
// FTSTicker: it drains the WS sink's inbound frames into the chat handle, runs
// the ~25s keepalive, watches fsdk_chat_ready for state flips, and re-joins
// with backoff after a drop. The core lock is only ever TRY-locked here — a
// worker mid-join (blocking room-resolve HTTP) must never stall the game
// thread; undrained frames simply carry to the next tick in order.

/** Dispatch a channel join to its core wrapper. */
static fsdk_result FoundryFSDKChatJoinCall(fsdk_chat* Chat, fsdk_chat_channel Channel,
	const char* Key)
{
	switch (Channel)
	{
	case FSDK_CHAT_CHANNEL_PARTY: return fsdk_chat_join_party(Chat, Key);
	case FSDK_CHAT_CHANNEL_MATCH: return fsdk_chat_join_match(Chat, Key);
	case FSDK_CHAT_CHANNEL_TEAM:  return fsdk_chat_join_team(Chat, Key);
	default:                      return fsdk_chat_join_global(Chat, Key);
	}
}

/** Re-read the launcher's session token and install it on the core client. The 15-min daemon token
 *  expires mid-session; this is the ONE place it is re-minted (chat joins and every social call share
 *  it). WORKER THREAD ONLY (the pipe read blocks), and the CALLER HOLDS the core lock - the lock is the
 *  single flight: a second worker that also saw UNAUTHORIZED queues behind it and then runs with the
 *  fresh token, so a burst of 401s presents ONE re-mint, never a pipe read per call. Returns true when
 *  a fresh token is now installed. */
static bool FoundryFSDKRemintLauncherTokenLocked(
	const TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe>& CoreRef)
{
	FString Fresh;
	if (!FoundryFSDKReadLauncherToken(Fresh) || Fresh.IsEmpty())
	{
		return false;
	}
	const FTCHARToUTF8 FreshUtf8(*Fresh);
	if (fsdk_set_player_token(CoreRef->Client, FreshUtf8.Get()) != FSDK_OK)
	{
		return false;
	}
	UE_LOG(LogFoundryFSDK, Log, TEXT("Re-minted the launcher session token (the previous one expired)."));
	return true;
}

/** Run one core call under the core lock the CALLER holds; on UNAUTHORIZED with a re-mintable launcher
 *  session, re-mint ONCE and retry the call ONCE. A second UNAUTHORIZED is the real failure. Without
 *  this every social read went silently deaf ~15 min after launch (the stale token 401s, the caches
 *  keep their last values, and actions said "Sign in through the Foundry launcher first"). */
template <typename FCall>
static fsdk_result FoundryFSDKCallWithRemintLocked(
	const TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe>& CoreRef, bool bCanReHandoff, FCall&& Call)
{
	fsdk_result Result = Call();
	if (Result == FSDK_ERR_UNAUTHORIZED && bCanReHandoff
		&& FoundryFSDKRemintLauncherTokenLocked(CoreRef))
	{
		Result = Call();
	}
	return Result;
}

/** The ONE join path every channel routes through, with the launcher re-mint
 *  retry: run the channel's join and, on UNAUTHORIZED with a re-mintable
 *  launcher session, transparently re-mint the 15-min daemon token and retry
 *  ONCE. WORKER THREAD ONLY (the pipe read and the join's room-resolve HTTP
 *  both block); the CALLER HOLDS the core lock. Creates the chat handle on
 *  first use (any channel may be joined first - one socket regardless). */
static fsdk_result FoundryFSDKChatJoinLocked(
	const TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe>& CoreRef,
	fsdk_chat_channel Channel, const FString& Key, bool bCanReHandoff)
{
	if (CoreRef->Chat == nullptr)
	{
		const fsdk_result CreateResult = fsdk_chat_create(CoreRef->Client, &CoreRef->Chat);
		if (CreateResult != FSDK_OK)
		{
			return CreateResult;
		}
		fsdk_chat_set_message_callback(CoreRef->Chat,
			&FoundryFSDKChatMessageThunk, CoreRef.Get());
	}
	const FTCHARToUTF8 KeyUtf8(*Key);
	fsdk_result Result = FoundryFSDKChatJoinCall(CoreRef->Chat, Channel, KeyUtf8.Get());
	if (Result == FSDK_ERR_UNAUTHORIZED && bCanReHandoff)
	{
		// The 15-min daemon token expired mid-session: transparently re-mint
		// from the launcher and retry the join once. Worker thread - the pipe
		// read is allowed to block here.
		if (FoundryFSDKRemintLauncherTokenLocked(CoreRef))
		{
			Result = FoundryFSDKChatJoinCall(CoreRef->Chat, Channel, KeyUtf8.Get());
		}
	}
	return Result;
}

void UFoundryFSDKSubsystem::JoinGlobalChat(const FString& GameSlug)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr || GameSlug.IsEmpty())
	{
		OnChatStateChanged.Broadcast(false);
		return;
	}
	bChatDesired = true;
	ChatGameSlug = GameSlug;
	ChatRejoinStrikes = 0;
	NextChatRejoinTime = 0.0;
	if (!ChatTickHandle.IsValid())
	{
		ChatTickHandle = FTSTicker::GetCoreTicker().AddTicker(
			FTickerDelegate::CreateUObject(this, &UFoundryFSDKSubsystem::ChatDriverTick), 0.25f);
	}
	StartChatJoin();
}

void UFoundryFSDKSubsystem::StartChatJoin()
{
	if (bChatJoinInFlight)
	{
		return;
	}
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		return;
	}
	bChatJoinInFlight = true;

	// Route inbound frames/drops into the core state's queue BEFORE the join can
	// open the socket. Weak ref: a torn-down state just drops frames.
	TWeakPtr<FFsdkCoreState, ESPMode::ThreadSafe> WeakCore(CoreRef);
	FoundryFSDKSetWsSink(
		[WeakCore](const FString& Text)
		{
			if (TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> State = WeakCore.Pin())
			{
				FScopeLock QLock(&State->ChatQueueCS);
				State->ChatInbound.Add(Text);
			}
		},
		[WeakCore]()
		{
			if (TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> State = WeakCore.Pin())
			{
				FScopeLock QLock(&State->ChatQueueCS);
				State->bChatClosed = true;
			}
		});

	const FString Slug = ChatGameSlug;
	const bool bCanReHandoff = bLauncherSession;
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, Slug, bCanReHandoff, WeakThis]()
	{
		fsdk_result Result;
		{
			FScopeLock Lock(&CoreRef->CS);
			Result = FoundryFSDKChatJoinLocked(CoreRef, FSDK_CHAT_CHANNEL_GLOBAL,
				Slug, bCanReHandoff);
		}
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result]()
		{
			UFoundryFSDKSubsystem* Self = WeakThis.Get();
			if (Self == nullptr)
			{
				return;
			}
			Self->bChatJoinInFlight = false;
			if (Result != FSDK_OK)
			{
				// Ready never flipped — schedule the next attempt on the ladder.
				Self->ChatRejoinStrikes = FMath::Min(Self->ChatRejoinStrikes + 1, 5);
				Self->NextChatRejoinTime =
					FPlatformTime::Seconds() + static_cast<double>(1 << Self->ChatRejoinStrikes);
				UE_LOG(LogFoundryFSDK, Warning, TEXT("Chat join failed: %s (retrying)"),
					UTF8_TO_TCHAR(fsdk_result_str(Result)));
			}
		});
	});
}

void UFoundryFSDKSubsystem::JoinPartyChat(const FString& PartyId)
{
	StartChatSubscriptionJoin(EFoundryChatChannel::Party, PartyId);
}

void UFoundryFSDKSubsystem::JoinMatchChat(const FString& MatchId)
{
	StartChatSubscriptionJoin(EFoundryChatChannel::Match, MatchId);
}

void UFoundryFSDKSubsystem::JoinTeamChat(const FString& MatchId)
{
	StartChatSubscriptionJoin(EFoundryChatChannel::Team, MatchId);
}

void UFoundryFSDKSubsystem::StartChatSubscriptionJoin(EFoundryChatChannel Channel,
	const FString& Key)
{
	// Every non-global channel is a SUBSCRIPTION on the global chat's socket -
	// the join worker multiplexes it through the same handle (creating the
	// handle if this channel is joined first). No second connection ever.
	// Routes through the SAME launcher re-mint retry path as the global join.
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr || Key.IsEmpty())
	{
		BroadcastChatChannelState(Channel, false);
		return;
	}
	if (!ChatTickHandle.IsValid())
	{
		ChatTickHandle = FTSTicker::GetCoreTicker().AddTicker(
			FTickerDelegate::CreateUObject(this, &UFoundryFSDKSubsystem::ChatDriverTick), 0.25f);
	}
	const fsdk_chat_channel CoreChannel = ToCoreChatChannel(Channel);
	const bool bCanReHandoff = bLauncherSession;
	Async(EAsyncExecution::Thread, [CoreRef, CoreChannel, Key, bCanReHandoff]()
	{
		FScopeLock Lock(&CoreRef->CS);
		const fsdk_result Result =
			FoundryFSDKChatJoinLocked(CoreRef, CoreChannel, Key, bCanReHandoff);
		if (Result != FSDK_OK)
		{
			UE_LOG(LogFoundryFSDK, Warning, TEXT("Chat channel join failed: %s"),
				UTF8_TO_TCHAR(fsdk_result_str(Result)));
		}
	});
}

void UFoundryFSDKSubsystem::BroadcastChatChannelState(EFoundryChatChannel Channel, bool bReady)
{
	switch (Channel)
	{
	case EFoundryChatChannel::Party: OnPartyChatStateChanged.Broadcast(bReady); break;
	case EFoundryChatChannel::Match: OnMatchChatStateChanged.Broadcast(bReady); break;
	case EFoundryChatChannel::Team:  OnTeamChatStateChanged.Broadcast(bReady); break;
	default:                         OnChatStateChanged.Broadcast(bReady); break;
	}
}

void UFoundryFSDKSubsystem::LeavePartyChat()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid())
	{
		return;
	}
	Async(EAsyncExecution::Thread, [CoreRef]()
	{
		FScopeLock Lock(&CoreRef->CS);
		if (CoreRef->Chat != nullptr)
		{
			(void)fsdk_chat_leave_party(CoreRef->Chat);
		}
	});
}

void UFoundryFSDKSubsystem::LeaveMatchChat()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid())
	{
		return;
	}
	Async(EAsyncExecution::Thread, [CoreRef]()
	{
		FScopeLock Lock(&CoreRef->CS);
		if (CoreRef->Chat != nullptr)
		{
			(void)fsdk_chat_leave_match(CoreRef->Chat); // clears MATCH + TEAM
		}
	});
}

void UFoundryFSDKSubsystem::SendChatToChannel(EFoundryChatChannel Channel, const FString& Body)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->Chat == nullptr)
	{
		OnChatSendComplete.Broadcast(EFoundryFsdkResult::Unavailable);
		return;
	}
	const fsdk_chat_channel CoreChannel = ToCoreChatChannel(Channel);
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, CoreChannel, Body, WeakThis]()
	{
		fsdk_result Result;
		{
			FScopeLock Lock(&CoreRef->CS);
			Result = CoreRef->Chat != nullptr
				? fsdk_chat_send_channel(CoreRef->Chat, CoreChannel, TCHAR_TO_UTF8(*Body))
				: FSDK_ERR_UNAVAILABLE;
		}
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->OnChatSendComplete.Broadcast(ToBlueprintResult(Result));
			}
		});
	});
}

void UFoundryFSDKSubsystem::SendChat(const FString& Body)
{
	SendChatToChannel(EFoundryChatChannel::Global, Body);
}

void UFoundryFSDKSubsystem::LeaveChat()
{
	bChatDesired = false;
	bChatJoinInFlight = false;
	if (ChatTickHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(ChatTickHandle);
		ChatTickHandle.Reset();
	}
	FoundryFSDKClearWsSink();
	if (bChatReady)
	{
		bChatReady = false;
		OnChatStateChanged.Broadcast(false);
	}
	if (bPartyChatReady)
	{
		bPartyChatReady = false;
		OnPartyChatStateChanged.Broadcast(false);
	}
	if (bMatchChatReady)
	{
		bMatchChatReady = false;
		OnMatchChatStateChanged.Broadcast(false);
	}
	if (bTeamChatReady)
	{
		bTeamChatReady = false;
		OnTeamChatStateChanged.Broadcast(false);
	}
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid())
	{
		return;
	}
	Async(EAsyncExecution::Thread, [CoreRef]()
	{
		FScopeLock Lock(&CoreRef->CS);
		if (CoreRef->Chat != nullptr)
		{
			fsdk_chat_destroy(CoreRef->Chat); // closes the socket via the WS seam
			CoreRef->Chat = nullptr;
		}
	});
}

// ── In-game social (redacted reads + whisper over fid GameScope) ────────────
// Same worker-thread shape as the matchmaking calls: the core ABI is blocking
// HTTP, so every refresh runs off-thread and broadcasts back on the game
// thread. The server enforces the redaction - these can only ever read the
// friends list / own party and use the friends-only whisper surface.

void UFoundryFSDKSubsystem::RefreshFriends()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnFriendsUpdated.Broadcast(EFoundryFsdkResult::NotAuthenticated, {});
		return;
	}
	const bool bCanReHandoff = bLauncherSession;
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, bCanReHandoff, WeakThis]()
	{
		TArray<fsdk_friend> Buf;
		Buf.SetNum(64); // server caps friends at 50
		size_t Count = 0;
		fsdk_result Result;
		{
			FScopeLock Lock(&CoreRef->CS);
			Result = FoundryFSDKCallWithRemintLocked(CoreRef, bCanReHandoff, [&]()
			{
				return fsdk_social_friends(CoreRef->Client, Buf.GetData(),
					static_cast<size_t>(Buf.Num()), &Count);
			});
		}
		TArray<FFoundryFriend> Friends;
		Friends.Reserve(static_cast<int32>(Count));
		for (size_t i = 0; Result == FSDK_OK && i < Count; i++)
		{
			Friends.Add(FoundrySocialConvert::Friend(Buf[i]));
		}
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result, Friends = MoveTemp(Friends)]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->OnFriendsUpdated.Broadcast(ToBlueprintResult(Result), Friends);
			}
		});
	});
}

void UFoundryFSDKSubsystem::RefreshParty()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnPartyUpdated.Broadcast(EFoundryFsdkResult::NotAuthenticated, FFoundryParty());
		return;
	}
	const bool bCanReHandoff = bLauncherSession;
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, bCanReHandoff, WeakThis]()
	{
		fsdk_party Header;
		// A party can hold up to 16 rows (a game mode's cap); a short buffer would silently drop members.
		TArray<fsdk_party_member> Buf;
		Buf.SetNum(16);
		size_t Count = 0;
		fsdk_result Result;
		{
			FScopeLock Lock(&CoreRef->CS);
			Result = FoundryFSDKCallWithRemintLocked(CoreRef, bCanReHandoff, [&]()
			{
				return fsdk_social_party_info(CoreRef->Client, &Header, Buf.GetData(),
					static_cast<size_t>(Buf.Num()), &Count);
			});
		}
		FFoundryParty Party;
		if (Result == FSDK_OK)
		{
			FoundrySocialConvert::PartyHeader(Header, Party);
			Party.Members.Reserve(static_cast<int32>(Count));
			for (size_t i = 0; i < Count; i++)
			{
				Party.Members.Add(FoundrySocialConvert::Member(Buf[i]));
			}
		}
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result, Party = MoveTemp(Party)]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				const EFoundryFsdkResult BpResult = ToBlueprintResult(Result);
				Self->OnPartyUpdated.Broadcast(BpResult, Party);
				if (BpResult == EFoundryFsdkResult::Ok)
				{
					// Text-chat party auto-bind: this is the ONE choke point every
					// party-shape change lands on (CreateParty/AcceptPartyInvite/
					// DeclinePartyInvite/LeaveParty all chain an automatic
					// RefreshParty on success - see RunSocialAction's
					// bRefreshPartyOnOk).
					Self->ApplyTextChatPartyId(Party.PartyId);
				}
			}
		});
	});
}

void UFoundryFSDKSubsystem::RefreshPartyInvites()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnPartyInvitesUpdated.Broadcast(EFoundryFsdkResult::NotAuthenticated, {});
		return;
	}
	const bool bCanReHandoff = bLauncherSession;
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, bCanReHandoff, WeakThis]()
	{
		TArray<fsdk_party> Buf;
		Buf.SetNum(8);
		size_t Count = 0;
		fsdk_result Result;
		{
			FScopeLock Lock(&CoreRef->CS);
			Result = FoundryFSDKCallWithRemintLocked(CoreRef, bCanReHandoff, [&]()
			{
				return fsdk_social_party_invites(CoreRef->Client, Buf.GetData(),
					static_cast<size_t>(Buf.Num()), &Count);
			});
		}
		TArray<FFoundryParty> Invites;
		Invites.Reserve(static_cast<int32>(Count));
		for (size_t i = 0; Result == FSDK_OK && i < Count; i++)
		{
			FFoundryParty P;
			FoundrySocialConvert::PartyHeader(Buf[i], P);
			Invites.Add(MoveTemp(P));
		}
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result, Invites = MoveTemp(Invites)]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->OnPartyInvitesUpdated.Broadcast(ToBlueprintResult(Result), Invites);
			}
		});
	});
}

void UFoundryFSDKSubsystem::RefreshPendingRequests()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnPendingUpdated.Broadcast(EFoundryFsdkResult::NotAuthenticated, {});
		return;
	}
	const bool bCanReHandoff = bLauncherSession;
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, bCanReHandoff, WeakThis]()
	{
		TArray<fsdk_friend> Buf;
		Buf.SetNum(64);
		size_t Count = 0;
		fsdk_result Result;
		{
			FScopeLock Lock(&CoreRef->CS);
			Result = FoundryFSDKCallWithRemintLocked(CoreRef, bCanReHandoff, [&]()
			{
				return fsdk_social_pending(CoreRef->Client, Buf.GetData(),
					static_cast<size_t>(Buf.Num()), &Count);
			});
		}
		TArray<FFoundryFriend> Pending;
		Pending.Reserve(static_cast<int32>(Count));
		for (size_t i = 0; Result == FSDK_OK && i < Count; i++)
		{
			Pending.Add(FoundrySocialConvert::Friend(Buf[i]));
		}
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result, Pending = MoveTemp(Pending)]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->OnPendingUpdated.Broadcast(ToBlueprintResult(Result), Pending);
			}
		});
	});
}

void UFoundryFSDKSubsystem::RunSocialAction(const FString& Action, bool bRefreshPartyOnOk,
	TFunction<int32(FFsdkCoreState&)> Call)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnSocialActionComplete.Broadcast(EFoundryFsdkResult::NotAuthenticated, Action);
		return;
	}
	const bool bCanReHandoff = bLauncherSession;
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, bCanReHandoff, WeakThis, Action, bRefreshPartyOnOk,
		Call = MoveTemp(Call)]()
	{
		fsdk_result Result;
		FString ServerMessage;
		{
			FScopeLock Lock(&CoreRef->CS);
			// Re-mint + retry once on UNAUTHORIZED (every action here is a single idempotent-or-refused
			// request, so the retry cannot double an effect: a 401 means fid never ran it).
			Result = FoundryFSDKCallWithRemintLocked(CoreRef, bCanReHandoff, [&]()
			{
				return static_cast<fsdk_result>(Call(*CoreRef));
			});
			if (Result != FSDK_OK)
			{
				// The core keeps fid's sentence for the failed call; read it under the same lock.
				ServerMessage = UTF8_TO_TCHAR(fsdk_last_error_message(CoreRef->Client));
			}
		}
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result, Action, bRefreshPartyOnOk, ServerMessage]()
		{
			UFoundryFSDKSubsystem* Self = WeakThis.Get();
			if (Self == nullptr)
			{
				return;
			}
			Self->CachedLastSocialActionError = ServerMessage;
			Self->OnSocialActionComplete.Broadcast(ToBlueprintResult(Result), Action);
			if (bRefreshPartyOnOk && Result == FSDK_OK)
			{
				Self->RefreshParty();
			}
		});
	});
}

void UFoundryFSDKSubsystem::SendFriendRequest(const FString& Username)
{
	RunSocialAction(TEXT("friend.request"), false, [Username](FFsdkCoreState& State)
	{
		return (int32)fsdk_social_friend_request(State.Client, TCHAR_TO_UTF8(*Username));
	});
}

void UFoundryFSDKSubsystem::AcceptFriendRequest(const FString& RequesterFoundryId)
{
	RunSocialAction(TEXT("friend.accept"), false, [RequesterFoundryId](FFsdkCoreState& State)
	{
		return (int32)fsdk_social_friend_accept(State.Client, TCHAR_TO_UTF8(*RequesterFoundryId));
	});
}

void UFoundryFSDKSubsystem::RemoveFriend(const FString& FriendFoundryId)
{
	RunSocialAction(TEXT("friend.remove"), false, [FriendFoundryId](FFsdkCoreState& State)
	{
		return (int32)fsdk_social_friend_remove(State.Client, TCHAR_TO_UTF8(*FriendFoundryId));
	});
}

void UFoundryFSDKSubsystem::BlockPlayer(const FString& FoundryId)
{
	RunSocialAction(TEXT("friend.block"), false, [FoundryId](FFsdkCoreState& State)
	{
		return (int32)fsdk_social_friend_block(State.Client, TCHAR_TO_UTF8(*FoundryId));
	});
}

void UFoundryFSDKSubsystem::UnblockPlayer(const FString& FoundryId)
{
	RunSocialAction(TEXT("friend.unblock"), false, [FoundryId](FFsdkCoreState& State)
	{
		return (int32)fsdk_social_friend_unblock(State.Client, TCHAR_TO_UTF8(*FoundryId));
	});
}

void UFoundryFSDKSubsystem::RefreshBlocked()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnBlockedUpdated.Broadcast(EFoundryFsdkResult::NotAuthenticated, {});
		return;
	}
	const bool bCanReHandoff = bLauncherSession;
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, bCanReHandoff, WeakThis]()
	{
		TArray<fsdk_friend> Buf;
		Buf.SetNum(64);
		size_t Count = 0;
		fsdk_result Result;
		{
			FScopeLock Lock(&CoreRef->CS);
			Result = FoundryFSDKCallWithRemintLocked(CoreRef, bCanReHandoff, [&]()
			{
				return fsdk_social_blocked(CoreRef->Client, Buf.GetData(),
					static_cast<size_t>(Buf.Num()), &Count);
			});
		}
		// Presence is never reported for a block (fid sends empty strings) -
		// the converted row carries them default-empty.
		TArray<FFoundryFriend> Blocked;
		Blocked.Reserve(static_cast<int32>(Count));
		for (size_t i = 0; Result == FSDK_OK && i < Count; i++)
		{
			Blocked.Add(FoundrySocialConvert::Friend(Buf[i]));
		}
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result, Blocked = MoveTemp(Blocked)]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->OnBlockedUpdated.Broadcast(ToBlueprintResult(Result), Blocked);
			}
		});
	});
}

void UFoundryFSDKSubsystem::GetMyFriendCode()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnFriendCodeReady.Broadcast(EFoundryFsdkResult::NotAuthenticated, FString());
		return;
	}
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, WeakThis]()
	{
		char Code[24] = {0};
		fsdk_result Result;
		{
			FScopeLock Lock(&CoreRef->CS);
			Result = fsdk_social_friend_code(CoreRef->Client, Code, sizeof(Code));
		}
		const FString CodeStr = UTF8_TO_TCHAR(Code);
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result, CodeStr]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->OnFriendCodeReady.Broadcast(ToBlueprintResult(Result), CodeStr);
			}
		});
	});
}

void UFoundryFSDKSubsystem::RedeemFriendCode(const FString& Code)
{
	RunSocialAction(TEXT("code.redeem"), false, [Code](FFsdkCoreState& State)
	{
		return (int32)fsdk_social_redeem_code(State.Client, TCHAR_TO_UTF8(*Code));
	});
}

void UFoundryFSDKSubsystem::CreateParty()
{
	RunSocialAction(TEXT("party.create"), true, [](FFsdkCoreState& State)
	{
		char PartyId[64];
		return (int32)fsdk_social_party_create(State.Client, PartyId, sizeof(PartyId));
	});
}

void UFoundryFSDKSubsystem::InviteToParty(const FString& PartyId, const FString& Username)
{
	InviteToPartyForQueue(PartyId, Username, FString());
}

void UFoundryFSDKSubsystem::InviteToPartyForQueue(const FString& PartyId, const FString& Username,
	const FString& QueueKey)
{
	// A refresh follows: the pending row (and its expiry clock) is part of the roster.
	RunSocialAction(TEXT("party.invite"), true, [PartyId, Username, QueueKey](FFsdkCoreState& State)
	{
		return (int32)fsdk_social_party_invite_for_queue(State.Client,
			TCHAR_TO_UTF8(*PartyId), TCHAR_TO_UTF8(*Username),
			QueueKey.IsEmpty() ? nullptr : TCHAR_TO_UTF8(*QueueKey));
	});
}

void UFoundryFSDKSubsystem::InviteToPartyById(const FString& PartyId, const FString& FoundryId,
	const FString& QueueKey)
{
	RunSocialAction(TEXT("party.invite"), true, [PartyId, FoundryId, QueueKey](FFsdkCoreState& State)
	{
		return (int32)fsdk_social_party_invite_id_for_queue(State.Client,
			TCHAR_TO_UTF8(*PartyId), TCHAR_TO_UTF8(*FoundryId),
			QueueKey.IsEmpty() ? nullptr : TCHAR_TO_UTF8(*QueueKey));
	});
}

void UFoundryFSDKSubsystem::CancelPartyInvite(const FString& PartyId, const FString& FoundryId)
{
	RunSocialAction(TEXT("party.cancel_invite"), true, [PartyId, FoundryId](FFsdkCoreState& State)
	{
		return (int32)fsdk_social_party_cancel_invite(State.Client,
			TCHAR_TO_UTF8(*PartyId), TCHAR_TO_UTF8(*FoundryId));
	});
}

void UFoundryFSDKSubsystem::KickFromParty(const FString& PartyId, const FString& FoundryId)
{
	RunSocialAction(TEXT("party.kick"), true, [PartyId, FoundryId](FFsdkCoreState& State)
	{
		return (int32)fsdk_social_party_kick(State.Client,
			TCHAR_TO_UTF8(*PartyId), TCHAR_TO_UTF8(*FoundryId));
	});
}

void UFoundryFSDKSubsystem::RefreshPartyCap(const FString& QueueKey)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnPartyCapUpdated.Broadcast(EFoundryFsdkResult::NotAuthenticated, QueueKey, 0, 0);
		return;
	}
	const bool bCanReHandoff = bLauncherSession;
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, bCanReHandoff, QueueKey, WeakThis]()
	{
		int Cap = 0;
		int Team = 0;
		fsdk_result Result;
		{
			FScopeLock Lock(&CoreRef->CS);
			Result = FoundryFSDKCallWithRemintLocked(CoreRef, bCanReHandoff, [&]()
			{
				return fsdk_fmms_party_cap(CoreRef->Client, TCHAR_TO_UTF8(*QueueKey), &Cap, &Team);
			});
		}
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result, QueueKey, Cap, Team]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->OnPartyCapUpdated.Broadcast(ToBlueprintResult(Result), QueueKey,
					Result == FSDK_OK ? Cap : 0, Result == FSDK_OK ? Team : 0);
			}
		});
	});
}

void UFoundryFSDKSubsystem::AcceptPartyInvite(const FString& PartyId)
{
	RunSocialAction(TEXT("party.accept"), true, [PartyId](FFsdkCoreState& State)
	{
		return (int32)fsdk_social_party_accept(State.Client, TCHAR_TO_UTF8(*PartyId));
	});
}

void UFoundryFSDKSubsystem::DeclinePartyInvite(const FString& PartyId)
{
	RunSocialAction(TEXT("party.decline"), true, [PartyId](FFsdkCoreState& State)
	{
		return (int32)fsdk_social_party_decline(State.Client, TCHAR_TO_UTF8(*PartyId));
	});
}

void UFoundryFSDKSubsystem::LeaveParty(const FString& PartyId)
{
	RunSocialAction(TEXT("party.leave"), true, [PartyId](FFsdkCoreState& State)
	{
		return (int32)fsdk_social_party_leave(State.Client, TCHAR_TO_UTF8(*PartyId));
	});
}

void UFoundryFSDKSubsystem::SetPartyReady(const FString& PartyId, bool bReady)
{
	SetPartyReadyInGame(PartyId, bReady, FString());
}

void UFoundryFSDKSubsystem::SetPartyReadyInGame(const FString& PartyId, bool bReady, const FString& GameSlug)
{
	RunSocialAction(TEXT("party.ready"), true, [PartyId, bReady, GameSlug](FFsdkCoreState& State)
	{
		// Ready belongs to the GAME: the slug rides a ready=true. An empty slug sends fid the launcher-shaped
		// request on purpose (NULL) - fid refuses it and its sentence reaches the player via LastSocialActionError.
		const FTCHARToUTF8 SlugUtf8(*GameSlug);
		return (int32)fsdk_social_party_set_ready_in_game(State.Client, TCHAR_TO_UTF8(*PartyId), bReady ? 1 : 0,
			GameSlug.IsEmpty() ? nullptr : SlugUtf8.Get());
	});
}

void UFoundryFSDKSubsystem::SetPartyInMatch(const FString& PartyId, bool bInMatch)
{
	RunSocialAction(TEXT("party.in_match"), true, [PartyId, bInMatch](FFsdkCoreState& State)
	{
		return (int32)fsdk_social_party_set_in_match(State.Client, TCHAR_TO_UTF8(*PartyId), bInMatch ? 1 : 0);
	});
}

void UFoundryFSDKSubsystem::RequestToJoinParty(const FString& FriendFoundryId)
{
	// No RefreshParty chain: a request only stages a row on the FRIEND's party -
	// it never changes the caller's own party shape.
	RunSocialAction(TEXT("party.join_request"), false, [FriendFoundryId](FFsdkCoreState& State)
	{
		return (int32)fsdk_social_party_join_request(State.Client, TCHAR_TO_UTF8(*FriendFoundryId));
	});
}

void UFoundryFSDKSubsystem::RefreshPartyJoinRequests(const FString& PartyId)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnPartyJoinRequestsUpdated.Broadcast(EFoundryFsdkResult::NotAuthenticated, {});
		return;
	}
	const bool bCanReHandoff = bLauncherSession;
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, bCanReHandoff, PartyId, WeakThis]()
	{
		TArray<fsdk_friend> Buf;
		Buf.SetNum(64);
		size_t Count = 0;
		fsdk_result Result;
		{
			FScopeLock Lock(&CoreRef->CS);
			Result = FoundryFSDKCallWithRemintLocked(CoreRef, bCanReHandoff, [&]()
			{
				return fsdk_social_party_join_requests(CoreRef->Client, TCHAR_TO_UTF8(*PartyId),
					Buf.GetData(), static_cast<size_t>(Buf.Num()), &Count);
			});
		}
		TArray<FFoundryJoinRequest> Requests;
		Requests.Reserve(static_cast<int32>(Count));
		for (size_t i = 0; Result == FSDK_OK && i < Count; i++)
		{
			Requests.Add(FoundrySocialConvert::JoinRequest(Buf[i]));
		}
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result, Requests = MoveTemp(Requests)]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->OnPartyJoinRequestsUpdated.Broadcast(ToBlueprintResult(Result), Requests);
			}
		});
	});
}

void UFoundryFSDKSubsystem::AcceptPartyJoinRequest(const FString& PartyId, const FString& RequesterFoundryId)
{
	AcceptPartyJoinRequestForQueue(PartyId, RequesterFoundryId, FString());
}

void UFoundryFSDKSubsystem::AcceptPartyJoinRequestForQueue(const FString& PartyId,
	const FString& RequesterFoundryId, const FString& QueueKey)
{
	// Adds the member to the party I lead - same shape as AcceptPartyInvite.
	RunSocialAction(TEXT("party.join_accept"), true, [PartyId, RequesterFoundryId, QueueKey](FFsdkCoreState& State)
	{
		return (int32)fsdk_social_party_join_accept_for_queue(State.Client,
			TCHAR_TO_UTF8(*PartyId), TCHAR_TO_UTF8(*RequesterFoundryId),
			QueueKey.IsEmpty() ? nullptr : TCHAR_TO_UTF8(*QueueKey));
	});
}

void UFoundryFSDKSubsystem::DeclinePartyJoinRequest(const FString& PartyId, const FString& RequesterFoundryId)
{
	// Only deletes the pending request row - the party I lead is unchanged.
	RunSocialAction(TEXT("party.join_decline"), false, [PartyId, RequesterFoundryId](FFsdkCoreState& State)
	{
		return (int32)fsdk_social_party_join_decline(State.Client,
			TCHAR_TO_UTF8(*PartyId), TCHAR_TO_UTF8(*RequesterFoundryId));
	});
}

void UFoundryFSDKSubsystem::RefreshConversations()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnConversationsUpdated.Broadcast(EFoundryFsdkResult::NotAuthenticated, {});
		return;
	}
	const bool bCanReHandoff = bLauncherSession;
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, bCanReHandoff, WeakThis]()
	{
		TArray<fsdk_dm_conversation> Buf;
		Buf.SetNum(64);
		size_t Count = 0;
		fsdk_result Result;
		{
			FScopeLock Lock(&CoreRef->CS);
			Result = FoundryFSDKCallWithRemintLocked(CoreRef, bCanReHandoff, [&]()
			{
				return fsdk_dm_conversations(CoreRef->Client, Buf.GetData(),
					static_cast<size_t>(Buf.Num()), &Count);
			});
		}
		TArray<FFoundryDmConversation> Conversations;
		Conversations.Reserve(static_cast<int32>(Count));
		for (size_t i = 0; Result == FSDK_OK && i < Count; i++)
		{
			FFoundryDmConversation C;
			C.FoundryId = UTF8_TO_TCHAR(Buf[i].foundry_id);
			C.DisplayName = UTF8_TO_TCHAR(Buf[i].display_name);
			C.Presence = UTF8_TO_TCHAR(Buf[i].presence);
			C.LastBody = UTF8_TO_TCHAR(Buf[i].last_body);
			C.Unread = static_cast<int64>(Buf[i].unread);
			C.bLastFromMe = Buf[i].last_from_me != 0;
			Conversations.Add(MoveTemp(C));
		}
		AsyncTask(ENamedThreads::GameThread,
			[WeakThis, Result, Conversations = MoveTemp(Conversations)]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->OnConversationsUpdated.Broadcast(ToBlueprintResult(Result), Conversations);
			}
		});
	});
}

void UFoundryFSDKSubsystem::RefreshWhisperHistory(const FString& FriendFoundryId)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnWhisperHistoryUpdated.Broadcast(EFoundryFsdkResult::NotAuthenticated, FriendFoundryId, {});
		return;
	}
	const bool bCanReHandoff = bLauncherSession;
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, bCanReHandoff, FriendFoundryId, WeakThis]()
	{
		// fsdk_dm_message carries a 2KB body buffer - heap, never the stack.
		TArray<fsdk_dm_message> Buf;
		Buf.SetNum(64);
		size_t Count = 0;
		fsdk_result Result;
		{
			FScopeLock Lock(&CoreRef->CS);
			Result = FoundryFSDKCallWithRemintLocked(CoreRef, bCanReHandoff, [&]()
			{
				return fsdk_dm_history(CoreRef->Client, TCHAR_TO_UTF8(*FriendFoundryId),
					Buf.GetData(), static_cast<size_t>(Buf.Num()), &Count);
			});
		}
		TArray<FFoundryDmMessage> Messages;
		Messages.Reserve(static_cast<int32>(Count));
		for (size_t i = 0; Result == FSDK_OK && i < Count; i++)
		{
			FFoundryDmMessage M;
			M.Id = static_cast<int64>(Buf[i].id);
			M.bFromMe = Buf[i].from_me != 0;
			M.bUnsent = Buf[i].unsent != 0;
			M.Body = UTF8_TO_TCHAR(Buf[i].body);
			M.CreatedAt = UTF8_TO_TCHAR(Buf[i].created_at);
			Messages.Add(MoveTemp(M));
		}
		AsyncTask(ENamedThreads::GameThread,
			[WeakThis, Result, FriendFoundryId, Messages = MoveTemp(Messages)]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->OnWhisperHistoryUpdated.Broadcast(
					ToBlueprintResult(Result), FriendFoundryId, Messages);
			}
		});
	});
}

void UFoundryFSDKSubsystem::SendWhisper(const FString& FriendFoundryId, const FString& Body)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnWhisperSendComplete.Broadcast(EFoundryFsdkResult::NotAuthenticated);
		return;
	}
	const bool bCanReHandoff = bLauncherSession;
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, bCanReHandoff, FriendFoundryId, Body, WeakThis]()
	{
		fsdk_result Result;
		{
			FScopeLock Lock(&CoreRef->CS);
			// A 401 means fid never ran the send, so the one retry cannot double a whisper.
			Result = FoundryFSDKCallWithRemintLocked(CoreRef, bCanReHandoff, [&]()
			{
				return fsdk_dm_send(CoreRef->Client,
					TCHAR_TO_UTF8(*FriendFoundryId), TCHAR_TO_UTF8(*Body));
			});
		}
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->OnWhisperSendComplete.Broadcast(ToBlueprintResult(Result));
			}
		});
	});
}

void UFoundryFSDKSubsystem::MarkWhisperRead(const FString& FriendFoundryId)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		return;
	}
	const bool bCanReHandoff = bLauncherSession;
	Async(EAsyncExecution::Thread, [CoreRef, bCanReHandoff, FriendFoundryId]()
	{
		FScopeLock Lock(&CoreRef->CS);
		(void)FoundryFSDKCallWithRemintLocked(CoreRef, bCanReHandoff, [&]()
		{
			return fsdk_dm_mark_read(CoreRef->Client, TCHAR_TO_UTF8(*FriendFoundryId));
		});
	});
}

// ── FRC text chat ────────────────────────────────────────────────────────────

void UFoundryFSDKSubsystem::ConfigureTextChat(const FFoundryTextChatConfig& Config)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		UE_LOG(LogFoundryFSDK, Error, TEXT("ConfigureTextChat called before a client exists"));
		return;
	}

	if (!ChatTickHandle.IsValid())
	{
		ChatTickHandle = FTSTicker::GetCoreTicker().AddTicker(
			FTickerDelegate::CreateUObject(this, &UFoundryFSDKSubsystem::ChatDriverTick), 0.25f);
	}
	bTextChatConfigured = true;

	const bool bPlatform = Config.Mode == EFoundryTextChatMode::Platform;
	fsdk_textchat_config Cfg;
	fsdk_textchat_config_default(&Cfg);
	Cfg.mode = bPlatform ? FSDK_TEXTCHAT_MODE_PLATFORM : FSDK_TEXTCHAT_MODE_LOCAL;
	Cfg.history_lines = Config.HistoryLines;
	Cfg.whisper_poll_ms = Config.WhisperPollMs;
	Cfg.friends_refresh_ms = Config.FriendsRefreshMs;
	// bind[] left at the "use the preset" sentinel (fsdk_textchat_config_default
	// already zeroed it) - this slice exposes only the Mode preset, not a
	// per-channel override, to Blueprint.

	const bool bWantLogRoute = Config.bRouteSdkLogToSystem;

	// fsdk_textchat_create MAY block: in Platform mode, when the client is
	// already authenticated, it synchronously fetches the friends cache
	// (refresh_friends -> fsdk_social_friends) before returning. Run the whole
	// thing on a worker, matching every other core call that can touch the
	// network (InitializeClient is the one exception in this file, and it
	// never does I/O).
	Async(EAsyncExecution::Thread, [CoreRef, Cfg, bPlatform, bWantLogRoute]()
	{
		FScopeLock Lock(&CoreRef->CS);

		// Replacing an existing configuration: destroy the old handle FIRST -
		// it may currently own the FRC chat's message callback.
		if (CoreRef->TextChat != nullptr)
		{
			fsdk_textchat_destroy(CoreRef->TextChat);
			CoreRef->TextChat = nullptr;
		}

		fsdk_chat* ChatForCreate = nullptr;
		if (bPlatform)
		{
			// Reuse an existing chat handle (e.g. JoinGlobalChat already made
			// one) rather than creating a second - fsdk_textchat_create takes
			// over its message callback, and the room-pass-through re-install
			// below hands it right back so raw room consumers are unaffected.
			if (CoreRef->Chat == nullptr)
			{
				const fsdk_result ChatResult = fsdk_chat_create(CoreRef->Client, &CoreRef->Chat);
				if (ChatResult != FSDK_OK)
				{
					UE_LOG(LogFoundryFSDK, Error,
						TEXT("ConfigureTextChat: fsdk_chat_create failed: %s"),
						UTF8_TO_TCHAR(fsdk_result_str(ChatResult)));
					return;
				}
			}
			ChatForCreate = CoreRef->Chat;
		}

		fsdk_textchat* NewTc = nullptr;
		const fsdk_result Result =
			fsdk_textchat_create(CoreRef->Client, ChatForCreate, &Cfg, &NewTc);
		if (Result != FSDK_OK)
		{
			UE_LOG(LogFoundryFSDK, Error, TEXT("fsdk_textchat_create failed: %s"),
				UTF8_TO_TCHAR(fsdk_result_str(Result)));
			return;
		}
		CoreRef->TextChat = NewTc;
		fsdk_textchat_set_line_callback(NewTc, &FoundryFSDKTextChatLineThunk, CoreRef.Get());
		// fsdk_textchat_create took over ChatForCreate's message-callback slot
		// (fsdk_chat_set_message_callback is single-owner), so re-install the
		// SAME thunk + user_data the chat callback used as the room pass-
		// through: fsdk-core now hands every raw room message (all four
		// channels, before textchat records its own Party line) to this thunk
		// first, so OnChatMessage keeps firing exactly as it did before
		// ConfigureTextChat existed.
		if (ChatForCreate != nullptr)
		{
			fsdk_textchat_set_room_passthrough(NewTc, &FoundryFSDKChatMessageThunk, CoreRef.Get());
		}

		if (bWantLogRoute)
		{
			// Chain onto the module's existing UE_LOG sink (never replace it -
			// see FoundryFSDKSetAuxLogSink's doc comment). The subscriber can
			// fire from ANY thread (whatever thread produced the log line), so
			// it must not touch CoreRef->CS itself (this call already holds it
			// reentrantly on some platforms only) - dispatch a FRESH worker per
			// line instead, which safely re-acquires the lock from a new call
			// stack. WARN+ diagnostics are rare, so a worker per line is fine.
			TWeakPtr<FFsdkCoreState, ESPMode::ThreadSafe> WeakCore(CoreRef);
			const int32 MinLevel = static_cast<int32>(Cfg.log_sink_min_level);
			FoundryFSDKSetAuxLogSink([WeakCore, MinLevel](int32 Level, const FString& Message)
			{
				if (Level < MinLevel)
				{
					return;
				}
				TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> Pinned = WeakCore.Pin();
				if (!Pinned.IsValid())
				{
					return;
				}
				Async(EAsyncExecution::Thread, [Pinned, Level, Message]()
				{
					FScopeLock InnerLock(&Pinned->CS);
					if (Pinned->TextChat != nullptr)
					{
						(void)fsdk_textchat_system(Pinned->TextChat,
							static_cast<fsdk_log_level>(Level), TCHAR_TO_UTF8(*Message));
					}
				});
			});
		}
		else
		{
			FoundryFSDKClearAuxLogSink();
		}
	});
}

void UFoundryFSDKSubsystem::SubmitChatLine(const FString& Line)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->TextChat == nullptr)
	{
		OnChatLineSubmitted.Broadcast(EFoundryFsdkResult::NotAuthenticated);
		return;
	}
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, Line, WeakThis]()
	{
		// May block: the active channel's send can hit the network (a
		// Platform-bound Party send or a whisper).
		fsdk_result Result;
		{
			FScopeLock Lock(&CoreRef->CS);
			Result = CoreRef->TextChat != nullptr
				? fsdk_textchat_submit(CoreRef->TextChat, TCHAR_TO_UTF8(*Line))
				: FSDK_ERR_NOT_AUTHENTICATED;
		}
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				// A slash command may have staged an invocation synchronously
				// inside the submit call above - execute it now, on the game
				// thread, before reporting the submit itself as complete.
				Self->DrainPendingChatCommands();
				Self->OnChatLineSubmitted.Broadcast(ToBlueprintResult(Result));
			}
		});
	});
}

void UFoundryFSDKSubsystem::SetActiveChatChannel(EFoundryTextChatChannel Channel)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->TextChat == nullptr)
	{
		return;
	}
	ActiveChatChannelMirror = Channel; // optimistic - ChatDriverTick reconciles
	const fsdk_textchat_channel CoreChannel = ToCoreTextChatChannel(Channel);
	FScopeLock Lock(&CoreRef->CS); // no network - brief hold, matches PostSystemMessage
	(void)fsdk_textchat_set_active(CoreRef->TextChat, CoreChannel);
}

bool UFoundryFSDKSubsystem::GetWhisperTarget(FString& OutDisplayName, FString& OutFoundryId) const
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->TextChat == nullptr || !CoreRef->CS.TryLock())
	{
		return false;
	}
	char Id[64] = {0};
	char Name[128] = {0};
	const int Have = fsdk_textchat_whisper_target(CoreRef->TextChat, Id, sizeof(Id), Name, sizeof(Name));
	CoreRef->CS.Unlock();
	if (!Have)
	{
		return false;
	}
	OutFoundryId = UTF8_TO_TCHAR(Id);
	OutDisplayName = UTF8_TO_TCHAR(Name);
	return true;
}

void UFoundryFSDKSubsystem::SetWhisperTarget(const FString& FriendFoundryId, const FString& FriendDisplayName)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->TextChat == nullptr)
	{
		return;
	}
	if (!CoreRef->CS.TryLock())
	{
		// A worker holds the core (mid whisper-poll/send) - never block the game thread for this.
		// Stash it; ChatDriverTick applies it once the lock frees (ApplyPendingWhisperRequest).
		PendingWhisperTargetId = FriendFoundryId;
		PendingWhisperTargetName = FriendDisplayName;
		bHasPendingWhisperTarget = true;
		return;
	}
	const bool bOk = fsdk_textchat_set_whisper_target(CoreRef->TextChat, TCHAR_TO_UTF8(*FriendFoundryId), TCHAR_TO_UTF8(*FriendDisplayName)) == FSDK_OK;
	CoreRef->CS.Unlock();
	if (bOk)
	{
		ActiveChatChannelMirror = EFoundryTextChatChannel::Whisper; // optimistic - ChatDriverTick reconciles
		OnActiveChatChannelChanged.Broadcast(ActiveChatChannelMirror); // the direct path fires too now - see ApplyPendingWhisperRequest
	}
}

bool UFoundryFSDKSubsystem::SelectReplyTarget()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->TextChat == nullptr)
	{
		return false;
	}
	if (!CoreRef->CS.TryLock())
	{
		// Stashed and applied once the lock frees; the caller treats "true" as applied-or-queued
		// and re-syncs off OnActiveChatChannelChanged (fired either way).
		bPendingReplySelect = true;
		return true;
	}
	const bool bOk = fsdk_textchat_select_reply(CoreRef->TextChat) == FSDK_OK;
	CoreRef->CS.Unlock();
	if (bOk)
	{
		ActiveChatChannelMirror = EFoundryTextChatChannel::Whisper;
		OnActiveChatChannelChanged.Broadcast(ActiveChatChannelMirror);
	}
	return bOk;
}

void UFoundryFSDKSubsystem::ApplyPendingWhisperRequest(FFsdkCoreState& CoreState)
{
	// Called from ChatDriverTick with CoreState.CS ALREADY held (TryLock succeeded there) - never
	// takes the lock itself. Applies a request SetWhisperTarget/SelectReplyTarget stashed earlier
	// because a worker held the core at the time, and reports it so the caller force-broadcasts
	// OnActiveChatChannelChanged even when the channel ENUM doesn't change (e.g. already Whisper to
	// someone else - the TARGET changed and a subscriber's cached name/id must still re-sync).
	if (CoreState.TextChat == nullptr)
	{
		return;
	}
	if (bHasPendingWhisperTarget)
	{
		(void)fsdk_textchat_set_whisper_target(CoreState.TextChat, TCHAR_TO_UTF8(*PendingWhisperTargetId), TCHAR_TO_UTF8(*PendingWhisperTargetName));
		bHasPendingWhisperTarget = false;
		bForceActiveChannelBroadcast = true;
	}
	if (bPendingReplySelect)
	{
		(void)fsdk_textchat_select_reply(CoreState.TextChat);
		bPendingReplySelect = false;
		bForceActiveChannelBroadcast = true;
	}
}

void UFoundryFSDKSubsystem::GetChatHistory(EFoundryTextChatChannel Channel, bool bAllChannels,
	TArray<FFoundryChatLine>& OutLines)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->TextChat == nullptr)
	{
		return;
	}
	// TryLock, matching the chat driver tick: a worker may be mid-send/-poll
	// holding CS across a network call, and this can be called every frame a
	// panel is open - it must never stall the game thread. A missed attempt
	// leaves OutLines untouched; the caller's next call (next frame) reads
	// fresh data once the lock frees.
	if (!CoreRef->CS.TryLock())
	{
		return;
	}
	constexpr int32 MaxLines = 512;
	TArray<fsdk_textchat_line> Buf;
	Buf.SetNum(MaxLines);
	const size_t Count = fsdk_textchat_history(CoreRef->TextChat,
		bAllChannels ? -1 : static_cast<int>(ToCoreTextChatChannel(Channel)),
		Buf.GetData(), static_cast<size_t>(MaxLines));
	CoreRef->CS.Unlock();

	OutLines.Reset(static_cast<int32>(Count));
	for (size_t i = 0; i < Count; i++)
	{
		FFoundryChatLine L;
		L.Id = Buf[i].id;
		L.Channel = ToBlueprintTextChatChannel(Buf[i].channel);
		L.Kind = ToBlueprintChatLineKind(Buf[i].kind);
		L.FromFoundryId = UTF8_TO_TCHAR(Buf[i].from_foundry_id);
		L.FromName = UTF8_TO_TCHAR(Buf[i].from_name);
		L.PeerFoundryId = UTF8_TO_TCHAR(Buf[i].peer_foundry_id);
		L.PeerName = UTF8_TO_TCHAR(Buf[i].peer_name);
		L.Body = UTF8_TO_TCHAR(Buf[i].body);
		L.TimestampMs = static_cast<int64>(Buf[i].ts_ms);
		OutLines.Add(MoveTemp(L));
	}
}

void UFoundryFSDKSubsystem::PostSystemMessage(const FString& Text, bool bIsError)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->TextChat == nullptr)
	{
		return;
	}
	FScopeLock Lock(&CoreRef->CS); // no network - runs inline
	(void)fsdk_textchat_system(CoreRef->TextChat,
		bIsError ? FSDK_LOG_ERROR : FSDK_LOG_INFO, TCHAR_TO_UTF8(*Text));
}

void UFoundryFSDKSubsystem::SetWhisperPolling(bool bEnabled)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->TextChat == nullptr)
	{
		return;
	}
	FScopeLock Lock(&CoreRef->CS); // no network - just flips a flag/due-now bit
	fsdk_textchat_set_whisper_polling(CoreRef->TextChat, bEnabled ? 1 : 0);
}

void UFoundryFSDKSubsystem::InjectChatLine(EFoundryTextChatChannel Channel, const FString& FromName,
	const FString& FromFoundryId, const FString& Body)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->TextChat == nullptr)
	{
		return;
	}
	const fsdk_textchat_channel CoreChannel = ToCoreTextChatChannel(Channel);
	FScopeLock Lock(&CoreRef->CS); // no network - runs inline
	(void)fsdk_textchat_inject(CoreRef->TextChat, CoreChannel,
		TCHAR_TO_UTF8(*FromName), TCHAR_TO_UTF8(*FromFoundryId), TCHAR_TO_UTF8(*Body));
}

bool UFoundryFSDKSubsystem::RegisterChatCommand(const FString& Name, const FString& Help,
	const FFoundryChatCommandHandlerBP& Handler)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->TextChat == nullptr || !Handler.IsBound())
	{
		return false;
	}
	fsdk_result Result;
	{
		FScopeLock Lock(&CoreRef->CS); // no network - runs inline
		Result = fsdk_textchat_register_command(CoreRef->TextChat,
			TCHAR_TO_UTF8(*Name), TCHAR_TO_UTF8(*Help),
			&FoundryFSDKChatCommandThunk, CoreRef.Get());
	}
	if (Result != FSDK_OK)
	{
		return false;
	}
	ChatCommandHandlers.Add(Name.ToLower(), Handler);
	return true;
}

void UFoundryFSDKSubsystem::GetChatCommandCompletions(const FString& Prefix, TArray<FString>& OutNames)
{
	OutNames.Reset();
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->TextChat == nullptr)
	{
		return;
	}
	constexpr int32 MaxNames = 64;
	TArray<const char*> Buf;
	Buf.SetNum(MaxNames);
	size_t Count;
	{
		FScopeLock Lock(&CoreRef->CS); // no network - runs inline
		Count = fsdk_textchat_command_completions(CoreRef->TextChat,
			TCHAR_TO_UTF8(*Prefix), Buf.GetData(), static_cast<size_t>(MaxNames));
		// Copy the (SDK-owned) C strings to FStrings BEFORE releasing the lock -
		// their storage is only guaranteed valid "until the command table
		// changes", which a concurrent RegisterChatCommand could do the instant
		// this unlocks.
		OutNames.Reserve(static_cast<int32>(Count));
		for (size_t i = 0; i < Count; i++)
		{
			OutNames.Add(UTF8_TO_TCHAR(Buf[i]));
		}
	}
}

void UFoundryFSDKSubsystem::ApplyTextChatPartyId(const FString& NewPartyId)
{
	if (NewPartyId.Equals(TextChatPartyId, ESearchCase::CaseSensitive))
	{
		return;
	}
	TextChatPartyId = NewPartyId;
	if (!bTextChatConfigured)
	{
		return; // nothing to apply yet - ConfigureTextChat hasn't run
	}
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid())
	{
		return;
	}
	const FString PartyIdCopy = NewPartyId;
	Async(EAsyncExecution::Thread, [CoreRef, PartyIdCopy]()
	{
		// Platform binding joins/leaves the FRC PARTY room over the network;
		// HOST/LOCAL binding just remembers the id - either way this can only
		// safely run on a worker.
		FScopeLock Lock(&CoreRef->CS);
		if (CoreRef->TextChat != nullptr)
		{
			const FTCHARToUTF8 IdUtf8(*PartyIdCopy);
			(void)fsdk_textchat_set_party(CoreRef->TextChat,
				PartyIdCopy.IsEmpty() ? nullptr : IdUtf8.Get());
		}
	});
}

void UFoundryFSDKSubsystem::KickTextChatTick(int64 NowMs)
{
	if (bTextChatTickInFlight)
	{
		return;
	}
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid())
	{
		return;
	}
	bTextChatTickInFlight = true;
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, NowMs, WeakThis]()
	{
		{
			FScopeLock Lock(&CoreRef->CS);
			if (CoreRef->TextChat != nullptr)
			{
				// Ticks the FRC chat keepalive + auto-rejoin itself (do NOT
				// also call fsdk_chat_tick - see ChatDriverTick) and, while
				// SetWhisperPolling(true), the whisper poll + friends-cache
				// refresh - the reason this whole call lives on a worker.
				fsdk_textchat_tick(CoreRef->TextChat, static_cast<long long>(NowMs));
			}
		}
		AsyncTask(ENamedThreads::GameThread, [WeakThis]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->bTextChatTickInFlight = false;
			}
		});
	});
}

void UFoundryFSDKSubsystem::DrainPendingChatCommands()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid() || CoreRef->TextChat == nullptr)
	{
		return;
	}
	TArray<FFsdkCoreState::FStagedChatCommand> Pending;
	{
		FScopeLock Lock(&CoreRef->CS);
		Pending = MoveTemp(CoreRef->PendingChatCommands);
		CoreRef->PendingChatCommands.Reset();
	}
	for (const FFsdkCoreState::FStagedChatCommand& Cmd : Pending)
	{
		const FFoundryChatCommandHandlerBP* Handler = ChatCommandHandlers.Find(Cmd.Name.ToLower());
		if (Handler == nullptr || !Handler->IsBound())
		{
			continue;
		}
		const FString Response = Handler->Execute(Cmd.Args);
		if (Response.IsEmpty())
		{
			continue;
		}
		FScopeLock Lock(&CoreRef->CS); // no network - runs inline
		(void)fsdk_textchat_system(CoreRef->TextChat, FSDK_LOG_INFO, TCHAR_TO_UTF8(*Response));
	}
}

bool UFoundryFSDKSubsystem::ChatDriverTick(float /*DeltaSeconds*/)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core;
	if (!CoreRef.IsValid())
	{
		return true;
	}
	TArray<FString> Frames;
	bool bDropped = false;
	{
		FScopeLock QLock(&CoreRef->ChatQueueCS);
		Frames = MoveTemp(CoreRef->ChatInbound);
		CoreRef->ChatInbound.Reset();
		bDropped = CoreRef->bChatClosed;
		CoreRef->bChatClosed = false;
	}

	const int64 NowMs = static_cast<int64>(FPlatformTime::Seconds() * 1000.0);
	bool bReadyNow = bChatReady;
	bool bPartyReadyNow = bPartyChatReady;
	bool bMatchReadyNow = bMatchChatReady;
	bool bTeamReadyNow = bTeamChatReady;
	EFoundryTextChatChannel ActiveChannelNow = ActiveChatChannelMirror;
	if (CoreRef->CS.TryLock())
	{
		if (CoreRef->Chat != nullptr)
		{
			for (const FString& Frame : Frames)
			{
				fsdk_chat_on_ws_text(CoreRef->Chat, TCHAR_TO_UTF8(*Frame));
			}
			if (bDropped)
			{
				fsdk_chat_on_ws_closed(CoreRef->Chat);
			}
			// Once ConfigureTextChat owns this chat handle, fsdk_textchat_tick
			// ticks it internally (and can additionally block on the whisper
			// poll) - KickTextChatTick below drives that on a worker instead.
			// Calling fsdk_chat_tick here TOO would double-tick it.
			if (CoreRef->TextChat == nullptr)
			{
				fsdk_chat_tick(CoreRef->Chat, static_cast<long long>(NowMs));
			}
			bReadyNow = fsdk_chat_ready(CoreRef->Chat) != 0;
			bPartyReadyNow =
				fsdk_chat_channel_ready(CoreRef->Chat, FSDK_CHAT_CHANNEL_PARTY) != 0;
			bMatchReadyNow =
				fsdk_chat_channel_ready(CoreRef->Chat, FSDK_CHAT_CHANNEL_MATCH) != 0;
			bTeamReadyNow =
				fsdk_chat_channel_ready(CoreRef->Chat, FSDK_CHAT_CHANNEL_TEAM) != 0;
		}
		ApplyPendingWhisperRequest(*CoreRef);
		if (CoreRef->TextChat != nullptr)
		{
			// Cheap local read (no network) - catches a bare "/p" switching the
			// active channel INSIDE the core.
			ActiveChannelNow = ToBlueprintTextChatChannel(fsdk_textchat_active(CoreRef->TextChat));
		}
		CoreRef->CS.Unlock();
	}
	else if (!Frames.IsEmpty() || bDropped)
	{
		// A worker holds the core (join in flight): requeue IN ORDER for next tick.
		FScopeLock QLock(&CoreRef->ChatQueueCS);
		Frames.Append(MoveTemp(CoreRef->ChatInbound));
		CoreRef->ChatInbound = MoveTemp(Frames);
		CoreRef->bChatClosed |= bDropped;
		return true;
	}

	// Broadcast staged messages AFTER the core lock is released.
	if (!CoreRef->ChatMessages.IsEmpty())
	{
		TArray<FFsdkCoreState::FChatMsgCopy> Msgs = MoveTemp(CoreRef->ChatMessages);
		CoreRef->ChatMessages.Reset();
		for (const FFsdkCoreState::FChatMsgCopy& Msg : Msgs)
		{
			OnChatMessage.Broadcast(Msg.Channel, Msg.DisplayName, Msg.FoundryId, Msg.Body);
		}
	}
	if (!CoreRef->TextChatLines.IsEmpty())
	{
		TArray<FFsdkCoreState::FTextChatLineCopy> Lines = MoveTemp(CoreRef->TextChatLines);
		CoreRef->TextChatLines.Reset();
		for (const FFsdkCoreState::FTextChatLineCopy& L : Lines)
		{
			OnChatLine.Broadcast(L.Line);
		}
	}

	if (ActiveChannelNow != ActiveChatChannelMirror || bForceActiveChannelBroadcast)
	{
		ActiveChatChannelMirror = ActiveChannelNow;
		OnActiveChatChannelChanged.Broadcast(ActiveChatChannelMirror);
	}
	bForceActiveChannelBroadcast = false;

	if (bPartyReadyNow != bPartyChatReady)
	{
		bPartyChatReady = bPartyReadyNow;
		OnPartyChatStateChanged.Broadcast(bPartyChatReady);
	}

	if (bMatchReadyNow != bMatchChatReady)
	{
		bMatchChatReady = bMatchReadyNow;
		OnMatchChatStateChanged.Broadcast(bMatchChatReady);
	}

	if (bTeamReadyNow != bTeamChatReady)
	{
		bTeamChatReady = bTeamReadyNow;
		OnTeamChatStateChanged.Broadcast(bTeamChatReady);
	}

	if (bReadyNow != bChatReady)
	{
		bChatReady = bReadyNow;
		OnChatStateChanged.Broadcast(bChatReady);
		if (bChatReady)
		{
			ChatRejoinStrikes = 0;
		}
		else if (bChatDesired)
		{
			ChatRejoinStrikes = FMath::Min(ChatRejoinStrikes + 1, 5);
			NextChatRejoinTime =
				FPlatformTime::Seconds() + static_cast<double>(1 << ChatRejoinStrikes);
		}
	}

	// Auto-rejoin while the game still wants the room.
	if (bChatDesired && !bChatReady && !bChatJoinInFlight
		&& FPlatformTime::Seconds() >= NextChatRejoinTime)
	{
		StartChatJoin();
	}

	if (bTextChatConfigured)
	{
		KickTextChatTick(NowMs);
	}
	return true; // keep ticking
}

// ── FID auth ────────────────────────────────────────────────────────────────

TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> UFoundryFSDKSubsystem::EnsureClient()
{
	if (!Core.IsValid() || Core->Client == nullptr)
	{
		InitializeClient(TEXT("https://api.foundryplatform.app"));
	}
	return Core;
}

void UFoundryFSDKSubsystem::ApplyLoginResult(EFoundryFsdkResult Result, const FString& DisplayName,
                                             const FString& FoundryId, const FString& Username)
{
	bAutoLoginInFlight = false;
	const bool bStartup = bStartupAutoLoginInFlight;
	bStartupAutoLoginInFlight = false;
	if (Result == EFoundryFsdkResult::Ok)
	{
		bIsLoggedIn = true;
		CachedDisplayName = DisplayName;
		CachedFoundryId = FoundryId;
		CachedUsername = Username;
	}
	else if (bStartup && StartupAutoLoginRetriesLeft > 0
		&& (Result == EFoundryFsdkResult::Network || Result == EFoundryFsdkResult::Timeout))
	{
		// The first HTTPS request of a process can lose to a cold DNS/TLS path; a
		// startup sign-in retries a transient failure instead of greeting the player
		// with "sign-in failed". The retry broadcasts its own result.
		--StartupAutoLoginRetriesLeft;
		UE_LOG(LogFoundryFSDK, Warning, TEXT("Startup sign-in hit a transient %s - retrying in 2s"),
			*UEnum::GetValueAsString(Result));
		ScheduleStartupAutoLogin(2.0f);
		return;
	}
	OnLoginComplete.Broadcast(Result, DisplayName);
}

void UFoundryFSDKSubsystem::ScheduleStartupAutoLogin(float DelaySeconds)
{
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	StartupAutoLoginTickHandle = FTSTicker::GetCoreTicker().AddTicker(
		FTickerDelegate::CreateLambda([WeakThis](float) -> bool
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->StartupAutoLoginTickHandle.Reset();
				if (Self->StartAutoLogin())
				{
					Self->bStartupAutoLoginInFlight = true;
				}
			}
			return false; // one-shot
		}),
		DelaySeconds);
}

#if FOUNDRY_FSDK_FID_AUTH

void UFoundryFSDKSubsystem::Login(const FString& EmailOrUsername, const FString& Password, bool bRememberMe)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnLoginComplete.Broadcast(EFoundryFsdkResult::Internal, FString());
		return;
	}

	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	const FString Eou = EmailOrUsername;     // deep copies for the worker
	const FString Pw = Password;             // player's own password; transient, never logged
	const int RememberInt = bRememberMe ? 1 : 0;

	Async(EAsyncExecution::Thread, [CoreRef, WeakThis, Eou, Pw, RememberInt]()
	{
		fsdk_result R;
		FString DisplayName, FoundryId, Username;
		{
			FScopeLock Lock(&CoreRef->CS);
			const FTCHARToUTF8 EouUtf8(*Eou);
			const FTCHARToUTF8 PwUtf8(*Pw);
			R = fsdk_login(CoreRef->Client, EouUtf8.Get(), PwUtf8.Get(), RememberInt);
			if (R == FSDK_OK)
			{
				fsdk_session S;
				if (fsdk_current_session(CoreRef->Client, &S) == FSDK_OK)
				{
					DisplayName = UTF8_TO_TCHAR(S.display_name);
					FoundryId = UTF8_TO_TCHAR(S.foundry_id);
					Username = UTF8_TO_TCHAR(S.username);
				}
			}
		}
		const EFoundryFsdkResult Result = ToBlueprintResult(R);
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result, DisplayName, FoundryId, Username]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->ApplyLoginResult(Result, DisplayName, FoundryId, Username);
			}
		});
	});
}

void UFoundryFSDKSubsystem::Refresh()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnLoginComplete.Broadcast(EFoundryFsdkResult::NotAuthenticated, FString());
		return;
	}

	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, WeakThis]()
	{
		fsdk_result R;
		FString DisplayName, FoundryId, Username;
		{
			FScopeLock Lock(&CoreRef->CS);
			R = fsdk_refresh(CoreRef->Client);
			if (R == FSDK_OK)
			{
				fsdk_session S;
				if (fsdk_current_session(CoreRef->Client, &S) == FSDK_OK)
				{
					DisplayName = UTF8_TO_TCHAR(S.display_name);
					FoundryId = UTF8_TO_TCHAR(S.foundry_id);
					Username = UTF8_TO_TCHAR(S.username);
				}
			}
		}
		const EFoundryFsdkResult Result = ToBlueprintResult(R);
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result, DisplayName, FoundryId, Username]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->ApplyLoginResult(Result, DisplayName, FoundryId, Username);
			}
		});
	});
}

void UFoundryFSDKSubsystem::TryResumeSession()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		ApplyLoginResult(EFoundryFsdkResult::NotAuthenticated, FString(), FString());
		return;
	}

	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, WeakThis, Serial = SteamLoginSerial]()
	{
		fsdk_result R;
		FString DisplayName, FoundryId, Username;
		{
			FScopeLock Lock(&CoreRef->CS);
			R = fsdk_try_resume(CoreRef->Client);
			if (R == FSDK_OK)
			{
				fsdk_session S;
				if (fsdk_current_session(CoreRef->Client, &S) == FSDK_OK)
				{
					DisplayName = UTF8_TO_TCHAR(S.display_name);
					FoundryId = UTF8_TO_TCHAR(S.foundry_id);
					Username = UTF8_TO_TCHAR(S.username);
				}
			}
		}
		const EFoundryFsdkResult Result = ToBlueprintResult(R);
		AsyncTask(ENamedThreads::GameThread, [WeakThis, Result, DisplayName, FoundryId, Username, Serial]()
		{
			UFoundryFSDKSubsystem* Self = WeakThis.Get();
			if (Self != nullptr && Self->SteamLoginSerial == Serial)
			{
				Self->ApplyLoginResult(Result, DisplayName, FoundryId, Username);
			}
		});
	});
}

void UFoundryFSDKSubsystem::Logout()
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = Core; // nothing to revoke if no client
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		bIsLoggedIn = false;
		CachedDisplayName.Empty();
		CachedFoundryId.Empty();
		CachedUsername.Empty();
		OnLoggedOut.Broadcast();
		return;
	}

	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, WeakThis]()
	{
		{
			FScopeLock Lock(&CoreRef->CS);
			fsdk_logout(CoreRef->Client);
		}
		AsyncTask(ENamedThreads::GameThread, [WeakThis]()
		{
			if (UFoundryFSDKSubsystem* Self = WeakThis.Get())
			{
				Self->bIsLoggedIn = false;
				Self->CachedDisplayName.Empty();
				Self->CachedFoundryId.Empty();
				Self->CachedUsername.Empty();
				Self->OnLoggedOut.Broadcast();
			}
		});
	});
}

#else // !FOUNDRY_FSDK_FID_AUTH - default (launcher) build: inert stubs, no login machinery

void UFoundryFSDKSubsystem::Login(const FString& /*EmailOrUsername*/, const FString& /*Password*/, bool /*bRememberMe*/)
{
	// FID-embedded auth is not compiled in this build; the default path is the
	// launcher handoff (AutoLoginFromLauncher). No fsdk_login machinery shipped.
	ApplyLoginResult(EFoundryFsdkResult::NotImplemented, FString(), FString());
}

void UFoundryFSDKSubsystem::Refresh()
{
	ApplyLoginResult(EFoundryFsdkResult::NotImplemented, FString(), FString());
}

void UFoundryFSDKSubsystem::TryResumeSession()
{
	ApplyLoginResult(EFoundryFsdkResult::NotImplemented, FString(), FString());
}

void UFoundryFSDKSubsystem::Logout()
{
	OnLoggedOut.Broadcast();
}

#endif // FOUNDRY_FSDK_FID_AUTH

void UFoundryFSDKSubsystem::AutoLoginFromLauncher()
{
	StartAutoLogin();
}

bool UFoundryFSDKSubsystem::StartAutoLogin()
{
	// DEFAULT sign-in: read a scoped match token from the launcher session daemon
	// (FOUNDRY_IPC) on a worker, then authenticate on the game thread. No handoff ->
	// fail fast (NotAuthenticated); the menu surfaces "sign in through the launcher".
	// One attempt at a time: a call while one is in flight is a no-op (that attempt's
	// OnLoginComplete reaches everyone bound by then). A call after completion runs
	// again - cheap, and a launcher session gets a fresh token that way.
	if (bAutoLoginInFlight)
	{
		return false;
	}
	bAutoLoginInFlight = true;
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [WeakThis, Serial = SteamLoginSerial]()
	{
		FString Token;
		const bool bGot = FoundryFSDKReadLauncherToken(Token) && !Token.IsEmpty();
		AsyncTask(ENamedThreads::GameThread, [WeakThis, bGot, Token, Serial]()
		{
			UFoundryFSDKSubsystem* Self = WeakThis.Get();
			if (Self == nullptr || Self->SteamLoginSerial != Serial) // LoginWithSteam took over
			{
				return;
			}
			if (bGot)
			{
				// A daemon-minted token is short-lived AND re-mintable: remember the
				// source so long-lived surfaces (the chat socket) can transparently
				// re-handoff when it expires mid-session.
				Self->bLauncherSession = true;
				Self->SetPlayerToken(Token); // sets logged-in + broadcasts OnLoginComplete(Ok)
			}
			else
			{
#if FOUNDRY_FSDK_FID_AUTH
				// No launcher handoff (the editor, a bare exe). A build that carries FID
				// auth (every non-Shipping build) resumes the session the developer
				// persisted ONCE with the console's `foundry login` (OS keyring) - sign in
				// once per machine, not once per editor start. Nothing persisted ->
				// NotAuthenticated, exactly as before.
				Self->TryResumeSession();
#else
				Self->ApplyLoginResult(EFoundryFsdkResult::NotAuthenticated, FString(), FString());
#endif
			}
		});
	});
	return true;
}

void UFoundryFSDKSubsystem::SetPlayerToken(const FString& PlayerToken)
{
	// BYO identity: set the token + authenticated under the lock (no network), then
	// BEST-EFFORT fetch the platform identity snapshot on a worker so the login
	// broadcast carries the player's real display name (the launcher-handoff path
	// used to broadcast an empty name -> games showed a placeholder). A token FID
	// doesn't recognize (true BYO) just fails the probe and broadcasts Ok with an
	// empty name - exactly the old behavior.
	StopSteamSession(); // this token replaces a Steam sign-in
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		ApplyLoginResult(EFoundryFsdkResult::Internal, FString(), FString());
		return;
	}
	fsdk_result R;
	{
		FScopeLock Lock(&CoreRef->CS);
		const FTCHARToUTF8 TokenUtf8(*PlayerToken);
		R = fsdk_set_player_token(CoreRef->Client, TokenUtf8.Get());
	}
	if (R != FSDK_OK)
	{
		ApplyLoginResult(ToBlueprintResult(R), FString(), FString());
		return;
	}

	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread, [CoreRef, WeakThis, Serial = SteamLoginSerial]()
	{
		FString DisplayName, FoundryId, Username;
		{
			FScopeLock Lock(&CoreRef->CS);
			if (fsdk_refresh_session(CoreRef->Client) == FSDK_OK)
			{
				fsdk_session S;
				if (fsdk_current_session(CoreRef->Client, &S) == FSDK_OK)
				{
					DisplayName = UTF8_TO_TCHAR(S.display_name);
					FoundryId = UTF8_TO_TCHAR(S.foundry_id);
					Username = UTF8_TO_TCHAR(S.username);
				}
			}
		}
		AsyncTask(ENamedThreads::GameThread, [WeakThis, DisplayName, FoundryId, Username, Serial]()
		{
			UFoundryFSDKSubsystem* Self = WeakThis.Get();
			if (Self != nullptr && Self->SteamLoginSerial == Serial)
			{
				Self->ApplyLoginResult(EFoundryFsdkResult::Ok, DisplayName, FoundryId, Username);
			}
		});
	});
}

void UFoundryFSDKSubsystem::SetSteamPlayerToken(const FString& Token, TFunction<void(bool bSet)> OnDone)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		OnDone(false);
		return;
	}
	TWeakObjectPtr<UFoundryFSDKSubsystem> WeakThis(this);
	Async(EAsyncExecution::Thread,
		[CoreRef, WeakThis, Token, Epoch = SteamEpoch, Expected = SteamEpoch->GetValue(),
		 OnDone = MoveTemp(OnDone)]() mutable
	{
		bool bSet = false;
		{
			FScopeLock Lock(&CoreRef->CS);
			// A newer sign-in bumps the epoch BEFORE it takes this lock: never overwrite its token.
			if (Epoch->GetValue() == Expected)
			{
				const FTCHARToUTF8 TokenUtf8(*Token);
				bSet = fsdk_set_player_token(CoreRef->Client, TokenUtf8.Get()) == FSDK_OK;
			}
		}
		AsyncTask(ENamedThreads::GameThread, [WeakThis, bSet, OnDone = MoveTemp(OnDone)]()
		{
			if (WeakThis.IsValid())
			{
				OnDone(bSet);
			}
		});
	});
}

#if FOUNDRY_FSDK_FID_AUTH
void UFoundryFSDKSubsystem::SetAuthBaseUrl(const FString& AuthBaseUrl)
{
	TSharedPtr<FFsdkCoreState, ESPMode::ThreadSafe> CoreRef = EnsureClient();
	if (!CoreRef.IsValid() || CoreRef->Client == nullptr)
	{
		return;
	}
	FScopeLock Lock(&CoreRef->CS);
	const FTCHARToUTF8 BaseUtf8(*AuthBaseUrl);
	fsdk_set_auth_base(CoreRef->Client, BaseUtf8.Get());
}
#else // !FOUNDRY_FSDK_FID_AUTH
void UFoundryFSDKSubsystem::SetAuthBaseUrl(const FString& /*AuthBaseUrl*/) {}
#endif // FOUNDRY_FSDK_FID_AUTH
