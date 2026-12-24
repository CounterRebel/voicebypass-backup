// Experimental relay session state over Client; this is not a Vivox implementation.
#pragma once

#include "client.h"
#include "protocol.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace voice_relay {

struct SessionEvent {
	enum class Kind { reply, audio, sender_departed };
	Kind kind = Kind::reply;
	std::uint8_t command = 0;
	protocol::Status status = protocol::Status::ok;
	ClientId sender = 0;
	std::vector<std::uint8_t> audio;
};

// Calls must be serialized. Drain events regularly to process membership replies.
class Session {
public:
	enum class EventResult { empty, event, error };

	bool connect_loopback(std::uint16_t port, std::string& error) {
		return client_.connect_loopback(port, error);
	}
	bool connect(const std::string& host, std::uint16_t port, std::string& error) {
		return client_.connect(host, port, error);
	}
	bool connect(const std::string& host, std::uint16_t port, const secure::Key& key, std::string& error) {
		return client_.connect(host, port, key, error);
	}
	void enable_key_rotation(bool enabled = true) { client_.enable_key_rotation(enabled); }
	Client::State connection_state() const { return client_.state(); }
	const std::string& channel() const { return channel_; }
	bool command_pending() const { return pending_ != 0; }
	bool ticket_pending() const { return ticket_pending_; }
	bool heartbeat_pending() const { return heartbeat_pending_; }

	bool join(std::string_view channel, std::string& error) {
		if (pending_) { error = "membership command already pending"; return false; }
		if (channel.empty() || channel.size() > Routing::max_channel_length) {
			error = "channel length out of range"; return false;
		}
		Frame frame{protocol::join, std::vector<std::uint8_t>(channel.begin(), channel.end())};
		if (!client_.enqueue(frame, error)) return false;
		pending_channel_.assign(channel.data(), channel.size());
		pending_ = protocol::join;
		return true;
	}

	// The reply is exposed as an event; unknown_command indicates a legacy
	// server without per-account authentication, not an authenticated account.
	bool send_ticket(const std::vector<std::uint8_t>& ticket, std::string& error) {
		if (ticket_pending_) { error = "ticket authentication already pending"; return false; }
		if (ticket.empty()) { error = "ticket must not be empty"; return false; }
		if (!client_.enqueue(Frame{protocol::auth_ticket, ticket}, error)) return false;
		ticket_pending_ = true;
		return true;
	}

	bool send_heartbeat(std::string& error) {
		if (heartbeat_pending_) { error = "heartbeat already pending"; return false; }
		if (!client_.enqueue(Frame{protocol::heartbeat, {}}, error)) return false;
		heartbeat_pending_ = true;
		return true;
	}

	bool leave(std::string& error) {
		if (pending_) { error = "membership command already pending"; return false; }
		if (channel_.empty()) { error = "session is not joined"; return false; }
		if (!client_.enqueue(Frame{protocol::leave, {}}, error)) return false;
		pending_ = protocol::leave;
		return true;
	}

	bool update_color(std::uint8_t color, std::string& error) {
		if (pending_ || channel_.empty()) { error = "session is not ready to update team color"; return false; }
		if (color != 0 && color != 1 && color != 2 && color != protocol::color_unknown) {
			error = "invalid team color";
			return false;
		}
		return client_.enqueue(Frame{protocol::set_color, {color}}, error);
	}

	bool update_name(std::string_view name, std::string& error) {
		if (pending_ || channel_.empty()) { error = "session is not ready to update player name"; return false; }
		if (name.empty() || name.size() > 63) { error = "player name length out of range"; return false; }
		return client_.enqueue(Frame{protocol::set_name, std::vector<std::uint8_t>(name.begin(), name.end())}, error);
	}

	bool send_audio(const std::vector<std::uint8_t>& audio, std::string& error) {
		if (pending_ || channel_.empty()) { error = "session is not ready to send audio"; return false; }
		if (audio.empty() || audio.size() > protocol::max_audio_length) {
			error = "audio length out of range"; return false;
		}
		return client_.enqueue(Frame{protocol::audio, audio}, error);
	}

	bool tick(long timeout_ms, std::string& error) {
		if (client_.tick(timeout_ms, error)) return true;
		if (client_.state() == Client::State::disconnected) reset();
		return false;
	}

	EventResult next_event(SessionEvent& event, std::string& error) {
		Frame frame;
		if (!client_.pop(frame)) return EventResult::empty;
		SessionEvent result;
		if (frame.type == protocol::reply) {
			if (frame.payload.size() != 2 || frame.payload[1] > static_cast<std::uint8_t>(protocol::Status::unauthenticated))
				return invalid(error, "invalid reply");
			result.command = frame.payload[0];
			result.status = static_cast<protocol::Status>(frame.payload[1]);
			if (result.command == protocol::join || result.command == protocol::leave) {
				if (result.command != pending_) return invalid(error, "unexpected membership reply");
				if (result.status == protocol::Status::ok) {
					if (pending_ == protocol::join) channel_ = pending_channel_;
					else channel_.clear();
				} else if (pending_ == protocol::leave && result.status == protocol::Status::not_joined) {
					channel_.clear();
				}
				pending_ = 0;
				pending_channel_.clear();
			} else if (result.command == protocol::audio) {
				if (result.status == protocol::Status::ok) return invalid(error, "unexpected audio success reply");
				if (result.status == protocol::Status::not_joined) channel_.clear();
			} else if (result.command == protocol::heartbeat) {
				if (!heartbeat_pending_) return invalid(error, "unexpected heartbeat reply");
				heartbeat_pending_ = false;
			} else if (result.command == protocol::auth_ticket) {
				ticket_pending_ = false;
			} else if (result.command == protocol::set_color || result.command == protocol::set_name) {
				// Name and color replies remain diagnostic events.
			} else return invalid(error, "unexpected reply command");
		} else if (frame.type == protocol::audio_delivery) {
			if (frame.payload.size() <= protocol::sender_id_size || frame.payload.size() > Routing::max_payload_length)
				return invalid(error, "invalid audio delivery");
			result.kind = SessionEvent::Kind::audio;
			for (std::size_t i = 0; i < protocol::sender_id_size; ++i)
				result.sender = (result.sender << 8) | frame.payload[i];
			if (result.sender == 0) return invalid(error, "invalid audio sender");
			result.audio.assign(frame.payload.begin() + protocol::sender_id_size, frame.payload.end());
		} else if (frame.type == protocol::sender_departed) {
			if (frame.payload.size() != protocol::sender_id_size) return invalid(error, "invalid departure");
			result.kind = SessionEvent::Kind::sender_departed;
			for (std::uint8_t byte : frame.payload) result.sender = (result.sender << 8) | byte;
			if (result.sender == 0) return invalid(error, "invalid departed sender");
		} else return invalid(error, "unexpected frame type");
		event = std::move(result);
		return EventResult::event;
	}

	void close() { client_.close(); reset(); }

private:
	EventResult invalid(std::string& error, const char* message) {
		error = message;
		close();
		return EventResult::error;
	}
	void reset() { channel_.clear(); pending_channel_.clear(); pending_ = 0; ticket_pending_ = false; heartbeat_pending_ = false; }

	Client client_;
	std::string channel_;
	std::string pending_channel_;
	std::uint8_t pending_ = 0;
	bool ticket_pending_ = false;
	bool heartbeat_pending_ = false;
};

} // namespace voice_relay
