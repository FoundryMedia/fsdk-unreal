// Copyright Foundry Media. The pure parts of Steam sign-in: no Steamworks, no OnlineSubsystem, so the client,
// the dedicated server and the automation tests share one reading of subjects, tickets and URL options.

#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "Misc/Base64.h"
#include "Misc/Parse.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

namespace FoundrySteamUtil
{
	/** The exchange endpoint's ticket limit, in hex characters. */
	constexpr int32 MaxTicketHexChars = 5120;

	inline bool IsSteamSubject(const FString& Subject)
	{
		return Subject.StartsWith(TEXT("steam:"), ESearchCase::CaseSensitive);
	}

	/** "steam:<id>~<nonce>": the SteamID is only the client's claim until Steam proves it at join. */
	inline bool IsClaimedSteamSubject(const FString& Subject)
	{
		return IsSteamSubject(Subject) && Subject.Contains(TEXT("~"));
	}

	/**
	 * Whether a verified match token alone may admit its subject. HeldSubject is the subject of the session
	 * Steam has accepted and this server still holds for that SteamID, empty when there is none.
	 */
	inline bool MayAdmitSubject(const FString& Subject, const FString& HeldSubject)
	{
		return !IsClaimedSteamSubject(Subject) || HeldSubject.Equals(Subject, ESearchCase::CaseSensitive);
	}

	/**
	 * "steam:<17 digits>" (Steam verified it) or "steam:<17 digits>~<nonce>" (claimed; proven at join).
	 * False, with OutSteamId 0, for anything else.
	 */
	inline bool ParseSteamId(const FString& Subject, uint64& OutSteamId)
	{
		constexpr int32 PrefixLen = 6;
		constexpr int32 DigitCount = 17;
		OutSteamId = 0;
		if (!IsSteamSubject(Subject) || Subject.Len() < PrefixLen + DigitCount)
		{
			return false;
		}
		uint64 Id = 0;
		for (int32 i = PrefixLen; i < PrefixLen + DigitCount; ++i)
		{
			const TCHAR C = Subject[i];
			if (C < TEXT('0') || C > TEXT('9'))
			{
				return false;
			}
			Id = Id * 10 + static_cast<uint64>(C - TEXT('0'));
		}
		int32 i = PrefixLen + DigitCount;
		if (i < Subject.Len())
		{
			if (Subject[i] != TEXT('~') || i + 1 == Subject.Len())
			{
				return false;
			}
			for (++i; i < Subject.Len(); ++i)
			{
				if (!FChar::IsAlnum(Subject[i]))
				{
					return false;
				}
			}
		}
		OutSteamId = Id;
		return Id != 0;
	}

	/** Strict: non-empty, even length, hex only, within the endpoint's limit. */
	inline bool DecodeHexTicket(const FString& Hex, TArray<uint8>& OutBytes)
	{
		OutBytes.Reset();
		const int32 Len = Hex.Len();
		if (Len == 0 || (Len % 2) != 0 || Len > MaxTicketHexChars)
		{
			return false;
		}
		OutBytes.Reserve(Len / 2);
		for (int32 i = 0; i < Len; i += 2)
		{
			if (!FChar::IsHexDigit(Hex[i]) || !FChar::IsHexDigit(Hex[i + 1]))
			{
				OutBytes.Reset();
				return false;
			}
			OutBytes.Add(static_cast<uint8>((FParse::HexDigit(Hex[i]) << 4) | FParse::HexDigit(Hex[i + 1])));
		}
		return true;
	}

	/** "?steamticket=<hex>", or empty when the ticket is not plain hex (so it can never smuggle a URL option). */
	inline FString TravelOption(const FString& TicketHex)
	{
		TArray<uint8> Unused;
		return DecodeHexTicket(TicketHex, Unused) ? TEXT("?steamticket=") + TicketHex : FString();
	}

	/**
	 * The `sub` claim of a JWT, read WITHOUT verification: only the client uses it, to decide whether to
	 * attach a ticket. The server verifies the token before it trusts anything in it.
	 */
	inline FString JwtSubject(const FString& Jwt)
	{
		TArray<FString> Parts;
		Jwt.ParseIntoArray(Parts, TEXT("."), false);
		TArray<uint8> Bytes;
		if (Parts.Num() != 3 || !FBase64::Decode(Parts[1], Bytes, EBase64Mode::UrlSafe) || Bytes.Num() == 0)
		{
			return FString();
		}
		Bytes.Add(0);
		const FString Json = UTF8_TO_TCHAR(reinterpret_cast<const ANSICHAR*>(Bytes.GetData()));
		TSharedPtr<FJsonObject> Claims;
		FString Subject;
		if (FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Claims) && Claims.IsValid())
		{
			Claims->TryGetStringField(TEXT("sub"), Subject);
		}
		return Subject;
	}
}
