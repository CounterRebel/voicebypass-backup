// Real (non-test-only) audio bridge: hosts WASAPI capture/render plus Opus
// encode/decode and a loopback relay session on a dedicated worker thread.
// Unlike relay_bridge.h (consumed only by this project's own cross-DLL
// pipeline tests via the vx_stub_relay_* test exports), this header is meant
// to be driven directly from the production issue()/request-handling path so
// a live UT4 session actually moves audio. It never touches Vivox and never
// blocks its caller: start() only launches a worker thread and returns, and
// any setup failure (missing hardware, relay_server.exe not running, a
// rejected channel join) simply leaves the bridge inactive -- it cannot
// surface as a failure of the SDK response the caller is busy building.
#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "..\audio\wasapi_stream.h"
#include "..\audio\capture.h"
#include "..\audio\receiver.h"
#include "..\relay\persistent_session.h"
#include "..\relay\session_credentials.h"
#include "..\relay\ticket_store.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace stub_sdk {

class AudioBridge {
public:
	AudioBridge() = default;
	~AudioBridge() { stop(); }
	AudioBridge(const AudioBridge&) = delete;
	AudioBridge& operator=(const AudioBridge&) = delete;

	// Optional diagnostic hook: left null by default (e.g. for the standalone
	// audio_bridge_test.cpp smoke test, which has no logger to attach). A
	// production caller (vivoxsdk_x64.cpp) can set this once to its own trace
	// sink so setup failures -- which this class deliberately swallows rather
	// than surface to the SDK response -- are still observable.
	static inline void (*log_hook)(const char*) = nullptr;
	static inline std::string (*room_hook)() = nullptr;
	static inline void (*activity_hook)(bool speaking, double energy) = nullptr;
	static inline void (*identity_hook)(char* name, std::size_t capacity, std::uint8_t* color) = nullptr;
	// Resolves the local player's native UT4 account id (the same id format
	// UT4's own GameMuteList stores -- see participant_mute_hook below), so it
	// can be stamped on every outgoing wire packet alongside the display name.
	static inline void (*id_hook)(char* id, std::size_t capacity) = nullptr;
	static inline bool (*participant_mute_hook)(const char* name, const char* id) = nullptr;
	static inline void (*remote_activity_hook)(std::uint64_t sender, bool speaking, double energy,
		std::uint8_t color, const char* name) = nullptr;

	// Launches the worker thread and returns immediately; does not wait for
	// hardware/relay setup to finish. Safe to call even if a previous bridge
	// is still running (that one is stopped first) or if STUB_REAL_AUDIO-
	// gated callers invoke it speculatively; it does nothing dangerous on
	// failure, it just leaves active() false.
	void start(const std::string& channel, std::uint16_t port) {
		start(channel, "127.0.0.1", port);
	}

	void start(const std::string& channel, const std::string& host, std::uint16_t port) {
		stop();
		if (channel.empty() || host.empty() || port == 0 || !credentials_enabled()) return;
		channel_ = channel;
		tracking_room_ = false;
		audio_enabled_.store(true);
		host_ = host;
		port_ = port;
		running_.store(true);
		started_.store(false);
		thread_ = std::thread([this] { run(); });
	}

	void start_tracking(const std::string& host, std::uint16_t port) {
		stop();
		if (host.empty() || port == 0 || !room_hook) {
			if (log_hook) log_hook("audio-bridge: FAILED: match-room tracking configuration invalid");
			return;
		}
		if (!credentials_enabled()) return;
		channel_.clear();
		tracking_room_ = true;
		// Tracking mode follows the live match room directly. Spectators do not
		// always receive Vivox's session-add callback, so waiting for that event
		// would leave their microphone permanently disabled.
		audio_enabled_.store(true);
		host_ = host;
		port_ = port;
		running_.store(true);
		started_.store(false);
		thread_ = std::thread([this] { run(); });
	}

	// Joinable from any thread except the worker thread itself; blocks only
	// for the bounded time it takes the worker loop to notice running_ is
	// false (its wait timeout is 20 ms) plus device/socket teardown.
	void stop() {
		running_.store(false);
		if (thread_.joinable()) thread_.join();
		started_.store(false);
	}

	// True once capture, render, encoder and the relay join have all
	// succeeded and the pump loop is running; false before that point, after
	// a setup failure, or after stop().
	bool active() const { return started_.load() && running_.load(); }
	bool relay_connected() const { return relay_connected_.load() && running_.load(); }
	void set_audio_enabled(bool enabled) { audio_enabled_.store(enabled); }

	// Push-to-talk / mute gate: when true, captured audio is still drained
	// from WASAPI (so the capture buffer never backs up) but is not encoded
	// or sent to the relay. Safe to call from any thread at any time,
	// including while the bridge is inactive (the value just takes effect
	// once/if the pump loop is running). Does not reset on stop()/start(),
	// mirroring the real plugin's own cached mute state, which likewise
	// persists independently of session lifecycle (vivox-abi-findings.txt:
	// the plugin only issues a subtype-61 request when the requested mute
	// state differs from its last-sent one, so this flag should not be
	// clobbered by a session transition it never asked to be told about).
	void set_muted(bool muted) { muted_.store(muted); }
	bool muted() const { return muted_.load(); }

	// UT4's own "mute this player" UI (right-click a name in the scoreboard)
	// issues vx_req_session_set_participant_mute_for_me_create (subtype 27)
	// with a plugin-owned participant identifier string and a mute bool; this
	// side channel never sees that string in the same form it arrives on the
	// wire (remote packets carry the sender's plain display name, not a Vivox
	// URI), so both sides are normalized to a lowercased alphanumeric-only key
	// and matched by substring containment, which tolerates whatever wrapping
	// ("sip:", "@domain", surrounding dots, etc.) the real URI format turns
	// out to use. Safe to call from any thread at any time.
	void set_participant_muted(const std::string& participantKey, bool muted) {
		std::string normalized = normalizeKey(participantKey);
		if (normalized.empty()) return;
		std::lock_guard<std::mutex> guard(participant_mutex_);
		auto it = std::find(muted_participants_.begin(), muted_participants_.end(), normalized);
		if (muted) {
			if (it == muted_participants_.end()) muted_participants_.push_back(normalized);
		} else if (it != muted_participants_.end()) {
			muted_participants_.erase(it);
		}
		if (log_hook) {
			std::string msg = "audio-bridge: participant-mute key=" + normalized + " muted=" + std::to_string(muted ? 1 : 0);
			log_hook(msg.c_str());
		}
	}

	// remoteId, when non-empty, is the sending client's own native UT4
	// account id (see fillWireIdentity/resolveLocalPlayerId): UT4's native
	// "mute this player" UI (right-click scoreboard entry) calls
	// GameMutePlayer() with that same account id, not a display name, so
	// matching by id is authoritative whenever both sides have one. The
	// legacy name-substring match below remains as a fallback for senders
	// whose id has not resolved yet (e.g. very early in a match, before
	// UnrealTournament.log has logged their stats id).
	bool is_participant_muted(const std::string& remoteName, const std::string& remoteId = std::string()) const {
		if (participant_mute_hook && participant_mute_hook(remoteName.c_str(), remoteId.c_str())) return true;
		std::string normalized = normalizeKey(remoteName);
		if (normalized.empty()) return false;
		std::lock_guard<std::mutex> guard(participant_mutex_);
		for (const auto& key : muted_participants_) {
			if (key.find(normalized) != std::string::npos || normalized.find(key) != std::string::npos) return true;
		}
		return false;
	}

	// Diagnostic only: the most recent setup/pump failure reason, if any.
	// Safe to read from another thread only after active() is false (i.e.
	// after the worker thread has stopped writing to it).
	std::string last_error() const { return last_error_; }

private:
	static bool credentials_enabled() {
		const auto mode = voice_relay::SessionCredentials::mode();
		if (mode == voice_relay::SessionCredentials::Mode::disabled) {
			if (log_hook) log_hook("audio-bridge: launcher disabled Convergence voice for this game session");
			return false;
		}
		if (mode == voice_relay::SessionCredentials::Mode::invalid) {
			if (log_hook) log_hook("audio-bridge: invalid launcher voice mode; failing closed");
			return false;
		}
		return true;
	}

	void fail(const std::string& message) {
		last_error_ = message;
		running_.store(false);
		if (log_hook) log_hook(("audio-bridge: FAILED: " + message).c_str());
	}

	void run() {
		std::string error;
		voice_relay::PersistentSession relay;
		voice_relay::Session& session = relay.session();
		std::vector<voice_relay::SessionEvent> events;
		HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		const bool comInitialized = SUCCEEDED(comResult);
		struct ComGuard {
			bool owned;
			~ComGuard() { if (owned) CoUninitialize(); }
		} comGuard{comInitialized};
		if (!comInitialized && log_hook) log_hook("audio-bridge: COM initialization failed; relay remains available");
		const bool isolated_session = voice_relay::SessionCredentials::mode() ==
			voice_relay::SessionCredentials::Mode::session;
		std::uint64_t nextTicketAttempt = 0;
		std::uint64_t nextTicketReload = 0;
		std::uint64_t nextAudioAttempt = 0;
		// Diagnostic-only counters for the pump loop below: this path was
		// previously completely unobserved (no logging at all), so a bridge
		// that joins successfully but never actually moves audio (silent
		// capture, encode failure, or send failure) looked identical to one
		// working correctly. Logged sparingly (periodic + first-occurrence)
		// to avoid flooding the trace file from a tight 20ms poll loop.
		std::uint64_t captureEvents = 0;
		std::uint64_t samplesCaptured = 0;
		std::uint64_t packetsSent = 0;
		bool loggedFirstPacket = false;
		bool speaking = false;
		unsigned int quietCaptureEvents = 0;
		constexpr double speakingThreshold = 0.015;
		constexpr unsigned int silenceDebounceEvents = 25;
		// Mirrors the capture/send counters above but for the receive side,
		// which previously had zero logging: a bridge that joins and sends
		// fine but never plays back incoming audio (no one else talking,
		// a decode failure, or a render-write failure) was indistinguishable
		// from one working correctly.
		std::uint64_t renderTicks = 0;
		std::uint64_t framesRendered = 0;
		std::uint64_t eventsHandled = 0;
		bool loggedFirstEvent = false;
		bool loggedFirstRenderFrame = false;
		for (;;) {
			if (!running_.load()) break;
			const auto now = GetTickCount64();
			if (relay.state() == voice_relay::PersistentSession::State::disconnected) {
				if (now < nextTicketAttempt) { Sleep(50); continue; }
				std::vector<std::uint8_t> ticket;
				voice_relay::secure::Key transport_key{};
				const bool loaded = isolated_session
					? voice_relay::SessionCredentials::load(ticket, transport_key, error)
					: voice_relay::TicketStore::load(ticket, error);
				const bool started = loaded && (isolated_session
					? relay.start(host_, port_, ticket, transport_key, now, error)
					: relay.start(host_, port_, ticket, now, error));
				if (!started) {
					if (log_hook) log_hook(("relay: ticket setup failed: " + error).c_str());
					nextTicketAttempt = now + 5000;
				}
				if (!ticket.empty()) SecureZeroMemory(ticket.data(), ticket.size());
				SecureZeroMemory(transport_key.data(), transport_key.size());
				if (!started) continue;
			}
			if (!isolated_session && relay.state() == voice_relay::PersistentSession::State::backoff && now >= nextTicketReload) {
				std::vector<std::uint8_t> ticket;
				if (!voice_relay::TicketStore::load(ticket, error) || !relay.update_ticket(ticket, error)) {
					if (log_hook) log_hook(("relay: ticket reload failed: " + error).c_str());
				}
				if (!ticket.empty()) SecureZeroMemory(ticket.data(), ticket.size());
				nextTicketReload = now + 5000;
			}
			const std::string desired = audio_enabled_.load() ? (tracking_room_ ? room_hook() : channel_) : std::string();
			if (!relay.set_room(desired, error)) {
				if (log_hook) log_hook(("relay: invalid match room: " + error).c_str());
				Sleep(100);
				continue;
			}
			if (!relay.tick(now, 20, events, error) && log_hook) log_hook(("relay: " + error).c_str());
			for (const auto& event : events) {
				if (event.kind == voice_relay::SessionEvent::Kind::reply && event.command == voice_relay::protocol::auth_ticket && log_hook)
					log_hook("relay: server does not support account authentication; presence unavailable");
			}
			relay_connected_.store(relay.account_authenticated());
			if (!relay.in_desired_room() || !comInitialized || now < nextAudioAttempt) { Sleep(20); continue; }
			const std::string activeRoom = relay.channel();
			voice_audio::WasapiCapture capture;
			voice_audio::WasapiRender render;
			voice_audio::Encoder encoder;
			voice_audio::CaptureAccumulator accumulator;
			voice_audio::Receiver receiver;
			if (!capture.initialize(error) || !capture.start(error) || !render.initialize(error) ||
				!render.start(error) || !encoder.initialize(error)) {
				if (log_hook) log_hook(("audio-bridge: device setup failed: " + error).c_str());
				nextAudioAttempt = now + 5000;
				continue;
			}
			HANDLE handles[2] = { capture.eventHandle(), render.eventHandle() };
			std::uint8_t publishedColor = 0xFF;
			bool colorPublished = false;
			std::string publishedName;
			auto publishIdentityIfChanged = [&]() {
				char displayName[64] = "Player";
				std::uint8_t color = 0xFF;
				if (identity_hook) identity_hook(displayName, sizeof(displayName), &color);
				std::string name(displayName, strnlen_s(displayName, sizeof(displayName)));
				if (name.empty()) name = "Player";
				if (name != publishedName) {
					std::string nameError;
					if (session.update_name(name, nameError)) {
						publishedName = name;
						if (log_hook) log_hook(("audio-bridge: published player name=" + name).c_str());
					} else if (log_hook) {
						log_hook(("audio-bridge: player-name update failed: " + nameError).c_str());
					}
				}
				if (colorPublished && color == publishedColor) return;
				std::string colorError;
				if (session.update_color(color, colorError)) {
					publishedColor = color;
					colorPublished = true;
					if (log_hook) {
						std::string msg = "audio-bridge: published team color=" + std::to_string(color);
						log_hook(msg.c_str());
					}
				} else if (log_hook) {
					log_hook(("audio-bridge: team-color update failed: " + colorError).c_str());
				}
			};
			publishIdentityIfChanged();
			started_.store(true);
			if (log_hook) log_hook(("audio-bridge: started channel=" + activeRoom).c_str());

		while (running_.load()) {
			if (!audio_enabled_.load() || (tracking_room_ && room_hook() != activeRoom)) {
				if (log_hook) log_hook("audio-bridge: match changed, leaving audio room");
				break;
			}
			publishIdentityIfChanged();
			// Previously this branched exclusively on which handle
			// WaitForMultipleObjects reported (capture at index 0, render at
			// index 1). Capture and render periods are nearly identical
			// (~10ms each in shared mode), so under sustained load both
			// handles end up signaled by the time the loop comes back around
			// -- and WaitForMultipleObjects(bWaitAll=FALSE) always reports
			// the *lowest*-indexed signaled handle, so capture (index 0)
			// permanently starved render (index 1): render fired exactly
			// once (an initial silence drain) and then never again for the
			// rest of a real session, so the ~80ms playout queue overflowed
			// within four incoming packets (observed directly in trace
			// evidence: "sender playout queue is full" ~77ms after the
			// first remote packet, despite someone else actually being in
			// channel and sending audio). The wait is now used only to
			// sleep efficiently; both sides are always serviced every
			// iteration regardless of which handle (if any) woke it, so
			// neither can starve the other. capture.read()/render.write()
			// are both cheap no-ops when there is nothing to do.
			WaitForMultipleObjects(2, handles, FALSE, 20);
			if (!running_.load() || !audio_enabled_.load() || (tracking_room_ && room_hook() != activeRoom)) break;
			{
				std::vector<std::int16_t> samples;
				if (!capture.read(samples, error)) {
					if (log_hook) log_hook(("audio-bridge: capture.read FAILED, pump loop exiting: " + error).c_str());
					break;
				}
				if (!samples.empty()) {
					++captureEvents;
					samplesCaptured += samples.size();
					double squareSum = 0.0;
					for (std::int16_t sample : samples) {
						double normalized = static_cast<double>(sample) / 32768.0;
						squareSum += normalized * normalized;
					}
					double energy = squareSum > 0.0 ? std::sqrt(squareSum / samples.size()) : 0.0;
					bool activeNow = !muted_.load() && energy >= speakingThreshold;
					if (activeNow) {
						quietCaptureEvents = 0;
						if (!speaking) {
							speaking = true;
							if (activity_hook) activity_hook(true, energy);
						}
					} else if (speaking && ++quietCaptureEvents >= silenceDebounceEvents) {
						speaking = false;
						quietCaptureEvents = 0;
						if (activity_hook) activity_hook(false, energy);
					}
					if (log_hook && (captureEvents <= 3 || captureEvents % 250 == 0)) {
						std::string msg = "audio-bridge: capture-tick #" + std::to_string(captureEvents) +
							" samples=" + std::to_string(samples.size()) +
							" totalSamples=" + std::to_string(samplesCaptured) +
							" muted=" + std::to_string(muted_.load() ? 1 : 0) +
							" speaking=" + std::to_string(speaking ? 1 : 0) +
							" energy=" + std::to_string(energy) +
							" packetsSent=" + std::to_string(packetsSent);
						log_hook(msg.c_str());
					}
					if (!accumulator.push(samples, error)) accumulator.clear();
				}
				// Muted: still drain/accumulate so WASAPI's capture buffer
				// and the accumulator's frame boundary tracking never fall
				// behind, but never encode or send while muted -- this is
				// the actual push-to-talk gate.
				if (muted_.load()) {
					std::vector<std::int16_t> discard;
					while (accumulator.frame_count() > 0) {
						if (!accumulator.pop(discard, error)) break;
					}
				} else {
					std::vector<std::uint8_t> packet;
					while (accumulator.frame_count() > 0) {
						if (!accumulator.encode_next(encoder, packet, error)) {
							if (log_hook) log_hook(("audio-bridge: encode_next failed: " + error).c_str());
							break;
						}
						std::string sendError;
						// A transient send failure (e.g. output queue full) drops
						// this one frame rather than tearing down the bridge;
						// voice over an unreliable transport is expected to lose
						// occasional frames.
						char displayName[64] = "Player";
						std::uint8_t color = 0xFF;
						if (identity_hook) identity_hook(displayName, sizeof(displayName), &color);
						std::size_t nameLength = strnlen_s(displayName, sizeof(displayName));
						char playerId[40] = "";
						if (id_hook) id_hook(playerId, sizeof(playerId));
						std::size_t idLength = strnlen_s(playerId, sizeof(playerId));
						// idLength previously occupied this header byte as an
						// always-zero reserved field; every client must be on a
						// version that understands it for mixed matches to decode
						// audio correctly (see opusOffset below).
						std::vector<std::uint8_t> wirePacket;
						wirePacket.reserve(8 + nameLength + idLength + packet.size());
						wirePacket.insert(wirePacket.end(), {'V', 'B', 'V', '1', color,
							static_cast<std::uint8_t>(speaking ? 1 : 0), static_cast<std::uint8_t>(nameLength),
							static_cast<std::uint8_t>(idLength)});
						wirePacket.insert(wirePacket.end(), displayName, displayName + nameLength);
						wirePacket.insert(wirePacket.end(), playerId, playerId + idLength);
						wirePacket.insert(wirePacket.end(), packet.begin(), packet.end());
						bool sent = session.send_audio(wirePacket, sendError);
						if (sent) ++packetsSent;
						if (log_hook && (!loggedFirstPacket || !sent)) {
							loggedFirstPacket = true;
							std::string msg = "audio-bridge: send_audio ok=" + std::to_string(sent ? 1 : 0) +
								" bytes=" + std::to_string(wirePacket.size()) +
								(sent ? "" : (" error=" + sendError));
							log_hook(msg.c_str());
						}
					}
				}
			}
			{
				std::string renderError;
				UINT32 available = render.availableFrames(renderError);
				++renderTicks;
				while (available >= voice_audio::samples_per_frame) {
					std::vector<std::int16_t> pcm;
					if (!receiver.render(pcm, renderError)) {
						if (log_hook) log_hook(("audio-bridge: receiver.render FAILED: " + renderError).c_str());
						break;
					}
					if (!render.write(pcm, renderError)) {
						if (log_hook) log_hook(("audio-bridge: render.write FAILED: " + renderError).c_str());
						break;
					}
					++framesRendered;
					if (log_hook && !loggedFirstRenderFrame) {
						loggedFirstRenderFrame = true;
						log_hook(("audio-bridge: first render frame played back, totalFrames=" +
							std::to_string(framesRendered)).c_str());
					}
					available -= voice_audio::samples_per_frame;
				}
				if (log_hook && renderTicks % 250 == 0) {
					std::string msg = "audio-bridge: render-tick #" + std::to_string(renderTicks) +
						" framesRendered=" + std::to_string(framesRendered) +
						" eventsHandled=" + std::to_string(eventsHandled);
					log_hook(msg.c_str());
				}
			}
			if (!relay.tick(GetTickCount64(), 0, events, error)) {
				relay_connected_.store(false);
				if (log_hook) log_hook(("relay: " + error).c_str());
				break;
			}
			for (const auto& event : events) {
				std::string handleError;
				++eventsHandled;
				if (log_hook && !loggedFirstEvent) {
					loggedFirstEvent = true;
					log_hook("audio-bridge: first session event received (someone else is in-channel)");
				}
				// A failure here (e.g. "sender playout queue is full" when
				// the render side briefly falls behind the network, or a
				// single corrupt/undecodable packet) is this one event's
				// problem, not the session's: drop it and keep going. This
				// mirrors the encode/send side's handling just above --
				// tearing down the whole bridge (both directions) over one
				// bad incoming frame was found (2026-12-08 live test) to
				// silently kill voice the instant a receive burst exceeded
				// the jitter buffer, even though the connection itself was
				// completely healthy.
				voice_relay::SessionEvent decodedEvent = event;
				bool skipPlayback = false;
				if (event.kind == voice_relay::SessionEvent::Kind::audio) {
					bool remoteSpeaking = true;
					std::uint8_t remoteColor = 0xFF;
					std::string remoteName = "Player";
					std::string remoteId;
					if (event.audio.size() > 8 && event.audio[0] == 'V' && event.audio[1] == 'B' &&
						event.audio[2] == 'V' && event.audio[3] == '1') {
						remoteColor = event.audio[4];
						remoteSpeaking = (event.audio[5] & 1) != 0;
						std::size_t nameLength = event.audio[6];
						std::size_t idLength = event.audio[7];
						std::size_t idOffset = 8 + nameLength;
						std::size_t opusOffset = idOffset + idLength;
						if (nameLength >= 64 || idLength >= 40 || opusOffset >= event.audio.size()) {
							if (log_hook) log_hook("audio-bridge: invalid voice metadata header");
							continue;
						}
						remoteName.assign(event.audio.begin() + 8, event.audio.begin() + idOffset);
						if (idLength > 0) remoteId.assign(event.audio.begin() + idOffset, event.audio.begin() + opusOffset);
						decodedEvent.audio.assign(event.audio.begin() + opusOffset, event.audio.end());
						if (decodedEvent.audio.empty()) {
							if (log_hook) log_hook("audio-bridge: empty encoded voice payload");
							continue;
						}
					}
					if (remote_activity_hook) remote_activity_hook(event.sender, remoteSpeaking, 1.0,
						remoteColor, remoteName.c_str());
					// UT4's per-player mute silences playback only, not the
					// speaking indicator -- the icon still reflects reality for
					// everyone else, only this client stops hearing them.
					skipPlayback = is_participant_muted(remoteName, remoteId);
				} else if (event.kind == voice_relay::SessionEvent::Kind::sender_departed && remote_activity_hook) {
					remote_activity_hook(event.sender, false, 0.0, 0xFF, "");
				}
				if (!skipPlayback && !receiver.handle(decodedEvent, session.channel(), handleError)) {
					if (log_hook) log_hook(("audio-bridge: receiver.handle dropped event: " + handleError).c_str());
				}
			}
			}
				started_.store(false);
				if (speaking && activity_hook) activity_hook(false, 0.0);
				speaking = false;
				quietCaptureEvents = 0;
				if (!running_.load()) break;
			}
			if (speaking && activity_hook) activity_hook(false, 0.0);
			relay.stop();
			relay_connected_.store(false);
			running_.store(false);
	}

	std::string channel_;
	bool tracking_room_ = false;
	std::string host_ = "127.0.0.1";
	std::uint16_t port_ = 0;
	std::atomic<bool> running_{false};
	std::atomic<bool> started_{false};
	std::atomic<bool> relay_connected_{false};
	std::atomic<bool> audio_enabled_{false};
	std::atomic<bool> muted_{false};
	mutable std::mutex participant_mutex_;
	std::vector<std::string> muted_participants_;

	static std::string normalizeKey(const std::string& raw) {
		std::string result;
		result.reserve(raw.size());
		for (unsigned char c : raw) {
			if (std::isalnum(c)) result.push_back(static_cast<char>(std::tolower(c)));
		}
		return result;
	}

	std::string last_error_;
	std::thread thread_;
};

} // namespace stub_sdk
