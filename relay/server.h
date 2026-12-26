// Authenticated, encrypted TCP relay. Calls to Server must be serialized.
#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>
#include "protocol.h"
#include "secure_transport.h"
#include "observer_snapshot.h"
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace voice_relay {

class Server {
public:
	static constexpr std::size_t max_connections = FD_SETSIZE - 1;
	static constexpr std::size_t max_pending_bytes = 32768;
	static constexpr std::uint64_t heartbeat_timeout_ms = 90000;
	static constexpr std::uint64_t observer_handshake_timeout_ms = 5000;
	Server() = default;
	explicit Server(std::function<std::uint64_t()> monotonic_clock) : monotonic_clock_(std::move(monotonic_clock)) {}
	Server(const Server&) = delete;
	Server& operator=(const Server&) = delete;
	~Server() { close(); }

	bool start(std::uint16_t port, std::string& error) {
		return start("127.0.0.1", port, error);
	}

	bool start(std::uint16_t port, const secure::Key& key, std::string& error) {
		return start("127.0.0.1", port, key, error);
	}

	bool start(const std::string& bindAddress, std::uint16_t port, std::string& error) {
		if (started_) { error = "server already started"; return false; }
		secure::Key key{};
		if (!secure::load_key_from_environment(key, error)) return false;
		secure::Key previous_key{};
		bool has_previous_key = false;
		if (!secure::load_previous_key_from_environment(previous_key, has_previous_key, error)) {
			SecureZeroMemory(key.data(), key.size());
			return false;
		}
		char ticket_text[65]{};
		DWORD length = GetEnvironmentVariableA("VIVOX_TICKET_KEY", ticket_text, sizeof(ticket_text));
		char previous_ticket_text[65]{};
		DWORD previous_ticket_length = GetEnvironmentVariableA("VIVOX_TICKET_KEY_PREVIOUS", previous_ticket_text, sizeof(previous_ticket_text));
		char ban_path[32768]{};
		DWORD ban_length = GetEnvironmentVariableA("VIVOX_BAN_LIST", ban_path, sizeof(ban_path));
		BanList bans;
		if (ban_length >= sizeof(ban_path) || (ban_length != 0 && !load_ban_list(ban_path, bans, error))) {
			if (ban_length >= sizeof(ban_path)) error = "VIVOX_BAN_LIST path is too long";
			SecureZeroMemory(key.data(), key.size());
			SecureZeroMemory(previous_key.data(), previous_key.size());
			return false;
		}
		if (ban_length != 0 && length == 0) {
			error = "VIVOX_BAN_LIST requires VIVOX_TICKET_KEY";
			SecureZeroMemory(key.data(), key.size());
			SecureZeroMemory(previous_key.data(), previous_key.size());
			return false;
		}
		if (previous_ticket_length != 0 && length == 0) {
			error = "VIVOX_TICKET_KEY_PREVIOUS requires VIVOX_TICKET_KEY";
			SecureZeroMemory(key.data(), key.size());
			SecureZeroMemory(previous_key.data(), previous_key.size());
			return false;
		}
		char observer_port_text[16]{};
		DWORD observer_port_length = GetEnvironmentVariableA("VIVOX_OBSERVER_PORT", observer_port_text, sizeof(observer_port_text));
		char observer_account_text[64]{};
		DWORD observer_account_length = GetEnvironmentVariableA("VIVOX_OBSERVER_ACCOUNT_ID", observer_account_text, sizeof(observer_account_text));
		char observer_bind_text[256]{};
		DWORD observer_bind_length = GetEnvironmentVariableA("VIVOX_OBSERVER_BIND_ADDRESS", observer_bind_text, sizeof(observer_bind_text));
		if (observer_port_length >= sizeof(observer_port_text) || observer_bind_length >= sizeof(observer_bind_text)) {
			error = observer_port_length >= sizeof(observer_port_text) ?
				"VIVOX_OBSERVER_PORT is too long" : "VIVOX_OBSERVER_BIND_ADDRESS is too long";
			SecureZeroMemory(key.data(), key.size());
			SecureZeroMemory(previous_key.data(), previous_key.size());
			return false;
		}
		unsigned long observer_port_value = 0;
		AccountId observer_account_id{};
		if (observer_port_length != 0) {
			char* end = nullptr;
			errno = 0;
			observer_port_value = std::strtoul(observer_port_text, &end, 10);
			if (errno != 0 || end == observer_port_text || *end != '\0' || observer_port_value > 65535) {
				error = "invalid VIVOX_OBSERVER_PORT";
				SecureZeroMemory(key.data(), key.size());
				SecureZeroMemory(previous_key.data(), previous_key.size());
				return false;
			}
			if (length == 0) {
				error = "VIVOX_OBSERVER_PORT requires VIVOX_TICKET_KEY";
				SecureZeroMemory(key.data(), key.size());
				SecureZeroMemory(previous_key.data(), previous_key.size());
				return false;
			}
			if (observer_account_length != 32 ||
				!ticket_service::hex_decode(std::string_view(observer_account_text, observer_account_length),
					observer_account_id.data(), observer_account_id.size())) {
				error = "VIVOX_OBSERVER_PORT requires a 32 hex character VIVOX_OBSERVER_ACCOUNT_ID";
				SecureZeroMemory(key.data(), key.size());
				SecureZeroMemory(previous_key.data(), previous_key.size());
				return false;
			}
		}
		secure::Key observer_ticket_key{};
		secure::Key observer_ticket_key_previous{};
		bool has_observer_ticket_key_previous = false;
		if (length != 0) {
			secure::Key ticket_key{};
			if (length >= sizeof(ticket_text) || !secure::parse_key(std::string_view(ticket_text, length), ticket_key, error)) {
				error = "invalid VIVOX_TICKET_KEY";
				SecureZeroMemory(key.data(), key.size());
				SecureZeroMemory(previous_key.data(), previous_key.size());
				return false;
			}
			if (previous_ticket_length != 0) {
				secure::Key previous_ticket_key{};
				if (previous_ticket_length >= sizeof(previous_ticket_text) ||
					!secure::parse_key(std::string_view(previous_ticket_text, previous_ticket_length), previous_ticket_key, error)) {
					error = "invalid VIVOX_TICKET_KEY_PREVIOUS";
					SecureZeroMemory(key.data(), key.size());
					SecureZeroMemory(previous_key.data(), previous_key.size());
					SecureZeroMemory(ticket_key.data(), ticket_key.size());
					return false;
				}
				processor_ = protocol::Processor(ticket_key, previous_ticket_key, &unix_time_now, std::move(bans));
				if (observer_port_length != 0) {
					observer_ticket_key_previous = previous_ticket_key;
					has_observer_ticket_key_previous = true;
				}
				SecureZeroMemory(previous_ticket_key.data(), previous_ticket_key.size());
			} else {
				processor_ = protocol::Processor(ticket_key, &unix_time_now, std::move(bans));
			}
			if (observer_port_length != 0) observer_ticket_key = ticket_key;
			SecureZeroMemory(ticket_key.data(), ticket_key.size());
			SecureZeroMemory(ticket_text, sizeof(ticket_text));
			SecureZeroMemory(previous_ticket_text, sizeof(previous_ticket_text));
		} else {
			processor_ = protocol::Processor();
		}
		// Client-declared team color is never an authorization boundary. Team
		// audio stays rejected until a trusted observer attaches a roster below.
		processor_.require_verified_team_routing();
		if (observer_port_length != 0) {
			observer_identity_required_ = true;
			observer_account_id_ = observer_account_id;
			observer_ticket_key_ = observer_ticket_key;
			observer_ticket_key_previous_ = observer_ticket_key_previous;
			has_observer_ticket_key_previous_ = has_observer_ticket_key_previous;
			observer_roster_ = &production_observer_roster_;
			processor_.enable_verified_team_routing(production_observer_roster_, monotonic_clock_);
		}
		bool result = start(bindAddress, port, key, has_previous_key ? &previous_key : nullptr, error);
		if (result && observer_port_length != 0) {
			const std::string observerBind = observer_bind_length != 0 ?
				std::string(observer_bind_text, observer_bind_length) : std::string("127.0.0.1");
			result = start_observer_listener(observerBind, static_cast<std::uint16_t>(observer_port_value), error);
		}
		SecureZeroMemory(key.data(), key.size());
		SecureZeroMemory(previous_key.data(), previous_key.size());
		SecureZeroMemory(observer_ticket_key.data(), observer_ticket_key.size());
		SecureZeroMemory(observer_ticket_key_previous.data(), observer_ticket_key_previous.size());
		return result;
	}

	bool start(const std::string& bindAddress, std::uint16_t port, const secure::Key& key, std::string& error) {
		return start(bindAddress, port, key, nullptr, error);
	}

	bool start(const std::string& bindAddress, std::uint16_t port, const secure::Key& key,
		const secure::Key* previousKey, std::string& error) {
		if (started_) { error = "server already started"; return false; }
		if (bindAddress.empty()) { error = "bind address must not be empty"; return false; }
		current_key_ = key;
		if (!secure::derive_key_id(current_key_, current_key_id_, error)) return false;
		has_previous_key_ = previousKey != nullptr;
		if (has_previous_key_) {
			previous_key_ = *previousKey;
			if (!secure::derive_key_id(previous_key_, previous_key_id_, error)) return false;
		} else {
			previous_key_ = secure::Key{};
			previous_key_id_ = secure::KeyId{};
		}
		WSADATA data{};
		int status = WSAStartup(MAKEWORD(2, 2), &data);
		if (status != 0) { error = "WSAStartup failed: " + std::to_string(status); return false; }
		started_ = true;
		listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (listener_ == INVALID_SOCKET) return start_error(error, "socket");
		// Exclusive binding prevents a second process sharing the loopback port.
		BOOL exclusive = TRUE;
		if (setsockopt(listener_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
			reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) == SOCKET_ERROR)
			return start_error(error, "setsockopt");
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_port = htons(port);
		if (InetPtonA(AF_INET, bindAddress.c_str(), &address.sin_addr) != 1)
			return start_error(error, "invalid IPv4 bind address");
		if (bind(listener_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR)
			return start_error(error, "bind");
		if (listen(listener_, SOMAXCONN) == SOCKET_ERROR) return start_error(error, "listen");
		u_long nonblocking = 1;
		if (ioctlsocket(listener_, FIONBIO, &nonblocking) == SOCKET_ERROR) return start_error(error, "ioctlsocket");
		int length = sizeof(address);
		if (getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) == SOCKET_ERROR)
			return start_error(error, "getsockname");
		port_ = ntohs(address.sin_port);
		return true;
	}

	std::uint16_t port() const { return port_; }
	std::uint16_t observer_port() const { return observer_port_; }
	std::size_t connection_count() const { return clients_.size(); }

#ifdef VOICE_RELAY_TESTING
	void set_verified_routing_for_test(const secure::Key& ticket_key, const VerifiedRoster& roster,
		std::function<std::uint64_t()> wall_clock) {
		if (!started_ || !clients_.empty()) throw std::logic_error("test routing must be set before clients connect");
		processor_ = protocol::Processor(ticket_key, std::move(wall_clock));
		processor_.enable_verified_team_routing(roster, monotonic_clock_);
	}
	void set_observer_receiver_for_test(VerifiedRoster& roster) {
		if (!started_ || !clients_.empty() || observer_roster_) throw std::logic_error("test observer must be set before clients connect");
		roster.invalidate();
		observer_roster_ = &roster;
	}
	std::size_t pending_verified_audio_for_test() const {
		std::size_t count = 0;
		for (const auto& pair : clients_) count += pair.second.audio_guards.size();
		return count;
	}
	void set_send_limit_for_test(std::size_t limit) { test_send_limit_ = limit; }
	std::size_t sent_verified_audio_for_test() const {
		for (const auto& pair : clients_)
			if (!pair.second.audio_guards.empty()) return pair.second.sent;
		return 0;
	}
#endif

	bool tick(long timeout_ms, std::string& error) {
		if (listener_ == INVALID_SOCKET || timeout_ms < 0) { error = "server is not started or timeout is negative"; return false; }
		fd_set reads, writes;
		FD_ZERO(&reads);
		FD_ZERO(&writes);
		FD_SET(listener_, &reads);
		if (observer_listener_ != INVALID_SOCKET) FD_SET(observer_listener_, &reads);
		const std::uint64_t before_select = monotonic_clock_();
		for (const auto& pair : clients_) {
			const Client& client = pair.second;
			FD_SET(client.socket, &reads);
			if (client.sent < client.pending.size()) FD_SET(client.socket, &writes);
			if (client.heartbeat_enabled) {
				const std::uint64_t elapsed = before_select - client.last_heartbeat_ms;
				const std::uint64_t remaining = elapsed >= heartbeat_timeout_ms ? 0 : heartbeat_timeout_ms - elapsed;
				if (remaining < static_cast<std::uint64_t>(timeout_ms)) timeout_ms = static_cast<long>(remaining);
			}
	if (observer_roster_ && client.is_observer) {
		const bool challenging = client.authenticated && (client.ticket_verified || !observer_identity_required_);
		const std::uint64_t started = challenging ? client.observer_challenge_at_ms : client.observer_accepted_at_ms;
		const std::uint64_t limit = challenging ? VerifiedRoster::max_age_ms : observer_handshake_timeout_ms;
		const std::uint64_t elapsed = before_select < started ? limit : before_select - started;
		const std::uint64_t remaining = elapsed >= limit ? 0 : limit - elapsed;
		if (remaining < static_cast<std::uint64_t>(timeout_ms)) timeout_ms = static_cast<long>(remaining);
	}
}
		timeval timeout{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
		int selected = select(0, &reads, &writes, nullptr, &timeout);
		if (selected == SOCKET_ERROR) { error = "select failed: " + std::to_string(WSAGetLastError()); return false; }
		const std::uint64_t now = monotonic_clock_();
		// Process only sockets included in the fd_sets; newly accepted peers wait for the next tick.
		for (auto& pair : clients_) {
			Client& client = pair.second;
if (observer_roster_ && client.is_observer) {
	const bool challenging = client.authenticated && (client.ticket_verified || !observer_identity_required_);
	const std::uint64_t started = challenging ? client.observer_challenge_at_ms : client.observer_accepted_at_ms;
	const std::uint64_t limit = challenging ? VerifiedRoster::max_age_ms : observer_handshake_timeout_ms;
	if (now < started || now - started >= limit) {
		std::fprintf(stderr, "relay: observer timed out or clock moved backward\n");
		client.closing = true;
	}
}
			if (client.heartbeat_enabled && now - client.last_heartbeat_ms >= heartbeat_timeout_ms) {
				std::fprintf(stderr, "relay: heartbeat timed out for client id=%llu\n",
					static_cast<unsigned long long>(pair.first));
				client.closing = true;
			}
			if (client.closing) continue;
			if (FD_ISSET(client.socket, &writes)) flush(client);
			if (!client.closing && FD_ISSET(client.socket, &reads)) receive(pair.first, client);
		}
		// Notifications can fill another output queue; drain resulting closures before returning.
		bool removed;
		do {
			removed = false;
			for (auto it = clients_.begin(); it != clients_.end();) {
				if (!it->second.closing) { ++it; continue; }
				remove(it->first, it->second, true);
				it = clients_.erase(it);
				removed = true;
			}
		} while (removed);
		if (FD_ISSET(listener_, &reads) && !accept_one(error)) return false;
		if (observer_listener_ != INVALID_SOCKET && FD_ISSET(observer_listener_, &reads) && !accept_observer_one(error)) return false;
		return true;
	}

	void close() {
		for (auto& pair : clients_) remove(pair.first, pair.second, false);
		clients_.clear();
		if (listener_ != INVALID_SOCKET) { close_socket(listener_); listener_ = INVALID_SOCKET; }
		if (started_) {
			if (WSACleanup() == SOCKET_ERROR) std::fprintf(stderr, "relay: WSACleanup failed: %d\n", WSAGetLastError());
			started_ = false;
		}
		port_ = 0;
		SecureZeroMemory(current_key_.data(), current_key_.size());
		SecureZeroMemory(previous_key_.data(), previous_key_.size());
		has_previous_key_ = false;
		if (observer_listener_ != INVALID_SOCKET) { close_socket(observer_listener_); observer_listener_ = INVALID_SOCKET; }
		observer_port_ = 0;
		SecureZeroMemory(observer_ticket_key_.data(), observer_ticket_key_.size());
		SecureZeroMemory(observer_ticket_key_previous_.data(), observer_ticket_key_previous_.size());
		observer_roster_ = nullptr;
		observer_identity_required_ = false;
		observer_slot_taken_ = false;
	}

private:
	struct Client {
		SOCKET socket = INVALID_SOCKET;
		FrameDecoder decoder;
		std::vector<std::uint8_t> pending;
		std::size_t sent = 0;
		std::vector<protocol::Processor::QueuedAudioGuard> audio_guards;
		std::uint64_t dropped_audio_frames = 0;
		std::uint64_t last_heartbeat_ms = 0;
		bool closing = false;
		bool authenticated = false;
		bool heartbeat_enabled = false;
		int handshake_step = 0;
		secure::Key psk{};
		secure::Nonce client_nonce{};
		secure::Nonce server_nonce{};
		secure::Channel channel;
		bool is_observer = false;
		bool ticket_verified = false;
		std::unique_ptr<ObserverChallenge> observer_challenge;
		std::uint64_t observer_accepted_at_ms = 0;
		std::uint64_t observer_challenge_at_ms = 0;
	};

	static std::string local_timestamp() {
		SYSTEMTIME now{};
		GetLocalTime(&now);
		char text[64]{};
		std::snprintf(text, sizeof(text), "%04u-%02u-%02u %02u:%02u:%02u.%03u",
			static_cast<unsigned>(now.wYear), static_cast<unsigned>(now.wMonth),
			static_cast<unsigned>(now.wDay), static_cast<unsigned>(now.wHour),
			static_cast<unsigned>(now.wMinute), static_cast<unsigned>(now.wSecond),
			static_cast<unsigned>(now.wMilliseconds));
		return text;
	}

	bool start_error(std::string& error, const char* operation) {
		error = std::string(operation) + " failed: " + std::to_string(WSAGetLastError());
		close();
		return false;
	}

	static void close_socket(SOCKET socket_handle) {
		if (closesocket(socket_handle) == SOCKET_ERROR)
			std::fprintf(stderr, "relay: closesocket failed: %d\n", WSAGetLastError());
	}

	bool accept_one(std::string& error) {
		SOCKET socket_handle = accept(listener_, nullptr, nullptr);
		if (socket_handle == INVALID_SOCKET) {
			int code = WSAGetLastError();
			if (code == WSAEWOULDBLOCK) return true;
			error = "accept failed: " + std::to_string(code);
			return false;
		}
		if (clients_.size() >= max_connections || next_id_ == 0 ||
			(observer_roster_ && !observer_identity_required_ && !clients_.empty())) {
			std::fprintf(stderr, "relay: connection refused: capacity or ID exhaustion\n");
			close_socket(socket_handle);
			return true;
		}
		u_long nonblocking = 1;
		if (ioctlsocket(socket_handle, FIONBIO, &nonblocking) == SOCKET_ERROR) {
			std::fprintf(stderr, "relay: setting client nonblocking failed: %d\n", WSAGetLastError());
			close_socket(socket_handle);
			return true;
		}
		const ClientId id = next_id_++;
		auto inserted = clients_.try_emplace(id);
		inserted.first->second.socket = socket_handle;
		// Only the legacy single-listener test mode ever marks a player-listener
		// connection as the observer; production observers connect separately.
		if (observer_roster_ && !observer_identity_required_) {
			inserted.first->second.is_observer = true;
			inserted.first->second.observer_accepted_at_ms = monotonic_clock_();
		}
		return true;
	}

	bool start_observer_listener(const std::string& bindAddress, std::uint16_t port, std::string& error) {
		observer_listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (observer_listener_ == INVALID_SOCKET) return start_error(error, "observer socket");
		BOOL exclusive = TRUE;
		if (setsockopt(observer_listener_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
			reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) == SOCKET_ERROR)
			return start_error(error, "observer setsockopt");
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_port = htons(port);
		if (InetPtonA(AF_INET, bindAddress.c_str(), &address.sin_addr) != 1)
			return start_error(error, "invalid observer IPv4 bind address");
		if (bind(observer_listener_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR)
			return start_error(error, "observer bind");
		// Only one observer is ever meaningful at a time; refuse additional pending connects outright.
		if (listen(observer_listener_, 1) == SOCKET_ERROR) return start_error(error, "observer listen");
		u_long nonblocking = 1;
		if (ioctlsocket(observer_listener_, FIONBIO, &nonblocking) == SOCKET_ERROR) return start_error(error, "observer ioctlsocket");
		int length = sizeof(address);
		if (getsockname(observer_listener_, reinterpret_cast<sockaddr*>(&address), &length) == SOCKET_ERROR)
			return start_error(error, "observer getsockname");
		observer_port_ = ntohs(address.sin_port);
		return true;
	}

	bool accept_observer_one(std::string& error) {
		SOCKET socket_handle = accept(observer_listener_, nullptr, nullptr);
		if (socket_handle == INVALID_SOCKET) {
			int code = WSAGetLastError();
			if (code == WSAEWOULDBLOCK) return true;
			error = "observer accept failed: " + std::to_string(code);
			return false;
		}
		if (clients_.size() >= max_connections || next_id_ == 0 || observer_slot_taken_) {
			std::fprintf(stderr, "relay: observer connection refused: capacity or slot occupied\n");
			close_socket(socket_handle);
			return true;
		}
		u_long nonblocking = 1;
		if (ioctlsocket(socket_handle, FIONBIO, &nonblocking) == SOCKET_ERROR) {
			std::fprintf(stderr, "relay: setting observer nonblocking failed: %d\n", WSAGetLastError());
			close_socket(socket_handle);
			return true;
		}
		const ClientId id = next_id_++;
		auto inserted = clients_.try_emplace(id);
		inserted.first->second.socket = socket_handle;
		inserted.first->second.is_observer = true;
		inserted.first->second.observer_accepted_at_ms = monotonic_clock_();
		observer_slot_taken_ = true;
		return true;
	}

	void flush(Client& client) {
		for (const auto& guard : client.audio_guards) {
			if (!processor_.audio_guard_current(guard)) {
				std::fprintf(stderr, "relay: closing client with revoked queued verified audio\n");
				client.closing = true;
				return;
			}
		}
		std::size_t remaining = client.pending.size() - client.sent;
#ifdef VOICE_RELAY_TESTING
		if (test_send_limit_ != 0 && remaining > test_send_limit_) remaining = test_send_limit_;
#endif
		int count = send(client.socket, reinterpret_cast<const char*>(client.pending.data() + client.sent),
			static_cast<int>(remaining), 0);
		if (count > 0) {
			client.sent += static_cast<std::size_t>(count);
			if (client.sent == client.pending.size()) {
				client.pending.clear();
				client.sent = 0;
				client.audio_guards.clear();
			}
		} else if (count == 0 || WSAGetLastError() != WSAEWOULDBLOCK) {
			std::fprintf(stderr, "relay: client send failed or closed\n");
			client.closing = true;
		}
	}

	static std::size_t encrypted_wire_size(const Frame& frame) {
		return 2 + 1 + secure::envelope_overhead + 1 + frame.payload.size();
	}

	static bool has_pending_capacity(const Client& client, std::size_t encodedSize) {
		const std::size_t remaining = client.pending.size() - client.sent;
		return remaining <= max_pending_bytes && encodedSize <= max_pending_bytes - remaining;
	}

	bool enqueue_wire(Client& client, const Frame& frame) {
		std::vector<std::uint8_t> encoded;
		if (!encode_wire_frame(frame, encoded) || !has_pending_capacity(client, encoded.size())) return false;
		if (client.sent) {
			client.pending.erase(client.pending.begin(), client.pending.begin() + client.sent);
			client.sent = 0;
		}
		client.pending.insert(client.pending.end(), encoded.begin(), encoded.end());
		return true;
	}

	bool issue_observer_challenge(Client& client, std::string& error) {
		ObserverChallenge::Token token{};
		if (!secure::random_nonce(token, error)) return false;
		client.observer_challenge_at_ms = monotonic_clock_();
		if (!client.observer_challenge->begin(token, client.observer_challenge_at_ms)) {
			error = "observer challenge clock moved backward";
			return false;
		}
		Frame challenge{0x11, std::vector<std::uint8_t>(token.begin(), token.end())};
		Frame envelope;
		if (!client.channel.seal(challenge, envelope, error) || !enqueue_wire(client, envelope)) {
			if (error.empty()) error = "observer challenge output queue is full";
			return false;
		}
		return true;
	}

	bool verify_observer_ticket(const std::vector<std::uint8_t>& encoded, std::string& error) {
		AccountId account{};
		std::string ticket_error;
		bool verified = verify_ticket(observer_ticket_key_, encoded, unix_time_now(), account, ticket_error);
		if (!verified && has_observer_ticket_key_previous_)
			verified = verify_ticket(observer_ticket_key_previous_, encoded, unix_time_now(), account, ticket_error);
		if (!verified || account != observer_account_id_) {
			error = "observer ticket rejected";
			return false;
		}
		return true;
	}

		bool handle_wire_frame(ClientId id, Client& client, const Frame& wire, std::string& error) {
			if (!client.authenticated) {
			if (client.handshake_step == 0) {
				secure::KeyId incoming_id{};
				bool has_incoming_id = false;
				if (!secure::parse_client_hello(wire, client.client_nonce, incoming_id, has_incoming_id)) {
					error = "invalid client hello";
					return false;
				}
				if (!has_incoming_id) {
					// Pre-rotation client: it cannot name a key, so keep the
					// old (pre-rotation) behavior of always trying the
					// current key. This is what lets an unrotated client
					// keep working against a rotation-aware relay.
					client.psk = current_key_;
				} else if (incoming_id == current_key_id_) {
					client.psk = current_key_;
				} else if (has_previous_key_ && incoming_id == previous_key_id_) {
					client.psk = previous_key_;
				} else {
					error = "unrecognized relay key";
					return false;
				}
				if (!secure::random_nonce(client.server_nonce, error)) return false;
				Frame hello;
				if (!secure::make_server_hello(client.psk, client.client_nonce, client.server_nonce, hello, error) ||
					!enqueue_wire(client, hello)) { if (error.empty()) error = "client output queue is full"; return false; }
				client.handshake_step = 1;
				return true;
			}
			if (client.handshake_step == 1) {
				if (!secure::verify_client_auth(client.psk, client.client_nonce, client.server_nonce, wire, error)) return false;
				if (!client.channel.initialize(client.psk, client.client_nonce, client.server_nonce, false, error)) return false;
				Frame ready;
				bool ok = secure::make_server_ready(client.psk, client.client_nonce, client.server_nonce, ready, error) &&
					enqueue_wire(client, ready);
				SecureZeroMemory(client.psk.data(), client.psk.size());
				if (!ok) { if (error.empty()) error = "client output queue is full"; return false; }
						client.authenticated = true;
						client.handshake_step = 2;
						if (observer_roster_ && client.is_observer) {
							if (observer_identity_required_) return true; // production observer must present its ticket first
							client.observer_challenge = std::make_unique<ObserverChallenge>(*observer_roster_);
							return issue_observer_challenge(client, error);
						}
						return true;
					}
					error = "unexpected client authentication state";
					return false;
				}
				Frame frame;
				if (!client.channel.open(wire, frame, error)) return false;
				if (observer_roster_ && client.is_observer) {
					if (observer_identity_required_ && !client.ticket_verified) {
						if (frame.type != protocol::auth_ticket || !verify_observer_ticket(frame.payload, error)) {
							if (error.empty()) error = "observer must present a valid ticket";
							return false;
						}
						client.ticket_verified = true;
						client.observer_challenge = std::make_unique<ObserverChallenge>(*observer_roster_);
						return issue_observer_challenge(client, error);
					}
					ObserverChallenge::Token token{};
					if (frame.type != 0x10 || frame.payload.size() < token.size()) {
						client.observer_challenge->disconnected();
						error = "invalid observer snapshot";
						return false;
					}
					std::copy_n(frame.payload.begin(), token.size(), token.begin());
					std::vector<std::uint8_t> payload(frame.payload.begin() + token.size(), frame.payload.end());
					if (!client.observer_challenge->apply(token, payload, monotonic_clock_())) {
						error = "invalid or stale observer snapshot";
						return false;
					}
					return issue_observer_challenge(client, error);
				}
				auto outcome = processor_.process(id, frame);
		if (frame.type == protocol::auth_ticket && outcome.status == protocol::Status::unauthenticated) {
			error = "banned account rejected";
			return false;
		}
		if (frame.type == protocol::heartbeat && outcome.status == protocol::Status::ok) {
			client.heartbeat_enabled = true;
			client.last_heartbeat_ms = monotonic_clock_();
		}
		if (frame.type == protocol::set_name && outcome.status == protocol::Status::ok) {
			std::string name(frame.payload.begin(), frame.payload.end());
			for (char& character : name) {
				const auto byte = static_cast<unsigned char>(character);
				if (byte < 32 || byte == 127) character = '?';
			}
			const AccountId* account = processor_.account_id(id);
			std::string account_text = account ? ticket_service::hex_encode(account->data(), account->size()) : "unavailable";
			const std::string timestamp = local_timestamp();
			std::fprintf(stdout, "[%s] relay: player connected id=%llu account=%s name=%s\n",
				timestamp.c_str(), static_cast<unsigned long long>(id), account_text.c_str(), name.c_str());
			std::fflush(stdout);
		}
		deliver(outcome);
		return true;
	}

	void receive(ClientId id, Client& client) {
		std::array<std::uint8_t, 4096> bytes{};
		int count = recv(client.socket, reinterpret_cast<char*>(bytes.data()), static_cast<int>(bytes.size()), 0);
		if (count == 0) { client.closing = true; return; }
		if (count == SOCKET_ERROR) {
			if (WSAGetLastError() != WSAEWOULDBLOCK) { std::fprintf(stderr, "relay: client receive failed\n"); client.closing = true; }
			return;
		}
		for (int i = 0; i < count && !client.closing; ++i) {
			Frame frame;
			auto status = client.decoder.push(bytes[static_cast<std::size_t>(i)], frame);
			if (status == FrameStatus::invalid_length) { std::fprintf(stderr, "relay: invalid frame length\n"); client.closing = true; break; }
			if (status == FrameStatus::complete) {
				std::string error;
				if (!handle_wire_frame(id, client, frame, error)) {
					std::fprintf(stderr, "relay: %s\n", error.c_str());
					client.closing = true;
				}
			}
		}
	}

	void deliver(const protocol::Outcome& outcome) {
		for (const auto& delivery : outcome.deliveries) {
			auto it = clients_.find(delivery.recipient);
			if (it == clients_.end() || it->second.closing || !it->second.authenticated) continue;
			Client& target = it->second;
			if (delivery.verified_sender != 0 && target.audio_guards.size() >= 256) {
				std::fprintf(stderr, "relay: verified audio guard limit exceeded\n");
				target.closing = true;
				continue;
			}
			if (!has_pending_capacity(target, encrypted_wire_size(delivery.frame))) {
				if (delivery.frame.type == protocol::audio_delivery) {
					++target.dropped_audio_frames;
					if (target.dropped_audio_frames == 1 || target.dropped_audio_frames % 1000 == 0) {
						std::fprintf(stderr, "relay: dropping audio for slow client id=%llu dropped=%llu\n",
							static_cast<unsigned long long>(delivery.recipient),
							static_cast<unsigned long long>(target.dropped_audio_frames));
					}
					continue;
				}
				std::fprintf(stderr, "relay: client output queue exceeded limit for control frame\n");
				target.closing = true;
				continue;
			}
			Frame envelope;
			std::string error;
			if (!target.channel.seal(delivery.frame, envelope, error)) {
				std::fprintf(stderr, "relay: outgoing encryption failed: %s\n", error.c_str());
				target.closing = true;
				continue;
			}
			if (!enqueue_wire(target, envelope)) {
				std::fprintf(stderr, "relay: encrypted frame size calculation mismatch\n");
				target.closing = true;
			} else if (delivery.verified_sender != 0) {
				target.audio_guards.push_back(processor_.audio_guard(delivery.verified_sender,
					delivery.recipient, delivery.frame.payload[protocol::sender_id_size + 4]));
			}
		}
	}

	void remove(ClientId id, Client& client, bool notify) {
		if (client.is_observer) {
			// The slot is reserved at accept() time, before authentication completes,
			// so it must be released here even if the observer never authenticated
			// (bad/expired ticket, key mismatch, etc.) -- otherwise a single failed
			// observer connection attempt would permanently lock out the real observer
			// until the relay process is restarted.
			observer_slot_taken_ = false;
			if (observer_roster_ && client.authenticated) ObserverSnapshot(*observer_roster_).disconnected();
		}
		protocol::Outcome outcome = processor_.disconnect(id);
		if (outcome.status != protocol::Status::ok && outcome.status != protocol::Status::not_joined)
			std::fprintf(stderr, "relay: unexpected disconnect result\n");
		const std::string timestamp = local_timestamp();
		std::fprintf(stdout, "[%s] relay: player disconnected id=%llu\n",
			timestamp.c_str(), static_cast<unsigned long long>(id));
		std::fflush(stdout);
		if (notify) deliver(outcome);
		close_socket(client.socket);
	}

	SOCKET listener_ = INVALID_SOCKET;
	bool started_ = false;
	std::uint16_t port_ = 0;
	ClientId next_id_ = 1;
	std::map<ClientId, Client> clients_;
	protocol::Processor processor_;
	secure::Key current_key_{};
	secure::KeyId current_key_id_{};
	secure::Key previous_key_{};
	secure::KeyId previous_key_id_{};
	bool has_previous_key_ = false;
	std::function<std::uint64_t()> monotonic_clock_ = [] { return GetTickCount64(); };
#ifdef VOICE_RELAY_TESTING
	std::size_t test_send_limit_ = 0;
#endif
	VerifiedRoster* observer_roster_ = nullptr;
	VerifiedRoster production_observer_roster_;
	SOCKET observer_listener_ = INVALID_SOCKET;
	std::uint16_t observer_port_ = 0;
	bool observer_identity_required_ = false;
	bool observer_slot_taken_ = false;
	AccountId observer_account_id_{};
	secure::Key observer_ticket_key_{};
	secure::Key observer_ticket_key_previous_{};
	bool has_observer_ticket_key_previous_ = false;
};

} // namespace voice_relay
