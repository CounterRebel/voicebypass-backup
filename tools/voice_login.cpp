// Standalone CLI helper that gets a player enrolled for automatic voice
// relay auth without ever touching the running game process.
//
// UT4's own in-game login screen talks to UT4MasterServer directly with
// grant_type=password (see UT4MasterServer's SessionController -- this is
// documented as "the way UT's login screen works when you start the game
// without launcher"). This tool performs that exact same public handshake
// once, from outside the game, then uses two separate one-time exchange codes.
// UT4MasterServer permits only one active exchange code per account/client, so
// the enrollment code must be redeemed before the game code is created:
//
//   1. password login -> access_token            (never stored)
//   2. access_token -> exchange_code #1 (enroll)  -> POST to ticket_service
//      -> signed relay ticket -> relay/ticket_store.h (DPAPI, this user only)
//   3. after enrollment, access_token -> exchange_code #2 (game), saved for
//      the launcher to pass to UnrealTournament.exe as
//      -AUTH_LOGIN=unused -AUTH_PASSWORD=<code> -AUTH_TYPE=exchangecode
//
// After the initial setup, the username and password are protected with
// Windows DPAPI for this Windows user. Before each UT4 launch, the launcher
// renews the voice ticket, then mints a separate one-time game code. Plaintext
// credentials are never written or logged.
//
// Build (same pattern as the rest of relay/ and ticket_service/, no CMake
// project yet):
//
//   cl /nologo /EHsc /std:c++17 voice_login.cpp ws2_32.lib winhttp.lib crypt32.lib /Fe:voice_login.exe
//
// Run with:
//   voice_login.exe
//
// VIVOX_TICKET_HOST defaults to this deployment's ticket_service (see
// kDefaultTicketHost below). Set the VIVOX_TICKET_HOST/VIVOX_TICKET_PORT
// environment variables only to override it (e.g. for a second server).
//
// winsock2.h must come before anything that pulls in windows.h (winhttp
// headers), same reason as ticket_service/main.cpp.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <tlhelp32.h>
#include "../ticket_service/text_util.h"
#include "../ticket_service/winhttp_request.h"
#include "../relay/ticket_store.h"
#include "../relay/ticket.h"
#include "../relay/client.h"
#include "../relay/protocol.h"
#include "../stub_sdk/connection_config.h"
#include <windows.h>
#include <winhttp.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#pragma comment(lib, "user32.lib")

namespace {

// This project's own deployed ticket_service (Contabo VPS running
// ticket_service.exe behind Caddy's automatic HTTPS, using the free sslip.io
// wildcard-DNS service so a real certificate can be issued without owning a
// domain). Update this and rebuild if the ticket service ever moves to a
// different VPS/IP, same as RELAY_HOST in src\client_installer.cpp.
constexpr const char* kDefaultTicketHost = "45-66-136-15.sslip.io";

std::wstring widen(const std::string& text) { return ticket_service::widen_utf8(text); }

std::string env_or(const char* name, const std::string& fallback) {
	char value[1024]{};
	DWORD length = GetEnvironmentVariableA(name, value, static_cast<DWORD>(sizeof(value)));
	if (length == 0 || length >= sizeof(value)) return fallback;
	return std::string(value, length);
}

unsigned short env_port_or(const char* name, unsigned short fallback) {
	std::string text = env_or(name, std::string());
	if (text.empty()) return fallback;
	char* end = nullptr;
	unsigned long value = std::strtoul(text.c_str(), &end, 10);
	if (end == text.c_str() || *end != '\0' || value == 0 || value > 65535) return fallback;
	return static_cast<unsigned short>(value);
}

bool parse_account_id(const std::wstring& text, voice_relay::AccountId& account) {
	if (text.size() != account.size() * 2) return false;
	for (std::size_t i = 0; i < account.size(); ++i) {
		const wchar_t high_char = text[i * 2];
		const wchar_t low_char = text[i * 2 + 1];
		if (high_char > 127 || low_char > 127) return false;
		const int high = voice_relay::secure::hex_value(static_cast<char>(high_char));
		const int low = voice_relay::secure::hex_value(static_cast<char>(low_char));
		if (high < 0 || low < 0) return false;
		account[i] = static_cast<std::uint8_t>((high << 4) | low);
	}
	return true;
}

bool resolve_presence_relay(stub_sdk::ConnectionConfig& config, std::string& error) {
	config.host = env_or("VIVOX_RELAY_HOST", "45.66.136.15");
	config.port = env_port_or("VIVOX_RELAY_PORT", 52020);
	std::wstring path;
	return stub_sdk::connection_config_path(path, error) &&
		stub_sdk::read_connection_config(path, config, error);
}

bool ensure_relay_config(std::string& error) {
	std::wstring path;
	if (!stub_sdk::connection_config_path(path, error)) return false;
	const std::wstring directory = path.substr(0, path.find_last_of(L"\\/"));
	if (!CreateDirectoryW(directory.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
		error = "could not create the per-user voice configuration directory";
		return false;
	}
	DWORD attributes = GetFileAttributesW(path.c_str());
	if (attributes != INVALID_FILE_ATTRIBUTES) {
		stub_sdk::ConnectionConfig existing;
		return stub_sdk::read_connection_config(path, existing, error);
	}
	if (GetLastError() != ERROR_FILE_NOT_FOUND) {
		error = "could not inspect the per-user voice configuration";
		return false;
	}
	const std::string host = env_or("VIVOX_RELAY_HOST", "45.66.136.15");
	if (host.empty() || host.size() >= 255 || !std::all_of(host.begin(), host.end(), [](unsigned char c) {
		return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
			(c >= '0' && c <= '9') || c == '.' || c == '-';
	})) {
		error = "invalid legacy relay host; correct VIVOX_RELAY_HOST before installing";
		return false;
	}
	const std::string port = env_or("VIVOX_RELAY_PORT", "52020");
	char* end = nullptr;
	unsigned long number = std::strtoul(port.c_str(), &end, 10);
	if (port.empty() || port.size() >= 15 || !std::all_of(port.begin(), port.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }) ||
		end == port.c_str() || *end != '\0' || number == 0 || number > 65535) {
		error = "invalid legacy relay port; correct VIVOX_RELAY_PORT before installing";
		return false;
	}
	wchar_t temporary[MAX_PATH]{};
	if (!GetTempFileNameW(directory.c_str(), L"vbc", 0, temporary)) {
		error = "could not stage the per-user voice configuration";
		return false;
	}
	const std::string contents = "[Connection]\r\nrelay_host=" + host + "\r\nrelay_port=" + port + "\r\n";
	HANDLE file = CreateFileW(temporary, GENERIC_WRITE, 0, nullptr, TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	DWORD written = 0;
	bool saved = file != INVALID_HANDLE_VALUE && WriteFile(file, contents.data(), static_cast<DWORD>(contents.size()), &written, nullptr) &&
		written == contents.size() && FlushFileBuffers(file);
	if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
	if (!saved) {
		DeleteFileW(temporary);
		error = "could not write the per-user voice configuration";
		return false;
	}
	if (!MoveFileExW(temporary, path.c_str(), MOVEFILE_WRITE_THROUGH)) {
		DWORD code = GetLastError();
		DeleteFileW(temporary);
		if (code != ERROR_ALREADY_EXISTS && code != ERROR_FILE_EXISTS) {
			error = "could not publish the per-user voice configuration";
			return false;
		}
	}
	stub_sdk::ConnectionConfig config;
	return stub_sdk::read_connection_config(path, config, error);
}

bool query_relay_presence(const std::wstring& account_list, std::vector<std::string>& online_ids, std::string& error) {
	using namespace voice_relay;
	std::vector<AccountId> accounts;
	std::size_t offset = 0;
	while (offset <= account_list.size()) {
		const std::size_t end = account_list.find(L',', offset);
		const std::size_t length = (end == std::wstring::npos ? account_list.size() : end) - offset;
		AccountId account{};
		if (!parse_account_id(account_list.substr(offset, length), account)) {
			error = "friend account IDs must be comma-separated 32-character hexadecimal values";
			return false;
		}
		if (std::find(accounts.begin(), accounts.end(), account) != accounts.end()) {
			error = "friend account IDs must not contain duplicates";
			return false;
		}
		accounts.push_back(account);
		if (accounts.size() > protocol::max_presence_accounts) {
			error = "at most 75 friend account IDs may be queried at once";
			return false;
		}
		if (end == std::wstring::npos) break;
		offset = end + 1;
	}

	secure::Key key{};
	std::vector<std::uint8_t> ticket;
	if (!secure::load_key_from_environment(key, error) || !TicketStore::load(ticket, error)) {
		if (!ticket.empty()) SecureZeroMemory(ticket.data(), ticket.size());
		SecureZeroMemory(key.data(), key.size());
		return false;
	}
	Client client;
	stub_sdk::ConnectionConfig endpoint;
	if (!resolve_presence_relay(endpoint, error)) {
		SecureZeroMemory(ticket.data(), ticket.size());
		SecureZeroMemory(key.data(), key.size());
		return false;
	}
	bool ok = client.connect(endpoint.host, endpoint.port, key, error);
	SecureZeroMemory(key.data(), key.size());
	if (!ok) { SecureZeroMemory(ticket.data(), ticket.size()); return false; }
	ULONGLONG deadline = GetTickCount64() + 15000;
	while (client.state() != Client::State::connected) {
		if (GetTickCount64() >= deadline) {
			error = "timed out connecting to the relay";
			SecureZeroMemory(ticket.data(), ticket.size());
			return false;
		}
		if (!client.tick(100, error)) { SecureZeroMemory(ticket.data(), ticket.size()); return false; }
	}
	deadline = GetTickCount64() + 15000;
	if (!client.enqueue(Frame{protocol::auth_ticket, ticket}, error)) {
		SecureZeroMemory(ticket.data(), ticket.size());
		return false;
	}
	SecureZeroMemory(ticket.data(), ticket.size());
	bool ticket_accepted = false;
	while (!ticket_accepted) {
		if (GetTickCount64() >= deadline) { error = "timed out authenticating with the relay"; return false; }
		if (!client.tick(100, error)) return false;
		Frame response;
		while (client.pop(response)) {
			if (response.type != protocol::reply || response.payload.size() != 2 ||
				response.payload[0] != protocol::auth_ticket) {
				error = "relay returned an unexpected response during ticket authentication";
				return false;
			}
			if (response.payload[1] != static_cast<std::uint8_t>(protocol::Status::ok)) {
				error = "relay rejected the cached account ticket";
				return false;
			}
			ticket_accepted = true;
		}
	}
	deadline = GetTickCount64() + 15000;
	Frame query{protocol::presence_query, {}};
	for (const AccountId& account : accounts)
		query.payload.insert(query.payload.end(), account.begin(), account.end());
	if (!client.enqueue(query, error)) return false;
	while (GetTickCount64() < deadline) {
		if (!client.tick(100, error)) return false;
		Frame response;
		while (client.pop(response)) {
			if (response.type == protocol::reply && response.payload.size() == 2 &&
				response.payload[0] == protocol::presence_query) {
				error = "relay rejected the presence query with status " + std::to_string(response.payload[1]);
				return false;
			}
			if (response.type != protocol::presence_result || response.payload.size() % Ticket::account_id_size != 0) {
				error = "relay returned an invalid presence response";
				return false;
			}
			std::vector<AccountId> returned;
			for (std::size_t i = 0; i < response.payload.size(); i += Ticket::account_id_size) {
				AccountId account{};
				std::copy_n(response.payload.begin() + i, account.size(), account.begin());
				if (std::find(accounts.begin(), accounts.end(), account) == accounts.end() ||
					std::find(returned.begin(), returned.end(), account) != returned.end()) {
					error = "relay returned an unexpected or duplicate account ID";
					return false;
				}
				returned.push_back(account);
				static constexpr char digits[] = "0123456789abcdef";
				std::string encoded;
				encoded.reserve(account.size() * 2);
				for (std::uint8_t byte : account) {
					encoded.push_back(digits[byte >> 4]);
					encoded.push_back(digits[byte & 0x0F]);
				}
				online_ids.push_back(std::move(encoded));
			}
			return true;
		}
	}
	error = "timed out waiting for relay presence";
	return false;
}

DWORD env_minutes_or(const char* name, DWORD fallback_minutes) {
	std::string text = env_or(name, std::string());
	if (text.empty()) return fallback_minutes;
	char* end = nullptr;
	unsigned long value = std::strtoul(text.c_str(), &end, 10);
	if (end == text.c_str() || *end != '\0' || value == 0 || value > MAXDWORD / 60000ul)
		return fallback_minutes;
	return static_cast<DWORD>(value);
}

bool read_console_line(bool echo, std::wstring& value, std::string& error) {
	HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
	DWORD original_mode = 0;
	if (input == INVALID_HANDLE_VALUE || !GetConsoleMode(input, &original_mode)) {
		error = "account setup requires a Windows console";
		return false;
	}
	DWORD input_mode = original_mode | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT;
	if (echo) input_mode |= ENABLE_ECHO_INPUT;
	else input_mode &= ~ENABLE_ECHO_INPUT;
	if (!SetConsoleMode(input, input_mode)) {
		error = "could not configure secure console input";
		return false;
	}

	std::vector<wchar_t> buffer(4096);
	auto wipe_buffer = [&]() {
		if (!echo) SecureZeroMemory(buffer.data(), buffer.size() * sizeof(wchar_t));
	};
	DWORD characters_read = 0;
	BOOL read_ok = ReadConsoleW(input, buffer.data(), static_cast<DWORD>(buffer.size() - 1),
		&characters_read, nullptr);
	DWORD read_error = read_ok ? ERROR_SUCCESS : GetLastError();
	SetConsoleMode(input, original_mode);
	if (!echo) {
		DWORD written = 0;
		WriteConsoleW(GetStdHandle(STD_OUTPUT_HANDLE), L"\r\n", 2, &written, nullptr);
	}
	if (!read_ok) {
		wipe_buffer();
		error = "could not read Unicode console input: " + std::to_string(read_error);
		return false;
	}
	bool complete_line = characters_read > 0 &&
		(buffer[characters_read - 1] == L'\n' || buffer[characters_read - 1] == L'\r');
	if (!complete_line && characters_read == buffer.size() - 1) {
		wipe_buffer();
		error = "account input is too long";
		return false;
	}
	while (characters_read > 0 &&
		(buffer[characters_read - 1] == L'\n' || buffer[characters_read - 1] == L'\r')) {
		--characters_read;
	}
	value.assign(buffer.data(), characters_read);
	wipe_buffer();
	return true;
}

bool utf8_from_wide(const std::wstring& text, std::string& utf8, std::string& error) {
	if (text.empty()) {
		utf8.clear();
		return true;
	}
	int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
		static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
	if (length <= 0) {
		error = "account input contains invalid Unicode";
		return false;
	}
	utf8.resize(static_cast<size_t>(length));
	if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
		utf8.data(), length, nullptr, nullptr) != length) {
		error = "could not convert account input to UTF-8";
		utf8.clear();
		return false;
	}
	return true;
}

void wipe(std::wstring& text) {
	if (!text.empty()) SecureZeroMemory(text.data(), text.size() * sizeof(wchar_t));
	text.clear();
}

void wipe(std::string& text) {
	if (!text.empty()) SecureZeroMemory(text.data(), text.size());
	text.clear();
}

std::string client_data_path(const char* file_name) {
	char* local_app_data = nullptr;
	size_t length = 0;
	if (_dupenv_s(&local_app_data, &length, "LOCALAPPDATA") != 0 || !local_app_data) return {};
	std::string directory(local_app_data);
	std::free(local_app_data);
	directory += "\\UT4VoiceClient";
	if (!CreateDirectoryA(directory.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return {};
	return directory + "\\" + file_name;
}

std::string game_exchange_code_path() {
	return client_data_path("game-exchange-code.bin");
}

std::string username_path() {
	return client_data_path("username.bin");
}

std::string password_path() {
	return client_data_path("password.bin");
}

bool save_secret(const std::string& value, const std::string& path, std::string& error) {
	if (value.empty() || path.empty()) {
		error = "account credential is empty or its storage path could not be resolved";
		return false;
	}
	std::vector<std::uint8_t> bytes(value.begin(), value.end());
	bool saved = voice_relay::TicketStore::save(bytes, error, path);
	SecureZeroMemory(bytes.data(), bytes.size());
	return saved;
}

bool load_secret(std::string& value, const std::string& path, std::string& error) {
	std::vector<std::uint8_t> bytes;
	if (!voice_relay::TicketStore::load(bytes, error, path)) return false;
	value.assign(bytes.begin(), bytes.end());
	if (!bytes.empty()) SecureZeroMemory(bytes.data(), bytes.size());
	return !value.empty();
}

bool save_login_credentials(const std::string& username, const std::string& password, std::string& error) {
	if (!save_secret(username, username_path(), error)) return false;
	if (!save_secret(password, password_path(), error)) {
		voice_relay::TicketStore::clear(username_path());
		return false;
	}
	return true;
}

bool has_saved_login_credentials() {
	std::string error;
	std::string username;
	std::string password;
	if (!load_secret(username, username_path(), error) || !load_secret(password, password_path(), error)) {
		wipe(username);
		wipe(password);
		return false;
	}
	const bool has_username = !username.empty();
	const bool has_password = !password.empty();
	wipe(username);
	wipe(password);
	return has_username && has_password;
}

bool is_ut4_process_running() {
	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot == INVALID_HANDLE_VALUE) return false;
	PROCESSENTRY32W entry{sizeof(entry)};
	bool running = false;
	if (Process32FirstW(snapshot, &entry)) {
		do {
			if (_wcsicmp(entry.szExeFile, L"UE4-Win64-Shipping.exe") == 0 ||
				_wcsicmp(entry.szExeFile, L"UnrealTournament-Win64-Shipping.exe") == 0 ||
				_wcsicmp(entry.szExeFile, L"UnrealTournament.exe") == 0 ||
				_wcsicmp(entry.szExeFile, L"UE4.exe") == 0) {
				running = true;
				break;
			}
		} while (Process32NextW(snapshot, &entry));
	}
	CloseHandle(snapshot);
	return running;
}

bool valid_exchange_code(const std::string& code) {
	if (code.empty() || code.size() > 2048) return false;
	return std::all_of(code.begin(), code.end(), [](unsigned char character) {
		return std::isalnum(character) || character == '-' || character == '_' ||
			character == '.' || character == '~';
	});
}

bool save_game_exchange_code(const std::string& code, std::string& error) {
	const std::string path = game_exchange_code_path();
	if (path.empty()) {
		error = "could not resolve the game exchange-code path";
		return false;
	}
	if (!valid_exchange_code(code)) {
		error = "master server returned an invalid game exchange code";
		return false;
	}
	std::vector<std::uint8_t> bytes(code.begin(), code.end());
	bool saved = voice_relay::TicketStore::save(bytes, error, path);
	if (!bytes.empty()) SecureZeroMemory(bytes.data(), bytes.size());
	return saved;
}

bool load_game_exchange_code(const std::string& path, std::string& code, std::string& error) {
	wipe(code);
	if (path.empty()) {
		error = "could not resolve the game exchange-code path";
		return false;
	}
	std::vector<std::uint8_t> bytes;
	if (!voice_relay::TicketStore::load(bytes, error, path)) return false;
	code.assign(bytes.begin(), bytes.end());
	if (!bytes.empty()) SecureZeroMemory(bytes.data(), bytes.size());
	if (!valid_exchange_code(code)) {
		wipe(code);
		error = "saved game login is invalid";
		return false;
	}
	return true;
}

std::wstring game_launch_command(const std::wstring& game_path, const std::string& code) {
	return L"\"" + game_path +
		L"\" UnrealTournament -epicapp=UnrealTournamentDev -epicenv=Prod -EpicPortal -skiplastid" +
		L" -AUTH_LOGIN=unused -AUTH_PASSWORD=" + widen(code) + L" -AUTH_TYPE=exchangecode";
}

bool apply_voice_ini_patch(std::string& error) {
	wchar_t local_app_data[MAX_PATH]{};
	DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", local_app_data, ARRAYSIZE(local_app_data));
	if (length == 0 || length >= ARRAYSIZE(local_app_data)) {
		error = "could not resolve LOCALAPPDATA for the voice configuration";
		return false;
	}
	const std::vector<std::wstring> candidates{
		std::wstring(local_app_data) + L"\\UT4VoiceClient\\Ensure-Voice-Ini.ps1",
		std::wstring(local_app_data) + L"\\UT4VoiceRelay\\Ensure-Voice-Ini.ps1"
	};
	std::wstring script_path;
	for (const auto& candidate : candidates) {
		if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
			script_path = candidate;
			break;
		}
	}
	if (script_path.empty()) return true;

	std::wstring command_line = L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" +
		script_path + L"\"";
	std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
	mutable_command.push_back(L'\0');
	STARTUPINFOW startup{sizeof(startup)};
	PROCESS_INFORMATION process{};
	if (!CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
		nullptr, nullptr, &startup, &process)) {
		error = "Windows could not start the voice configuration update";
		return false;
	}
	CloseHandle(process.hThread);
	WaitForSingleObject(process.hProcess, INFINITE);
	DWORD exit_code = 1;
	bool completed = GetExitCodeProcess(process.hProcess, &exit_code) != FALSE;
	CloseHandle(process.hProcess);
	if (!completed || exit_code != 0) {
		error = "the voice configuration update failed";
		return false;
	}
	return true;
}

bool refresh_login(const std::wstring& master_host, const std::string& basic_auth, std::string& error);
bool renew_voice_ticket(const std::wstring& master_host, const std::string& access_token, std::string& error);
bool password_login(const std::wstring& master_host, const std::string& basic_auth, const std::string& username,
	const std::string& password, std::string& access_token, std::string& error);

// Re-authenticates with the saved credentials and mints a fresh relay ticket
// (same as refresh_login, minus the game exchange code, which only matters
// for the one-time login UT4 already consumed at launch). Used to keep the
// cached ticket from expiring during a single UT4 session that outlasts the
// ticket TTL -- see the renewal loop in launch_game.
bool renew_ticket_only(const std::wstring& master_host, const std::string& basic_auth, std::string& error) {
	std::string username;
	std::string password;
	if (!load_secret(username, username_path(), error) || !load_secret(password, password_path(), error)) {
		wipe(username);
		wipe(password);
		return false;
	}
	std::string access_token;
	bool logged_in = password_login(master_host, basic_auth, username, password, access_token, error);
	wipe(username);
	wipe(password);
	if (!logged_in) {
		wipe(access_token);
		return false;
	}
	bool renewed = renew_voice_ticket(master_host, access_token, error);
	wipe(access_token);
	return renewed;
}

enum class RenewalWaitResult { process_exited, renewed, account_banned, renewal_failed, wait_failed };

RenewalWaitResult wait_and_renew_ticket(HANDLE process, DWORD interval_ms, const std::wstring& master_host,
	const std::string& basic_auth, std::string& error) {
	DWORD wait = WaitForSingleObject(process, interval_ms);
	if (wait == WAIT_OBJECT_0) return RenewalWaitResult::process_exited;
	if (wait != WAIT_TIMEOUT) {
		error = "waiting for UT4 failed (error " + std::to_string(GetLastError()) + ")";
		return RenewalWaitResult::wait_failed;
	}
	if (renew_ticket_only(master_host, basic_auth, error)) return RenewalWaitResult::renewed;
	if (error == "account is banned from Convergence voice") return RenewalWaitResult::account_banned;
	return RenewalWaitResult::renewal_failed;
}

int launch_game(const std::wstring& game_path) {
	if (GetFileAttributesW(game_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
		std::fprintf(stderr, "voice_login: UT4 executable was not found\n");
		return 1;
	}
	std::string error;
	const std::wstring master_host = widen(env_or("VIVOX_MASTER_HOST", "master-ut4.timiimit.com"));
	const std::string basic_auth = env_or("VIVOX_CLIENT_BASIC_AUTH",
		"Basic MzRhMDJjZjhmNDQxNGUyOWIxNTkyMTg3NmRhMzZmOWE6ZGFhZmJjY2M3Mzc3NDUwMzlkZmZlNTNkOTRmYzc2Y2Y=");
	if (is_ut4_process_running()) {
		MessageBoxW(nullptr,
			L"Close UT4 before starting or updating the launcher.",
			L"UT4 Community Convergence Launcher", MB_OK | MB_ICONWARNING);
		return 1;
	}
	if (!has_saved_login_credentials()) {
		std::wstring message = L"You are not logged in to UT4 Community Convergence Launcher.\n\n"
			L"Use the 'UT4 Convergence Account Setup' shortcut to sign in with the master server before launching UT4.\n\n"
			L"You can't use the launcher unless the master server can verify your account.";
		MessageBoxW(nullptr, message.c_str(), L"UT4 Community Convergence Launcher - Login Required", MB_OK | MB_ICONWARNING);
		return 1;
	}
	if (!refresh_login(master_host, basic_auth, error)) {
		std::wstring message = L"You are not logged in to UT4 Community Convergence Launcher.\n\n"
			L"The client could not connect to the UT4 master server or validate your login:\n\n" + widen(error) +
			L"\n\nUT4 was not launched. The master server must verify your account. Sign in again with 'UT4 Convergence Account Setup'.";
		MessageBoxW(nullptr, message.c_str(), L"UT4 Community Convergence Launcher - Login Required", MB_OK | MB_ICONERROR);
		return 1;
	}
	if (!apply_voice_ini_patch(error)) {
		std::fprintf(stderr, "voice_login: %s\n", error.c_str());
		return 1;
	}

	const std::string code_path = game_exchange_code_path();
	std::string code;
	error.clear();
	if (!load_game_exchange_code(code_path, code, error)) {
		std::wstring message = L"UT4 was not launched because the fresh game login could not be read:\n\n" +
			widen(error) + L"\n\nTry launching Convergence again.";
		MessageBoxW(nullptr, message.c_str(), L"UT4 Community Convergence Launcher - Login Required", MB_OK | MB_ICONERROR);
		return 1;
	}

	std::wstring command_line = game_launch_command(game_path, code);
	std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
	mutable_command.push_back(L'\0');
	std::wstring working_directory = game_path;
	size_t slash = working_directory.find_last_of(L"\\/");
	if (slash != std::wstring::npos) working_directory.resize(slash);

	STARTUPINFOW startup{sizeof(startup)};
	PROCESS_INFORMATION process{};
	BOOL launched = CreateProcessW(game_path.c_str(), mutable_command.data(), nullptr, nullptr, FALSE, 0,
		nullptr, working_directory.c_str(), &startup, &process);
	if (!launched) {
		wipe(code);
		std::fprintf(stderr, "voice_login: Windows could not start UT4 (error %lu)\n", GetLastError());
		return 1;
	}
	CloseHandle(process.hThread);
	if (!voice_relay::TicketStore::clear(code_path)) {
		wipe(code);
		std::fprintf(stderr, "voice_login: UT4 started, but the used one-time login code could not be removed\n");
		CloseHandle(process.hProcess);
		return 1;
	}
	wipe(code);

	// Keep the cached relay ticket fresh for the whole UT4 session. The
	// ticket TTL is on the order of a few hours; a session that runs longer
	// than that without the relay connection ever dropping is fine (an
	// already-authenticated connection isn't re-checked), but if it *does*
	// drop after the ticket has expired, reconnecting would fail until this
	// renews it. Re-authenticate well inside the TTL for as long as UT4
	// keeps running so reconnect always has a fresh cached ticket available.
	const DWORD renewal_interval_ms = env_minutes_or("VIVOX_TICKET_RENEWAL_MINUTES", 120) * 60u * 1000u;
	for (;;) {
		std::string renewal_error;
		RenewalWaitResult result = wait_and_renew_ticket(process.hProcess, renewal_interval_ms,
			master_host, basic_auth, renewal_error);
		if (result == RenewalWaitResult::process_exited) break;
		if (result == RenewalWaitResult::wait_failed) {
			std::fprintf(stderr, "voice_login: %s\n", renewal_error.c_str());
			break;
		}
		if (result == RenewalWaitResult::account_banned) {
			std::fprintf(stderr, "voice_login: the account is banned from Convergence; closing UT4\n");
			if (!TerminateProcess(process.hProcess, 1))
				std::fprintf(stderr, "voice_login: could not close UT4 after ban (error %lu)\n", GetLastError());
			MessageBoxW(nullptr,
				L"This account is banned from Convergence voice. UT4 has been closed.",
				L"Convergence account banned", MB_OK | MB_ICONWARNING);
			break;
		}
		if (result == RenewalWaitResult::renewal_failed) {
			std::fprintf(stderr, "voice_login: background ticket renewal failed: %s\n", renewal_error.c_str());
			// Keep waiting on the game process; the next interval retries
			// with whatever ticket is currently cached.
		}
	}
	CloseHandle(process.hProcess);
	return 0;
}

bool password_login(const std::wstring& master_host, const std::string& basic_auth, const std::string& username,
	const std::string& password, std::string& access_token, std::string& error) {
	std::string body = "grant_type=password&username=" + ticket_service::url_encode(username) +
		"&password=" + ticket_service::url_encode(password);
	std::string response;
	if (!ticket_service::https_post(master_host, INTERNET_DEFAULT_HTTPS_PORT, L"/account/api/oauth/token",
			"Authorization: " + basic_auth + "\r\n", "application/x-www-form-urlencoded", body, response, error))
		return false;
	if (!ticket_service::json_string_field(response, "access_token", access_token)) {
		error = "master server login response had no access_token";
		return false;
	}
	return true;
}

bool mint_exchange_code(const std::wstring& master_host, const std::string& access_token, std::string& code,
	std::string& error) {
	std::string response;
	if (!ticket_service::https_get(master_host, INTERNET_DEFAULT_HTTPS_PORT, L"/account/api/oauth/exchange",
			"Authorization: Bearer " + access_token + "\r\n", response, error))
		return false;
	if (!ticket_service::json_string_field(response, "code", code)) {
		error = "master server exchange response had no code";
		return false;
	}
	return true;
}

bool refresh_login(const std::wstring& master_host, const std::string& basic_auth, std::string& error) {
	std::string username;
	std::string password;
	if (!load_secret(username, username_path(), error) || !load_secret(password, password_path(), error)) {
		wipe(username);
		wipe(password);
		return false;
	}
	std::string access_token;
	if (!password_login(master_host, basic_auth, username, password, access_token, error)) {
		wipe(username);
		wipe(password);
		return false;
	}
	wipe(username);
	wipe(password);
	if (!renew_voice_ticket(master_host, access_token, error)) {
		wipe(access_token);
		return false;
	}
	std::string game_code;
	bool minted = mint_exchange_code(master_host, access_token, game_code, error);
	wipe(access_token);
	if (!minted) return false;
	bool saved = save_game_exchange_code(game_code, error);
	wipe(game_code);
	return saved;
}

bool enroll_ticket(const std::wstring& ticket_host, unsigned short ticket_port, const std::string& exchange_code,
	std::vector<std::uint8_t>& ticket_bytes, voice_relay::secure::Key& relay_key, std::string& error) {
	std::string request_body = ticket_service::json_object_single_field("exchange_code", exchange_code);
	std::string response;
	if (!ticket_service::https_post(ticket_host, ticket_port, L"/enroll", std::string(), "application/json",
			request_body, response, error)) {
		std::string api_error;
		if (ticket_service::json_string_field(response, "error", api_error) && api_error == "convergence_banned")
			error = "account is banned from Convergence voice";
		return false;
	}
	std::string ticket_hex;
	if (!ticket_service::json_string_field(response, "ticket", ticket_hex)) {
		error = "ticket_service response had no ticket";
		return false;
	}
	std::string key_hex;
	if (!ticket_service::json_string_field(response, "relay_key", key_hex) ||
		!voice_relay::secure::parse_key(key_hex, relay_key, error)) {
		error = "ticket_service did not provide a valid automatic relay key; update the VPS service";
		return false;
	}
	if (ticket_hex.size() != voice_relay::Ticket::encoded_size * 2) {
		error = "ticket_service returned a malformed ticket";
		return false;
	}
	ticket_bytes.resize(ticket_hex.size() / 2);
	if (!ticket_service::hex_decode(ticket_hex, ticket_bytes.data(), ticket_bytes.size())) {
		error = "ticket_service returned a malformed ticket";
		return false;
	}
	return true;
}

bool renew_voice_ticket(const std::wstring& master_host, const std::string& access_token, std::string& error) {
	std::string enroll_code;
	if (!mint_exchange_code(master_host, access_token, enroll_code, error)) {
		error = "could not obtain the voice enrollment code: " + error;
		return false;
	}
	const std::wstring ticket_host = widen(env_or("VIVOX_TICKET_HOST", kDefaultTicketHost));
	const unsigned short ticket_port = env_port_or("VIVOX_TICKET_PORT", 443);
	std::vector<std::uint8_t> ticket_bytes;
	voice_relay::secure::Key relay_key{};
	bool enrolled = enroll_ticket(ticket_host, ticket_port, enroll_code, ticket_bytes, relay_key, error);
	wipe(enroll_code);
	if (!enrolled) {
		SecureZeroMemory(relay_key.data(), relay_key.size());
		if (error != "account is banned from Convergence voice")
			error = "voice ticket enrollment failed: " + error;
		return false;
	}

	const std::string key_path = voice_relay::secure::enrolled_key_path();
	std::vector<std::uint8_t> relay_key_bytes(relay_key.begin(), relay_key.end());
	bool key_saved = !key_path.empty() && voice_relay::TicketStore::save(relay_key_bytes, error, key_path);
	SecureZeroMemory(relay_key.data(), relay_key.size());
	SecureZeroMemory(relay_key_bytes.data(), relay_key_bytes.size());
	if (!key_saved) {
		if (key_path.empty()) error = "could not resolve the relay credential path";
		error = "could not save automatic relay credentials: " + error;
		return false;
	}
	if (!voice_relay::TicketStore::save(ticket_bytes, error)) {
		error = "could not save voice ticket: " + error;
		return false;
	}

	std::vector<std::uint8_t> verified_key;
	std::vector<std::uint8_t> verified_ticket;
	bool verified = voice_relay::TicketStore::load(verified_key, error, key_path) &&
		verified_key.size() == voice_relay::secure::Key{}.size() &&
		voice_relay::TicketStore::load(verified_ticket, error) && verified_ticket == ticket_bytes;
	if (!verified_key.empty()) SecureZeroMemory(verified_key.data(), verified_key.size());
	if (!verified_ticket.empty()) SecureZeroMemory(verified_ticket.data(), verified_ticket.size());
	if (!verified) {
		if (error.empty()) error = "cached credentials do not match the enrollment response";
		error = "saved voice credentials could not be verified: " + error;
		return false;
	}
	return true;
}

// Keeps the console open with a visible message until the user presses a
// key, so the GUI installer's CREATE_NEW_CONSOLE window doesn't vanish the
// instant this process exits -- without this, any error printed just above
// would never be readable.
void pause_before_exit() {
	std::printf("\nPress Enter to close this window...");
	std::fflush(stdout);
	HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
	DWORD mode = 0;
	if (input != INVALID_HANDLE_VALUE && GetConsoleMode(input, &mode)) {
		wchar_t discard[256]{};
		DWORD read = 0;
		ReadConsoleW(input, discard, ARRAYSIZE(discard) - 1, &read, nullptr);
	}
}

int run() {
	std::wstring master_host = widen(env_or("VIVOX_MASTER_HOST", "master-ut4.timiimit.com"));
	std::string basic_auth = env_or("VIVOX_CLIENT_BASIC_AUTH",
		"Basic MzRhMDJjZjhmNDQxNGUyOWIxNTkyMTg3NmRhMzZmOWE6ZGFhZmJjY2M3Mzc3NDUwMzlkZmZlNTNkOTRmYzc2Y2Y=");

	std::printf("UT4 account login (used once to set up automatic voice chat auth)\n");
	constexpr int max_login_attempts = 3;
	std::string access_token, error;
	bool authenticated = false;
	for (int attempt = 1; attempt <= max_login_attempts; ++attempt) {
		std::printf("Username: ");
		std::fflush(stdout);
		std::wstring username_wide;
		std::wstring password_wide;
		std::string username;
		std::string password;
		error.clear();
		if (!read_console_line(true, username_wide, error) || !utf8_from_wide(username_wide, username, error)) {
			std::fprintf(stderr, "voice_login: could not read username: %s\n", error.c_str());
			return 1;
		}
		std::printf("Password: ");
		std::fflush(stdout);
		if (!read_console_line(false, password_wide, error) || !utf8_from_wide(password_wide, password, error)) {
			wipe(password_wide);
			wipe(password);
			std::fprintf(stderr, "voice_login: could not read password: %s\n", error.c_str());
			return 1;
		}
		wipe(password_wide);

		authenticated = password_login(master_host, basic_auth, username, password, access_token, error);
		if (authenticated) {
			if (!save_login_credentials(username, password, error)) {
				wipe(password);
				wipe(access_token);
				std::fprintf(stderr, "voice_login: could not save encrypted automatic-login credentials: %s\n", error.c_str());
				return 1;
			}
		}
		wipe(password);
		if (authenticated) break;
		wipe(access_token);
		// The master server's OAuth token endpoint rejects bad credentials with
		// any 4xx status (commonly 400 invalid_grant, sometimes 401) -- not
		// just 401. Only retry on those; a 5xx or transport-level failure
		// (network down, DNS failure, etc.) won't be fixed by trying again
		// with a different password, so fail immediately in that case.
		if (error.rfind("server returned HTTP 4", 0) != 0) {
			std::fprintf(stderr, "voice_login: login failed: %s\n", error.c_str());
			return 1;
		}
		int remaining = max_login_attempts - attempt;
		if (remaining > 0) {
			std::fprintf(stderr, "Login rejected. Check the username and password. %d attempt%s remaining.\n\n",
				remaining, remaining == 1 ? "" : "s");
		}
	}
	if (!authenticated) {
		std::fprintf(stderr, "voice_login: login failed after %d attempts: %s\n", max_login_attempts, error.c_str());
		return 1;
	}

	if (!renew_voice_ticket(master_host, access_token, error)) {
		wipe(access_token);
		std::fprintf(stderr, "voice_login: %s\n", error.c_str());
		return 1;
	}

	std::string game_code;
	if (!mint_exchange_code(master_host, access_token, game_code, error)) {
		wipe(access_token);
		std::fprintf(stderr, "voice_login: could not obtain the game exchange code: %s\n", error.c_str());
		return 1;
	}
	wipe(access_token);
	if (!save_game_exchange_code(game_code, error)) {
		wipe(game_code);
		std::fprintf(stderr, "voice_login: could not save the one-time game login: %s\n", error.c_str());
		return 1;
	}
	wipe(game_code);

	std::printf("VOICE_LOGIN_OK\n");
	std::printf("The next UT4 Community Convergence Launcher start will sign in automatically.\n");
	return 0;
}

int launch_voice_client(const std::wstring& game_path) {
	const std::string script = client_data_path("Start-UT4Voice.ps1");
	if (script.empty() || GetFileAttributesA(script.c_str()) == INVALID_FILE_ATTRIBUTES ||
		game_path.find(L'"') != std::wstring::npos) {
		MessageBoxW(nullptr, L"The launch script is missing or the game path is invalid. Reinstall the complete UT4 Community Convergence Launcher package.",
			L"UT4 Community Convergence Launcher", MB_OK | MB_ICONERROR);
		return 1;
	}
	std::wstring command = L"powershell.exe -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" +
		widen(script) + L"\" -GamePath \"" + game_path + L"\"";
	std::vector<wchar_t> arguments(command.begin(), command.end());
	arguments.push_back(L'\0');
	STARTUPINFOW startup{sizeof(startup)};
	PROCESS_INFORMATION process{};
	if (!CreateProcessW(nullptr, arguments.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
		nullptr, nullptr, &startup, &process)) {
		MessageBoxW(nullptr, L"Windows could not start the voice launcher. UT4 was not launched.",
			L"UT4 Community Convergence Launcher", MB_OK | MB_ICONERROR);
		return 1;
	}
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
	if (argc == 2 && std::wstring(argv[1]) == L"--init-config") {
		std::string error;
		if (!ensure_relay_config(error)) {
			std::fprintf(stderr, "voice_login: %s\n", error.c_str());
			return 1;
		}
		return 0;
	}
	if (argc == 3 && std::wstring(argv[1]) == L"--launch-game") return launch_voice_client(argv[2]);
	if (argc == 3 && std::wstring(argv[1]) == L"--launch-game-ready") return launch_game(argv[2]);
	if (argc == 3 && std::wstring(argv[1]) == L"--query-presence") {
		std::vector<std::string> online_ids;
		std::string error;
		if (!query_relay_presence(argv[2], online_ids, error)) {
			std::fprintf(stderr, "voice_login: %s\n", error.c_str());
			return 1;
		}
		for (const std::string& account : online_ids) std::printf("%s\n", account.c_str());
		return 0;
	}
	if (argc != 1) {
		std::fprintf(stderr, "Usage: voice_login.exe [--launch-game <UT4 executable> | --query-presence <comma-separated-account-IDs>]\n");
		return 1;
	}
	int exit_code = run();
	pause_before_exit();
	return exit_code;
}
