#include "server.h"
#include "session.h"
#include <cstdio>
#include <string>
#include <vector>

namespace {
using namespace voice_relay;
namespace p = voice_relay::protocol;
int failures = 0;

void check(bool value, const char* text) {
	std::printf("%s: %s\n", value ? "PASS" : "FAIL", text);
	if (!value) ++failures;
}
}

int main() {
	secure::Key transport_key{};
	secure::Key observer_key{};
	observer_key.fill(42);
	secure::Key ticket_key{};
	ticket_key.fill(7);
	std::uint64_t monotonic_ms = 100;
	std::uint64_t unix_seconds = 1000;
	VerifiedRoster roster;
	Server server([&] { return monotonic_ms; });
	Server observer_server([&] { return monotonic_ms; });
	Client observer;
	Session sender, recipient;
	std::string error;
	bool ok = observer_server.start(0, observer_key, error);
	if (ok) observer_server.set_observer_receiver_for_test(roster);
	ok = ok && server.start(0, transport_key, error);
	if (ok) server.set_verified_routing_for_test(ticket_key, roster, [&] { return unix_seconds; });
	ok = ok && sender.connect("127.0.0.1", server.port(), transport_key, error) &&
		recipient.connect("127.0.0.1", server.port(), transport_key, error);
	auto pump = [&] { return observer_server.tick(1, error) &&
		(observer.state() == Client::State::disconnected || observer.tick(1, error)) &&
		server.tick(1, error) && sender.tick(1, error) && recipient.tick(1, error); };
	for (int i = 0; ok && i < 2000 &&
		(sender.connection_state() != Client::State::connected || recipient.connection_state() != Client::State::connected); ++i)
		ok = pump();
	ok = ok && sender.connection_state() == Client::State::connected && recipient.connection_state() == Client::State::connected;
	check(ok, "test sessions establish encrypted connections");

	auto wait_event = [&](Session& target, SessionEvent& event) {
		for (int i = 0; i < 2000; ++i) {
			const auto result = target.next_event(event, error);
			if (result == Session::EventResult::event) return true;
			if (result == Session::EventResult::error || !pump()) return false;
		}
		error = "event timed out";
		return false;
	};
	Ticket first, second;
	first.account_id.fill(1);
	second.account_id.fill(2);
	first.expires_at_unix = second.expires_at_unix = 2000;
	std::vector<std::uint8_t> first_ticket, second_ticket;
	SessionEvent event;
	ok = ok && issue_ticket(ticket_key, first, first_ticket, error) && issue_ticket(ticket_key, second, second_ticket, error) &&
		sender.send_ticket(first_ticket, error) && recipient.send_ticket(second_ticket, error) &&
		wait_event(sender, event) && event.command == p::auth_ticket && event.status == p::Status::ok &&
		wait_event(recipient, event) && event.command == p::auth_ticket && event.status == p::Status::ok &&
		sender.join("M61", error) && recipient.join("M61", error) &&
		wait_event(sender, event) && event.command == p::join && event.status == p::Status::ok &&
		wait_event(recipient, event) && event.command == p::join && event.status == p::Status::ok;
	check(ok && sender.channel() == "M61" && recipient.channel() == "M61", "tickets authenticate and both sessions join");

	const std::vector<std::uint8_t> audio{'V','B','V','1',2,1,0,0,0xAA};
	ok = ok && sender.send_audio(audio, error) && wait_event(sender, event);
	check(ok && event.kind == SessionEvent::Kind::reply && event.command == p::audio &&
		event.status == p::Status::team_unverified && sender.channel() == "M61" &&
		sender.connection_state() == Client::State::connected,
		"missing roster returns team-unverified over the encrypted session without disconnecting");

	auto connect_observer = [&] {
		if (!observer.connect_loopback(observer_server.port(), observer_key, error)) return false;
		for (int i = 0; i < 2000 && observer.state() != Client::State::connected; ++i)
			if (!pump()) return false;
		Frame challenge;
		bool received_challenge = false;
		for (int i = 0; i < 2000 && !received_challenge; ++i) {
			received_challenge = observer.pop(challenge);
			if (!received_challenge && !pump()) return false;
		}
		if (!received_challenge || challenge.type != 0x11 ||
			challenge.payload.size() != ObserverChallenge::Token{}.size()) return false;
		Frame observed{0x10, challenge.payload};
		observed.payload.insert(observed.payload.end(), {1, 3, 'M', '6', '1', 2});
		observed.payload.insert(observed.payload.end(), first.account_id.begin(), first.account_id.end());
		observed.payload.push_back(1);
		observed.payload.insert(observed.payload.end(), second.account_id.begin(), second.account_id.end());
		observed.payload.push_back(1);
		if (!observer.enqueue(observed, error)) return false;
		for (int i = 0; i < 2000 && roster.color(first.account_id, monotonic_ms) != 1; ++i)
			if (!pump()) return false;
		return roster.color(first.account_id, monotonic_ms) == 1;
	};
	ok = ok && connect_observer() && sender.send_audio(audio, error) && wait_event(recipient, event);
	check(ok && event.kind == SessionEvent::Kind::audio && event.audio.size() == audio.size() &&
		event.audio[4] == 1 && event.audio[8] == 0xAA,
		"challenged observer snapshot allows teammate audio with verified metadata");

	observer.close();
	for (int i = 0; ok && i < 2000 && observer_server.connection_count() != 0; ++i) ok = pump();
	check(ok && observer_server.connection_count() == 0 && roster.color(first.account_id, monotonic_ms) == 0,
		"observer disconnect invalidates shared routing roster");
	ok = ok && sender.send_audio(audio, error) && wait_event(sender, event);
	check(ok && event.kind == SessionEvent::Kind::reply && event.command == p::audio &&
		event.status == p::Status::team_unverified && sender.channel() == "M61",
		"observer invalidation reports subsequent audio as unverified");
	for (int i = 0; ok && i < 20; ++i) ok = pump();
	SessionEvent unexpected;
	check(ok && recipient.next_event(unexpected, error) == Session::EventResult::empty,
		"recipient receives no new audio after observer invalidation");

	ok = ok && connect_observer() && sender.send_audio(audio, error);
	for (int i = 0; ok && i < 2000 && server.pending_verified_audio_for_test() == 0; ++i)
		ok = sender.tick(1, error) && server.tick(1, error);
	check(ok && server.pending_verified_audio_for_test() == 1, "verified audio is buffered before send");
	server.set_send_limit_for_test(1);
	for (int i = 0; ok && i < 2000 && server.sent_verified_audio_for_test() == 0; ++i)
		ok = server.tick(1, error);
	check(ok && server.sent_verified_audio_for_test() == 1, "one byte of the encrypted frame was sent");
	observer.close();
	for (int i = 0; ok && i < 2000 && observer_server.connection_count() != 0; ++i)
		ok = observer_server.tick(1, error);
	check(ok && observer_server.connection_count() == 0 && roster.color(first.account_id, monotonic_ms) == 0,
		"observer disconnect revokes a partially sent frame");
	for (int i = 0; ok && i < 2000 && server.connection_count() == 2; ++i)
		ok = server.tick(1, error);
	check(ok && server.connection_count() == 1, "revoked partial frame closes recipient before further transmission");
	bool recipient_alive = true;
	for (int i = 0; i < 2000 && recipient_alive; ++i) recipient_alive = recipient.tick(1, error);
	check(!recipient_alive && recipient.next_event(unexpected, error) != Session::EventResult::event,
		"recipient cannot decode the revoked partial audio frame");
	if (!ok && !error.empty()) std::fprintf(stderr, "verified wire test: %s\n", error.c_str());
	return failures ? 1 : 0;
}
