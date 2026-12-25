#include "audio_bridge.h"
#include "..\relay\server.h"
#include "..\ticket_service\text_util.h"
#include <cstdio>

#pragma comment(lib, "ws2_32.lib")

namespace {
std::string room() { return "M61"; }
void log_line(const char* text) { std::fprintf(stderr, "%s\n", text); }

bool write_session(const wchar_t* path, const std::vector<std::uint8_t>& ticket,
	const voice_relay::secure::Key& key) {
	std::vector<std::uint8_t> plaintext(voice_relay::SessionCredentials::encoded_size, 0);
	const char magic[] = "NCPVOICE";
	std::copy_n(reinterpret_cast<const std::uint8_t*>(magic), 8, plaintext.begin());
	plaintext[8] = 1;
	std::copy(ticket.begin(), ticket.end(), plaintext.begin() + 9);
	std::copy(key.begin(), key.end(), plaintext.begin() + 9 + ticket.size());
	DATA_BLOB input{static_cast<DWORD>(plaintext.size()), plaintext.data()};
	DATA_BLOB output{};
	bool ok = CryptProtectData(&input, L"NetcodePlus Convergence voice session", nullptr, nullptr,
		nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output) != 0;
	SecureZeroMemory(plaintext.data(), plaintext.size());
	FILE* file = nullptr;
	if (ok) ok = _wfopen_s(&file, path, L"wb") == 0 && file;
	if (ok) {
		ok = std::fwrite(output.pbData, 1, output.cbData, file) == output.cbData;
		std::fclose(file);
	}
	if (output.pbData) {
		SecureZeroMemory(output.pbData, output.cbData);
		LocalFree(output.pbData);
	}
	return ok;
}
}

int main() {
	using namespace voice_relay;
	int failures = 0;
	auto check = [&](bool ok, const char* text) {
		std::printf("%s: %s\n", ok ? "PASS" : "FAIL", text);
		if (!ok) ++failures;
	};
	secure::Key transport{}, signing{}, wrong{};
	transport.fill(17);
	signing.fill(39);
	wrong.fill(99);
	Ticket ticket;
	ticket.account_id.fill(5);
	ticket.expires_at_unix = unix_time_now() + 60;
	std::vector<std::uint8_t> encoded;
	std::string error;
	Server server;
	bool ok = issue_ticket(signing, ticket, encoded, error) && server.start(0, transport, error);
	wchar_t directory[MAX_PATH]{}, path[MAX_PATH]{};
	ok = ok && GetTempPathW(MAX_PATH, directory) != 0 && GetTempFileNameW(directory, L"ncv", 0, path) != 0 &&
		write_session(path, encoded, transport);
	check(ok, "isolated audio test setup succeeds");
	SetEnvironmentVariableA("VIVOX_RELAY_KEY", ticket_service::hex_encode(wrong.data(), wrong.size()).c_str());
	SetEnvironmentVariableA("NCP_CONVERGENCE_MODE", "session");
	SetEnvironmentVariableW(L"NCP_CONVERGENCE_SESSION_FILE", path);
	stub_sdk::AudioBridge::room_hook = room;
	stub_sdk::AudioBridge::log_hook = log_line;
	stub_sdk::AudioBridge bridge;
	bridge.start_tracking("127.0.0.1", server.port());
	const auto deadline = GetTickCount64() + 5000;
	while (ok && GetTickCount64() < deadline && server.connection_count() == 0) ok = server.tick(5, error);
	const auto stable_until = GetTickCount64() + 500;
	while (ok && GetTickCount64() < stable_until) ok = server.tick(5, error);
	check(ok && server.connection_count() == 1,
		"audio bridge uses isolated file key instead of legacy environment key");
	bridge.stop();
	while (ok && server.connection_count() != 0) ok = server.tick(5, error);
	SetEnvironmentVariableA("NCP_CONVERGENCE_MODE", "disabled");
	bridge.start_tracking("127.0.0.1", server.port());
	for (int i = 0; ok && i < 50; ++i) ok = server.tick(5, error);
	check(ok && !bridge.relay_connected() && server.connection_count() == 0,
		"disabled launcher mode starts no voice connection");
	bridge.stop();
	server.close();
	DeleteFileW(path);
	SetEnvironmentVariableA("NCP_CONVERGENCE_MODE", nullptr);
	SetEnvironmentVariableW(L"NCP_CONVERGENCE_SESSION_FILE", nullptr);
	return failures ? 1 : 0;
}
