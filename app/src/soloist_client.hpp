#pragma once

// Client for a Spotify Soloist companion device on the local network.
//
// Soloist is Spotify's official headless Connect client; it has no Nintendo
// Switch build, so it runs on a Linux/macOS/Windows companion and the audio
// plays there. This client only speaks Soloist's documented local
// WebSocket API (JSON text frames, ws://ADDR:PORT). That API has no client
// authentication or TLS, so the endpoint must be a trusted LAN host the
// user configured explicitly. The Soloist API key is never sent here: it
// lives only on the companion, where Soloist itself consumes it at startup.
//
// Threading: start() owns one worker thread that connects, reconnects with
// capped backoff, drains queued commands, and forwards parsed events.
// Callbacks run on that worker thread; UI callers must hop back to the
// render thread (the engine does this through its observer snapshots).

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "playback_backend.hpp"

class SoloistClient {
 public:
  using EventHandler =
      std::function<void(const swplayback::SoloistEvent& event)>;
  // connected=false carries a human-readable reason in `detail`.
  using StatusHandler =
      std::function<void(bool connected, const std::string& detail)>;

  SoloistClient() = default;
  ~SoloistClient();

  SoloistClient(const SoloistClient&) = delete;
  SoloistClient& operator=(const SoloistClient&) = delete;

  // (Re)starts the worker against `endpoint`. Safe to call again when the
  // user edits settings; the previous connection is torn down first.
  void start(swplayback::SoloistEndpoint endpoint, EventHandler onEvent,
             StatusHandler onStatus);
  void stop();
  bool running() const { return runningFlag.load(); }
  bool connected() const { return connectedFlag.load(); }

  // Queues one documented command JSON frame. Returns false when the
  // client is not running; delivery is best-effort across reconnects
  // (stale transport commands are dropped rather than replayed late).
  bool sendCommand(const std::string& json);

 private:
  void run(swplayback::SoloistEndpoint endpoint, EventHandler onEvent,
           StatusHandler onStatus, uint64_t generation);

  std::thread worker;
  std::atomic_bool runningFlag{false};
  std::atomic_bool connectedFlag{false};
  std::atomic<uint64_t> generation{0};
  std::mutex queueMutex;
  std::deque<std::string> commandQueue;
};

// One-shot connectivity probe for the Settings screen: connects, waits for
// the documented auth_state event, and reports whether Soloist is logged
// in. Blocking with a bounded timeout; call it from a worker thread.
bool testSoloistConnection(const swplayback::SoloistEndpoint& endpoint,
                           uint32_t timeoutMs, std::string& detail);

// PlaybackBackend adapter over SoloistClient's command queue.
class SoloistBackend final : public swplayback::PlaybackBackend {
 public:
  explicit SoloistBackend(SoloistClient& client) : client(client) {}

  swplayback::BackendKind kind() const override {
    return swplayback::BackendKind::Soloist;
  }
  bool playUri(const std::string& uri) override {
    return client.sendCommand(swplayback::soloistPlayCommand(uri));
  }
  bool resume() override {
    return client.sendCommand(swplayback::soloistPlayCommand());
  }
  bool pause() override {
    return client.sendCommand(swplayback::soloistPauseCommand());
  }
  bool next() override {
    return client.sendCommand(swplayback::soloistSkipNextCommand());
  }
  bool previous() override {
    return client.sendCommand(swplayback::soloistSkipPrevCommand());
  }
  bool seekToMs(uint32_t positionMs) override {
    return client.sendCommand(swplayback::soloistSeekCommand(positionMs));
  }
  bool setVolumePercent(int volumePercent) override {
    return client.sendCommand(
        swplayback::soloistSetVolumeCommand(volumePercent));
  }
  bool setShuffle(bool enabled) override {
    return client.sendCommand(swplayback::soloistSetShuffleCommand(enabled));
  }
  bool setRepeat(const std::string& mode) override {
    bool ok = true;
    for (const auto& command : swplayback::soloistSetRepeatCommands(mode))
      ok = client.sendCommand(command) && ok;
    return ok;
  }

 private:
  SoloistClient& client;
};
