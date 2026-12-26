// Standalone "trusted observer" bridge for authoritative team-color voice
// routing. See relay/README.txt's observer section and relay/server.h's
// issue_observer_challenge/verify_observer_ticket for the server side of
// this protocol, and relay/observer_snapshot.h for the exact wire format
// implemented below.
//
// Without an observer attached, the relay fails closed: all team-bearing
// (red/blue) audio is rejected with team_unverified and only legacy
// free-for-all audio passes (see relay/verified_roster.h, relay/server.h).
// This tool is what actually lets the relay trust a real match roster: it
// repeatedly samples a locally running UT4 client's game state (via the
// reverse-engineered tools/Get-UT4RosterSnapshot.ps1 memory reader) and
// feeds it to the relay's dedicated observer port, authenticated with a
// ticket for a server-configured VIVOX_OBSERVER_ACCOUNT_ID.
//
// IMPORTANT -- this is a real trust decision, not a mechanical wiring step.
// Get-UT4RosterSnapshot.ps1 deliberately marks its own output
// "diagnosticOnly": true: it is pinned to exact game-binary hashes and
// hardcoded memory offsets, and it throws rather than guesses on anything
// inconsistent, but it was never an officially supported data source, and a
// future game patch can silently break (not just degrade) it. This tool
// refuses to run unless the operator explicitly opts in with
// VIVOX_OBSERVER_ACKNOWLEDGE_DIAGNOSTIC_SOURCE=1, so that choice is always
// a conscious one made by whoever deploys it.
//
// The observer authenticates as a dedicated UT4 account, never the ticket
// service's signing secret: enroll that account once with voice_login.exe
// exactly like any player (ideally under a Windows account used for nothing
// else -- it shares the same per-user DPAPI ticket cache as voice_login.exe,
// so running this alongside an active player on the same Windows account
// would make them overwrite each other's cached credentials), then set the
// relay's VIVOX_OBSERVER_ACCOUNT_ID to that account's id and point this tool
// at the relay's observer port.
//
// Usage:
//   observer_client.exe <relay-host> <observer-port> <ut4-process-id>
//       [--interval-ms N] [--roster-script <path>] [--max-sample-age-ms N]
//
// Build (same pattern as the rest of tools/ and relay/):
//   cl /nologo /EHsc /std:c++17 observer_client.cpp ws2_32.lib bcrypt.lib crypt32.lib /Fe:observer_client.exe
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include "../relay/client.h"
#include "../relay/protocol.h"
#include "../relay/ticket.h"
#include "../relay/ticket_store.h"
#include "../relay/secure_transport.h"
#include "../ticket_service/text_util.h"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace voice_relay;
namespace p = voice_relay::protocol;

namespace {

constexpr int kDefaultIntervalMs = 750;
constexpr int kDefaultMaxSampleAgeMs = 2500;

struct RosterMember {
	AccountId account{};
	std::uint8_t color = 0; // 1 = red, 2 = blue, matching relay/verified_roster.h
};

struct RosterSample {
	bool valid = false;
	std::string room;
	std::vector<RosterMember> members;
	ULONGLONG sampled_at_ms = 0;
};

std::string default_roster_script_path() {
	char module_path[MAX_PATH]{};
	const DWORD length = GetModuleFileNameA(nullptr, module_path, MAX_PATH);
	if (length == 0 || length >= MAX_PATH) return {};
	std::string path(module_path, length);
	const std::size_t slash = path.find_last_of("\\/");
	if (slash == std::string::npos) return {};
	return path.substr(0, slash + 1) + "Get-UT4RosterSnapshot.ps1";
}

// Captures the roster script's stdout. $ErrorActionPreference = 'Stop' in
// the script means any thrown diagnostic failure (hash mismatch, torn read,
// etc.) surfaces as a non-zero exit code here, which is treated the same as
// "no usable sample this cycle" -- never as a reason to invent or reuse
// unrelated data.
bool run_roster_script(const std::string& script_path, unsigned long process_id, std::string& output, std::string& error) {
	SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
	HANDLE read_pipe = nullptr;
	HANDLE write_pipe = nullptr;
	if (!CreatePipe(&read_pipe, &write_pipe, &attributes, 0)) {
		error = "could not create a pipe for the roster snapshot script";
		return false;
	}
	if (!SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0)) {
		CloseHandle(read_pipe);
		CloseHandle(write_pipe);
		error = "could not configure the roster snapshot pipe";
		return false;
	}

	std::string command = "powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + script_path +
		"\" -ProcessId " + std::to_string(process_id) + " -IncludeAccountIds";
	std::vector<char> command_buffer(command.begin(), command.end());
	command_buffer.push_back('\0');

	STARTUPINFOA startup{sizeof(startup)};
	startup.dwFlags = STARTF_USESTDHANDLES;
	startup.hStdOutput = write_pipe;
	startup.hStdError = write_pipe;
	startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
	PROCESS_INFORMATION process{};
	const BOOL started = CreateProcessA(nullptr, command_buffer.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
		nullptr, nullptr, &startup, &process);
	CloseHandle(write_pipe);
	if (!started) {
		CloseHandle(read_pipe);
		error = "could not start the roster snapshot script";
		return false;
	}

	std::string collected;
	char buffer[4096];
	DWORD read = 0;
	while (ReadFile(read_pipe, buffer, sizeof(buffer), &read, nullptr) && read > 0) collected.append(buffer, read);
	CloseHandle(read_pipe);

	const DWORD wait_result = WaitForSingleObject(process.hProcess, 10000);
	DWORD exit_code = 1;
	if (wait_result == WAIT_OBJECT_0) GetExitCodeProcess(process.hProcess, &exit_code);
	else TerminateProcess(process.hProcess, 1);
	CloseHandle(process.hProcess);
	CloseHandle(process.hThread);
	if (wait_result != WAIT_OBJECT_0 || exit_code != 0) {
		error = "roster snapshot script failed (exit " + std::to_string(exit_code) + ")";
		return false;
	}
	output = std::move(collected);
	return true;
}

// Deliberately tiny and shape-specific, mirroring ticket_service/text_util.h's
// philosophy: this only ever reads Get-UT4RosterSnapshot.ps1's own compact
// output, never arbitrary JSON, so it rejects anything it cannot confidently
// parse rather than guessing.
bool parse_players(const std::string& json, std::vector<RosterMember>& members, std::string& error) {
	const std::string array_needle = "\"players\":[";
	const std::size_t array_start = json.find(array_needle);
	if (array_start == std::string::npos) {
		error = "roster output had no players array";
		return false;
	}
	const std::size_t cursor_start = array_start + array_needle.size();
	const std::size_t array_end = json.find(']', cursor_start);
	if (array_end == std::string::npos) {
		error = "roster output players array was not terminated";
		return false;
	}
	const std::string_view array(json.data() + cursor_start, array_end - cursor_start);
	const std::string_view id_needle = "\"accountId\":\"";
	const std::string_view team_needle = "\"team\":";
	std::size_t pos = 0;
	while (true) {
		pos = array.find(id_needle, pos);
		if (pos == std::string_view::npos) break;
		pos += id_needle.size();
		if (pos + AccountId{}.size() * 2 >= array.size() || array[pos + AccountId{}.size() * 2] != '"') {
			error = "roster output had a malformed account id";
			return false;
		}
		RosterMember member;
		if (!ticket_service::hex_decode(array.substr(pos, AccountId{}.size() * 2), member.account.data(),
				member.account.size())) {
			error = "roster output had a malformed account id";
			return false;
		}
		pos += AccountId{}.size() * 2 + 1;
		const std::size_t team_pos = array.find(team_needle, pos);
		if (team_pos == std::string_view::npos) {
			error = "roster output account entry had no team";
			return false;
		}
		const std::size_t team_value_pos = team_pos + team_needle.size();
		if (team_value_pos >= array.size() || (array[team_value_pos] != '0' && array[team_value_pos] != '1')) {
			error = "roster output had an invalid team value";
			return false;
		}
		member.color = array[team_value_pos] == '0' ? 1 : 2;
		members.push_back(member);
		if (members.size() > 128) {
			error = "roster output had too many team members";
			return false;
		}
		pos = team_value_pos + 1;
	}
	return true;
}

// Returns false only on a hard parse failure. A roster with no room (not yet
// connected to a match, or the connection endpoint could not be read) is not
// an error -- it just means there is nothing to report this cycle.
bool sample_roster(const std::string& script_path, unsigned long process_id, RosterSample& sample, std::string& error) {
	sample = RosterSample{};
	std::string json;
	if (!run_roster_script(script_path, process_id, json, error)) return false;
	if (json.find("\"diagnosticOnly\":true") == std::string::npos) {
		error = "roster script output did not look like Get-UT4RosterSnapshot.ps1's expected format";
		return false;
	}
	std::string room;
	if (ticket_service::json_string_field(json, "room", room) && room.size() >= 3 && room.size() <= 61 &&
		room[0] == 'M') {
		std::vector<RosterMember> members;
		if (!parse_players(json, members, error)) return false;
		sample.room = std::move(room);
		sample.members = std::move(members);
		sample.valid = true;
	}
	sample.sampled_at_ms = GetTickCount64();
	return true;
}

bool build_snapshot_payload(const RosterSample& sample, std::vector<std::uint8_t>& payload, std::string& error) {
	if (sample.room.size() < 3 || sample.room.size() > 61 || sample.members.size() > 128) {
		error = "roster sample is not in a valid state to report";
		return false;
	}
	payload.clear();
	payload.push_back(1);
	payload.push_back(static_cast<std::uint8_t>(sample.room.size()));
	payload.insert(payload.end(), sample.room.begin(), sample.room.end());
	payload.push_back(static_cast<std::uint8_t>(sample.members.size()));
	for (const RosterMember& member : sample.members) {
		payload.insert(payload.end(), member.account.begin(), member.account.end());
		payload.push_back(member.color);
	}
	return true;
}

void log_line(const char* format, ...) {
	char timestamp[32]{};
	SYSTEMTIME now{};
	GetLocalTime(&now);
	std::snprintf(timestamp, sizeof(timestamp), "%02u:%02u:%02u", static_cast<unsigned>(now.wHour),
		static_cast<unsigned>(now.wMinute), static_cast<unsigned>(now.wSecond));
	std::printf("[%s] ", timestamp);
	va_list args;
	va_start(args, format);
	std::vprintf(format, args);
	va_end(args);
	std::printf("\n");
	std::fflush(stdout);
}

bool env_flag_enabled(const char* name) {
	char* value = nullptr;
	std::size_t length = 0;
	if (_dupenv_s(&value, &length, name) != 0 || !value) return false;
	const bool enabled = std::string(value) == "1";
	std::free(value);
	return enabled;
}

} // namespace

int main(int argc, char** argv) {
	if (argc < 4) {
		std::fprintf(stderr,
			"Usage: observer_client.exe <relay-host> <observer-port> <ut4-process-id> "
			"[--interval-ms N] [--roster-script <path>] [--max-sample-age-ms N]\n");
		return 1;
	}
	if (!env_flag_enabled("VIVOX_OBSERVER_ACKNOWLEDGE_DIAGNOSTIC_SOURCE")) {
		std::fprintf(stderr,
			"observer_client: refusing to start. This tool drives authoritative voice "
			"routing from tools/Get-UT4RosterSnapshot.ps1, which self-labels its own output "
			"\"diagnosticOnly\": true -- it is a reverse-engineered memory reader pinned to "
			"exact game binary hashes, not an officially supported data source. Set "
			"VIVOX_OBSERVER_ACKNOWLEDGE_DIAGNOSTIC_SOURCE=1 once you have reviewed that and "
			"accept the risk.\n");
		return 1;
	}

	const std::string relay_host = argv[1];
	const unsigned short observer_port = static_cast<unsigned short>(std::strtoul(argv[2], nullptr, 10));
	const unsigned long process_id = std::strtoul(argv[3], nullptr, 10);
	int interval_ms = kDefaultIntervalMs;
	int max_sample_age_ms = kDefaultMaxSampleAgeMs;
	std::string script_path = default_roster_script_path();
	for (int i = 4; i < argc; ++i) {
		const std::string arg = argv[i];
		if (arg == "--interval-ms" && i + 1 < argc) interval_ms = std::atoi(argv[++i]);
		else if (arg == "--roster-script" && i + 1 < argc) script_path = argv[++i];
		else if (arg == "--max-sample-age-ms" && i + 1 < argc) max_sample_age_ms = std::atoi(argv[++i]);
		else {
			std::fprintf(stderr, "observer_client: unrecognized argument '%s'\n", arg.c_str());
			return 1;
		}
	}
	if (observer_port == 0 || script_path.empty() || interval_ms <= 0 || max_sample_age_ms <= 0) {
		std::fprintf(stderr, "observer_client: invalid arguments\n");
		return 1;
	}
	if (GetFileAttributesA(script_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
		std::fprintf(stderr, "observer_client: roster script not found at %s\n", script_path.c_str());
		return 1;
	}

	secure::Key key{};
	std::vector<std::uint8_t> ticket;
	std::string error;
	if (!secure::load_key_from_environment(key, error) || !TicketStore::load(ticket, error)) {
		std::fprintf(stderr,
			"observer_client: no cached observer credentials (%s). Run voice_login.exe once under this "
			"Windows account, logged into the dedicated observer UT4 account.\n", error.c_str());
		return 1;
	}

	Client client;
	if (!client.connect(relay_host, observer_port, key, error)) {
		SecureZeroMemory(key.data(), key.size());
		SecureZeroMemory(ticket.data(), ticket.size());
		std::fprintf(stderr, "observer_client: could not connect: %s\n", error.c_str());
		return 1;
	}
	SecureZeroMemory(key.data(), key.size());
	ULONGLONG deadline = GetTickCount64() + 15000;
	while (client.state() != Client::State::connected) {
		if (GetTickCount64() >= deadline) {
			std::fprintf(stderr, "observer_client: timed out connecting to the relay\n");
			return 1;
		}
		if (!client.tick(100, error)) {
			std::fprintf(stderr, "observer_client: %s\n", error.c_str());
			return 1;
		}
	}
	if (!client.enqueue(Frame{p::auth_ticket, ticket}, error)) {
		SecureZeroMemory(ticket.data(), ticket.size());
		std::fprintf(stderr, "observer_client: %s\n", error.c_str());
		return 1;
	}
	SecureZeroMemory(ticket.data(), ticket.size());
	log_line("connected, waiting for the relay to challenge this observer ticket");

	RosterSample sample;
	ULONGLONG last_sample_attempt_ms = 0;
	std::uint64_t accepted_cycles = 0;
	std::uint64_t skipped_cycles = 0;
	while (true) {
		if (!client.tick(100, error)) {
			std::fprintf(stderr, "observer_client: relay connection lost: %s\n", error.c_str());
			return 1;
		}
		if (client.state() != Client::State::connected) {
			std::fprintf(stderr, "observer_client: relay connection dropped\n");
			return 1;
		}

		const ULONGLONG now = GetTickCount64();
		if (now - last_sample_attempt_ms >= static_cast<ULONGLONG>(interval_ms)) {
			last_sample_attempt_ms = now;
			RosterSample next;
			std::string sample_error;
			if (sample_roster(script_path, process_id, next, sample_error)) sample = next;
			else log_line("roster sample skipped: %s", sample_error.c_str());
		}

		Frame challenge;
		while (client.pop(challenge)) {
			if (challenge.type != 0x11) continue;
			const ULONGLONG age = GetTickCount64() - sample.sampled_at_ms;
			if (!sample.valid || age > static_cast<ULONGLONG>(max_sample_age_ms)) {
				++skipped_cycles;
				log_line("challenge received but no fresh roster is available yet (skipped so far: %llu)",
					static_cast<unsigned long long>(skipped_cycles));
				continue;
			}
			std::vector<std::uint8_t> payload;
			if (!build_snapshot_payload(sample, payload, error)) {
				log_line("could not build the snapshot payload: %s", error.c_str());
				continue;
			}
			Frame response{0x10, challenge.payload};
			response.payload.insert(response.payload.end(), payload.begin(), payload.end());
			if (!client.enqueue(response, error)) {
				std::fprintf(stderr, "observer_client: %s\n", error.c_str());
				return 1;
			}
			++accepted_cycles;
			log_line("reported room %s with %zu member(s) (cycle %llu)", sample.room.c_str(), sample.members.size(),
				static_cast<unsigned long long>(accepted_cycles));
		}
	}
}
