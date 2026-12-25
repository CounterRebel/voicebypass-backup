#include "observer_snapshot.h"
#include <cstdio>
#include <vector>

using namespace voice_relay;

int main() {
	int failures = 0;
	auto check = [&](bool ok, const char* message) {
		std::printf("%s: %s\n", ok ? "PASS" : "FAIL", message);
		if (!ok) ++failures;
	};
	VerifiedRoster roster;
	ObserverSnapshot observer(roster);
	AccountId first{};
	first[0] = 1;
	AccountId second{};
	second[0] = 2;
	auto snapshot = [](const AccountId& a, const AccountId& b) {
		std::vector<std::uint8_t> bytes{1, 3, 'M', '6', '1', 2};
		bytes.insert(bytes.end(), a.begin(), a.end());
		bytes.push_back(1);
		bytes.insert(bytes.end(), b.begin(), b.end());
		bytes.push_back(2);
		return bytes;
	};
	auto valid = snapshot(first, second);
	check(observer.apply(valid, 100) && roster.room() == "M61" &&
		roster.color(first, 100) == 1 && roster.color(second, 100) == 2,
		"valid snapshot replaces roster");
	auto truncated = valid;
	truncated.pop_back();
	check(!observer.apply(truncated, 101) && roster.color(first, 101) == 0,
		"truncated snapshot invalidates previous roster");
	check(observer.apply(valid, 102), "valid snapshot after error is accepted");
	auto extra = valid;
	extra.push_back(0);
	check(!observer.apply(extra, 103) && roster.color(first, 103) == 0,
		"trailing bytes invalidate previous roster");
	check(!observer.apply(snapshot(first, first), 104), "duplicate accounts are rejected");
	auto bad_color = valid;
	bad_color.back() = 0;
	check(!observer.apply(bad_color, 105), "unverified team is rejected");
	auto bad_version = valid;
	bad_version[0] = 2;
	check(!observer.apply(bad_version, 106), "unknown format version is rejected");
	auto bad_room = valid;
	bad_room[2] = 'X';
	check(!observer.apply(bad_room, 107), "invalid room is rejected");
	auto too_many = valid;
	too_many[5] = 129;
	check(!observer.apply(too_many, 108), "oversized roster is rejected");
	std::vector<std::uint8_t> boundary{1, 3, 'M', '6', '1', 70};
	for (std::uint8_t i = 0; i < 70; ++i) {
		AccountId member{};
		member[0] = i;
		boundary.insert(boundary.end(), member.begin(), member.end());
		boundary.push_back(1);
	}
	check(boundary.size() <= Routing::max_payload_length && observer.apply(boundary, 108),
		"largest short-room snapshot fitting the transport is accepted");
	boundary[5] = 71;
	boundary.insert(boundary.end(), AccountId{}.size(), 0);
	boundary[boundary.size() - AccountId{}.size()] = 70;
	boundary.push_back(1);
	check(boundary.size() > Routing::max_payload_length && !observer.apply(boundary, 108) &&
		roster.color(first, 108) == 0, "snapshot exceeding transport limit invalidates roster");
	std::vector<std::uint8_t> long_room{1, 61, 'M'};
	long_room.insert(long_room.end(), 60, '6');
	long_room.push_back(66);
	for (std::uint8_t i = 0; i < 66; ++i) {
		AccountId member{};
		member[0] = i;
		long_room.insert(long_room.end(), member.begin(), member.end());
		long_room.push_back(2);
	}
	check(long_room.size() <= Routing::max_payload_length && observer.apply(long_room, 108),
		"largest long-room snapshot fitting the transport is accepted");
	long_room[63] = 67;
	AccountId extra_member{};
	extra_member[0] = 66;
	long_room.insert(long_room.end(), extra_member.begin(), extra_member.end());
	long_room.push_back(2);
	check(long_room.size() > Routing::max_payload_length && !observer.apply(long_room, 108) &&
		roster.color(first, 108) == 0, "long-room snapshot exceeding transport limit is rejected");
	check(observer.apply(valid, 109), "valid snapshot accepted before disconnect");
	observer.disconnected();
	check(roster.color(first, 109) == 0, "disconnect invalidates roster");
	check(observer.apply(valid, 110) && roster.color(first, 110 + VerifiedRoster::max_age_ms) == 0,
		"snapshot expires without an update");

	bool all_truncations_rejected = true;
	for (std::size_t length = 0; length < valid.size(); ++length) {
		const std::uint64_t time = 3000 + length;
		const std::vector<std::uint8_t> prefix(valid.begin(), valid.begin() + length);
		if (!observer.apply(valid, time) || observer.apply(prefix, time) || roster.color(first, time) != 0)
			all_truncations_rejected = false;
	}
	check(all_truncations_rejected, "every truncated snapshot invalidates previous authorization");

	const std::uint64_t later = 3000 + valid.size();
	check(observer.apply(valid, later), "valid snapshot accepted after truncation tests");
	check(!observer.apply(valid, later - 1) && roster.color(first, later) == 0,
		"backdated update invalidates previous authorization");

	VerifiedRoster challenged_roster;
	ObserverChallenge challenge(challenged_roster);
	ObserverChallenge::Token token{};
	token[0] = 1;
	ObserverChallenge::Token other{};
	other[0] = 2;
	challenge.begin(token, 10000);
	check(challenge.apply(token, valid, 11500) && challenged_roster.color(first, 11999) == 1,
		"challenge response is valid only for the remaining lifetime");
	check(challenged_roster.color(first, 12000) == 0,
		"response receipt does not extend challenge freshness");
	challenge.begin(other, 12000);
	check(!challenge.apply(token, valid, 12001) && challenged_roster.color(first, 12001) == 0,
		"wrong challenge invalidates authorization");
	check(!challenge.apply(other, valid, 12002), "rejected response consumes challenge");
	challenge.begin(token, 12003);
	check(challenge.apply(token, valid, 12004), "fresh challenge accepts snapshot");
	check(!challenge.apply(token, valid, 12005) && challenged_roster.color(first, 12005) == 0,
		"duplicate response invalidates authorization");
	challenge.begin(other, 12006);
	check(!challenge.apply(other, valid, 12006 + VerifiedRoster::max_age_ms),
		"response at freshness deadline is rejected");
	challenge.begin(token, 15000);
	check(!challenge.apply(token, valid, 14999), "response before challenge is rejected");
	challenge.begin(token, 15001);
	check(challenge.apply(token, valid, 15002), "fresh snapshot restores authorization");
	challenge.begin(token, 15003);
	challenge.begin(other, 15004);
	check(challenged_roster.color(first, 15004) == 0 && !challenge.apply(token, valid, 15005),
		"replacing an outstanding challenge invalidates the roster and old response");
	challenge.begin(other, 15006);
	check(challenge.apply(other, valid, 15007), "challenge accepted before disconnect");
	check(!challenge.begin(token, 15006) && challenged_roster.color(first, 15007) == 0,
		"challenge issuance after clock rollback invalidates authorization");
	challenge.begin(other, 15007);
	check(challenge.apply(other, valid, 15007), "challenge resumes after clock recovery");
	challenge.disconnected();
	check(challenged_roster.color(first, 15007) == 0 && !challenge.apply(other, valid, 15008),
		"disconnect clears authorization and pending challenge");
	challenge.begin(token, 15009);
	check(!challenge.apply(token, boundary, 15010), "challenge response accounts for token payload overhead");
	return failures ? 1 : 0;
}
