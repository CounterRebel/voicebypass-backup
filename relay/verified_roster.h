// Experimental in-process roster state. Only a trusted observer may supply snapshots.
#pragma once

#include "ban_list.h"
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace voice_relay {

struct ObservedTeamMember {
	AccountId account;
	std::uint8_t color;
};

class VerifiedRoster {
public:
	static constexpr std::size_t max_members = 128;
	static constexpr std::uint64_t max_age_ms = 2000;

	bool replace(std::string_view room, const std::vector<ObservedTeamMember>& members,
		std::uint64_t monotonic_ms) {
		return replace_observed(room, members, monotonic_ms, monotonic_ms);
	}

	bool replace_observed(std::string_view room, const std::vector<ObservedTeamMember>& members,
		std::uint64_t observed_at_ms, std::uint64_t received_at_ms) {
		invalidate();
		if ((clock_seen_ && received_at_ms < last_clock_ms_) || received_at_ms < observed_at_ms ||
			received_at_ms - observed_at_ms >= max_age_ms) return false;
		last_clock_ms_ = received_at_ms;
		clock_seen_ = true;
		if (room.size() < 3 || room.size() > 61 || room[0] != 'M' || room.size() % 2 != 1 ||
			members.size() > max_members) return false;
		for (std::size_t i = 1; i < room.size(); ++i)
			if (!((room[i] >= '0' && room[i] <= '9') || (room[i] >= 'a' && room[i] <= 'f'))) return false;
		std::map<AccountId, std::uint8_t> next;
		for (const auto& member : members) {
			if ((member.color != 1 && member.color != 2) || !next.emplace(member.account, member.color).second)
				return false;
		}
		room_.assign(room.data(), room.size());
		members_ = std::move(next);
		observed_at_ms_ = observed_at_ms;
		valid_ = true;
		return true;
	}

	void invalidate() {
		valid_ = false;
		room_.clear();
		members_.clear();
		if (generation_ == UINT64_MAX) throw std::overflow_error("roster generation exhausted");
		++generation_;
	}

	std::uint64_t generation() const { return generation_; }

	std::uint8_t color(const AccountId& account, std::uint64_t monotonic_ms) const {
		if (clock_seen_ && monotonic_ms < last_clock_ms_) {
			valid_ = false;
			return 0;
		}
		last_clock_ms_ = monotonic_ms;
		clock_seen_ = true;
		if (!valid_) return 0;
		if (monotonic_ms < observed_at_ms_ || monotonic_ms - observed_at_ms_ >= max_age_ms) {
			valid_ = false;
			return 0;
		}
		const auto found = members_.find(account);
		return found == members_.end() ? 0 : found->second;
	}

	const std::string& room() const { return room_; }

private:
	std::string room_;
	std::map<AccountId, std::uint8_t> members_;
	std::uint64_t observed_at_ms_ = 0;
	std::uint64_t generation_ = 0;
	mutable std::uint64_t last_clock_ms_ = 0;
	mutable bool clock_seen_ = false;
	mutable bool valid_ = false;
};

} // namespace voice_relay
