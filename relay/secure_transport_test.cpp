#include "secure_transport.h"
#include <cstdio>
#include <string>
#include <vector>

namespace {
using namespace voice_relay;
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

secure::Nonce test_nonce(std::uint8_t offset) {
	secure::Nonce nonce{};
	for (std::size_t i = 0; i < nonce.size(); ++i) nonce[i] = static_cast<std::uint8_t>(i + offset);
	return nonce;
}
}

int main() {
	std::string error;
	secure::Key parsed{};
	check(secure::parse_key("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", parsed, error) &&
		parsed == test_key(), "64-character hexadecimal PSK parses");
	check(!secure::parse_key("abcd", parsed, error), "short PSK is rejected");
	check(!secure::parse_key("z00102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", parsed, error),
		"non-hexadecimal PSK is rejected");

	const secure::Key key = test_key();
	const secure::Key wrong_key = test_key(1);
	const secure::Nonce client_nonce = test_nonce(10);
	const secure::Nonce server_nonce = test_nonce(90);

	Frame hello;
	check(secure::make_server_hello(key, client_nonce, server_nonce, hello, error), "server proof is generated");
	secure::Nonce parsed_server_nonce{};
	check(secure::verify_server_hello(key, client_nonce, hello, parsed_server_nonce, error) &&
		parsed_server_nonce == server_nonce, "client authenticates the server proof");
	check(!secure::verify_server_hello(wrong_key, client_nonce, hello, parsed_server_nonce, error),
		"wrong PSK rejects the server proof");

	Frame auth;
	check(secure::make_client_auth(key, client_nonce, server_nonce, auth, error) &&
		secure::verify_client_auth(key, client_nonce, server_nonce, auth, error),
		"server authenticates the client proof");
	check(!secure::verify_client_auth(wrong_key, client_nonce, server_nonce, auth, error),
		"wrong PSK rejects the client proof");

	secure::Channel client;
	secure::Channel server;
	check(client.initialize(key, client_nonce, server_nonce, true, error) &&
		server.initialize(key, client_nonce, server_nonce, false, error),
		"direction-specific AES-256-GCM channels initialize");

	Frame original{0x42, {0, 1, 0xFE, 0xFF}};
	Frame envelope;
	Frame opened;
	check(client.seal(original, envelope, error) && envelope.type == secure::encrypted_frame &&
		envelope.payload != original.payload && server.open(envelope, opened, error) &&
		opened.type == original.type && opened.payload == original.payload,
		"client-to-server frame encrypts and authenticates");

	Frame reply{0x80, {1, 0}};
	Frame reply_envelope;
	check(server.seal(reply, reply_envelope, error) && client.open(reply_envelope, opened, error) &&
		opened.type == reply.type && opened.payload == reply.payload,
		"server-to-client frame uses the opposite direction key");

	secure::Channel tamper_client;
	secure::Channel tamper_server;
	check(tamper_client.initialize(key, client_nonce, server_nonce, true, error) &&
		tamper_server.initialize(key, client_nonce, server_nonce, false, error),
		"fresh channels initialize for tamper test");
	Frame tampered;
	bool sealed = tamper_client.seal(original, tampered, error);
	if (sealed) tampered.payload[secure::sequence_size] ^= 0x01;
	check(sealed && !tamper_server.open(tampered, opened, error) &&
		error == "AES-256-GCM authentication failed", "ciphertext tampering is rejected");

	secure::Channel replay_client;
	secure::Channel replay_server;
	check(replay_client.initialize(key, client_nonce, server_nonce, true, error) &&
		replay_server.initialize(key, client_nonce, server_nonce, false, error),
		"fresh channels initialize for replay test");
	Frame replay;
	bool first = replay_client.seal(original, replay, error) && replay_server.open(replay, opened, error);
	check(first && !replay_server.open(replay, opened, error) && error == "replayed relay frame",
		"replayed sequence number is rejected");

	secure::Channel wrong_direction;
	check(wrong_direction.initialize(key, client_nonce, server_nonce, true, error),
		"same-side channel initializes for direction test");
	Frame direction_frame;
	bool direction_sealed = replay_client.seal(original, direction_frame, error);
	check(direction_sealed && !wrong_direction.open(direction_frame, opened, error),
		"a frame cannot be opened with the opposite direction key");

	// Regression coverage for the relay key-rotation handshake staying
	// compatible both ways: a rotation-unaware peer (old client talking to a
	// rotation-aware relay, or vice versa during a staged rollout) must keep
	// working, so parse_client_hello has to accept both payload shapes.
	secure::KeyId key_id{};
	check(secure::derive_key_id(key, key_id, error), "key id derives from a PSK");

	Frame legacy_hello = secure::make_client_hello(client_nonce);
	secure::Nonce parsed_nonce{};
	secure::KeyId parsed_key_id{};
	bool has_key_id = true;
	check(secure::parse_client_hello(legacy_hello, parsed_nonce, parsed_key_id, has_key_id) &&
		parsed_nonce == client_nonce && !has_key_id,
		"pre-rotation client_hello (no key id) is accepted and flagged as such");

	Frame rotation_hello = secure::make_client_hello(client_nonce, key_id);
	parsed_nonce = secure::Nonce{};
	parsed_key_id = secure::KeyId{};
	has_key_id = false;
	check(secure::parse_client_hello(rotation_hello, parsed_nonce, parsed_key_id, has_key_id) &&
		parsed_nonce == client_nonce && has_key_id && parsed_key_id == key_id,
		"rotation-aware client_hello (with key id) round-trips its key id");

	return failures ? 1 : 0;
}
