#pragma once
// link_wire.h — Studio Link on the wire (docs/MAKEUP.md "Studio Link"):
// framing, message checks, the pairing URI and the TLS settings. No sockets
// and no threads, so the server, the phone simulator and the tests share it.
//
// Everything read here comes from the network. Lengths are checked before
// anything is allocated, memory grows only as bytes really arrive, and JSON is
// limited in depth and value count before it is parsed.
#include "json.hpp"
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

typedef struct ssl_ctx_st SSL_CTX;

namespace makeup::wire {

using json = nlohmann::json;

constexpr int      kVersion = 1;
constexpr uint16_t kPort = 47820;
constexpr size_t   kMaxPayload = 8u << 20;

enum Type : uint8_t { Hello = 1, Frame = 2, Look = 3, Library = 4, Ack = 5, Ping = 6, Delete = 7 };

struct Message {
    uint8_t type = 0;
    std::vector<uint8_t> payload;
};

// The largest payload a known type may carry; kMaxPayload for unknown types.
size_t max_payload(uint8_t type);

// Splits a byte stream into messages. Write up to `room` bytes at dst(), then
// call advance(); payloads land directly in the message, without a copy.
// Messages of unknown type are read past and never surface.
class Reader {
public:
    uint8_t* dst(size_t& room);
    bool advance(size_t n);        // false: malformed, close the connection
    bool next(Message& out);       // true when a whole message was moved out
    // True while a payload is only partly here.
    bool mid_message() const { return head_have_ == sizeof(head_) && !complete_; }

private:
    uint8_t head_[5] = {};
    size_t  head_have_ = 0;
    size_t  len_ = 0, have_ = 0;
    bool    skip_ = false, complete_ = false;
    std::vector<uint8_t> payload_;
};

std::string encode(uint8_t type, const void* payload, size_t n);
std::string encode(uint8_t type, const json& payload);
std::string encode_ack(uint32_t n);

// Parses a JSON object of bounded depth and size. False for anything else.
bool parse_object(const uint8_t* p, size_t n, json& out);

// A frame message taken apart. `verts` is empty when no face was tracked.
struct FrameParts {
    json     head;
    uint32_t n = 0;                // frame number
    std::vector<float> verts;
    size_t   jpeg_at = 0;          // offset of the JPEG in the payload
};
bool split_frame(const std::vector<uint8_t>& payload, FrameParts& out);
std::string encode_frame(const json& head, uint32_t n, const float* verts,   // null: no face
                         const uint8_t* jpeg, size_t len);

bool valid_look(const json& m);       // {id, look, amount, revision}
bool valid_library(const json& m);    // {looks:[{id, look, modified}]}
bool valid_delete(const json& m);     // {id}

// ── Pairing ──────────────────────────────────────────────────────────────────

struct Pairing {
    std::string name;                 // the desktop's name, shown on the phone
    std::vector<std::string> hosts;
    uint16_t    port = kPort;
    std::string id;                   // 16 hex digits, the PSK identity
    std::vector<uint8_t> key;         // 32 bytes
};
std::string to_uri(const Pairing& p);
bool from_uri(const std::string& uri, Pairing& out);
std::string base64url(const uint8_t* p, size_t n);
bool from_base64url(const std::string& s, std::vector<uint8_t>& out);
bool valid_pairing_id(const std::string& id);

// TLS 1.2, TLS_PSK_WITH_AES_128_GCM_SHA256 only; no tickets, session reuse or
// renegotiation, so a forgotten key stops working at once. The caller sets the
// PSK callback. Null when OpenSSL refuses the settings. Free with SSL_CTX_free.
SSL_CTX* new_tls_context(bool server);

}  // namespace makeup::wire
