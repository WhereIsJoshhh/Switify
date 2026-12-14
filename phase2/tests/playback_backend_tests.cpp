// Host tests for the pure playback-backend logic: audio-key failure
// classification, backend selection, Soloist endpoint validation, and the
// documented Soloist WebSocket command/event schema. No Switch, network,
// or Spotify account required.

#include "playback_backend.hpp"

#include <cassert>
#include <iostream>
#include <string>
#include <vector>

using namespace swplayback;

namespace {

std::vector<uint8_t> failurePayload(uint16_t code) {
  // Sequence id (big-endian) + error code (big-endian).
  return {0x00, 0x00, 0x00, 0x07,
          static_cast<uint8_t>(code >> 8), static_cast<uint8_t>(code)};
}

void testAudioKeyClassification() {
  const std::vector<uint8_t> keyPayload = {0, 0, 0, 7, 1, 2, 3, 4, 5, 6,
                                           7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  assert(classifyAudioKeyResult(true, keyPayload) ==
         AudioKeyOutcome::Success);

  // The permanent refusal for newer accounts.
  assert(classifyAudioKeyResult(false, failurePayload(0x0001)) ==
         AudioKeyOutcome::AccountIncompatible);
  assert(audioKeyFailureCode(failurePayload(0x0001)) == 1);

  // Transport failure: request never reached Spotify.
  assert(classifyAudioKeyResult(false, {}) ==
         AudioKeyOutcome::TransientFailure);
  assert(audioKeyFailureCode({}) == -1);

  // Other refusal codes stay retryable/unknown, never "incompatible".
  assert(classifyAudioKeyResult(false, failurePayload(0x0002)) ==
         AudioKeyOutcome::UnknownFailure);
  assert(classifyAudioKeyResult(false, {0, 0, 0}) ==
         AudioKeyOutcome::UnknownFailure);
}

void testBackendSelection() {
  assert(selectBackend(false, false, false) == BackendKind::Local);
  assert(selectBackend(false, true, false) == BackendKind::Local);
  assert(selectBackend(false, true, true) == BackendKind::Soloist);
  assert(selectBackend(true, true, false) == BackendKind::Soloist);
  assert(selectBackend(true, false, false) == BackendKind::BrowseOnly);
  assert(selectBackend(true, false, true) == BackendKind::BrowseOnly);

  const std::string withCompanion = incompatibleAccountMessage(true);
  assert(withCompanion.find("Soloist companion") != std::string::npos);
  assert(withCompanion.find("background overlay") != std::string::npos);
  const std::string withoutCompanion = incompatibleAccountMessage(false);
  assert(withoutCompanion.find("Configure a Soloist companion") !=
         std::string::npos);
}

void testEndpointValidation() {
  std::string error;
  std::string host = " 192.168.1.50 ";
  assert(validateSoloistHost(host, error));
  assert(host == "192.168.1.50");

  host = "kitchen-pi.local";
  assert(validateSoloistHost(host, error));

  for (const char* invalid :
       {"", "ws://192.168.1.50", "192.168.1.50:9090", "host/path",
        "ho st", ".example.com", "example..com", "-bad", "user@host"}) {
    host = invalid;
    assert(!validateSoloistHost(host, error));
    assert(!error.empty());
  }

  uint16_t port = 0;
  assert(parseSoloistPort("9090", port, error) && port == 9090);
  assert(parseSoloistPort(" 1 ", port, error) && port == 1);
  assert(parseSoloistPort("65535", port, error) && port == 65535);
  for (const char* invalid : {"", "0", "65536", "-1", "90a0", "9.5"}) {
    assert(!parseSoloistPort(invalid, port, error));
    assert(!error.empty());
  }
}

void testSoloistCommands() {
  assert(soloistGetAuthStateCommand() ==
         R"({"command":"get_auth_state","type":"command"})");
  assert(soloistGetStateCommand() ==
         R"({"command":"get_state","type":"command"})");
  assert(soloistGetQueueCommand(50) ==
         R"({"command":"get_queue","limit":50,"type":"command"})");
  assert(soloistPlayCommand() == R"({"command":"play","type":"command"})");
  assert(soloistPlayCommand("spotify:track:abc") ==
         R"({"command":"play","type":"command","uri":"spotify:track:abc"})");
  assert(soloistPauseCommand() ==
         R"({"command":"pause","type":"command"})");
  assert(soloistSkipNextCommand() ==
         R"({"command":"skip_next","type":"command"})");
  assert(soloistSkipPrevCommand() ==
         R"({"command":"skip_prev","type":"command"})");
  assert(soloistSeekCommand(30000) ==
         R"({"command":"seek","position_ms":30000,"type":"command"})");
  assert(soloistSetVolumeCommand(50) ==
         R"({"command":"set_volume","type":"command","volume":50})");
  // Volume is clamped to the documented 0-100 range.
  assert(soloistSetVolumeCommand(150).find("\"volume\":100") !=
         std::string::npos);
  assert(soloistSetVolumeCommand(-5).find("\"volume\":0") !=
         std::string::npos);
  assert(soloistSetShuffleCommand(true) ==
         R"({"command":"set_shuffle","enabled":true,"type":"command"})");
  assert(soloistAddToQueueCommand("spotify:track:abc") ==
         R"({"command":"add_to_queue","type":"command","uri":"spotify:track:abc"})");
  assert(soloistActivateCommand() ==
         R"({"command":"activate","type":"command"})");

  // Documented repeat coordination order.
  const auto off = soloistSetRepeatCommands("off");
  assert(off.size() == 2);
  assert(off[0].find("set_repeat_track") != std::string::npos);
  assert(off[1].find("set_repeat_context") != std::string::npos);
  const auto context = soloistSetRepeatCommands("context");
  assert(context[0].find("set_repeat_track") != std::string::npos);
  assert(context[0].find("\"enabled\":false") != std::string::npos);
  assert(context[1].find("set_repeat_context") != std::string::npos);
  assert(context[1].find("\"enabled\":true") != std::string::npos);
  const auto track = soloistSetRepeatCommands("track");
  assert(track[0].find("set_repeat_context") != std::string::npos);
  assert(track[1].find("set_repeat_track") != std::string::npos);
  assert(track[1].find("\"enabled\":true") != std::string::npos);
}

void testSoloistEvents() {
  SoloistEvent event;
  std::string error;

  assert(parseSoloistEvent(
      R"({"type":"auth_state","logged_in":true,"is_active":false,"device_name":"Kitchen speaker"})",
      event, error));
  assert(event.type == "auth_state");
  assert(event.loggedInKnown && event.loggedIn);
  assert(event.isActiveKnown && !event.isActive);
  assert(event.deviceName == "Kitchen speaker");

  // Shape taken from the official WebSocket API reference example.
  assert(parseSoloistEvent(
      R"({"type":"playback_state","status":"playing","item":{"uri":"spotify:track:2JRo0gjbX4GrCqBYdRohoo","entity_type":"track","decorations":{"identity":{"name":"My Song"},"visual_identity":{"cover":[{"url":"https://i.scdn.co/image/small","size":"small"},{"url":"https://i.scdn.co/image/large","size":"large"}]},"parent":{"entity":{"uri":"spotify:album:x","entity_type":"album","decorations":{"identity":{"name":"Album Name"}}}},"creators":[{"entity":{"uri":"spotify:artist:y","entity_type":"artist","decorations":{"identity":{"name":"Artist Name"}}}}],"playback":{"duration_ms":210000,"content_ratings":[]}}},"context":{"uri":"spotify:playlist:37i9dQZF1DXcBWIGoYBM5M","entity_type":"playlist","decorations":{"identity":{"name":"Today's Top Hits"}}},"position":{"position_ms":45000,"timestamp_ms":1747654321000,"speed":1.0},"volume":65,"is_active":true,"options":{"shuffle":false,"repeat":"off","playback_speed":1.0,"modes":{}},"available_actions":{"pause":{},"seek":{}}})",
      event, error));
  assert(event.status == "playing");
  assert(event.trackUri == "spotify:track:2JRo0gjbX4GrCqBYdRohoo");
  assert(event.trackName == "My Song");
  assert(event.artistName == "Artist Name");
  assert(event.albumName == "Album Name");
  assert(event.imageUrl == "https://i.scdn.co/image/large");
  assert(event.durationMs == 210000);
  assert(event.contextUri == "spotify:playlist:37i9dQZF1DXcBWIGoYBM5M");
  assert(event.positionKnown && event.positionMs == 45000);
  assert(event.positionSpeed == 1.0);
  assert(event.volumePercent == 65);
  assert(event.shuffleKnown && !event.shuffle);
  assert(event.repeat == "off");

  assert(parseSoloistEvent(
      R"({"type":"position_sync","position":{"position_ms":45000,"timestamp_ms":1747654321000,"speed":0.0}})",
      event, error));
  assert(event.positionKnown && event.positionMs == 45000);
  assert(event.positionSpeed == 0.0);

  assert(parseSoloistEvent(
      R"({"type":"queue_changed","previous":[],"upcoming":[{"uid":"a","source":"queue","item":{"uri":"spotify:track:next","entity_type":"track","decorations":{"identity":{"name":"Next Song"}}}}]})",
      event, error));
  assert(event.upcomingUris.size() == 1);
  assert(event.upcomingUris.front() == "spotify:track:next");

  assert(parseSoloistEvent(R"({"type":"volume_changed","volume":42})", event,
                           error));
  assert(event.volumePercent == 42);

  assert(parseSoloistEvent(
      R"({"type":"options_changed","options":{"shuffle":true,"repeat":"track"}})",
      event, error));
  assert(event.shuffleKnown && event.shuffle);
  assert(event.repeat == "track");

  assert(parseSoloistEvent(
      R"({"type":"command_result","command":"pause"})", event, error));
  assert(event.command == "pause");

  assert(parseSoloistEvent(
      R"({"type":"error","message":"command requires authentication"})",
      event, error));
  assert(event.errorMessage == "command requires authentication");

  // Unknown future events stay forward-compatible.
  assert(parseSoloistEvent(R"({"type":"some_future_event","x":1})", event,
                           error));
  assert(event.type == "some_future_event");

  // Malformed input is rejected with a reason.
  assert(!parseSoloistEvent("not json", event, error));
  assert(!error.empty());
  assert(!parseSoloistEvent(R"({"logged_in":true})", event, error));
  assert(!error.empty());
}

}  // namespace

int main() {
  testAudioKeyClassification();
  testBackendSelection();
  testEndpointValidation();
  testSoloistCommands();
  testSoloistEvents();
  std::cout << "playback backend tests passed\n";
  return 0;
}
