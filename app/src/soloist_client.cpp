#include "soloist_client.hpp"

#include <algorithm>
#include <chrono>

#include "NXConsoleLog.h"
#include "websocket_client.hpp"

namespace {
constexpr size_t MAX_QUEUED_COMMANDS = 64;
constexpr uint32_t CONNECT_TIMEOUT_MS = 5000;
constexpr uint32_t READ_TIMEOUT_MS = 250;
// Soloist queue_changed broadcasts are capped at 10 entries; asking for 50
// keeps the Now Playing queue useful without unbounded frames.
constexpr int QUEUE_LIMIT = 50;
}  // namespace

SoloistClient::~SoloistClient() { stop(); }

void SoloistClient::start(swplayback::SoloistEndpoint endpoint,
                          EventHandler onEvent, StatusHandler onStatus) {
  stop();
  {
    std::lock_guard<std::mutex> lock(queueMutex);
    commandQueue.clear();
  }
  const uint64_t gen = ++generation;
  runningFlag = true;
  worker = std::thread([this, endpoint, onEvent = std::move(onEvent),
                        onStatus = std::move(onStatus), gen] {
    run(endpoint, onEvent, onStatus, gen);
  });
}

void SoloistClient::stop() {
  ++generation;
  runningFlag = false;
  connectedFlag = false;
  if (worker.joinable()) worker.join();
}

bool SoloistClient::sendCommand(const std::string& json) {
  if (!runningFlag.load()) return false;
  std::lock_guard<std::mutex> lock(queueMutex);
  if (commandQueue.size() >= MAX_QUEUED_COMMANDS) commandQueue.pop_front();
  commandQueue.push_back(json);
  return true;
}

void SoloistClient::run(swplayback::SoloistEndpoint endpoint,
                        EventHandler onEvent, StatusHandler onStatus,
                        uint64_t gen) {
  const auto alive = [this, gen] {
    return runningFlag.load() && generation.load() == gen;
  };
  uint32_t backoffMs = 1000;
  while (alive()) {
    WebSocketClient socket(256 * 1024);
    std::string error;
    int httpStatus = 0;
    if (!socket.connectPlain(endpoint.host, endpoint.port, "/", error,
                             httpStatus, CONNECT_TIMEOUT_MS)) {
      connectedFlag = false;
      nxlog::pushf("Soloist connect failed (%s:%u): %s",
                   endpoint.host.c_str(),
                   static_cast<unsigned>(endpoint.port), error.c_str());
      if (onStatus)
        onStatus(false, "Could not reach Soloist at " + endpoint.host + ":" +
                            std::to_string(endpoint.port) + " (" + error +
                            "). Check the companion is running Soloist "
                            "with --ws on that address and port.");
      // Capped backoff, interruptible by stop()/restart.
      for (uint32_t waited = 0; waited < backoffMs && alive(); waited += 100)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      backoffMs = std::min<uint32_t>(backoffMs * 2, 30000);
      continue;
    }

    backoffMs = 1000;
    connectedFlag = true;
    nxlog::pushf("Soloist connected at %s:%u", endpoint.host.c_str(),
                 static_cast<unsigned>(endpoint.port));
    if (onStatus)
      onStatus(true, "Connected to Soloist at " + endpoint.host + ":" +
                         std::to_string(endpoint.port));
    // Documented query commands; auth_state also arrives unsolicited on
    // connect, and playback_state follows when a user is logged in.
    socket.sendText(swplayback::soloistGetAuthStateCommand());
    socket.sendText(swplayback::soloistGetStateCommand());
    socket.sendText(swplayback::soloistGetQueueCommand(QUEUE_LIMIT));

    while (alive() && socket.isOpen()) {
      // Drain queued transport commands before waiting for events so
      // play/pause latency stays low.
      std::deque<std::string> pending;
      {
        std::lock_guard<std::mutex> lock(queueMutex);
        pending.swap(commandQueue);
      }
      bool sendFailed = false;
      for (const auto& command : pending) {
        if (!socket.sendText(command)) {
          sendFailed = true;
          break;
        }
      }
      if (sendFailed) break;

      std::string message;
      const auto result = socket.read(message, READ_TIMEOUT_MS);
      if (result == WebSocketClient::ReadResult::Timeout) continue;
      if (result != WebSocketClient::ReadResult::Message) break;
      swplayback::SoloistEvent event;
      std::string parseError;
      if (!swplayback::parseSoloistEvent(message, event, parseError)) {
        nxlog::pushf("Ignoring malformed Soloist event: %s",
                     parseError.c_str());
        continue;
      }
      if (event.type == "error") {
        nxlog::pushf("Soloist command error: %s",
                     event.errorMessage.c_str());
      }
      if (onEvent) onEvent(event);
    }

    socket.close();
    connectedFlag = false;
    if (alive() && onStatus)
      onStatus(false, "Soloist connection lost; retrying in the background");
    // Drop commands queued against the dead connection instead of
    // replaying stale transport actions after a reconnect.
    {
      std::lock_guard<std::mutex> lock(queueMutex);
      commandQueue.clear();
    }
  }
  connectedFlag = false;
}

bool testSoloistConnection(const swplayback::SoloistEndpoint& endpoint,
                           uint32_t timeoutMs, std::string& detail) {
  if (!endpoint.configured()) {
    detail = "Enter the companion hostname or IP address first";
    return false;
  }
  WebSocketClient socket(256 * 1024);
  std::string error;
  int httpStatus = 0;
  if (!socket.connectPlain(endpoint.host, endpoint.port, "/", error,
                           httpStatus, timeoutMs)) {
    detail = "Could not reach Soloist at " + endpoint.host + ":" +
             std::to_string(endpoint.port) + " (" + error +
             "). Start Soloist on the companion with --ws " +
             endpoint.host + ":" + std::to_string(endpoint.port) +
             " and check both devices share the same network.";
    return false;
  }
  socket.sendText(swplayback::soloistGetAuthStateCommand());
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeoutMs);
  while (std::chrono::steady_clock::now() < deadline) {
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now())
            .count();
    if (remaining <= 0) break;
    std::string message;
    const auto result =
        socket.read(message, static_cast<uint32_t>(remaining));
    if (result != WebSocketClient::ReadResult::Message) break;
    swplayback::SoloistEvent event;
    std::string parseError;
    if (!swplayback::parseSoloistEvent(message, event, parseError)) continue;
    if (event.type == "auth_state") {
      socket.close();
      if (!event.loggedIn) {
        detail =
            "Reached Soloist, but it is not logged in. Select the Soloist "
            "device in the Spotify app on the companion's network to pair "
            "it, then test again.";
        return false;
      }
      detail = "Soloist is reachable and logged in" +
               (event.deviceName.empty()
                    ? std::string()
                    : " as \"" + event.deviceName + "\"") +
               ". Audio will play on the companion device.";
      return true;
    }
  }
  socket.close();
  detail =
      "Connected, but Soloist did not report its login state. Check the "
      "companion is running a current Soloist build (builds expire after "
      "90 days).";
  return false;
}
