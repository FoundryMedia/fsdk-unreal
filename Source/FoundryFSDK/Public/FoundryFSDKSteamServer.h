// Copyright Foundry Media. Types for the Steam join proof (FFoundryFSDKServer::ValidateSteamPlayer).
// Server-only, like FoundryFSDKServer.h, which includes this.

#pragma once

#include "CoreMinimal.h"

#if UE_SERVER

/** What ValidateSteamPlayer found. The identity fields come from the verified match token. */
struct FFoundrySteamJoinResult
{
	bool bSuccess = false;
	FString Error;           // why the join is refused; safe to show the player
	FString FoundryId;       // the match token's subject
	FString MatchId;
	FString DisplayName;     // signed claim, may be empty
	int32 Team = -1;         // signed claim, -1 when absent
	uint64 SteamId = 0;      // 0 for a player who did not sign in with Steam
	uint64 OwnerSteamId = 0; // differs from SteamId when the game is borrowed (Family Sharing)
};

DECLARE_DELEGATE_OneParam(FFoundrySteamJoinComplete, const FFoundrySteamJoinResult& /*Result*/);

/** Steam withdrew a session it had accepted (ticket cancelled, ban, lost license): remove the player. */
DECLARE_MULTICAST_DELEGATE_TwoParams(FFoundrySteamSessionRevoked, uint64 /*SteamId*/, const FString& /*Reason*/);

#endif // UE_SERVER
