// Build: cl /nologo /EHsc /std:c++17 tools\voice_login_test.cpp /Fe:build\voice_login_test.exe
// All HTTP calls are mocked; DPAPI files use an isolated temporary directory.
#include <winsock2.h>
#include <ws2tcpip.h>
#include "../ticket_service/winhttp_request.h"
#include <cstdio>
#include <vector>

namespace ticket_service {
bool test_https_get(const std::wstring&, INTERNET_PORT, const std::wstring&,
	const std::string&, std::string&, std::string&);
bool test_https_post(const std::wstring&, INTERNET_PORT, const std::wstring&,
	const std::string&, const std::string&, const std::string&, std::string&, std::string&);
}
#define https_get test_https_get
#define https_post test_https_post
#define wmain voice_login_entry
#include "voice_login.cpp"
#undef wmain
#undef https_post
#undef https_get

namespace {
int failures = 0;
std::vector<std::string> calls;
std::string fail_at;
std::string enrollment_response;
std::string expected_ticket;
std::string expected_login_body = "grant_type=password&username=test-user&password=test-password";
int exchange_count = 0;
bool enrollment_banned = false;

void check(bool value, const char* text) {
	std::printf("%s: %s\n", value ? "PASS" : "FAIL", text);
	if (!value) ++failures;
}

bool record(const std::string& call, std::string& error) {
	calls.push_back(call);
	if (fail_at != call) return true;
	error = "simulated failure";
	return false;
}

void reset(const std::string& failure = {}) {
	calls.clear();
	fail_at = failure;
	exchange_count = 0;
}
}

namespace ticket_service {
bool test_https_post(const std::wstring&, INTERNET_PORT, const std::wstring& path,
	const std::string&, const std::string&, const std::string& body, std::string& response, std::string& error) {
	if (path == L"/account/api/oauth/token") {
		check(body == expected_login_body, "refresh uses the currently saved account credentials");
		if (!record("login", error)) return false;
		response = "{\"access_token\":\"test-access-token\"}";
		return true;
	}
	check(path == L"/enroll" && body == "{\"exchange_code\":\"enroll-code\"}",
		"voice enrollment redeems its own exchange code");
	if (!record("enroll", error)) return false;
	if (enrollment_banned) {
		response = "{\"error\":\"convergence_banned\"}";
		error = "server returned HTTP 403";
		return false;
	}
	response = enrollment_response;
	return true;
}

bool test_https_get(const std::wstring&, INTERNET_PORT, const std::wstring& path,
	const std::string& headers, std::string& response, std::string& error) {
	check(path == L"/account/api/oauth/exchange" && headers == "Authorization: Bearer test-access-token\r\n",
		"exchange requests use the authenticated session");
	std::string call = ++exchange_count == 1 ? "enrollment-code" : "game-code";
	if (!record(call, error)) return false;
	response = exchange_count == 1 ? "{\"code\":\"enroll-code\"}" : "{\"code\":\"game-code\"}";
	return true;
}
}

int main() {
	char temp[MAX_PATH]{}, directory[MAX_PATH]{};
	if (!GetTempPathA(MAX_PATH, temp) || !GetTempFileNameA(temp, "vbl", 0, directory) ||
		!DeleteFileA(directory) || !CreateDirectoryA(directory, nullptr) || _putenv_s("LOCALAPPDATA", directory) != 0) {
		std::fprintf(stderr, "Could not isolate test files\n");
		return 1;
	}
	std::string error;
	check(save_login_credentials("test-user", "test-password", error), "synthetic login credentials are saved with DPAPI");
	std::vector<std::uint8_t> old_ticket(voice_relay::Ticket::encoded_size, 0);
	check(voice_relay::TicketStore::save(old_ticket, error), "expired ticket fixture is cached");
	std::wstring config_path;
	stub_sdk::ConnectionConfig endpoint;
	check(stub_sdk::connection_config_path(config_path, error) &&
		_putenv_s("VIVOX_RELAY_HOST", "relay.example.org") == 0 && _putenv_s("VIVOX_RELAY_PORT", "12345") == 0 &&
		ensure_relay_config(error) && resolve_presence_relay(endpoint, error) &&
		endpoint.host == "relay.example.org" && endpoint.port == 12345,
		"configuration migrates legacy per-user relay settings");
	check(_putenv_s("VIVOX_RELAY_HOST", "other.example.org") == 0 && ensure_relay_config(error) &&
		resolve_presence_relay(endpoint, error) && endpoint.host == "relay.example.org" && endpoint.port == 12345,
		"existing configuration is preserved over later environment changes");
	check(WritePrivateProfileStringW(L"Connection", L"relay_port", L"invalid", config_path.c_str()) &&
		!ensure_relay_config(error) && !resolve_presence_relay(endpoint, error),
		"initialization and presence reject malformed configuration");
	check(DeleteFileW(config_path.c_str()) != FALSE, "presence configuration fixture is removed");
	check(_putenv_s("VIVOX_RELAY_HOST", "bad host") == 0 && !ensure_relay_config(error) &&
		GetFileAttributesW(config_path.c_str()) == INVALID_FILE_ATTRIBUTES,
		"invalid legacy host does not create configuration");
	check(_putenv_s("VIVOX_RELAY_HOST", "") == 0 && _putenv_s("VIVOX_RELAY_PORT", "70000") == 0 &&
		!ensure_relay_config(error) && GetFileAttributesW(config_path.c_str()) == INVALID_FILE_ATTRIBUTES,
		"invalid legacy port does not create configuration");
	check(_putenv_s("VIVOX_RELAY_PORT", "") == 0 && ensure_relay_config(error) &&
		resolve_presence_relay(endpoint, error) && endpoint.host == "45.66.136.15" && endpoint.port == 52020,
		"missing legacy settings use the deployed relay endpoint");
	check(DeleteFileW(config_path.c_str()) != FALSE, "default configuration fixture is removed");
	error.clear();
	expected_ticket.assign(voice_relay::Ticket::encoded_size, '\x11');
	enrollment_response = "{\"ticket\":\"" + std::string(voice_relay::Ticket::encoded_size * 2, '1') +
		"\",\"relay_key\":\"" + std::string(64, '2') + "\"}";
	reset();
	check(refresh_login(L"test.invalid", "Basic test", error), "automatic refresh renews both voice and game credentials");
	check(calls == std::vector<std::string>{"login", "enrollment-code", "enroll", "game-code"},
		"voice enrollment completes before the game exchange code is created");
	std::vector<std::uint8_t> bytes;
	check(voice_relay::TicketStore::load(bytes, error) && std::string(bytes.begin(), bytes.end()) == expected_ticket,
		"renewal replaces the expired voice ticket with the exact returned ticket");
	check(voice_relay::TicketStore::load(bytes, error, voice_relay::secure::enrolled_key_path()) &&
		bytes == std::vector<std::uint8_t>(32, 0x22), "renewal stores the matching transport key");
	check(voice_relay::TicketStore::load(bytes, error, game_exchange_code_path()) &&
		std::string(bytes.begin(), bytes.end()) == "game-code", "game login caches its separate exchange code");

	enrollment_banned = true;
	reset();
	error.clear();
	check(!refresh_login(L"test.invalid", "Basic test", error) &&
		error == "account is banned from Convergence voice" &&
		calls == std::vector<std::string>{"login", "enrollment-code", "enroll"},
		"a banned account cannot refresh voice or game credentials");
	enrollment_banned = false;

	HANDLE running_game = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	reset();
	error.clear();
	check(running_game != nullptr && wait_and_renew_ticket(running_game, 1, L"test.invalid", "Basic test", error) ==
		RenewalWaitResult::renewed, "running game triggers ticket renewal after the configured interval");
	check(calls == std::vector<std::string>{"login", "enrollment-code", "enroll"},
		"background renewal refreshes relay credentials without minting another game login code");
	reset();
	enrollment_banned = true;
	check(wait_and_renew_ticket(running_game, 1, L"test.invalid", "Basic test", error) ==
		RenewalWaitResult::account_banned,
		"background renewal reports a newly banned account distinctly");
	enrollment_banned = false;
	reset();
	check(SetEvent(running_game) != FALSE && wait_and_renew_ticket(running_game, 1, L"test.invalid", "Basic test", error) ==
		RenewalWaitResult::process_exited && calls.empty(), "game exit stops renewal without another login request");
	if (running_game) CloseHandle(running_game);

	check(save_login_credentials("other-user", "other-password", error), "changing accounts saves the new credentials");
	expected_login_body = "grant_type=password&username=other-user&password=other-password";
	reset();
	check(refresh_login(L"test.invalid", "Basic test", error), "refresh succeeds after changing accounts");
	std::string game_code;
	check(load_game_exchange_code(game_exchange_code_path(), game_code, error) && game_code == "game-code",
		"fresh game login is read after changing accounts");
	check(game_launch_command(L"C:\\UT4 Path\\UE4.exe", game_code) ==
		L"\"C:\\UT4 Path\\UE4.exe\" UnrealTournament -epicapp=UnrealTournamentDev -epicenv=Prod -EpicPortal -skiplastid -AUTH_LOGIN=unused -AUTH_PASSWORD=game-code -AUTH_TYPE=exchangecode",
		"game launch uses the fresh code and disables remembered-account fallback");
	check(!load_game_exchange_code(game_exchange_code_path() + ".missing", game_code, error) && game_code.empty(),
		"a missing game login cannot reuse a previous code");
	check(!load_game_exchange_code("", game_code, error) && game_code.empty(),
		"an empty game login path cannot load the voice ticket");
	const std::vector<std::uint8_t> invalid_code{'b', 'a', 'd', ' ', 'c', 'o', 'd', 'e'};
	check(voice_relay::TicketStore::save(invalid_code, error, game_exchange_code_path()), "invalid login fixture is saved");
	check(!load_game_exchange_code(game_exchange_code_path(), game_code, error) && game_code.empty(),
		"an invalid game login cannot be passed to UT4");

	for (const std::string failure : {"login", "enrollment-code", "enroll", "game-code"}) {
		reset(failure);
		error.clear();
		check(!refresh_login(L"test.invalid", "Basic test", error) && error.find("simulated failure") != std::string::npos,
			"network failures are propagated rather than reported as success");
		check(calls.back() == failure, "refresh stops at the failed step");
	}
	reset();
	error.clear();
	enrollment_response = "{\"ticket\":\"bad\",\"relay_key\":\"" + std::string(64, '2') + "\"}";
	check(!refresh_login(L"test.invalid", "Basic test", error) && error.find("malformed ticket") != std::string::npos,
		"malformed enrollment is rejected before minting the game code");
	check(exchange_count == 1, "invalid enrollment never invalidates its code with a second exchange");

	for (const std::string& path : {username_path(), password_path(), game_exchange_code_path(),
		voice_relay::secure::enrolled_key_path(), voice_relay::TicketStore::default_path()})
		check(DeleteFileA(path.c_str()) != FALSE, "isolated credential file is removed");
	check(RemoveDirectoryA((std::string(directory) + "\\UT4VoiceClient").c_str()) != FALSE &&
		RemoveDirectoryA((std::string(directory) + "\\UT4VoiceRelay").c_str()) != FALSE &&
		RemoveDirectoryA(directory) != FALSE, "isolated test directories are removed");
	return failures ? 1 : 0;
}
