// Standalone ticket-issuing service.
//
// Exposes POST /enroll plus a signed-ticket /convergence-status check. Enrollment
// redeems the one-time exchange code against the unmodified UT4MasterServer,
// learns the real account_id from it, and returns {"ticket":"<hex>"} signed
// with VIVOX_TICKET_KEY (relay/ticket.h). It never asks for or sees a
// player's password. The signing key is shared only with the verifying relay.
//
// This listens in plaintext on a loopback address by default: run it behind
// a TLS-terminating reverse proxy (the same way the relay itself should be
// fronted) rather than exposing it directly to the internet, since exchange
// codes and tickets both cross the wire here.
// winsock2.h must be included before any header that pulls in windows.h
// (config.h, winhttp_master_client.h), or windows.h drags in the legacy
// winsock.h first and the two conflict.
#include <winsock2.h>
#include <ws2tcpip.h>
#include "config.h"
#include "enroll.h"
#include "text_util.h"
#include "winhttp_master_client.h"
#include "../relay/ban_list.h"
#include <windows.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#pragma comment(lib, "ws2_32.lib")

namespace {

constexpr std::size_t max_request_bytes = 8192;
constexpr int io_timeout_ms = 10000;

std::uint64_t unix_time_now() {
	return static_cast<std::uint64_t>(
		std::chrono::duration_cast<std::chrono::seconds>(
			std::chrono::system_clock::now().time_since_epoch())
			.count());
}

void send_response(SOCKET client, int status, const char* status_text, const std::string& json_body) {
	std::string response = "HTTP/1.1 " + std::to_string(status) + " " + status_text + "\r\n"
		"Content-Type: application/json\r\n"
		"Content-Length: " + std::to_string(json_body.size()) + "\r\n"
		"Connection: close\r\n\r\n" + json_body;
	std::size_t sent = 0;
	while (sent < response.size()) {
		int count = send(client, response.data() + sent, static_cast<int>(response.size() - sent), 0);
		if (count <= 0) return;
		sent += static_cast<std::size_t>(count);
	}
}

// Reads a bounded HTTP request (headers + body, if Content-Length says so).
// Returns false if the peer sends something this minimal server cannot or
// should not try to parse (oversized, no terminator, malformed length).
bool read_request(SOCKET client, std::string& method, std::string& path, std::string& body) {
	std::string buffer;
	buffer.reserve(1024);
	char chunk[1024];
	std::size_t header_end = std::string::npos;
	while (header_end == std::string::npos) {
		int count = recv(client, chunk, sizeof(chunk), 0);
		if (count <= 0) return false;
		buffer.append(chunk, static_cast<std::size_t>(count));
		if (buffer.size() > max_request_bytes) return false;
		header_end = buffer.find("\r\n\r\n");
	}
	std::string headers = buffer.substr(0, header_end);
	std::size_t line_end = headers.find("\r\n");
	std::string request_line = line_end == std::string::npos ? headers : headers.substr(0, line_end);
	std::size_t first_space = request_line.find(' ');
	std::size_t second_space = request_line.find(' ', first_space == std::string::npos ? 0 : first_space + 1);
	if (first_space == std::string::npos || second_space == std::string::npos) return false;
	method = request_line.substr(0, first_space);
	path = request_line.substr(first_space + 1, second_space - first_space - 1);

	std::size_t content_length = 0;
	std::size_t marker = headers.find("Content-Length:");
	if (marker == std::string::npos) marker = headers.find("content-length:");
	if (marker != std::string::npos) {
		std::size_t value_start = marker + std::strlen("Content-Length:");
		content_length = static_cast<std::size_t>(std::strtoul(headers.c_str() + value_start, nullptr, 10));
	}
	if (content_length > max_request_bytes) return false;

	std::string already_read = buffer.substr(header_end + 4);
	while (already_read.size() < content_length) {
		int count = recv(client, chunk, sizeof(chunk), 0);
		if (count <= 0) return false;
		already_read.append(chunk, static_cast<std::size_t>(count));
		if (already_read.size() > max_request_bytes) return false;
	}
	body = already_read.substr(0, content_length);
	return true;
}

bool convergence_banned(const ticket_service::Config& config, const voice_relay::AccountId& account,
	bool& banned, std::string& error) {
	banned = false;
	if (config.convergence_ban_list.empty()) return true;
	voice_relay::BanList bans;
	if (!voice_relay::load_ban_list(config.convergence_ban_list, bans, error)) return false;
	banned = bans.find(account) != bans.end();
	return true;
}

void handle_connection(SOCKET client, ticket_service::Config config) {
	DWORD timeout = io_timeout_ms;
	setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
	setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));

	std::string method, path, body;
	if (!read_request(client, method, path, body) || method != "POST") {
		send_response(client, 404, "Not Found", ticket_service::json_object_single_field("error", "not found"));
		closesocket(client);
		return;
	}

	if (path == "/configuration") {
		const std::string response = "{\"oauth_client_id\":\"" + config.client_id +
			"\",\"relay_key_provisioned\":" + (config.provision_relay_key ? "true" : "false") +
			",\"ticket_ttl_seconds\":" + std::to_string(config.ticket_ttl_seconds) + "}";
		send_response(client, 200, "OK", response);
		closesocket(client);
		return;
	}

	if (path == "/convergence-status") {
		std::string ticket_hex;
		if (!ticket_service::json_string_field(body, "ticket", ticket_hex)) {
			send_response(client, 400, "Bad Request",
				ticket_service::json_object_single_field("error", "missing ticket"));
			closesocket(client);
			return;
		}
		std::vector<std::uint8_t> encoded_ticket(voice_relay::Ticket::encoded_size);
		if (!ticket_service::hex_decode(ticket_hex, encoded_ticket.data(), encoded_ticket.size())) {
			send_response(client, 401, "Unauthorized",
				ticket_service::json_object_single_field("error", "invalid ticket"));
			closesocket(client);
			return;
		}
		voice_relay::AccountId account{};
		std::string error;
		// This endpoint grants no game or relay access; it only authenticates the
		// account identity for a ban lookup. Accept an expired but correctly signed
		// ticket so the resident worker can keep checking after ticket renewal.
		if (!voice_relay::verify_ticket(config.ticket_key, encoded_ticket, 0, account, error)) {
			send_response(client, 401, "Unauthorized",
				ticket_service::json_object_single_field("error", "invalid ticket"));
			closesocket(client);
			return;
		}
		bool banned = false;
		if (!convergence_banned(config, account, banned, error)) {
			std::fprintf(stderr, "ticket_service: convergence ban check failed: %s\n", error.c_str());
			send_response(client, 503, "Service Unavailable",
				ticket_service::json_object_single_field("error", "ban check unavailable"));
			closesocket(client);
			return;
		}
		if (banned) {
			send_response(client, 403, "Forbidden",
				ticket_service::json_object_single_field("error", "convergence_banned"));
		} else {
			send_response(client, 200, "OK", "{\"banned\":false}");
		}
		closesocket(client);
		return;
	}

	if (path != "/enroll") {
		send_response(client, 404, "Not Found", ticket_service::json_object_single_field("error", "not found"));
		closesocket(client);
		return;
	}
	std::string exchange_code;
	if (!ticket_service::json_string_field(body, "exchange_code", exchange_code)) {
		send_response(client, 400, "Bad Request",
			ticket_service::json_object_single_field("error", "missing exchange_code"));
		closesocket(client);
		return;
	}

	ticket_service::WinHttpMasterClient master_client(config.master_server_host, config.client_basic_auth);
	std::vector<std::uint8_t> encoded_ticket;
	voice_relay::AccountId account{};
	std::string error;
	if (!ticket_service::enroll_account(master_client, config.ticket_key, exchange_code,
			config.ticket_ttl_seconds, unix_time_now(), encoded_ticket, error, &account)) {
		std::fprintf(stderr, "ticket_service: enrollment failed: %s\n", error.c_str());
		send_response(client, 401, "Unauthorized", ticket_service::json_object_single_field("error", "enrollment failed"));
		closesocket(client);
		return;
	}
	bool banned = false;
	if (!convergence_banned(config, account, banned, error)) {
		std::fprintf(stderr, "ticket_service: convergence ban check failed: %s\n", error.c_str());
		send_response(client, 503, "Service Unavailable",
			ticket_service::json_object_single_field("error", "ban check unavailable"));
		closesocket(client);
		return;
	}
	if (banned) {
		send_response(client, 403, "Forbidden",
			ticket_service::json_object_single_field("error", "convergence_banned"));
		closesocket(client);
		return;
	}

	std::string ticket_hex = ticket_service::hex_encode(encoded_ticket.data(), encoded_ticket.size());
	std::string response = ticket_service::json_object_single_field("ticket", ticket_hex);
	if (config.provision_relay_key) {
		response.pop_back();
		response += ",\"relay_key\":\"" + ticket_service::hex_encode(config.relay_key.data(), config.relay_key.size()) + "\"}";
	}
	send_response(client, 200, "OK", response);
	closesocket(client);
}

} // namespace

int main() {
	ticket_service::Config config;
	std::string error;
	if (!ticket_service::load_config_from_environment(config, error)) {
		std::fprintf(stderr, "ticket_service: %s\n", error.c_str());
		return 2;
	}

	WSADATA data{};
	if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
		std::fprintf(stderr, "ticket_service: WSAStartup failed\n");
		return 1;
	}

	SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (listener == INVALID_SOCKET) {
		std::fprintf(stderr, "ticket_service: socket failed: %d\n", WSAGetLastError());
		return 1;
	}
	BOOL exclusive = TRUE;
	setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));

	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_port = htons(config.port);
	if (InetPtonA(AF_INET, config.bind_address.c_str(), &address.sin_addr) != 1) {
		std::fprintf(stderr, "ticket_service: invalid bind address %s\n", config.bind_address.c_str());
		return 2;
	}
	if (bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR) {
		std::fprintf(stderr, "ticket_service: bind failed: %d\n", WSAGetLastError());
		return 1;
	}
	if (listen(listener, SOMAXCONN) == SOCKET_ERROR) {
		std::fprintf(stderr, "ticket_service: listen failed: %d\n", WSAGetLastError());
		return 1;
	}

	std::printf("ticket_service listening on %s:%u (POST /enroll)\n", config.bind_address.c_str(), config.port);
	std::fflush(stdout);
	for (;;) {
		SOCKET client = accept(listener, nullptr, nullptr);
		if (client == INVALID_SOCKET) continue;
		std::thread(handle_connection, client, config).detach();
	}
}
