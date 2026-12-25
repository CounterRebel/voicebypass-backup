#include "client.h"
#include "server.h"
#include "session.h"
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

secure::Key test_key(std::uint8_t offset = 0) {
	secure::Key key{};
	for (std::size_t i = 0; i < key.size(); ++i) key[i] = static_cast<std::uint8_t>(i + offset);
	return key;
}

bool pump(Server& server, Client& first, Client& second, std::string& error) {
	return server.tick(1, error) && first.tick(1, error) && second.tick(1, error);
}

bool wait_connected(Server& server, Client& first, Client& second, std::string& error) {
	for (int i = 0; i < 2000; ++i) {
		if (!pump(server, first, second, error)) return false;
		if (first.state() == Client::State::connected && second.state() == Client::State::connected) return true;
	}
	error = "secure connection timed out";
	return false;
}

bool wait_frame(Server& server, Client& first, Client& second, Client& target, Frame& frame, std::string& error) {
	for (int i = 0; i < 2000; ++i) {
		if (target.pop(frame)) return true;
		if (!pump(server, first, second, error)) return false;
	}
	error = "encrypted frame timed out";
	return false;
}

void test_session_lifetime() {
	Server server;
	Session session;
	std::string error;
	bool ok = server.start(0, test_key(), error) && session.connect("127.0.0.1", server.port(), test_key(), error);
	for (int i = 0; ok && i < 2000 && session.connection_state() != Client::State::connected; ++i)
		ok = server.tick(1, error) && session.tick(1, error);
	ok = ok && session.connection_state() == Client::State::connected;
	auto wait_reply = [&](std::uint8_t command) {
		SessionEvent event;
		for (int i = 0; i < 2000; ++i) {
			if (!server.tick(1, error) || !session.tick(1, error)) return false;
			auto result = session.next_event(event, error);
			if (result == Session::EventResult::error) return false;
			if (result == Session::EventResult::event)
				return event.kind == SessionEvent::Kind::reply && event.command == command && event.status == p::Status::ok;
		}
		return false;
	};
	ok = ok && session.send_heartbeat(error) && session.heartbeat_pending();
	bool duplicate_rejected = ok && !session.send_heartbeat(error);
	ok = ok && wait_reply(p::heartbeat) && !session.heartbeat_pending();
	check(ok && duplicate_rejected, "menu heartbeat is acknowledged and overlapping heartbeats are rejected");
	ok = ok && session.join("match", error) && wait_reply(p::join) && session.channel() == "match";
	ok = ok && session.leave(error) && wait_reply(p::leave) && session.channel().empty();
	check(ok && session.connection_state() == Client::State::connected && !session.send_audio({1}, error),
		"leaving audio keeps the same relay connection and prevents sending audio");
	ok = ok && session.send_heartbeat(error) && wait_reply(p::heartbeat) &&
		session.join("next-match", error) && wait_reply(p::join);
	check(ok && session.connection_state() == Client::State::connected && session.channel() == "next-match",
		"the same session remains alive in the menu and joins the next match");
	if (!ok && !error.empty()) std::fprintf(stderr, "session lifetime test: %s\n", error.c_str());
}

void test_authenticated_presence() {
	secure::Key transport_key = test_key();
	secure::Key signing_key = test_key(19);
	auto encode_key = [](const secure::Key& key) {
		static constexpr char digits[] = "0123456789abcdef";
		std::string text;
		text.reserve(key.size() * 2);
		for (std::uint8_t byte : key) {
			text.push_back(digits[byte >> 4]);
			text.push_back(digits[byte & 0x0F]);
		}
		return text;
	};
	SetEnvironmentVariableA("VIVOX_RELAY_KEY", encode_key(transport_key).c_str());
	SetEnvironmentVariableA("VIVOX_TICKET_KEY", encode_key(signing_key).c_str());
	SetEnvironmentVariableA("VIVOX_BAN_LIST", "");
	std::string error;
	Server server;
	bool ok = server.start(0, error);
	Client requester;
	Client friend_client;
	Ticket requester_ticket;
	requester_ticket.account_id.fill(1);
	requester_ticket.expires_at_unix = unix_time_now() + 60;
	Ticket friend_ticket;
	friend_ticket.account_id.fill(2);
	friend_ticket.expires_at_unix = unix_time_now() + 60;
	std::vector<std::uint8_t> requester_bytes;
	std::vector<std::uint8_t> friend_bytes;
	ok = ok && issue_ticket(signing_key, requester_ticket, requester_bytes, error) &&
		issue_ticket(signing_key, friend_ticket, friend_bytes, error) &&
		requester.connect("127.0.0.1", server.port(), transport_key, error) &&
		friend_client.connect("127.0.0.1", server.port(), transport_key, error);
	auto pump = [&] {
		return server.tick(1, error) && requester.tick(1, error) && friend_client.tick(1, error);
	};
	for (int i = 0; ok && i < 2000 &&
		(requester.state() != Client::State::connected || friend_client.state() != Client::State::connected); ++i)
		ok = pump();
	ok = ok && requester.state() == Client::State::connected && friend_client.state() == Client::State::connected &&
		requester.enqueue(Frame{p::auth_ticket, requester_bytes}, error) &&
		friend_client.enqueue(Frame{p::auth_ticket, friend_bytes}, error);
	bool requester_authenticated = false;
	bool friend_authenticated = false;
	for (int i = 0; ok && i < 2000 && (!requester_authenticated || !friend_authenticated); ++i) {
		ok = pump();
		Frame response;
		while (ok && requester.pop(response))
			requester_authenticated = requester_authenticated || (response.type == p::reply && response.payload ==
				std::vector<std::uint8_t>{p::auth_ticket, static_cast<std::uint8_t>(p::Status::ok)});
		while (ok && friend_client.pop(response))
			friend_authenticated = friend_authenticated || (response.type == p::reply && response.payload ==
				std::vector<std::uint8_t>{p::auth_ticket, static_cast<std::uint8_t>(p::Status::ok)});
	}
	AccountId offline_account{};
	offline_account.fill(3);
	Frame query{p::presence_query, {}};
	for (const AccountId& account : {requester_ticket.account_id, friend_ticket.account_id, offline_account})
		query.payload.insert(query.payload.end(), account.begin(), account.end());
	ok = ok && requester_authenticated && friend_authenticated && requester.enqueue(query, error);
	Frame presence;
	bool received = false;
	for (int i = 0; ok && i < 2000 && !received; ++i) {
		ok = pump();
		while (ok && requester.pop(presence)) received = true;
	}
	std::vector<std::uint8_t> expected;
	for (const AccountId& account : {requester_ticket.account_id, friend_ticket.account_id})
		expected.insert(expected.end(), account.begin(), account.end());
	check(ok && received && presence.type == p::presence_result && presence.payload == expected,
		"encrypted authenticated presence queries report online accounts independently of match rooms");
	if (!ok && !error.empty()) std::fprintf(stderr, "authenticated presence test: %s\n", error.c_str());
	requester.close();
	friend_client.close();
	server.close();
	SetEnvironmentVariableA("VIVOX_RELAY_KEY", nullptr);
	SetEnvironmentVariableA("VIVOX_TICKET_KEY", nullptr);
	SetEnvironmentVariableA("VIVOX_BAN_LIST", nullptr);
}
}

int main() {
	std::string error;
	const secure::Key key = test_key();
	const secure::Key wrong_key = test_key(1);
	std::uint64_t clock_ms = 1000;
	Server server([&clock_ms] { return clock_ms; });
	if (!server.start(0, key, error)) {
		std::fprintf(stderr, "server start failed: %s\n", error.c_str());
		return 1;
	}

	Client wrong;
	bool wrong_started = wrong.connect_loopback(server.port(), wrong_key, error);
	bool wrong_rejected = false;
	for (int i = 0; wrong_started && i < 2000; ++i) {
		if (!server.tick(1, error)) break;
		if (!wrong.tick(1, error)) { wrong_rejected = true; break; }
	}
	check(wrong_started && wrong_rejected && wrong.state() == Client::State::disconnected,
		"client with the wrong PSK is rejected before becoming connected");

	Client a;
	Client b;
	bool started = a.connect_loopback(server.port(), key, error) && b.connect_loopback(server.port(), key, error);
	bool connected = started && wait_connected(server, a, b, error);
	check(connected, "two clients mutually authenticate with the relay");
	if (connected) {
		Frame join{p::join, {'r', 'e', 'd'}};
		Frame reply_a, reply_b;
		bool joined = a.enqueue(join, error) && b.enqueue(join, error) &&
			wait_frame(server, a, b, a, reply_a, error) &&
			wait_frame(server, a, b, b, reply_b, error);
		check(joined && reply_a.type == p::reply && reply_b.type == p::reply &&
			reply_a.payload == std::vector<std::uint8_t>{p::join, 0} &&
			reply_b.payload == std::vector<std::uint8_t>{p::join, 0},
			"join requests and replies cross the encrypted channel");

		Frame delivered;
		bool routed = joined && a.enqueue(Frame{p::audio, {0, 0xFE, 0xFF}}, error) &&
			wait_frame(server, a, b, b, delivered, error);
		check(routed && delivered.type == p::audio_delivery && delivered.payload.size() == 11 &&
			delivered.payload[8] == 0 && delivered.payload[9] == 0xFE && delivered.payload[10] == 0xFF,
			"binary audio is encrypted, routed, authenticated, and decrypted");

		Frame reply;
		bool heartbeat = a.enqueue(Frame{p::heartbeat, {}}, error) &&
			wait_frame(server, a, b, a, reply, error) && reply.type == p::reply &&
			reply.payload == std::vector<std::uint8_t>{p::heartbeat, 0};
		clock_ms += Server::heartbeat_timeout_ms - 1;
		heartbeat = heartbeat && server.tick(0, error) && a.tick(0, error) && b.tick(0, error) &&
			a.enqueue(Frame{p::heartbeat, {}}, error) && wait_frame(server, a, b, a, reply, error) &&
			reply.payload == std::vector<std::uint8_t>{p::heartbeat, 0};
		check(heartbeat, "valid heartbeat renews the deadline before timeout");
		clock_ms += Server::heartbeat_timeout_ms - 1;
		bool invalid = heartbeat && a.enqueue(Frame{p::heartbeat, {1}}, error) &&
			wait_frame(server, a, b, a, reply, error) &&
			reply.payload == std::vector<std::uint8_t>{p::heartbeat, static_cast<std::uint8_t>(p::Status::invalid_payload)};
		bool queued_late = invalid && a.enqueue(Frame{p::heartbeat, {}}, error) && a.tick(0, error);
		++clock_ms;
		bool timed_out = queued_late && server.tick(0, error);
		for (int i = 0; timed_out && i < 1000 && a.state() != Client::State::disconnected; ++i) {
			if (!a.tick(1, error)) break;
		}
		check(timed_out && a.state() == Client::State::disconnected,
			"invalid or late heartbeats do not prevent stale connection cleanup");
		bool departure = false;
		for (int i = 0; timed_out && i < 1000; ++i) {
			if (!server.tick(1, error) || !b.tick(1, error)) break;
			if (b.pop(reply)) { departure = reply.type == p::sender_departed; break; }
		}
		check(departure && b.state() == Client::State::connected,
			"timeout notifies room peers and legacy connections remain active");
	}

	a.close();
	b.close();
	wrong.close();
	server.close();
	test_session_lifetime();
	test_authenticated_presence();
	if (failures && !error.empty()) std::fprintf(stderr, "last error: %s\n", error.c_str());
	return failures ? 1 : 0;
}
