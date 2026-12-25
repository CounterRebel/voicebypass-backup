// Snapshot decoder for a future authenticated observer transport.
#pragma once

#include "framing.h"
#include "verified_roster.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace voice_relay {

class ObserverSnapshot {
public:
	// The caller must authenticate and serialize the transport before calling apply.
	explicit ObserverSnapshot(VerifiedRoster& roster) : roster_(roster) {}

	bool apply(const std::vector<std::uint8_t>& payload, std::uint64_t received_at_ms) {
		return apply_observed(payload, received_at_ms, received_at_ms);
	}

	bool apply_observed(const std::vector<std::uint8_t>& payload, std::uint64_t observed_at_ms,
		std::uint64_t received_at_ms) {
		roster_.invalidate();
		if (payload.size() < 4 || payload.size() > Routing::max_payload_length || payload[0] != 1) return false;
		const std::size_t room_size = payload[1];
		if (room_size == 0 || room_size > 61 || payload.size() < 3 + room_size) return false;
		const std::size_t count = payload[2 + room_size];
		constexpr std::size_t member_size = AccountId{}.size() + 1;
		if (count > VerifiedRoster::max_members || payload.size() != 3 + room_size + count * member_size)
			return false;
		const std::string_view room(reinterpret_cast<const char*>(payload.data() + 2), room_size);
		std::vector<ObservedTeamMember> members;
		members.reserve(count);
		std::size_t offset = 3 + room_size;
		for (std::size_t i = 0; i < count; ++i) {
			ObservedTeamMember member{};
			for (std::size_t j = 0; j < member.account.size(); ++j) member.account[j] = payload[offset++];
			member.color = payload[offset++];
			members.push_back(member);
		}
		return roster_.replace_observed(room, members, observed_at_ms, received_at_ms);
	}

	void disconnected() { roster_.invalidate(); }

private:
	VerifiedRoster& roster_;
};

// The caller must send a fresh unpredictable challenge over an authenticated
// channel and require the observer to sample only after receiving it.
class ObserverChallenge {
public:
	using Token = std::array<std::uint8_t, 32>;
	explicit ObserverChallenge(VerifiedRoster& roster) : snapshot_(roster) {}

	bool begin(const Token& token, std::uint64_t issued_at_ms) {
		if (pending_ || (clock_seen_ && issued_at_ms < last_clock_ms_)) snapshot_.disconnected();
		pending_ = false;
		if (clock_seen_ && issued_at_ms < last_clock_ms_) return false;
		last_clock_ms_ = issued_at_ms;
		clock_seen_ = true;
		token_ = token;
		issued_at_ms_ = issued_at_ms;
		pending_ = true;
		return true;
	}

	bool apply(const Token& token, const std::vector<std::uint8_t>& payload,
		std::uint64_t received_at_ms) {
		const bool allowed = pending_ && token == token_ && received_at_ms >= last_clock_ms_ &&
			received_at_ms >= issued_at_ms_ && received_at_ms - issued_at_ms_ < VerifiedRoster::max_age_ms &&
			payload.size() <= Routing::max_payload_length - token.size();
		if (received_at_ms > last_clock_ms_) last_clock_ms_ = received_at_ms;
		pending_ = false;
		if (!allowed) { snapshot_.disconnected(); return false; }
		return snapshot_.apply_observed(payload, issued_at_ms_, received_at_ms);
	}

	void disconnected() { pending_ = false; snapshot_.disconnected(); }

private:
	ObserverSnapshot snapshot_;
	Token token_{};
	std::uint64_t issued_at_ms_ = 0;
	std::uint64_t last_clock_ms_ = 0;
	bool clock_seen_ = false;
	bool pending_ = false;
};

} // namespace voice_relay
