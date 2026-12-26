# UT4 Convergence

Convergence is an unofficial Unreal Tournament 4 community project for voice
and related player features. It is linked to the separate [UT4 Community Launcher](https://github.com/CounterRebel/netcodeplus-launcher),
not the launcher itself. Neither project is affiliated with or endorsed by Epic
Games, Unreal Tournament, or Vivox.

The Convergence SDK replaces the discontinued Vivox voice service with a
community relay. It also provides an in-game speaking overlay and supports the
standalone Convergence Friends List, with presence and joining friends' matches.
This is a temporary friends list until master server updates are available again.
The standalone client uses the community master server for account login; it
does not replace the game's native friends panel.

The launcher integration packages the voice SDK and speaking overlay DLLs. Its
Add-ons page also includes an optional Convergence Friends List using the
launcher's existing account, without the standalone client or its updater.
Enable voice before enabling the list; turning voice off also turns the list off.
The launcher opens the separate Convergence Friends List window after a voice
launch. It shows accepted friends, requests, and advertised match presence;
voice-only presence is not yet available through the launcher. Use Alt+Tab to
reach the window while playing. The launcher must stay open for the window's
session; when the launch setting is Close, it minimizes instead while friends
are enabled. To join an advertised joinable friend, start UT4, select the
friend, and choose Join Friend's Match. The client sends a best-effort join
request to the master server and then injects the console command into the
selected game window; the endpoint does not confirm eligibility or guarantee
entry. If the handoff fails or is interrupted, check the game before retrying.
Other launcher features, such as its server browser, belong to the separate
community launcher. The addon integration remains under development.

## Current status

The project has reached a working local-test stage and the latest pass includes
several critical usability fixes:

- The replacement `vivoxsdk_x64.dll` builds and loads in the UT4 Vivox plugin
  path.
- Push-to-talk behavior has been corrected so the mic is not forced open and the
  client honors the actual PTT state.
- Match-room and team-color routing uses the trusted observer roster when the
  operator enables it, and fails closed when that roster is absent or stale.
  Legacy client-declared routing remains limited to the test-only compatibility path.
- In-game per-player mute is supported through the Vivox-compatible request
  path; the participant-mute request now succeeds and suppresses only that
  player's playback locally.
- The relay supports channel membership, voice routing, participant departure
  handling, and authenticated session lifecycle management.
- The relay client and server perform mutual authentication with a 256-bit
  pre-shared key.
- Relay traffic is encrypted and tamper-protected with AES-256-GCM.
- Each direction uses separate keys and strictly increasing sequence numbers.
  Replayed or out-of-order frames are rejected.
- Audio capture, Opus encoding/decoding, playback, and relay integration have
  been tested through the project test targets.
- The security unit tests and socket integration tests pass.
- Separate player and relay-host packages are available under
  `session-state/files/`.
- A relay host with a directly reachable TCP port is live and has been
  verified reachable for client testing.
- The client now renews both the game login and the voice relay ticket on
  every launch, fixing a bug where voice chat silently stopped working once
  the relay ticket expired (roughly every 6 hours).
- `voice-bans.txt` is also the Convergence ban authority. New Convergence
  enrollment is refused, and active games launched through either supported
  Convergence launch path are closed after the next signed-ticket renewal
  check; regular unmodified UT4 is unaffected.
- The current standalone launch script no longer checks for updates, and the
  source installer rejects the legacy update command. Older distributed
  packages still contain the original updater and are not changed by a build.

This is still an experimental project. It has been tested locally, but it has
not yet completed a broad public multiplayer test.

## Repository layout

- `stub_sdk/` - replacement Vivox-compatible DLL and SDK-facing behavior
- `relay/` - authenticated and encrypted voice relay
- `audio/` - capture, Opus codec, buffering, mixing, and playback code
- `abi-tests/` - ABI and layout investigation tools
- `session-state/files/gamer-client-package/` - player installation package
- `session-state/files/master-server-package/` - relay-host installation package
- `session-state/files/UT4-Voice-Client.zip` - packaged player files
- `session-state/files/UT4-Voice-Master-Server.zip` - packaged relay-host files

The detailed installation instructions are in the package `README.txt` files.

## Security model

The relay does not accept application traffic until the client and server have
completed a challenge-response handshake using `VIVOX_RELAY_KEY`. After that,
all relay frames use AES-256-GCM with direction-specific keys, authenticated
metadata, sequence numbers, tamper detection, and replay rejection.

The relay key is a shared secret for the test group. It is not a UT4 account
password and must not be committed to source control, posted publicly, or sent
through an unsecured channel. If the key is exposed, generate a new one and
restart the relay and all clients.

Team and match claims are verified only when an operator deploys the trusted
observer roster. Without that roster, production team routing fails closed;
legacy client-declared routing is limited to the test-only compatibility path.
See `relay\README.txt` for the trusted observer-roster deployment model and its limitations.

## Building

On Windows, install Visual Studio 2026 with the Desktop development with C++
workload, the Windows SDK, and CMake. In an x64 developer PowerShell at the
repository root, build the proxy DLL, client helper, installer, relay and ticket
service:

```powershell
cmake -S . -B build-source -A x64
cmake --build build-source --config Release
ctest --test-dir build-source -C Release --output-on-failure
```

Build the real-audio replacement SDK separately. CMake downloads Opus 1.5.2
from Xiph and checks the archive hash; the first configure needs internet
access.

```powershell
cmake -S stub_sdk -B build-sdk -A x64 `
  -DSTUB_CONNECTOR_CREATE_SUCCESS=ON -DSTUB_LOGIN_SUCCESS=ON `
  -DSTUB_GROUP_CREATE_SUCCESS=ON -DSTUB_SESSION_ADD_SUCCESS=ON `
  -DSTUB_TRANSMIT_ALL_SUCCESS=ON -DSTUB_PARTICIPANT_ADDED_SUCCESS=ON `
  -DSTUB_REAL_AUDIO=ON
cmake --build build-sdk --config Release
ctest --test-dir build-sdk -C Release --output-on-failure
```

The outputs are under `build-source\Release` and `build-sdk\Release`.
The legacy Vivox identification probe has been removed from the proxy build;
previously built archives and installed DLLs are not changed by this fix and
must not be treated as probe-free. Rebuild the payload before distributing it.
These builds do not use a binary packer. They compile the binaries; they do not
by themselves produce a usable installer package. The current installer still
requires the separately signed package described in `ticket_service\README.txt`.
The package builder uses CMake for the client executables as well as both DLLs;
CMake must be on PATH, or its full path can be supplied with
`-CMakeExecutable`. Publishing a trusted installer also requires the pinned
publisher signing certificate and private key. See `relay\README.txt` and
`stub_sdk\README.txt` for individual commands.

### Reproducible builds

Anyone can build the two integration DLLs from this source and compare the
resulting SHA-256 hashes against a release's signed manifest entry; no
pre-built binary needs to be trusted. The build is plain CMake + MSVC with no
packer, obfuscator, or post-link step, and the only external dependency
(Opus 1.5.2) is fetched by CMake and checked against a pinned hash before use.

The following toolchain is known to produce a working build and is a
reasonable baseline to match for a bit-for-bit comparison:

- Visual Studio 2026 (installer version `18.13.2`, `18.13.12514.329`), Desktop
  development with C++ workload
- Windows 10 SDK `10.0.26100.0`
- CMake `4.3.1` (the copy bundled with Visual Studio is sufficient)

Different compiler/SDK versions can still produce a correct, working DLL; they
are just not guaranteed to produce byte-identical output. Record the toolchain
versions used for any build whose hash is published in a signed manifest entry.

To build the two-DLL ZIP for the community launcher integration, run:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tools\Build-ConvergencePayload.ps1
```

This produces `build-convergence-payload\Convergence.zip` and prints the
SHA-256 hashes of the ZIP and both DLLs. The launcher accepts only the two
root-level DLLs in this archive; additional entries are rejected. The script
does not sign or publish a manifest; the launcher's signed-manifest integration
must be completed before this ZIP can be installed through it. The signed offer
must list approved original Vivox DLL SHA-256 hashes; an unknown original is
rejected rather than replaced. A replacement DLL is not accepted as its own
original, even if its hash is mistakenly included in that list. The launcher
working tree saves copies beside the replaced DLLs as `vivoxsdk_x64.dll.original`
and, when an original exists, `version.dll.original`. It also keeps a managed
backup and refuses to overwrite an existing `.original` file. Older installs
retain their existing backup layout. The optional manifest entry and the
install/restore code, with their own tests, are submitted as their own PR
against the launcher. Wiring that code into the launcher's UI and its
existing elevation path for protected game folders (the launcher already has
elevated install flows for other add-on types) is the launcher maintainers'
own integration decision, not something this project does on their behalf.
The signed-offer status check and voice-ticket renewal operation (guarded by
account and sign-in session identity) are implemented in the launcher working
tree, but the addon is not yet reachable in a public release: its signed,
published update manifest does not list a `convergence` entry yet, so the
Add-ons tab will not offer it until that manifest is updated and re-signed by
the launcher's maintainers. A headless Windows worker tracks a directly
spawned game and renews its ticket once installed. Voice launches require a UT4
sign-in in the community launcher; they do not invoke the separately installed
standalone client or its legacy updater.

The rebuilt SDK reads `%LOCALAPPDATA%\UT4VoiceRelay\connection.ini`, containing
`[Connection]`, `relay_host` and `relay_port`. The community launcher's voice
enrollment code creates this file from inherited legacy relay overrides, or the
deployed endpoint when those are absent. It preserves and validates an existing
file. The standalone installer invokes its helper as the signed-in user to
create the file with the same precedence. The standalone friends presence
helper also uses this endpoint. Invalid values stop SDK initialization and
presence queries. If no file exists, legacy environment overrides and then
the SDK's loopback defaults are used. The standalone installer does not write
persistent environment variables, but it still requires administrator access
for its existing game-file installation and recovery path.

## License

This project is licensed under the [Apache License, Version 2.0](LICENSE).
The source is openly available in this repository: anyone can read it, build
it themselves with the toolchain above, and verify the resulting DLLs against
a signed manifest entry's published hashes. Vendored third-party code (e.g.
`third_party/MinHook`) keeps its own licence; see the respective directory.

## Contributing and access

Issues and pull requests are welcome. People who want to help test or improve
the system, or who have questions about the relay/security model, can also
reach the project author directly on Discord.

## Important note

This project is independent work and is not an official Epic Games or Vivox
release. It is intended to restore a practical voice-chat option for the UT4
community while the original service is unavailable.
