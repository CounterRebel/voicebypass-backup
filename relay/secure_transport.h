#pragma once

#include "framing.h"
#include "ticket_store.h"
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

namespace voice_relay::secure {

using Key = std::array<std::uint8_t, 32>;
using Nonce = std::array<std::uint8_t, 32>;

constexpr std::uint8_t version = 1;
constexpr std::uint8_t client_hello = 0xF0;
constexpr std::uint8_t server_hello = 0xF1;
constexpr std::uint8_t client_auth = 0xF2;
constexpr std::uint8_t server_ready = 0xF3;
constexpr std::uint8_t encrypted_frame = 0xF4;
constexpr std::size_t tag_size = 16;
constexpr std::size_t sequence_size = 8;
constexpr std::size_t envelope_overhead = sequence_size + tag_size;

inline int hex_value(char value) {
	if (value >= '0' && value <= '9') return value - '0';
	if (value >= 'a' && value <= 'f') return value - 'a' + 10;
	if (value >= 'A' && value <= 'F') return value - 'A' + 10;
	return -1;
}

inline bool parse_key(std::string_view text, Key& key, std::string& error) {
	if (text.size() != key.size() * 2) {
		error = "VIVOX_RELAY_KEY must contain exactly 64 hexadecimal characters";
		return false;
	}
	for (std::size_t i = 0; i < key.size(); ++i) {
		int high = hex_value(text[i * 2]);
		int low = hex_value(text[i * 2 + 1]);
		if (high < 0 || low < 0) {
			error = "VIVOX_RELAY_KEY contains a non-hexadecimal character";
			return false;
		}
		key[i] = static_cast<std::uint8_t>((high << 4) | low);
	}
	return true;
}

inline std::string enrolled_key_path() {
	std::string path = TicketStore::default_path();
	return path.empty() ? path : path + ".transport-key";
}

inline bool load_key_from_environment(Key& key, std::string& error) {
	const std::string path = enrolled_key_path();
	if (!path.empty() && GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
		std::vector<std::uint8_t> bytes;
		if (!TicketStore::load(bytes, error, path)) return false;
		if (bytes.size() != key.size()) { error = "cached relay key has the wrong length"; return false; }
		std::copy(bytes.begin(), bytes.end(), key.begin());
		SecureZeroMemory(bytes.data(), bytes.size());
		return true;
	}
	char value[65]{};
	DWORD length = GetEnvironmentVariableA("VIVOX_RELAY_KEY", value, static_cast<DWORD>(sizeof(value)));
	if (length == 0) {
		error = "VIVOX_RELAY_KEY is not set";
		return false;
	}
	if (length >= sizeof(value)) {
		error = "VIVOX_RELAY_KEY is too long";
		return false;
	}
	return parse_key(std::string_view(value, length), key, error);
}

// Optional, for key rotation: a relay that still has recently-rotated-out
// clients can accept one additional key alongside VIVOX_RELAY_KEY for a grace
// period. Absent is not an error -- most deployments never set this.
inline bool load_previous_key_from_environment(Key& key, bool& present, std::string& error) {
	char value[65]{};
	DWORD length = GetEnvironmentVariableA("VIVOX_RELAY_KEY_PREVIOUS", value, static_cast<DWORD>(sizeof(value)));
	if (length == 0) { present = false; return true; }
	if (length >= sizeof(value)) {
		error = "VIVOX_RELAY_KEY_PREVIOUS is too long";
		return false;
	}
	present = true;
	return parse_key(std::string_view(value, length), key, error);
}

inline bool random_nonce(Nonce& nonce, std::string& error) {
	NTSTATUS status = BCryptGenRandom(nullptr, nonce.data(), static_cast<ULONG>(nonce.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
	if (status < 0) {
		error = "BCryptGenRandom failed: " + std::to_string(static_cast<unsigned long>(status));
		return false;
	}
	return true;
}

inline bool hmac_sha256(const Key& key, const std::vector<std::uint8_t>& data, Key& output, std::string& error) {
	BCRYPT_ALG_HANDLE algorithm = nullptr;
	BCRYPT_HASH_HANDLE hash = nullptr;
	DWORD object_length = 0;
	DWORD result_length = 0;
	std::vector<std::uint8_t> object;
	NTSTATUS status = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG);
	if (status >= 0) status = BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH,
		reinterpret_cast<PUCHAR>(&object_length), sizeof(object_length), &result_length, 0);
	if (status >= 0) {
		object.resize(object_length);
		status = BCryptCreateHash(algorithm, &hash, object.data(), object_length,
			const_cast<PUCHAR>(key.data()), static_cast<ULONG>(key.size()), 0);
	}
	if (status >= 0 && !data.empty())
		status = BCryptHashData(hash, const_cast<PUCHAR>(data.data()), static_cast<ULONG>(data.size()), 0);
	if (status >= 0) status = BCryptFinishHash(hash, output.data(), static_cast<ULONG>(output.size()), 0);
	if (hash) BCryptDestroyHash(hash);
	if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
	if (!object.empty()) SecureZeroMemory(object.data(), object.size());
	if (status < 0) {
		error = "HMAC-SHA-256 failed: " + std::to_string(static_cast<unsigned long>(status));
		return false;
	}
	return true;
}

// Public, non-secret tag identifying which relay key a client holds, so a
// relay that is mid-rotation (current + previous key both valid) can pick the
// matching key before committing to a handshake proof. Derived one-way from
// the key itself; it never reveals the key.
using KeyId = std::array<std::uint8_t, 8>;

inline bool derive_key_id(const Key& key, KeyId& id, std::string& error) {
	static const std::vector<std::uint8_t> label{'u', 't', '4', '-', 'r', 'e', 'l', 'a', 'y', '-', 'k', 'e', 'y', '-', 'i', 'd'};
	Key mac{};
	if (!hmac_sha256(key, label, mac, error)) return false;
	std::copy_n(mac.begin(), id.size(), id.begin());
	return true;
}

inline std::vector<std::uint8_t> transcript(std::string_view label, const Nonce& client_nonce, const Nonce& server_nonce) {
	std::vector<std::uint8_t> data;
	data.reserve(label.size() + 1 + client_nonce.size() + server_nonce.size());
	data.insert(data.end(), label.begin(), label.end());
	data.push_back(version);
	data.insert(data.end(), client_nonce.begin(), client_nonce.end());
	data.insert(data.end(), server_nonce.begin(), server_nonce.end());
	return data;
}

inline bool derive(const Key& key, std::string_view label, const Nonce& client_nonce,
	const Nonce& server_nonce, Key& output, std::string& error) {
	return hmac_sha256(key, transcript(label, client_nonce, server_nonce), output, error);
}

inline bool equal_constant_time(const Key& left, const std::uint8_t* right, std::size_t length) {
	if (length != left.size()) return false;
	std::uint8_t difference = 0;
	for (std::size_t i = 0; i < left.size(); ++i) difference |= left[i] ^ right[i];
	return difference == 0;
}

inline void append_sequence(std::vector<std::uint8_t>& bytes, std::uint64_t sequence) {
	for (int shift = 56; shift >= 0; shift -= 8)
		bytes.push_back(static_cast<std::uint8_t>(sequence >> shift));
}

inline std::uint64_t read_sequence(const std::uint8_t* bytes) {
	std::uint64_t value = 0;
	for (std::size_t i = 0; i < sequence_size; ++i) value = (value << 8) | bytes[i];
	return value;
}

class AesGcmCipher {
public:
	AesGcmCipher() = default;
	AesGcmCipher(const AesGcmCipher&) = delete;
	AesGcmCipher& operator=(const AesGcmCipher&) = delete;
	~AesGcmCipher() { close(); }

	bool initialize(const Key& key, const std::array<std::uint8_t, 4>& nonce_prefix, std::string& error) {
		close();
		NTSTATUS status = BCryptOpenAlgorithmProvider(&algorithm_, BCRYPT_AES_ALGORITHM, nullptr, 0);
		if (status >= 0) status = BCryptSetProperty(algorithm_, BCRYPT_CHAINING_MODE,
			reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
			static_cast<ULONG>(sizeof(BCRYPT_CHAIN_MODE_GCM)), 0);
		DWORD object_length = 0;
		DWORD result_length = 0;
		if (status >= 0) status = BCryptGetProperty(algorithm_, BCRYPT_OBJECT_LENGTH,
			reinterpret_cast<PUCHAR>(&object_length), sizeof(object_length), &result_length, 0);
		if (status >= 0) {
			key_object_.resize(object_length);
			status = BCryptGenerateSymmetricKey(algorithm_, &key_, key_object_.data(), object_length,
				const_cast<PUCHAR>(key.data()), static_cast<ULONG>(key.size()), 0);
		}
		if (status < 0) {
			error = "AES-256-GCM initialization failed: " + std::to_string(static_cast<unsigned long>(status));
			close();
			return false;
		}
		nonce_prefix_ = nonce_prefix;
		return true;
	}

	bool encrypt(std::uint64_t sequence, std::uint8_t direction, const std::vector<std::uint8_t>& plaintext,
		std::vector<std::uint8_t>& ciphertext, std::array<std::uint8_t, tag_size>& tag, std::string& error) {
		return crypt(true, sequence, direction, plaintext, ciphertext, tag, error);
	}

	bool decrypt(std::uint64_t sequence, std::uint8_t direction, const std::vector<std::uint8_t>& ciphertext,
		const std::array<std::uint8_t, tag_size>& tag, std::vector<std::uint8_t>& plaintext, std::string& error) {
		auto mutable_tag = tag;
		return crypt(false, sequence, direction, ciphertext, plaintext, mutable_tag, error);
	}

	void close() {
		if (key_) { BCryptDestroyKey(key_); key_ = nullptr; }
		if (algorithm_) { BCryptCloseAlgorithmProvider(algorithm_, 0); algorithm_ = nullptr; }
		if (!key_object_.empty()) SecureZeroMemory(key_object_.data(), key_object_.size());
		key_object_.clear();
		nonce_prefix_.fill(0);
	}

private:
	bool crypt(bool encrypting, std::uint64_t sequence, std::uint8_t direction,
		const std::vector<std::uint8_t>& input, std::vector<std::uint8_t>& output,
		std::array<std::uint8_t, tag_size>& tag, std::string& error) {
		if (!key_) { error = "AES-256-GCM key is not initialized"; return false; }
		std::array<std::uint8_t, 12> nonce{};
		std::copy(nonce_prefix_.begin(), nonce_prefix_.end(), nonce.begin());
		for (std::size_t i = 0; i < sequence_size; ++i)
			nonce[4 + i] = static_cast<std::uint8_t>(sequence >> (56 - i * 8));
		std::array<std::uint8_t, 10> aad{};
		aad[0] = version;
		aad[1] = direction;
		for (std::size_t i = 0; i < sequence_size; ++i) aad[2 + i] = nonce[4 + i];
		BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
		BCRYPT_INIT_AUTH_MODE_INFO(info);
		info.pbNonce = nonce.data();
		info.cbNonce = static_cast<ULONG>(nonce.size());
		info.pbAuthData = aad.data();
		info.cbAuthData = static_cast<ULONG>(aad.size());
		info.pbTag = tag.data();
		info.cbTag = static_cast<ULONG>(tag.size());
		output.resize(input.size());
		ULONG written = 0;
		NTSTATUS status = encrypting
			? BCryptEncrypt(key_, const_cast<PUCHAR>(input.data()), static_cast<ULONG>(input.size()), &info,
				nullptr, 0, output.data(), static_cast<ULONG>(output.size()), &written, 0)
			: BCryptDecrypt(key_, const_cast<PUCHAR>(input.data()), static_cast<ULONG>(input.size()), &info,
				nullptr, 0, output.data(), static_cast<ULONG>(output.size()), &written, 0);
		if (status < 0) {
			output.clear();
			error = encrypting ? "AES-256-GCM encryption failed" : "AES-256-GCM authentication failed";
			return false;
		}
		output.resize(written);
		return true;
	}

	BCRYPT_ALG_HANDLE algorithm_ = nullptr;
	BCRYPT_KEY_HANDLE key_ = nullptr;
	std::vector<std::uint8_t> key_object_;
	std::array<std::uint8_t, 4> nonce_prefix_{};
};

class Channel {
public:
	bool initialize(const Key& psk, const Nonce& client_nonce, const Nonce& server_nonce,
		bool client_side, std::string& error) {
		Key client_to_server{};
		Key server_to_client{};
		Key client_nonce_key{};
		Key server_nonce_key{};
		bool ok = derive(psk, "ut4-relay-c2s-key", client_nonce, server_nonce, client_to_server, error) &&
			derive(psk, "ut4-relay-s2c-key", client_nonce, server_nonce, server_to_client, error) &&
			derive(psk, "ut4-relay-c2s-nonce", client_nonce, server_nonce, client_nonce_key, error) &&
			derive(psk, "ut4-relay-s2c-nonce", client_nonce, server_nonce, server_nonce_key, error);
		std::array<std::uint8_t, 4> c2s_prefix{}, s2c_prefix{};
		std::copy_n(client_nonce_key.begin(), c2s_prefix.size(), c2s_prefix.begin());
		std::copy_n(server_nonce_key.begin(), s2c_prefix.size(), s2c_prefix.begin());
		if (ok) {
			if (client_side) {
				ok = send_.initialize(client_to_server, c2s_prefix, error) &&
					receive_.initialize(server_to_client, s2c_prefix, error);
				send_direction_ = 1; receive_direction_ = 2;
			} else {
				ok = send_.initialize(server_to_client, s2c_prefix, error) &&
					receive_.initialize(client_to_server, c2s_prefix, error);
				send_direction_ = 2; receive_direction_ = 1;
			}
		}
		SecureZeroMemory(client_to_server.data(), client_to_server.size());
		SecureZeroMemory(server_to_client.data(), server_to_client.size());
		SecureZeroMemory(client_nonce_key.data(), client_nonce_key.size());
		SecureZeroMemory(server_nonce_key.data(), server_nonce_key.size());
		send_sequence_ = 0;
		receive_sequence_ = 0;
		ready_ = ok;
		return ok;
	}

	bool seal(const Frame& frame, Frame& envelope, std::string& error) {
		if (!ready_) { error = "secure channel is not initialized"; return false; }
		if (frame.payload.size() > Routing::max_payload_length) { error = "frame exceeds payload limit"; return false; }
		if (send_sequence_ == UINT64_MAX) { error = "secure send sequence exhausted"; return false; }
		std::vector<std::uint8_t> plaintext;
		plaintext.reserve(frame.payload.size() + 1);
		plaintext.push_back(frame.type);
		plaintext.insert(plaintext.end(), frame.payload.begin(), frame.payload.end());
		std::vector<std::uint8_t> ciphertext;
		std::array<std::uint8_t, tag_size> tag{};
		if (!send_.encrypt(send_sequence_, send_direction_, plaintext, ciphertext, tag, error)) return false;
		envelope.type = encrypted_frame;
		envelope.payload.clear();
		envelope.payload.reserve(envelope_overhead + ciphertext.size());
		append_sequence(envelope.payload, send_sequence_);
		envelope.payload.insert(envelope.payload.end(), ciphertext.begin(), ciphertext.end());
		envelope.payload.insert(envelope.payload.end(), tag.begin(), tag.end());
		++send_sequence_;
		return true;
	}

	bool open(const Frame& envelope, Frame& frame, std::string& error) {
		if (!ready_) { error = "secure channel is not initialized"; return false; }
		if (envelope.type != encrypted_frame || envelope.payload.size() < envelope_overhead + 1) {
			error = "expected encrypted relay frame";
			return false;
		}
		std::uint64_t sequence = read_sequence(envelope.payload.data());
		if (sequence != receive_sequence_) {
			error = sequence < receive_sequence_ ? "replayed relay frame" : "out-of-order relay frame";
			return false;
		}
		std::size_t ciphertext_size = envelope.payload.size() - envelope_overhead;
		std::vector<std::uint8_t> ciphertext(envelope.payload.begin() + sequence_size,
			envelope.payload.begin() + sequence_size + ciphertext_size);
		std::array<std::uint8_t, tag_size> tag{};
		std::copy_n(envelope.payload.end() - tag_size, tag_size, tag.begin());
		std::vector<std::uint8_t> plaintext;
		if (!receive_.decrypt(sequence, receive_direction_, ciphertext, tag, plaintext, error)) return false;
		if (plaintext.empty() || plaintext.size() - 1 > Routing::max_payload_length) {
			error = "invalid decrypted relay frame";
			return false;
		}
		frame.type = plaintext[0];
		frame.payload.assign(plaintext.begin() + 1, plaintext.end());
		++receive_sequence_;
		return true;
	}

	bool ready() const { return ready_; }

	void close() {
		send_.close();
		receive_.close();
		send_sequence_ = 0;
		receive_sequence_ = 0;
		send_direction_ = 0;
		receive_direction_ = 0;
		ready_ = false;
	}

private:
	AesGcmCipher send_;
	AesGcmCipher receive_;
	std::uint64_t send_sequence_ = 0;
	std::uint64_t receive_sequence_ = 0;
	std::uint8_t send_direction_ = 0;
	std::uint8_t receive_direction_ = 0;
	bool ready_ = false;
};

// Pre-rotation wire format (no key id). Still emitted by clients that have
// not opted into key rotation, and still accepted by rotation-aware relays
// (see parse_client_hello) so the two can be upgraded independently without
// a synchronized cutover.
inline Frame make_client_hello(const Nonce& nonce) {
	Frame frame;
	frame.type = client_hello;
	frame.payload.reserve(1 + nonce.size());
	frame.payload.push_back(version);
	frame.payload.insert(frame.payload.end(), nonce.begin(), nonce.end());
	return frame;
}

inline Frame make_client_hello(const Nonce& nonce, const KeyId& key_id) {
	Frame frame;
	frame.type = client_hello;
	frame.payload.reserve(1 + nonce.size() + key_id.size());
	frame.payload.push_back(version);
	frame.payload.insert(frame.payload.end(), nonce.begin(), nonce.end());
	frame.payload.insert(frame.payload.end(), key_id.begin(), key_id.end());
	return frame;
}

// Accepts both the pre-rotation payload size (no key id) and the rotation-
// aware payload size (with key id), so a relay can be upgraded ahead of its
// clients -- or a client ahead of its relay -- without breaking the other
// side mid-migration. has_key_id tells the caller which format was received;
// key_id is left zero-filled when it was absent.
inline bool parse_client_hello(const Frame& frame, Nonce& nonce, KeyId& key_id, bool& has_key_id) {
	if (frame.type != client_hello || frame.payload.empty() || frame.payload[0] != version) return false;
	if (frame.payload.size() == 1 + nonce.size()) {
		std::copy(frame.payload.begin() + 1, frame.payload.end(), nonce.begin());
		key_id.fill(0);
		has_key_id = false;
		return true;
	}
	if (frame.payload.size() == 1 + nonce.size() + key_id.size()) {
		std::copy(frame.payload.begin() + 1, frame.payload.begin() + 1 + nonce.size(), nonce.begin());
		std::copy(frame.payload.begin() + 1 + nonce.size(), frame.payload.end(), key_id.begin());
		has_key_id = true;
		return true;
	}
	return false;
}

inline bool make_server_hello(const Key& psk, const Nonce& client_nonce, const Nonce& server_nonce,
	Frame& frame, std::string& error) {
	Key proof{};
	if (!derive(psk, "ut4-relay-server-proof", client_nonce, server_nonce, proof, error)) return false;
	frame.type = server_hello;
	frame.payload.clear();
	frame.payload.reserve(1 + server_nonce.size() + proof.size());
	frame.payload.push_back(version);
	frame.payload.insert(frame.payload.end(), server_nonce.begin(), server_nonce.end());
	frame.payload.insert(frame.payload.end(), proof.begin(), proof.end());
	SecureZeroMemory(proof.data(), proof.size());
	return true;
}

inline bool verify_server_hello(const Key& psk, const Nonce& client_nonce, const Frame& frame,
	Nonce& server_nonce, std::string& error) {
	if (frame.type != server_hello || frame.payload.size() != 1 + server_nonce.size() + Key{}.size() || frame.payload[0] != version) {
		error = "invalid server authentication message";
		return false;
	}
	std::copy_n(frame.payload.begin() + 1, server_nonce.size(), server_nonce.begin());
	Key expected{};
	if (!derive(psk, "ut4-relay-server-proof", client_nonce, server_nonce, expected, error)) return false;
	bool valid = equal_constant_time(expected, frame.payload.data() + 1 + server_nonce.size(), expected.size());
	SecureZeroMemory(expected.data(), expected.size());
	if (!valid) error = "relay server authentication failed";
	return valid;
}

inline bool make_client_auth(const Key& psk, const Nonce& client_nonce, const Nonce& server_nonce,
	Frame& frame, std::string& error) {
	Key proof{};
	if (!derive(psk, "ut4-relay-client-proof", client_nonce, server_nonce, proof, error)) return false;
	frame.type = client_auth;
	frame.payload.assign(proof.begin(), proof.end());
	SecureZeroMemory(proof.data(), proof.size());
	return true;
}

inline bool verify_client_auth(const Key& psk, const Nonce& client_nonce, const Nonce& server_nonce,
	const Frame& frame, std::string& error) {
	if (frame.type != client_auth || frame.payload.size() != Key{}.size()) {
		error = "invalid client authentication message";
		return false;
	}
	Key expected{};
	if (!derive(psk, "ut4-relay-client-proof", client_nonce, server_nonce, expected, error)) return false;
	bool valid = equal_constant_time(expected, frame.payload.data(), frame.payload.size());
	SecureZeroMemory(expected.data(), expected.size());
	if (!valid) error = "relay client authentication failed";
	return valid;
}

inline bool make_server_ready(const Key& psk, const Nonce& client_nonce, const Nonce& server_nonce,
	Frame& frame, std::string& error) {
	Key proof{};
	if (!derive(psk, "ut4-relay-ready-proof", client_nonce, server_nonce, proof, error)) return false;
	frame.type = server_ready;
	frame.payload.assign(proof.begin(), proof.end());
	SecureZeroMemory(proof.data(), proof.size());
	return true;
}

inline bool verify_server_ready(const Key& psk, const Nonce& client_nonce, const Nonce& server_nonce,
	const Frame& frame, std::string& error) {
	if (frame.type != server_ready || frame.payload.size() != Key{}.size()) {
		error = "invalid relay ready message";
		return false;
	}
	Key expected{};
	if (!derive(psk, "ut4-relay-ready-proof", client_nonce, server_nonce, expected, error)) return false;
	bool valid = equal_constant_time(expected, frame.payload.data(), frame.payload.size());
	SecureZeroMemory(expected.data(), expected.size());
	if (!valid) error = "relay ready authentication failed";
	return valid;
}

} // namespace voice_relay::secure
