// Deterministic command and framing integration tests; no sockets or audio devices.
#include "protocol.h"
#include "../stub_sdk/match_color.h"
#include <cstdio>
#include <vector>

namespace {
using namespace voice_relay;
namespace p = voice_relay::protocol;
int failures = 0;

void check(bool condition, const char* text) {
	std::printf("%s: %s\n", condition ? "PASS" : "FAIL", text);
	if (!condition) ++failures;
}

bool reply_is(const p::Outcome& outcome, ClientId recipient, std::uint8_t command, p::Status status) {
	return outcome.status == status && outcome.deliveries.size() == 1 &&
		outcome.deliveries[0].recipient == recipient && outcome.deliveries[0].frame.type == p::reply &&
		outcome.deliveries[0].frame.payload == std::vector<std::uint8_t>{command, static_cast<std::uint8_t>(status)};
}
}

int main() {
	p::Processor processor;
	const ClientId sender = 0x0102030405060708ULL;
	Frame join_red{p::join, {'r', 'e', 'd'}};
	Frame join_blue{p::join, {'b', 'l', 'u', 'e'}};
	check(processor.process(0, join_red).status == p::Status::invalid_client &&
		processor.process(0, join_red).deliveries.empty(), "reject invalid transport client");
	check(reply_is(processor.process(sender, join_red), sender, p::join, p::Status::ok) &&
		reply_is(processor.process(2, join_red), 2, p::join, p::Status::ok) &&
		reply_is(processor.process(3, join_blue), 3, p::join, p::Status::ok), "join replies and channel membership");
	check(reply_is(processor.process(2, Frame{p::join, {'x', 0, 'y'}}), 2, p::join, p::Status::invalid_channel),
		"invalid join gets explicit reply");
	Frame audio{p::audio, {0, 0xFE, 0xFF}};
	auto result = processor.process(sender, audio);
	check(result.status == p::Status::ok && result.deliveries.size() == 1 && result.deliveries[0].recipient == 2 &&
		result.deliveries[0].frame.type == p::audio_delivery &&
		result.deliveries[0].frame.payload == std::vector<std::uint8_t>{1, 2, 3, 4, 5, 6, 7, 8, 0, 0xFE, 0xFF},
		"deliver binary audio only to other members with big-endian sender ID");
	std::vector<std::uint8_t> input_wire;
	bool framed_ok = encode_frame(audio, input_wire);
	FrameDecoder input_decoder;
	Frame incoming;
	FrameStatus input_status = FrameStatus::incomplete;
	for (auto byte : input_wire) input_status = input_decoder.push(byte, incoming);
	auto framed_result = processor.process(sender, incoming);
	std::vector<std::uint8_t> output_wire;
	framed_ok = framed_ok && input_status == FrameStatus::complete && framed_result.deliveries.size() == 1 &&
		encode_frame(framed_result.deliveries[0].frame, output_wire);
	FrameDecoder output_decoder;
	Frame outgoing;
	FrameStatus output_status = FrameStatus::incomplete;
	for (auto byte : output_wire) output_status = output_decoder.push(byte, outgoing);
	check(framed_ok && output_status == FrameStatus::complete && outgoing.type == p::audio_delivery &&
		outgoing.payload == std::vector<std::uint8_t>{1, 2, 3, 4, 5, 6, 7, 8, 0, 0xFE, 0xFF},
		"framed input routes to decodable framed output");
	check(processor.process(3, audio).status == p::Status::ok && processor.process(3, audio).deliveries.empty(),
		"single member audio has no delivery");

	p::Processor teams;
	teams.process(10, join_red); teams.process(11, join_red); teams.process(12, join_red);
	Frame redVoice{p::audio, {'V','B','V','1',1,1,0,0,0xAA}};
	Frame blueVoice{p::audio, {'V','B','V','1',2,1,0,0,0xBB}};
	Frame yellowVoice{p::audio, {'V','B','V','1',0,1,0,0,0xCC}};
	Frame unknownVoice{p::audio, {'V','B','V','1',p::color_unknown,1,0,0,0xDD}};
	auto redStateA = teams.process(10, Frame{p::set_color, {1}});
	auto redStateB = teams.process(11, Frame{p::set_color, {1}});
	auto blueState = teams.process(12, Frame{p::set_color, {2}});
	check(redStateA.status == p::Status::ok && redStateA.deliveries.empty() &&
		redStateB.status == p::Status::ok && redStateB.deliveries.empty() &&
		blueState.status == p::Status::ok && blueState.deliveries.empty(),
		"clients publish team state without needing to speak first");
	auto redOnly = teams.process(10, redVoice);
	auto noCrossTeam = teams.process(12, blueVoice);
	check(redOnly.deliveries.size() == 1 && redOnly.deliveries[0].recipient == 11 &&
		noCrossTeam.deliveries.empty(), "different declared teams are filtered");
	auto unknownClosed = teams.process(10, unknownVoice);
	check(unknownClosed.status == p::Status::ok && unknownClosed.deliveries.empty(),
		"unknown sender declaration is filtered");
	teams.process(12, Frame{p::set_color, {1}});
	auto spoofedRecipient = teams.process(10, redVoice);
	check(spoofedRecipient.deliveries.size() == 2 && spoofedRecipient.deliveries[1].recipient == 12,
		"a recipient can claim the sender's team; declarations are not authorization");
	auto claimedFfa = teams.process(10, yellowVoice);
	auto legacyVoice = teams.process(10, audio);
	check(claimedFfa.deliveries.size() == 2 && legacyVoice.deliveries.size() == 2,
		"claimed free-for-all and legacy audio are not team-filtered");
	check(teams.process(10, Frame{p::set_color, {3}}).status == p::Status::invalid_payload &&
		teams.process(99, Frame{p::set_color, {1}}).status == p::Status::not_joined,
		"invalid or unjoined team-state updates are rejected");
	teams.process(10, Frame{p::set_color, {0}});
	teams.process(11, Frame{p::set_color, {0}});
	teams.process(12, Frame{p::set_color, {0}});
	auto ffaOnly = teams.process(10, yellowVoice);
	check(ffaOnly.deliveries.size() == 2, "yellow free-for-all voice reaches all match participants");

	p::Processor production;
	production.require_verified_team_routing();
	production.process(20, join_red);
	production.process(21, join_red);
	auto rejectedClaim = production.process(20, redVoice);
	check(rejectedClaim.status == p::Status::team_unverified && rejectedClaim.deliveries.size() == 1 &&
		rejectedClaim.deliveries[0].recipient == 20 && rejectedClaim.deliveries[0].frame.type == p::reply,
		"production rejects client-declared team routing until a trusted roster is attached");

	stub_sdk::MatchColorTracker dmMode;
	dmMode.on_load_map("LogLoad: LoadMap: host//Game/Maps/DM-Bishop?Team=0?game=/Script/UnrealTournament.UTDMGameMode");
	const auto dmRed = stub_sdk::select_voice_color(dmMode.free_for_all(), std::uint8_t{0}, true,
		std::uint8_t{1}, std::uint8_t{1});
	const auto dmBlue = stub_sdk::select_voice_color(dmMode.free_for_all(), std::uint8_t{0}, true,
		std::uint8_t{2}, std::uint8_t{2});
	p::Processor deathmatch;
	deathmatch.process(30, join_red); deathmatch.process(31, join_red); deathmatch.process(32, join_blue);
	deathmatch.process(30, Frame{p::set_color, {dmRed}});
	deathmatch.process(31, Frame{p::set_color, {dmBlue}});
	Frame dmVoiceA{p::audio, {'V','B','V','1',dmRed,1,0,0,0xAA}};
	Frame dmVoiceB{p::audio, {'V','B','V','1',dmBlue,1,0,0,0xBB}};
	const auto dmFromA = deathmatch.process(30, dmVoiceA);
	const auto dmFromB = deathmatch.process(31, dmVoiceB);
	check(dmRed == 0 && dmBlue == 0 && dmFromA.deliveries.size() == 1 &&
		dmFromA.deliveries[0].recipient == 31 && dmFromB.deliveries.size() == 1 &&
		dmFromB.deliveries[0].recipient == 30,
		"deathmatch team assignments route speaking packets both ways only within the match room");

	p::Processor midgame;
	midgame.process(20, join_red); midgame.process(21, join_red); midgame.process(22, join_red);
	midgame.process(21, redVoice);
	midgame.process(22, blueVoice);
	auto beforeSwitch = midgame.process(20, redVoice);
	check(beforeSwitch.status == p::Status::ok && beforeSwitch.deliveries.size() == 1 &&
		beforeSwitch.deliveries[0].recipient == 21,
		"red voice reaches only the red teammate before a side switch");
	auto afterSwitch = midgame.process(20, blueVoice);
	check(afterSwitch.status == p::Status::ok && afterSwitch.deliveries.size() == 1 &&
		afterSwitch.deliveries[0].recipient == 22,
		"a mid-game color change reroutes voice without changing relay channels");
	midgame.process(20, Frame{p::set_color, {1}});
	auto redToSwitchedListener = midgame.process(21, redVoice);
	auto blueToSwitchedListener = midgame.process(22, blueVoice);
	check(redToSwitchedListener.deliveries.size() == 1 && redToSwitchedListener.deliveries[0].recipient == 20 &&
		blueToSwitchedListener.deliveries.empty(),
		"silent listener returning to red immediately receives only red voice");
	midgame.process(20, Frame{p::set_color, {2}});
	redToSwitchedListener = midgame.process(21, redVoice);
	blueToSwitchedListener = midgame.process(22, blueVoice);
	check(redToSwitchedListener.deliveries.empty() && blueToSwitchedListener.deliveries.size() == 1 &&
		blueToSwitchedListener.deliveries[0].recipient == 20,
		"repeated silent listener switch to blue immediately changes recipients");
	midgame.process(20, Frame{p::set_color, {p::color_unknown}});
	check(midgame.process(21, redVoice).deliveries.empty() && midgame.process(22, blueVoice).deliveries.empty(),
		"unknown listener team blocks both sides during reassignment");

	check(reply_is(processor.process(4, audio), 4, p::audio, p::Status::not_joined), "reject unjoined audio");
	check(reply_is(processor.process(sender, Frame{p::audio, {}}), sender, p::audio, p::Status::invalid_payload) &&
		reply_is(processor.process(sender, Frame{p::audio, std::vector<std::uint8_t>(p::max_audio_length + 1)}),
			sender, p::audio, p::Status::invalid_payload), "reject out-of-bounds audio");
	auto maximum = processor.process(sender, Frame{p::audio, std::vector<std::uint8_t>(p::max_audio_length, 0xAA)});
	std::vector<std::uint8_t> wire;
	check(maximum.status == p::Status::ok && maximum.deliveries.size() == 1 &&
		maximum.deliveries[0].frame.payload.size() == Routing::max_payload_length &&
		encode_frame(maximum.deliveries[0].frame, wire) &&
		wire.size() == Routing::max_payload_length + 3,
		"maximum audio delivery fits application framing limit including sender ID");
	check(reply_is(processor.process(2, Frame{p::leave, {1}}), 2, p::leave, p::Status::invalid_payload) &&
		processor.process(sender, audio).deliveries.size() == 1, "malformed leave preserves membership");
	auto departed = processor.process(2, Frame{p::leave, {}});
	check(departed.status == p::Status::ok && departed.deliveries.size() == 2 &&
		departed.deliveries[0].recipient == 2 && departed.deliveries[0].frame.type == p::reply &&
		departed.deliveries[0].frame.payload == std::vector<std::uint8_t>{p::leave, 0} &&
		departed.deliveries[1].recipient == sender && departed.deliveries[1].frame.type == p::sender_departed &&
		departed.deliveries[1].frame.payload == std::vector<std::uint8_t>{0, 0, 0, 0, 0, 0, 0, 2} &&
		processor.process(sender, audio).deliveries.empty() &&
		reply_is(processor.process(2, Frame{p::leave, {}}), 2, p::leave, p::Status::not_joined),
		"leave notifies old channel and duplicate leave is reported");
	check(reply_is(processor.process(sender, Frame{0xFE, {}}), sender, 0xFE, p::Status::unknown_command),
		"unknown command gets explicit reply");
	check(processor.disconnect(sender).status == p::Status::ok && processor.disconnect(sender).status == p::Status::not_joined &&
		reply_is(processor.process(sender, audio), sender, p::audio, p::Status::not_joined),
		"disconnect clears membership");
	p::Processor full;
	bool joined = true;
	for (ClientId id = 1; id <= Routing::max_clients; ++id)
		joined = (full.process(id, join_red).status == p::Status::ok) && joined;
	check(joined && reply_is(full.process(Routing::max_clients + 1, join_red), Routing::max_clients + 1,
		p::join, p::Status::capacity_reached), "capacity error is sent to requester");
	check(full.disconnect(1).status == p::Status::ok && full.process(Routing::max_clients + 1, join_red).status == p::Status::ok,
		"disconnect releases capacity");
	p::Processor moves;
	moves.process(sender, join_red); moves.process(2, join_red); moves.process(3, join_blue);
	check(reply_is(moves.process(sender, join_red), sender, p::join, p::Status::ok), "same-channel join does not notify departure");
	auto move = moves.process(sender, join_blue);
	check(move.status == p::Status::ok && move.deliveries.size() == 2 && move.deliveries[1].recipient == 2 &&
		move.deliveries[1].frame.type == p::sender_departed &&
		move.deliveries[1].frame.payload == std::vector<std::uint8_t>{1, 2, 3, 4, 5, 6, 7, 8},
		"move notifies only previous channel with big-endian ID");
	auto disconnected = moves.disconnect(sender);
	check(disconnected.status == p::Status::ok && disconnected.deliveries.size() == 1 &&
		disconnected.deliveries[0].recipient == 3 && disconnected.deliveries[0].frame.type == p::sender_departed &&
		disconnected.deliveries[0].frame.payload == std::vector<std::uint8_t>{1, 2, 3, 4, 5, 6, 7, 8} &&
		moves.disconnect(sender).deliveries.empty(), "disconnect notifies current channel once");
	return failures ? 1 : 0;
}
