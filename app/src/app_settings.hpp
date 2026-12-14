#pragma once

#include <cstdint>
#include <string>

namespace swsettings {

enum class PlayerBackgroundMode { Off = 0, Gradient = 1, Solid = 2 };

struct Snapshot {
  bool playbackShortcuts = false;
  float outputVolume = 0.8f;
  bool highQuality = false;
  PlayerBackgroundMode playerBackgroundMode = PlayerBackgroundMode::Solid;
  bool showSyncedLyricsInFullPlayer = true;
  bool equalizerEnabled = false;
  float bassDb = 0.0f;
  float midDb = 0.0f;
  float trebleDb = 0.0f;
  // Soloist companion endpoint. The Soloist API key is deliberately not a
  // setting: it belongs only on the companion device.
  std::string soloistHost;
  uint16_t soloistPort = 9090;
  bool soloistPreferred = false;
  // Set once Spotify refuses native audio keys for the signed-in account
  // (newer accounts); cleared on sign-out or a successful local key.
  bool localPlaybackIncompatible = false;
};

void load();
Snapshot get();

bool playbackShortcutsEnabled();
void setPlaybackShortcutsEnabled(bool enabled);

#ifdef __SWITCH__
bool remoteControlEnabled();
bool setRemoteControlEnabled(bool enabled);
#endif

void setOutputVolume(float volume);
void setHighQuality(bool enabled);

PlayerBackgroundMode playerBackgroundMode();
void setPlayerBackgroundMode(PlayerBackgroundMode mode);

bool showSyncedLyricsInFullPlayer();
void setShowSyncedLyricsInFullPlayer(bool enabled);

void setEqualizer(bool enabled, float bassDb, float midDb, float trebleDb);

void setSoloistEndpoint(const std::string& host, uint16_t port);
void setSoloistPreferred(bool preferred);
void setLocalPlaybackIncompatible(bool incompatible);

}  // namespace swsettings
