// Per-launch Convergence credential handoff. Legacy launches remain unchanged.
#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dpapi.h>
#pragma comment(lib, "crypt32.lib")

#include "secure_transport.h"
#include "ticket.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace voice_relay {

class SessionCredentials {
public:
	enum class Mode { legacy, disabled, session, invalid };
	static constexpr std::size_t magic_size = 8;
	static constexpr std::size_t encoded_size = magic_size + 1 + Ticket::encoded_size + secure::Key{}.size();

	static Mode mode() {
		char value[16]{};
		const DWORD length = GetEnvironmentVariableA("NCP_CONVERGENCE_MODE", value, static_cast<DWORD>(sizeof(value)));
		if (length == 0) return Mode::legacy;
		if (length >= sizeof(value)) return Mode::invalid;
		const std::string text(value, length);
		if (text == "disabled") return Mode::disabled;
		if (text == "session") return Mode::session;
		return Mode::invalid;
	}

	static bool load(std::vector<std::uint8_t>& ticket, secure::Key& key, std::string& error) {
		ticket.clear();
		key.fill(0);
		if (mode() != Mode::session) { error = "isolated Convergence session is not enabled"; return false; }
		wchar_t path[32768]{};
		const DWORD length = GetEnvironmentVariableW(L"NCP_CONVERGENCE_SESSION_FILE", path,
			static_cast<DWORD>(std::size(path)));
		if (length == 0 || length >= std::size(path)) { error = "isolated session file is missing or invalid"; return false; }
		FILE* file = nullptr;
		if (_wfopen_s(&file, path, L"rb") != 0 || !file) { error = "isolated session file could not be opened"; return false; }
		std::vector<std::uint8_t> encrypted;
		std::array<std::uint8_t, 4096> buffer{};
		std::size_t count = 0;
		while ((count = std::fread(buffer.data(), 1, buffer.size(), file)) != 0) {
			if (encrypted.size() > 16384 - count) { std::fclose(file); error = "isolated session file is too large"; return false; }
			encrypted.insert(encrypted.end(), buffer.begin(), buffer.begin() + count);
		}
		const bool read_ok = std::feof(file) != 0;
		std::fclose(file);
		if (!read_ok || encrypted.empty()) { error = "isolated session file could not be read"; return false; }
		DATA_BLOB input{static_cast<DWORD>(encrypted.size()), encrypted.data()};
		DATA_BLOB output{};
		if (!CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output)) {
			SecureZeroMemory(encrypted.data(), encrypted.size());
			error = "isolated session file could not be decrypted";
			return false;
		}
		SecureZeroMemory(encrypted.data(), encrypted.size());
		const std::array<std::uint8_t, magic_size> magic{'N','C','P','V','O','I','C','E'};
		const bool valid = output.cbData == encoded_size &&
			std::equal(magic.begin(), magic.end(), output.pbData) && output.pbData[magic_size] == 1 &&
			output.pbData[magic_size + 1] == Ticket::version;
		if (valid) {
			const std::size_t ticket_begin = magic_size + 1;
			ticket.assign(output.pbData + ticket_begin, output.pbData + ticket_begin + Ticket::encoded_size);
			std::copy_n(output.pbData + ticket_begin + Ticket::encoded_size, key.size(), key.begin());
		} else {
			error = "isolated session credentials have an invalid format";
		}
		if (output.pbData) {
			SecureZeroMemory(output.pbData, output.cbData);
			LocalFree(output.pbData);
		}
		return valid;
	}
};

} // namespace voice_relay
