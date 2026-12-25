#include "protocol.h"
#include <cstdio>
#include <stdexcept>

namespace {
using namespace voice_relay;
namespace p = voice_relay::protocol;
int failures = 0;

void check(bool value, const char* text) {
	std::printf("%s: %s\n", value ? "PASS" : "FAIL", text);
	if (!value) ++failures;
}

AccountId account(std::uint8_t id) {
	AccountId result{};
	result[0] = id;
	return result;
}

Frame ticket(const secure::Key& key, std::uint8_t id, std::uint64_t expiry = 2000) {
	Ticket value;
	value.account_id = account(id);
	value.expires_at_unix = expiry;
	std::vector<std::uint8_t> encoded;
	std::string error;
	if (!issue_ticket(key, value, encoded, error)) throw std::runtime_error(error);
	return {p::auth_ticket, std::move(encoded)};
}
}

int main() {
	secure::Key key{};
	std::uint64_t now = 100;
	std::uint64_t unix_now = 1000;
	VerifiedRoster roster;
	check(p::valid_reply_status(p::audio, static_cast<std::uint8_t>(p::Status::team_unverified)) &&
		!p::valid_reply_status(p::join, static_cast<std::uint8_t>(p::Status::team_unverified)) &&
		!p::valid_reply_status(p::audio, 9) && p::valid_reply_status(p::join, 7),
		"reply status validation accepts team-unverified only for audio");
	p::Processor legacy;
	bool rejected = false;
	try { legacy.enable_verified_team_routing(roster, [&] { return now; }); }
	catch (const std::logic_error&) { rejected = true; }
	check(rejected, "verified routing requires account authentication");

	p::Processor processor(key, [&] { return unix_now; });
	processor.enable_verified_team_routing(roster, [&] { return now; });
	for (std::uint8_t id = 1; id <= 4; ++id) {
		check(processor.process(id, ticket(key, id)).status == p::Status::ok, "account ticket accepted");
		check(processor.process(id, Frame{p::join, {'M','6','1'}}).status == p::Status::ok, "account joins room");
	}
	const Frame red{p::audio, {'V','B','V','1',1,1,0,0,0xAA}};
	const Frame blue{p::audio, {'V','B','V','1',2,1,0,0,0xAA}};
	const Frame yellow{p::audio, {'V','B','V','1',0,1,0,0,0xAA}};
	check(processor.process(1, red).status == p::Status::team_unverified, "no roster fails closed");
	check(roster.replace("M61", {{account(1), 1}, {account(2), 1}, {account(3), 2}}, now),
		"valid snapshot accepted");
	auto guard = processor.audio_guard(1, 2, 1);
	check(processor.audio_guard_current(guard), "fresh queued audio guard is accepted");
	now += VerifiedRoster::max_age_ms;
	check(!processor.audio_guard_current(guard), "expired roster revokes queued audio");
	now -= VerifiedRoster::max_age_ms;
	check(!processor.audio_guard_current(guard) &&
		processor.process(1, red).status == p::Status::team_unverified,
		"clock rollback cannot revive expired roster or queued audio");
	check(!roster.replace("M61", {{account(1), 1}, {account(2), 1}}, now),
		"a snapshot with a rolled-back clock is rejected");
	now += VerifiedRoster::max_age_ms;
	check(roster.replace("M61", {{account(1), 1}, {account(2), 1}, {account(3), 2}}, now) &&
		!processor.audio_guard_current(guard), "even an identical new snapshot revokes old queued audio");
	guard = processor.audio_guard(1, 2, 1);
	check(roster.replace("M61", {{account(1), 1}, {account(2), 2}, {account(3), 2}}, now) &&
		!processor.audio_guard_current(guard), "team switch revokes queued audio");
	check(roster.replace("M61", {{account(1), 1}, {account(2), 1}, {account(3), 2}}, now),
		"original teams restored");
	guard = processor.audio_guard(1, 2, 1);
	check(roster.replace("M62", {{account(1), 1}, {account(2), 1}}, now) &&
		!processor.audio_guard_current(guard), "match change revokes queued audio");
	check(roster.replace("M61", {{account(1), 1}, {account(2), 1}, {account(3), 2}}, now),
		"original match restored");
	guard = processor.audio_guard(1, 2, 1);
	processor.disconnect(2);
	check(!processor.audio_guard_current(guard), "disconnect revokes queued audio");
	check(processor.process(2, ticket(key, 2)).status == p::Status::ok &&
		processor.process(2, Frame{p::join, {'M','6','1'}}).status == p::Status::ok &&
		!processor.audio_guard_current(guard), "reconnection cannot revive queued audio");
	guard = processor.audio_guard(1, 2, 1);
	check(processor.process(2, Frame{p::leave, {}}).status == p::Status::ok &&
		processor.process(2, Frame{p::join, {'M','6','1'}}).status == p::Status::ok &&
		!processor.audio_guard_current(guard), "leaving and rejoining cannot revive queued audio");
	guard = processor.audio_guard(1, 2, 1);
	check(processor.process(2, ticket(key, 2)).status == p::Status::ok &&
		!processor.audio_guard_current(guard), "ticket replacement revokes queued audio");
	guard = processor.audio_guard(1, 2, 1);
	unix_now = 2000;
	check(!processor.audio_guard_current(guard), "expired ticket revokes queued audio");
	unix_now = 1000;
	check(processor.process(1, ticket(key, 1)).status == p::Status::ok &&
		processor.process(2, ticket(key, 2, 1001)).status == p::Status::ok, "tickets renewed after guard expiry");
	guard = processor.audio_guard(1, 2, 1);
	unix_now = 1001;
	check(!processor.audio_guard_current(guard), "recipient-only ticket expiry revokes queued audio");
	unix_now = 1000;
	check(!processor.audio_guard_current(guard), "clock rollback cannot revive expired recipient audio");
	check(processor.process(2, ticket(key, 2)).status == p::Status::ok, "recipient ticket renewed");
	processor.process(3, Frame{p::set_color, {1}});
	auto result = processor.process(1, blue);
	check(result.deliveries.size() == 1 && result.deliveries[0].recipient == 2 &&
		result.deliveries[0].frame.payload[p::sender_id_size + 4] == 1,
		"claims cannot override observed teams and forwarded metadata is normalized");
	check(processor.process(3, red).deliveries.empty(), "opposite team cannot hear spoofed color");
	check(processor.process(4, red).status == p::Status::team_unverified, "unobserved sender is blocked");
	check(processor.process(1, yellow).status == p::Status::invalid_payload &&
		processor.process(1, Frame{p::audio, {1, 2, 3}}).status == p::Status::invalid_payload,
		"yellow and legacy audio are rejected");
	check(processor.process(1, Frame{p::join, {'M','6','2'}}).status == p::Status::ok &&
		processor.process(1, red).status == p::Status::team_unverified, "wrong claimed room cannot route");
	processor.process(1, Frame{p::join, {'M','6','1'}});
	check(roster.replace("M61", {{account(1), 2}, {account(2), 1}, {account(3), 2}}, now),
		"updated snapshot accepted");
	result = processor.process(1, red);
	check(result.deliveries.size() == 1 && result.deliveries[0].recipient == 3 &&
		result.deliveries[0].frame.payload[p::sender_id_size + 4] == 2,
		"observed team switch changes route and forwarded color");
	now += VerifiedRoster::max_age_ms;
	check(processor.process(1, red).status == p::Status::team_unverified, "stale snapshot fails closed at deadline");
	check(roster.replace("M61", {{account(1), 1}, {account(2), 1}}, now), "new snapshot accepted");
	check(!roster.replace("M61", {{account(1), 1}, {account(1), 2}}, now) &&
		processor.process(1, red).status == p::Status::team_unverified, "duplicate account invalidates previous snapshot");
	check(!roster.replace("M61", {{account(1), 0}}, now), "unsupported free-for-all rejected");
	check(!roster.replace("invalid", {{account(1), 1}}, now), "invalid room rejected");
	check(roster.replace("M61", {{account(1), 1}, {account(2), 1}}, now), "snapshot accepted after error");
	roster.invalidate();
	check(processor.process(1, red).status == p::Status::team_unverified, "observer failure invalidation stops audio");
	check(roster.replace("M61", {{account(1), 1}, {account(2), 1}}, now), "reconnected observer provides snapshot");
	--now;
	check(processor.process(1, red).status == p::Status::team_unverified, "backward clock fails closed");
	++now;
	check(processor.process(1, red).status == p::Status::team_unverified,
		"clock recovery alone does not revive a revoked roster");
	check(roster.replace("M61", {{account(1), 1}, {account(2), 1}}, now),
		"new snapshot restores routing after clock recovery");
	check(processor.process(2, ticket(key, 2, 1001)).status == p::Status::ok, "recipient ticket can be renewed");
	unix_now = 1001;
	check(processor.process(1, red).deliveries.empty(), "expired recipient cannot receive audio");
	unix_now = 1000;
	check(processor.process(1, red).deliveries.empty(), "clock rollback does not revive an observed expiration");
	check(processor.process(2, ticket(key, 2, 2000)).status == p::Status::ok &&
		processor.process(1, red).deliveries.size() == 1, "renewed recipient can receive again");
	unix_now = 2000;
	check(processor.process(1, red).status == p::Status::unauthenticated, "expired sender cannot send audio");
	unix_now = 1000;
	check(processor.process(1, red).status == p::Status::unauthenticated, "expired sender remains blocked after clock rollback");
	check(processor.process(1, ticket(key, 1, 2000)).status == p::Status::ok, "sender can renew after expiration");
	processor.disconnect(2);
	check(processor.process(1, red).deliveries.empty(), "disconnected recipient cannot receive audio");
	return failures ? 1 : 0;
}
