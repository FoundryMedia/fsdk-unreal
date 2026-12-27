// Copyright Foundry Media. Server-side FoundryFSDK facade (dedicated server only).
//
// Wraps fsdk-core's SERVER C ABI (Agones lifecycle + match-token admission gate)
// for the dedicated game server. Driven from the game's authoritative server code
// (e.g. the GameMode): create at startup, GetBindingAndReady, Health on a timer,
// ValidatePlayer on each join (PreLogin), Shutdown on teardown.
//
// SERVER-ONLY: the whole class is gated behind UE_SERVER so it is absent from the
// player/client/editor binary. The match-token VERIFY logic and OpenSSL never ship
// to players. The only credential involved is the player's FID-signed match token,
// which the server VALIDATES (it mints nothing). See .claude/rules/fsdk-security.md
// and ../../fsdk-core/SECURITY.md.

#pragma once

#include "CoreMinimal.h"
#include "FoundryFSDKSteamServer.h"

#if UE_SERVER

// Opaque holder for the fsdk-core server handle (defined in the .cpp so this public
// header never leaks the C ABI).
struct FFsdkServerState;

class FOUNDRYFSDK_API FFoundryFSDKServer
{
public:
	/**
	 * Create the server handle, install the OpenSSL RS256 verifier pointed at
	 * <AuthBaseUrl>/.well-known/jwks.json, and pre-warm the JWKS cache.
	 * @param AgonesAddr  Agones SDK sidecar HTTP gateway base (empty -> the Agones
	 *                    default http://127.0.0.1:9358).
	 * @param AuthBaseUrl auth-efga base URL whose JWKS verifies match tokens.
	 * @return the server facade, or nullptr on failure.
	 */
	static TUniquePtr<FFoundryFSDKServer> Create(const FString& AgonesAddr, const FString& AuthBaseUrl);

	~FFoundryFSDKServer();

	FFoundryFSDKServer(const FFoundryFSDKServer&) = delete;
	FFoundryFSDKServer& operator=(const FFoundryFSDKServer&) = delete;

	/** Read this box's match binding from the sidecar (latches the bound match id so
	 *  ValidatePlayer can enforce it), then signal Agones Ready. Returns Ready's ok. */
	bool GetBindingAndReady();

	/**
	 * Agones Health() ping + occupancy report; call on a fixed interval.
	 * NumPlayers is the current connected player count. Reporting it is what ARMS
	 * the SDK's default-ON idle-empty auto-drain (an ALLOCATED server that sits
	 * empty past the policy window winds itself down - leak protection for every
	 * game with zero extra code) and is the future CCU telemetry seam. -1 (the
	 * default) = unreported, which keeps the idle policy disarmed (fail-safe:
	 * an unknown occupancy never idle-exits the server).
	 */
	void Health(int32 NumPlayers = -1);

	/**
	 * Configure the idle-empty auto-drain policy. Default is ON: 300s,
	 * allocated-only - call this only to override. IdleSeconds <= 0 disables it.
	 * Keep bRequireAllocated true: a warm Ready replica is always empty and must
	 * never idle-exit (the fleet would churn forever).
	 */
	void SetIdlePolicy(float IdleSeconds, bool bRequireAllocated = true);

	/**
	 * True once this server is winding down (platform drain OR the idle policy
	 * tripping) AND the last reported occupancy was 0. Poll on the Health cadence;
	 * on true, stop the match and request engine exit - the HOST owns process
	 * lifetime (the SDK never exits the process); Agones Shutdown fires from your
	 * teardown path (EndPlay -> Shutdown()). Never true while occupancy is
	 * unreported (call Health(NumPlayers) to arm it).
	 */
	bool ShouldExit();

	/**
	 * True once the platform asked this server to DRAIN (a customer/operator clicked Drain: the
	 * fcg/drain annotation is stamped on this GameServer). Latched - once true, stays true. The
	 * game should stop admitting players and call Shutdown once the session empties; the platform
	 * hard-stops a non-compliant server after a grace window. Poll on the Health cadence.
	 */
	bool IsDrainRequested();

	/**
	 * True once a match has been PLACED on this server (Agones state Allocated). Pure latch read -
	 * fed by the same sidecar polls as IsDrainRequested. Gates idle-empty auto-shutdown: a warm
	 * Ready replica is always empty and must never idle-exit.
	 */
	bool IsAllocated();

	/**
	 * Validate a joining player's match token (the admission gate). Returns true to
	 * ADMIT (fills OutFoundryId / OutMatchId with the verified identity); false to
	 * DROP (bad signature, expired, wrong audience/match, or no verifier).
	 *
	 * A Steam player whose SteamID is only claimed (subject "steam:<id>~<nonce>") is DROPPED too, unless
	 * ValidateSteamPlayer has had Steam accept that exact subject and the session is still held. All three
	 * overloads apply this. Admit such players from PreLoginAsync with ValidateSteamPlayer.
	 */
	bool ValidatePlayer(const FString& MatchToken, FString& OutFoundryId, FString& OutMatchId);

	/** ValidatePlayer + the token's SIGNED display_name claim (empty when absent - BYO/older
	 *  tokens). The trusted nametag/join-message source; prefer it over any client-sent name. */
	bool ValidatePlayer(const FString& MatchToken, FString& OutFoundryId, FString& OutMatchId,
	                    FString& OutDisplayName);

	/** ValidatePlayer + the token's SIGNED team claim (the matchmaker's team index; -1 when
	 *  absent - BYO/legacy matches). The trusted team-seating source; never accept a
	 *  client-supplied team. */
	bool ValidatePlayer(const FString& MatchToken, FString& OutFoundryId, FString& OutMatchId,
	                    FString& OutDisplayName, int32& OutTeam);

	/** Agones Shutdown(); the orchestrator reclaims the box. */
	void Shutdown();

	// ── Steam sign-in (bodies in FoundryFSDKSteamServer.cpp) ────────────────────

	/**
	 * ValidatePlayer plus, for a player who signed in with Steam (subject "steam:..."), Steam's own proof:
	 * BeginAuthSession for exactly that SteamID, then wait for Steam's answer. Use it from PreLoginAsync.
	 * Completion runs exactly once, on the game thread; for a non-Steam player it runs before this returns.
	 *
	 * @param SteamTicketHex the client's ?steamticket= URL option (ignored for a non-Steam player).
	 * @param TimeoutSeconds how long to wait for Steam before refusing.
	 * @param JoinTimeoutSeconds how long an accepted player has to reach ConfirmPlayerJoined before the
	 *        Steam session is ended, so a join that never completes cannot keep the SteamID locked out.
	 *        It covers the client's map load: ValidatePlayer (InitNewPlayer) refuses a claimed subject
	 *        once it has run out.
	 */
	void ValidateSteamPlayer(const FString& MatchToken, const FString& SteamTicketHex,
	                         FFoundrySteamJoinComplete Completion, float TimeoutSeconds = 10.0f,
	                         float JoinTimeoutSeconds = 90.0f);

	/** The accepted player is in the game and Logout will run for them: call from PostLogin. False when there
	 *  is no session to keep (the join window already closed, or SteamId is 0). */
	bool ConfirmPlayerJoined(uint64 SteamId);

	/** End the player's Steam session. Call from Logout; 0 (not a Steam player) is ignored. */
	void NotifyPlayerLeft(uint64 SteamId);

	/** The SteamID in a match token subject (FoundryId), or 0 when the player is not a Steam player. */
	static uint64 ParseSteamId(const FString& FoundryId);

	/** Fires when Steam withdraws a player it had accepted. */
	FFoundrySteamSessionRevoked& OnSteamSessionRevoked();

private:
	FFoundryFSDKServer() = default;

	class FFoundrySteamSessions& EnsureSteamSessions();
	/** The signature/expiry/match check alone, without the claimed-Steam-identity gate. */
	bool ValidateMatchToken(const FString& MatchToken, FString& OutFoundryId, FString& OutMatchId,
	                        FString& OutDisplayName, int32& OutTeam);
	/** Why Subject may not be admitted on its match token alone; empty when it may. */
	FString SteamRefusal(const FString& Subject) const;

	FFsdkServerState* State = nullptr;
	TSharedPtr<class FFoundrySteamSessions, ESPMode::ThreadSafe> SteamSessions;
};

#endif // UE_SERVER
