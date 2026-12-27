// Copyright Foundry Media. Automation test for the pure parts of Steam sign-in (FoundryFSDKSteamUtil.h): the
// token subject, the ticket hex, the travel URL option and the unverified subject read. No Steam, no network.
// Run: UnrealEditor-Cmd.exe <project> -ExecCmds="Automation RunTests FoundryFSDK.Steam" -unattended -nopause -NullRHI

#include "CoreMinimal.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "FoundryFSDKSteamUtil.h"
#include "Misc/AutomationTest.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFoundrySteamSubjectTest, "FoundryFSDK.Steam.Subject",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ProductFilter)
bool FFoundrySteamSubjectTest::RunTest(const FString& Parameters)
{
	const uint64 Expected = 76561198000000001ULL;
	uint64 Id = 0;
	TestTrue(TEXT("verified subject"), FoundrySteamUtil::ParseSteamId(TEXT("steam:76561198000000001"), Id) && Id == Expected);
	TestTrue(TEXT("claimed subject with a nonce"),
		FoundrySteamUtil::ParseSteamId(TEXT("steam:76561198000000001~ABCDEF234567"), Id) && Id == Expected);
	const TCHAR* const Bad[] = {
		TEXT(""), TEXT("fid_123"), TEXT("steam:"), TEXT("steam:123"), TEXT("Steam:76561198000000001"),
		TEXT("steam:76561198000000001~"), TEXT("steam:765611980000000012"), TEXT("steam:7656119800000000x"),
		TEXT("steam:76561198000000001~a-b") };
	for (const TCHAR* Subject : Bad)
	{
		TestFalse(Subject, FoundrySteamUtil::ParseSteamId(Subject, Id));
		TestTrue(TEXT("a refused subject yields no id"), Id == 0);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFoundrySteamTicketTest, "FoundryFSDK.Steam.Ticket",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ProductFilter)
bool FFoundrySteamTicketTest::RunTest(const FString& Parameters)
{
	TArray<uint8> Bytes;
	TestTrue(TEXT("upper and lower case hex decode"), FoundrySteamUtil::DecodeHexTicket(TEXT("00ff7A"), Bytes));
	TestTrue(TEXT("decoded bytes"), Bytes.Num() == 3 && Bytes[0] == 0x00 && Bytes[1] == 0xFF && Bytes[2] == 0x7A);
	TestFalse(TEXT("empty"), FoundrySteamUtil::DecodeHexTicket(FString(), Bytes));
	TestFalse(TEXT("odd length"), FoundrySteamUtil::DecodeHexTicket(TEXT("abc"), Bytes));
	TestFalse(TEXT("not hex"), FoundrySteamUtil::DecodeHexTicket(TEXT("zz"), Bytes));
	TestFalse(TEXT("over the limit"), FoundrySteamUtil::DecodeHexTicket(
		FString::ChrN(FoundrySteamUtil::MaxTicketHexChars + 2, TEXT('a')), Bytes));

	TestEqual(TEXT("travel option"), FoundrySteamUtil::TravelOption(TEXT("0A1b")), FString(TEXT("?steamticket=0A1b")));
	TestEqual(TEXT("a ticket cannot smuggle a URL option"), FoundrySteamUtil::TravelOption(TEXT("ab?token=x")), FString());
	TestEqual(TEXT("no ticket, no option"), FoundrySteamUtil::TravelOption(FString()), FString());

	// base64url of {"sub":"steam:76561198000000001~ABC"}, unpadded, between a dummy header and signature.
	TestEqual(TEXT("unverified subject read"),
		FoundrySteamUtil::JwtSubject(TEXT("eyJhbGciOiJub25lIn0.eyJzdWIiOiJzdGVhbTo3NjU2MTE5ODAwMDAwMDAwMX5BQkMifQ.sig")),
		FString(TEXT("steam:76561198000000001~ABC")));
	TestEqual(TEXT("not a JWT"), FoundrySteamUtil::JwtSubject(TEXT("nonsense")), FString());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FFoundrySteamAdmissionTest, "FoundryFSDK.Steam.Admission",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ProductFilter)
bool FFoundrySteamAdmissionTest::RunTest(const FString& Parameters)
{
	const FString Claimed = TEXT("steam:76561198000000001~ABC");
	TestTrue(TEXT("not a Steam player"), FoundrySteamUtil::MayAdmitSubject(TEXT("fid_123"), FString()));
	TestTrue(TEXT("a subject without a nonce needs no session"),
		FoundrySteamUtil::MayAdmitSubject(TEXT("steam:76561198000000001"), FString()));
	TestFalse(TEXT("a claimed subject with no session is refused"),
		FoundrySteamUtil::MayAdmitSubject(Claimed, FString()));
	TestTrue(TEXT("a claimed subject Steam accepted is admitted"), FoundrySteamUtil::MayAdmitSubject(Claimed, Claimed));
	TestFalse(TEXT("another claim of the same SteamID does not ride on it"),
		FoundrySteamUtil::MayAdmitSubject(TEXT("steam:76561198000000001~XYZ"), Claimed));
	TestFalse(TEXT("a malformed claim is refused"), FoundrySteamUtil::MayAdmitSubject(TEXT("steam:1~a"), FString()));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
