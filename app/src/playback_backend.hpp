#pragma once

// Playback backend selection and the pure (host-testable) parts of the
// Spotify Soloist remote protocol.
//
// Why this exists: Spotify no longer delivers native audio keys to
// cspot/librespot-style clients for accounts created after an apparent
// cutoff (around 2023). Those accounts authenticate and browse normally,
// then every local track fails with audio key error 0x0001. There is no
// client-side fix inside cspot and Switify does not attempt to circumvent
// Spotify's DRM. Instead the engine classifies that failure once, stops
// asking for keys, and routes playback to a Spotify Soloist companion
// device (Spotify's official headless Connect client) when one is
// configured. Audio then plays on the companion, not on the Switch.
//
// Soloist protocol reference (official documentation only):
// https://developer.spotify.com/documentation/soloist
// https://developer.spotify.com/personal/documentation/soloist/reference/websocket-api
//
// This header intentionally has no Switch, cspot, or socket dependencies so
// phase2/tests can exercise it on the host.

#include <cstdint>
#include <string>
#include <vector>

namespace swplayback {

// ---- Audio-key failure classification ------------------------------------

enum class AudioKeyOutcome {
  // Spotify delivered a key: local playback works for this account.
  Success,
  // Spotify refused the key with error code 0x0001, the permanent refusal
  // reported for newer accounts (librespot issue #1649). Retrying local
  // playback will keep failing; route to Soloist / browse-only instead.
  AccountIncompatible,
  // The request never reached Spotify (send/transport failure, empty
  // payload). This says nothing about the account; a later retry may work.
  TransientFailure,
  // Spotify refused with some other code. Treated as retryable, but the
  // code is surfaced in logs so new refusal modes are visible.
  UnknownFailure,
};

// `payload` is the raw AUDIO_KEY_*_RESPONSE packet body: a 4-byte
// big-endian sequence id followed, on failure, by a 2-byte big-endian error
// code (0x0001 for the account incompatibility above). An empty payload
// means the request could not even be sent.
AudioKeyOutcome classifyAudioKeyResult(
    bool success, const std::vector<uint8_t>& payload);

// Extracts the failure code from a payload, or -1 when there is none.
int audioKeyFailureCode(const std::vector<uint8_t>& payload);

// ---- Backend selection -----------------------------------------------------

enum class BackendKind {
  // Native cspot playback on the Switch.
  Local,
  // Spotify Soloist on a companion device; audio plays there.
  Soloist,
  // No playable backend: browsing and remote control only.
  BrowseOnly,
};

// Local playback stays the default. Soloist takes over when the account is
// known-incompatible locally, or when the user explicitly prefers it, and
// only when a companion endpoint is configured.
BackendKind selectBackend(bool localIncompatible, bool soloistConfigured,
                          bool soloistPreferred);

// User-facing explanation shown when local playback is incompatible.
std::string incompatibleAccountMessage(bool soloistConfigured);

// ---- Soloist endpoint settings validation ---------------------------------

struct SoloistEndpoint {
  std::string host;
  uint16_t port = 9090;

  bool configured() const { return !host.empty() && port != 0; }
};

// Accepts a hostname or IP literal for the companion on the local network.
// Rejects schemes, paths, whitespace, and other characters that would make
// the WebSocket handshake ambiguous. On success `host` is trimmed in place.
bool validateSoloistHost(std::string& host, std::string& error);
bool parseSoloistPort(const std::string& text, uint16_t& port,
                      std::string& error);

// ---- Soloist WebSocket commands (documented schema only) ------------------
//
// Every client message is {"type":"command","command":<name>,...}. Only
// commands and fields from the official WebSocket API reference are built
// here; nothing is invented.

std::string soloistGetAuthStateCommand();
std::string soloistGetStateCommand();
std::string soloistGetQueueCommand(int limit);
std::string soloistPlayCommand(const std::string& uri = "");
std::string soloistPauseCommand();
std::string soloistSkipNextCommand();
std::string soloistSkipPrevCommand();
std::string soloistSeekCommand(uint32_t positionMs);
std::string soloistSetVolumeCommand(int volumePercent);
std::string soloistSetShuffleCommand(bool enabled);
// Repeat needs the two documented commands coordinated in order; this
// returns them in send order for "off", "context", or "track".
std::vector<std::string> soloistSetRepeatCommands(const std::string& mode);
std::string soloistAddToQueueCommand(const std::string& trackUri);
std::string soloistActivateCommand();

// ---- Soloist WebSocket events ----------------------------------------------

struct SoloistEvent {
  std::string type;

  // auth_state / device_changed
  bool loggedInKnown = false;
  bool loggedIn = false;
  bool isActiveKnown = false;
  bool isActive = false;
  std::string deviceName;

  // playback_state / playback_changed / track_changed / context_changed
  std::string status;  // idle | playing | paused | buffering
  std::string trackUri;
  std::string trackName;
  std::string artistName;
  std::string albumName;
  std::string imageUrl;
  std::string contextUri;
  uint32_t durationMs = 0;

  // position_sync / playback_state.position
  bool positionKnown = false;
  uint32_t positionMs = 0;
  double positionSpeed = 0.0;

  // volume_changed / playback_state.volume (percent, -1 = unknown)
  int volumePercent = -1;

  // options_changed / playback_state.options
  bool shuffleKnown = false;
  bool shuffle = false;
  std::string repeat;  // off | context | track

  // queue_changed: upcoming item URIs in play order
  std::vector<std::string> upcomingUris;

  // command_result / error
  std::string command;
  std::string errorMessage;
};

// Parses one JSON text frame. Returns false with `error` set for malformed
// JSON or a missing event type; unknown event types parse successfully with
// only `type` filled so newer Soloist builds stay forward-compatible.
bool parseSoloistEvent(const std::string& json, SoloistEvent& event,
                       std::string& error);

// ---- Backend command surface ------------------------------------------------
//
// Minimal interface the engine routes transport commands through. The cspot
// adapter lives in spotify_engine.cpp (it owns the SpircHandler); the
// Soloist adapter lives in soloist_client.hpp. Track-list playback stays in
// the engine because the two backends model queues differently (cspot takes
// a URI list, Soloist takes play(uri) plus add_to_queue), so this interface
// covers the shared transport controls only.

class PlaybackBackend {
 public:
  virtual ~PlaybackBackend() = default;
  virtual BackendKind kind() const = 0;
  virtual bool playUri(const std::string& uri) = 0;
  virtual bool resume() = 0;
  virtual bool pause() = 0;
  virtual bool next() = 0;
  virtual bool previous() = 0;
  virtual bool seekToMs(uint32_t positionMs) = 0;
  virtual bool setVolumePercent(int volumePercent) = 0;
  virtual bool setShuffle(bool enabled) = 0;
  // mode: "off", "context", or "track" (Soloist's documented vocabulary;
  // the engine maps its RepeatMode onto these).
  virtual bool setRepeat(const std::string& mode) = 0;
};

}  // namespace swplayback
