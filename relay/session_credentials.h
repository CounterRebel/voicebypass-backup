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

	// The launcher always writes an absolute path; reject anything else rather
	// than resolve a relative path against this process's current directory.
	static bool is_absolute_path(const wchar_t* path, DWORD length) {
		const bool drive = length >= 3 && ((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')) &&
			path[1] == L':' && (path[2] == L'\\' || path[2] == L'/');
		const bool unc = length > 2 && path[0] == L'\\' && path[1] == L'\\' && path[2] != L'?' && path[2] != L'.';
		return drive || unc;
	}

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
		if (!is_absolute_path(path, length)) { error = "isolated session file path must be absolute"; return false; }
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
		const std::size_t ticket_begin = magic_size + 1;
		const std::size_t expiry_offset = ticket_begin + 1 + Ticket::account_id_size;
		const bool well_formed = output.cbData == encoded_size &&
			std::equal(magic.begin(), magic.end(), output.pbData) && output.pbData[magic_size] == 1 &&
			output.pbData[magic_size + 1] == Ticket::version;
		const bool valid = well_formed && detail::read_be64(output.pbData + expiry_offset) > unix_time_now();
		if (valid) {
			ticket.assign(output.pbData + ticket_begin, output.pbData + ticket_begin + Ticket::encoded_size);
			std::copy_n(output.pbData + ticket_begin + Ticket::encoded_size, key.size(), key.begin());
		} else {
			error = !well_formed ? "isolated session credentials have an invalid format" : "isolated session credentials have expired";
		}
		if (output.pbData) {
			SecureZeroMemory(output.pbData, output.cbData);
			LocalFree(output.pbData);
		}
		return valid;
	}
};

} // namespace voice_relay
