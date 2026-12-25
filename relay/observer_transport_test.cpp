#include "server.h"
#include "client.h"
#include <cstdio>

using namespace voice_relay;

int main() {
	int failures = 0;
	auto check = [&](bool ok, const char* text) {
		std::printf("%s: %s\n", ok ? "PASS" : "FAIL", text);
		if (!ok) ++failures;
	};
	secure::Key key{};
	key.fill(42);
	std::uint64_t now = 100;
	VerifiedRoster roster;
	Server server([&] { return now; });
	Client observer;
	std::string error;
	bool ok = server.start(0, key, error);
	if (ok) server.set_observer_receiver_for_test(roster);
	secure::Key wrong_key{};
	wrong_key.fill(43);
	Client rejected;
	bool rejected_connect = ok && rejected.connect_loopback(server.port(), wrong_key, error);
	bool rejection_observed = false;
	for (int i = 0; rejected_connect && i < 2000 && !rejection_observed; ++i) {
		ok = server.tick(1, error);
		if (!ok) break;
		if (!rejected.tick(1, error)) rejection_observed = true;
		if (rejected.state() == Client::State::connected) break;
	}
	check(ok && rejected_connect && rejection_observed && rejected.state() == Client::State::disconnected,
		"observer with wrong key is rejected");
	rejected.close();
	for (int i = 0; ok && i < 2000 && server.connection_count() != 0; ++i) ok = server.tick(1, error);
	check(ok && server.connection_count() == 0, "rejected observer releases listener");
	error.clear();
	auto pump = [&] { return server.tick(1, error) && observer.tick(1, error); };
	auto connect = [&] {
		if (!observer.connect_loopback(server.port(), key, error)) return false;
		for (int i = 0; i < 2000 && observer.state() != Client::State::connected; ++i)
			if (!pump()) return false;
		return observer.state() == Client::State::connected;
	};
	auto challenge = [&](Frame& output) {
		for (int i = 0; i < 2000; ++i) {
			if (observer.pop(output)) return output.type == 0x11 && output.payload.size() == ObserverChallenge::Token{}.size();
			if (!pump()) return false;
		}
		return false;
	};
	auto response = [](const Frame& token, const Frame& snapshot) {
		Frame result{0x10, token.payload};
		result.payload.insert(result.payload.end(), snapshot.payload.begin(), snapshot.payload.end());
		return result;
	};
	ok = ok && connect();
	check(ok, "observer authenticates on isolated listener");
	AccountId account{};
	account[0] = 1;
	Frame snapshot{0x10, {1, 3, 'M', '6', '1', 1}};
	snapshot.payload.insert(snapshot.payload.end(), account.begin(), account.end());
	snapshot.payload.push_back(1);
	Frame token;
	ok = ok && challenge(token) && observer.enqueue(response(token, snapshot), error);
	for (int i = 0; ok && i < 2000 && roster.color(account, now) != 1; ++i) ok = pump();
	check(ok && roster.color(account, now) == 1, "challenged encrypted snapshot updates roster");
	Frame boundary{0x10, {1, 3, 'M', '6', '1', 68}};
	for (std::uint8_t i = 0; i < 68; ++i) {
		AccountId member{};
		member[0] = i;
		boundary.payload.insert(boundary.payload.end(), member.begin(), member.end());
		boundary.payload.push_back(2);
	}
	ok = ok && challenge(token) && observer.enqueue(response(token, boundary), error);
	for (int i = 0; ok && i < 2000 && roster.color(account, now) != 2; ++i) ok = pump();
	check(ok && roster.color(account, now) == 2, "largest challenged short-room snapshot reaches roster");
	boundary.payload[5] = 69;
	AccountId extra{};
	extra[0] = 68;
	boundary.payload.insert(boundary.payload.end(), extra.begin(), extra.end());
	boundary.payload.push_back(2);
	check(!observer.enqueue(response(token, boundary), error) && roster.color(account, now) == 2,
		"oversized challenged snapshot is rejected before transport");
	error.clear();
	observer.close();
	for (int i = 0; ok && i < 2000 && server.connection_count() != 0; ++i) ok = server.tick(1, error);
	check(ok && server.connection_count() == 0 && roster.color(account, now) == 0,
		"observer disconnect immediately invalidates roster");
	ok = ok && connect() && challenge(token) && observer.enqueue(response(token, snapshot), error);
	for (int i = 0; ok && i < 2000 && roster.color(account, now) != 1; ++i) ok = pump();
	Frame previous = token;
	ok = ok && challenge(token) && observer.enqueue(response(previous, snapshot), error);
	for (int i = 0; ok && i < 2000 && server.connection_count() != 0; ++i) ok = observer.tick(1, error) && server.tick(1, error);
	check(ok && server.connection_count() == 0 && roster.color(account, now) == 0,
		"replayed challenge closes observer and invalidates roster");
	observer.close();
	ok = ok && connect() && challenge(token) && observer.enqueue(response(token, snapshot), error);
	for (int i = 0; ok && i < 2000 && roster.color(account, now) != 1; ++i) ok = pump();
	ok = ok && challenge(token);
	now += VerifiedRoster::max_age_ms;
	ok = ok && observer.enqueue(response(token, snapshot), error);
	for (int i = 0; ok && i < 2000 && server.connection_count() != 0; ++i) ok = observer.tick(1, error) && server.tick(1, error);
	check(ok && server.connection_count() == 0 && roster.color(account, now) == 0,
		"delayed challenge response closes observer and cannot renew roster");
	observer.close();
	ok = ok && connect() && challenge(token) && observer.enqueue(response(token, snapshot), error);
	for (int i = 0; ok && i < 2000 && roster.color(account, now) != 1; ++i) ok = pump();
	Frame invalid{0x10, {1}};
	ok = ok && observer.enqueue(invalid, error);
	for (int i = 0; ok && i < 2000 && server.connection_count() != 0; ++i) ok = observer.tick(1, error) && server.tick(1, error);
	check(ok && server.connection_count() == 0 && roster.color(account, now) == 0,
		"malformed encrypted snapshot closes observer and invalidates roster");
	observer.close();
	ok = ok && observer.connect_loopback(server.port(), key, error);
	for (int i = 0; ok && i < 2000 && server.connection_count() == 0; ++i) ok = server.tick(1, error);
	check(ok && server.connection_count() == 1, "idle observer connection accepted for timeout test");
	now += Server::observer_handshake_timeout_ms;
	ok = ok && server.tick(1, error);
	check(ok && server.connection_count() == 0, "stalled observer handshake releases listener");
	observer.close();
	ok = ok && connect() && challenge(token) && observer.enqueue(response(token, snapshot), error);
	for (int i = 0; ok && i < 2000 && roster.color(account, now) != 1; ++i) ok = pump();
	ok = ok && challenge(token);
	now += VerifiedRoster::max_age_ms;
	ok = ok && server.tick(1, error);
	check(ok && server.connection_count() == 0 && roster.color(account, now) == 0,
		"missing challenge response closes observer and invalidates roster");
	observer.close();
	ok = ok && connect() && challenge(token) && observer.enqueue(response(token, snapshot), error);
	for (int i = 0; ok && i < 2000 && roster.color(account, now) != 1; ++i) ok = pump();
	check(ok && roster.color(account, now) == 1, "observer restores roster before shutdown");
	server.close();
	check(roster.color(account, now) == 0, "listener shutdown invalidates roster");
	if (!ok) std::fprintf(stderr, "observer transport test: %s\n", error.c_str());
	observer.close();
	return failures ? 1 : 0;
}
