// Experimental relay command processing; transport must authenticate clients and serialize calls.
#pragma once

#include "framing.h"
#include "ticket.h"
#include "ban_list.h"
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
	unauthenticated = 7
};

struct Delivery {
	ClientId recipient;
	Frame frame;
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
			authenticated_[client] = account_id;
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
			if (versioned) colors_[client] = senderColor;
			for (ClientId recipient : route.recipients) {
				if (versioned) {
					// Yellow is free-for-all and reaches everyone in the match room.
					// Team voice is fail-closed: a red/blue sender reaches only a
					// recipient that has explicitly published the same team. Unknown
					// state never leaks team audio to an opponent while replication is
					// still resolving the recipient's team.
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
		authenticated_.erase(client);
		return outcome;
	}

private:
	Outcome leave_room(ClientId client) {
		Route previous = routing_.route(client, 1);
		Outcome outcome{convert(routing_.leave(client)), {}};
		colors_.erase(client);
		names_.erase(client);
		if (outcome.status == Status::ok) append_departures(outcome, client, previous.recipients);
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
	secure::Key ticket_key_{};
	secure::Key previous_ticket_key_{};
	bool has_previous_ticket_key_ = false;
	std::function<std::uint64_t()> clock_ = &unix_time_now;
	bool auth_required_ = false;
	BanList bans_;
	std::unordered_map<ClientId, std::array<std::uint8_t, Ticket::account_id_size>> authenticated_;
};

} // namespace protocol
} // namespace voice_relay
