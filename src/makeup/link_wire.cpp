// link_wire.cpp — Studio Link framing, checks, pairing and TLS settings.
#include "link_wire.h"
#include "capture.h"     // kFaceFloats
#include <openssl/ssl.h>
#include <algorithm>
#include <cmath>
#include <cstring>

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "Studio Link sends little-endian integers and floats as they are in memory"
#endif

namespace makeup::wire {
namespace {

constexpr size_t kMeshBytes = (size_t)kFaceFloats * sizeof(float);
constexpr size_t kMaxFrameHead = 64u << 10;

uint32_t u32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}
void put_u32(std::string& s, uint32_t v) { s.append((const char*)&v, 4); }

// Ids name files in the looks folder on both sides.
bool valid_id(const json& m) {
    const auto it = m.find("id");
    if (it == m.end() || !it->is_string()) return false;
    const std::string& s = it->get_ref<const std::string&>();
    if (s.empty() || s.size() > 128 || s[0] == '.') return false;
    return std::all_of(s.begin(), s.end(), [](unsigned char c) { return c >= 0x20 && c != 0x7f && c != '/' && c != '\\'; });
}
bool has_number(const json& m, const char* key) {
    const auto it = m.find(key);
    return it != m.end() && it->is_number() && std::isfinite(it->get<double>());
}
bool has_object(const json& m, const char* key) {
    const auto it = m.find(key);
    return it != m.end() && it->is_object();
}

}  // namespace

size_t max_payload(uint8_t type) {
    switch (type) {
        case Hello:  return 4u << 10;
        case Look:   return 256u << 10;
        case Ack:    return 4;
        case Ping:   return 0;
        case Delete: return 1u << 10;
        default:     return kMaxPayload;
    }
}

uint8_t* Reader::dst(size_t& room) {
    static thread_local uint8_t sink[16384];   // unknown messages end here
    if (complete_) { room = 0; return sink; }
    if (head_have_ < sizeof(head_)) {
        room = sizeof(head_) - head_have_;
        return head_ + head_have_;
    }
    if (skip_) {
        room = std::min(sizeof(sink), len_ - have_);
        return sink;
    }
    // Reserved address space costs nothing until it is written; only the next
    // chunk is touched.
    room = std::min<size_t>(256u << 10, len_ - have_);
    if (payload_.size() < have_ + room) payload_.resize(have_ + room);
    return payload_.data() + have_;
}

bool Reader::advance(size_t n) {
    if (complete_ || n == 0) return n == 0;
    if (head_have_ < sizeof(head_)) {
        head_have_ += n;
        if (head_have_ < sizeof(head_)) return true;
        len_ = u32(head_ + 1);
        have_ = 0;
        const uint8_t type = head_[0];
        if (len_ > max_payload(type)) return false;
        skip_ = type < Hello || type > Delete;
        payload_.clear();
        if (!skip_) payload_.reserve(len_);
    } else {
        have_ += n;
    }
    if (have_ < len_) return true;
    if (skip_) head_have_ = 0;
    else complete_ = true;
    return true;
}

bool Reader::next(Message& out) {
    if (!complete_) return false;
    payload_.resize(len_);
    out.type = head_[0];
    out.payload = std::move(payload_);
    payload_ = {};
    complete_ = false;
    head_have_ = 0;
    return true;
}

std::string encode(uint8_t type, const void* payload, size_t n) {
    std::string s;
    s.reserve(5 + n);
    s += (char)type;
    put_u32(s, (uint32_t)n);
    if (n) s.append((const char*)payload, n);
    return s;
}
std::string encode(uint8_t type, const json& payload) {
    const std::string t = payload.dump(-1, ' ', false, json::error_handler_t::replace);
    return encode(type, t.data(), t.size());
}
std::string encode_ack(uint32_t n) { return encode(Ack, &n, 4); }

bool parse_object(const uint8_t* p, size_t n, json& out) {
    constexpr int kMaxDepth = 32;
    constexpr size_t kMaxValues = 400000;   // keeps 8 MiB of "[[],[],…" from becoming gigabytes
    int depth = 0;
    size_t values = 0;
    bool text = false;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t c = p[i];
        if (text) {
            if (c == '\\') ++i;
            else if (c == '"') text = false;
            continue;
        }
        if (c == '"') text = true;
        else if (c == '{' || c == '[') {
            ++values;
            if (++depth > kMaxDepth) return false;
        } else if (c == '}' || c == ']') --depth;
        else if (c == ',') ++values;
        if (values > kMaxValues) return false;
    }
    out = json::parse(p, p + n, nullptr, false);
    return out.is_object();
}

bool split_frame(const std::vector<uint8_t>& payload, FrameParts& out) {
    const uint8_t* p = payload.data();
    size_t left = payload.size();
    if (left < 4) return false;
    const size_t head = u32(p);
    p += 4; left -= 4;
    if (head > kMaxFrameHead || head > left || !parse_object(p, head, out.head)) return false;
    p += head; left -= head;
    if (left < 4) return false;
    const size_t mesh = u32(p);
    p += 4; left -= 4;
    if ((mesh != 0 && mesh != kMeshBytes) || mesh > left) return false;
    out.verts.resize(mesh / sizeof(float));
    if (mesh) std::memcpy(out.verts.data(), p, mesh);
    p += mesh; left -= mesh;
    if (left == 0) return false;
    const auto n = out.head.find("n");
    if (n == out.head.end() || !n->is_number_unsigned() || n->get<uint64_t>() > UINT32_MAX) return false;
    out.n = n->get<uint32_t>();
    out.jpeg_at = (size_t)(p - payload.data());
    return true;
}

std::string encode_frame(const json& head, uint32_t n, const float* verts,
                         const uint8_t* jpeg, size_t len) {
    json h = head;
    h["n"] = n;
    const std::string t = h.dump();
    const size_t mesh = verts ? kMeshBytes : 0;
    std::string s;
    s.reserve(5 + 8 + t.size() + mesh + len);
    s += (char)Frame;
    put_u32(s, (uint32_t)(8 + t.size() + mesh + len));
    put_u32(s, (uint32_t)t.size());
    s += t;
    put_u32(s, (uint32_t)mesh);
    if (verts) s.append((const char*)verts, mesh);
    s.append((const char*)jpeg, len);
    return s;
}

bool valid_look(const json& m) {
    if (!valid_id(m) || !has_object(m, "look") || !has_number(m, "amount")) return false;
    const double a = m["amount"].get<double>();
    const auto r = m.find("revision");
    return a >= 0.0 && a <= 2.0 && r != m.end() && r->is_number_unsigned();
}
bool valid_library(const json& m) {
    const auto it = m.find("looks");
    if (it == m.end() || !it->is_array()) return false;
    return std::all_of(it->begin(), it->end(), [](const json& l) {
        return l.is_object() && valid_id(l) && has_object(l, "look") && has_number(l, "modified");
    });
}
bool valid_delete(const json& m) { return valid_id(m); }

// ── Pairing ──────────────────────────────────────────────────────────────────

static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

std::string base64url(const uint8_t* p, size_t n) {
    std::string s;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < n; ++i) {
        acc = (acc << 8) | p[i];
        for (bits += 8; bits >= 6; bits -= 6) s += kB64[(acc >> (bits - 6)) & 63];
    }
    if (bits > 0) s += kB64[(acc << (6 - bits)) & 63];
    return s;
}
bool from_base64url(const std::string& s, std::vector<uint8_t>& out) {
    out.clear();
    uint32_t acc = 0;
    int bits = 0;
    for (char c : s) {
        const char* at = c ? std::strchr(kB64, c) : nullptr;
        if (!at) return false;
        acc = (acc << 6) | (uint32_t)(at - kB64);
        bits += 6;
        if (bits >= 8) { bits -= 8; out.push_back((uint8_t)(acc >> bits)); }
    }
    return true;
}
bool valid_pairing_id(const std::string& id) {
    return id.size() == 16 && std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

std::string to_uri(const Pairing& p) {
    std::string name, hosts;
    for (unsigned char c : p.name) {
        if (isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~') name += (char)c;
        else { char x[4]; snprintf(x, sizeof(x), "%%%02X", c); name += x; }
    }
    for (const auto& h : p.hosts) hosts += (hosts.empty() ? "" : ",") + h;
    return "popmaker://link?v=1&n=" + name + "&h=" + hosts + "&p=" + std::to_string(p.port) +
           "&i=" + p.id + "&k=" + base64url(p.key.data(), p.key.size());
}

bool from_uri(const std::string& uri, Pairing& out) {
    const std::string scheme = "popmaker://link?";
    if (uri.compare(0, scheme.size(), scheme) != 0) return false;
    out = Pairing{};
    out.port = 0;
    std::string version;
    for (size_t at = scheme.size(); at <= uri.size();) {
        const size_t end = std::min(uri.find('&', at), uri.size());
        const size_t eq = uri.find('=', at);
        if (eq == std::string::npos || eq >= end) return false;
        const std::string k = uri.substr(at, eq - at);
        std::string v;
        for (size_t i = eq + 1; i < end; ++i) {
            if (uri[i] != '%') { v += uri[i]; continue; }
            if (i + 2 >= end || !isxdigit((unsigned char)uri[i + 1]) || !isxdigit((unsigned char)uri[i + 2])) return false;
            v += (char)std::stoi(uri.substr(i + 1, 2), nullptr, 16);
            i += 2;
        }
        if (k == "v") version = v;
        else if (k == "n") out.name = v;
        else if (k == "p") {
            if (v.empty() || v.size() > 5 || v.find_first_not_of("0123456789") != std::string::npos) return false;
            const int port = std::stoi(v);
            if (port < 1 || port > 65535) return false;
            out.port = (uint16_t)port;
        } else if (k == "i") out.id = v;
        else if (k == "k") { if (!from_base64url(v, out.key)) return false; }
        else if (k == "h")
            for (size_t b = 0; b < v.size();) {
                const size_t c = std::min(v.find(',', b), v.size());
                if (c > b) out.hosts.push_back(v.substr(b, c - b));
                b = c + 1;
            }
        at = end + 1;
    }
    return version == "1" && out.port != 0 && !out.hosts.empty() && valid_pairing_id(out.id) && out.key.size() == 32;
}

SSL_CTX* new_tls_context(bool server) {
    SSL_CTX* c = SSL_CTX_new(server ? TLS_server_method() : TLS_client_method());
    if (!c) return nullptr;
    SSL_CTX_set_options(c, SSL_OP_NO_TICKET | SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION);
    SSL_CTX_set_session_cache_mode(c, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_mode(c, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER |
                            SSL_MODE_RELEASE_BUFFERS);
    if (SSL_CTX_set_min_proto_version(c, TLS1_2_VERSION) != 1 ||
        SSL_CTX_set_max_proto_version(c, TLS1_2_VERSION) != 1 ||
        SSL_CTX_set_cipher_list(c, "PSK-AES128-GCM-SHA256") != 1) {
        SSL_CTX_free(c);
        return nullptr;
    }
    return c;
}

}  // namespace makeup::wire
