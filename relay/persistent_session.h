// Single-owner relay connection with independent account and room lifecycle.
#pragma once

#include "session.h"
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace voice_relay {

class PersistentSession {
public:
	enum class State { disconnected, connecting, authenticating, ready, backoff };
	static constexpr std::uint64_t operation_timeout_ms = 10000;
	static constexpr std::uint64_t heartbeat_interval_ms = 20000;
	static constexpr std::uint64_t maximum_backoff_ms = 30000;
	~PersistentSession() { stop(); }

	bool start(const std::string& host, std::uint16_t port, const std::vector<std::uint8_t>& ticket,
		std::uint64_t now, std::string& error) {
		return start_impl(host, port, ticket, nullptr, now, error);
	}

	bool start(const std::string& host, std::uint16_t port, const std::vector<std::uint8_t>& ticket,
		const secure::Key& transport_key, std::uint64_t now, std::string& error) {
		return start_impl(host, port, ticket, &transport_key, now, error);
	}

	void stop() {
		session_.close();
		if (!ticket_.empty()) SecureZeroMemory(ticket_.data(), ticket_.size());
		ticket_.clear();
		SecureZeroMemory(transport_key_.data(), transport_key_.size());
		has_transport_key_ = false;
		desired_room_.clear();
		state_ = State::disconnected;
		failures_ = 0;
		legacy_heartbeat_ = false;
		account_verified_ = false;
		use_key_rotation_ = false;
	}

	bool set_room(const std::string& room, std::string& error) {
		if (room.size() > Routing::max_channel_length) { error = "channel length out of range"; return false; }
		desired_room_ = room;
		return true;
	}

	bool update_ticket(const std::vector<std::uint8_t>& ticket, std::string& error) {
		if (state_ != State::backoff) { error = "ticket can only be updated while reconnecting"; return false; }
		if (ticket_.size() != Ticket::encoded_size || ticket.size() != Ticket::encoded_size ||
			ticket_[0] != Ticket::version || ticket[0] != Ticket::version) {
			error = "invalid cached ticket format"; return false;
		}
		if (!std::equal(ticket_.begin() + 1, ticket_.begin() + 1 + Ticket::account_id_size, ticket.begin() + 1)) {
			error = "cached ticket belongs to a different account; restart the game after changing accounts"; return false;
		}
		if (ticket_ != ticket) {
			SecureZeroMemory(ticket_.data(), ticket_.size());
			ticket_ = ticket;
		}
		return true;
	}

	State state() const { return state_; }
	bool account_authenticated() const { return state_ == State::ready && account_verified_; }
	bool in_desired_room() const {
		return state_ == State::ready && !desired_room_.empty() && !session_.command_pending() && session_.channel() == desired_room_;
	}
	const std::string& channel() const { return session_.channel(); }
	Session& session() { return session_; }

	// All calls, including session(), must be serialized by the owner. Errors
	// report the transition to backoff once; subsequent calls retry on schedule.
	bool tick(std::uint64_t now, long timeout_ms, std::vector<SessionEvent>& events, std::string& error) {
		events.clear();
		if (state_ == State::disconnected) { error = "persistent relay session is stopped"; return false; }
		if (state_ == State::backoff) {
			if (now < retry_at_) return true;
			session_.enable_key_rotation(!has_transport_key_ && use_key_rotation_);
			const bool connected = has_transport_key_
				? session_.connect(host_, port_, transport_key_, error)
				: session_.connect(host_, port_, error);
			if (!connected) return retry(now, error);
			state_ = State::connecting;
			deadline_ = now + operation_timeout_ms;
		}
		if (!session_.tick(timeout_ms, error)) return retry(now, error);
		if (state_ == State::connecting && session_.connection_state() == Client::State::connected) {
			if (!session_.send_ticket(ticket_, error)) return retry(now, error);
			state_ = State::authenticating;
			deadline_ = now + operation_timeout_ms;
		}
		SessionEvent event;
		Session::EventResult result;
		while ((result = session_.next_event(event, error)) == Session::EventResult::event) {
			if (event.kind == SessionEvent::Kind::reply && event.command == protocol::auth_ticket) {
				if (state_ != State::authenticating || (event.status != protocol::Status::ok &&
					event.status != protocol::Status::unknown_command)) {
					error = "relay account authentication was rejected (status " + std::to_string(static_cast<unsigned>(event.status)) + ")";
					return retry(now, error);
				}
				account_verified_ = event.status == protocol::Status::ok;
				if (!account_verified_) events.push_back(event);
				state_ = State::ready;
				failures_ = 0;
				next_heartbeat_ = now;
			} else if (event.kind == SessionEvent::Kind::reply && event.command == protocol::heartbeat) {
				if (event.status == protocol::Status::unknown_command) legacy_heartbeat_ = true;
				else if (event.status != protocol::Status::ok) { error = "relay rejected heartbeat"; return retry(now, error); }
				next_heartbeat_ = now + heartbeat_interval_ms;
			} else if (event.kind == SessionEvent::Kind::reply &&
				(event.command == protocol::join || event.command == protocol::leave)) {
				if (event.status != protocol::Status::ok &&
					!(event.command == protocol::leave && event.status == protocol::Status::not_joined)) {
					error = "relay rejected room transition (status " + std::to_string(static_cast<unsigned>(event.status)) + ")";
					return retry(now, error);
				}
				if (event.command == protocol::leave && legacy_heartbeat_) {
					if (!session_.send_ticket(ticket_, error)) return retry(now, error);
					state_ = State::authenticating;
					deadline_ = now + operation_timeout_ms;
				}
				events.push_back(std::move(event));
			} else {
				events.push_back(std::move(event));
			}
		}
		if (result == Session::EventResult::error) return retry(now, error);
		if (((state_ == State::connecting || state_ == State::authenticating) && now >= deadline_) ||
			(state_ == State::ready && session_.heartbeat_pending() && now >= heartbeat_deadline_) ||
			(state_ == State::ready && session_.command_pending() && now >= membership_deadline_)) {
			error = "relay operation timed out";
			return retry(now, error);
		}
		if (state_ != State::ready) return true;
		if (!session_.heartbeat_pending() && !legacy_heartbeat_ && now >= next_heartbeat_) {
			if (!session_.send_heartbeat(error)) return retry(now, error);
			heartbeat_deadline_ = now + operation_timeout_ms;
		}
		if (!session_.command_pending() && session_.channel() != desired_room_) {
			const bool ok = session_.channel().empty() ? session_.join(desired_room_, error) : session_.leave(error);
			if (!ok) return retry(now, error);
			membership_deadline_ = now + operation_timeout_ms;
		}
		return true;
	}

private:
	bool start_impl(const std::string& host, std::uint16_t port, const std::vector<std::uint8_t>& ticket,
		const secure::Key* transport_key, std::uint64_t now, std::string& error) {
		if (host.empty() || !port || ticket.empty()) { error = "relay host, port and account ticket are required"; return false; }
		stop();
		host_ = host;
		port_ = port;
		ticket_ = ticket;
		if (transport_key) {
			transport_key_ = *transport_key;
			has_transport_key_ = true;
		}
		state_ = State::backoff;
		retry_at_ = now;
		return true;
	}

	bool retry(std::uint64_t now, std::string& error) {
		session_.close();
		if (!has_transport_key_ && !use_key_rotation_ && (error.find("relay closed") != std::string::npos ||
			error.find("invalid client hello") != std::string::npos)) {
			use_key_rotation_ = true;
		}
		state_ = State::backoff;
		legacy_heartbeat_ = false;
		account_verified_ = false;
		if (failures_ < 7) ++failures_;
		const std::uint64_t delay = (std::min)(maximum_backoff_ms, std::uint64_t{250} << failures_);
		retry_at_ = now + delay;
		return false;
	}

	Session session_;
	State state_ = State::disconnected;
	std::string host_;
	std::string desired_room_;
	std::uint16_t port_ = 0;
	std::vector<std::uint8_t> ticket_;
	secure::Key transport_key_{};
	bool has_transport_key_ = false;
	std::uint64_t deadline_ = 0;
	std::uint64_t heartbeat_deadline_ = 0;
	std::uint64_t membership_deadline_ = 0;
	std::uint64_t retry_at_ = 0;
	std::uint64_t next_heartbeat_ = 0;
	unsigned failures_ = 0;
	bool legacy_heartbeat_ = false;
	bool account_verified_ = false;
	bool use_key_rotation_ = false;
};

} // namespace voice_relay
