// Authenticated, encrypted nonblocking Windows relay transport. Serialize all calls.
#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>
#include "secure_transport.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <string>
#include <utility>
#include <vector>

namespace voice_relay {

class Client {
public:
	enum class State { disconnected, connecting, authenticating, connected };
	static constexpr std::size_t max_pending_bytes = 32768;
	static constexpr std::size_t max_received_bytes = 32768;

	Client() = default;
	Client(const Client&) = delete;
	Client& operator=(const Client&) = delete;
	~Client() { close(); }

	// Opt-in only: sends the rotation-aware client_hello (with a key id) so a
	// rotation-aware relay can pick between its current and previous key.
	// Defaults to off so this client keeps working, unmodified, against any
	// relay that has not yet been redeployed with key-rotation support --
	// both versions must be able to run side by side during a rollout.
	void enable_key_rotation(bool enabled = true) { send_key_id_ = enabled; }

	bool connect_loopback(std::uint16_t port, std::string& error) {
		return connect("127.0.0.1", port, error);
	}

	bool connect_loopback(std::uint16_t port, const secure::Key& key, std::string& error) {
		return connect("127.0.0.1", port, key, error);
	}

	bool connect(const std::string& host, std::uint16_t port, std::string& error) {
		secure::Key key{};
		if (!secure::load_key_from_environment(key, error)) return false;
		bool result = connect(host, port, key, error);
		SecureZeroMemory(key.data(), key.size());
		return result;
	}

	bool connect(const std::string& host, std::uint16_t port, const secure::Key& key, std::string& error) {
		if (state_ != State::disconnected) { error = "client is already active"; return false; }
		if (host.empty()) { error = "host must not be empty"; return false; }
		if (port == 0) { error = "port must be nonzero"; return false; }
		psk_ = key;
		if (!secure::derive_key_id(psk_, key_id_, error)) { SecureZeroMemory(psk_.data(), psk_.size()); return false; }
		if (!secure::random_nonce(client_nonce_, error)) { SecureZeroMemory(psk_.data(), psk_.size()); return false; }
		WSADATA data{};
		int status = WSAStartup(MAKEWORD(2, 2), &data);
		if (status != 0) { error = "WSAStartup failed: " + std::to_string(status); return false; }
		started_ = true;
		socket_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (socket_ == INVALID_SOCKET) return socket_error(error, "socket");
		u_long nonblocking = 1;
		if (ioctlsocket(socket_, FIONBIO, &nonblocking) == SOCKET_ERROR) return socket_error(error, "ioctlsocket");
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_port = htons(port);
		if (InetPtonA(AF_INET, host.c_str(), &address.sin_addr) != 1)
			return fail(error, "host must be an IPv4 address");
		// Must be qualified: inside this member function, the unqualified
		// name "connect" resolves to Client::connect itself (member names
		// hide the enclosing/global scope), not the Winsock API -- an
		// unqualified call here recurses back into this function instead of
		// actually connecting the socket.
		if (::connect(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
			state_ = State::authenticating;
			return begin_authentication(error);
		}
		int code = WSAGetLastError();
		if (code != WSAEWOULDBLOCK) return fail(error, "connect failed: " + std::to_string(code));
		state_ = State::connecting;
		return true;
	}

	State state() const { return state_; }

	// Enqueueing is not an acknowledgement; replies arrive as ordinary frames.
	bool enqueue(const Frame& frame, std::string& error) {
		if (state_ != State::connected) { error = "client is not authenticated"; return false; }
		Frame envelope;
		if (!channel_.seal(frame, envelope, error)) return false;
		return enqueue_wire(envelope, error);
	}

	// Transport failures close the connection; invalid arguments leave it unchanged.
	bool tick(long timeout_ms, std::string& error) {
		if (state_ == State::disconnected || timeout_ms < 0) { error = "client is disconnected or timeout is negative"; return false; }
		fd_set reads, writes, exceptions;
		FD_ZERO(&reads); FD_ZERO(&writes); FD_ZERO(&exceptions);
		if (state_ == State::authenticating || state_ == State::connected) FD_SET(socket_, &reads);
		if (state_ == State::connecting || sent_ < pending_.size()) FD_SET(socket_, &writes);
		if (state_ == State::connecting) FD_SET(socket_, &exceptions);
		timeval timeout{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
		if (select(0, &reads, &writes, &exceptions, &timeout) == SOCKET_ERROR) return socket_error(error, "select");
		if (state_ == State::connecting && (FD_ISSET(socket_, &writes) || FD_ISSET(socket_, &exceptions))) {
			int code = 0;
			int length = sizeof(code);
			if (getsockopt(socket_, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&code), &length) == SOCKET_ERROR)
				return socket_error(error, "getsockopt");
			if (code != 0) return fail(error, "connect failed: " + std::to_string(code));
			if (FD_ISSET(socket_, &exceptions)) return fail(error, "connect failed with exceptional socket state");
			state_ = State::authenticating;
			if (!begin_authentication(error)) return false;
		}
		if ((state_ == State::authenticating || state_ == State::connected) && FD_ISSET(socket_, &writes) && sent_ < pending_.size()) {
			int count = send(socket_, reinterpret_cast<const char*>(pending_.data() + sent_),
				static_cast<int>(pending_.size() - sent_), 0);
			if (count > 0) {
				sent_ += static_cast<std::size_t>(count);
				if (sent_ == pending_.size()) { pending_.clear(); sent_ = 0; }
			} else if (count == 0) return fail(error, "send returned zero");
			else if (WSAGetLastError() != WSAEWOULDBLOCK) return socket_error(error, "send");
		}
		if ((state_ == State::authenticating || state_ == State::connected) && FD_ISSET(socket_, &reads)) return receive(error);
		return true;
	}

	bool pop(Frame& frame) {
		if (received_.empty()) return false;
		received_bytes_ -= received_.front().payload.size() + 3;
		frame = std::move(received_.front());
		received_.pop_front();
		return true;
	}

	void close() {
		if (socket_ != INVALID_SOCKET) {
			if (closesocket(socket_) == SOCKET_ERROR) std::fprintf(stderr, "relay client: closesocket failed: %d\n", WSAGetLastError());
			socket_ = INVALID_SOCKET;
		}
		if (started_) {
			if (WSACleanup() == SOCKET_ERROR) std::fprintf(stderr, "relay client: WSACleanup failed: %d\n", WSAGetLastError());
			started_ = false;
		}
		state_ = State::disconnected;
		pending_.clear(); sent_ = 0;
		received_.clear(); received_bytes_ = 0;
		decoder_ = FrameDecoder{};
		channel_.close();
		handshake_step_ = 0;
		SecureZeroMemory(psk_.data(), psk_.size());
		client_nonce_.fill(0);
		server_nonce_.fill(0);
	}

private:
	bool begin_authentication(std::string& error) {
		handshake_step_ = 1;
		Frame hello = send_key_id_ ? secure::make_client_hello(client_nonce_, key_id_)
								   : secure::make_client_hello(client_nonce_);
		return enqueue_wire(hello, error);
	}

	bool enqueue_wire(const Frame& frame, std::string& error) {
		std::vector<std::uint8_t> encoded;
		if (!encode_wire_frame(frame, encoded)) { error = "wire frame exceeds transport limit"; return false; }
		const std::size_t remaining = pending_.size() - sent_;
		if (encoded.size() > max_pending_bytes - remaining) { error = "client output queue is full"; return false; }
		if (sent_) {
			pending_.erase(pending_.begin(), pending_.begin() + sent_);
			sent_ = 0;
		}
		pending_.insert(pending_.end(), encoded.begin(), encoded.end());
		return true;
	}

	bool handle_wire_frame(const Frame& wire, std::string& error) {
		if (state_ == State::authenticating) {
			if (handshake_step_ == 1) {
				if (!secure::verify_server_hello(psk_, client_nonce_, wire, server_nonce_, error)) return false;
				Frame auth;
				if (!secure::make_client_auth(psk_, client_nonce_, server_nonce_, auth, error) || !enqueue_wire(auth, error)) return false;
				handshake_step_ = 2;
				return true;
			}
			if (handshake_step_ == 2) {
				if (!secure::verify_server_ready(psk_, client_nonce_, server_nonce_, wire, error)) return false;
				if (!channel_.initialize(psk_, client_nonce_, server_nonce_, true, error)) return false;
				SecureZeroMemory(psk_.data(), psk_.size());
				state_ = State::connected;
				handshake_step_ = 3;
				return true;
			}
			error = "unexpected relay authentication state";
			return false;
		}
		Frame frame;
		if (!channel_.open(wire, frame, error)) return false;
		std::size_t size = frame.payload.size() + 3;
		if (size > max_received_bytes - received_bytes_) { error = "client input queue is full"; return false; }
		received_bytes_ += size;
		received_.push_back(std::move(frame));
		return true;
	}

	bool fail(std::string& error, std::string message) {
		error = std::move(message);
		close();
		return false;
	}
	bool socket_error(std::string& error, const char* operation) {
		return fail(error, std::string(operation) + " failed: " + std::to_string(WSAGetLastError()));
	}
	bool receive(std::string& error) {
		std::array<std::uint8_t, 4096> bytes{};
		int count = recv(socket_, reinterpret_cast<char*>(bytes.data()), static_cast<int>(bytes.size()), 0);
		if (count == 0) return fail(error, "relay closed the connection");
		if (count == SOCKET_ERROR) {
			if (WSAGetLastError() == WSAEWOULDBLOCK) return true;
			return socket_error(error, "recv");
		}
		for (int i = 0; i < count; ++i) {
			Frame frame;
			auto status = decoder_.push(bytes[static_cast<std::size_t>(i)], frame);
			if (status == FrameStatus::invalid_length) return fail(error, "invalid frame length from relay");
			if (status == FrameStatus::complete && !handle_wire_frame(frame, error)) return fail(error, error);
		}
		return true;
	}

	SOCKET socket_ = INVALID_SOCKET;
	bool started_ = false;
	State state_ = State::disconnected;
	FrameDecoder decoder_;
	std::vector<std::uint8_t> pending_;
	std::size_t sent_ = 0;
	std::deque<Frame> received_;
	std::size_t received_bytes_ = 0;
	secure::Key psk_{};
	secure::KeyId key_id_{};
	bool send_key_id_ = false;
	secure::Nonce client_nonce_{};
	secure::Nonce server_nonce_{};
	secure::Channel channel_;
	int handshake_step_ = 0;
};

} // namespace voice_relay
