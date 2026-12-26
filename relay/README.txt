Experimental relay routing core
===============================

routing.h contains an in-memory routing component, not a relay server. It
keeps one case-sensitive channel per nonzero client ID and returns the other
members of that channel as recipients. It enforces a 64-client limit, channel
names of 1-64 ASCII letters, digits, underscores or hyphens, and payload
lengths of 1-1200 bytes. These limits are provisional internal choices, not a
Vivox or Opus specification.

framing.h is a bounded stream-frame codec. Each frame has a 2-byte big-endian
body length, a one-byte type, and a payload. Application payloads remain
limited to 1200 bytes. The decoder permits the additional sequence, encrypted
type, and authentication-tag bytes used by secure transport envelopes. It
accepts fragmented or adjacent frames and remains failed after an invalid
length, so the caller must close that connection.

protocol.h handles provisional frame types: 1 joins using the channel
bytes, 2 leaves with an empty payload, 3 sends 1-1192 opaque audio bytes, 4
publishes the client's current team color, 5 publishes the client's display
name, 6 authenticates an account ticket, 7 sends an empty heartbeat, and 8
queries relay presence for 1-75 account IDs (16 bytes each). An authenticated
presence query receives type 0x83 containing the requested IDs that currently
have at least one authenticated relay connection; it does not depend on match
membership. Presence is available only when per-account ticket authentication
is enabled. This reports relay connectivity, not UT4 process or master-server
status; the caller must restrict queries to its actual friends. Join, leave,
ticket authentication, heartbeat and errors receive type 0x80 with two
payload bytes: the original command and status (0 success, 1 invalid
client, 2 invalid channel, 3 capacity, 4 not joined, 5 invalid payload,
6 unknown command, 7 unauthenticated). Leaving a room clears match
membership, name and team state, but retains account authentication until the
connection closes. An unjoined client cannot send audio. The game-side audio
bridge uses persistent_session.h to keep one authenticated relay connection
while the Vivox SDK is initialized and joins or leaves rooms independently.
Authenticated account presence is queryable without joining a room. Legacy
servers require reauthentication after leaving a room. Valid audio and
team-color updates have no reply. Audio produces one type-0x81 delivery per eligible
member, containing an 8-byte big-endian sender ID followed by the unchanged
audio bytes. Versioned VBV1 audio also carries the sender's declared team color.
The standalone Processor retains a legacy cooperative mode for compatibility
 tests: yellow reaches every member of the room; red/blue reaches recipients
 declaring the same color. Those declarations are not authorization. The
 production environment-driven relay enables fail-closed team handling: any
 versioned/team-bearing audio is rejected with `team_unverified` until an
 authenticated trusted roster is attached. It never uses a client-declared team
 as a production authorization boundary. Account tickets verify identity, not
 current match, team, or mode. A future authoritative game-server source must
 bind authenticated accounts to current match, mode, and team before team voice
 can be enabled in production.

An experimental in-process verified-routing path and bounded, expiring roster
state exist for integration testing. The verified_wire_test uses two serialized
loopback listeners with separate synthetic player and observer keys. It tests
that an authenticated observer snapshot enables teammate audio and that observer
disconnect revokes routing, including a partially sent frame. The observer_snapshot_test
exercises a bounded snapshot decoder. The observer_transport_test exercises
authenticated transport and invalidation. The test listener challenges the
observer with a new random token per snapshot.
Responses must fit the 1200-byte application payload, including the 32-byte
token: maximum members are floor((1200 - 32 - 3 - room length) / 17), subject
to the 128-member roster limit. Expiration starts at challenge issuance, not
receipt; responses at or beyond the deadline, duplicates, and mismatched
responses invalidate the roster. The standalone decoder accepts up to the full
1200-byte payload.

Production builds can enable the same wire protocol on a second, dedicated
listener. Setting VIVOX_OBSERVER_PORT (and the required VIVOX_TICKET_KEY and
VIVOX_OBSERVER_ACCOUNT_ID) starts an additional TCP listener, separate from the
main player listener, bound by default to 127.0.0.1 (override with
VIVOX_OBSERVER_BIND_ADDRESS). Team-bearing audio is fail-closed
(`team_unverified`) the moment the relay starts and stays that way until the one
observer connection that this listener accepts presents a signed ticket whose
account ID matches VIVOX_OBSERVER_ACCOUNT_ID. The transport pre-shared key is
the same VIVOX_RELAY_KEY shared with players, so the ticket+account check is the
only thing that stops any ordinary player from posing as the observer; keeping
the listener on loopback is the first line of defense. Ordinary players connect
and play normally throughout, whether or not an observer is attached: this
listener never blocks or competes with player connections, and a missing or
disconnected observer only ever removes team-voice authorization, never a
player's connection.
Once ticket-verified, the observer is challenged exactly like the test path
above, and its snapshot is the only source of team color used to route
team-bearing audio; a client's own declared color in its audio frame is never
trusted for routing once an observer is attached, and reverts to fail-closed
instantly if the observer disconnects or a snapshot goes stale (see the 2-second
freshness window below). The observer_production_test exercises this full
production path end to end, including impostor-ticket rejection and continued
player connectivity while an observer attaches and detaches.
Production integration and match/server binding are the deployer's
responsibility: this relay has no way to independently prove that whatever
process connects as the observer is actually reporting the real, current match
roster. In practice "authoritative" means an operator-controlled trusted
process that the relay operator runs and trusts, not a verified connection to
an official UT4 game server (no such server-side authority source exists for
this unofficial, closed-source addon).
Outside of VIVOX_OBSERVER_PORT, the legacy single-listener test mode (one
connection total, observer or player, never both) still exists only in test
builds and remains unsuitable for production on its own. In both modes, the
challenge requires a trusted observer that samples after receiving it; it
cannot prove that replicated game state is fresh or authentic, so only trusted,
independently validated observer data may be passed to this API — ordinary
client reports cannot establish team membership.

Experimental audio routing requires unexpired tickets for both peers; it relies on a correct
system clock, and a ticket found expired cannot be revived without renewal.
Roster expiry or a backward monotonic clock invalidates that snapshot; a new
snapshot cannot be accepted until the clock reaches its previous high-water mark.
Disconnects and observer errors must invalidate the roster. The updated
session parser recognizes the experimental team-unverified audio status (8),
but deployment needs compatible clients and user-facing handling. Experimental
verified audio queued in the shared encrypted TCP buffer is rechecked before
each send. On roster replacement or invalidation, membership or ticket changes,
or expiry, the recipient connection is conservatively closed rather than sending
any remaining buffered bytes; even identical roster refreshes trigger closure if
audio is still buffered. A bounded guard count also closes persistently slow
clients. This is intentionally conservative and needs production integration
and load testing. Bytes already accepted by the operating system cannot be
retracted. Even with an observer, replicated team changes can arrive late;
freshness is not instantaneous revocation.

For local investigation only, tools\Get-UT4RosterSnapshot.ps1 reads a supported
64-bit UT4 client's replicated roster by process ID. It verifies hashes of the
installed module files and returns counts by default; -IncludeAccountIds also
outputs account identifiers, so protect that output. Team entries marked by the
supported build's replicated bot flag are excluded from player counts and
reported separately as teamBots; otherRosterEntries still includes them. An
unidentified non-bot team entry remains an error. The serverConnection field
reports the sampled game connection state, not the identity or authenticity of
its peer; an open connection does not establish current replication. Optionally,
-CompareGameLog <path> compares the open connection URL with the room tracked
from LoadMap entries and reports only match, mismatch, or unavailable. Local map
changes and closed loads clear the tracked room using the client tracker rules.
This comparison can be stale during map travel and does not authenticate either
source or uniquely identify a match. It does not write data or modify the game.
It does not verify that the process is spectating, that loaded module memory
matches the files, or which server or match supplied the data. Its two reads can
detect some concurrent changes, but cannot make the game state atomic or ensure
that replication is current. Do not use its output as
relay authorization or as evidence of immediate team-switch revocation. Run
`pwsh -NoProfile -File tools\Test-UT4RosterSnapshot.ps1` for synthetic bot and
identity regression tests; these do not verify a real game server.
With -IncludeAccountIds, the script also derives a `room` field using the exact
same "M" + hex(lowercase("host:port")) algorithm as stub_sdk\match_room.h,
computed from the live connection endpoint already read from game memory --
so a reporting process never needs a separate game log file to know which
relay room its snapshot belongs to.

tools\observer_client.cpp is a reference implementation of the trusted
observer process described above: it authenticates to VIVOX_OBSERVER_PORT with
a cached enrolled ticket, samples Get-UT4RosterSnapshot.ps1 on its own timer
(independent of the relay's 2-second challenge deadline), and answers each
challenge with the most recent sample still within --max-sample-age-ms. It
refuses to start unless VIVOX_OBSERVER_ACKNOWLEDGE_DIAGNOSTIC_SOURCE=1 is set,
since the roster reader it depends on is the same reverse-engineered,
hash-pinned memory probe described above, and using it to drive production
voice routing is an operator decision, not a default. It must run under a
Windows account dedicated to it alone: it shares the same per-user DPAPI
ticket cache as voice_login.exe, so running it alongside an actively-used
player account on the same Windows user would overwrite that player's cached
credentials.

Packet metadata refreshes the sender's
color for mid-match team switches. Type 0x82 contains exactly the
8-byte big-endian ID of a sender who
left, changed channels, or disconnected; it is sent to the other members of
their former channel after previously queued audio. A same-channel join or
failed command sends no departure. This is a protocol change: old clients
reject 0x82 and must be updated together with the server. The processor uses
the caller-supplied ID, not any client-claimed identity. A transport must
encode deliveries, handle write failures and deliver disconnect outcomes to
release membership. A never-joined or already-left connection yields
not_joined from disconnect. The application protocol is carried only after
secure transport authentication succeeds.

server.h and server.cpp provide an experimental Windows TCP server. The
library overload taking only a port remains bound to IPv4 loopback
(127.0.0.1); the three-argument overload accepts an explicit IPv4 bind address.
It assigns connection IDs, processes frames and removes disconnected members.
After authentication, clients publish their UT4 display names; the server
writes timestamped lines such as `[2026-12-13 14:30:25.417] relay: player connected
id=12 account=<32-hex-ID> name=PlayerTwo` and
`[2026-12-13 14:35:10.902] relay: player disconnected id=12` to stdout (and
therefore to the installer's `C:\\ProgramData\\UT4VoiceRelay\\relay.log`).
The standalone server sets FD_SETSIZE to 512 and permits at most 511
connections, including idle or unjoined clients; other builds use their own
FD_SETSIZE (normally 64). Each pending output queue is limited to 32768 bytes.
Invalid frames and slow clients are disconnected.
Before processing application frames, the server requires mutual challenge
authentication with a 256-bit pre-shared key from VIVOX_RELAY_KEY. Traffic is
then protected with direction-specific AES-256-GCM keys, monotonically
increasing sequence numbers, tamper detection, and replay rejection. A client
that sends a valid heartbeat opts in to a 90-second heartbeat timeout; legacy
clients that do not send one have no idle timeout. Invalid heartbeats do not
extend the deadline. Restrict the port with the host firewall. Server calls
must be serialized.

Key rotation without downtime: Server::start optionally accepts a previous
transport key alongside the current one (the environment-loading overload
reads it from VIVOX_RELAY_KEY_PREVIOUS, when set). client_hello now carries
an 8-byte, non-secret key id (HMAC-SHA-256 of the key under a fixed label,
truncated) so the server can select the matching key -- current or previous
-- before it commits to its own handshake proof; a client holding either key
authenticates normally, and an unrecognized key id is rejected before any
cryptographic work is done on it. This changes the client_hello wire size, so
both sides must be rebuilt together (same precedent as other handshake
changes -- see ticket_service/README.txt). protocol::Processor similarly
accepts an optional previous ticket-signing key (VIVOX_TICKET_KEY_PREVIOUS)
and falls back to it when the current key fails verification; ticket
verification is stateless so this needs no wire-format change. Operators
rotate both keys with dist/UT4VoiceServer-Automatic/Rotate-VoiceServerKeys.ps1,
which keeps the previous keys valid until a later -Finalize run.

ticket.h defines a per-account authentication ticket that is independent of
the shared transport key: a 57-byte structure of version, 16-byte account ID,
8-byte big-endian expiry (Unix seconds), and a 32-byte HMAC-SHA-256 signature
over the preceding bytes, keyed by a separate ticket-signing key. issue_ticket
mints a ticket and is meant to be called only by a trusted, separate
ticket-issuing service (not the relay or the game client) once it has
validated a player's existing UT4MasterServer login. verify_ticket checks the
length, version, signature (constant-time compare) and expiry, returning the
embedded account ID on success; the caller supplies the current Unix time so
verification stays deterministic and testable. protocol::Processor has an
opt-in constructor overload that takes a ticket-signing key (and optionally an
injectable clock); when used, every client must send a type-6 auth_ticket
frame with a valid, unexpired ticket before join/leave/audio/set_color/
set_name/presence queries are accepted, otherwise the reply carries the new
status 7 (unauthenticated). The published display name remains diagnostic
client input, not an identity proof, even when ticket authentication is
enabled. The default (no-argument) Processor constructor keeps the prior,
unauthenticated behavior unchanged. Environment-based Server startup now
uses VIVOX_TICKET_KEY, when set, to enable this enforcement; malformed keys
fail startup. Explicit-key starts retain legacy behavior for existing tests.
Presence queries are deliberately unavailable on legacy servers that do not
verify account tickets. The relay can only report whether an account has a
currently authenticated relay connection; it does not consult the UT4 master
server or verify that caller-supplied IDs are friends, so clients must query
only IDs obtained from their authenticated friend list.

Use dist\UT4VoiceServer-Automatic\Install-VoiceServer.ps1 for deployment.
It generates two independent keys without prompts, shares the signing key
only between issuer and verifier, and starts both services plus Caddy.
After successful HTTPS enrollment, voice_login saves the transport key in a
CurrentUser-DPAPI file, relay-ticket.bin.transport-key. The client loads it
before a legacy environment key, then still presents its signed account
ticket. A shared transport credential alone does not permit a channel join.

client.h provides an experimental nonblocking Windows frame transport. Call
connect_loopback with a nonzero port for local testing, or connect with an
explicit IPv4 host and port for a remote relay, then tick until state() is
connected; success from connect/connect_loopback only starts the connection,
it does not guarantee that it succeeded. Enqueue frames only after connecting,
continue calling tick to send and receive, and pop received frames.
The caller interprets protocol replies and must not treat enqueue as an
acknowledgement. Both pending output and completed incoming frames are limited
to 32768 encoded bytes. A full output queue rejects the new frame without
closing; an input overflow or transport error closes the connection and
reports an error. Close and transport errors discard all queued data and reset
the decoder; invalid tick arguments leave the connection unchanged. Calls must
be serialized. The transport performs PSK authentication and authenticated encryption. The
caller still implements connection timeout, retry, protocol state, and audio
processing. Link Ws2_32.lib and Bcrypt.lib when using this header.

session.h builds an experimental protocol session on that transport. Join and
leave are asynchronous: only their successful replies update channel(), and
one membership command may be pending at a time. A failed channel change
preserves the previous channel. Audio sending is blocked during membership
changes; successful audio sends have no acknowledgement. send_ticket presents
a relay/ticket.h-encoded ticket (see ticket_store.h for the local cache that
usually supplies it); one ticket acknowledgement can be pending at a time.
A legacy relay can reply unknown_command, which does not establish account
authentication. Heartbeats also allow only one pending acknowledgement.
next_event returns reply events (including asynchronous audio errors and
auth_ticket replies), audio events with a server-assigned sender ID and
opaque bytes, or sender_departed events. A reply's status may be the new
unauthenticated (7) value from an authenticated relay; for join/leave it is
handled exactly like any other non-ok status (the previous channel is
preserved), and for auth_ticket it is passed straight through as the only
way a caller observes whether a presented ticket was accepted. Process
events in order and release that sender's decoder on departure. Clear all
decoders when the local session changes channel, leaves, loses membership, or
disconnects. In-flight audio may still arrive while a join or leave is pending;
deliveries carry no channel identifier. Drain events regularly: state changes
happen when replies are consumed, and
undrained input remains subject to the transport queue limit. Malformed or
unexpected protocol frames close and reset the session with an error. On a
transport failure or close, membership and pending state are discarded. The
caller must serialize calls and handle timeouts, retries and all error events.
Session traffic is authenticated and encrypted by Client; Session itself is
not an audio codec. The separate audio\README.txt describes the codec path.

session_credentials.h implements the launcher's isolated opt-in handoff.
With NCP_CONVERGENCE_MODE=session it decrypts the exact DPAPI-protected NCPVOICE
blob named by NCP_CONVERGENCE_SESSION_FILE, validates its format, and supplies
that launch's ticket and transport key without consulting shared per-user files.
NCP_CONVERGENCE_MODE=disabled starts no audio bridge; an unknown mode fails
closed. When the mode variable is absent, legacy launches retain the existing
credential behavior. persistent_session.h accepts an explicit transport key for
this isolated path and wipes it on stop.

ticket_store.h caches one encoded ticket (relay/ticket.h) at
%LOCALAPPDATA%\UT4VoiceRelay\relay-ticket.bin, encrypted at rest with
CurrentUser-scoped Windows DPAPI (CryptProtectData/CryptUnprotectData) so a
ticket copied off the machine, or read by another Windows account on the
same machine, cannot be decrypted. save/load/clear all accept an optional
explicit path for testing; load fails closed (ticket file not found/
CryptUnprotectData failed) rather than ever returning tampered or
foreign-user bytes. This header only protects a ticket at rest between runs;
it has no opinion on how a ticket was obtained -- that is the separate
ticket-issuing service's job. Link Crypt32.lib when using this header.
stub_sdk/audio_bridge.h uses isolated session credentials when the launcher
selects session mode. Otherwise it requires the legacy cached ticket and retries
loading it if missing. During legacy reconnect it reloads cached tickets for the
original account; a changed account requires restarting the game. Isolated mode
keeps the launch ticket and explicit key in memory for reconnects and does not
read or renew shared credentials. A successful account-ticket acknowledgement is
required before reporting authenticated presence.

tools/voice_login.exe's `--launch-game-ready` path (launched by
Start-UT4Voice.ps1 for every UT4 start) is the thing that saves a fresh
ticket enrollment: it stays resident for the entire UT4 session instead of
exiting right after CreateProcessW, and re-authenticates with the saved
credentials to enroll a brand-new ticket+relay key every
VIVOX_TICKET_RENEWAL_MINUTES (default 120, well inside the ticket service's
default 6-hour TTL) for as long as the UT4 process it launched keeps
running, then exits once UT4 exits. This means a single continuous UT4
session keeps a fresh cached ticket available even after its original relay
authentication ticket has expired. It does not re-authenticate an
already-connected PersistentSession (see persistent_session.h's
update_ticket, which only reloads/swaps the ticket while reconnecting in
State::backoff); it keeps reconnect credentials fresh so a disconnect and
reconnect at any point during a long session has a valid ticket. The standalone
UT4 Friends window also uses voice_login.exe --query-presence to show
Voice Client relay presence and the master's anonymous advertised-match list
for accepted friends. The match list is positive evidence only; it cannot
identify friends who are online in a menu without the Voice Client.

Build from the workspace root in an x64 MSVC developer command prompt:

  cl /nologo /W4 /WX /EHsc /std:c++17 relay\server.cpp /Fe:relay\relay_server.exe /Fo:relay\server.obj
  set VIVOX_RELAY_KEY=<64 hexadecimal characters>
  relay\relay_server.exe 52020

For remote clients, bind to all IPv4 interfaces and keep the port restricted
in Windows Firewall:

  set VIVOX_RELAY_KEY=<the same 64-character key>
  relay\relay_server.exe 52020 0.0.0.0

The replacement DLL uses VIVOX_RELAY_HOST (default 127.0.0.1),
VIVOX_RELAY_PORT (default 52020), and the required VIVOX_RELAY_KEY to select
and authenticate the relay endpoint.

The optional port defaults to 0, which asks Windows for an available port. The
server prints its chosen port and runs until stopped with Ctrl+C. It refuses
to start without a valid 256-bit key. The binary links Ws2_32 and Bcrypt
through source pragmas.

Run the isolated tests from an x64 MSVC developer command prompt:

  cl /nologo /W4 /WX /EHsc /std:c++17 relay\routing_test.cpp /Fe:relay\routing_test.exe /Fo:relay\routing_test.obj
  relay\routing_test.exe
  cl /nologo /W4 /WX /EHsc /std:c++17 relay\framing_test.cpp /Fe:relay\framing_test.exe /Fo:relay\framing_test.obj
  relay\framing_test.exe
  cl /nologo /W4 /WX /EHsc /std:c++17 relay\protocol_test.cpp /Fe:relay\protocol_test.exe /Fo:relay\protocol_test.obj
  relay\protocol_test.exe
  cl /nologo /W4 /WX /EHsc /std:c++17 relay\secure_transport_test.cpp /Fe:relay\secure_transport_test.exe /Fo:relay\secure_transport_test.obj
  relay\secure_transport_test.exe
  cl /nologo /W4 /WX /EHsc /std:c++17 relay\secure_integration_test.cpp /Fe:relay\secure_integration_test.exe /Fo:relay\secure_integration_test.obj
  relay\secure_integration_test.exe
  cl /nologo /W4 /WX /EHsc /std:c++17 relay\ticket_test.cpp /Fe:relay\ticket_test.exe /Fo:relay\ticket_test.obj
  relay\ticket_test.exe
  cl /nologo /W4 /WX /EHsc /std:c++17 relay\protocol_auth_test.cpp /Fe:relay\protocol_auth_test.exe /Fo:relay\protocol_auth_test.obj
  relay\protocol_auth_test.exe
  cl /nologo /W4 /WX /EHsc /std:c++17 relay\ticket_store_test.cpp /Fe:relay\ticket_store_test.exe /Fo:relay\ticket_store_test.obj
  relay\ticket_store_test.exe

The stub_sdk CMake build also registers all five of these tests with CTest
(vivox_secure_transport_test, vivox_secure_integration_test, vivox_ticket_test,
vivox_protocol_auth_test, vivox_ticket_store_test).
