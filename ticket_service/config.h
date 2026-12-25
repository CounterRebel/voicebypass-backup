// Environment-driven configuration for the ticket-issuing service, mirroring
// relay/secure_transport.h's VIVOX_RELAY_KEY loader but for this service's
// own, separate secret and settings. VIVOX_TICKET_KEY is shared only with
// the relay for verification; it must never reach game clients.
#pragma once

#include "text_util.h"
#include "../relay/secure_transport.h"
#include <windows.h>
#include <wincrypt.h>
#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>

#pragma comment(lib, "crypt32.lib")

namespace ticket_service {

struct Config {
	voice_relay::secure::Key ticket_key{};
	voice_relay::secure::Key relay_key{};
	bool provision_relay_key = false;
	// The real account/game API domain, found in the client's own
	// Engine.ini under [OnlineSubsystemMcp.AccountServiceMcp] Domain=
	// -- NOT the marketing site at ut4.timiimit.com, which fronts a
	// different web app behind the same Cloudflare account and returns
	// HTTP 405 for these API calls.
	std::wstring master_server_host = L"master-ut4.timiimit.com";
	// Loopback by default: this service carries one-time exchange codes and
	// signed tickets, so it must sit behind a TLS-terminating reverse proxy
	// rather than accept plaintext connections from the internet directly.
	std::string bind_address = "127.0.0.1";
	unsigned short port = 8743;
	std::uint64_t ticket_ttl_seconds = 6 * 60 * 60;
	// The relay voice-ban list is also the Convergence ban authority. When
	// configured, it blocks enrollment and is checked by active launcher workers.
	std::string convergence_ban_list;
	// The source default identifies the Launcher OAuth client in the master
	// server. Deployment can override it with UT4_CLIENT_BASIC_AUTH.
	std::string client_basic_auth =
		"Basic MzRhMDJjZjhmNDQxNGUyOWIxNTkyMTg3NmRhMzZmOWE6ZGFhZmJjY2M3Mzc3NDUwMzlkZmZlNTNkOTRmYzc2Y2Y=";
	std::string client_id;
};

inline bool basic_auth_client_id(const std::string& header, std::string& client_id) {
	constexpr char prefix[] = "Basic ";
	if (header.rfind(prefix, 0) != 0) return false;
	DWORD size = 0;
	const char* encoded = header.c_str() + sizeof(prefix) - 1;
	if (!CryptStringToBinaryA(encoded, 0, CRYPT_STRING_BASE64, nullptr, &size, nullptr, nullptr) || size == 0 || size > 1024)
		return false;
	std::vector<std::uint8_t> decoded(size);
	if (!CryptStringToBinaryA(encoded, 0, CRYPT_STRING_BASE64, decoded.data(), &size, nullptr, nullptr)) return false;
	const auto colon = std::find(decoded.begin(), decoded.begin() + size, static_cast<std::uint8_t>(':'));
	if (colon == decoded.begin() || colon == decoded.begin() + size) return false;
	client_id.assign(decoded.begin(), colon);
	return client_id.size() == 32 && std::all_of(client_id.begin(), client_id.end(), [](char value) {
		return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f') || (value >= 'A' && value <= 'F');
	});
}

inline std::string env_string(const char* name, const std::string& fallback) {
	char value[1024]{};
	DWORD length = GetEnvironmentVariableA(name, value, static_cast<DWORD>(sizeof(value)));
	if (length == 0 || length >= sizeof(value)) return fallback;
	return std::string(value, length);
}

inline bool load_config_from_environment(Config& config, std::string& error) {
	char key_text[65]{};
	DWORD key_length = GetEnvironmentVariableA("VIVOX_TICKET_KEY", key_text, static_cast<DWORD>(sizeof(key_text)));
	if (key_length == 0) { error = "VIVOX_TICKET_KEY is not set"; return false; }
	if (key_length >= sizeof(key_text)) { error = "VIVOX_TICKET_KEY is too long"; return false; }
	if (!hex_decode(std::string_view(key_text, key_length), config.ticket_key.data(), config.ticket_key.size())) {
		error = "VIVOX_TICKET_KEY must contain exactly 64 hexadecimal characters";
		return false;
	}

	char relay_text[65]{};
	DWORD relay_length = GetEnvironmentVariableA("VIVOX_RELAY_KEY", relay_text, sizeof(relay_text));
	if (relay_length != 0) {
		if (relay_length >= sizeof(relay_text) || !voice_relay::secure::parse_key(
			std::string_view(relay_text, relay_length), config.relay_key, error)) return false;
		config.provision_relay_key = true;
	}
	SecureZeroMemory(relay_text, sizeof(relay_text));
	std::string host = env_string("MASTER_SERVER_HOST", "master-ut4.timiimit.com");
	config.master_server_host.assign(host.begin(), host.end());
	config.bind_address = env_string("TICKET_SERVICE_BIND_ADDRESS", "127.0.0.1");

	std::string port_text = env_string("TICKET_SERVICE_PORT", "8743");
	char* end = nullptr;
	unsigned long port = std::strtoul(port_text.c_str(), &end, 10);
	if (end == port_text.c_str() || *end != '\0' || port == 0 || port > 65535) {
		error = "TICKET_SERVICE_PORT must be a port number between 1 and 65535";
		return false;
	}
	config.port = static_cast<unsigned short>(port);

	std::string ttl_text = env_string("TICKET_TTL_SECONDS", "21600");
	end = nullptr;
	unsigned long long ttl = std::strtoull(ttl_text.c_str(), &end, 10);
	if (end == ttl_text.c_str() || *end != '\0' || ttl == 0) {
		error = "TICKET_TTL_SECONDS must be a positive integer";
		return false;
	}
	config.ticket_ttl_seconds = ttl;

	std::string override_auth = env_string("UT4_CLIENT_BASIC_AUTH", "");
	if (!override_auth.empty()) config.client_basic_auth = override_auth;
	if (!basic_auth_client_id(config.client_basic_auth, config.client_id)) {
		error = "UT4_CLIENT_BASIC_AUTH is not a valid Basic credential with a 32-character client id";
		return false;
	}
	config.convergence_ban_list = env_string("CONVERGENCE_BAN_LIST", "");
	return true;
}

} // namespace ticket_service
