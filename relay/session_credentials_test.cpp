#include "session_credentials.h"
#include <cstdio>

using namespace voice_relay;

namespace {
bool write_protected(const wchar_t* path, const std::vector<std::uint8_t>& plaintext) {
	DATA_BLOB input{static_cast<DWORD>(plaintext.size()), const_cast<BYTE*>(plaintext.data())};
	DATA_BLOB output{};
	if (!CryptProtectData(&input, L"NetcodePlus Convergence voice session", nullptr, nullptr, nullptr,
		CRYPTPROTECT_UI_FORBIDDEN, &output)) return false;
	FILE* file = nullptr;
	bool ok = _wfopen_s(&file, path, L"wb") == 0 && file;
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
	int failures = 0;
	auto check = [&](bool ok, const char* text) {
		std::printf("%s: %s\n", ok ? "PASS" : "FAIL", text);
		if (!ok) ++failures;
	};
	SetEnvironmentVariableA("NCP_CONVERGENCE_MODE", nullptr);
	SetEnvironmentVariableW(L"NCP_CONVERGENCE_SESSION_FILE", nullptr);
	check(SessionCredentials::mode() == SessionCredentials::Mode::legacy,
		"missing mode preserves legacy credential behavior");
	SetEnvironmentVariableA("NCP_CONVERGENCE_MODE", "disabled");
	check(SessionCredentials::mode() == SessionCredentials::Mode::disabled,
		"disabled mode is explicit");
	SetEnvironmentVariableA("NCP_CONVERGENCE_MODE", "unexpected");
	check(SessionCredentials::mode() == SessionCredentials::Mode::invalid,
		"unknown mode fails closed");

	wchar_t directory[MAX_PATH]{};
	wchar_t path[MAX_PATH]{};
	check(GetTempPathW(MAX_PATH, directory) != 0 &&
		GetTempFileNameW(directory, L"ncv", 0, path) != 0, "temporary session path created");
	std::vector<std::uint8_t> plaintext(SessionCredentials::encoded_size, 0);
	const char magic[] = "NCPVOICE";
	std::copy_n(reinterpret_cast<const std::uint8_t*>(magic), 8, plaintext.begin());
	plaintext[8] = 1;
	plaintext[9] = Ticket::version;
	for (std::size_t i = 1; i < Ticket::encoded_size; ++i) plaintext[9 + i] = static_cast<std::uint8_t>(i);
	for (std::size_t i = 0; i < secure::Key{}.size(); ++i)
		plaintext[9 + Ticket::encoded_size + i] = static_cast<std::uint8_t>(0x80 + i);
	check(write_protected(path, plaintext), "launcher-format DPAPI session written");
	SetEnvironmentVariableA("NCP_CONVERGENCE_MODE", "session");
	SetEnvironmentVariableW(L"NCP_CONVERGENCE_SESSION_FILE", path);
	std::vector<std::uint8_t> ticket;
	secure::Key key{};
	std::string error;
	check(SessionCredentials::load(ticket, key, error) && ticket.size() == Ticket::encoded_size &&
		ticket[0] == Ticket::version && key[0] == 0x80 && key[31] == 0x9f,
		"isolated session decrypts exact ticket and relay key");
	plaintext[0] = 'X';
	check(write_protected(path, plaintext), "malformed session written");
	ticket.assign(4, 1);
	key.fill(1);
	check(!SessionCredentials::load(ticket, key, error) && ticket.empty() && key == secure::Key{},
		"malformed isolated session fails closed without credentials");

	plaintext[0] = 'N';
	const std::size_t expiry_offset = 9 + 1 + Ticket::account_id_size;
	for (std::size_t i = 0; i < 8; ++i) plaintext[expiry_offset + i] = 0;
	check(write_protected(path, plaintext), "expired-ticket session written");
	ticket.assign(4, 1);
	key.fill(1);
	check(!SessionCredentials::load(ticket, key, error) && ticket.empty() && key == secure::Key{},
		"expired isolated session fails closed without credentials");

	SetEnvironmentVariableW(L"NCP_CONVERGENCE_SESSION_FILE", L"relative-session-file.bin");
	ticket.assign(4, 1);
	key.fill(1);
	check(!SessionCredentials::load(ticket, key, error) && ticket.empty() && key == secure::Key{},
		"non-absolute session path fails closed without credentials");
	SetEnvironmentVariableW(L"NCP_CONVERGENCE_SESSION_FILE", path);

	DeleteFileW(path);
	SetEnvironmentVariableA("NCP_CONVERGENCE_MODE", nullptr);
	SetEnvironmentVariableW(L"NCP_CONVERGENCE_SESSION_FILE", nullptr);
	SecureZeroMemory(plaintext.data(), plaintext.size());
	return failures ? 1 : 0;
}
