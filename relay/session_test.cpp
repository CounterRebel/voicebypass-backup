// Loopback integration checks for relay session state and protocol events.
#include "session.h"
#include "server.h"
#include <cstdio>
#include <string>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

namespace {
using namespace voice_relay;
namespace p = voice_relay::protocol;
int failures = 0;
void check(bool value, const char* text) {
	std::printf("%s: %s\n", value ? "PASS" : "FAIL", text);
	if (!value) ++failures;
}
bool pump(Server& server, Session& a, Session& b, std::string& error) {
	return server.tick(1, error) && a.tick(1, error) && b.tick(1, error);
}
bool wait_event(Server& server, Session& a, Session& b, Session& target, SessionEvent& event, std::string& error) {
	for (int i = 0; i < 1000; ++i) {
		auto result = target.next_event(event, error);
		if (result == Session::EventResult::event) return true;
		if (result == Session::EventResult::error || !pump(server, a, b, error)) return false;
	}
	error = "event timed out";
	return false;
}
bool reply(const SessionEvent& event, std::uint8_t command, p::Status status) {
	return event.kind == SessionEvent::Kind::reply && event.command == command && event.status == status;
}

void test_disconnect_order() {
	Server server;
	Session a, b;
	std::string error;
	bool ok = server.start(0, error) && a.connect_loopback(server.port(), error) && b.connect_loopback(server.port(), error);
	for (int i = 0; ok && i < 1000 &&
		(a.connection_state() != Client::State::connected || b.connection_state() != Client::State::connected); ++i)
		ok = pump(server, a, b, error);
	ok = ok && a.connection_state() == Client::State::connected && b.connection_state() == Client::State::connected;
	SessionEvent event;
	ok = ok && a.join("red", error) && b.join("red", error) &&
		wait_event(server, a, b, a, event, error) && reply(event, p::join, p::Status::ok) &&
		wait_event(server, a, b, b, event, error) && reply(event, p::join, p::Status::ok);
	// Enqueue audio before leave: server processing must preserve the order for b.
	ok = ok && a.send_audio({42}, error) && a.leave(error) &&
		wait_event(server, a, b, a, event, error) && reply(event, p::leave, p::Status::ok);
	SessionEvent audio, departure;
	ok = ok && wait_event(server, a, b, b, audio, error) && wait_event(server, a, b, b, departure, error);
	check(ok && audio.kind == SessionEvent::Kind::audio && audio.audio == std::vector<std::uint8_t>{42} &&
		departure.kind == SessionEvent::Kind::sender_departed && departure.sender == audio.sender,
		"audio arrives before leave notification for the same sender");
	ok = ok && a.join("red", error) && wait_event(server, a, b, a, event, error) && reply(event, p::join, p::Status::ok) &&
		a.send_audio({43}, error) && wait_event(server, a, b, b, audio, error);
	ClientId id = audio.sender;
	a.close();
	bool got_departure = false;
	for (int i = 0; ok && i < 1000; ++i) {
		if (!server.tick(2, error) || !b.tick(2, error)) { ok = false; break; }
		auto result = b.next_event(departure, error);
		if (result == Session::EventResult::error) { ok = false; break; }
		if (result == Session::EventResult::event) { got_departure = true; break; }
	}
	check(ok && audio.kind == SessionEvent::Kind::audio && audio.audio == std::vector<std::uint8_t>{43} &&
		id != 0 && got_departure && departure.kind == SessionEvent::Kind::sender_departed && departure.sender == id,
		"socket disconnect notifies remaining member after rejoin");
	if (!ok && !error.empty()) std::fprintf(stderr, "disconnect test: %s\n", error.c_str());
}

void test_peer_frame(const Frame& frame, bool pending, bool valid, const char* description) {
	WSADATA data{};
	if (WSAStartup(MAKEWORD(2, 2), &data) != 0) { check(false, description); return; }
	SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	SOCKET peer = INVALID_SOCKET;
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int length = sizeof(address);
	std::string error;
	Session session;
	bool ok = listener != INVALID_SOCKET &&
		bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != SOCKET_ERROR &&
		listen(listener, 1) != SOCKET_ERROR &&
		getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) != SOCKET_ERROR &&
		session.connect_loopback(ntohs(address.sin_port), error);
	if (ok) {
		fd_set reads;
		FD_ZERO(&reads); FD_SET(listener, &reads);
		timeval timeout{2, 0};
		ok = select(0, &reads, nullptr, nullptr, &timeout) > 0;
		if (ok) { peer = accept(listener, nullptr, nullptr); ok = peer != INVALID_SOCKET; }
	}
	for (int i = 0; ok && i < 1000 && session.connection_state() == Client::State::connecting; ++i)
		ok = session.tick(2, error);
	ok = ok && session.connection_state() == Client::State::connected;
	if (ok && pending) ok = session.join("red", error);
	std::vector<std::uint8_t> bytes;
	if (ok) ok = encode_frame(frame, bytes) && send(peer, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()), 0) == static_cast<int>(bytes.size());
	SessionEvent event;
	event.sender = 123;
	Session::EventResult result = Session::EventResult::empty;
	for (int i = 0; ok && i < 1000 && result == Session::EventResult::empty; ++i) {
		ok = session.tick(2, error);
		if (ok) result = session.next_event(event, error);
	}
	if (valid) {
		ok = ok && result == Session::EventResult::event && event.kind == SessionEvent::Kind::audio &&
			event.sender == 0x0102030405060708ULL && event.audio == std::vector<std::uint8_t>{0xFF} &&
			session.command_pending() && session.channel().empty();
	} else {
		ok = ok && result == Session::EventResult::error && !error.empty() && event.sender == 123 &&
			session.connection_state() == Client::State::disconnected && !session.command_pending() && session.channel().empty();
	}
	check(ok, description);
	session.close();
	if (peer != INVALID_SOCKET) closesocket(peer);
	if (listener != INVALID_SOCKET) closesocket(listener);
	if (WSACleanup() == SOCKET_ERROR) check(false, "mock peer cleanup");
}

// Establishes a genuinely joined session (channel_ == "red") over a raw mock peer socket, then
// injects a single attacker/server-controlled reply frame and checks the resulting event and
// membership state. Covers reply(command, status) combinations the real server never produces
// in these tests' other scenarios (session.h accepts any status for audio/leave replies besides
// the ones already covered, and must only clear membership for the documented not_joined case).
void test_joined_reply_status(std::uint8_t command, p::Status status, bool expect_channel_cleared, const char* description) {
	WSADATA data{};
	if (WSAStartup(MAKEWORD(2, 2), &data) != 0) { check(false, description); return; }
	SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	SOCKET peer = INVALID_SOCKET;
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int length = sizeof(address);
	std::string error;
	Session session;
	bool ok = listener != INVALID_SOCKET &&
		bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != SOCKET_ERROR &&
		listen(listener, 1) != SOCKET_ERROR &&
		getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) != SOCKET_ERROR &&
		session.connect_loopback(ntohs(address.sin_port), error);
	if (ok) {
		fd_set reads;
		FD_ZERO(&reads); FD_SET(listener, &reads);
		timeval timeout{2, 0};
		ok = select(0, &reads, nullptr, nullptr, &timeout) > 0;
		if (ok) { peer = accept(listener, nullptr, nullptr); ok = peer != INVALID_SOCKET; }
	}
	for (int i = 0; ok && i < 1000 && session.connection_state() == Client::State::connecting; ++i)
		ok = session.tick(2, error);
	ok = ok && session.connection_state() == Client::State::connected && session.join("red", error);
	auto send_frame = [&](const Frame& frame) {
		std::vector<std::uint8_t> bytes;
		return encode_frame(frame, bytes) &&
			send(peer, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()), 0) == static_cast<int>(bytes.size());
	};
	auto wait_one_event = [&](SessionEvent& event) {
		Session::EventResult result = Session::EventResult::empty;
		for (int i = 0; ok && i < 1000 && result == Session::EventResult::empty; ++i) {
			ok = session.tick(2, error);
			if (ok) result = session.next_event(event, error);
		}
		return result;
	};
	ok = ok && send_frame(Frame{p::reply, {p::join, static_cast<std::uint8_t>(p::Status::ok)}});
	SessionEvent join_event;
	ok = ok && wait_one_event(join_event) == Session::EventResult::event &&
		reply(join_event, p::join, p::Status::ok) && session.channel() == "red" && !session.command_pending();
	// Establish pending membership state only when testing a join or leave reply; audio and
	// auth_ticket replies are accepted regardless of pending_ (session.h has no pending_ check
	// on those branches).
	if (ok && command == p::leave) ok = session.leave(error);
	else if (ok && command == p::join) ok = session.join("blue", error);
	ok = ok && send_frame(Frame{p::reply, {command, static_cast<std::uint8_t>(status)}});
	SessionEvent event;
	Session::EventResult result = ok ? wait_one_event(event) : Session::EventResult::empty;
	ok = ok && result == Session::EventResult::event && reply(event, command, status) &&
		session.channel().empty() == expect_channel_cleared &&
		(expect_channel_cleared || session.channel() == "red") && !session.command_pending();
	check(ok, description);
	session.close();
	if (peer != INVALID_SOCKET) closesocket(peer);
	if (listener != INVALID_SOCKET) closesocket(listener);
	if (WSACleanup() == SOCKET_ERROR) check(false, "mock peer cleanup (joined reply status)");
}
}

int main() {
	Server server;
	Session a, b;
	std::string error;
	if (!server.start(0, error)) { std::fprintf(stderr, "server start: %s\n", error.c_str()); return 1; }
	bool connected = a.connect_loopback(server.port(), error) && b.connect_loopback(server.port(), error);
	for (int i = 0; connected && i < 1000 &&
		(a.connection_state() != Client::State::connected || b.connection_state() != Client::State::connected); ++i)
		connected = pump(server, a, b, error);
	connected = connected && a.connection_state() == Client::State::connected && b.connection_state() == Client::State::connected;
	check(connected, "sessions connect");
	if (connected) {
		check(!a.send_audio({1}, error) && !a.leave(error) && !a.join("", error), "unjoined operations and empty channel rejected");
		bool queued = a.join("red", error) && b.join("red", error);
		check(queued && a.command_pending() && a.channel().empty() && !a.join("blue", error) &&
			!a.leave(error) && !a.send_audio({1}, error), "join remains pending until reply and blocks overlapping operations");
		SessionEvent ea, eb;
		bool joined = queued && wait_event(server, a, b, a, ea, error) && wait_event(server, a, b, b, eb, error);
		check(joined && reply(ea, p::join, p::Status::ok) && reply(eb, p::join, p::Status::ok) &&
			a.channel() == "red" && b.channel() == "red" && !a.command_pending(), "join acknowledgement establishes membership");
		check(joined && !a.send_audio({}, error) && !a.send_audio(std::vector<std::uint8_t>(p::max_audio_length + 1), error),
			"invalid audio lengths rejected locally");
		bool sent = joined && a.send_audio({0, 0xFE, 0xFF}, error) && wait_event(server, a, b, b, eb, error);
		check(sent && eb.kind == SessionEvent::Kind::audio && eb.sender != 0 && eb.audio == std::vector<std::uint8_t>{0, 0xFE, 0xFF},
			"audio event decodes sender and preserves payload");
		ClientId sender_id = eb.sender;
		bool failed_join = joined && a.join("bad channel", error) && wait_event(server, a, b, a, ea, error);
		check(failed_join && reply(ea, p::join, p::Status::invalid_channel) && a.channel() == "red" && !a.command_pending(),
			"rejected channel move preserves prior membership");
		bool moved = failed_join && a.join("blue", error) && wait_event(server, a, b, a, ea, error);
		check(moved && reply(ea, p::join, p::Status::ok) && a.channel() == "blue", "successful channel move updates membership");
		bool notified = moved && wait_event(server, a, b, b, eb, error);
		check(notified && eb.kind == SessionEvent::Kind::sender_departed && eb.sender == sender_id,
			"old channel receives departure for moving sender");
		bool left = moved && a.leave(error) && a.channel() == "blue" && wait_event(server, a, b, a, ea, error);
		check(left && reply(ea, p::leave, p::Status::ok) && a.channel().empty() && !a.command_pending(), "leave acknowledgement clears membership");
		check(left && !a.send_audio({1}, error), "left session cannot send audio");
		bool pending = left && a.join("red", error);
		server.close();
		bool failed = false;
		for (int i = 0; pending && i < 1000; ++i) if (!a.tick(2, error)) { failed = true; break; }
		check(failed && !error.empty() && a.connection_state() == Client::State::disconnected &&
			a.channel().empty() && !a.command_pending(), "transport loss resets pending session state");
	}
	a.close(); b.close(); server.close();
	test_disconnect_order();
	test_peer_frame(Frame{p::audio_delivery, {1, 2, 3, 4, 5, 6, 7, 8, 0xFF}}, true, true,
		"audio can precede a pending join reply and decodes big-endian sender");
	test_peer_frame(Frame{p::reply, {p::join, 0}}, false, false, "unsolicited membership reply rejected");
	test_peer_frame(Frame{p::reply, {p::leave, 0}}, true, false, "mismatched membership reply rejected");
	test_peer_frame(Frame{p::reply, {p::join, 8}}, true, false, "team-unverified status is rejected for join");
	test_peer_frame(Frame{p::reply, {p::join, 9}}, true, false, "unknown status is rejected");
	test_peer_frame(Frame{p::reply, {p::join}}, true, false, "short reply rejected");
	test_peer_frame(Frame{p::reply, {p::audio, 0}}, false, false, "unexpected audio success reply rejected");
	test_peer_frame(Frame{p::audio_delivery, {0, 0, 0, 0, 0, 0, 0, 0, 1}}, false, false, "zero sender rejected");
	test_peer_frame(Frame{p::audio_delivery, {1, 2, 3, 4, 5, 6, 7, 8}}, false, false, "empty audio delivery rejected");
	test_peer_frame(Frame{p::sender_departed, {1, 2, 3}}, false, false, "short departure rejected");
	test_peer_frame(Frame{p::sender_departed, {0, 0, 0, 0, 0, 0, 0, 0}}, false, false, "zero departed sender rejected");
	test_peer_frame(Frame{0x83, {}}, false, false, "unknown server frame rejected");
	test_joined_reply_status(p::audio, p::Status::invalid_payload, false,
		"audio error reply other than not_joined is accepted without clearing membership");
	test_joined_reply_status(p::audio, p::Status::team_unverified, false,
		"team-unverified audio reply preserves membership");
	test_joined_reply_status(p::audio, p::Status::not_joined, true,
		"audio reply with not_joined status is accepted and clears membership");
	test_joined_reply_status(p::leave, p::Status::not_joined, true,
		"leave reply with not_joined status while pending is accepted and clears membership");
	test_joined_reply_status(p::join, p::Status::unauthenticated, false,
		"pending join reply with unauthenticated status is accepted and preserves current channel");
	test_joined_reply_status(p::leave, p::Status::unauthenticated, false,
		"pending leave reply with unauthenticated status is accepted and preserves current channel");
	test_joined_reply_status(p::auth_ticket, p::Status::ok, false,
		"auth_ticket reply is accepted as a fire-and-forget event without affecting membership");
	test_joined_reply_status(p::auth_ticket, p::Status::unauthenticated, false,
		"auth_ticket failure reply is accepted as a fire-and-forget event without affecting membership");
	if (failures && !error.empty()) std::fprintf(stderr, "last error: %s\n", error.c_str());
	return failures ? 1 : 0;
}
