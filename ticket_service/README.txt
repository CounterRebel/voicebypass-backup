Ticket-issuing service
=======================

What this is
------------
A small, standalone HTTPS-fronted service that lets a player get a signed
per-account relay ticket (relay/ticket.h) automatically, using the login
session they already have in the UT4 client -- no separate password or key
to type in, and no change whatsoever to UT4MasterServer.

It exposes three endpoints:

	POST /configuration
	Body: {}
	Response: {"oauth_client_id":"<non-secret client id>",
			   "relay_key_provisioned":true,"ticket_ttl_seconds":21600}

	POST /enroll
	Body: {"exchange_code":"<one-time code from the launcher's login session>"}
	Response: {"ticket":"<hex-encoded relay ticket>",
			   "relay_key":"<64 hex characters>"}     (200)
		   or {"error":"..."}                           (4xx/5xx)

	POST /convergence-status
	Body: {"ticket":"<signed relay ticket>"}
	Response: {"banned":false}                          (200)
		   or {"error":"convergence_banned"}            (403)

The configuration endpoint exposes no OAuth secret. It lets the launcher verify
the actual deployed OAuth client id, relay-key provisioning, and ticket lifetime
before minting an enrollment code. The status endpoint grants no relay or game
access. It only verifies the signed account identity and checks the same
voice-bans.txt used by the relay. Both supported Convergence launch paths refuse
a banned account before launch and close an active game after the next
ticket-renewal check.

How a ticket gets issued, end to end
-------------------------------------
1. After explicit voice opt-in, the launcher checks POST /configuration and
   requires the known Launcher OAuth client id, relay-key provisioning, and a
   ticket lifetime of at least one hour. This verifies the actual deployment,
   not merely the source default.
2. The launcher mints an enrollment exchange code from its existing signed-in
   session and POSTs it to /enroll before creating the separate game code.
   UT4MasterServer keeps one active code per account, creating client, and code
   kind, so another mint in that scope replaces it. Enrollment is allowed to
   finish or time out before the game-code request; failure disables voice but
   does not block launching the game.
3. This service redeems the code with the UT4MasterServer itself
   (POST /account/api/oauth/token, grant_type=exchange_code). The source
   default identifies the Launcher OAuth client; deployment can override it.
   The master server validates the code and identifies its account.
4. This service calls GET /account/api/oauth/verify with the resulting
   access token to read back the verified account_id.
5. This service signs a Ticket (relay/ticket.h) naming that account_id
   and an expiry, using VIVOX_TICKET_KEY. Only the issuer and verifying relay
   hold this key; it must never reach game clients.
6. The encoded ticket and provisioned relay key are returned to the launcher.
   It protects them in a per-game CurrentUser DPAPI file and passes only that
   file's path to the opted-in game process. The game mints no ticket and reads
   no launcher refresh token.

Why this is safe
-----------------
* This service never asks for or sees a password.
* The exchange code is one-time-use and already tied to one account by the
  master server itself -- a caller cannot lie about whose account a code
  belongs to.
* VIVOX_TICKET_KEY is a second, independent secret from the relay's own
  VIVOX_RELAY_KEY (secure_transport.h). Neither key, if leaked, lets an
  attacker forge the other.
* The OAuth client configuration is deployment-dependent; don't infer the
  deployed client from the source default or disclose configured credentials.

Deployment
----------
Build with the repository CMake project:

	cmake --build build --config Release --target ticket_service

For a standalone MSVC build from this directory:

	cl /nologo /EHsc /std:c++17 main.cpp bcrypt.lib crypt32.lib ws2_32.lib winhttp.lib /Fe:ticket_service.exe

Run with these environment variables set:

	VIVOX_TICKET_KEY        required. 64 hex characters (32 random bytes).
							 Generate once; share only with the verifying relay.
							 Never distribute this signing key to game clients.
	MASTER_SERVER_HOST       optional. Default "master-ut4.timiimit.com" --
							 this MUST be the real account/game API domain
							 (check [OnlineSubsystemMcp.AccountServiceMcp]
							 Domain= in the client's own Engine.ini), not a
							 marketing/website domain that happens to share
							 the same base name -- those can 405 every call.
	TICKET_SERVICE_BIND_ADDRESS  optional. Default "127.0.0.1".
	TICKET_SERVICE_PORT      optional. Default 8743.
	TICKET_TTL_SECONDS       optional. Default 21600 (6 hours).
	CONVERGENCE_BAN_LIST     optional path to the relay's voice-bans.txt. When
							 set, banned accounts receive HTTP 403 from enrollment
							 and status checks. Invalid/unreadable files fail closed.
	UT4_CLIENT_BASIC_AUTH    optional override for the source-default OAuth
							 client Basic auth header.

This service listens in plain HTTP on a loopback address by default. Put a
TLS-terminating reverse proxy in front of it before exposing it to anything
outside the host it runs on -- exchange codes and tickets both cross this
wire and deserve the same transport protection the relay itself gets.

Files
-----
text_util.h           Minimal hex encode/decode and flat-JSON string field
					   helpers. Not a general JSON parser -- documented
					   limitations are deliberate; this service's bodies
					   never need more than one flat string field.
master_client.h        MasterClient interface so enroll.h is unit-testable
					   without any network access.
winhttp_master_client.h WinHTTP-based MasterClient implementation; the only
					   piece of this service that actually talks to the
					   internet.
enroll.h               Core, network-free logic: exchange code in, signed
					   ticket out, or a clear failure reason.
config.h               Loads VIVOX_TICKET_KEY and the other settings above
					   from the environment.
winhttp_request.h      Shared, free-function WinHTTP request helper (TLS
					   GET/POST, url_encode, widen_utf8) used by both
					   winhttp_master_client.h and tools\voice_login.cpp,
					   so the two don't each reimplement WinHTTP plumbing.
main.cpp                Minimal blocking Winsock HTTP server wiring the
					   above together; not part of voicebypass.vcxproj's
					   build (same convention as relay/server.cpp -- built
					   and run standalone).
text_util_test.cpp, enroll_test.cpp
					   Standalone cl.exe-buildable regression tests, listed
					   in voicebypass.vcxproj as None items for IDE
					   navigation only.

The game-side (really: player-side) half of this flow
-------------------------------------------------------
tools\voice_login.cpp is a standalone CLI tool (built the same way as this
service -- see its header comment for the exact cl.exe command) that a
player runs once:

	set VIVOX_TICKET_HOST=<host where this service is reachable>
	set VIVOX_TICKET_PORT=443          (optional, default 443)
	voice_login.exe

It prompts for the player's UT4 username and password (password input is
not echoed to the console), logs in, enrolls a ticket with this service,
and saves it via relay/ticket_store.h -- the same local, DPAPI-encrypted
cache stub_sdk/audio_bridge.h already auto-loads on every connection
attempt. The username and password are also protected with CurrentUser DPAPI
so the launcher can renew the voice ticket and game login without prompting again.
Plaintext credentials are never written or logged. There is deliberately no
in-process hook into the game and no change to UT4MasterServer -- this tool
only ever calls the same public endpoints the game's own login screen calls.

The "UT4 Voice Client" shortcut invokes voice_login.exe with --launch-game.
Before every launch, it logs in with the protected credentials, enrolls and
saves a fresh voice ticket and transport credential, then mints a separate
fresh game exchange code. Enrollment must finish before the game code is
created, since only one exchange code can be active. It passes the game code
through the documented "-AUTH_LOGIN=unused -AUTH_PASSWORD=<code>
-AUTH_TYPE=exchangecode" flow and deletes it after UT4 starts. It also supplies
"-skiplastid" to prevent UT4's remembered-account fallback after a failed
initial login. A missing or invalid fresh game code stops the launch with an
error; an optional game-only launch never reuses a stale code.

The "UT4 Convergence Friends" desktop shortcut opens the Convergence Friends
List without starting UT4. This is a temporary friends list until master server
updates are available again. When UT4 is started through the authenticated
Voice Client launcher, the same normal (not always-on-top) companion window
opens and closes when the game exits. It stays behind fullscreen UT4 so it does not cover the game; use Alt+Tab
to view it. It uses the saved account to fetch accepted friends and incoming/outgoing
requests from the default master server and resolve their display names. For
accepted friends, it checks authenticated relay connections (including players
outside matches) and the master server's advertised public/private match player
IDs. Presence refreshes every 30 seconds; use Refresh to reload the friend roster
as well. It displays "Online (In Match)" when an advertised match contains the
friend, otherwise "Online (Voice Client)" for relay presence, and "Offline" only
when both sources respond without that account. The window loads its gameplay
background from gamersonlinux.com; that host receives the image request and the
window shows "Artwork unavailable" if it cannot be loaded. Select a friend in a joinable
match and double-click, press Enter, or click "Join Friend's Match" to connect
UT4 to that server without a confirmation prompt; UT4 must be running. If the
friend has no match, the footer says "<name> is not in a match"; if the match has no open
public or private slots, it says "The match with <name> is full." The client refreshes that
friend's match data, sends a best-effort join request to the master server, then
sends the game's server-connect command with the friend's account ID for hub match
placement. The endpoint does not confirm eligibility or guarantee entry.
The hub controls whether placement succeeds; the friend may have moved or the match
may have become unavailable. If either source fails and the other does not
confirm presence, it displays "Unknown"; absence from the match list alone
cannot identify a player in a menu. Pending requests are not queried for presence.
Roster refresh creates a temporary login session and attempts to close it
afterward; the server's own session limits still apply. Errors are shown rather
than displayed as an empty list. This companion does not modify UT4's native
friends panel or provide its XMPP roster; that still requires the master-server
XMPP changes to be deployed and reachable.

Client release publishing
-------------------------
Build and sign a client release with an increasing four-part package version:

    powershell -File tools\Build-VoiceClient.ps1 -Version 2026.12.14.1

Use -OutputDirectory <directory> to build into a separate folder without
overwriting the existing dist package. The publisher signing certificate/private
key must be available in the user's certificate store. The build compiles both voice DLLs from source before it
signs the full package. The first SDK configure downloads the pinned Opus source.
Publish dist\UT4VoiceClient-GUI.zip as the full installer package. The ZIP is
built from an explicit file list; extra files in the staging directory are not
included or deleted. Do not distribute that directory without checking it.
The current build no longer produces an update ZIP, and the current launch script does not
check for updates. Older distributed packages still contain the original updater;
removing it from source does not change those installations. The installer
verifies the package's detached CMS signature and file hashes before installing.
The signed full package includes UT4VoiceClient-Uninstaller.exe. Its uninstaller
requires confirmation before restoring game files and removing client data and
shortcuts. The current standalone installer still requires administrator access.
It initializes %LOCALAPPDATA%\UT4VoiceRelay\connection.ini as the signed-in user,
preserves an existing file and legacy relay endpoint overrides, and does not
write persistent environment variables. Ticket-service endpoint overrides remain
available as inherited VIVOX_TICKET_HOST and VIVOX_TICKET_PORT variables.
After installation, choose whether to open account setup and run UT4 now or
close the installer. The account-setup desktop shortcut remains available for
setup or changing accounts later. Every Voice Client launch must also complete a fresh UT4 master-server login and
voice-ticket renewal; if the master server cannot be reached or rejects the
saved account, UT4 is not launched. While that launched UT4 process remains
running, voice_login.exe stays resident and renews the cached voice ticket and
transport credential every VIVOX_TICKET_RENEWAL_MINUTES (default 120 minutes,
inside the default 6-hour ticket TTL). This keeps reconnect credentials valid
during long sessions; it does not replace the identity of an already-connected
relay session. No machine-wide certificate trust is added.

Regression tests (offline, temporary files only):

    cl /nologo /EHsc /std:c++17 tools\voice_login_test.cpp /Fe:build\voice_login_test.exe
    build\voice_login_test.exe
    powershell -ExecutionPolicy Bypass -File tools\Test-VoiceLaunch.ps1
    cl /nologo /EHsc /std:c++17 /DUNICODE /D_UNICODE tools\client_update_test.cpp /Fe:build\client_update_test.exe
    build\client_update_test.exe dist\UT4VoiceClient-GUI

Automatic deployment
--------------------
Use dist\UT4VoiceServer-Automatic\Install-VoiceServer.ps1 on the existing
VPS. This replaces the separate manual-key relay installation. It generates
and preserves separate transport/signing keys, starts both services and
Caddy, and verifies HTTPS using an expected 400 response to an empty request.
Only inbound TCP 443 and 52020 are needed in the Contabo firewall; Caddy
uses the TLS-ALPN challenge on 443, not the HTTP challenge on 80.
When VIVOX_RELAY_KEY is configured, a successful /enroll response additionally
contains relay_key (64 hex characters). It is returned only after master
account verification, never on an error response. The updated voice_login
requires it and saves it to a CurrentUser-DPAPI cache, not a plaintext key
or user-entered environment variable. The updated SDK loads that cache;
the relay additionally requires a valid signed ticket before channel join.
Legacy deployments with no VIVOX_RELAY_KEY still issue ticket-only responses,
but cannot be used with the new automatic client. Update both sides together.
