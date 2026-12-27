# Foundry FSDK — Unreal Engine

The **Unreal Engine** plugin for the **Foundry SDK (FSDK)** — the engine-side client for
[Foundry Gaming Services](https://foundryplatform.app). It gives a game:

- **Sign-in** from the Foundry launcher (no credentials in the game, ever)
- **Matchmaking** (FMMS) by queue name, with region cycling, reconnect and parties
- **A dedicated-server admission gate**: the server verifies each joining player's
  platform-signed match token, and drives its own lifecycle (ready / health / drain / idle exit)
- **Chat and social** (global / party / match / team rooms, friends, whispers)
- **A Shipping-safe developer console** (`~`) with the `foundry` command group

Everything is exposed to **C++ and Blueprints** through `UGameInstanceSubsystem`s. The
security-critical logic lives once in the shared `fsdk-core` C ABI, vendored into this module
and compiled from source by the engine toolchain — no CMake, no prebuilt library, no external
dependency beyond the engine's own HTTP/WebSockets modules.

> **Status: beta.** The API surface is still moving. Install a release zip and pin its
> version rather than tracking `main`.

This README is the setup path a stranger follows without us. The reference integration is
**Conquest** (Foundry's first game); every snippet below is lifted from it.

---

## 1. What you need — and why

| Requirement | Why |
|---|---|
| **Unreal Engine 5.7, built from source** | Foundry hosts your game as a **dedicated server**. A dedicated-server target (`TargetType.Server`) can only be built against engine source — the Epic Games Launcher engine does not ship it. 5.7 from source is also the only configuration we verify. |
| **A C++ project** | A Server target is a `Source/<Game>Server.Target.cs` file. A project with a `Source/` folder is a C++ project. This is also a code plugin: it compiles inside your project. You can still write all of your gameplay in Blueprints — the plugin's whole client surface is Blueprint-callable — but the project itself is C++. A Blueprint-only project is not supported. |
| **Windows host** | The verified build host. The Linux server is cross-compiled from Windows. |
| **The Linux cross-toolchain** | The dedicated server runs on Linux. Epic ships a prebuilt clang toolchain for this; install once (below). |
| **Docker Desktop** | `foundry package --server` builds the server container image locally. |
| **A [Foundry](https://foundryplatform.app) account + the `foundry` CLI** | The console registers your game and queues; the CLI packages, pushes and publishes. Install the CLI from [github.com/FoundryMedia/foundry/releases](https://github.com/FoundryMedia/foundry/releases). |

### 1.1 Build UE 5.7 from source (once)

1. Link your GitHub account to your Epic account
   ([unrealengine.com/ue-on-github](https://www.unrealengine.com/ue-on-github)) and accept the
   invitation to the `EpicGames` organization.
2. Clone the `5.7` branch of
   [github.com/EpicGames/UnrealEngine](https://github.com/EpicGames/UnrealEngine) somewhere
   short (e.g. `D:\UnrealEngine`). Avoid spaces in the path if you can — everything works with
   them, but every quoting bug you will ever hit starts there.
3. Run `Setup.bat`, then `GenerateProjectFiles.bat`.
4. Open `UE5.sln` in Visual Studio 2022, set **Development Editor / Win64**, build the **UE5**
   target. First build is 1–3 hours.

Epic's full guide: [Building Unreal Engine from Source](https://dev.epicgames.com/documentation/en-us/unreal-engine/building-unreal-engine-from-source).

### 1.2 Install the Linux cross-toolchain (once)

The engine tells you which version it wants:

```
<UnrealEngine>/Engine/Config/Linux/Linux_SDK.json   ->   "MainVersion": "v26_clang-20.1.8-rockylinux8"
```

Download Epic's prebuilt installer for that exact version and run it (silent install is `/S`):

```
https://cdn.unrealengine.com/CrossToolchain_Linux/v26_clang-20.1.8-rockylinux8.exe
```

It installs to `C:\UnrealToolchains\<version>\` and sets the machine environment variable
`LINUX_MULTIARCH_ROOT`. **Open a new shell afterwards** — a shell started before the install
does not see the variable, and the build silently falls back to "no Linux toolchain".

Verify:

```
<UnrealEngine>\Engine\Build\BatchFiles\RunUAT.bat Turnkey -command=VerifySdk -platform=Linux
```

Building the toolchain from source (`Engine/Build/BatchFiles/Linux/Toolchain/RunMe.bat`) also
works but takes ~1 hour and ~30 GB. Use the prebuilt.

---

## 2. Install the plugin

1. Download `FoundryFSDK-v<version>.zip` from the
   [latest release](https://github.com/FoundryMedia/fsdk-unreal/releases/latest).
2. Unzip it into your project's `Plugins/` folder so this file exists:

   ```
   <YourProject>/Plugins/FoundryFSDK/FoundryFSDK.uplugin
   ```

   The zip already carries the top-level `FoundryFSDK/` folder; do not nest it twice.
3. Enable it in `<YourProject>.uproject` (a project plugin is enabled by default, but list it —
   it makes the dependency explicit for anyone who clones your repo):

   ```json
   "Plugins": [
     { "Name": "FoundryFSDK", "Enabled": true }
   ]
   ```
4. Add the module to your game module's `Source/<Game>/<Game>.Build.cs`:

   ```cs
   PrivateDependencyModuleNames.AddRange(new string[] { "FoundryFSDK" });
   ```
5. Right-click `<YourProject>.uproject`:
   - **Switch Unreal Engine version…** → pick your source build (first time only; this writes
     the engine GUID into `EngineAssociation`).
   - **Generate Visual Studio project files**.
6. Open the `.sln`, set **Development Editor / Win64**, build `<Game>Editor`. The plugin's C
   core and the UE bridge compile as part of your project (about a minute).

**Check:** the editor opens; **Edit → Plugins → Foundry** shows *Foundry FSDK* enabled; in a C++
file `#include "FoundryFSDKSubsystem.h"` resolves.

### 2.1 Starting from nothing: a C++ project with a Server target

If you do not have a project yet:

1. Launch the editor from your source build
   (`<UnrealEngine>\Engine\Binaries\Win64\UnrealEditor.exe`), **New Project → Games → Blank**,
   project type **C++**, create it. You get `Source/<Game>/`, `<Game>.Target.cs` and
   `<Game>Editor.Target.cs`.
2. Add the dedicated-server target next to them — `Source/<Game>Server.Target.cs`:

   ```cs
   using UnrealBuildTool;
   using System.Collections.Generic;

   public class MyGameServerTarget : TargetRules
   {
       public MyGameServerTarget(TargetInfo Target) : base(Target)
       {
           Type = TargetType.Server;
           DefaultBuildSettings = BuildSettingsVersion.V6;
           IncludeOrderVersion = EngineIncludeOrderVersion.Unreal5_7;
           ExtraModuleNames.Add("MyGame");
       }
   }
   ```

   (Conquest: `Source/ConquestServer.Target.cs`.) Regenerate project files; `MyGameServer` now
   appears as a build target.
3. Install the plugin as in section 2.

### 2.2 The short way: `foundry init --template ue5-game`

With the [`foundry` CLI](https://github.com/FoundryMedia/foundry/releases) installed, run this
once from the folder that holds your `.uproject` (after the New Project wizard):

```sh
foundry init --template ue5-game
```

It does steps 2–4 of section 2 and step 2 of section 2.1 for you: downloads the latest plugin
release into `Plugins/FoundryFSDK/`, adds the plugin entry to the `.uproject`, writes
`Source/<Game>Server.Target.cs`, pins the network protocol version in your primary game module
(section 3.4), and writes the `.foundry/config.yml` + `Docker/Dockerfile` that section 6 ships
with. It never overwrites a file you already have. It also adds `"FoundryFSDK"` to your
game module's `Build.cs`. You still regenerate project files and build.

Everything below uses `MyGame` as the project name — substitute yours.

---

## 3. Quickstart — C++

Three pieces: the client signs in and finds a match, the server admits the player, and one
line that keeps client and server able to talk to each other at all.

### 3.1 Sign in — `AutoLoginFromLauncher()`

Players launch your game from the **Foundry launcher**. The launcher spawns the game with an
environment variable `FOUNDRY_IPC` naming a local named pipe plus a one-shot nonce; the plugin
connects to that pipe and receives a short-lived, matchmaking-scoped player token. **Your game
never sees a password, never stores a session, and holds no secret** — a decompiled client can
at most act as that player's matchmaking identity for 15 minutes.

**You do not have to call anything to be signed in.** The subsystem runs
`AutoLoginFromLauncher()` by itself on the first frame; your game only listens. The call is
asynchronous and reports through `OnLoginComplete(Result, DisplayName)`:

- `Ok` — signed in; `DisplayName` is the player's platform display name (put it on screen).
- `NotAuthenticated` — no launcher session (the game was not started from the launcher, or the
  launcher is signed out). Tell the player to sign in through the Foundry launcher.

```cpp
// MyMenuPlayerController.h
#pragma once

#include "CoreMinimal.h"
#include "GameFramework/PlayerController.h"
#include "FoundryFSDKSubsystem.h" // EFoundryFsdkResult
#include "FMMSSubsystem.h"        // EFMMSPhase
#include "MyMenuPlayerController.generated.h"

UCLASS()
class MYGAME_API AMyMenuPlayerController : public APlayerController
{
    GENERATED_BODY()

public:
    /** Wire this to your Find Match button (also callable from Blueprint). */
    UFUNCTION(BlueprintCallable, Category = "Foundry")
    void FindMatch();

protected:
    virtual void BeginPlay() override;

private:
    UFUNCTION()
    void HandleLoginComplete(EFoundryFsdkResult Result, const FString& DisplayName);

    UFUNCTION()
    void HandleFMMSStatus(EFMMSPhase Phase, const FString& Message);
};
```

```cpp
// MyMenuPlayerController.cpp
#include "MyMenuPlayerController.h"
#include "Engine/Engine.h"
#include "Engine/GameInstance.h"

void AMyMenuPlayerController::BeginPlay()
{
    Super::BeginPlay();
    if (!IsLocalController())
    {
        return;
    }

    UGameInstance* GI = GetGameInstance();
    UFoundryFSDKSubsystem* Fsdk = GI->GetSubsystem<UFoundryFSDKSubsystem>();
    UFMMSSubsystem* Fmms = GI->GetSubsystem<UFMMSSubsystem>();

    Fsdk->OnLoginComplete.AddDynamic(this, &AMyMenuPlayerController::HandleLoginComplete);
    Fmms->OnFMMSStatus.AddDynamic(this, &AMyMenuPlayerController::HandleFMMSStatus);

    // The plugin already started signing in at startup. Calling again is safe: a no-op
    // while that attempt is in flight, a fresh sign-in if it already finished - either
    // way this controller gets its OnLoginComplete.
    Fsdk->AutoLoginFromLauncher();
}

void AMyMenuPlayerController::HandleLoginComplete(EFoundryFsdkResult Result, const FString& DisplayName)
{
    if (Result == EFoundryFsdkResult::Ok)
    {
        GEngine->AddOnScreenDebugMessage(-1, 5.0f, FColor::Green,
            FString::Printf(TEXT("Signed in as %s"), *DisplayName));

        // Reconnect-aware menu entry: if this player is already seated in a live match
        // (a crash, a kick), the FMMS phase becomes Reconnectable and Reconnect() rejoins it.
        GetGameInstance()->GetSubsystem<UFMMSSubsystem>()->CheckActiveSession();
    }
    else
    {
        // NotAuthenticated = no launcher session. Never show a login form here.
        GEngine->AddOnScreenDebugMessage(-1, 5.0f, FColor::Red,
            TEXT("Sign in through the Foundry launcher, then relaunch."));
    }
}

void AMyMenuPlayerController::FindMatch()
{
    // The queue NAME you created in the console: "<game-slug>/<mode>".
    GetGameInstance()->GetSubsystem<UFMMSSubsystem>()->FindMatchAuthenticated(TEXT("goo-crew/spread"), TEXT("{}"));
}

void AMyMenuPlayerController::HandleFMMSStatus(EFMMSPhase Phase, const FString& Message)
{
    // Searching / Match found - joining server... / Failed: <why>. Put it on your menu.
    GEngine->AddOnScreenDebugMessage(-1, 5.0f, FColor::Cyan, Message);
}
```

Conquest's version: `Source/Conquest/Core/Player/MainMenuPlayerController.cpp`
(`BeginPlay` → `AutoLoginFromLauncher`, `HandleLoginComplete`, `Cmd_FindMatch`).

**In the editor there is no launcher.** The first time, sign in once by hand: run with
`-DevMode` (editor command line, or *Additional Launch Parameters* for a Standalone Game), press
**`~`** for the Foundry console, type `foundry login <email>`; the password is prompted masked
and the session is remembered in the OS keyring (Windows Credential Manager). From then on
`AutoLoginFromLauncher()` finds no launcher, falls back to that remembered session, and every
editor start signs in on its own — the same `OnLoginComplete` fires, your name is on screen,
your menu code runs unchanged. `foundry logout` forgets it; `foundry whoami`,
`foundry findmatch <queue>`, `foundry cancel` are there too.

This credential path is compiled **only into non-Shipping builds** (`FOUNDRY_FSDK_FID_AUTH`, set by
`FoundryFSDK.Build.cs`). A Shipping client carries no login code at all — only the launcher
handoff. That is the point. (Setting the environment variable `FOUNDRY_FSDK_FID_AUTH=1` at build
time compiles it into Shipping too; never ship a client built that way.) The handoff itself is exercised the first time your build is
installed and launched from the launcher (a test-build install; see section 6).

A game that wants to own the moment of sign-in (a splash first, say) passes
`-NoFoundryAutoLogin` on the command line and calls `AutoLoginFromLauncher()` itself.

### 3.2 Find a match — `UFMMSSubsystem`

`FindMatchAuthenticated(Queue, AttributesJson)` runs the whole player loop on the session from
3.1: submit a ticket, poll, resolve the connection, and `ClientTravel` to
`<ip>:<port>?token=<matchToken>`. You never touch the token or the endpoint. Phases arrive on
`OnFMMSStatus`: `Authenticating → Requesting → Searching → (WaitingForCapacity) → Connecting →
Traveling`, or `Failed` with a message.

- `Queue` is the queue **name** from the console: `<game-slug>/<mode>` (Conquest's is
  `conquest/classic`). The full FRN also works.
- `AttributesJson` is an opaque JSON object; `{}` is fine. Put `"partyId"` there to keep a party
  together, `"region"` to pin a region. By default the SDK measures latency to every region and
  the matchmaker places in the lowest-latency region with capacity.
- `Cancel()` cancels a search. `CheckActiveSession()` + `Reconnect()` handle "I was in a match
  and got disconnected". `HasActiveMatch()` drives a Reconnect button.
- Rapid re-clicks are throttled inside the subsystem; you do not need a debounce.

The lower-level calls (`InitializeClient` / `Authenticate` / `RequestMatch` / `PollMatch` /
`GetConnection` on `UFoundryFSDKSubsystem`) are still public for games that want to own the
loop; `UFMMSSubsystem` is the recommended surface.

#### Matchmaking wait — the server tells you *why*, not just "still searching"

While a ticket is `QUEUED`, the platform attaches a `wait` object to every poll response (`fsdk_ticket_wait`
in the C ABI, `FFoundryTicketWait` on `UFoundryFSDKSubsystem::OnPollMatchComplete`):

| `EFoundryWaitReason` | Meaning | `UFMMSSubsystem` phase |
|---|---|---|
| `Searching` | Capacity exists; actively matchmaking. | `Searching` |
| `CapacityStarting` | A scale-up is in flight for this queue's fleet. | `WaitingForCapacity` |
| `NoCapacity` | Fleet at its ceiling; no scale-up left. | `WaitingForCapacity` |
| `NoFleet` | No fleet hosts this game at all. | `Failed` |

`FFoundryTicketWait` also carries `EstimateSeconds` (CapacityStarting's remaining-boot estimate),
`RetryAfterSeconds` (how soon to poll again — the server, not a fixed 2s loop, sets the cadence
from here on), and `ExpiresAtUnix` (the ticket's own TTL). `UFMMSSubsystem` re-arms its poll timer
with `RetryAfterSeconds` (clamped 2–60s) after every poll, and gives up with "No match found in
time. Try again." once that TTL (or 25 minutes, if the server never reports one) passes — a search
never waits on a dead ticket forever.

A poll that arrives sooner than the server's own `RetryAfterSeconds` answers **429 / RateLimited**,
not a failure — `UFMMSSubsystem` just re-arms with the refreshed `RetryAfterSeconds` (recovered from
the response's `Retry-After` header via the optional `fsdk_set_http_retry_after_fn` seam) and keeps
waiting.

Every player-facing sentence — for a wait reason OR a terminal failure — comes from ONE table,
`FoundryMatchmakingCopy::ForWait(Reason, EstimateSeconds)` / `::ForResult(Result)` (plus `::Expired()`
for the ticket-TTL/status-Expired case): no numeric result or wait-reason code ever reaches the
player, only the log line (`UE_LOG(LogFMMS, ...)`) does. Default English copy:

| Case | Default text |
|---|---|
| `Searching` | "Searching for players..." |
| `CapacityStarting` | "Low traffic right now - we're starting a server for you. This usually takes up to 15 minutes. Keep this open or check back later." *(+ "(~N min left)" once an estimate is known)* |
| `NoCapacity` | "All servers are full right now. We'll keep trying - or check back in a few minutes." |
| `NoFleet` | "This game has no servers in your region yet." |
| ticket expired / TTL ceiling | "No match found in time. Try again." |
| `Network` / `Timeout` | "Can't reach matchmaking. Check your connection and try again." |
| `RateLimited` (on submit) | "Slow down - try again in a moment." |
| `Unauthorized` / `NotAuthenticated` | "Sign in again to play online." |
| `Unavailable` (503 at submit, before any ticket) | "No game servers are available for this queue right now. Please try again shortly." |
| anything else | "Matchmaking hit a snag. Try again." |

Override any of these per game: `UFoundryUISettings` (the `FoundryFSDKUI` module) has
`MatchmakingWaitCopyOverrides` / `MatchmakingResultCopyOverrides` (Project Settings → Game →
Foundry UI → Matchmaking), pushed into `FoundryMatchmakingCopy` once at module startup. A game
that never links `FoundryFSDKUI` still gets the default copy — `FoundryFSDKSubsystem`/`FMMSSubsystem`
never depend on the UI module.

### 3.3 Admit the player — the server half

On the dedicated server the same plugin exposes `FFoundryFSDKServer` — a plain C++ class,
**compiled only for `TargetType.Server`** (`#if UE_SERVER`), so none of it, and none of
OpenSSL, is in the client binary. It does two jobs: verify each joining player's match token
against the platform's public keys (JWKS), and drive the server's lifecycle with the
orchestrator (Ready, Health, drain, Shutdown).

Hook it into your `GameMode`:

```cpp
// MyGameMode.h
#pragma once

#include "CoreMinimal.h"
#include "GameFramework/GameModeBase.h"
#include "FoundryFSDKServer.h" // declares FFoundryFSDKServer under UE_SERVER; empty otherwise
#include "MyGameMode.generated.h"

UCLASS()
class MYGAME_API AMyGameMode : public AGameModeBase
{
    GENERATED_BODY()

protected:
    virtual void BeginPlay() override;
    virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

    /** The admission gate: a joining player must carry a valid platform-signed match token. */
    virtual void PreLogin(const FString& Options, const FString& Address,
                          const FUniqueNetIdRepl& UniqueId, FString& ErrorMessage) override;

#if UE_SERVER
private:
    void TickFoundryHealth();

    TUniquePtr<FFoundryFSDKServer> FoundryServer;
    FTimerHandle FoundryHealthTimer;
    bool bFoundryDraining = false;
#endif
};
```

```cpp
// MyGameMode.cpp
#include "MyGameMode.h"
#include "Kismet/GameplayStatics.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "TimerManager.h"

void AMyGameMode::BeginPlay()
{
    Super::BeginPlay();

#if UE_SERVER
    // Where the match tokens' public keys live (the platform's JWKS) and where the local
    // lifecycle sidecar listens. Both are handed to the container by the platform;
    // the defaults are right for Foundry hosting.
    FString AuthBase = TEXT("https://auth.foundryplatform.app");
    FParse::Value(FCommandLine::Get(), TEXT("FoundryAuthBase="), AuthBase);
    FString SidecarAddr; // empty = http://127.0.0.1:9358
    FParse::Value(FCommandLine::Get(), TEXT("FoundryAgonesAddr="), SidecarAddr);

    FoundryServer = FFoundryFSDKServer::Create(SidecarAddr, AuthBase);
    if (!FoundryServer.IsValid())
    {
        UE_LOG(LogTemp, Error, TEXT("[Foundry] server SDK init FAILED - every join will be rejected"));
        return;
    }

    // Latch which match this process was allocated for, then tell the orchestrator we are Ready.
    FoundryServer->GetBindingAndReady();

    // Health ping + occupancy report every 5 s.
    GetWorld()->GetTimerManager().SetTimer(FoundryHealthTimer, this,
        &AMyGameMode::TickFoundryHealth, 5.0f, true);
#endif
}

#if UE_SERVER
void AMyGameMode::TickFoundryHealth()
{
    if (!FoundryServer.IsValid())
    {
        return;
    }

    // Reporting the player count is what arms the SDK's idle-empty auto-drain: an allocated
    // server that sits empty for 5 minutes winds itself down. Zero extra code.
    FoundryServer->Health(GetNumPlayers());

    // The platform (or the idle policy) asked us to wind down: stop admitting, let the match end.
    if (!bFoundryDraining && FoundryServer->IsDrainRequested())
    {
        bFoundryDraining = true;
        UE_LOG(LogTemp, Warning, TEXT("[Foundry] winding down - no new joins; exiting when empty"));
    }

    // Winding down AND empty: the host owns process exit. EndPlay calls Shutdown() on the way out.
    if (FoundryServer->ShouldExit())
    {
        FPlatformMisc::RequestExit(false);
    }
}
#endif

void AMyGameMode::PreLogin(const FString& Options, const FString& Address,
                           const FUniqueNetIdRepl& UniqueId, FString& ErrorMessage)
{
    Super::PreLogin(Options, Address, UniqueId, ErrorMessage);
    if (!ErrorMessage.IsEmpty())
    {
        return; // the engine already refused (server full, etc.)
    }

#if UE_SERVER
    if (bFoundryDraining)
    {
        ErrorMessage = TEXT("Server is draining");
        return;
    }

    // The client traveled to "<ip>:<port>?token=<matchToken>" (UFMMSSubsystem did that).
    const FString Token = UGameplayStatics::ParseOption(Options, TEXT("token"));
    FString FoundryId, MatchId;
    if (Token.IsEmpty() || !FoundryServer.IsValid()
        || !FoundryServer->ValidatePlayer(Token, FoundryId, MatchId))
    {
        ErrorMessage = TEXT("Invalid match token"); // fail closed: no token, no entry
        return;
    }
    UE_LOG(LogTemp, Log, TEXT("[Foundry] admitted %s (match %s)"), *FoundryId, *MatchId);
#endif
}

void AMyGameMode::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
#if UE_SERVER
    if (FoundryServer.IsValid())
    {
        FoundryServer->Shutdown(); // the orchestrator reclaims the process
        FoundryServer.Reset();
    }
#endif
    Super::EndPlay(EndPlayReason);
}
```

Conquest's version: `Source/Conquest/Core/Game/ConquestGameMode.cpp` (`InitFoundryServer`,
`TickFoundryHealth`, `PreLogin`, `EndPlay`).

`ValidatePlayer` also has overloads that return the token's **signed** `display_name` and
**team** claims. Use them in `InitNewPlayer` to name the player and seat them on the team the
matchmaker chose — a hand-built connect URL can spoof `?Name=`, it cannot forge a platform
signature:

```cpp
// inside AMyGameMode::InitNewPlayer, after Super::InitNewPlayer(...)
#if UE_SERVER
    const FString Token = UGameplayStatics::ParseOption(Options, TEXT("token"));
    FString FoundryId, MatchId, DisplayName;
    int32 Team = -1; // -1 = the token carries no team
    if (FoundryServer.IsValid()
        && FoundryServer->ValidatePlayer(Token, FoundryId, MatchId, DisplayName, Team))
    {
        if (!DisplayName.IsEmpty())
        {
            ChangeName(NewPlayerController, DisplayName, false);
        }
        // Team >= 0: the matchmaker's seat for this player. Store it on your PlayerState.
    }
#endif
```

(Conquest: `ConquestGameMode::InitNewPlayer`.)

**Nothing in your server knows or cares whether it runs on Foundry's own boxes or on AWS
GameLift.** The lifecycle calls go to a local sidecar on `127.0.0.1:9358`; on GameLift the
platform injects a shim into your container image that speaks the same four routes inward and
the GameLift Server SDK outward. Your image needs no Agones or GameLift code.

**Your server must exit when the match is over.** Foundry does not stop a server because a
match ended. Left alone it keeps running, and keeps counting as usage, until your process exits.
Request exit yourself when the match is done and the players have left, and keep the
`ShouldExit()` poll above as the backstop. The platform stops a server itself only when you
press Stop or Drain for it in the console, or when the game's monthly budget is reached.

**One map per server process.** The sample calls `Shutdown()` from the game mode's `EndPlay`,
and `EndPlay` also runs when the server changes map. A server that travels between maps (lobby
to arena, next round) would end its session there. Such a game keeps `FoundryServer` on an
object that outlives the map, such as the `UGameInstance`, and calls `Shutdown()` only when
`EndPlayReason` is `EEndPlayReason::Quit`.

Two more calls on `FFoundryFSDKServer`:

| Call | What it does |
|---|---|
| `SetIdlePolicy(IdleSeconds, bRequireAllocated = true)` | Changes the idle-empty policy. The default is on: an allocated server that reports zero players for 300 seconds winds down. `IdleSeconds <= 0` turns it off. Leave `bRequireAllocated` true, or a warm server waiting for its first match would shut itself down for being empty. |
| `IsAllocated()` | True once a match has been placed on this server. |

The policy only arms if you pass the player count to `Health(...)` and keep the
`IsDrainRequested()` poll from the sample: that poll is also how the plugin learns a match has
been placed. The plugin never exits the process itself: `ShouldExit()` turning true is your cue
to call `RequestExit`.

### 3.4 Do this on day one: pin the network protocol version

Unreal hashes your project's `ProjectVersion` into the network handshake. `foundry package`
stamps `ProjectVersion` per release, so a client at 0.13.0 and a server at 0.6.0 refuse each
other with `CloseReason=Upgrade` and the player silently bounces back to the menu. Conquest hit
this. Override the hash with a protocol constant **you** control, in your primary game module:

```cpp
// Source/MyGame/MyGame.cpp
#include "MyGame.h"
#include "Misc/NetworkVersion.h"
#include "Modules/ModuleManager.h"

// Bump ONLY on a breaking replication/protocol change (replicated fields added/removed/retyped,
// RPC signature changes). Clients and servers with different numbers cannot join each other.
static constexpr uint32 MyGameNetProtocolVersion = 1;

class FMyGameModule : public FDefaultGameModuleImpl
{
public:
    virtual void StartupModule() override
    {
        FDefaultGameModuleImpl::StartupModule();
        FNetworkVersion::GetLocalNetworkVersionOverride.BindLambda(
            []() -> uint32 { return MyGameNetProtocolVersion; });
    }
};

IMPLEMENT_PRIMARY_GAME_MODULE(FMyGameModule, MyGame, "MyGame");
```

This replaces the `IMPLEMENT_PRIMARY_GAME_MODULE(FDefaultGameModuleImpl, ...)` line the
project wizard generated. (Conquest: `Source/Conquest/Conquest.cpp`.)

### 3.5 Steam sign-in

**Not available yet.** Steam sign-in is switched off on the platform and its calls are not in
any released plugin (0.8.0 is the latest). This section describes what is coming; do not plan a
launch around it until a release note says it shipped.

A game sold on Steam signs its players in with their Steam account instead of the Foundry
launcher. Steam sign-in must be set up for your game on the Foundry side first. The player token
it yields does **matchmaking only**: no friends, chat or other account features.

This path has not yet been run end to end against Steam. Test it with Valve's public app id
`480` and a signed-in Steam client before you ship it.

**Both builds.** Enable the `OnlineSubsystemSteam` plugin in your `.uproject` and configure it:

```ini
; Config/DefaultEngine.ini
[OnlineSubsystemSteam]
bEnabled=true
SteamDevAppId=480            ; your app id
GameServerQueryPort=27015
GameVersion=1.0.0.0
```

and name the game (the catalog slug):

```ini
; Config/DefaultGame.ini - or Project Settings > Foundry UI > Game Slug
[/Script/FoundryFSDKUI.FoundryUISettings]
GameSlug=my-game
```

**Client: one call.**

```cpp
Fsdk->LoginWithSteam([](bool bSuccess, const FString& Error)
{
    // bSuccess: matchmake with FindMatchAuthenticated. Otherwise show Error.
});
```

(Blueprint: **Login With Steam**, category *Foundry | Auth*.) The plugin renews the token before
it expires and after a matchmaking `401`, and `UFMMSSubsystem` adds the Steam ticket to the
travel URL by itself. A game that travels on its own appends
`GetSteamTravelOption(MatchToken)` after `?token=`. Use `FindMatchAuthenticated`, not
`FindMatch`, which replaces the signed-in client. Steam is not available in Play In Editor:
use a Standalone game. `LoginWithSteam` replaces the automatic launcher sign-in: a build that also
runs from the Foundry launcher calls `AutoLoginFromLauncher` when it fails. If a renewal comes
too late (a PC that slept), **On Steam Session Changed** fires: queued tickets are gone, so queue
again.

**Server: opt in.** Steam support is compiled into a server only when your project (or your
Server target) enables `OnlineSubsystemSteam`, so a game without Steam never depends on
`libsteam_api.so`. If the plugin arrives only as another plugin's dependency, say so yourself in
`<Project>Server.Target.cs` (`=0` forces it off):

```cs
ProjectDefinitions.Add("FOUNDRY_WITH_STEAM=1");
```

**Server: prove the SteamID at join.** The SteamID in a match token is only a claim until Steam
confirms it, and stock `OnlineSubsystemSteam` does not tie its own ticket check to the player
who logs in. `ValidateSteamPlayer` does: it checks the match token, then for a Steam player
holds the join until Steam accepts a ticket for exactly that SteamID. Non-Steam players pass on
the match token alone.

**`ValidatePlayer` on its own refuses a claimed SteamID** (subject `steam:<id>~<nonce>`), so the
`PreLogin` of section 3.3 turns every such Steam player away: it admits one only while Steam's
session from `ValidateSteamPlayer` is held for that same subject. The order for a Steam player:

1. `PreLoginAsync` calls `ValidateSteamPlayer` (Steam accepts the ticket).
2. `InitNewPlayer` may call `ValidatePlayer` for the name and team, as before.
3. `PostLogin` calls `ConfirmPlayerJoined`, which keeps the session until `Logout`.

The Steam game server API must be **logged on** before the first join. The plugin does not do
that for you: create a session when the server starts.

```cpp
// needs "OnlineSubsystem" in your game module's dependencies
#include "OnlineSubsystem.h"
#include "OnlineSessionSettings.h"
#include "Interfaces/OnlineSessionInterface.h"

if (IOnlineSubsystem* Steam = IOnlineSubsystem::Get(TEXT("STEAM")))
{
    FOnlineSessionSettings Settings;
    Settings.bIsDedicated = true;
    Settings.bIsLANMatch = false;
    Settings.bUsesPresence = false;
    Settings.bUseLobbiesIfAvailable = false;
    Settings.NumPublicConnections = 16;
    Steam->GetSessionInterface()->CreateSession(0, NAME_GameSession, Settings);
}
```

Then replace section 3.3's `PreLogin` override with `PreLoginAsync`, and end the Steam session
when a player leaves:

```cpp
// MyGameMode.h, next to FoundryServer
virtual void PreLoginAsync(const FString& Options, const FString& Address,
                           const FUniqueNetIdRepl& UniqueId,
                           const FOnPreLoginCompleteDelegate& OnComplete) override;
virtual void PostLogin(APlayerController* NewPlayer) override;
virtual void Logout(AController* Exiting) override;

TMap<TWeakObjectPtr<AController>, uint64> SteamPlayers;
```

```cpp
// MyGameMode.cpp
void AMyGameMode::PreLoginAsync(const FString& Options, const FString& Address,
                                const FUniqueNetIdRepl& UniqueId,
                                const FOnPreLoginCompleteDelegate& OnComplete)
{
    FString ErrorMessage;
    Super::PreLogin(Options, Address, UniqueId, ErrorMessage); // the engine's own checks
    if (!ErrorMessage.IsEmpty())
    {
        OnComplete.ExecuteIfBound(ErrorMessage);
        return;
    }

#if UE_SERVER
    if (bFoundryDraining || !FoundryServer.IsValid())
    {
        OnComplete.ExecuteIfBound(TEXT("Server is not accepting players"));
        return;
    }
    // The player waits here until Steam answers (10 s by default).
    FoundryServer->ValidateSteamPlayer(
        UGameplayStatics::ParseOption(Options, TEXT("token")),
        UGameplayStatics::ParseOption(Options, TEXT("steamticket")),
        FFoundrySteamJoinComplete::CreateWeakLambda(this, [OnComplete](const FFoundrySteamJoinResult& Result)
        {
            // Result.OwnerSteamId != Result.SteamId means a borrowed copy (Family Sharing).
            OnComplete.ExecuteIfBound(Result.bSuccess ? FString() : Result.Error);
        }));
#else
    OnComplete.ExecuteIfBound(FString());
#endif
}

// inside InitNewPlayer, once ValidatePlayer has given you FoundryId (step 2)
const uint64 SteamId = FFoundryFSDKServer::ParseSteamId(FoundryId);
if (SteamId != 0)
{
    SteamPlayers.Add(NewPlayerController, SteamId);
}

void AMyGameMode::PostLogin(APlayerController* NewPlayer)
{
    Super::PostLogin(NewPlayer);
#if UE_SERVER
    const uint64* SteamId = SteamPlayers.Find(NewPlayer);
    if (SteamId != nullptr && FoundryServer.IsValid())
    {
        // The player arrived: keep their Steam session until Logout.
        FoundryServer->ConfirmPlayerJoined(*SteamId);
    }
#endif
}

void AMyGameMode::Logout(AController* Exiting)
{
#if UE_SERVER
    uint64 SteamId = 0;
    if (FoundryServer.IsValid() && SteamPlayers.RemoveAndCopyValue(Exiting, SteamId))
    {
        FoundryServer->NotifyPlayerLeft(SteamId);
    }
#endif
    Super::Logout(Exiting);
}
```

Bind `FoundryServer->OnSteamSessionRevoked()` to kick a player Steam withdraws mid-match (ban,
cancelled ticket, lost license).

An accepted player has 90 seconds to be confirmed, or their Steam session is ended: a join that
never completes gets no `Logout` and would otherwise keep that SteamID locked out. The window
covers the client's map load. A player who misses it is refused by `ValidatePlayer` in
`InitNewPlayer` (claimed SteamID), so pass a longer `JoinTimeoutSeconds` to
`ValidateSteamPlayer` for a very heavy map.

**The server image needs**, beyond the Dockerfile in section 6:

- `libsteam_api.so` - staged by the engine under
  `Engine/Binaries/ThirdParty/Steamworks/`; keep it in the image.
- `steamclient.so` - **not** staged by the engine on Linux. Take it from the Steamworks SDK
  Redistributable (SteamCMD, app `1007`) and put it in `/home/ueserver/.steam/sdk64/`.
- `steam_appid.txt` holding your app id, beside the server binary
  (`<Project>/Binaries/Linux/`). The engine does not write it for a server.
- A writable home directory (`useradd -m`, as above), outbound access to Steam, and the query
  port (UDP `27015`) free.

**Limits.**

- Do not add `SteamAuthComponentModuleInterface` to `PacketHandlerComponents`: it opens its own
  Steam session for the same player and this check then refuses the join.
- A Steam ticket is **single-use**: a non-seamless travel or a reconnect must fetch a new one with
  `GetSteamTravelOption(MatchToken)` (`UFMMSSubsystem`'s **Reconnect** does). The engine's own
  non-seamless server travel resends the old one and is refused, so change maps with seamless travel.
- A SteamID already on the server is refused until `NotifyPlayerLeft` runs for it, or its
  unconfirmed join times out.

---

## 4. Quickstart — Blueprint

The client flow is the same three nodes, no C++ beyond the project itself. In your menu
widget or player controller graph:

1. **Get Game Instance → Get Subsystem (Foundry FSDK)** and **Get Subsystem (FMMS)**.
2. On the Foundry FSDK subsystem, **Bind Event to On Login Complete** → a custom event with
   `Result` (`EFoundryFsdkResult`) and `DisplayName`. Branch on `Result == OK`: show
   `DisplayName`, enable your Find Match button; else show "Sign in through the Foundry
   launcher".
3. Call **Auto Login From Launcher** (category *Foundry | Auth*).
4. On the FMMS subsystem, **Bind Event to On FMMS Status** → a custom event with `Phase`
   (`EFMMSPhase`) and `Message`. Put `Message` on screen; `Phase == Failed` is red.
5. Find Match button → **Find Match Authenticated** (category *Foundry | FMMS*) with
   `Queue = "goo-crew/spread"`, `Attributes Json = "{}"`. Cancel button → **Cancel**.
6. Optional: after sign-in call **Check Active Session**; if **Has Active Match** is true, show
   a Reconnect button that calls **Reconnect**.

Every node lives under the **Foundry |** categories (*FSDK*, *Auth*, *FMMS*, *Chat*,
*Social*, *Console*). Conquest's real menu (`Content/UI/Menus/WBP_MainMenu`) is built exactly
this way on top of the same subsystems.

**The server half stays C++.** `FFoundryFSDKServer` is a plain class (not a `UObject`), gated to
the Server target — section 3.3 is the whole of it, about sixty lines in your `GameMode`. A
Blueprint-only project cannot build a Server target anyway (section 1).

---

## 5. Chat, social, console — the rest of the surface

All on `UFoundryFSDKSubsystem`, all Blueprint-callable, all riding the session from
`AutoLoginFromLauncher`:

| Category | Calls |
|---|---|
| **Foundry \| Chat** | `JoinGlobalChat(GameSlug)`, `JoinPartyChat`, `JoinMatchChat(MatchId)`, `JoinTeamChat(MatchId)`, `SendChat`, `SendChatToChannel`, `LeaveChat`; events `OnChatMessage`, `OnChatStateChanged`. One socket, one subscription per channel. |
| **Foundry \| Social** | friends (`RefreshFriends`, `SendFriendRequest(Username)`, accept/remove/block, `RefreshBlocked`), friend codes, parties (`CreateParty`, `InviteToParty`, accept/decline/leave, `RefreshPartyInvites`, join requests: `RequestToJoinParty(FriendId)`, `RefreshPartyJoinRequests`, `Accept/DeclinePartyJoinRequest`), whispers, `GetUsername()`. A party's id is the `partyId` attribute you pass to `FindMatchAuthenticated`. |
| **Foundry \| FMMS** | `GetCurrentMatchId()` after travel — the key for match/team chat. |
| **Foundry \| Console** | `UFoundryConsoleSubsystem`: `SetEnabled`, `SetConsoleKey` (default `~`), `SetOverlayKey` (default F9), `RegisterConsoleCommand`. The console dispatches a whitelist only — it never reaches the engine's `Exec`, so a Shipping build stays locked down. `-DevMode` on the command line forces it on. |

Nothing here talks to an admin or operator route. The client SDK holds no secrets and is
assumed fully reverse-engineered; every permission is enforced by the platform.

### 5.1 Default UI - the `FoundryFSDKUI` module (opt-in)

Since 0.7.0 the plugin ships a UMG default UI kit in Foundry colours (navy / cyan) so a game
gets working social UI with zero widget work, and restyles only what it wants. The kit is a
separate Runtime module, `FoundryFSDKUI`; a game that never references it pays nothing. First
family shipped: the **social drawer** (account block, your party, online / offline / blocked
friends, ADD FRIEND, a right-click menu per friend - Send Message, Invite, Request to Join,
Remove Friend, Block Player - with confirms on the destructive ones). Second family (S3a): the
**pause menu** (relabels itself for Lobby/Match - MENU/QUIT TO DESKTOP/CANCEL or PAUSED/LEAVE
MATCH/RESUME - plus a SETTINGS button) and the **confirm dialog** it opens for its destructive
action, optionally cooldown-gated (LEAVE MATCH; QUIT TO DESKTOP has none). Third family (S3b): the
**settings menu** (Video/Audio/Interface/Controls) and its **keybind row**, both built on the kit's
own persistence base, `UFoundryGameUserSettings`. S3c reshaped the settings menu into a full-screen
TWO-PANE layout (left: the scrolling sections; right: a description pane that reads whatever the
left side is hovering - Fortnite-style) and made Video STAGED (the four combos + VSync stage into a
pending struct; an APPLY button commits them all at once - Audio/Interface/Controls stay immediate).
It also gave the whole kit its own **tooltip pill** (`UFoundryTooltip`), replacing the engine's
default tooltip bubble wherever a kit widget (or a game widget that opts in) sets `ToolTipText`.
Neither the menus nor the dialog add/remove themselves from the viewport - they ask the host
through `IFoundryMenuHost` (below). S4 added a platform READY flag to party membership (platform party
member -> fsdk-core `fsdk_party_member.ready` -> `UFoundryFSDKSubsystem::SetPartyReady` ->
`UFoundrySocialSubsystem::SetReady`/`IsSelfReady`/`IsLeader`) and the **party nameplate** family
(`UFoundryPartyNameplate`): the drawer's party rows show a ready check next to the name
(`UFoundryFriendRow::ReadyIcon`), the drawer header grows a READY/UNREADY toggle
(`ReadyToggleButton`/`ReadyToggleText`, visible only while in a party), and a floating/anchored
name plate (crown + name + ready check in a pill, a HOST badge underneath - crown AND the badge
both mark the LEADER) is a new default asset alongside the drawer's rows. Chat, app bar and a
matchmaking cluster follow in the same shape.

| Piece | Where | What it does |
|---|---|---|
| `UFoundrySocialSubsystem` | `FoundryFSDK` (core) | The ONE social poller: cached friends / blocked / party / invites / pending count / own identity, a 10 s open / 30 s closed cadence (`SetPanelOpen`), every action (`SendFriendRequest`, `InviteByUsername`, `RemoveFriend`, `BlockPlayer`, `UnblockPlayer`, `RequestToJoin`, `SetReady`, ...), `IsSelfReady()`/`IsLeader(FoundryId)` reads, `OnChanged` / `OnPartyChanged` / `OnActionFailed`, and `SetFixture` for dev fixtures. Your own model reads from it; never poll the subsystem twice. |
| `UFoundrySocialDrawer`, `UFoundryFriendRow`, `UFoundryInviteRow`, `UFoundryFriendMenu` | `FoundryFSDKUI` | The C++ parents. They bind widgets BY NAME (`BindWidgetOptional` - a WBP with half the names still compiles) and push state; the look lives in the WBP. `GetMemberTint` is a `BlueprintNativeEvent` seam for your palette; `OnWhisperRequested(FoundryId, DisplayName)` is where Send Message hands off to your chat. A party row's `ReadyIcon` (`UFoundryFriendRow`) shows iff the member is joined and ready; the drawer's `ReadyToggleButton`/`ReadyToggleText` (visible only while in a party) toggles your own ready flag via `UFoundrySocialSubsystem::SetReady`. |
| `UFoundryPartyNameplate` | `FoundryFSDKUI` | A floating/anchored party-member label - `NameText` (tinted via the `GetNameTint` `BlueprintNativeEvent` seam, default Primary for the local player), `CrownIcon` + `HostBadge` (both mark the party LEADER), `ReadyIcon` (the member's ready flag). One call, `Setup(Name, bLeader, bReady, bLocal)`; `OnPlateUpdated()` fires after every Setup. No motion. |
| `UFoundryPauseMenu`, `UFoundryConfirmDialog` | `FoundryFSDKUI` | The pause menu / confirm dialog C++ parents - same bind-by-name-and-push-state contract. `SetContext(Lobby\|Match)` relabels the pause menu (or it resolves the context itself, from the host, at Construct); its destructive action opens the confirm through `UFoundryUIWidgetBase::OpenConfirmDialog`; `OnPrimaryConfirmed(Context)` fires once it is confirmed. |
| `UFoundrySettingsMenu`, `UFoundryKeybindRow` | `FoundryFSDKUI` | The settings menu: a full-screen two-pane layout (left: Video/Audio/Interface/Controls, scrolling; right: a description pane - hover a row, read what it does, with an optional `Previews` image per row) and one Controls-section row. Video is STAGED into a pending struct and committed by `ApplyButton` (`SetFullscreenMode`/`SetScreenResolution`/`SetOverallScalabilityLevel`/`SetFrameRateLimit`/`SetVSyncEnabled` + `ApplySettings(false)` + `SaveSettings()`, all at once); Back/Escape with changes pending just discards them (nothing was ever written); the top-right `CloseButton` (X) does exactly the same thing. Audio/Interface read/write `UFoundryGameUserSettings` (applying live, saving on release) and hide themselves when the project isn't using one; Controls lists `UFoundryUISettings::RebindableContexts`' player-mappable rows via Enhanced Input user settings, applying immediately, and `ResetAllKeysButton` confirms ("Reset all controls?") through `OpenConfirmDialog` before resetting - see "Persistence + rebinding" below. Every combo/checkbox/slider takes the Hand cursor and lights up (`FoundryUITheme::CompositeOver`) on hover - the checkbox/combo brushes are built once by the generator, the slider's is recomputed every tick it is hovered (`SetSliderHandleColor`/`SetSliderBarColor` have no static hover state). |
| `UFoundryGameUserSettings` | `FoundryFSDKUI` | The kit's persistence base (`UGameUserSettings` subclass - set it as your project's `GameUserSettingsClassName`): volumes, `UIScale`, `bReducedMotion`, `ApplyAudio(WorldContextObject)` (pushes `UFoundryUISettings::SoundMix` + overrides the three sound classes), `OnInterfaceSettingsChanged`. Subclass it to add your own fields (developer mode, keybind defaults, ...) - `Get()` always resolves the one true `GEngine->GetGameUserSettings()` object, never a cached copy. |
| `IFoundryMenuHost` | `FoundryFSDKUI` | The seam between the kit's menus and your player controller - see below. |
| `UFoundryUIWidgetBase` | `FoundryFSDKUI` | `Show` / `SetText` / `UseHandCursor` helpers, `PlayOrTween` (plays a bound `UWidgetAnimation` when the WBP has one, else a code tween - every default animates with no Sequencer work, and a hand-authored animation wins when present), `FindMenuHost()` (the owning player controller when it implements `IFoundryMenuHost`, else null + a one-time WARN), `ApplyKitTooltips(Widget)` (wraps every ToolTipText already set on Widget's tree in a `UFoundryTooltip` pill - called automatically from here for every kit widget; call it yourself for a non-kit widget, e.g. Goo Crew's lobby), `SetKitToolTip(Target, Text)` (the runtime counterpart, for a tooltip whose text changes later), `bRetakeFocusOnClick` (protected - a click on a non-focusable backdrop still lets Escape close the widget afterward; the pause menu, confirm dialog and settings menu turn it on), and `OpenConfirmDialog(...)` (creates + pushes a `UFoundryConfirmDialog` through the host - the shared "confirm before a destructive action" seam the pause menu and the settings menu's RESET ALL both go through; the caller binds `OnConfirmed`/`OnCancelled`). |
| `UFoundryTooltip` | `FoundryFSDKUI` | The kit's own tooltip pill - a small `LabelText` (`SetLabel`) wrapped around whatever `ApplyKitTooltips`/`SetKitToolTip` are asked to show, replacing the engine's default tooltip bubble everywhere in the kit. |
| `UFoundryUISettings` | Project Settings > Game > Foundry UI | `AccountUrl` (the Manage account link), the ten default widget classes incl. `DefaultPartyNameplate`/`DefaultTooltip` (`TSoftClassPtr`, point them at your copies to restyle), the palette (`FFoundryUIPalette`), the audio refs (`SoundMix`/`MasterSoundClass`/`MusicSoundClass`/`SFXSoundClass`), `RebindableContexts` (the Enhanced Input mapping contexts the Controls section lists). |
| `Content/UI/Social/WBP_Foundry*` | plugin Content | The default Widget Blueprints (drawer, friend row, invite row, friend menu, party nameplate), GENERATED from a C++ spec by the editor commandlet below (trees in `Content/UI/Social/TREES.md`). Duplicate one into your project to restyle it; a duplicate keeps the parent class and every binding. |
| `Content/UI/Menus/WBP_Foundry*` | plugin Content | `WBP_FoundryPauseMenu` / `WBP_FoundryConfirmDialog` / `WBP_FoundrySettingsMenu` / `WBP_FoundryKeybindRow` / `WBP_FoundryTooltip`, generated the same way (trees in `Content/UI/Menus/TREES.md`). |
| `Content/UI/Icons/icon_*` | plugin Content | White glyphs tinted in UMG (paper plane, person +/-, block, group +/?, users, close, search, chevrons, check, crown). Sources + generator: `Tools/icons/make_icons.py` (Pillow). |
| `FoundryFSDKUIEditor` | editor module | `UnrealEditor-Cmd.exe <project> -run=FoundryUIBuild [-dump] [-verifyicons] [-profile=<json>]` regenerates the default WBPs + imports the icons (idempotent; `-dump` prints the trees; `-verifyicons` proves the imported icons' mip/filter settings; `-profile` builds a GAME's own skinned copies - see below). Only needed when the kit's spec (or a game's profile) changes - a player-facing build never runs it. |

**`IFoundryMenuHost`** is the seam between the kit's menus and your player controller: five
`BlueprintNativeEvent`s - `RequestPushMenu(Menu)`, `RequestPopMenu()`, `RequestOpenSettings()`,
`RequestLeaveMatch()`, `GetPauseContext()` (`EFoundryPauseContext::Lobby` or `Match`). The pause
menu and confirm dialog never call `AddToViewport` / `RemoveFromParent` themselves when a host is
available - they ask it, through `UFoundryUIWidgetBase::FindMenuHost()` (the owning player
controller, cast to the interface; null + a one-time-per-class WARN when it doesn't implement it,
falling back to `AddToViewport`/`RemoveFromParent` so the kit still works with no host at all). The
`Request` prefix exists so a game whose controller already has its own `PushMenu` / `PopTopMenu` /
`OpenSettingsMenu` / `LeaveMatch` (Goo Crew's `AGooCrewPlayerControllerBase`) can implement the
interface by forwarding to them, with no name clash. Goo Crew's match controller
(`AGooCrewPlayerController`) overrides `GetPauseContext_Implementation` to `Match`; the shared base
defaults to `Lobby`.

`UFoundryUISettings`'s defaults are soft class references (`TSoftClassPtr`), so nothing in code
hard-references `Content/UI/Social` for the cooker to find on its own - the plugin's own
`Config/DefaultGame.ini` (`+DirectoriesToAlwaysCook=(Path="/FoundryFSDK/UI")`) keeps the generated
WBPs and the icon set in every cook, with no project-side config needed.

Zero-work path: a host widget that has no `Drawer` slot can create the default from
`UFoundryUISettings::Get()->DefaultSocialDrawer` and add it to its root canvas (Goo Crew's lobby
does exactly that - `UGooLobbyWidget::NativeOnInitialized`). Restyle path: duplicate
`/FoundryFSDK/UI/Social/WBP_FoundrySocialDrawer` (and the row / menu WBPs) into your project,
reparent the copy to your own subclass if you override a seam, set the classes in its Class
Defaults (or the project settings), and change the brushes. Rules the kit follows and expects:
a UI click never blocks on the SDK core (every subsystem call is a worker call), destructive
actions confirm, a right-click is an explicit menu, the game never sets presence (the launcher
owns it), and the game's own identity is the redacted read (foundryId, display name, username).

**`-profile` automates the restyle path.** Instead of duplicating the navy WBPs by hand and
reparenting/recolouring them in the Designer, point the commandlet at a JSON file
(`{out, prefix, drawerParent, nameplateParent, palette{}, fonts{regular,bold,heading},
radii{panel,input,button}}`, every field optional and additive over the plugin's own
navy/Roboto/24-16-16 defaults) and it generates your game's own skinned copies directly -
`<out>/<prefix>Drawer` (reparented to `drawerParent` when given), `<prefix>FriendRow`,
`<prefix>InviteRow`, `<prefix>FriendMenu`, `<prefix>Nameplate` (reparented to `nameplateParent`
when given - the other three always parent to the plugin's own row/menu classes). It also prints
the matching `[/Script/FoundryFSDKUI.FoundryUISettings]` ini block (`DefaultSocialDrawer`/
`DefaultFriendRow`/`DefaultInviteRow`/`DefaultFriendMenu`/`DefaultPartyNameplate` + the resolved
`Palette=(...)` in linear floats) so pointing
your project's `DefaultGame.ini` at the copies is a paste, never a hand-derivation - see Goo Crew's
own `SourceAssets/design/foundry-ui-profile.json` + `Config/DefaultGame.ini` for a worked example.
You still restyle the GENERATED copies in the Designer afterward (DrawerAnim, anything beyond the
profile's own knobs) - `-profile` only replaces the duplicate-and-recolour step, never the kit's
"the look lives in the WBP" contract. Run with no `-profile` at all and the output (and `-out`'s
existing behavior) is byte-identical to before this flag existed.

The same file also carries `menus: {out, prefix}` for the pause menu / confirm dialog / settings
menu / keybind row (absent - falls back to the social `out`/`prefix` above, so a profile with no
`menus` object still gets all four generated right alongside the drawer) and
`pauseParent`/`confirmParent`/`settingsParent`/`keybindRowParent` (each resolved exactly like
`drawerParent`), producing `<menusPrefix>PauseMenu` / `<menusPrefix>ConfirmDialog` /
`<menusPrefix>SettingsMenu` / `<menusPrefix>KeybindRow` and the matching `DefaultPauseMenu` /
`DefaultConfirmDialog` / `DefaultSettingsMenu` / `DefaultKeybindRow` ini lines. Goo Crew's own
profile points `menus.out` at `/Game/UI/Menus` with `prefix: "WBP_Goo"`.

### Persistence + rebinding — `UFoundryGameUserSettings` and three Enhanced Input prerequisites

The settings menu's Video tab needs nothing beyond the engine's own `UGameUserSettings`. Audio,
Interface and Controls each need a small amount of project wiring first:

- **`GameUserSettingsClassName` must point at a `UFoundryGameUserSettings` subclass**
  (`Config/DefaultEngine.ini` `[/Script/Engine.Engine] GameUserSettingsClassName=/Script/
  YourGame.YourGameUserSettings`) - without it `UFoundryGameUserSettings::Get()` returns null (one
  WARN per process), and the Audio + Interface sections hide themselves. Goo Crew's subclass,
  `UGooCrewGameUserSettings`, also shows the migration shape: add your own fields, and if a project
  is migrating off its own ad-hoc `USaveGame` persistence, import it once from `LoadSettings`
  (`Settings/GooCrewGameUserSettings.cpp` copies the old slot's fields in on first load, then never
  touches it again).
- **`bEnableUserSettings=True` under `[/Script/EnhancedInput.EnhancedInputDeveloperSettings]`**
  (`Config/DefaultInput.ini`) turns on Enhanced Input's player-mappable-key system at all; without
  it `GetUserSettings()` returns null and the Controls section shows its "disabled for this
  project" note instead of a list.
- **`UFoundryUISettings::RebindableContexts` must name at least one `UInputMappingContext`** (Project
  Settings -> Game -> Foundry UI) - empty means "This game has no rebindable controls." The context
  itself still needs its individual mappings marked player-mappable (see the next paragraph) or the
  list comes back empty even with a context configured.

A mapping only shows up as a row once it carries a `UPlayerMappableKeySettings` (Setting Behavior =
Override Settings, with a `Name` + `DisplayName`) - that is an asset-editing step, not a Project
Settings toggle, so it is done once per mapping via editor Python rather than by hand per mapping in
the Designer. `SourceAssets/tools/set_mappable_keys.py` is Goo Crew's worked example: run headless
(`UnrealEditor-Cmd.exe GooCrew.uproject -run=pythonscript -script=SourceAssets/tools/
set_mappable_keys.py -unattended -nopause -stdout`), it names IA_Jump and the four IA_Move key
mappings (W/A/S/D) and leaves the gamepad stick axes and IA_Look/IA_MouseLook alone - adapt the
`NAMED_MAPPINGS` table for your own context. `UFoundryKeybindRow` only ever shows slot
`EPlayerMappableKeySlot::First` (keyboard/mouse) rows; gamepad slots are a v2 follow-on.

---

## 6. Ship it: package, push, host, publish

The `foundry` CLI drives the pipeline from a `.foundry/config.yml` in your project root
(`foundry init --template ue5-game` writes it, section 2.2). Sign in once with
`foundry login`, register the game once in the console (or
`foundry games create --name "Goo Crew"` — the slug is derived from the name and is permanent),
and put your publisher handle + the slug in the config.

```yaml
# .foundry/config.yml  (Conquest's, with the names changed)
schemaVersion: "1"
kind: game-publisher
name: Goo Crew

publisher: your-publisher-handle
gameId: goo-crew                     # the slug from the console

build:
  type: ue5
  uprojectPath: GooCrew.uproject
  ueRoot: D:/UnrealEngine            # your source build
  executableRelpath: Windows/GooCrew.exe
  clientConfig: Shipping             # real releases ship Shipping (console/debug stripped)
  chunking: true                     # fail the package if content cooks to one monolithic container

server:
  ueRoot: D:/UnrealEngine
  uprojectPath: GooCrew.uproject
  serverTarget: GooCrewServer        # the Server target from section 2.1
  dockerfile: Docker/Dockerfile
  imageName: goo-crew-server
```

The server needs a `Docker/Dockerfile`. `foundry package --server` cross-compiles and stages
the Linux server to `Saved/StagedBuilds/LinuxServer/`, then runs `docker build` with
`Saved/StagedBuilds/` as the context, so the Dockerfile `COPY`s `LinuxServer/`. This one is
self-contained (no extra files in the context) and is what `foundry init --template ue5-game`
writes:

```dockerfile
# Docker/Dockerfile
# Stage 1: the staged server minus its debug symbols (~1.4 GB the server never reads).
FROM ubuntu:22.04 AS staged
COPY LinuxServer/ /server/
RUN find /server \( -name '*.debug' -o -name '*.sym' -o -name '*.pdb' \) -delete

# Stage 2: the image. A UE Linux server needs only glibc + TLS roots (OpenSSL is static).
FROM ubuntu:22.04
RUN apt-get update \
 && apt-get install -y --no-install-recommends ca-certificates libc6 \
 && rm -rf /var/lib/apt/lists/*
# UE dedicated servers REFUSE to run as root; the ELF loses its +x bit on Windows filesystems.
RUN useradd -m -u 1000 ueserver
COPY --from=staged --chown=ueserver:ueserver /server/ /server/
RUN chmod +x /server/GooCrew/Binaries/Linux/GooCrewServer
USER ueserver
EXPOSE 7777/udp
# The platform hands the container FOUNDRY_GAME_PORT and FOUNDRY_AUTH_BASE. The server loads
# ServerDefaultMap from Config/DefaultEngine.ini; put a map name first to override.
ENTRYPOINT ["/bin/sh", "-c", "exec /server/GooCrew/Binaries/Linux/GooCrewServer -Port=${FOUNDRY_GAME_PORT:-7777} -FoundryAuthBase=${FOUNDRY_AUTH_BASE:-https://auth.foundryplatform.app} -unattended -stdout -FullStdOutLogOutput"]
```

Set `ServerDefaultMap` (and `GameDefaultMap`) in `Config/DefaultEngine.ini` under
`[/Script/EngineSettings.GameMapsSettings]` so the server knows what to load.

Then, in order:

```sh
foundry package --server --version 0.1.0               # Linux cook + docker build + save -> <gameId>-server-0.1.0.tar
#   -> prints the artifact path (a temp folder unless you pass --out <dir>).
#      The server is always cooked in the Development configuration.
foundry fcm push <the .tar> --type server --version 0.1.0 --game goo-crew
#   -> prints the build id ("Uploaded build <id>"); keep it for the queue below.
#   -> the platform scans the image. Once it is CLEAN, press Promote on that build in the console
#      (Content Mesh -> your game -> Builds), signed in as the account that uploaded it: that is what provisions
#      the game's own server fleet and puts the build on it. While your organization is new,
#      Foundry reviews each promotion before it rolls out; the console shows it as waiting for
#      review. A server version is never set through a channel.

foundry keys generate                                   # once: creates your signing key on this machine and
                                                        # registers its public half; you sign your own
                                                        # releases, Foundry never holds your private key
foundry package --client --version 0.1.0               # Windows cook -> Saved/StagedBuilds/Windows
foundry fcm publish Saved/StagedBuilds/Windows --version 0.1.0 --prerelease
#   -> a test build (the "snapshot" channel), not listed publicly, that you and your testers install
#      from the launcher.
#      Drop --prerelease when the release is public; move the pointer with `foundry fcm channel set`.
#      (--managed = platform-held KMS signing, available once Foundry has enabled it for your org.)
```

Create the matchmaking queue in the console (**Matchmaking → New queue**) or from the CLI. Its
name — `<game-slug>/<mode-slug>` — is what `FindMatchAuthenticated` takes. **The queue must name
the server build it runs** — **Server build** in the console's queue editor, `--server-build` on the
CLI, with the id `foundry fcm push` printed. A queue left without one cannot place a match for
your game:

```sh
foundry fmms queue create --game goo-crew --mode-slug spread --display-name "Spread" \
  --teams 4 --team-size 12 --min-players 4 --backfill --server-build <build-id>
#   -> queue "goo-crew/spread": up to 4 teams of 12, a match starts at 4 players,
#      later searchers join in progress.
```

Foundry's own walkthrough of this pipeline is the **Goo Crew** series: Ep1 sign in, Ep2 host
it, Ep3 match it, Ep4 ship it.

### Not available yet

- **Steam sign-in** (section 3.5).
- **Putting a whole Steam lobby into one match.** Follows Steam sign-in.

Need help? Open a ticket at <https://foundryplatform.app/help> or write to
support@foundryplatform.app.

---

## 7. Security model, in one paragraph

The client holds **no secrets**: its only credential is a 15-minute, matchmaking-scoped player
token handed over by the launcher, never a password, never the account session. The client can
call **only player-scoped routes** (sign-in probe, matchmaking, chat, social) and every check is
enforced server-side. The server endpoint a matched player receives is an **opaque rendezvous**
(`ip:port` today, a relay later) and is useless without the platform-signed **match token** the
server verifies before admitting anyone. The match-token verifier and OpenSSL are compiled
**only** into the Server target — absent from the player binary, not merely unreachable.

---

## 8. Layout

```
FoundryFSDK/
  FoundryFSDK.uplugin
  Source/FoundryFSDK/
    FoundryFSDK.Build.cs                     # compiles the vendored C core; server gate (UE_SERVER)
    Public/FoundryFSDKSubsystem.h            # sign-in, low-level matchmaking, chat, social (BP + C++)
    Public/FMMSSubsystem.h                   # the matchmaking orchestrator: FindMatchAuthenticated -> travel
    Public/FoundryFSDKServer.h               # FFoundryFSDKServer: token gate + lifecycle (Server target only)
    Public/FoundryConsoleSubsystem.h         # the Shipping-safe developer console (~)
    Public/FoundrySocialSubsystem.h          # the one social poller the UI kit + your model read
    Public/FoundryFSDKSteamServer.h          # types for ValidateSteamPlayer (Server target only)
    Private/FoundryFSDKSteam.cpp             # Steam sign-in, client: LoginWithSteam + the join ticket
    Private/FoundryFSDKSteamServer.cpp       # Steam sign-in, server: prove the SteamID at join
    Private/FoundryFSDKLauncherHandoff.cpp   # FOUNDRY_IPC: the launcher -> game session handoff
    Private/FoundryFSDKTransport.cpp         # engine HTTP + WebSockets behind the core's transport seams
    Private/FoundryFSDKVerifier.cpp          # OpenSSL RS256 + JWKS (server only)
    Private/FsdkCore/                        # vendored fsdk-core (C), compiled by UBT
  Source/FoundryFSDKUI/                      # opt-in UMG default UI kit (social drawer first) - section 5.1
  Source/FoundryFSDKUIEditor/                # -run=FoundryUIBuild: regenerates the default WBPs + icons
  Content/UI/Social/, Content/UI/Icons/      # the generated default widgets + glyphs (TREES.md = the spec)
  Tools/icons/make_icons.py                  # the glyph generator (Pillow); PNG sources under Content/UI/Icons/src
  LICENSE                                    # Apache-2.0
```

The vendored `Private/FsdkCore/` is a copy of the `fsdk-core` translation units. The server and
token units are wrapped in `#if FOUNDRY_FSDK_SERVER`, which `FoundryFSDK.Build.cs` defines only
for `TargetType.Server`; on every other target they compile to empty translation units. When
re-vendoring from `fsdk-core`, re-apply that gate — upstream does not carry it.

## Troubleshooting

| Symptom | Cause |
|---|---|
| `AutoLoginFromLauncher` → `NotAuthenticated` in the editor | Expected: no launcher session. Use `-DevMode` + `foundry login` (section 3.1). |
| Client joins, then immediately returns to the menu; server log says `CloseReason=Upgrade` | `ProjectVersion` mismatch in the net handshake. Section 3.4. |
| Server log `ValidatePlayer rejected: ...` on every join | The server cannot reach the JWKS at `<FoundryAuthBase>/.well-known/jwks.json`, or the token was minted for another match. Check `-FoundryAuthBase` and the container's outbound HTTPS. |
| `MyGameServer` is not a build target | The engine is a Launcher (binary) install, or the `Server.Target.cs` was added without regenerating project files. |
| Container exits at once with `Refusing to run with the root privileges` | Run the server as a non-root user (the Dockerfile above). |
| `foundry package --server`: `Dockerfile not found` / `COPY LinuxServer/` fails | The Dockerfile path is `server.dockerfile` in the config; the build context is `Saved/StagedBuilds/`, so every `COPY` source must live there. |
| Join refused: `unproven Steam identity` / `Steam support not compiled in` | A claimed SteamID met `ValidatePlayer` without a held Steam session (use `PreLoginAsync`), or the server was built without Steam. Section 3.5. |
| Join refused: `Steam game server API not initialised` | `OnlineSubsystemSteam` is off on the server, or `libsteam_api.so` / `steamclient.so` / `steam_appid.txt` is missing. Section 3.5. |
| Join refused: `Steam game server is not logged on to Steam` | No session was created (nothing logs the server on), the logon has not finished, or Steam is unreachable. Section 3.5. |
| Join refused: `Missing or malformed Steam ticket` | The client travelled without `?steamticket=`: Steam was unavailable, or a custom travel path skipped `GetSteamTravelOption`. |

## License

[Apache-2.0](LICENSE). Copyright 2026 Foundry Media LLC.
