#pragma once
// link.h — Studio Link, the desktop end (docs/MAKEUP.md "Studio Link").
//
// The phone connects over TLS and streams its camera; looks travel both ways.
// Every call here returns at once and is safe from any thread: a network
// thread owns the sockets, a second thread decodes pictures. Frames never
// queue up: the newest one wins, and the phone waits for ack() before it sends
// more than two ahead.
#include "capture.h"
#include "link_wire.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace makeup {

struct LinkOptions {
    uint16_t    port = wire::kPort;    // 0 picks a free one (tests)
    std::string name;                  // shown on the phone; default: the host name
    std::string key_file;              // default: <config>/pop-maker-studio/studio_link.json
    // Called from a link thread whenever there is something new to show, so a
    // UI that sleeps between events can wake up. Must not call back into Link.
    std::function<void()> wake;
    double handshake_s = 5.0;          // connect → hello
    double ping_s = 2.0;               // silence before a ping
    double dead_s = 6.0;               // silence before giving up on the phone
};

enum class LinkState { Off, Waiting, Connected };

struct LinkStatus {
    LinkState   state = LinkState::Off;
    std::string device;                // connected phone's name
    std::string message;               // what went wrong last, as a sentence; often ""
    // Something outside the app that probably keeps the phone from connecting,
    // and the command that fixes it ("" when there is none).
    std::string hint, hint_command;
    double   fps = 0.0;                // frames arriving
    double   latency_ms = 0.0;         // phone sends → ack(), median of recent frames
    uint64_t frames = 0;               // received on this connection
    uint64_t dropped = 0;              // never shown: skipped by the phone or here
    std::string recording;             // directory being recorded into, "" otherwise
    int      recorded = 0;             // frames in it so far
};

struct LinkPairing {
    std::string uri;                   // contains the key: show it, never log it
    int size = 0;                      // QR modules per side, without the quiet zone (4)
    std::vector<uint8_t> modules;      // size * size, 1 = dark, top row first
};

struct LinkFrame : StudioFrame {       // index = the phone's frame number
    uint64_t session = 0;
    double   received = 0.0;
    double   transfer = 0.0;
};
using LinkFramePtr = std::shared_ptr<const LinkFrame>;

struct LinkEvent {
    enum Kind { Connected, Disconnected, Look, Library, Deleted } kind = Connected;
    json data;   // Look: {id, look, amount, revision}; Library: {looks:[…]}; Deleted: {id}
};

class Link {
public:
    Link();
    ~Link();
    Link(const Link&) = delete;
    Link& operator=(const Link&) = delete;

    bool start(const LinkOptions& opt = {});   // false: status().message says why
    void stop();                               // closes everything and joins the threads
    LinkStatus status() const;

    // Null while off or without a network. A new pointer means new content
    // (another network, or a new key), so compare pointers to rebuild a texture.
    std::shared_ptr<const LinkPairing> pairing() const;
    void forget();                             // new key; the paired phone is dropped

    // The newest decoded frame, the same pointer until another arrives. Call
    // ack() once it is on screen: that is what lets the phone send the next.
    LinkFramePtr latest_frame();
    void ack(const LinkFrame& f);

    // Dropped when no phone is connected: send the library and the current look
    // on every Connected event. Looks are limited to 30 a second and the last
    // one always goes out; one that matches what the phone last sent or got is
    // skipped, so applying a received look does not echo it.
    void send_look(const std::string& id, const json& look, double amount, uint64_t revision);
    void send_library(const json& looks);      // [{id, look, modified}]
    void send_delete(const std::string& id);

    std::vector<LinkEvent> poll_events();      // in order; drain every UI frame

    // Records incoming frames as a capture until record_stop(), which returns
    // its directory ("" when nothing was recorded). The disk is written off
    // the caller's thread; a full disk ends the recording with a message.
    bool record_start(std::string* err);
    std::string record_stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace makeup
