// The conversation with the relay: who is online, who is talking, and when this walkie may talk.
// Plain C++ plus ArduinoJson, so it can be tested on a PC. See docs/PROTOCOL.md.
#pragma once
#include <ArduinoJson.h>
#include <functional>
#include <string>
#include <vector>

struct Peer {
  std::string id, name;
  bool online;
};

class Session {
public:
  enum class Talk {
    Idle,
    Requested,  // button pressed, waiting for the relay
    Talking,
    Blocked,  // refused or cut off: the button must be released first
  };

  std::function<void(const char *)> send;                  // send this text to the relay
  std::function<void()> speakerStarted, speakerStopped;    // someone else

  // Call when a connection opens or closes. The button latches, so one that is already pressed
  // must be released before it counts. Otherwise a forgotten walkie would talk by itself.
  void reset() {
    if (!speaker_.empty() && speakerStopped) speakerStopped();
    speaker_.clear();
    welcomed_ = false;
    talk_ = pressed_ ? Talk::Blocked : Talk::Idle;
    for (Peer &p : peers_) p.online = false;
  }

  void setButton(bool pressed) {
    if (pressed == pressed_) return;
    pressed_ = pressed;
    if (pressed) {
      if (!welcomed_) {
        talk_ = Talk::Blocked;
      } else if (talk_ == Talk::Idle) {
        talk_ = Talk::Requested;
        send("{\"type\":\"talk\"}");
      }
    } else {
      if (welcomed_ && (talk_ == Talk::Requested || talk_ == Talk::Talking)) send("{\"type\":\"release\"}");
      talk_ = Talk::Idle;
    }
  }

  void onText(const char *text, size_t size) {
    JsonDocument doc;
    if (deserializeJson(doc, text, size)) return;
    std::string type = doc["type"] | "";
    if (type == "welcome") {
      welcomed_ = true;
      id_ = doc["id"] | "";
      name_ = doc["name"] | "";
      setPeers(doc["peers"]);
      setSpeaker(doc["speaker"] | "");
    } else if (type == "presence") {
      setPeers(doc["peers"]);
    } else if (type == "granted") {
      // Ignored if the button was released in the meantime: the release is already on its way.
      if (talk_ == Talk::Requested) talk_ = Talk::Talking;
    } else if (type == "busy" || type == "revoked") {
      if (talk_ == Talk::Requested || talk_ == Talk::Talking) talk_ = Talk::Blocked;
    } else if (type == "talking") {
      setSpeaker(doc["id"] | "");
    } else if (type == "idle") {
      setSpeaker("");
    }
  }

  bool welcomed() const {
    return welcomed_;
  }
  Talk talk() const {
    return talk_;
  }
  const std::string &id() const {
    return id_;
  }
  const std::string &name() const {
    return name_;
  }
  const std::string &speaker() const {
    return speaker_;
  }
  const std::vector<Peer> &peers() const {
    return peers_;
  }

private:
  bool welcomed_ = false, pressed_ = false;
  Talk talk_ = Talk::Idle;
  std::string id_, name_, speaker_;
  std::vector<Peer> peers_;

  void setPeers(JsonArrayConst list) {
    peers_.clear();
    for (JsonObjectConst p : list) peers_.push_back({p["id"] | "", p["name"] | "", p["online"] | false});
  }

  void setSpeaker(const std::string &id) {
    bool was = !speaker_.empty(), is = !id.empty();
    speaker_ = id;
    if (was && !is && speakerStopped) speakerStopped();
    if (is && !was && speakerStarted) speakerStarted();
  }
};
