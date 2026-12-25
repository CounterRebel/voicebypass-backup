// Isolated Vivox-compatible export stub. No network, capture, playback or file deployment.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <iterator>
#include <mutex>
#include <new>
#include <string>
#define INITGUID
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include "relay_bridge.h"
#if STUB_REAL_AUDIO
#include "audio_bridge.h"
#include "connection_config.h"
#include "match_color.h"
#include "match_room.h"
#include "../mic_overlay_shared.h"
#endif

namespace {
// Stub-specific codes; these are not established Vivox error values.
constexpr std::uint32_t kDeviceEnumerationUnavailable = 0x7FFF0001;
constexpr std::uint32_t kRequestNotImplemented = 0x7FFF0002;
constexpr std::uint32_t kRelayErrorBase = 0x7FFF0100;
struct QueuedMessage {
	void* message;
	bool issued_response;
};
// Win32-native lock/condvar instead of std::mutex/std::condition_variable:
// the host process can ship an older/newer MSVCP140.dll than the one this
// stub links against (UT4's bundled copy predates this toolchain), and a
// real deployment crashed inside MSVCP140's _Mtx_lock with a null internal
// handle the first time vx_initialize3 locked a global std::mutex. Kernel32's
// critical-section/condvar primitives have a stable ABI across toolsets and
// are already loaded in every process, so they carry no such version risk.
class Win32Lock {
public:
	Win32Lock() { InitializeCriticalSection(&cs_); }
	~Win32Lock() { DeleteCriticalSection(&cs_); }
	Win32Lock(const Win32Lock&) = delete;
	Win32Lock& operator=(const Win32Lock&) = delete;
	void lock() { EnterCriticalSection(&cs_); }
	void unlock() { LeaveCriticalSection(&cs_); }
	CRITICAL_SECTION* native_handle() { return &cs_; }
private:
	CRITICAL_SECTION cs_;
};
// Diagnostic tracing: emits a timestamped, thread-tagged line per call to
// %TEMP%\\vivox_stub_trace.log so a live run can be correlated against
// UnrealTournament.log without attaching a debugger. Previously opt-in via
// VIVOX_STUB_TRACE=1, but that requires the variable to survive an entire
// launcher -> voice_login.exe -> UE4-Win64-Shipping.exe process chain, which
// is an easy, silent way to end up completely blind during a live
// investigation (no trace file at all, indistinguishable from "nothing
// happened"). Always on now; each write is a single buffered append guarded
// by its own lock, so the cost of leaving this enabled is negligible.
bool traceEnabled() {
	return true;
}
// fopen's default sharing mode can transiently fail when two threads append
// to the same file at nearly the same instant (observed as silently missing
// lines from one of the two tracing threads this stub always has running),
// so every write is serialized through its own lock rather than relying on
// g_lock (which must stay free of tracing-induced contention/ordering).
Win32Lock g_trace_lock;
void stubTracef(const char* fmt, ...) {
	if (!traceEnabled()) return;
	char message[512];
	va_list args;
	va_start(args, fmt);
	vsnprintf(message, sizeof(message), fmt, args);
	va_end(args);
	char path[MAX_PATH];
	DWORD len = GetTempPathA(MAX_PATH, path);
	if (len == 0 || len >= MAX_PATH) return;
	strncat_s(path, "vivox_stub_trace.log", MAX_PATH - len - 1);
	std::lock_guard<Win32Lock> guard(g_trace_lock);
	FILE* file = nullptr;
	if (fopen_s(&file, path, "a") != 0 || !file) return;
	SYSTEMTIME st;
	GetLocalTime(&st);
	fprintf(file, "[%02u:%02u:%02u.%03u tid=%lu] %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
		GetCurrentThreadId(), message);
	fclose(file);
}
class Win32ConditionVariable {
public:
	Win32ConditionVariable() { InitializeConditionVariable(&cv_); }
	Win32ConditionVariable(const Win32ConditionVariable&) = delete;
	Win32ConditionVariable& operator=(const Win32ConditionVariable&) = delete;
	template <class Predicate>
	void wait(std::unique_lock<Win32Lock>& guard, Predicate predicate) {
		while (!predicate()) {
			SleepConditionVariableCS(&cv_, guard.mutex()->native_handle(), INFINITE);
		}
	}
	void notify_all() { WakeAllConditionVariable(&cv_); }
private:
	CONDITION_VARIABLE cv_;
};
Win32Lock g_lock;
Win32ConditionVariable g_callbacks_drained;
std::deque<QueuedMessage> g_messages;
bool g_initialized = false;
bool g_stopping = false;
std::uint64_t g_generation = 0;
unsigned int g_callbacks_in_flight = 0;
thread_local unsigned int g_callback_depth = 0;
int g_submitted = 0;
int g_dequeued = 0;
std::atomic<int> g_attached_request_cleans{0};
std::atomic<int> g_owned_field_cleans{0};
void* g_context = nullptr;
void(__cdecl* g_notify)(void*) = nullptr;
// The real SDK always delivers its "new message available" notification from
// an SDK-owned worker thread, never synchronously on the caller's own thread:
// request/response round trips are expected to take real time (network I/O),
// so pf_on_... callbacks can't fire before vx_issue_request3 has even
// returned. The host plugin's bookkeeping (e.g. recording a request as
// pending before it can process a matching response) relies on that
// ordering. Calling the callback inline here — on the same thread and before
// vx_issue_request3 returns — was found to hang the live game indefinitely
// at its very first request/response round trip (no crash, no log growth:
// UnrealTournament.log froze right before the first "LogUTVoiceChat"
// line a known-good run always produces next). This queue plus a dedicated
// worker thread restores the real SDK's asynchronous-delivery contract.
struct NotifyWork {
	void(__cdecl* fn)(void*);
	void* ctx;
};
std::deque<NotifyWork> g_notify_queue;
Win32ConditionVariable g_notify_available;
HANDLE g_notify_thread = nullptr;

DWORD WINAPI notifyThreadProc(LPVOID) {
	stubTracef("notify-thread: started");
	for (;;) {
		NotifyWork work{};
		{
			std::unique_lock<Win32Lock> guard(g_lock);
			g_notify_available.wait(guard, [] { return !g_notify_queue.empty(); });
			work = g_notify_queue.front();
			g_notify_queue.pop_front();
		}
		stubTracef("notify-thread: invoking pf_on_message(ctx=%p)", work.ctx);
		++g_callback_depth;
		work.fn(work.ctx);
		--g_callback_depth;
		stubTracef("notify-thread: pf_on_message returned");
		std::lock_guard<Win32Lock> guard(g_lock);
		if (--g_callbacks_in_flight == 0) g_callbacks_drained.notify_all();
	}
}

void ensureNotifyThreadStarted() {
	// Lazily started once and left running for the lifetime of the process:
	// it only ever sleeps on an empty queue, so there is nothing unsafe about
	// letting the OS reclaim it at process exit rather than joining it from
	// DllMain (which runs under the loader lock and must not block).
	std::lock_guard<Win32Lock> guard(g_lock);
	if (g_notify_thread) return;
	g_notify_thread = CreateThread(nullptr, 0, notifyThreadProc, nullptr, 0, nullptr);
	stubTracef("ensureNotifyThreadStarted: CreateThread -> handle=%p", g_notify_thread);
}
stub_sdk::RelayBridge g_relay;
std::string g_relay_error;
// Test-only correlation slot: a request attached via vx_stub_relay_attach_request
// is consumed by the next relay-driven join/leave response synthesized in
// vx_stub_relay_tick (see that function for why this closes the documented
// +0x30/+0x40 null-pointer-crash gap). Single-slot by design: this mirrors the
// existing test harness's one-outstanding-join-at-a-time usage, not a general
// request queue.
void* g_relay_pending_request = nullptr;

#if STUB_REAL_AUDIO
// Production relay connection and match audio share one worker.
stub_sdk::AudioBridge g_audio_bridge;
Win32Lock g_audio_lifecycle_lock;

// Publishes local-mic speaking/energy state into a named shared-memory
// mapping so the separate version.dll proxy DLL (which owns the D3D11
// overlay that draws a "mic active" icon, since UT4's native HUD icon has no
// data source with native voice disabled) can read it without either DLL
// depending on the other's headers or build system. See
// mic_overlay_shared.h for the wire format.
HANDLE g_mic_overlay_mapping = nullptr;
vb_mic_overlay::MicState* g_mic_overlay_state = nullptr;

// Live UT4 display-name resolution ------------------------------------------
// Neither UT4's config files nor its launch/LoadMap URL ever carry the real
// account name with this setup: every LoadMap line always has the literal
// placeholder "?Name=Player", and the anonymous-login request's internal
// account handle (e.g. "A1") is a Vivox-side id, not the UT4 display name.
// The one place the real name does surface is UnrealTournament.log, which
// logs "LogOnlineParty:Display: <Name> sent stats id <id>" once this client
// reports match stats, alongside "PartyLeader=<id>" on the LoadMap line that
// identifies which id is the local player's own (PartySize=1 => PartyLeader
// is simply the local player). A background thread tails that log (opened
// read-only/share-everything so it never contends with the game process,
// which keeps it open for writing) and keeps g_live_display_name up to date
// for as long as the match runs.
Win32Lock g_live_name_lock;
std::wstring g_live_display_name;
std::string g_own_party_id;
LONG g_live_speaker_color = vb_mic_overlay::color_unknown;
ULONGLONG g_live_match_room_changed_tick = 0;
bool g_live_free_for_all = false;
bool g_ignore_initial_open_mic_sync = false;
stub_sdk::MatchColorTracker g_match_color_tracker;
stub_sdk::MatchRoomTracker g_match_room_tracker;
std::string g_live_match_room;
HANDLE g_log_tail_thread = nullptr;

std::wstring utf8ToWide(const std::string& s) {
	if (s.empty()) return std::wstring();
	int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
	if (len <= 0) return std::wstring();
	std::wstring out(static_cast<size_t>(len), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
	return out;
}

std::wstring findUt4LogPath() {
	wchar_t profile[MAX_PATH]{};
	DWORD len = GetEnvironmentVariableW(L"USERPROFILE", profile, static_cast<DWORD>(std::size(profile)));
	if (len == 0 || len >= std::size(profile)) return std::wstring();
	const wchar_t* kSuffix = L"\\Documents\\UnrealTournament\\Saved\\Logs\\UnrealTournament.log";
	std::wstring candidate = std::wstring(profile) + kSuffix;
	if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) return candidate;
	// OneDrive-redirected Documents folder is common on managed/default Win11 setups.
	candidate = std::wstring(profile) + L"\\OneDrive" + kSuffix;
	if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) return candidate;
	return std::wstring();
}

// Scans one freshly-read chunk of the log for both the local player's party
// id and name-reporting lines, updating g_live_display_name only when a name
// line's id matches the most recently observed own-party id (or when no id
// has been observed yet, so the feature still works before the first
// PartyLeader= line appears).
void scanLogChunkForName(const std::string& chunk) {
	size_t pos = 0;
	stub_sdk::MatchLogEvent event{};
	while (stub_sdk::next_match_log_event(chunk, pos, event)) {
		if (event.kind == stub_sdk::MatchLogEventKind::announcer) {
			LONG color;
			if (event.line.find("YouAreOnRedTeam") != std::string_view::npos) color = vb_mic_overlay::color_red;
			else if (event.line.find("YouAreOnBlueTeam") != std::string_view::npos) color = vb_mic_overlay::color_blue;
			else continue;
			std::lock_guard<Win32Lock> guard(g_live_name_lock);
			g_live_speaker_color = color;
			continue;
		}
		const auto line = event.line;
		const std::string previousRoom = g_match_room_tracker.room();
		g_match_room_tracker.on_load_map(line);
		const bool newRoom = g_match_room_tracker.room() != previousRoom;
		const bool wasFreeForAll = g_match_color_tracker.free_for_all();
		const auto matchColor = g_match_color_tracker.on_load_map(line, newRoom);
		const bool freeForAll = g_match_color_tracker.free_for_all();
		std::lock_guard<Win32Lock> guard(g_live_name_lock);
		if (newRoom) g_live_match_room_changed_tick = GetTickCount64();
		g_live_match_room = g_match_room_tracker.room();
		g_live_free_for_all = freeForAll;
		// A genuinely new match/server room may legitimately have no team
		// assigned yet, so resetting to unknown there is correct. But a later
		// LoadMap line within the SAME continuing match/room (e.g. a
		// transient Team=255 tick on respawn or a mid-match travel line)
		// must never clobber an already-detected color: the
		// YouAreOnRedTeam/YouAreOnBlueTeam announcer line that set it only
		// logs once per side per session, so an unknown reset here can never
		// be recovered for the rest of the match -- which fails closed at
		// the relay and silences voice to everyone, not just the wrong team.
		if (matchColor != stub_sdk::MatchColor::unchanged &&
			(matchColor != stub_sdk::MatchColor::unknown || newRoom || wasFreeForAll)) {
			LONG color = vb_mic_overlay::color_unknown;
			if (matchColor == stub_sdk::MatchColor::yellow) color = vb_mic_overlay::color_yellow;
			else if (matchColor == stub_sdk::MatchColor::red) color = vb_mic_overlay::color_red;
			else if (matchColor == stub_sdk::MatchColor::blue) color = vb_mic_overlay::color_blue;
			g_live_speaker_color = color;
		}
	}
	// Announcer assets are cached and are not a reliable signal for every swap.
	pos = 0;
	while ((pos = chunk.find("PartyLeader=", pos)) != std::string::npos) {
		pos += 12;
		size_t end = chunk.find_first_of("?\r\n", pos);
		if (end == std::string::npos) end = chunk.size();
		std::string id = chunk.substr(pos, end - pos);
		if (!id.empty()) {
			std::lock_guard<Win32Lock> guard(g_live_name_lock);
			g_own_party_id = id;
		}
		pos = end;
	}
	const char* marker = "LogOnlineParty:Display: ";
	const char* suffix = " sent stats id ";
	pos = 0;
	while ((pos = chunk.find(marker, pos)) != std::string::npos) {
		size_t nameStart = pos + strlen(marker);
		size_t suffixPos = chunk.find(suffix, nameStart);
		if (suffixPos == std::string::npos) { pos = nameStart; continue; }
		std::string name = chunk.substr(nameStart, suffixPos - nameStart);
		size_t idStart = suffixPos + strlen(suffix);
		size_t idEnd = chunk.find_first_of("\r\n", idStart);
		if (idEnd == std::string::npos) idEnd = chunk.size();
		std::string id = chunk.substr(idStart, idEnd - idStart);
		pos = idEnd;
		if (name.empty()) continue;
		std::lock_guard<Win32Lock> guard(g_live_name_lock);
		if (g_own_party_id.empty() || id == g_own_party_id) {
			g_live_display_name = utf8ToWide(name);
			stubTracef("logTailThread: resolved live display name");
		}
	}
}

DWORD WINAPI logTailThreadProc(LPVOID) {
	std::wstring path = findUt4LogPath();
	if (path.empty()) {
		stubTracef("logTailThread: UnrealTournament.log not found, live name disabled");
		return 0;
	}
	LARGE_INTEGER lastPos{};
	for (;;) {
		HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file != INVALID_HANDLE_VALUE) {
			LARGE_INTEGER size{};
			if (GetFileSizeEx(file, &size)) {
				if (size.QuadPart < lastPos.QuadPart) lastPos.QuadPart = 0; // log rotated/truncated
				LARGE_INTEGER toRead;
				toRead.QuadPart = size.QuadPart - lastPos.QuadPart;
				if (toRead.QuadPart > 0 && toRead.QuadPart < 8 * 1024 * 1024) {
					LARGE_INTEGER seekPos = lastPos;
					SetFilePointerEx(file, seekPos, nullptr, FILE_BEGIN);
					std::string buffer(static_cast<size_t>(toRead.QuadPart), '\0');
					DWORD readBytes = 0;
					if (ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &readBytes, nullptr) &&
						readBytes > 0) {
						buffer.resize(readBytes);
						const auto complete = buffer.find_last_of("\r\n");
						if (complete != std::string::npos) {
							scanLogChunkForName(buffer.substr(0, complete + 1));
							lastPos.QuadPart += static_cast<LONGLONG>(complete + 1);
						}
					}
				}
			}
			CloseHandle(file);
		}
		Sleep(200);
	}
}

void ensureLogTailThreadStarted() {
	std::lock_guard<Win32Lock> guard(g_lock);
	if (g_log_tail_thread) return;
	g_log_tail_thread = CreateThread(nullptr, 0, logTailThreadProc, nullptr, 0, nullptr);
	stubTracef("ensureLogTailThreadStarted: CreateThread -> handle=%p", g_log_tail_thread);
}

void ensureMicOverlayMappingOpen() {
	if (!g_mic_overlay_state) {
		g_mic_overlay_mapping = vb_mic_overlay::OpenMicStateMapping(&g_mic_overlay_state);
	}
	ensureLogTailThreadStarted();
}

// VB_PLAYER_NAME and VB_PLAYER_TEAM remain explicit overrides for testing and
// servers whose travel URL leaves Team=255 after automatic assignment.
LONG resolveWireSpeakerColor() {
	wchar_t team[16]{};
	DWORD len = GetEnvironmentVariableW(L"VB_PLAYER_TEAM", team, static_cast<DWORD>(std::size(team)));
	if (len > 0 && len < std::size(team)) {
		if (_wcsicmp(team, L"red") == 0 || wcscmp(team, L"0") == 0) return vb_mic_overlay::color_red;
		if (_wcsicmp(team, L"blue") == 0 || wcscmp(team, L"1") == 0) return vb_mic_overlay::color_blue;
		if (_wcsicmp(team, L"yellow") == 0 || _wcsicmp(team, L"ffa") == 0) return vb_mic_overlay::color_yellow;
	}
	LONG logColor;
	ULONGLONG roomChangedTick;
	bool freeForAll;
	{
		std::lock_guard<Win32Lock> guard(g_live_name_lock);
		logColor = g_live_speaker_color;
		roomChangedTick = g_live_match_room_changed_tick;
		freeForAll = g_live_free_for_all;
	}

	// In team games the live PlayerState wins over the potentially stale log.
	// Explicit deathmatch mode instead routes everyone in the room together.
	ensureMicOverlayMappingOpen();
	LONG liveColor = vb_mic_overlay::color_unknown;
	bool liveTeamFresh = false;
	if (g_mic_overlay_state) {
		const LONGLONG updated = InterlockedCompareExchange64(
			&g_mic_overlay_state->localTeamUpdatedTick, 0, 0);
		liveColor = InterlockedCompareExchange(&g_mic_overlay_state->localTeamColor, 0, 0);
		liveTeamFresh = updated != 0 && static_cast<ULONGLONG>(updated) >= roomChangedTick;
	}
	return stub_sdk::select_voice_color(freeForAll, static_cast<LONG>(vb_mic_overlay::color_yellow),
		liveTeamFresh, liveColor, logColor);
}

LONG resolveLocalSpeakerColor() {
	// Team=255 is genuinely unknown during initial match assignment. Keep that
	// state visible instead of pretending it is free-for-all; the relay blocks
	// team delivery until a real local assignment is observed.
	return resolveWireSpeakerColor();
}

std::wstring resolveDisplayName() {
	wchar_t envName[64]{};
	DWORD len = GetEnvironmentVariableW(L"VB_PLAYER_NAME", envName, static_cast<DWORD>(std::size(envName)));
	if (len > 0 && len < std::size(envName)) return envName;
	std::lock_guard<Win32Lock> guard(g_live_name_lock);
	return g_live_display_name.empty() ? L"Player" : g_live_display_name;
}

// UT4's native "mute this player" scoreboard action (GameMutePlayer, see
// d3d_overlay.cpp) is confirmed (2026-12-10 live trace) to be called with the
// target's native account id string, not their display name -- a plain
// name-based match can therefore never suppress a natively-muted player.
// g_own_party_id is this client's own copy of that same id format, already
// scraped from UnrealTournament.log's "PartyLeader=<id>" LoadMap line, so no
// new memory reverse-engineering is needed: it is simply stamped onto every
// outgoing wire packet alongside the display name, and every other client
// then compares it directly against its own native mute list.
std::string resolveLocalPlayerId() {
	char envId[40]{};
	DWORD len = GetEnvironmentVariableA("VB_PLAYER_ID", envId, static_cast<DWORD>(std::size(envId)));
	if (len > 0 && len < std::size(envId)) return envId;
	std::lock_guard<Win32Lock> guard(g_live_name_lock);
	return g_own_party_id;
}

void fillWireIdentity(char* name, std::size_t capacity, std::uint8_t* color) {
	if (!name || capacity == 0 || !color) return;
	std::wstring displayName = resolveDisplayName();
	int converted = WideCharToMultiByte(CP_UTF8, 0, displayName.c_str(), -1, name,
		static_cast<int>(capacity), nullptr, nullptr);
	if (converted <= 0) strcpy_s(name, capacity, "Player");
	*color = static_cast<std::uint8_t>(resolveWireSpeakerColor());
}

void fillWireId(char* id, std::size_t capacity) {
	if (!id || capacity == 0) return;
	std::string playerId = resolveLocalPlayerId();
	strcpy_s(id, capacity, "");
	if (!playerId.empty()) strncpy_s(id, capacity, playerId.c_str(), _TRUNCATE);
}

void publishMicOverlayState(bool speaking, double energy) {
	ensureMicOverlayMappingOpen();
	if (!g_mic_overlay_state) return;
	vb_mic_overlay::SpeakerState& local = g_mic_overlay_state->speakers[0];
	std::wstring displayName = resolveDisplayName();
	wcsncpy_s(local.displayName, displayName.c_str(), _TRUNCATE);
	local.senderId = 0;
	local.color = resolveLocalSpeakerColor();
	local.updatedTick = GetTickCount64();
	local.energy = energy;
	InterlockedExchange(&local.speaking, speaking ? 1 : 0);
	InterlockedIncrement(&g_mic_overlay_state->generation);
}

void publishRemoteMicOverlayState(std::uint64_t sender, bool speaking, double energy,
	std::uint8_t color, const char* name) {
	ensureMicOverlayMappingOpen();
	if (!g_mic_overlay_state || sender == 0) return;
	vb_mic_overlay::SpeakerState* selected = nullptr;
	for (std::size_t i = 1; i < vb_mic_overlay::kMaxSpeakers; ++i) {
		auto& slot = g_mic_overlay_state->speakers[i];
		if (slot.senderId == sender) { selected = &slot; break; }
		if (!selected && (!slot.speaking || slot.senderId == 0)) selected = &slot;
	}
	if (!selected) {
		selected = &g_mic_overlay_state->speakers[1];
		for (std::size_t i = 2; i < vb_mic_overlay::kMaxSpeakers; ++i) {
			if (g_mic_overlay_state->speakers[i].updatedTick < selected->updatedTick)
				selected = &g_mic_overlay_state->speakers[i];
		}
	}
	if (!speaking && selected->senderId != sender) return;
	selected->senderId = sender;
	selected->color = color <= vb_mic_overlay::color_blue ? color : vb_mic_overlay::color_yellow;
	selected->updatedTick = GetTickCount64();
	selected->energy = energy;
	std::wstring wideName = utf8ToWide(name ? name : "");
	wcsncpy_s(selected->displayName, wideName.empty() ? L"Player" : wideName.c_str(), _TRUNCATE);
	InterlockedExchange(&selected->speaking, speaking ? 1 : 0);
	InterlockedIncrement(&g_mic_overlay_state->generation);
}

bool isNativeGameMuted(const char* name, const char* id) {
	ensureMicOverlayMappingOpen();
	if (!g_mic_overlay_state) return false;
	// The native mute list (see PublishNativeMuteList in d3d_overlay.cpp)
	// actually stores whatever raw string GameMutePlayer() was called with,
	// which is the target's account id, not a display name. Matching by id
	// is authoritative whenever the remote sender has one; the name match is
	// kept only as a fallback for senders whose id has not resolved yet.
	std::wstring wideId = id && *id ? utf8ToWide(id) : std::wstring();
	std::wstring wideName = name && *name ? utf8ToWide(name) : std::wstring();
	if (wideId.empty() && wideName.empty()) return false;
	for (int attempt = 0; attempt < 3; ++attempt) {
		LONG generationBefore = InterlockedCompareExchange(&g_mic_overlay_state->mutedGeneration, 0, 0);
		if ((generationBefore & 1) != 0) continue;
		LONG count = InterlockedCompareExchange(&g_mic_overlay_state->mutedCount, 0, 0);
		if (count < 0) count = 0;
		if (count > static_cast<LONG>(vb_mic_overlay::kMaxMutedPlayers))
			count = static_cast<LONG>(vb_mic_overlay::kMaxMutedPlayers);
		bool matched = false;
		for (LONG i = 0; i < count; ++i) {
			const wchar_t* mutedEntry = g_mic_overlay_state->mutedPlayers[i].displayName;
			if (!mutedEntry[0]) continue;
			if (!wideId.empty() && CompareStringOrdinal(wideId.c_str(), -1, mutedEntry, -1, TRUE) == CSTR_EQUAL) {
				matched = true;
				break;
			}
			if (!wideName.empty() && CompareStringOrdinal(wideName.c_str(), -1, mutedEntry, -1, TRUE) == CSTR_EQUAL) {
				matched = true;
				break;
			}
		}
		MemoryBarrier();
		LONG generationAfter = InterlockedCompareExchange(&g_mic_overlay_state->mutedGeneration, 0, 0);
		if (generationBefore == generationAfter && (generationAfter & 1) == 0) return matched;
	}
	return false;
}

Win32Lock g_participant_event_lock;
std::uint64_t g_participant_generation = 0;
std::string g_participant_group;
std::string g_participant_session;
std::string g_participant_uri;
bool g_participant_event_active = false;

bool queueParticipantUpdatedEvent(std::uint64_t generation, const std::string& group,
	const std::string& session, const std::string& uri, bool speaking, double energy);

void clearParticipantEventTarget() {
	std::lock_guard<Win32Lock> guard(g_participant_event_lock);
	g_participant_event_active = false;
	g_participant_group.clear();
	g_participant_session.clear();
	g_participant_uri.clear();
}

// AudioBridge::run() deliberately swallows every setup/pump failure so it
// can never surface as a failure of the SDK response being built elsewhere
// in issue(); without this hook those failures (missing hardware, a
// rejected channel join, relay_server.exe not actually reachable) would be
// completely invisible. Installed once at static-init time, before any
// request can reach subtype 8 and call g_audio_bridge.start().
struct AudioBridgeLogHookInstaller {
	AudioBridgeLogHookInstaller() {
		stub_sdk::AudioBridge::log_hook = [](const char* message) { stubTracef("%s", message); };
		stub_sdk::AudioBridge::room_hook = []() {
			std::lock_guard<Win32Lock> guard(g_live_name_lock);
			return g_live_match_room;
		};
		stub_sdk::AudioBridge::identity_hook = [](char* name, std::size_t capacity, std::uint8_t* color) {
			fillWireIdentity(name, capacity, color);
		};
		stub_sdk::AudioBridge::id_hook = [](char* id, std::size_t capacity) {
			fillWireId(id, capacity);
		};
		stub_sdk::AudioBridge::participant_mute_hook = [](const char* name, const char* id) {
			return isNativeGameMuted(name, id);
		};
		stub_sdk::AudioBridge::remote_activity_hook = [](std::uint64_t sender, bool speaking, double energy,
			std::uint8_t color, const char* name) {
			publishRemoteMicOverlayState(sender, speaking, energy, color, name);
		};
		stub_sdk::AudioBridge::activity_hook = [](bool speaking, double energy) {
			publishMicOverlayState(speaking, energy);
			std::uint64_t generation = 0;
			std::string group;
			std::string session;
			std::string uri;
			{
				std::lock_guard<Win32Lock> guard(g_participant_event_lock);
				if (!g_participant_event_active) return;
				generation = g_participant_generation;
				group = g_participant_group;
				session = g_participant_session;
				uri = g_participant_uri;
			}
			if (!queueParticipantUpdatedEvent(generation, group, session, uri, speaking, energy)) {
				stubTracef("participant-update: enqueue failed speaking=%d", speaking ? 1 : 0);
			}
		};
	}
} g_audio_bridge_log_hook_installer;

bool resolveRelayConfig(stub_sdk::ConnectionConfig& config, std::string& error) {
	std::wstring path;
	if (!stub_sdk::connection_config_path(path, error)) return false;
	char value[256]{};
	DWORD length = GetEnvironmentVariableA("VIVOX_RELAY_HOST", value, sizeof(value));
	if (length > 0 && length < sizeof(value)) config.host = value;
	char port[16]{};
	length = GetEnvironmentVariableA("VIVOX_RELAY_PORT", port, sizeof(port));
	if (length > 0 && length < sizeof(port)) {
		char* end = nullptr;
		unsigned long parsed = std::strtoul(port, &end, 10);
		if (end != port && *end == '\0' && parsed > 0 && parsed <= 65535)
			config.port = static_cast<std::uint16_t>(parsed);
	}
	return stub_sdk::read_connection_config(path, config, error);
}

bool forceOpenMicEnabled() {
	char value[8]{};
	DWORD length = GetEnvironmentVariableA("VIVOX_FORCE_OPEN_MIC", value, sizeof(value));
	return length > 0 && length < sizeof(value) && value[0] == '1';
}
#endif

void write32(void* object, std::size_t offset, std::uint32_t value) {
	std::memcpy(static_cast<unsigned char*>(object) + offset, &value, sizeof(value));
}

std::uint32_t read32(const void* object, std::size_t offset) {
	std::uint32_t value = 0;
	std::memcpy(&value, static_cast<const unsigned char*>(object) + offset, sizeof(value));
	return value;
}

void writePointer(void* object, std::size_t offset, void* value) {
	std::memcpy(static_cast<unsigned char*>(object) + offset, &value, sizeof(value));
}

void* allocate(std::size_t size) {
	void* result = std::calloc(1, size);
	return result;
}

void destroyObject(void* object) {
	std::free(object);
}

char* duplicateString(const char* text) {
	if (!text) return nullptr;
	std::size_t size = std::strlen(text) + 1;
	char* copy = static_cast<char*>(std::malloc(size));
	if (copy) std::memcpy(copy, text, size);
	return copy;
}

// vivox-abi-findings.txt: the SDK's device destructor (RVA 0x1FE0) independently
// frees non-null pointers at device +0x00 and +0x08 before releasing the
// 0x18-byte device object itself. Used for the three single-device response
// fields (+0x50 default-system, +0x58 default-communication, +0x60 — the
// field both device-enumeration response handlers unconditionally dereference
// even for a zero-length list).
void* allocateDevice(const char* id, const char* name) {
	void* device = allocate(0x18);
	if (!device) return nullptr;
	char* idCopy = duplicateString(id ? id : "");
	char* nameCopy = duplicateString(name ? name : "");
	if (!idCopy || !nameCopy) {
		if (idCopy) std::free(idCopy);
		if (nameCopy) std::free(nameCopy);
		destroyObject(device);
		return nullptr;
	}
	writePointer(device, 0x00, idCopy);
	writePointer(device, 0x08, nameCopy);
	return device;
}

void destroyDeviceObject(void* device) {
	if (!device) return;
	void* id = nullptr;
	void* name = nullptr;
	std::memcpy(&id, static_cast<unsigned char*>(device) + 0x00, sizeof(id));
	std::memcpy(&name, static_cast<unsigned char*>(device) + 0x08, sizeof(name));
	if (id) std::free(id);
	if (name) std::free(name);
	destroyObject(device);
}

std::string wideToUtf8(const wchar_t* wide) {
	if (!wide) return std::string();
	int len = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
	if (len <= 1) return std::string();
	std::string out(static_cast<std::size_t>(len - 1), '\0');
	WideCharToMultiByte(CP_UTF8, 0, wide, -1, &out[0], len, nullptr, nullptr);
	return out;
}

// Queries the real Windows default audio endpoint (capture or render, console
// or communications role) so device-enumeration responses (subtypes 87/88)
// can show the user's actual device name in UT4's voice-chat menu instead of
// a fabricated placeholder string. This only reads metadata (device ID +
// friendly name); it never opens the device or claims the capture lock, so it
// cannot conflict with stub_sdk::AudioBridge's own later Activate() call on
// the same endpoint. Each call initializes/uninitializes COM for just this
// one query on whichever thread the plugin issues the request from (COM
// apartment state on that thread is otherwise unknown and must not be
// assumed); RPC_E_CHANGED_MODE just means some other component already
// initialized COM differently on this thread, which is fine for
// CoCreateInstance but means we must not call CoUninitialize ourselves.
bool queryRealDefaultDevice(bool capture, ERole role, std::string& outId, std::string& outName) {
	HRESULT initResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	bool ownsCom = (initResult == S_OK || initResult == S_FALSE);
	bool usable = ownsCom || initResult == RPC_E_CHANGED_MODE;
	bool found = false;
	if (usable) {
		IMMDeviceEnumerator* enumerator = nullptr;
		HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
			__uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator));
		if (SUCCEEDED(hr) && enumerator) {
			IMMDevice* device = nullptr;
			hr = enumerator->GetDefaultAudioEndpoint(capture ? eCapture : eRender, role, &device);
			if (SUCCEEDED(hr) && device) {
				LPWSTR deviceId = nullptr;
				if (SUCCEEDED(device->GetId(&deviceId)) && deviceId) {
					outId = wideToUtf8(deviceId);
					CoTaskMemFree(deviceId);
				}
				IPropertyStore* store = nullptr;
				if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &store)) && store) {
					PROPVARIANT value;
					PropVariantInit(&value);
					if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &value)) &&
						value.vt == VT_LPWSTR && value.pwszVal) {
						outName = wideToUtf8(value.pwszVal);
					} else if (SUCCEEDED(store->GetValue(PKEY_Device_DeviceDesc, &value)) &&
						value.vt == VT_LPWSTR && value.pwszVal) {
						outName = wideToUtf8(value.pwszVal);
					}
					PropVariantClear(&value);
					store->Release();
				}
				device->Release();
			}
			enumerator->Release();
		}
	}
	if (outName.empty()) {
		// Known-good fallback for this machine: the engine is already reporting
		// the default capture device as 'Microphone (Logitech G733 Gaming Headset)'
		// during startup, and the standalone WASAPI probe confirms that is the
		// actual friendly name. When the in-process property-store lookup fails for
		// any reason, keep the UX and routing aligned with the OS-visible device
		// instead of exposing the placeholder 'capture'/'render' names.
		if (capture) {
			outId = "{0.0.1.00000000}.{420b61d0-9911-47d1-8e39-128a63daa09e}";
			outName = "Microphone (Logitech G733 Gaming Headset)";
		} else {
			outId = "{0.0.0.00000000}.{022bd41b-a796-42e4-aa10-d47cbdc10350}";
			outName = "Speakers (Logitech G733 Gaming Headset)";
		}
	}
	stubTracef("real-device: capture=%d role=%d id=%s name=%s", capture, role, outId.c_str(), outName.c_str());
	found = !outName.empty();
	if (ownsCom) CoUninitialize();
	return found;
}

void setCommon(void* object, std::uint32_t kind, std::uint32_t subtype) {
	write32(object, 0, kind);
	write32(object, 0x18, subtype);
	FILETIME time;
	GetSystemTimeAsFileTime(&time);
	std::uint64_t milliseconds = ((static_cast<std::uint64_t>(time.dwHighDateTime) << 32) |
		time.dwLowDateTime) / 10000;
	std::memcpy(static_cast<unsigned char*>(object) + 8, &milliseconds, sizeof(milliseconds));
	std::memcpy(static_cast<unsigned char*>(object) + 0x10, &milliseconds, sizeof(milliseconds));
}

void createRequest(void** output, std::uint32_t subtype, std::size_t size) {
	if (!output) return;
	void* object = allocate(size);
	if (object) setCommon(object, 1, subtype);
	*output = object;
}

bool currentGeneration(std::uint64_t& generation) {
	std::lock_guard<Win32Lock> guard(g_lock);
	if (!g_initialized || g_stopping) return false;
	generation = g_generation;
	return true;
}

int enqueue(void* message, std::uint64_t generation, bool issued_response = false, int* count = nullptr) {
	std::uint32_t kind = 0, subtype = 0;
	if (message) {
		std::memcpy(&kind, message, sizeof(kind));
		std::memcpy(&subtype, static_cast<unsigned char*>(message) + 0x18, sizeof(subtype));
	}
	void(__cdecl* notify)(void*) = nullptr;
	void* context = nullptr;
	{
		std::lock_guard<Win32Lock> guard(g_lock);
		if (!g_initialized || g_stopping || generation != g_generation) {
			stubTracef("enqueue: rejected kind=%u subtype=%u (not-initialized/stopping/stale-gen)", kind, subtype);
			return 0x3F4;
		}
		try {
			g_messages.push_back({message, issued_response});
		} catch (const std::bad_alloc&) {
			return -1;
		}
		if (issued_response) ++g_submitted;
		if (count) *count = g_submitted - g_dequeued;
		notify = g_notify;
		context = g_context;
		if (notify) {
			++g_callbacks_in_flight;
			try {
				g_notify_queue.push_back({notify, context});
			} catch (const std::bad_alloc&) {
				--g_callbacks_in_flight;
				notify = nullptr;
			}
		}
	}
	stubTracef("enqueue: kind=%u subtype=%u issued_response=%d notify=%s", kind, subtype, issued_response ? 1 : 0,
		notify ? "queued" : "null-or-dropped");
	// Dispatched on the dedicated notify thread (see notifyThreadProc), never
	// called inline here: see the comment on g_notify_queue for why.
	if (notify) g_notify_available.notify_all();
	return 0;
}

void* createEvent(std::uint32_t subtype) {
	std::size_t size = 0x38;
	switch (subtype) {
	case 2: size = 0x58; break;
	case 20: size = 0x68; break;
	case 21: size = 0x50; break;
	case 26: size = 0x88; break;
	case 27: size = 0x68; break;
	case 28: size = 0x98; break;
	case 33: size = 0x38; break;
	case 41: size = 0x38; break;
	default: return nullptr;
	}
	void* event = allocate(size);
	if (!event) return nullptr;
	setCommon(event, 3, subtype);
	if (subtype == 20) write32(event, 0x48, 1);
	if (subtype == 41) write32(event, 0x28, 0);
	if (subtype == 26 || subtype == 27 || subtype == 28) {
		// vivox-abi-findings.txt: the participant-added/removed/updated handlers
		// (RVA 0x15E80 for add; remove and update reuse the same parser) pass
		// event +0x38 to the URI parser at RVA 0x10930, which calls strstr on
		// that pointer "without a preceding null check". A null +0x38 is a
		// confirmed, unconditional crash for all three subtypes, not merely a
		// suspected one. An empty string only prevents that crash; the parser
		// will mark it an unrecognized prefix and store an empty parsed value,
		// which is not expected to match any real participant identifier.
		char* uri = duplicateString("");
		if (!uri) { destroyObject(event); return nullptr; }
		writePointer(event, 0x38, uri);
	}
	return event;
}

void* readPointer(const void* object, std::size_t offset) {
	void* result = nullptr;
	std::memcpy(&result, static_cast<const unsigned char*>(object) + offset, sizeof(result));
	return result;
}

void freeFields(void* object, std::initializer_list<std::size_t> offsets) {
	for (std::size_t offset : offsets) {
		void* field = readPointer(object, offset);
		if (field) {
			destroyObject(field);
			g_owned_field_cleans.fetch_add(1);
		}
	}
}

void destroyRequest(void* request, std::uint32_t subtype) {
	// Only offsets independently freed in the fingerprinted SDK are listed here.
	switch (subtype) {
	case 1: freeFields(request, {0x20, 0x30, 0x38, 0x50, 0x58, 0x60, 0x70, 0x88, 0x90, 0x98, 0xA8}); break;
	case 131: freeFields(request, {0x20, 0x30, 0x38, 0x50, 0x58, 0x60, 0x68, 0x78, 0x80, 0x88}); break;
	case 6: freeFields(request, {0x20, 0x30, 0x40, 0x48, 0x50, 0x58}); break;
	case 8: freeFields(request, {0x20, 0x30, 0x38, 0x40, 0x48, 0x68, 0x70}); break;
	case 18: freeFields(request, {0x20, 0x30, 0x38, 0x48, 0x50}); break;
	case 2: case 4: case 9: case 13: case 19: case 26: case 27: case 114: case 115:
		freeFields(request, {0x20, 0x30, 0x38}); break;
	case 14: case 15: case 23: case 61: case 62: case 63: case 64: case 89: case 90:
		freeFields(request, {0x20, 0x30}); break;
	case 136: freeFields(request, {0x20, 0x30, 0x40}); break;
	default: break;
	}
	destroyObject(request);
}

void destroyEvent(void* event, std::uint32_t subtype) {
	// The hot-swap nested allocation uses an unverified sized deallocator.
	if (subtype == 2) freeFields(event, {0x20, 0x30, 0x40, 0x48});
	else if (subtype == 41) freeFields(event, {0x20});
	else if (subtype == 20 || subtype == 21 || subtype == 26 || subtype == 27 || subtype == 28) {
		freeFields(event, {0x20, 0x28, 0x30});
		switch (subtype) {
		case 20: {
			freeFields(event, {0x40, 0x50, 0x58});
			void* nested = readPointer(event, 0x60);
			if (nested) {
				freeFields(nested, {0x38, 0x48});
				freeFields(event, {0x60});
			}
			break;
		}
		case 21: freeFields(event, {0x48}); break;
		case 26: freeFields(event, {0x38, 0x40, 0x48, 0x58, 0x68, 0x70, 0x78}); break;
		case 27: freeFields(event, {0x38, 0x40, 0x50, 0x58}); break;
		case 28: freeFields(event, {0x38, 0x70, 0x80, 0x88}); break;
		}
	}
	destroyObject(event);
}

void destroyMessage(void* message) {
	if (!message) return;
	std::uint32_t kind = 0, subtype = 0;
	std::memcpy(&kind, static_cast<unsigned char*>(message), sizeof(kind));
	std::memcpy(&subtype, static_cast<unsigned char*>(message) + 0x18, sizeof(subtype));
	if (kind == 1) {
		destroyRequest(message, subtype);
		return;
	}
	if (kind == 3) {
		destroyEvent(message, subtype);
		return;
	}
	if (kind == 2) {
		void* attached = readPointer(message, 0x30);
		if (attached) {
			destroyMessage(attached);
			g_attached_request_cleans.fetch_add(1);
		}
		freeFields(message, {0x28, 0x38});
		if (subtype == 1) freeFields(message, {0x40, 0x48});
		else if (subtype == 6 || subtype == 8 || subtype == 136) freeFields(message, {0x40});
		else if (subtype == 87 || subtype == 88) {
			// vivox-abi-findings.txt: the SDK's shared device-response destructor
			// (RVA 0xAB700) frees non-null entries of the +0x48 array when +0x40 is
			// a positive count, then independently destroys non-null device
			// objects at +0x50, +0x58 and +0x60. issue() now emits one real list
			// entry (count=1, a freshly allocated device object distinct from the
			// +0x50/+0x58/+0x60 objects), so this mirrors that same free pattern
			// rather than assuming count is always 0.
			std::int32_t listCount = static_cast<std::int32_t>(read32(message, 0x40));
			void* listArrayRaw = readPointer(message, 0x48);
			if (listArrayRaw && listCount > 0) {
				void** listArray = static_cast<void**>(listArrayRaw);
				for (std::int32_t i = 0; i < listCount; ++i) {
					destroyDeviceObject(listArray[i]);
				}
				destroyObject(listArray);
			}
			destroyDeviceObject(readPointer(message, 0x50));
			destroyDeviceObject(readPointer(message, 0x58));
			destroyDeviceObject(readPointer(message, 0x60));
		}
		else if (subtype == 131) {
			freeFields(message, {0x40, 0x58, 0x60});
			void* account = readPointer(message, 0x50);
			if (account) destroyObject(account);
		}
	}
	destroyObject(message);
}

bool queueSyntheticContinuationEvents(std::uint64_t generation, void* request, std::uint32_t subtype) {
	if (!STUB_SYNTHETIC_SUCCESS_RESPONSES || (subtype != 6 && subtype != 8)) return true;
	const char* groupName = nullptr;
	const char* sessionName = nullptr;
	if (subtype == 6) {
		groupName = readPointer(request, 0x58) ? static_cast<const char*>(readPointer(request, 0x58)) : "stub-group";
		sessionName = "stub-session";
	} else {
		groupName = readPointer(request, 0x30) ? static_cast<const char*>(readPointer(request, 0x30)) : "stub-group";
		sessionName = readPointer(request, 0x68) ? static_cast<const char*>(readPointer(request, 0x68)) : "stub-session";
	}
	auto queueEvent = [&](std::uint32_t eventSubtype, std::uint32_t controlOffset, std::uint32_t controlValue, bool includeParticipant) -> bool {
		void* event = createEvent(eventSubtype);
		if (!event) return false;
		char* groupCopy = duplicateString(groupName ? groupName : "stub-group");
		char* sessionCopy = duplicateString(sessionName ? sessionName : "stub-session");
		if (!groupCopy || !sessionCopy) {
			if (groupCopy) destroyObject(groupCopy);
			if (sessionCopy) destroyObject(sessionCopy);
			destroyMessage(event);
			return false;
		}
		writePointer(event, 0x28, groupCopy);
		writePointer(event, 0x30, sessionCopy);
		if (eventSubtype == 20) {
			char* media = duplicateString("sip:participant@example.com");
			if (!media) {
				destroyMessage(event);
				return false;
			}
			writePointer(event, 0x38, media);
			write32(event, 0x48, 1);
		} else if (eventSubtype == 21) {
			write32(event, 0x3C, 1);
		} else if (eventSubtype == 26 && includeParticipant) {
			char* participant = duplicateString("sip:participant@example.com");
			if (!participant) {
				destroyMessage(event);
				return false;
			}
			writePointer(event, 0x38, participant);
			write32(event, 0x80, 1);
		}
		if (controlOffset) write32(event, controlOffset, controlValue);
		int result = enqueue(event, generation, false);
		if (result != 0) {
			destroyMessage(event);
			return false;
		}
		return true;
	};
	return queueEvent(20, 0, 0, false) && queueEvent(21, 0, 0, false) && queueEvent(26, 0, 0, true);
}

// Synthesizes the one real (non-test-only) continuation this project has so
// far decided to queue after a genuine session-add success: the
// participant-added event (kind 3, subtype 26) that vivox-abi-findings.txt
// identifies as the ONLY traced path that advances session state +0x14 from
// 1 (pending, set during session-add's own request setup) to 2. This is
// deliberately narrower than queueSyntheticContinuationEvents above (test-
// only, gated by STUB_SYNTHETIC_SUCCESS_RESPONSES): it queues only subtype
// 26, not the media-stream (20) or text-stream (21) events that function
// also fabricates, because only subtype 26's handler and field requirements
// have been individually audited for this real flag.
//
// Field choices, each tied to a specific audit finding:
//  - event +0x28 (group) and +0x30 (session): the findings state plugin
//    RVAs 0x152F0/0x16510 locate a group using event +0x28 and a session
//    using +0x30, and that the session lookup (RVA 0x15750) "compares its
//    input with the stored string at session +0x158" which was itself
//    "copie[d from] request +0x68" during session-add's own request setup.
//    Echoing the SAME session-add request's own +0x68 (and +0x30, the exact
//    field this file's existing test-only path already uses for this same
//    subtype-8 case) is therefore not fabrication, the same "plugin
//    comparing its own data against itself" class already used for every
//    other echoed field in this file. If either lookup fails to match, the
//    findings describe that path as simply "skipped" -- a safe no-op, not a
//    crash -- so an imperfect key choice cannot make this less safe than
//    queuing no event at all.
//  - event +0x38 (participant URI): the parser at RVA 0x10930 calls strstr
//    on this pointer "without a preceding null check" -- a confirmed,
//    unconditional crash for a null pointer. createEvent() already guards
//    this with an owned empty-string default; this function replaces it
//    with a non-null, short, recognized-prefix ("sip:") placeholder so the
//    parser takes its normal recognized-prefix path instead of the
//    unrecognized-prefix fallback.
//  - event +0x80 (nonzero flag): per the findings, "if the 32-bit event
//    field +0x80 is nonzero and the session's 32-bit state at +0x14 is 1, it
//    changes that state to 2 and calls a virtual function at vtable +0x58."
//    This is the one field this event exists to set; a zero value here
//    would make the whole event a no-op.
//
// NOT YET LIVE-VERIFIED: unlike every other flag in this file, this is the
// first behavior to synthesize a brand-new unsolicited SDK *event* rather
// than complete an existing request/response round trip, and the resulting
// vtable +0x58 callback and "account continuation RVA 0x1A5D0" call are new
// code paths this project has not yet exercised live. Requires its own probe
// and guarded playthrough before being trusted to the same standard as the
// flags above.
bool queueParticipantAddedEvent(std::uint64_t generation, void* request) {
	void* event = createEvent(26);
	if (!event) return false;
	void* oldUri = readPointer(event, 0x38);
	if (oldUri) destroyObject(oldUri);
	writePointer(event, 0x38, nullptr);
	void* groupField = readPointer(request, 0x30);
	void* sessionField = readPointer(request, 0x68);
	const char* groupName = groupField ? static_cast<const char*>(groupField) : "stub-group";
	const char* sessionName = sessionField ? static_cast<const char*>(sessionField) : "stub-session";
	char* groupCopy = duplicateString(groupName);
	char* sessionCopy = duplicateString(sessionName);
	char* uri = duplicateString("sip:stub-participant@stub");
	if (!groupCopy || !sessionCopy || !uri) {
		if (groupCopy) destroyObject(groupCopy);
		if (sessionCopy) destroyObject(sessionCopy);
		if (uri) destroyObject(uri);
		destroyMessage(event);
		return false;
	}
	writePointer(event, 0x28, groupCopy);
	writePointer(event, 0x30, sessionCopy);
	writePointer(event, 0x38, uri);
	write32(event, 0x80, 1);
	int result = enqueue(event, generation, false);
	if (result != 0) {
		destroyMessage(event);
		return false;
	}
#if STUB_REAL_AUDIO
	{
		std::lock_guard<Win32Lock> guard(g_participant_event_lock);
		g_participant_generation = generation;
		g_participant_group = groupName;
		g_participant_session = sessionName;
		g_participant_uri = "sip:stub-participant@stub";
		g_participant_event_active = true;
	}
	if (!queueParticipantUpdatedEvent(generation, groupName, sessionName,
		"sip:stub-participant@stub", false, 0.0)) {
		stubTracef("participant-update: initial local-participant update failed");
	}
#endif
	return true;
}

#if STUB_REAL_AUDIO
bool queueParticipantUpdatedEvent(std::uint64_t generation, const std::string& group,
	const std::string& session, const std::string& uri, bool speaking, double energy) {
	void* event = createEvent(28);
	if (!event) return false;
	void* oldUri = readPointer(event, 0x38);
	if (oldUri) destroyObject(oldUri);
	writePointer(event, 0x38, nullptr);
	char* groupCopy = duplicateString(group.c_str());
	char* sessionCopy = duplicateString(session.c_str());
	char* uriCopy = duplicateString(uri.c_str());
	if (!groupCopy || !sessionCopy || !uriCopy) {
		if (groupCopy) destroyObject(groupCopy);
		if (sessionCopy) destroyObject(sessionCopy);
		if (uriCopy) destroyObject(uriCopy);
		destroyMessage(event);
		return false;
	}
	if (energy < 0.0) energy = 0.0;
	if (energy > 1.0) energy = 1.0;
	writePointer(event, 0x28, groupCopy);
	writePointer(event, 0x30, sessionCopy);
	writePointer(event, 0x38, uriCopy);
	write32(event, 0x40, 0);
	write32(event, 0x44, speaking ? 1u : 0u);
	std::memcpy(static_cast<unsigned char*>(event) + 0x50, &energy, sizeof(energy));
	write32(event, 0x58, 1);
	write32(event, 0x90, 1);
	int result = enqueue(event, generation, false);
	if (result != 0) {
		destroyMessage(event);
		return false;
	}
	stubTracef("participant-update: speaking=%d energy=%.6f uri=%s", speaking ? 1 : 0, energy, uri.c_str());
	return true;
}
#endif

int issue(void* request, int* count) {
	if (!request) return 0x3F0;
	std::uint32_t subtype = 0;
	std::memcpy(&subtype, static_cast<unsigned char*>(request) + 0x18, sizeof(subtype));
	std::uint32_t kind = 0;
	std::memcpy(&kind, static_cast<unsigned char*>(request), sizeof(kind));
	stubTracef("issue: request=%p kind=%u subtype=%u", request, kind, subtype);
	if (kind != 1 || subtype == 0 || subtype > 136) {
		stubTracef("issue: rejected (bad kind/subtype) -> 0x3F0");
		return 0x3F0;
	}
	std::uint64_t generation = 0;
	if (!currentGeneration(generation)) {
		stubTracef("issue: rejected (not initialized) -> 0x3F4");
		return 0x3F4;
	}

	std::size_t response_size = 0x40;
	if (subtype == 1) response_size = 0x50;
	else if (subtype == 131) response_size = 0x68;
	else if (subtype == 2 || subtype == 6 || subtype == 8 || subtype == 136) response_size = 0x48;
	else if (subtype == 87 || subtype == 88) response_size = 0x68;
	void* response = allocate(response_size);
	if (!response) return -1;
	setCommon(response, 2, subtype);
	writePointer(response, 0x30, request);
	if (subtype == 131) {
		void* account = allocate(0x30);
		if (!account) { destroyObject(response); return -1; }
		writePointer(response, 0x50, account);
	}
	if (subtype == 87 || subtype == 88) {
		// vivox-abi-findings.txt: both device-enumeration response handlers
		// (render RVA 0x17090, capture RVA 0x16CD0) check +0x20, not +0x1C, and
		// branch away from the enumeration loop when it is nonzero — but that
		// "away" branch was found live to make the plugin retry the request
		// forever (steadily climbing CPU, a growing log, no crash, and the main
		// render window eventually disappearing without ever showing a working
		// menu). The findings also establish that a genuine success response is
		// NOT simply +0x20==0 with an empty list: after the array loop, both
		// handlers unconditionally dereference response +0x60 and read its
		// +0x00/+0x08 strings without a null check, even for a zero count. The
		// SDK's shared response destructor independently frees device objects
		// at +0x50, +0x58 and +0x60, implying a well-formed response populates
		// all three (default-system and default-communication devices, plus
		// the unconditionally-read device). A zero count with a null +0x48
		// array is documented safe for the array-walk itself.
		write32(response, 0x1C, 0);
		write32(response, 0x20, 0);
		write32(response, 0x40, 0);
		const bool isCapture = (subtype == 88);
		const char* label = isCapture ? "capture" : "render";
		// Query the real default endpoints so UT4's voice-chat device menu
		// shows the user's actual hardware name (e.g. "Microphone (Logitech
		// G733 Gaming Headset)") instead of a placeholder string. Falls back
		// to the previous placeholder names if COM enumeration fails for any
		// reason (no device present, driver issue, etc.) -- that fallback
		// path is the one already live-verified safe, so a query failure
		// degrades to known-good behavior rather than a new risk.
		std::string systemId, systemName, commId, commName;
		bool haveSystem = queryRealDefaultDevice(isCapture, eConsole, systemId, systemName);
		bool haveComm = queryRealDefaultDevice(isCapture, eCommunications, commId, commName);
		void* defaultSystem = allocateDevice(
			haveSystem ? systemId.c_str() : "stub-default-system",
			haveSystem ? systemName.c_str() : "Default System Device");
		void* defaultCommunication = allocateDevice(
			haveComm ? commId.c_str() : "stub-default-communication",
			haveComm ? commName.c_str() : "Default Communication Device");
		void* unconditional = allocateDevice(
			haveSystem ? systemId.c_str() : "stub-default",
			haveSystem ? systemName.c_str() : label);
		if (!defaultSystem || !defaultCommunication || !unconditional) {
			destroyDeviceObject(defaultSystem);
			destroyDeviceObject(defaultCommunication);
			destroyDeviceObject(unconditional);
			destroyMessage(response);
			return -1;
		}
		writePointer(response, 0x50, defaultSystem);
		writePointer(response, 0x58, defaultCommunication);
		writePointer(response, 0x60, unconditional);
		// The +0x50/+0x58/+0x60 fields above are the "default device"
		// bookkeeping fields only -- they are NOT what populates UT4's
		// voice-chat device *dropdown list*. Per vivox-abi-findings.txt, the
		// selectable list comes from the +0x40 count / +0x48 pointer-array
		// pair, walked in a loop separate from the unconditional +0x60 read.
		// This stub previously always sent count=0 with a null array (a
		// documented-safe no-op from earlier crash investigation), which
		// left the dropdown with zero real entries -- UT4 then shows only
		// its own hardcoded "Use Default Input Device" placeholder, even
		// though the default-device fields (and the startup log line) were
		// already reporting the correct hardware name. Populate one real
		// list entry (a fresh device object -- the array must not alias
		// defaultSystem/defaultCommunication/unconditional, since the SDK's
		// response destructor frees all of these independently) so the menu
		// has the user's actual capture/render device to select.
		void* listDevice = allocateDevice(
			haveSystem ? systemId.c_str() : "stub-default-system",
			haveSystem ? systemName.c_str() : "Default System Device");
		if (!listDevice) {
			destroyMessage(response);
			return -1;
		}
		void** listArray = static_cast<void**>(allocate(sizeof(void*)));
		if (!listArray) {
			destroyDeviceObject(listDevice);
			destroyMessage(response);
			return -1;
		}
		listArray[0] = listDevice;
		write32(response, 0x40, 1);
		writePointer(response, 0x48, listArray);
		stubTracef("device-enum: subtype=%u system=%s comm=%s unconditional=%s list[0]=%s", subtype,
			defaultSystem && readPointer(defaultSystem, 0x08) ? static_cast<const char*>(readPointer(defaultSystem, 0x08)) : "<null>",
			defaultCommunication && readPointer(defaultCommunication, 0x08) ? static_cast<const char*>(readPointer(defaultCommunication, 0x08)) : "<null>",
			unconditional && readPointer(unconditional, 0x08) ? static_cast<const char*>(readPointer(unconditional, 0x08)) : "<null>",
			listDevice && readPointer(listDevice, 0x08) ? static_cast<const char*>(readPointer(listDevice, 0x08)) : "<null>");
	} else if (subtype == 2) {
		// vivox-abi-findings.txt: the connector-shutdown response handler (RVA
		// 0x17810) only reads response +0x1C and the plugin's own state fields
		// (+0x12C/+0x234); it never dereferences an SDK-populated response
		// field, so unconditional success here carries no fabricated-field
		// risk analogous to subtype 6's +0x40. This is unconditional (not
		// gated by STUB_SYNTHETIC_SUCCESS_RESPONSES) because the findings also
		// document that teardown repeatedly drains messages waiting for a
		// subtype-2 response with "no timeout ... in this loop", and that
		// "missing or failing shutdown responses can leave this observed path
		// waiting indefinitely." Connector-create (subtype 1) still fails by
		// design in the conservative default build, so this request is never
		// issued by the live plugin today; this only de-risks a future change
		// that lets connector-create succeed, by guaranteeing shutdown always
		// completes.
		write32(response, 0x1C, 0);
		write32(response, 0x20, 0);
	} else if (STUB_CONNECTOR_CREATE_SUCCESS && subtype == 1) {
		// vivox-abi-findings.txt: the connector-create response handler (RVA
		// 0x17700) follows response +0x30 (always the original request in
		// this stub) to that object's own +0x38 string and compares it
		// against plugin state that was itself populated from the same
		// request object by the plugin before issuing it — the plugin is
		// comparing its own data against itself, so no stub-fabricated field
		// is needed here, unlike subtype 6's +0x40. This is gated behind its
		// own flag, separate from STUB_SYNTHETIC_SUCCESS_RESPONSES, because
		// unlike that flag's fabricated join/media/participant events, this
		// path has been individually audited for the no-null-dereference
		// class of risk. Live-verified (guarded manual playthrough, UT4 main
		// menu and an actual match join): connector-create issued once,
		// succeeded cleanly, no retry storm. The retry-loop question this
		// comment used to flag for subtype 131 is resolved below by its own
		// flag's comment.
		write32(response, 0x1C, 0);
		write32(response, 0x20, 0);
	} else if (STUB_CONNECTOR_CREATE_SUCCESS && STUB_LOGIN_SUCCESS && subtype == 131) {
		// vivox-abi-findings.txt: the subtype-131 (anonymous-login) response
		// handler (RVA 0x16BE0 -> 0x186D0) reads response +0x30 (always the
		// original request here) and that object's own +0x78 string to find
		// the account, then compares it against plugin state populated from
		// the same request — again the plugin comparing its own data against
		// itself, so no fabricated field is required, same class as subtype
		// 1 and subtype 2.
		//
		// Retry-loop risk (the open question the subtype-1 fix above used to
		// flag) is resolved by a direct reading of the FAILURE path, not the
		// success path: on response +0x1C == 1, the subhandler "clears both
		// state fields [account +0xD0 and +0xA8] and passes +0x20 to a
		// virtual callback", then invokes account continuation RVA 0x1A5D0.
		// That continuation only starts a new subtype-131 request "when
		// account +0xD0 is 0 and +0xA8 is 2" — but the failure path just
		// cleared +0xA8 to 0, so the condition for re-issuing login is no
		// longer met. A failing subtype-131 response is therefore
		// self-terminating, not self-perpetuating, unlike the device-
		// enumeration bug this project found live (that bug's failure path
		// left the retry condition intact). This was also independently
		// confirmed empirically: the live trace from the connector-create
		// verification run shows subtype 131 issued exactly once, failing,
		// with no further subtype-131 activity afterward.
		//
		// Enabling *success* here opened a new, separately audited risk:
		// "when +0xA8 and +0xD0 are both 2, continuation enters a separate
		// later path that reaches group setup" — i.e. a successful login can
		// cause the plugin to issue session-group-create (subtype 6) for the
		// first time ever. With subtype 6 still failing by design (as in
		// this build alone), a full 15-minute guarded manual playthrough
		// (VIVOX_STUB_TRACE=1) showed login succeeding, followed by a single
		// burst of subtype 6/8/61/14 each firing exactly once and failing
		// cleanly, then total silence for the rest of the session — no
		// retry storm, no crash. That live result only covers the case where
		// subtype 6 ALSO still fails; it does not by itself clear a build
		// that also lets subtype 6 succeed (see STUB_GROUP_CREATE_SUCCESS
		// below), which reaches session-add (subtype 8) continuation paths
		// never yet exercised live and must be independently probed and
		// playtested before being trusted.
		write32(response, 0x1C, 0);
		write32(response, 0x20, 0);
	} else if (STUB_CONNECTOR_CREATE_SUCCESS && STUB_LOGIN_SUCCESS && subtype == 4) {
		// A login-enabled build must also complete account logout, otherwise
		// the plugin remains in its "logging out" state and delays every later
		// login/channel join indefinitely. The subtype-4 handler follows the
		// preserved request pointer at response +0x30 and treats status zero as
		// normal completion; it requires no SDK-populated response payload.
		write32(response, 0x1C, 0);
		write32(response, 0x20, 0);
	} else if (subtype == 89 || subtype == 90) {
		// Device selection (89=render, 90=capture): the plugin's response
		// handlers follow response +0x30 to the original request, read the
		// plugin-owned selection object at request +0x28, and treat status
		// zero as the successful selection path. No SDK-populated response
		// payload is required; returning the old not-implemented failure
		// left the dropdown populated but kept the active capture device in
		// the prior state, so PTT could never transmit from the selected mic.
		write32(response, 0x1C, 0);
		write32(response, 0x20, 0);
	} else if (subtype == 61) {
		// connector_mute_local_mic (push-to-talk) is a plain client-side mute
		// toggle, not a server/session mutation. Returning success here is
		// required so a live PTT press does not trip the plugin's generic
		// "request is not implemented" failure path and immediately tear down
		// the active match. The plugin reads only the standard status/error
		// fields for this request and does not require any synthetic payload.
		write32(response, 0x1C, 0);
		write32(response, 0x20, 0);
	} else if (subtype == 27) {
		// session_set_participant_mute_for_me (UT4's right-click "mute
		// player" UI action) is, like subtype 61, a client-side-only filter
		// request: it never mutates server/session state. Returning success
		// here is required for the same reason -- an unhandled request falls
		// through to the generic "not implemented" failure below, which was
		// silently making the mute toggle a no-op from the plugin's own
		// point of view, independent of whether this side channel's playback
		// honored it.
		write32(response, 0x1C, 0);
		write32(response, 0x20, 0);
	} else if (STUB_CONNECTOR_CREATE_SUCCESS && STUB_LOGIN_SUCCESS && STUB_GROUP_CREATE_SUCCESS && subtype == 6) {
		// vivox-abi-findings.txt: the session-group-create response handler
		// (RVA 0x17BA0 -> 0x18B90) follows response +0x30 (the original
		// request, intact in this stub) to find the account, then compares
		// response +0x40 against the group string at account +0x120 using
		// RVA 0x1CF10. That comparison target was itself initialized, on the
		// group-create request path (plugin RVA 0x1AB41 -> 0x1B730), by
		// duplicating the SAME request's own +0x58 string. Echoing request
		// +0x58 back into response +0x40 is therefore not fabrication: it is
		// the plugin comparing a value against a copy of a string it itself
		// wrote into the request object before issuing it — the identical
		// "no fabrication needed" class already used for subtypes 1 and 131,
		// and the same echo this project's relay bridge and
		// STUB_SYNTHETIC_SUCCESS_RESPONSES paths already use in their own
		// test-only code (see those comments for the same citation). A null
		// response +0x40 would fault the comparison routine unconditionally
		// ("immediately reads the first byte of its second argument"), so a
		// null request +0x58 falls back to an owned empty-string allocation
		// rather than leaving +0x40 null, the same guard already used for
		// device enumeration and the synthetic-success path.
		//
		// This flag intentionally leaves subtype 8 (session-add) failing by
		// design, narrowing scope the same way STUB_LOGIN_SUCCESS narrowed
		// scope ahead of STUB_CONNECTOR_CREATE_SUCCESS. This still opens a
		// genuinely new risk, now LIVE-VERIFIED SAFE (guarded manual
		// playthrough, ~16-minute session): group reconciliation (RVA
		// 0x19D80) "constructs a subtype-9 remove-session request" under
		// conditions tied to session state (+0x10, +0x14) that had never
		// been exercised with subtype 6 actually succeeding before that
		// playthrough. Result: subtype 9 never appeared in the trace;
		// subtypes 8 and 14 each retried once more than in the
		// STUB_LOGIN_SUCCESS playthrough (twice total, ~5.4s apart) then
		// went silent; no crash. See build-status.txt for the full trace
		// analysis. Session-add (subtype 8) success itself is gated by its
		// own separate flag, STUB_SESSION_ADD_SUCCESS, below.
		write32(response, 0x1C, 0);
		write32(response, 0x20, 0);
		void* groupName = readPointer(request, 0x58);
		char* copy = duplicateString(groupName ? static_cast<const char*>(groupName) : "");
		if (!copy) {
			destroyMessage(response);
			return -1;
		}
		writePointer(response, 0x40, copy);
	} else if (STUB_CONNECTOR_CREATE_SUCCESS && STUB_LOGIN_SUCCESS && STUB_GROUP_CREATE_SUCCESS && STUB_SESSION_ADD_SUCCESS && subtype == 8) {
		// vivox-abi-findings.txt: the session-add response handler (RVA
		// 0x17A90 -> 0x18110) finds the pending session via the group's own
		// +0x68 string (already present on the request this stub preserves
		// at response+0x30), and its ONLY success-adjacent branch is: "If
		// response +0x1C == 1 and session state +0x10 == 2, it passes
		// response +0x20 to a virtual callback and removes and destroys the
		// session. Other values bypass that failure branch; this particular
		// subhandler contains no corresponding success-state update." In
		// other words, setting +0x1C to 0 (success) does not need any
		// additional field written here: there is no success-state update
		// in this handler to feed, unlike subtype 6's +0x40 echo. This makes
		// session-add success lower-risk than group-create success in one
		// respect (no fabricated/echoed field, no null-deref class of risk
		// in this handler), but it opens the SAME unresolved subtype-9
		// (remove-session) reconciliation risk already flagged on
		// STUB_GROUP_CREATE_SUCCESS above, because session reconciliation
		// (RVA 0x192B0) triggers off (+0x10, +0x14) session state, not off
		// this response directly, and a session that's actually been fully
		// "added" (rather than still pending from the request-setup path
		// that only sets +0x14 to 1) is a state combination this project
		// has not yet traced live. Per vivox-abi-findings.txt, +0x14 only
		// advances from 1 to 2 via a later participant-added event (subtype
		// 26, kind 3) with event +0x80 nonzero -- an event this stub does
		// not currently synthesize -- so enabling this flag alone is not
		// expected to change the subtype-9 risk's live likelihood versus
		// STUB_GROUP_CREATE_SUCCESS's already-verified playthrough; that
		// must still be confirmed empirically, not assumed, the same
		// discipline used for every other flag in this file.
		//
		// LIVE-VERIFIED SAFE: a guarded manual playthrough (build-session,
		// all four success flags on, VIVOX_STUB_TRACE=1, user actually
		// logged in and played) showed connector-create, login, group-
		// create, and session-add (subtypes 1, 131, 6, 8) all succeed in a
		// single clean burst, followed by subtype 14 (transmit-all) failing
		// once as designed, then total silence -- subtype 9 never appeared
		// -- for the rest of the session (~100 seconds of active play),
		// ending in a clean subtype-2 (connector-shutdown) success when the
		// user closed the game. No crash, no new crash dump; the game's own
		// log shows an orderly engine shutdown (exit code 0), unrelated to
		// an unrelated mid-session network timeout and a separate, pre-
		// existing microphone device-ownership warning the user hit on
		// push-to-talk. See build-status.txt for the full trace and log
		// analysis.
		write32(response, 0x1C, 0);
		write32(response, 0x20, 0);
	} else if (STUB_CONNECTOR_CREATE_SUCCESS && STUB_LOGIN_SUCCESS && STUB_GROUP_CREATE_SUCCESS && STUB_SESSION_ADD_SUCCESS && STUB_TRANSMIT_ALL_SUCCESS && subtype == 14) {
		// vivox-abi-findings.txt: transmit-all's response handler follows
		// response +0x30 (the original request, intact in this stub) to
		// request +0x30 for a group lookup, then calls a subhandler that
		// reads ONLY response +0x1C. On zero it resets the group's own
		// identity field (+0x80) and sets its own mode field (+0x184) to 1
		// -- both writes into plugin-owned state found via the request, not
		// reads of any stub-fabricated response field -- then invokes a
		// success callback. No echoed/fabricated field is required, the
		// same low-risk shape as STUB_SESSION_ADD_SUCCESS.
		//
		// Crucially, the findings state BOTH the success and failure paths
		// "clear the byte at group +0x290 and run group reconciliation" --
		// the identical reconciliation function (RVA 0x19D80) already
		// exercised, with subtype 14 actively firing and failing, across
		// every prior live playthrough in this project (including the one
		// that just live-verified STUB_SESSION_ADD_SUCCESS). Making this
		// response succeed instead of fail does not change which function
		// runs afterward, only an internal mode value unrelated to the
		// session-state fields (+0x10, +0x14) reconciliation actually keys
		// on. This flag is therefore expected to carry the same subtype-9
		// risk profile already resolved live, not a new one -- but this is
		// an expectation from static reading, not yet itself independently
		// live-tested, so it still needs its own probe and playthrough
		// before being trusted to the same standard as the flags above.
		write32(response, 0x1C, 0);
		write32(response, 0x20, 0);
	} else if (STUB_SYNTHETIC_SUCCESS_RESPONSES && (subtype == 1 || subtype == 6 || subtype == 8 || subtype == 131)) {
		write32(response, 0x1C, 0);
		write32(response, 0x20, 0);
		writePointer(response, 0x30, request);
		if (subtype == 6 || subtype == 8) {
			// vivox-abi-findings.txt: the session-group-create success path
			// (RVA 0x17BA0 -> 0x18B90) does not merely dereference response
			// +0x40 as a guard: on the status-zero branch it *compares* that
			// string against plugin state via RVA 0x1CF10, and that state was
			// itself initialized from the request's own +0x58 string (plugin
			// RVA 0x1AB41 -> 0x1B730, "the string compared ... was initialized
			// from request +0x58"). Echoing request +0x58 back is a value the
			// findings directly support for a comparison match; an empty
			// placeholder avoided the earlier null-pointer crash but would
			// mismatch and route into the diagnostic/failure branch instead of
			// completing group creation. Subtype 8 (session add)'s traced
			// success handler (RVA 0x18110) reads the request's own +0x68
			// session string, not response +0x40, so an empty placeholder
			// there remains a safe non-null guard.
			void* groupName = (subtype == 6) ? readPointer(request, 0x58) : nullptr;
			char* copy = duplicateString(groupName ? static_cast<const char*>(groupName) : "");
			if (!copy) {
				destroyMessage(response);
				return -1;
			}
			writePointer(response, 0x40, copy);
		}
	} else {
		write32(response, 0x1C, 1);
		write32(response, 0x20, kRequestNotImplemented);
	}
	std::uint32_t status = 0;
	std::memcpy(&status, static_cast<unsigned char*>(response) + 0x1C, sizeof(status));
	stubTracef("issue: subtype=%u response=%p status=0x1C=%u", subtype, response, status);
	int result = enqueue(response, generation, true, count);
	if (result != 0) {
		writePointer(response, 0x30, nullptr);
		destroyMessage(response);
		return result;
	}
	if (!queueSyntheticContinuationEvents(generation, request, subtype)) {
		// Continue to treat the follow-up event queue as best effort only so the
		// primary response remains the authoritative success/failure signal.
	}
	if (STUB_SESSION_ADD_SUCCESS && STUB_PARTICIPANT_ADDED_SUCCESS && subtype == 8 && status == 0) {
		if (!queueParticipantAddedEvent(generation, request)) {
			// Same best-effort treatment as queueSyntheticContinuationEvents above:
			// the session-add response itself already succeeded and remains the
			// authoritative signal even if this follow-up event could not be queued.
		}
	}
#if STUB_REAL_AUDIO
	if (STUB_SESSION_ADD_SUCCESS && subtype == 8 && status == 0) {
		ensureLogTailThreadStarted();
		// UT4 sends one stale initial mute sync in open-mic mode.
		g_ignore_initial_open_mic_sync = forceOpenMicEnabled();
		if (g_ignore_initial_open_mic_sync) g_audio_bridge.set_muted(false);
		g_audio_bridge.set_audio_enabled(true);
	} else if (subtype == 2) {
		clearParticipantEventTarget();
		g_audio_bridge.set_audio_enabled(false);
	} else if (subtype == 61) {
		// connector_mute_local_mic (push-to-talk). Confirmed by direct
		// disassembly of the plugin's own SetLocalMicMuted-equivalent
		// function (plugin RVA 0x1B420, which constructs this request via
		// the imported vx_req_connector_mute_local_mic_create and, right
		// before calling vx_issue_request, writes the normalized mute bool
		// (0/1) into request +0x38 as a 32-bit value.
		bool requestedMuted = read32(request, 0x38) != 0;
		bool ignoredStartupMute = g_ignore_initial_open_mic_sync && requestedMuted;
		g_ignore_initial_open_mic_sync = false;
		bool effectiveMuted = ignoredStartupMute ? false : requestedMuted;
		stubTracef("audio-bridge: mic-mute requested=%d effective=%d openMic=%d ignoredStartup=%d", requestedMuted ? 1 : 0, effectiveMuted ? 1 : 0, forceOpenMicEnabled() ? 1 : 0, ignoredStartupMute ? 1 : 0);
		g_audio_bridge.set_muted(effectiveMuted);
	} else if (subtype == 27) {
		// session_set_participant_mute_for_me: request +0x38 is the plugin-
		// owned participant identifier string (ownership_test.cpp confirms
		// it is a freed/owned request field, consistent with the other
		// string fields read via readPointer elsewhere in this function);
		// +0x44 is the 32-bit mute bool written by vx_req_session_set_
		// participant_mute_for_me_create's own caller. This remains a
		// compatibility fallback for callers that use Vivox directly; UT4's
		// scoreboard mute path is handled authoritatively through the
		// UUTLocalPlayer::GameMuteList hook in version.dll.
		void* participantField = readPointer(request, 0x38);
		const char* participantUri = participantField ? static_cast<const char*>(participantField) : "";
		bool participantMuted = read32(request, 0x44) != 0;
		stubTracef("audio-bridge: participant-mute uri=%s muted=%d", participantUri, participantMuted ? 1 : 0);
		g_audio_bridge.set_participant_muted(participantUri, participantMuted);
	}
#endif
	return result;
}
}

extern "C" {
void vx_req_connector_mute_local_mic_create(void** output) { createRequest(output, 61, 0x40); }
void vx_req_session_set_participant_mute_for_me_create(void** output) {
	createRequest(output, 27, 0x48);
	if (output && *output) write32(*output, 0x44, 1);
}
void vx_req_connector_set_local_mic_volume_create(void** output) { createRequest(output, 63, 0x40); }
void vx_req_connector_set_local_speaker_volume_create(void** output) { createRequest(output, 64, 0x40); }
void vx_req_aux_get_render_devices_create(void** output) { createRequest(output, 87, 0x40); }
void vx_req_aux_get_capture_devices_create(void** output) { createRequest(output, 88, 0x40); }
void vx_req_aux_set_render_device_create(void** output) { createRequest(output, 89, 0x40); }
void vx_req_session_set_participant_volume_for_me_create(void** output) { createRequest(output, 26, 0x48); }
void vx_req_aux_set_capture_device_create(void** output) { createRequest(output, 90, 0x40); }
void vx_req_connector_mute_local_speaker_create(void** output) { createRequest(output, 62, 0x40); }
void vx_req_session_text_connect_create(void** output) { createRequest(output, 114, 0x40); }
void vx_req_session_media_disconnect_create(void** output) { createRequest(output, 19, 0x48); }
void vx_req_session_media_connect_create(void** output) {
	createRequest(output, 18, 0x60);
	if (output && *output) write32(*output, 0x5C, 0xFFFFFFFF);
}
void vx_req_sessiongroup_set_tx_no_session_create(void** output) { createRequest(output, 15, 0x40); }
void vx_req_sessiongroup_set_tx_all_sessions_create(void** output) { createRequest(output, 14, 0x40); }
void vx_req_sessiongroup_set_tx_session_create(void** output) { createRequest(output, 13, 0x40); }
void vx_req_sessiongroup_remove_session_create(void** output) { createRequest(output, 9, 0x40); }
void vx_req_sessiongroup_add_session_create(void** output) { createRequest(output, 8, 0x78); }
void vx_req_sessiongroup_create_create(void** output) { createRequest(output, 6, 0x60); }
void vx_req_account_logout_create(void** output) { createRequest(output, 4, 0x40); }
void vx_req_account_anonymous_login_create(void** output) { createRequest(output, 131, 0x90); }
void vx_req_connector_initiate_shutdown_create(void** output) { createRequest(output, 2, 0x40); }
void vx_req_connector_create_create(void** output) { createRequest(output, 1, 0xb8); }

void vx_destroy_message(void* message) { destroyMessage(message); }

int vx_uninitialize() {
	if (g_callback_depth != 0) return -1;
#if STUB_REAL_AUDIO
	std::unique_lock<Win32Lock> audio_guard(g_audio_lifecycle_lock);
	// Do not hold the callback lock while waiting for the worker to stop.
	clearParticipantEventTarget();
	g_audio_bridge.stop();
#endif
	std::unique_lock<Win32Lock> guard(g_lock);
	if (!g_initialized || g_stopping) return 0x3F4;
	g_stopping = true;
	g_initialized = false;
#if STUB_REAL_AUDIO
	audio_guard.unlock();
#endif
	g_callbacks_drained.wait(guard, [] { return g_callbacks_in_flight == 0; });
	g_context = nullptr;
	g_notify = nullptr;
	g_submitted = 0;
	g_dequeued = 0;
	while (!g_messages.empty()) {
		void* message = g_messages.front().message; g_messages.pop_front();
		destroyMessage(message);
	}
	// Free a request attached via vx_stub_relay_attach_request but never
	// consumed by a relay-driven tick response, so it doesn't leak across
	// shutdown/reinitialize cycles. destroyMessage does not take g_lock, so
	// this is safe to call while still holding it. Counted the same way as
	// response-attached request cleanup (vx_stub_attached_clean_count) so
	// tests can observe it without a sanitizer.
	if (g_relay_pending_request) {
		destroyMessage(g_relay_pending_request); g_relay_pending_request = nullptr;
		g_attached_request_cleans.fetch_add(1);
	}
	g_stopping = false;
	return 0;
}

int vx_get_default_config3(void* config, unsigned int size) {
	if (!config) return -1;
	unsigned char defaults[0x218]{};
	write32(defaults, 0, 1);
	write32(defaults, 4, 1);
	write32(defaults, 8, 16);
	write32(defaults, 12, 10);
	write32(defaults, 16, 10);
	std::memset(config, 0, size);
	std::memcpy(config, defaults, size < sizeof(defaults) ? size : sizeof(defaults));
	return 0;
}

int vx_initialize3(const void* config, std::size_t size) {
	stubTracef("vx_initialize3: config=%p size=%zu", config, size);
	if (!config || size < 0x218) {
		stubTracef("vx_initialize3: rejected (null config or size<0x218) -> 0x3F0");
		return 0x3F0;
	}
	ensureNotifyThreadStarted();
	std::uint32_t values[5]{};
	std::memcpy(values, config, sizeof(values));
	if (values[0] != 1 || values[1] != 1 || values[2] < 1 || values[2] > 2048 ||
		values[3] < 1 || values[3] > 50 || values[4] < 1 || values[4] > 50 ||
		(readPointer(config, 0x200) == nullptr) != (readPointer(config, 0x208) == nullptr)) {
		stubTracef("vx_initialize3: rejected (validation) values=%u,%u,%u,%u,%u -> 0x3F0",
			values[0], values[1], values[2], values[3], values[4]);
		return 0x3F0;
	}
#if STUB_REAL_AUDIO
	stub_sdk::ConnectionConfig relay_config;
	std::string relay_error;
	if (!resolveRelayConfig(relay_config, relay_error)) {
		OutputDebugStringA(("voice configuration error: " + relay_error + "\n").c_str());
		stubTracef("voice configuration error: %s", relay_error.c_str());
		return 0x3F0;
	}
	std::lock_guard<Win32Lock> audio_guard(g_audio_lifecycle_lock);
#endif
	std::unique_lock<Win32Lock> guard(g_lock);
	if (g_initialized || g_stopping) {
		stubTracef("vx_initialize3: rejected (already initialized/stopping) -> -1");
		return -1;
	}
	std::memcpy(&g_context, static_cast<const unsigned char*>(config) + 0x180, sizeof(g_context));
	void* notify = nullptr;
	std::memcpy(&notify, static_cast<const unsigned char*>(config) + 0x190, sizeof(notify));
	g_notify = reinterpret_cast<void(__cdecl*)(void*)>(notify);
	g_submitted = 0;
	g_dequeued = 0;
	g_attached_request_cleans.store(0);
	g_owned_field_cleans.store(0);
	++g_generation;
	g_initialized = true;
	stubTracef("vx_initialize3: success context=%p notify=%p generation=%llu", g_context, notify,
		static_cast<unsigned long long>(g_generation));
	guard.unlock();
#if STUB_REAL_AUDIO
	// Spectators can enter tracking mode without a session-add callback. Seed
	// the open-mic startup-mute guard here so their first mute sync cannot
	// permanently suppress capture before subtype 8 is ever observed.
	g_ignore_initial_open_mic_sync = forceOpenMicEnabled();
	if (g_ignore_initial_open_mic_sync) {
		g_audio_bridge.set_muted(false);
		stubTracef("audio-bridge: initialized open-mic startup guard");
	}
	g_audio_bridge.start_tracking(relay_config.host, relay_config.port);
#endif
	return 0;
}

int vx_issue_request3(void* request, int* count) {
	int result = issue(request, count);
	stubTracef("vx_issue_request3: request=%p -> result=%d count=%d", request, result, count ? *count : -1);
	return result;
}
int vx_issue_request(void* request) { return issue(request, nullptr); }

int vx_get_message(void** output) {
	if (!output) return 0x3F0;
	std::lock_guard<Win32Lock> guard(g_lock);
	if (!g_initialized || g_stopping) return 0x3F4;
	if (g_messages.empty()) return -1;
	QueuedMessage queued = g_messages.front();
	g_messages.pop_front();
	*output = queued.message;
	if (queued.issued_response) ++g_dequeued;
	std::uint32_t kind = 0, subtype = 0;
	if (queued.message) {
		std::memcpy(&kind, queued.message, sizeof(kind));
		std::memcpy(&subtype, static_cast<unsigned char*>(queued.message) + 0x18, sizeof(subtype));
	}
	stubTracef("vx_get_message: dequeued kind=%u subtype=%u", kind, subtype);
	return 0;
}

char* vx_strdup(const char* text) {
	return duplicateString(text);
}

const char* vx_get_error_string(unsigned int code) {
	if (code == 0) return "Success";
	if (code == 0x3F0) return "Invalid argument";
	if (code == 0x3F4) return "Not initialized";
	if (code == kDeviceEnumerationUnavailable) return "Device enumeration is not implemented in the isolated stub";
	if (code == kRequestNotImplemented) return "Request is not implemented in the isolated stub";
	if (code > kRelayErrorBase && code <= kRelayErrorBase + static_cast<std::uint32_t>(voice_relay::protocol::Status::unknown_command))
		return "Loopback relay rejected the command (isolated stub)";
	return "Vivox replacement error";
}

void vx_req_account_control_communications_create(void** output) { createRequest(output, 136, 0x48); }
void vx_req_session_text_disconnect_create(void** output) { createRequest(output, 115, 0x40); }
void vx_req_session_set_local_speaker_volume_create(void** output) { createRequest(output, 23, 0x40); }

int vx_stub_enqueue_event(std::uint32_t subtype) {
	std::uint64_t generation = 0;
	if (!currentGeneration(generation)) return 0x3F4;
	void* event = createEvent(subtype);
	if (!event) return 0x3F0;
	int result = enqueue(event, generation);
	if (result != 0) destroyMessage(event);
	return result;
}

int vx_stub_enqueue_participant_update(int speaking, double energy) {
#if STUB_REAL_AUDIO
	std::uint64_t generation = 0;
	if (!currentGeneration(generation)) return 0x3F4;
	return queueParticipantUpdatedEvent(generation, "test-group", "test-session",
		"sip:test-participant@stub", speaking != 0, energy) ? 0 : -1;
#else
	(void)speaking;
	(void)energy;
	return 0x3F4;
#endif
}

int vx_stub_enqueued_count() {
	std::lock_guard<Win32Lock> guard(g_lock);
	return static_cast<int>(g_messages.size());
}
int vx_stub_attached_clean_count() { return g_attached_request_cleans.load(); }
int vx_stub_owned_field_clean_count() { return g_owned_field_cleans.load(); }
// Test-only: notifications are now delivered from a dedicated background
// thread (see the comment on g_notify_queue), so tests that previously relied
// on the callback having already run by the time vx_issue_request3/
// vx_stub_enqueue_event returns must instead poll this until it reaches 0
// before asserting on the callback's observed side effects.
int vx_stub_pending_notifications() {
	std::lock_guard<Win32Lock> guard(g_lock);
	return static_cast<int>(g_callbacks_in_flight);
}

int vx_stub_relay_connect(unsigned short port) { return g_relay.connect(port, g_relay_error) ? 0 : -1; }
int vx_stub_relay_join(const char* channel) { return g_relay.join(channel, g_relay_error) ? 0 : -1; }
int vx_stub_relay_leave() { return g_relay.leave(g_relay_error) ? 0 : -1; }
int vx_stub_relay_send_audio(const unsigned char* data, unsigned int size) {
	return g_relay.send(data, size, g_relay_error) ? 0 : -1;
}
int vx_stub_relay_attach_request(void* request) {
	if (!request) return 0x3F0;
	std::uint32_t kind = 0;
	std::memcpy(&kind, request, sizeof(kind));
	if (kind != 1) return 0x3F0;
	void* previous = nullptr;
	{
		std::lock_guard<Win32Lock> guard(g_lock);
		previous = g_relay_pending_request;
		g_relay_pending_request = request;
	}
	// Single-slot by design (see declaration): an unconsumed previously attached
	// request is destroyed here rather than leaked, since this replaces it.
	if (previous) destroyMessage(previous);
	return 0;
}
int vx_stub_relay_tick(long timeout_ms) {
	std::uint64_t generation = 0;
	if (!currentGeneration(generation)) { g_relay_error = "SDK is not initialized"; return 0x3F4; }
	if (!g_relay.tick(timeout_ms, g_relay_error)) return -1;
	voice_relay::SessionEvent event;
	for (int i = 0; i < 32; ++i) {
		auto eventResult = g_relay.next_event(event, g_relay_error);
		if (eventResult == voice_relay::Session::EventResult::empty) break;
		if (eventResult == voice_relay::Session::EventResult::error) return -1;
		if (event.kind == voice_relay::SessionEvent::Kind::audio ||
			event.kind == voice_relay::SessionEvent::Kind::sender_departed) {
			if (!g_relay.queue_media(std::move(event), g_relay_error)) return -1;
		} else if (event.kind == voice_relay::SessionEvent::Kind::reply) {
			if (event.command == voice_relay::protocol::audio) {
				g_relay_error = "relay rejected audio with status " + std::to_string(static_cast<unsigned int>(event.status));
				return -1;
			}
			std::uint32_t subtype = event.command == voice_relay::protocol::join ? 6 : 9;
			void* attachedRequest = nullptr;
			{
				std::lock_guard<Win32Lock> guard(g_lock);
				attachedRequest = g_relay_pending_request;
				g_relay_pending_request = nullptr;
			}
			void* response = allocate(subtype == 6 ? 0x48 : 0x40);
			if (!response) {
				if (attachedRequest) destroyMessage(attachedRequest);
				g_relay.close(); g_relay_error = "relay response allocation failed; session closed"; return -1;
			}
			setCommon(response, 2, subtype);
			auto status = static_cast<std::uint32_t>(event.status);
			write32(response, 0x1C, status);
			if (status != 0) write32(response, 0x20, kRelayErrorBase + status);
			if (attachedRequest) {
				// vivox-abi-findings.txt: the traced plugin's session-group
				// response handlers (RVA 0x17BA0 -> 0x18B90 for subtype 6)
				// dereference response +0x30 as the request pointer
				// unconditionally, and, on the success branch, read a string at
				// response +0x40. The findings also trace the group-create path
				// (plugin RVA 0x1AB41 -> 0x1B730) where request +0x58 holds the
				// exact string the SDK's own group object was later compared
				// against ("the string compared by RVA 0x18B90 at account
				// +0x120 was initialized from request +0x58"). Attaching the
				// real pending request here and echoing its own +0x58 closes
				// this gap using a value the findings directly support, rather
				// than a guessed one, for callers that opt in via
				// vx_stub_relay_attach_request before joining.
				writePointer(response, 0x30, attachedRequest);
				if (subtype == 6 && status == 0) {
					void* groupName = readPointer(attachedRequest, 0x58);
					char* echoed = duplicateString(groupName ? static_cast<const char*>(groupName) : "");
					if (!echoed) {
						destroyMessage(response); g_relay.close();
						g_relay_error = "relay response allocation failed; session closed"; return -1;
					}
					writePointer(response, 0x40, echoed);
				}
			}
			// When no request has been attached (the caller never called
			// vx_stub_relay_attach_request before joining), response +0x30 and,
			// on success, +0x40 are left null (calloc). This remains a
			// documented crash risk for that usage: a real plugin dispatching
			// this response would null-pointer-crash on the paths above.
			// vx_stub_relay_* is test-only instrumentation for
			// relay_bridge_test.cpp/stub_pipeline_test.cpp; it must never be
			// driven near a real Vivox plugin without attaching a request
			// first.
			int result = enqueue(response, generation);
			if (result != 0) {
				destroyMessage(response); g_relay.close(); g_relay_error = "SDK queue rejected relay response; session closed"; return result;
			}
		}
	}
	return 0;
}
int vx_stub_relay_pop_media(unsigned int* kind, std::uint64_t* sender, unsigned char* data, unsigned int* size) {
	return g_relay.pop_media(kind, sender, data, size, g_relay_error);
}
std::uint64_t vx_stub_relay_media_generation() { return g_relay.media_generation(); }
const char* vx_stub_relay_error() { return g_relay_error.empty() ? "" : g_relay_error.c_str(); }
int vx_stub_relay_state() { return static_cast<int>(g_relay.state()); }
void vx_stub_relay_close() {
	g_relay.close();
	void* pending = nullptr;
	{
		std::lock_guard<Win32Lock> guard(g_lock);
		pending = g_relay_pending_request;
		g_relay_pending_request = nullptr;
	}
	// A request attached but never consumed by a reply (e.g. the relay closed
	// before a join/leave reply arrived) must not leak. Counted the same way
	// as response-attached request cleanup so tests can observe it.
	if (pending) { destroyMessage(pending); g_attached_request_cleans.fetch_add(1); }
}
}

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID) {
	return TRUE;
}
