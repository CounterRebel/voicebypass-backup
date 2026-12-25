// Exercises the opt-in, ticket-gated production observer channel end to end:
// a single env-configured Server accepts ordinary players on its main listener
// and a single authenticated observer on a separate dedicated listener, and the
// two never block or interfere with each other.
#include "client.h"
#include "server.h"
#include "session.h"
#include "../ticket_service/text_util.h"
#include <cstdio>
#include <string>

using namespace voice_relay;
namespace p = voice_relay::protocol;

namespace {
int failures = 0;
void check(bool value, const char* text) {
	std::printf("%s: %s\n", value ? "PASS" : "FAIL", text);
	if (!value) ++failures;
}
}

int main() {
	// Isolate from any enrolled relay key on this machine so the test's own
	// VIVOX_RELAY_KEY is what actually gets used (enrolled keys take priority).
	char directory[MAX_PATH]{};
	char temporary[MAX_PATH]{};
	if (!GetTempPathA(MAX_PATH, directory) || !GetTempFileNameA(directory, "obs", 0, temporary)) return 1;
	if (!DeleteFileA(temporary) || !CreateDirectoryA(temporary, nullptr)) return 1;
	if (_putenv_s("LOCALAPPDATA", temporary) != 0) return 1;

	secure::Key transport{};
	transport.fill(11);
	secure::Key signing{};
	signing.fill(22);
	AccountId observer_account{};
	observer_account.fill(0x5A);
	AccountId impostor_account{};
	impostor_account.fill(0x5B);
	AccountId red{}, blue{};
	red.fill(1);
	blue.fill(2);
	std::string error;
	std::uint64_t monotonic_ms = 100;

	SetEnvironmentVariableA("VIVOX_RELAY_KEY", ticket_service::hex_encode(transport.data(), transport.size()).c_str());
	SetEnvironmentVariableA("VIVOX_TICKET_KEY", ticket_service::hex_encode(signing.data(), signing.size()).c_str());
	SetEnvironmentVariableA("VIVOX_OBSERVER_PORT", "0");
	SetEnvironmentVariableA("VIVOX_OBSERVER_ACCOUNT_ID",
		ticket_service::hex_encode(observer_account.data(), observer_account.size()).c_str());

	Server server([&] { return monotonic_ms; });
	bool ok = server.start(0, error);
	check(ok, "production env configuration starts the player and observer listeners");
	ok = ok && server.observer_port() != 0 && server.observer_port() != server.port();
	check(ok, "observer listener binds to its own dedicated port");

	Session sender, recipient;
	ok = ok && sender.connect("127.0.0.1", server.port(), transport, error) &&
		recipient.connect("127.0.0.1", server.port(), transport, error);
	Client observer;
	auto pump = [&] { return server.tick(1, error) && sender.tick(1, error) && recipient.tick(1, error) &&
		(observer.state() == Client::State::disconnected || observer.tick(1, error)); };
	for (int i = 0; ok && i < 2000 &&
		(sender.connection_state() != Client::State::connected || recipient.connection_state() != Client::State::connected); ++i)
		ok = pump();
	check(ok && sender.connection_state() == Client::State::connected &&
		recipient.connection_state() == Client::State::connected, "ordinary players connect on the main listener");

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
	first.account_id = red;
	second.account_id = blue;
	first.expires_at_unix = second.expires_at_unix = unix_time_now() + 60;
	std::vector<std::uint8_t> first_ticket, second_ticket;
	SessionEvent event;
	ok = ok && issue_ticket(signing, first, first_ticket, error) && issue_ticket(signing, second, second_ticket, error) &&
		sender.send_ticket(first_ticket, error) && recipient.send_ticket(second_ticket, error) &&
		wait_event(sender, event) && event.command == p::auth_ticket && event.status == p::Status::ok &&
		wait_event(recipient, event) && event.command == p::auth_ticket && event.status == p::Status::ok &&
		sender.join("M61", error) && recipient.join("M61", error) &&
		wait_event(sender, event) && event.command == p::join && event.status == p::Status::ok &&
		wait_event(recipient, event) && event.command == p::join && event.status == p::Status::ok;
	check(ok, "both players authenticate and join a match room");

	// The sender dishonestly claims blue; a correct trusted roster must still
	// route by the account's observed (red) color, never the client's claim.
	const std::vector<std::uint8_t> audio{'V', 'B', 'V', '1', 2, 1, 0, 0, 0xAA};
	ok = ok && sender.send_audio(audio, error) && wait_event(sender, event);
	check(ok && event.status == p::Status::team_unverified,
		"team audio is rejected before any observer attaches, exactly as production does today");

	Ticket impostor_ticket;
	impostor_ticket.account_id = impostor_account;
	impostor_ticket.expires_at_unix = unix_time_now() + 60;
	std::vector<std::uint8_t> impostor_bytes;
	bool rejected_ok = ok && issue_ticket(signing, impostor_ticket, impostor_bytes, error);
	rejected_ok = rejected_ok && observer.connect_loopback(server.observer_port(), transport, error);
	for (int i = 0; rejected_ok && i < 2000 && observer.state() != Client::State::connected; ++i)
		rejected_ok = server.tick(1, error) && observer.tick(1, error);
	rejected_ok = rejected_ok && observer.enqueue(Frame{p::auth_ticket, impostor_bytes}, error);
	bool rejection_observed = false;
	for (int i = 0; rejected_ok && i < 2000 && !rejection_observed; ++i) {
		rejected_ok = server.tick(1, error);
		if (rejected_ok && !observer.tick(1, error)) rejection_observed = true;
	}
	check(ok && rejected_ok && rejection_observed && observer.state() != Client::State::connected,
		"a correctly-keyed connection presenting the wrong account's ticket is rejected as observer");
	observer.close();
	for (int i = 0; ok && i < 50; ++i) ok = pump();

	Ticket observer_ticket;
	observer_ticket.account_id = observer_account;
	observer_ticket.expires_at_unix = unix_time_now() + 60;
	std::vector<std::uint8_t> observer_bytes;
	ok = ok && issue_ticket(signing, observer_ticket, observer_bytes, error);
	ok = ok && observer.connect_loopback(server.observer_port(), transport, error);
	for (int i = 0; ok && i < 2000 && observer.state() != Client::State::connected; ++i) ok = pump();
	ok = ok && observer.enqueue(Frame{p::auth_ticket, observer_bytes}, error);
	Frame challenge;
	bool received_challenge = false;
	for (int i = 0; ok && i < 2000 && !received_challenge; ++i) {
		received_challenge = observer.pop(challenge);
		if (!received_challenge) ok = pump();
	}
	check(ok && received_challenge && challenge.type == 0x11, "observer with the trusted account's ticket is challenged");
	// Both accounts are truly on the same (red) team per the trusted roster;
	// the sender's audio frame dishonestly claims blue (color 2) below, so a
	// delivery to the recipient only happens if the server used the roster's
	// true color, not the client's claim.
	Frame snapshot{0x10, challenge.payload};
	snapshot.payload.insert(snapshot.payload.end(), {1, 3, 'M', '6', '1', 2});
	snapshot.payload.insert(snapshot.payload.end(), red.begin(), red.end());
	snapshot.payload.push_back(1);
	snapshot.payload.insert(snapshot.payload.end(), blue.begin(), blue.end());
	snapshot.payload.push_back(1);
	ok = ok && observer.enqueue(snapshot, error);
	Frame next_challenge;
	bool reissued = false;
	for (int i = 0; ok && i < 2000 && !reissued; ++i) {
		reissued = observer.pop(next_challenge);
		if (!reissued) ok = pump();
	}
	check(ok && reissued && next_challenge.type == 0x11, "observer snapshot is applied and the server re-issues a fresh challenge");
	ok = ok && sender.send_audio(audio, error) && wait_event(recipient, event);
	check(ok && event.kind == SessionEvent::Kind::audio && event.audio.size() == audio.size() && event.audio[4] == 1,
		"authenticated production observer snapshot authorizes correctly-colored audio despite the sender's false claim");
	check(ok && sender.connection_state() == Client::State::connected &&
		recipient.connection_state() == Client::State::connected, "ordinary players stayed connected throughout observer setup");

	observer.close();
	for (int i = 0; ok && i < 2000 && server.connection_count() != 2; ++i) ok = pump();
	check(ok && server.connection_count() == 2, "observer disconnect leaves both ordinary players connected");
	ok = ok && sender.send_audio(audio, error) && wait_event(sender, event);
	check(ok && event.status == p::Status::team_unverified,
		"observer disconnect immediately reverts to fail-closed team routing");

	if (!ok && !error.empty()) std::fprintf(stderr, "observer production test: %s\n", error.c_str());
	return failures ? 1 : 0;
}
