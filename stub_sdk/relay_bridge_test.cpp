// Isolated relay-to-SDK bridge test with real loopback sockets.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "..\relay\server.h"
#include "..\relay\session.h"
#include "relay_bridge.h"
#include <cstdio>
#include <cstring>
#include <string>

namespace {
int failures = 0;
void check(bool value, const char* text) {
	std::printf("%s: %s\n", value ? "PASS" : "FAIL", text);
	if (!value) ++failures;
}
template <typename T>
T resolve(HMODULE library, const char* name) {
	FARPROC address = GetProcAddress(library, name);
	return reinterpret_cast<T>(address);
}
}

int main(int argc, char** argv) {
	if (argc != 2) { std::fprintf(stderr, "Usage: relay_bridge_test <vivoxsdk_x64.dll>\n"); return 2; }
	const char* testKey = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
	if (!SetEnvironmentVariableA("VIVOX_RELAY_KEY", testKey)) {
		std::fprintf(stderr, "SetEnvironmentVariable failed: %lu\n", GetLastError());
		return 1;
	}
	std::wstring path;
	int chars = MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, nullptr, 0);
	if (chars <= 0) return 2;
	path.resize(static_cast<std::size_t>(chars));
	MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, &path[0], chars);
	HMODULE library = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!library) { std::fprintf(stderr, "LoadLibrary failed: %lu\n", GetLastError()); return 1; }

	using Config = int (*)(void*, unsigned int);
	using Initialize = int (*)(const void*, std::size_t);
	using Connect = int (*)(unsigned short);
	using Join = int (*)(const char*);
	using Leave = int (*)();
	using Send = int (*)(const unsigned char*, unsigned int);
	using Tick = int (*)(long);
	using Error = const char* (*)();
	using ErrorString = const char* (*)(unsigned int);
	using State = int (*)();
	using Close = void (*)();
	using GetMessage = int (*)(void**);
	using Destroy = void (*)(void*);
	using Create = void (*)(void**);
	using Issue = int (*)(void*, int*);
	using Uninitialize = int (*)();
	using PopMedia = int (*)(unsigned int*, std::uint64_t*, unsigned char*, unsigned int*);
	using Generation = std::uint64_t (*)();
	using AttachRequest = int (*)(void*);
	using Duplicate = char* (*)(const char*);
	using AttachedCount = int (*)();
	auto getConfig = resolve<Config>(library, "vx_get_default_config3");
	auto initialize = resolve<Initialize>(library, "vx_initialize3");
	auto connectRelay = resolve<Connect>(library, "vx_stub_relay_connect");
	auto joinRelay = resolve<Join>(library, "vx_stub_relay_join");
	auto leaveRelay = resolve<Leave>(library, "vx_stub_relay_leave");
	auto sendRelay = resolve<Send>(library, "vx_stub_relay_send_audio");
	auto tickRelay = resolve<Tick>(library, "vx_stub_relay_tick");
	auto relayError = resolve<Error>(library, "vx_stub_relay_error");
	auto errorString = resolve<ErrorString>(library, "vx_get_error_string");
	auto relayState = resolve<State>(library, "vx_stub_relay_state");
	auto relayClose = resolve<Close>(library, "vx_stub_relay_close");
	auto getMessage = resolve<GetMessage>(library, "vx_get_message");
	auto destroy = resolve<Destroy>(library, "vx_destroy_message");
	auto createConnector = resolve<Create>(library, "vx_req_connector_create_create");
	auto issue = resolve<Issue>(library, "vx_issue_request3");
	auto uninitialize = resolve<Uninitialize>(library, "vx_uninitialize");
	auto popMedia = resolve<PopMedia>(library, "vx_stub_relay_pop_media");
	auto generation = resolve<Generation>(library, "vx_stub_relay_media_generation");
	auto attachRequest = resolve<AttachRequest>(library, "vx_stub_relay_attach_request");
	auto createSessionGroup = resolve<Create>(library, "vx_req_sessiongroup_create_create");
	auto createRemoveSession = resolve<Create>(library, "vx_req_sessiongroup_remove_session_create");
	auto duplicate = resolve<Duplicate>(library, "vx_strdup");
	auto attachedCleanCount = resolve<AttachedCount>(library, "vx_stub_attached_clean_count");
	if (!getConfig || !initialize || !connectRelay || !joinRelay || !leaveRelay || !sendRelay ||
		!tickRelay || !relayError || !errorString || !relayState || !relayClose || !getMessage || !destroy ||
		!createConnector || !issue || !uninitialize || !popMedia || !generation ||
		!attachRequest || !createSessionGroup || !createRemoveSession || !duplicate || !attachedCleanCount) {
		FreeLibrary(library); return 1;
	}

	std::string error;
	stub_sdk::RelayBridge bounded;
	bool boundedOk = true;
	for (std::size_t i = 0; i < stub_sdk::RelayBridge::max_media_events; ++i) {
		voice_relay::SessionEvent event;
		event.kind = voice_relay::SessionEvent::Kind::audio;
		event.sender = 1;
		event.audio = {static_cast<std::uint8_t>(i)};
		if (!bounded.queue_media(std::move(event), error)) boundedOk = false;
	}
	voice_relay::SessionEvent overflow;
	overflow.kind = voice_relay::SessionEvent::Kind::audio;
	overflow.sender = 1;
	overflow.audio = {1};
	auto beforeOverflow = bounded.media_generation();
	bool rejectedOverflow = !bounded.queue_media(std::move(overflow), error) && error == "relay media queue overflow; session closed" &&
		bounded.media_generation() == beforeOverflow + 1;
	unsigned int boundedKind = 77, boundedSize = 1;
	std::uint64_t boundedSender = 88;
	unsigned char boundedData = 99;
	boundedOk = boundedOk && rejectedOverflow && bounded.pop_media(&boundedKind, &boundedSender, &boundedData, &boundedSize, error) == 1 &&
		boundedKind == 77 && boundedSender == 88 && boundedSize == 1 && boundedData == 99;
	check(boundedOk, "media queue overflow closes session and clears stale events");
	voice_relay::SessionEvent invalid;
	invalid.kind = voice_relay::SessionEvent::Kind::sender_departed;
	invalid.sender = 1;
	invalid.audio = {7};
	auto beforeInvalid = bounded.media_generation();
	check(!bounded.queue_media(std::move(invalid), error) && error == "invalid relay media event; session closed" &&
		bounded.media_generation() == beforeInvalid + 1, "malformed media event is explicitly rejected");
	voice_relay::Server server;
	check(server.start(0, error), "relay server starts with ephemeral port");

	unsigned char config[0x218]{};
	check(getConfig(config, sizeof(config)) == 0, "bridge obtains valid configuration");
	bool initialized = initialize(config, sizeof(config)) == 0;
	check(initialized, "bridge SDK initializes");
	bool connected = initialized && connectRelay(server.port()) == 0;
	bool connectedState = false;
	for (int i = 0; connected && i < 1000; ++i) {
		if (!server.tick(1, error)) { connected = false; break; }
		if (tickRelay(1) == 0 && relayState() == static_cast<int>(voice_relay::Client::State::connected)) {
			connectedState = true; break;
		}
	}
	check(connected && connectedState, "bridge connects to loopback relay");
	auto beforeBadTick = generation();
	check(connectedState && tickRelay(-1) == -1 && generation() == beforeBadTick &&
		relayState() == static_cast<int>(voice_relay::Client::State::connected),
		"invalid tick does not reset connected media state");

	voice_relay::Session receiver;
	bool receiverConnected = connectedState && receiver.connect_loopback(server.port(), error);
	for (int i = 0; receiverConnected && i < 1000 && receiver.connection_state() != voice_relay::Client::State::connected; ++i)
		receiverConnected = server.tick(1, error) && receiver.tick(1, error);
	check(receiverConnected && receiver.connection_state() == voice_relay::Client::State::connected,
		"external receiver connects");

	auto beforeJoin = generation();
	bool joined = receiverConnected && joinRelay("bridge") == 0 && receiver.join("bridge", error);
	voice_relay::SessionEvent receiverEvent;
	bool bridgeJoin = false;
	for (int i = 0; joined && i < 1000; ++i) {
		if (!server.tick(1, error) || tickRelay(1) != 0 || !receiver.tick(1, error)) { joined = false; break; }
		void* response = nullptr;
		if (getMessage(&response) == 0 && response) {
			std::uint32_t kind = 0, subtype = 0, status = 1, code = 1;
			std::memcpy(&kind, static_cast<unsigned char*>(response), sizeof(kind));
			std::memcpy(&subtype, static_cast<unsigned char*>(response) + 0x18, sizeof(subtype));
			std::memcpy(&status, static_cast<unsigned char*>(response) + 0x1C, sizeof(status));
			std::memcpy(&code, static_cast<unsigned char*>(response) + 0x20, sizeof(code));
			bridgeJoin = kind == 2 && subtype == 6 && status == 0 && code == 0;
			// Pin the documented crash risk: this synthetic success response has
			// no originating request, so +0x30 (request pointer) and +0x40
			// (channel string) are null (calloc). vivox-abi-findings.txt notes
			// the traced plugin's session-group-create success handler
			// (RVA 0x17BA0 -> 0x18B90) dereferences both unconditionally, so a
			// real plugin dispatching this response would null-pointer-crash.
			// This assertion exists so the gap cannot silently regress or be
			// forgotten before vx_stub_relay_tick is ever driven near a real
			// plugin; it is not proof the current behavior is acceptable there.
			if (bridgeJoin) {
				void* requestField = nullptr, * stringField = nullptr;
				std::memcpy(&requestField, static_cast<unsigned char*>(response) + 0x30, sizeof(requestField));
				std::memcpy(&stringField, static_cast<unsigned char*>(response) + 0x40, sizeof(stringField));
				check(requestField == nullptr && stringField == nullptr,
					"known gap: synthetic join success still lacks +0x30/+0x40 payload (unsafe for real plugin dispatch)");
			}
			destroy(response);
		}
		auto result = receiver.next_event(receiverEvent, error);
		if (result == voice_relay::Session::EventResult::event && receiverEvent.status == voice_relay::protocol::Status::ok)
			break;
		if (result == voice_relay::Session::EventResult::error) { joined = false; break; }
	}
	check(joined && bridgeJoin, "bridge join and external receiver receive success");
	check(generation() == beforeJoin + 1, "successful join advances media generation");

	auto beforeFailedJoin = generation();
	bool rejectedJoin = joined && bridgeJoin && joinRelay("bad channel") == 0;
	bool gotFailedJoin = false;
	for (int i = 0; rejectedJoin && i < 1000 && !gotFailedJoin; ++i) {
		if (!server.tick(1, error) || tickRelay(1) != 0 || !receiver.tick(1, error)) { rejectedJoin = false; break; }
		void* response = nullptr;
		if (getMessage(&response) == 0 && response) {
			std::uint32_t kind = 0, subtype = 0, status = 0, code = 0;
			auto* bytes = static_cast<unsigned char*>(response);
			std::memcpy(&kind, bytes, sizeof(kind)); std::memcpy(&subtype, bytes + 0x18, sizeof(subtype));
			std::memcpy(&status, bytes + 0x1C, sizeof(status)); std::memcpy(&code, bytes + 0x20, sizeof(code));
			gotFailedJoin = kind == 2 && subtype == 6 && status == 2 && code == 0x7FFF0102 &&
				std::strcmp(errorString(code), "Loopback relay rejected the command (isolated stub)") == 0;
			destroy(response);
			if (!gotFailedJoin) { rejectedJoin = false; break; }
		}
	}
	check(rejectedJoin && gotFailedJoin && generation() == beforeFailedJoin,
		"rejected join sets both failure fields and preserves media generation");

	void* request = nullptr;
	createConnector(&request);
	int pendingCount = -1;
	bool issued = request && issue(request, &pendingCount) == 0;
	void* issuedResponse = nullptr;
	bool countOk = issued && pendingCount == 1 && getMessage(&issuedResponse) == 0 && issuedResponse;
	if (issuedResponse) destroy(issuedResponse); else if (!issued && request) destroy(request);
	check(countOk, "bridge-generated response does not decrement submitted request count");

	const unsigned char payload[] = {0, 0xFE, 0xFF};
	check(sendRelay(payload, static_cast<unsigned int>(voice_relay::protocol::max_audio_length + 1)) == -1 &&
		std::strcmp(relayError(), "relay audio is null, empty, or too large") == 0,
		"oversized audio rejected before copying input");
	bool sent = joined && sendRelay(payload, sizeof(payload)) == 0;
	voice_relay::SessionEvent audio;
	bool gotAudio = false;
	for (int i = 0; sent && i < 1000; ++i) {
		if (!server.tick(1, error) || tickRelay(1) != 0 || !receiver.tick(1, error)) { sent = false; break; }
		auto result = receiver.next_event(audio, error);
		if (result == voice_relay::Session::EventResult::event) {
			gotAudio = audio.kind == voice_relay::SessionEvent::Kind::audio &&
				audio.audio == std::vector<std::uint8_t>{0, 0xFE, 0xFF};
			break;
		}
		if (result == voice_relay::Session::EventResult::error) { sent = false; break; }
	}
	check(gotAudio, "bridge opaque audio reaches external loopback receiver");

	auto beforeMedia = generation();
	bool reverseSent = gotAudio && receiver.send_audio({1, 2, 3}, error) && receiver.send_audio({4, 0, 5, 6}, error) && receiver.leave(error);
	unsigned int kind = 77, size = 0;
	std::uint64_t sender = 88;
	unsigned char data[8]{};
	bool firstSeen = false, firstOk = false, secondOk = false, departureOk = false;
	std::uint64_t firstSender = 0;
	for (int i = 0; i < 1000 && reverseSent && !departureOk; ++i) {
		if (!server.tick(1, error) || !receiver.tick(1, error) || tickRelay(1) != 0) { reverseSent = false; break; }
		if (!firstSeen) {
			kind = 77; sender = 88; size = 0;
			int result = popMedia(&kind, &sender, nullptr, &size);
			if (result == 2) {
				firstSeen = true;
				bool queryOk = kind == 77 && sender == 88 && size == 3;
				size = sizeof(data);
				firstOk = queryOk && popMedia(&kind, &sender, data, &size) == 0 && kind == 1 &&
					sender != 0 && size == 3 && std::memcmp(data, "\x01\x02\x03", 3) == 0;
				firstSender = sender;
			} else if (result != 1) { reverseSent = false; break; }
		}
		if (firstOk && !secondOk) {
			size = sizeof(data);
			int result = popMedia(&kind, &sender, data, &size);
			if (result == 0) secondOk = kind == 1 && sender == firstSender && size == 4 &&
				data[0] == 4 && data[1] == 0 && data[2] == 5 && data[3] == 6;
			else if (result != 1) { reverseSent = false; break; }
		}
		if (secondOk) {
			size = 0;
			int result = popMedia(&kind, &sender, nullptr, &size);
			if (result == 0) departureOk = kind == 2 && sender == firstSender && size == 0;
			else if (result != 1) { reverseSent = false; break; }
		}
	}
	check(reverseSent && firstOk && secondOk && departureOk, "reverse audio bytes and departure delivered in sender order");
	check(generation() == beforeMedia, "audio and remote departure do not reset all media state");
	void* unexpected = nullptr;
	check(getMessage(&unexpected) == -1 && unexpected == nullptr, "relay media does not fabricate SDK messages");
	kind = 77; sender = 88; size = 8; data[0] = 99;
	check(popMedia(&kind, &sender, data, &size) == 1 && kind == 77 && sender == 88 && size == 8 && data[0] == 99,
		"empty media queue preserves outputs");
	check(popMedia(nullptr, &sender, data, &size) == -1 && std::strcmp(relayError(), "relay media output pointer is null") == 0,
		"invalid media outputs report an error");

	bool leaveReply = false;
	for (int i = 0; reverseSent && i < 1000 && !leaveReply; ++i) {
		auto result = receiver.next_event(receiverEvent, error);
		if (result == voice_relay::Session::EventResult::event)
			leaveReply = receiverEvent.command == voice_relay::protocol::leave && receiverEvent.status == voice_relay::protocol::Status::ok;
		else if (result == voice_relay::Session::EventResult::error || !server.tick(1, error) || !receiver.tick(1, error)) break;
	}
	bool rejoined = leaveReply && receiver.join("bridge", error);
	for (int i = 0; rejoined && i < 1000; ++i) {
		if (!server.tick(1, error) || !receiver.tick(1, error) || tickRelay(1) != 0) { rejoined = false; break; }
		auto result = receiver.next_event(receiverEvent, error);
		if (result == voice_relay::Session::EventResult::event && receiverEvent.command == voice_relay::protocol::join) {
			rejoined = receiverEvent.status == voice_relay::protocol::Status::ok; break;
		}
		if (result == voice_relay::Session::EventResult::error) { rejoined = false; break; }
	}
	check(rejoined && receiver.channel() == "bridge", "receiver rejoins before bridge departure");
	bool queuedBeforeLeave = rejoined && receiver.channel() == "bridge" && receiver.send_audio({9, 8, 7}, error);
	bool queued = false;
	for (int i = 0; queuedBeforeLeave && i < 1000 && !queued; ++i) {
		if (!server.tick(1, error) || !receiver.tick(1, error) || tickRelay(1) != 0) { queuedBeforeLeave = false; break; }
		size = 0;
		int result = popMedia(&kind, &sender, nullptr, &size);
		if (result == 2) queued = size == 3;
		else if (result != 1) { queuedBeforeLeave = false; break; }
	}
	check(queuedBeforeLeave && queued, "media remains queued after a size query");

	auto beforeLeave = generation();
	bool left = queued && leaveRelay() == 0;
	voice_relay::SessionEvent departure;
	bool gotDeparture = false;
	for (int i = 0; left && i < 1000; ++i) {
		if (!server.tick(1, error) || tickRelay(1) != 0 || !receiver.tick(1, error)) { left = false; break; }
		auto result = receiver.next_event(departure, error);
		if (result == voice_relay::Session::EventResult::event) {
			gotDeparture = departure.kind == voice_relay::SessionEvent::Kind::sender_departed;
			break;
		}
		if (result == voice_relay::Session::EventResult::error) { left = false; break; }
	}
	check(gotDeparture, "bridge leave produces relay departure");
	void* leaveResponse = nullptr;
	bool leaveAcknowledged = false;
	for (int i = 0; left && i < 1000 && !leaveAcknowledged; ++i) {
		if (!server.tick(1, error) || !receiver.tick(1, error) || tickRelay(1) != 0) break;
		if (getMessage(&leaveResponse) == 0 && leaveResponse) {
			std::uint32_t subtype = 0, status = 1, code = 1;
			std::memcpy(&subtype, static_cast<unsigned char*>(leaveResponse) + 0x18, sizeof(subtype));
			std::memcpy(&status, static_cast<unsigned char*>(leaveResponse) + 0x1C, sizeof(status));
			std::memcpy(&code, static_cast<unsigned char*>(leaveResponse) + 0x20, sizeof(code));
			leaveAcknowledged = subtype == 9 && status == 0 && code == 0;
			destroy(leaveResponse); leaveResponse = nullptr;
		}
	}
	size = sizeof(data);
	check(leaveAcknowledged && popMedia(&kind, &sender, data, &size) == 1 && generation() == beforeLeave + 1,
		"successful leave clears old media and advances generation");

	server.close();
	auto beforeDisconnect = generation();
	bool disconnected = false;
	for (int i = 0; i < 1000 && !disconnected; ++i)
		if (tickRelay(1) != 0 && relayState() == static_cast<int>(voice_relay::Client::State::disconnected)) disconnected = true;
	check(disconnected && generation() == beforeDisconnect + 1, "transport loss advances media generation");
	auto beforeClose = generation();
	relayClose();
	check(generation() == beforeClose + 1, "explicit close advances media generation");
	receiver.close();

	WSADATA socketData{};
	bool socketStarted = WSAStartup(MAKEWORD(2, 2), &socketData) == 0;
	SOCKET listener = socketStarted ? socket(AF_INET, SOCK_STREAM, IPPROTO_TCP) : INVALID_SOCKET;
	SOCKET mockPeer = INVALID_SOCKET;
	sockaddr_in address{};
	address.sin_family = AF_INET; address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int addressLength = sizeof(address);
	bool mockOk = listener != INVALID_SOCKET && bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != SOCKET_ERROR &&
		listen(listener, 1) != SOCKET_ERROR && getsockname(listener, reinterpret_cast<sockaddr*>(&address), &addressLength) != SOCKET_ERROR &&
		connectRelay(ntohs(address.sin_port)) == 0;
	if (mockOk) {
		fd_set reads; FD_ZERO(&reads); FD_SET(listener, &reads);
		timeval timeout{2, 0};
		mockOk = select(0, &reads, nullptr, nullptr, &timeout) > 0;
		if (mockOk) { mockPeer = accept(listener, nullptr, nullptr); mockOk = mockPeer != INVALID_SOCKET; }
	}
	auto sendWire = [&](const voice_relay::Frame& frame) {
		std::vector<std::uint8_t> bytes;
		if (!voice_relay::encode_wire_frame(frame, bytes)) return false;
		std::size_t offset = 0;
		while (offset < bytes.size()) {
			int sent = send(mockPeer, reinterpret_cast<const char*>(bytes.data() + offset),
				static_cast<int>(bytes.size() - offset), 0);
			if (sent <= 0) return false;
			offset += static_cast<std::size_t>(sent);
		}
		return true;
	};
	auto readWire = [&](voice_relay::Frame& frame) {
		voice_relay::FrameDecoder decoder;
		for (;;) {
			std::uint8_t byte = 0;
			if (recv(mockPeer, reinterpret_cast<char*>(&byte), 1, 0) != 1) return false;
			auto status = decoder.push(byte, frame);
			if (status == voice_relay::FrameStatus::complete) return true;
			if (status == voice_relay::FrameStatus::invalid_length) return false;
		}
	};
	voice_relay::secure::Key mockKey{};
	voice_relay::secure::Nonce mockClientNonce{}, mockServerNonce{};
	voice_relay::secure::Channel mockChannel;
	voice_relay::Frame handshake;
	for (int i = 0; mockOk && i < 1000 && relayState() == static_cast<int>(voice_relay::Client::State::connecting); ++i)
		mockOk = tickRelay(1) == 0;
	if (mockOk) {
		fd_set reads; FD_ZERO(&reads); FD_SET(mockPeer, &reads);
		timeval timeout{2, 0};
		mockOk = select(0, &reads, nullptr, nullptr, &timeout) > 0 &&
			voice_relay::secure::parse_key(testKey, mockKey, error) && readWire(handshake);
		voice_relay::secure::KeyId mockKeyId{};
		bool mockHasKeyId = false;
		if (mockOk && !voice_relay::secure::parse_client_hello(handshake, mockClientNonce, mockKeyId, mockHasKeyId)) {
			std::fprintf(stderr, "mock handshake: expected client hello, got type=%u size=%zu\n",
				static_cast<unsigned>(handshake.type), handshake.payload.size());
			mockOk = false;
		}
		mockOk = mockOk && voice_relay::secure::random_nonce(mockServerNonce, error) &&
			voice_relay::secure::make_server_hello(mockKey, mockClientNonce, mockServerNonce, handshake, error) && sendWire(handshake);
	}
	for (int i = 0; mockOk && i < 1000; ++i) {
		mockOk = tickRelay(1) == 0;
		if (!mockOk) break;
		fd_set reads; FD_ZERO(&reads); FD_SET(mockPeer, &reads);
		timeval timeout{0, 1000};
		if (select(0, &reads, nullptr, nullptr, &timeout) > 0) break;
	}
	mockOk = mockOk && readWire(handshake);
	if (mockOk && !voice_relay::secure::verify_client_auth(mockKey, mockClientNonce, mockServerNonce, handshake, error)) {
		std::fprintf(stderr, "mock handshake: expected client auth, got type=%u size=%zu error=%s\n",
			static_cast<unsigned>(handshake.type), handshake.payload.size(), error.c_str());
		mockOk = false;
	}
	mockOk = mockOk && mockChannel.initialize(mockKey, mockClientNonce, mockServerNonce, false, error) &&
		voice_relay::secure::make_server_ready(mockKey, mockClientNonce, mockServerNonce, handshake, error) && sendWire(handshake);
	for (int i = 0; mockOk && i < 1000 && relayState() != static_cast<int>(voice_relay::Client::State::connected); ++i)
		mockOk = tickRelay(1) == 0;
	mockOk = mockOk && relayState() == static_cast<int>(voice_relay::Client::State::connected);
	if (!mockOk) std::fprintf(stderr, "mock handshake completion failed: state=%d error=%s\n", relayState(), relayError());
	auto sendReply = [&](std::uint8_t command, voice_relay::protocol::Status status) {
		voice_relay::Frame frame{voice_relay::protocol::reply, {command, static_cast<std::uint8_t>(status)}};
		voice_relay::Frame envelope;
		return mockChannel.seal(frame, envelope, error) && sendWire(envelope);
	};
	auto waitResponse = [&](std::uint32_t expectedSubtype, std::uint32_t expectedStatus, std::uint32_t expectedCode) {
		for (int i = 0; i < 1000; ++i) {
			if (tickRelay(1) != 0) return false;
			void* response = nullptr;
			if (getMessage(&response) == 0 && response) {
				std::uint32_t subtype = 0, status = 0, code = 0;
				auto* bytes = static_cast<unsigned char*>(response);
				std::memcpy(&subtype, bytes + 0x18, sizeof(subtype)); std::memcpy(&status, bytes + 0x1C, sizeof(status));
				std::memcpy(&code, bytes + 0x20, sizeof(code)); destroy(response);
				return subtype == expectedSubtype && status == expectedStatus && code == expectedCode;
			}
		}
		return false;
	};
	// Attach-request correlation: a real pending sessiongroup-create request's
	// +0x30/+0x40 must be echoed into the join-success response (+0x40 is the
	// request's own +0x58 group name), rather than left null.
	void* pendingRequest = nullptr;
	if (mockOk) createSessionGroup(&pendingRequest);
	char* groupName = mockOk && pendingRequest ? duplicate("attach-request-test-group") : nullptr;
	if (mockOk && pendingRequest && groupName) {
		std::memcpy(static_cast<unsigned char*>(pendingRequest) + 0x58, &groupName, sizeof(groupName));
	}
	bool attached = mockOk && pendingRequest && groupName && attachRequest(pendingRequest) == 0;
	check(attached, "a request can be attached ahead of a relay join");
	mockOk = attached && joinRelay("mock") == 0 && sendReply(voice_relay::protocol::join, voice_relay::protocol::Status::ok);
	void* joinResponse = nullptr;
	bool correlated = false;
	for (int i = 0; mockOk && i < 1000 && !correlated; ++i) {
		if (tickRelay(1) != 0) { mockOk = false; break; }
		if (getMessage(&joinResponse) == 0 && joinResponse) { correlated = true; break; }
	}
	bool fieldsMatch = false;
	if (correlated && joinResponse) {
		auto* bytes = static_cast<unsigned char*>(joinResponse);
		std::uint32_t subtype = 0; void* attachedBack = nullptr; char* echoedName = nullptr;
		std::memcpy(&subtype, bytes + 0x18, sizeof(subtype));
		std::memcpy(&attachedBack, bytes + 0x30, sizeof(attachedBack));
		std::memcpy(&echoedName, bytes + 0x40, sizeof(echoedName));
		fieldsMatch = subtype == 6 && attachedBack == pendingRequest && echoedName && pendingRequest &&
			std::strcmp(echoedName, "attach-request-test-group") == 0;
		destroy(joinResponse);
	}
	check(correlated && fieldsMatch, "join-success response echoes the attached request and its group name");
	mockOk = mockOk && correlated && fieldsMatch;
	// Attach-request correlation for leave (subtype 9): vivox-abi-findings.txt
	// traces the plugin's dispatcher (RVA 0x17C10 -> 0x18210) following
	// response +0x30 to request +0x38 and then +0x30 unconditionally whenever
	// response +0x1C == 0 (success) -- the same unconditional-dereference
	// shape as the subtype-6 join case, just without a documented +0x40
	// payload. A successful leave response must carry a real attached request
	// pointer at +0x30, not just the join response.
	void* leavePendingRequest = nullptr;
	if (mockOk) createRemoveSession(&leavePendingRequest);
	bool leaveAttached = mockOk && leavePendingRequest && attachRequest(leavePendingRequest) == 0;
	check(leaveAttached, "a request can be attached ahead of a relay leave");
	mockOk = leaveAttached && leaveRelay() == 0 && sendReply(voice_relay::protocol::leave, voice_relay::protocol::Status::ok);
	void* leaveResponseMsg = nullptr;
	bool leaveCorrelated = false;
	for (int i = 0; mockOk && i < 1000 && !leaveCorrelated; ++i) {
		if (tickRelay(1) != 0) { mockOk = false; break; }
		if (getMessage(&leaveResponseMsg) == 0 && leaveResponseMsg) { leaveCorrelated = true; break; }
	}
	bool leaveFieldsMatch = false;
	if (leaveCorrelated && leaveResponseMsg) {
		auto* bytes = static_cast<unsigned char*>(leaveResponseMsg);
		std::uint32_t subtype = 0; void* attachedBack = nullptr;
		std::memcpy(&subtype, bytes + 0x18, sizeof(subtype));
		std::memcpy(&attachedBack, bytes + 0x30, sizeof(attachedBack));
		leaveFieldsMatch = subtype == 9 && attachedBack == leavePendingRequest;
		destroy(leaveResponseMsg);
	}
	check(leaveCorrelated && leaveFieldsMatch, "leave-success response echoes the attached request pointer");
	mockOk = mockOk && leaveCorrelated && leaveFieldsMatch;
	// Rejoin (no request attached) to restore membership for the
	// no-request-attached failure-path assertions below.
	mockOk = mockOk && joinRelay("mock") == 0 && sendReply(voice_relay::protocol::join, voice_relay::protocol::Status::ok) &&
		waitResponse(6, 0, 0);
	check(mockOk, "membership is restored before the no-request-attached leave checks");
	auto beforeFailedLeave = generation();
	bool failedLeave = mockOk && leaveRelay() == 0 && sendReply(voice_relay::protocol::leave, voice_relay::protocol::Status::invalid_payload) &&
		waitResponse(9, 5, 0x7FFF0105) && generation() == beforeFailedLeave;
	check(failedLeave, "failed leave has nonzero error and preserves membership generation");
	bool audioRejected = failedLeave && sendRelay(payload, sizeof(payload)) == 0 &&
		sendReply(voice_relay::protocol::audio, voice_relay::protocol::Status::invalid_payload);
	bool gotAudioError = false;
	for (int i = 0; audioRejected && i < 1000 && !gotAudioError; ++i) {
		int result = tickRelay(1);
		if (result != 0) gotAudioError = result == -1 && std::strcmp(relayError(), "relay rejected audio with status 5") == 0;
	}
	void* noAudioResponse = nullptr;
	check(audioRejected && gotAudioError && generation() == beforeFailedLeave && getMessage(&noAudioResponse) == -1 && !noAudioResponse,
		"asynchronous audio rejection is reported without fabricating a response");
	auto beforeMembershipLoss = generation();
	bool lossSent = audioRejected && gotAudioError && sendReply(voice_relay::protocol::audio, voice_relay::protocol::Status::not_joined);
	bool lossReported = false;
	for (int i = 0; lossSent && i < 1000 && !lossReported; ++i) {
		int result = tickRelay(1);
		if (result != 0) lossReported = result == -1 && std::strcmp(relayError(), "relay rejected audio with status 4") == 0;
	}
	check(lossSent && lossReported && generation() == beforeMembershipLoss + 1,
		"audio not-joined rejection reports error and resets media generation");
	// Leak-safety: a request attached but never consumed by a tick reply
	// (e.g. the caller closes the relay or shuts down the SDK before a
	// join/leave reply arrives) must still be freed, not leaked. Both cleanup
	// sites (vx_stub_relay_close and vx_uninitialize) were added alongside
	// vx_stub_relay_attach_request; this proves each path actually runs by
	// observing vx_stub_attached_clean_count(), the same counter used for
	// response-attached request cleanup.
	int attachedBeforeClose = attachedCleanCount();
	void* orphanedCloseRequest = nullptr;
	if (initialized) createRemoveSession(&orphanedCloseRequest);
	bool orphanedCloseAttached = initialized && orphanedCloseRequest && attachRequest(orphanedCloseRequest) == 0;
	check(orphanedCloseAttached, "an orphaned request can be attached before relay close");
	relayClose();
	if (mockPeer != INVALID_SOCKET && closesocket(mockPeer) == SOCKET_ERROR) check(false, "mock peer closes");
	if (listener != INVALID_SOCKET && closesocket(listener) == SOCKET_ERROR) check(false, "mock listener closes");
	if (socketStarted && WSACleanup() == SOCKET_ERROR) check(false, "mock socket cleanup");
	check(orphanedCloseAttached && attachedCleanCount() == attachedBeforeClose + 1,
		"vx_stub_relay_close frees a request attached but never consumed by a tick reply");
	int attachedBeforeUninit = attachedCleanCount();
	void* orphanedUninitRequest = nullptr;
	if (initialized) createRemoveSession(&orphanedUninitRequest);
	bool orphanedUninitAttached = initialized && orphanedUninitRequest && attachRequest(orphanedUninitRequest) == 0;
	check(orphanedUninitAttached, "an orphaned request can be attached before SDK uninitialize");
	if (initialized) check(uninitialize() == 0, "stub SDK shuts down");
	check(orphanedUninitAttached && attachedCleanCount() == attachedBeforeUninit + 1,
		"vx_uninitialize frees a request attached but never consumed by a tick reply");
	if (failures) {
		if (!error.empty()) std::fprintf(stderr, "last server or receiver error: %s\n", error.c_str());
		const char* bridgeError = relayError();
		if (bridgeError && *bridgeError) std::fprintf(stderr, "last bridge error: %s\n", bridgeError);
	}
	FreeLibrary(library);
	return failures ? 1 : 0;
}
