// Experimental relay command processing; transport must authenticate clients and serialize calls.
#pragma once

#include "framing.h"
#include "ticket.h"
#include "ban_list.h"
#include "verified_roster.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace voice_relay {

namespace protocol {
constexpr std::uint8_t join = 1;
constexpr std::uint8_t leave = 2;
constexpr std::uint8_t audio = 3;
constexpr std::uint8_t set_color = 4;
constexpr std::uint8_t set_name = 5;
constexpr std::uint8_t auth_ticket = 6;
constexpr std::uint8_t heartbeat = 7;
constexpr std::uint8_t presence_query = 8;
constexpr std::uint8_t reply = 0x80;
constexpr std::uint8_t audio_delivery = 0x81;
constexpr std::uint8_t sender_departed = 0x82;
constexpr std::uint8_t presence_result = 0x83;
constexpr std::uint8_t color_unknown = 0xFF;
constexpr std::size_t sender_id_size = 8;
constexpr std::size_t max_audio_length = Routing::max_payload_length - sender_id_size;
constexpr std::size_t max_presence_accounts = Routing::max_payload_length / Ticket::account_id_size;

enum class Status : std::uint8_t {
	ok = 0,
	invalid_client = 1,
	invalid_channel = 2,
	capacity_reached = 3,
	not_joined = 4,
	invalid_payload = 5,
	unknown_command = 6,
	unauthenticated = 7,
	team_unverified = 8
};

inline bool valid_reply_status(std::uint8_t command, std::uint8_t status) {
	return status <= static_cast<std::uint8_t>(Status::unauthenticated) ||
		(command == audio && status == static_cast<std::uint8_t>(Status::team_unverified));
}

struct Delivery {
	ClientId recipient;
	Frame frame;
	ClientId verified_sender = 0;
};

struct Outcome {
	Status status;
	std::vector<Delivery> deliveries;
};

class Processor {
public:
	Processor() = default;

	// Enables per-account ticket authentication (relay/ticket.h): every client
	// must send a valid auth_ticket frame before account-scoped commands such as
	// presence_query are accepted. Default construction retains legacy behavior.
	explicit Processor(const secure::Key& ticket_key,
		std::function<std::uint64_t()> clock = &unix_time_now, BanList bans = {})
		: ticket_key_(ticket_key), clock_(std::move(clock)), auth_required_(true), bans_(std::move(bans)) {}

	// Same as above, plus a previous ticket key accepted only for verifying
	// tickets signed before a VIVOX_TICKET_KEY rotation. New tickets are always
	// issued (by the separate ticket service) under the current key only.
	Processor(const secure::Key& ticket_key, const secure::Key& previous_ticket_key,
		std::function<std::uint64_t()> clock, BanList bans)
		: ticket_key_(ticket_key), previous_ticket_key_(previous_ticket_key), has_previous_ticket_key_(true),
		  clock_(std::move(clock)), auth_required_(true), bans_(std::move(bans)) {}

	const AccountId* account_id(ClientId client) const {
		auto it = authenticated_.find(client);
		return it == authenticated_.end() ? nullptr : &it->second;
	}

	// The caller owns the roster and must serialize updates with process().
	// Never connect player-controlled input to this interface.
	void enable_verified_team_routing(const VerifiedRoster& roster, std::function<std::uint64_t()> monotonic_clock) {
		if (!auth_required_ || verified_roster_ || !monotonic_clock)
			throw std::logic_error("verified routing requires ticket authentication and a monotonic clock");
		verified_clock_ = std::move(monotonic_clock);
		verified_roster_ = &roster;
	}

	// Production relay instances call this before accepting clients. Until an
	// authenticated roster is attached, any team-bearing client payload fails
	// closed instead of using a client-declared team as an authorization hint.
	void require_verified_team_routing() { require_verified_team_routing_ = true; }

	struct QueuedAudioGuard {
		ClientId sender;
		ClientId recipient;
		std::uint8_t color;
		std::uint64_t roster_generation;
		std::uint64_t state_generation;
	};

	QueuedAudioGuard audio_guard(ClientId sender, ClientId recipient, std::uint8_t color) const {
		if (!verified_roster_) throw std::logic_error("verified routing is not enabled");
		return {sender, recipient, color, verified_roster_->generation(), state_generation_};
	}

	bool audio_guard_current(const QueuedAudioGuard& guard) {
		if (!verified_roster_ || guard.state_generation != state_generation_ ||
			guard.roster_generation != verified_roster_->generation()) return false;
		const auto* sender = account_id(guard.sender);
		const auto* recipient = account_id(guard.recipient);
		const auto now = verified_clock_();
		const auto unix_now = clock_();
		return sender && recipient && ticket_current(guard.sender, unix_now) &&
			ticket_current(guard.recipient, unix_now) &&
			routing_.in_channel(guard.sender, verified_roster_->room()) &&
			routing_.in_channel(guard.recipient, verified_roster_->room()) &&
			verified_roster_->color(*sender, now) == guard.color &&
			verified_roster_->color(*recipient, now) == guard.color && guard.color != 0;
	}

	Outcome process(ClientId client, const Frame& frame) {
		if (client == 0) return {Status::invalid_client, {}};
		if (frame.type == auth_ticket) {
			if (!auth_required_) return acknowledge(client, frame.type, Status::unknown_command);
			std::array<std::uint8_t, Ticket::account_id_size> account_id{};
			std::string error;
			bool verified = verify_ticket(ticket_key_, frame.payload, clock_(), account_id, error);
			if (!verified && has_previous_ticket_key_)
				verified = verify_ticket(previous_ticket_key_, frame.payload, clock_(), account_id, error);
			if (!verified)
				return acknowledge(client, frame.type, Status::invalid_payload);
			if (bans_.find(account_id) != bans_.end())
				return acknowledge(client, frame.type, Status::unauthenticated);
			advance_state_generation();
			authenticated_[client] = account_id;
			ticket_expirations_[client] = detail::read_be64(frame.payload.data() + 1 + Ticket::account_id_size);
			return acknowledge(client, frame.type, Status::ok);
		}
		if (auth_required_ && authenticated_.find(client) == authenticated_.end())
			return acknowledge(client, frame.type, Status::unauthenticated);
		if (frame.type == heartbeat)
			return acknowledge(client, frame.type, frame.payload.empty() ? Status::ok : Status::invalid_payload);
		if (frame.type == presence_query) {
			if (!auth_required_) return acknowledge(client, frame.type, Status::unknown_command);
			if (frame.payload.empty() || frame.payload.size() % Ticket::account_id_size != 0 ||
				frame.payload.size() / Ticket::account_id_size > max_presence_accounts)
				return acknowledge(client, frame.type, Status::invalid_payload);
			std::vector<AccountId> requested;
			requested.reserve(frame.payload.size() / Ticket::account_id_size);
			for (std::size_t offset = 0; offset < frame.payload.size(); offset += Ticket::account_id_size) {
				AccountId account{};
				std::copy_n(frame.payload.begin() + offset, account.size(), account.begin());
				if (std::find(requested.begin(), requested.end(), account) != requested.end())
					return acknowledge(client, frame.type, Status::invalid_payload);
				requested.push_back(account);
			}
			Frame response{presence_result, {}};
			response.payload.reserve(requested.size() * Ticket::account_id_size);
			for (const AccountId& account : requested) {
				const bool online = std::any_of(authenticated_.begin(), authenticated_.end(),
					[&account](const auto& entry) { return entry.second == account; });
				if (online) response.payload.insert(response.payload.end(), account.begin(), account.end());
			}
			return {Status::ok, {{client, std::move(response)}}};
		}
		if (frame.type == join) {
			if (frame.payload.empty() || frame.payload.size() > Routing::max_channel_length)
				return acknowledge(client, frame.type, Status::invalid_channel);
			std::string_view channel(reinterpret_cast<const char*>(frame.payload.data()), frame.payload.size());
			bool same_channel = routing_.in_channel(client, channel);
			Route previous = routing_.route(client, 1);
			Status status = convert(routing_.join(client, channel));
			Outcome outcome = acknowledge(client, frame.type, status);
			if (status == Status::ok && !same_channel) {
				advance_state_generation();
				colors_.erase(client);
				if (previous.result == Result::ok) append_departures(outcome, client, previous.recipients);
			}
			return outcome;
		}
		if (frame.type == leave) {
			if (!frame.payload.empty()) return acknowledge(client, frame.type, Status::invalid_payload);
			Outcome outcome = leave_room(client);
			Outcome response = acknowledge(client, frame.type, outcome.status);
			response.deliveries.insert(response.deliveries.end(), outcome.deliveries.begin(), outcome.deliveries.end());
			return response;
		}
		if (frame.type == set_color) {
			if (frame.payload.size() != 1 ||
				(frame.payload[0] != 0 && frame.payload[0] != 1 && frame.payload[0] != 2 &&
					frame.payload[0] != color_unknown)) {
				return {Status::invalid_payload, {}};
			}
			Route route = routing_.route(client, 1);
			if (route.result != Result::ok) return {convert(route.result), {}};
			colors_[client] = frame.payload[0];
			return {Status::ok, {}};
		}
		if (frame.type == set_name) {
			if (frame.payload.empty() || frame.payload.size() > 63)
				return {Status::invalid_payload, {}};
			Route route = routing_.route(client, 1);
			if (route.result != Result::ok) return {convert(route.result), {}};
			names_[client] = std::string(reinterpret_cast<const char*>(frame.payload.data()), frame.payload.size());
			return {Status::ok, {}};
		}
		if (frame.type == audio) {
			if (frame.payload.empty() || frame.payload.size() > max_audio_length)
				return acknowledge(client, frame.type, Status::invalid_payload);
			Route route = routing_.route(client, frame.payload.size());
			if (route.result != Result::ok) return acknowledge(client, frame.type, convert(route.result));
			Frame forwarded;
			forwarded.type = audio_delivery;
			forwarded.payload.reserve(sender_id_size + frame.payload.size());
			for (int shift = 56; shift >= 0; shift -= 8)
				forwarded.payload.push_back(static_cast<std::uint8_t>(client >> shift));
			forwarded.payload.insert(forwarded.payload.end(), frame.payload.begin(), frame.payload.end());
			Outcome outcome{Status::ok, {}};
			outcome.deliveries.reserve(route.recipients.size());
			const bool versioned = frame.payload.size() > 8 && frame.payload[0] == 'V' &&
				frame.payload[1] == 'B' && frame.payload[2] == 'V' && frame.payload[3] == '1';
			const std::uint8_t senderColor = versioned && frame.payload[4] <= 2 ? frame.payload[4] : color_unknown;
			if (verified_roster_) {
				if (!versioned || (senderColor != 1 && senderColor != 2))
					return acknowledge(client, frame.type, Status::invalid_payload);
				const std::uint64_t now = verified_clock_();
				const std::uint64_t unix_now = clock_();
				if (!ticket_current(client, unix_now))
					return acknowledge(client, frame.type, Status::unauthenticated);
				const AccountId* sender_account = account_id(client);
				if (!sender_account || !routing_.in_channel(client, verified_roster_->room()))
					return acknowledge(client, frame.type, Status::team_unverified);
				const std::uint8_t observed_color = verified_roster_->color(*sender_account, now);
				if (observed_color == 0) return acknowledge(client, frame.type, Status::team_unverified);
				forwarded.payload[sender_id_size + 4] = observed_color;
				for (ClientId recipient : route.recipients) {
					const AccountId* recipient_account = account_id(recipient);
					if (recipient_account && ticket_current(recipient, unix_now) &&
						verified_roster_->color(*recipient_account, now) == observed_color)
						outcome.deliveries.push_back({recipient, forwarded, client});
				}
				return outcome;
			}
			if (require_verified_team_routing_ && versioned)
				return acknowledge(client, frame.type, Status::team_unverified);
			if (versioned) colors_[client] = senderColor;
			for (ClientId recipient : route.recipients) {
				if (versioned) {
					// Colors and room membership are client claims, not authorization.
					// This filters unknown/mismatching claims for cooperating clients;
					// yellow and unversioned audio are not team-filtered.
					if (senderColor == color_unknown) continue;
					if (senderColor == 1 || senderColor == 2) {
						auto recipientColor = colors_.find(recipient);
						const std::uint8_t knownRecipientColor = recipientColor == colors_.end() ?
							color_unknown : recipientColor->second;
						if (knownRecipientColor != senderColor) continue;
					}
				}
				outcome.deliveries.push_back({recipient, forwarded});
			}
			return outcome;
		}
		return acknowledge(client, frame.type, Status::unknown_command);
	}

	Outcome disconnect(ClientId client) {
		Outcome outcome = leave_room(client);
		advance_state_generation();
		authenticated_.erase(client);
		ticket_expirations_.erase(client);
		return outcome;
	}

private:
	void advance_state_generation() {
		if (!verified_roster_) return;
		if (state_generation_ == UINT64_MAX) throw std::overflow_error("routing generation exhausted");
		++state_generation_;
	}

	bool ticket_current(ClientId client, std::uint64_t unix_now) {
		auto it = ticket_expirations_.find(client);
		if (it == ticket_expirations_.end()) return false;
		if (it->second > unix_now) return true;
		ticket_expirations_.erase(it);
		return false;
	}

	Outcome leave_room(ClientId client) {
		Route previous = routing_.route(client, 1);
		Outcome outcome{convert(routing_.leave(client)), {}};
		colors_.erase(client);
		names_.erase(client);
		if (outcome.status == Status::ok) {
			advance_state_generation();
			append_departures(outcome, client, previous.recipients);
		}
		return outcome;
	}

	static void append_departures(Outcome& outcome, ClientId sender, const std::vector<ClientId>& recipients) {
		Frame notification{sender_departed, {}};
		for (int shift = 56; shift >= 0; shift -= 8)
			notification.payload.push_back(static_cast<std::uint8_t>(sender >> shift));
		for (ClientId recipient : recipients) outcome.deliveries.push_back({recipient, notification});
	}

	static Status convert(Result result) {
		switch (result) {
		case Result::ok: return Status::ok;
		case Result::invalid_client: return Status::invalid_client;
		case Result::invalid_channel: return Status::invalid_channel;
		case Result::capacity_reached: return Status::capacity_reached;
		case Result::not_joined: return Status::not_joined;
		case Result::invalid_payload: return Status::invalid_payload;
		}
		throw std::logic_error("unexpected routing result");
	}

	static Outcome acknowledge(ClientId client, std::uint8_t command, Status status) {
		Frame response{reply, {command, static_cast<std::uint8_t>(status)}};
		return {status, {{client, std::move(response)}}};
	}

	Routing routing_;
	std::unordered_map<ClientId, std::uint8_t> colors_;
	std::unordered_map<ClientId, std::string> names_;
	bool require_verified_team_routing_ = false;
	secure::Key ticket_key_{};
	secure::Key previous_ticket_key_{};
	bool has_previous_ticket_key_ = false;
	std::function<std::uint64_t()> clock_ = &unix_time_now;
	bool auth_required_ = false;
	BanList bans_;
	std::unordered_map<ClientId, std::array<std::uint8_t, Ticket::account_id_size>> authenticated_;
	std::unordered_map<ClientId, std::uint64_t> ticket_expirations_;
	const VerifiedRoster* verified_roster_ = nullptr;
	std::function<std::uint64_t()> verified_clock_;
	std::uint64_t state_generation_ = 0;
};

} // namespace protocol
} // namespace voice_relay
