#include "playback_backend.hpp"

#include <algorithm>
#include <cctype>

#include "nlohmann/json.hpp"

namespace swplayback {
namespace {

using Json = nlohmann::json;

std::string commandJson(const std::string& command) {
  return Json{{"type", "command"}, {"command", command}}.dump();
}

template <typename T>
std::string commandJson(const std::string& command, const std::string& field,
                        const T& value) {
  return Json{{"type", "command"}, {"command", command}, {field, value}}
      .dump();
}

std::string entityName(const Json& entity) {
  if (!entity.is_object()) return "";
  const auto decorations = entity.find("decorations");
  if (decorations == entity.end() || !decorations->is_object()) return "";
  const auto identity = decorations->find("identity");
  if (identity == decorations->end() || !identity->is_object()) return "";
  return identity->value("name", std::string());
}

std::string firstCreatorName(const Json& entity) {
  if (!entity.is_object()) return "";
  const auto decorations = entity.find("decorations");
  if (decorations == entity.end() || !decorations->is_object()) return "";
  const auto creators = decorations->find("creators");
  if (creators == decorations->end() || !creators->is_array() ||
      creators->empty())
    return "";
  const auto& first = creators->front();
  if (!first.is_object()) return "";
  const auto creator = first.find("entity");
  if (creator == first.end()) return "";
  return entityName(*creator);
}

std::string parentName(const Json& entity) {
  if (!entity.is_object()) return "";
  const auto decorations = entity.find("decorations");
  if (decorations == entity.end() || !decorations->is_object()) return "";
  const auto parent = decorations->find("parent");
  if (parent == decorations->end() || !parent->is_object()) return "";
  const auto parentEntity = parent->find("entity");
  if (parentEntity == parent->end()) return "";
  return entityName(*parentEntity);
}

std::string coverUrl(const Json& entity) {
  if (!entity.is_object()) return "";
  const auto decorations = entity.find("decorations");
  if (decorations == entity.end() || !decorations->is_object()) return "";
  const auto visual = decorations->find("visual_identity");
  if (visual == decorations->end() || !visual->is_object()) return "";
  const auto cover = visual->find("cover");
  if (cover == visual->end() || !cover->is_array() || cover->empty())
    return "";
  // Prefer the largest documented size present.
  static const char* kSizes[] = {"xlarge", "large", "default", "small"};
  for (const char* size : kSizes) {
    for (const auto& image : *cover) {
      if (image.is_object() && image.value("size", std::string()) == size)
        return image.value("url", std::string());
    }
  }
  const auto& first = cover->front();
  return first.is_object() ? first.value("url", std::string()) : "";
}

uint32_t entityDurationMs(const Json& entity) {
  if (!entity.is_object()) return 0;
  const auto decorations = entity.find("decorations");
  if (decorations == entity.end() || !decorations->is_object()) return 0;
  const auto playback = decorations->find("playback");
  if (playback == decorations->end() || !playback->is_object()) return 0;
  const auto duration = playback->find("duration_ms");
  if (duration == playback->end() || !duration->is_number()) return 0;
  const double value = duration->get<double>();
  if (value <= 0) return 0;
  return static_cast<uint32_t>(std::min(value, 4294967295.0));
}

void fillTrackFields(const Json& item, SoloistEvent& event) {
  if (!item.is_object()) return;
  event.trackUri = item.value("uri", std::string());
  event.trackName = entityName(item);
  event.artistName = firstCreatorName(item);
  event.albumName = parentName(item);
  event.imageUrl = coverUrl(item);
  event.durationMs = entityDurationMs(item);
}

void fillPosition(const Json& json, SoloistEvent& event) {
  const auto position = json.find("position");
  if (position == json.end() || !position->is_object()) return;
  const auto positionMs = position->find("position_ms");
  if (positionMs != position->end() && positionMs->is_number()) {
    const double value = positionMs->get<double>();
    event.positionMs =
        value <= 0 ? 0
                   : static_cast<uint32_t>(std::min(value, 4294967295.0));
    event.positionKnown = true;
  }
  const auto speed = position->find("speed");
  if (speed != position->end() && speed->is_number())
    event.positionSpeed = speed->get<double>();
}

void fillOptions(const Json& options, SoloistEvent& event) {
  if (!options.is_object()) return;
  const auto shuffle = options.find("shuffle");
  if (shuffle != options.end() && shuffle->is_boolean()) {
    event.shuffleKnown = true;
    event.shuffle = shuffle->get<bool>();
  }
  event.repeat = options.value("repeat", std::string());
}

}  // namespace

int audioKeyFailureCode(const std::vector<uint8_t>& payload) {
  // 4-byte sequence id + 2-byte big-endian error code.
  if (payload.size() < 6) return -1;
  return (static_cast<int>(payload[4]) << 8) | payload[5];
}

AudioKeyOutcome classifyAudioKeyResult(
    bool success, const std::vector<uint8_t>& payload) {
  if (success) return AudioKeyOutcome::Success;
  if (payload.empty()) return AudioKeyOutcome::TransientFailure;
  if (audioKeyFailureCode(payload) == 0x0001)
    return AudioKeyOutcome::AccountIncompatible;
  return AudioKeyOutcome::UnknownFailure;
}

BackendKind selectBackend(bool localIncompatible, bool soloistConfigured,
                          bool soloistPreferred) {
  if (soloistConfigured && (localIncompatible || soloistPreferred))
    return BackendKind::Soloist;
  if (localIncompatible) return BackendKind::BrowseOnly;
  return BackendKind::Local;
}

std::string incompatibleAccountMessage(bool soloistConfigured) {
  std::string message =
      "This Spotify account cannot play locally on the Switch: Spotify "
      "refuses native audio keys to newer accounts in clients like "
      "Switify. Browsing still works, and reinstalling or signing in "
      "again will not change this. Do not install the background overlay "
      "for local playback with this account.";
  message += soloistConfigured
                 ? " Playback is routed to your Soloist companion device, "
                   "where the audio will play."
                 : " Configure a Soloist companion in Settings to play "
                   "through another device, or use an older Premium "
                   "account for local playback.";
  return message;
}

bool validateSoloistHost(std::string& host, std::string& error) {
  const auto first = host.find_first_not_of(" \t\r\n");
  const auto last = host.find_last_not_of(" \t\r\n");
  host = first == std::string::npos
             ? ""
             : host.substr(first, last - first + 1);
  if (host.empty()) {
    error = "Enter the companion device's hostname or IP address";
    return false;
  }
  if (host.size() > 253) {
    error = "Hostname is too long";
    return false;
  }
  if (host.find("://") != std::string::npos ||
      host.find_first_of("/\\?#@ \t\r\n") != std::string::npos) {
    error = "Enter only a hostname or IP address, without a scheme or path";
    return false;
  }
  for (const unsigned char c : host) {
    if (!std::isalnum(c) && c != '.' && c != '-' && c != '_') {
      error = "Hostname may only contain letters, digits, dots, and hyphens";
      return false;
    }
  }
  if (host.front() == '.' || host.front() == '-' || host.back() == '.' ||
      host.find("..") != std::string::npos) {
    error = "That does not look like a valid hostname or IP address";
    return false;
  }
  error.clear();
  return true;
}

bool parseSoloistPort(const std::string& text, uint16_t& port,
                      std::string& error) {
  const auto first = text.find_first_not_of(" \t\r\n");
  const auto last = text.find_last_not_of(" \t\r\n");
  const std::string trimmed =
      first == std::string::npos ? "" : text.substr(first, last - first + 1);
  if (trimmed.empty() ||
      !std::all_of(trimmed.begin(), trimmed.end(),
                   [](unsigned char c) { return std::isdigit(c); })) {
    error = "Enter a port number between 1 and 65535";
    return false;
  }
  long value = 0;
  for (const char c : trimmed) {
    value = value * 10 + (c - '0');
    if (value > 65535) {
      error = "Enter a port number between 1 and 65535";
      return false;
    }
  }
  if (value == 0) {
    error = "Enter a port number between 1 and 65535";
    return false;
  }
  port = static_cast<uint16_t>(value);
  error.clear();
  return true;
}

std::string soloistGetAuthStateCommand() {
  return commandJson("get_auth_state");
}

std::string soloistGetStateCommand() { return commandJson("get_state"); }

std::string soloistGetQueueCommand(int limit) {
  if (limit < 0) limit = 0;
  return commandJson("get_queue", "limit", limit);
}

std::string soloistPlayCommand(const std::string& uri) {
  if (uri.empty()) return commandJson("play");
  return commandJson("play", "uri", uri);
}

std::string soloistPauseCommand() { return commandJson("pause"); }

std::string soloistSkipNextCommand() { return commandJson("skip_next"); }

std::string soloistSkipPrevCommand() { return commandJson("skip_prev"); }

std::string soloistSeekCommand(uint32_t positionMs) {
  return commandJson("seek", "position_ms", positionMs);
}

std::string soloistSetVolumeCommand(int volumePercent) {
  return commandJson("set_volume", "volume",
                     std::clamp(volumePercent, 0, 100));
}

std::string soloistSetShuffleCommand(bool enabled) {
  return commandJson("set_shuffle", "enabled", enabled);
}

std::vector<std::string> soloistSetRepeatCommands(const std::string& mode) {
  // Documented coordination order for the two repeat commands.
  if (mode == "track") {
    return {commandJson("set_repeat_context", "enabled", false),
            commandJson("set_repeat_track", "enabled", true)};
  }
  if (mode == "context") {
    return {commandJson("set_repeat_track", "enabled", false),
            commandJson("set_repeat_context", "enabled", true)};
  }
  return {commandJson("set_repeat_track", "enabled", false),
          commandJson("set_repeat_context", "enabled", false)};
}

std::string soloistAddToQueueCommand(const std::string& trackUri) {
  return commandJson("add_to_queue", "uri", trackUri);
}

std::string soloistActivateCommand() { return commandJson("activate"); }

bool parseSoloistEvent(const std::string& json, SoloistEvent& event,
                       std::string& error) {
  event = SoloistEvent{};
  Json parsed;
  try {
    parsed = Json::parse(json);
  } catch (const std::exception& parseError) {
    error = std::string("Invalid Soloist message: ") + parseError.what();
    return false;
  }
  if (!parsed.is_object() || !parsed.contains("type") ||
      !parsed["type"].is_string()) {
    error = "Soloist message has no event type";
    return false;
  }
  event.type = parsed["type"].get<std::string>();
  error.clear();

  if (event.type == "auth_state" || event.type == "device_changed") {
    const auto loggedIn = parsed.find("logged_in");
    if (loggedIn != parsed.end() && loggedIn->is_boolean()) {
      event.loggedInKnown = true;
      event.loggedIn = loggedIn->get<bool>();
    }
    const auto isActive = parsed.find("is_active");
    if (isActive != parsed.end() && isActive->is_boolean()) {
      event.isActiveKnown = true;
      event.isActive = isActive->get<bool>();
    }
    event.deviceName = parsed.value("device_name", std::string());
  } else if (event.type == "playback_state") {
    event.status = parsed.value("status", std::string());
    const auto item = parsed.find("item");
    if (item != parsed.end()) fillTrackFields(*item, event);
    const auto context = parsed.find("context");
    if (context != parsed.end() && context->is_object())
      event.contextUri = context->value("uri", std::string());
    fillPosition(parsed, event);
    const auto volume = parsed.find("volume");
    if (volume != parsed.end() && volume->is_number())
      event.volumePercent =
          std::clamp(static_cast<int>(volume->get<double>()), 0, 100);
    const auto isActive = parsed.find("is_active");
    if (isActive != parsed.end() && isActive->is_boolean()) {
      event.isActiveKnown = true;
      event.isActive = isActive->get<bool>();
    }
    const auto options = parsed.find("options");
    if (options != parsed.end()) fillOptions(*options, event);
  } else if (event.type == "track_changed") {
    const auto item = parsed.find("item");
    if (item != parsed.end()) fillTrackFields(*item, event);
  } else if (event.type == "context_changed") {
    const auto context = parsed.find("context");
    if (context != parsed.end() && context->is_object())
      event.contextUri = context->value("uri", std::string());
  } else if (event.type == "playback_changed") {
    event.status = parsed.value("status", std::string());
  } else if (event.type == "volume_changed") {
    const auto volume = parsed.find("volume");
    if (volume != parsed.end() && volume->is_number())
      event.volumePercent =
          std::clamp(static_cast<int>(volume->get<double>()), 0, 100);
  } else if (event.type == "options_changed") {
    const auto options = parsed.find("options");
    if (options != parsed.end()) fillOptions(*options, event);
  } else if (event.type == "position_sync") {
    fillPosition(parsed, event);
  } else if (event.type == "queue_changed") {
    const auto upcoming = parsed.find("upcoming");
    if (upcoming != parsed.end() && upcoming->is_array()) {
      for (const auto& entry : *upcoming) {
        if (!entry.is_object()) continue;
        const auto item = entry.find("item");
        if (item != entry.end() && item->is_object()) {
          const std::string uri = item->value("uri", std::string());
          if (!uri.empty()) event.upcomingUris.push_back(uri);
        }
      }
    }
  } else if (event.type == "command_result") {
    event.command = parsed.value("command", std::string());
  } else if (event.type == "error") {
    event.errorMessage = parsed.value("message", std::string());
  }
  // Unknown types are accepted with only `type` set (forward-compatible).
  return true;
}

}  // namespace swplayback
