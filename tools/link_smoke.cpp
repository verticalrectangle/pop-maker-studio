// link-smoke — Studio Link and capture tests (docs/MAKEUP.md "Studio Link"):
// framing and message fuzz, key and transport checks, connection lifecycle,
// look sync, and recording a capture and reading it back. Exit 0 = all hold.
//
//   link-smoke
//
// Or the desktop end without a window, acknowledging every frame as a studio
// would, for link-phone-sim and for a real phone:
//
//   link-smoke serve [--port N] [--key-file path] [--seconds N] [--assets dir]
//                    [--look file.json] [--record]
#include "link_client.h"
#include "makeup/capture.h"
#include "makeup/link.h"
#include "paths.h"
#include <turbojpeg.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <random>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

using makeup::json;
namespace wire = makeup::wire;
namespace fs = std::filesystem;
using link_client::Client;
using link_client::now_s;

static std::string g_tmp;

[[noreturn]] static void fail(const std::string& m) {
    fprintf(stderr, "link smoke: FAIL — %s\n", m.c_str());
    std::error_code ec;
    if (!g_tmp.empty()) fs::remove_all(g_tmp, ec);
    _exit(1);
}
static void expect(bool ok, const std::string& m) {
    if (!ok) fail(m);
}
static bool eventually(const std::function<bool()>& f, double seconds = 10.0) {
    for (const double until = now_s() + seconds; now_s() < until;) {
        if (f()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return f();
}

// ── Test material: a head-sized grid of points in front of a camera ──────────

struct Shot {
    json head;
    std::vector<float> verts;
    std::vector<uint8_t> jpeg;
};

static Shot make_shot(double t) {
    Shot s;
    constexpr int W = 96, H = 128;
    const json id = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    s.head = {{"t", t}, {"w", W}, {"h", H}, {"view", id},
              {"model", {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, -0.4, 1}},
              {"proj", {2, 0, 0, 0, 0, 1.5, 0, 0, 0, 0, -1, -1, 0, 0, -0.02, 0}},
              {"blend", json::array()}, {"light", {{"ambient", 980.5}, {"kelvin", 5100.0}}}};
    for (int i = 0; i < 52; ++i) s.head["blend"].push_back(i / 100.0);
    for (int i = 0; i < ARKIT_NPTS; ++i) {
        s.verts.push_back(-0.07f + 0.14f * (float)(i % 35) / 34.f);
        s.verts.push_back(-0.1f + 0.2f * (float)(i / 35) / 34.f);
        s.verts.push_back(0.01f * std::sin((float)i + (float)t));
    }
    std::vector<uint8_t> rgb((size_t)W * H * 3);
    for (size_t i = 0; i < rgb.size(); ++i) rgb[i] = (uint8_t)(i / 97 + (size_t)(t * 30.0));
    tjhandle tj = tjInitCompress();
    unsigned char* out = nullptr;
    unsigned long n = 0;
    if (tjCompress2(tj, rgb.data(), W, 0, H, TJPF_RGB, &out, &n, TJSAMP_420, 85, 0) != 0) fail("make a JPEG");
    s.jpeg.assign(out, out + n);
    tjFree(out);
    tjDestroy(tj);
    return s;
}
static std::string frame_msg(const Shot& s, uint32_t n) {
    return wire::encode_frame(s.head, n, s.verts.data(), s.jpeg.data(), s.jpeg.size());
}

// ── Wire format ──────────────────────────────────────────────────────────────

// Feeds bytes the way a socket delivers them. Returns false once malformed.
static bool feed(wire::Reader& r, const std::string& bytes, size_t step, std::vector<wire::Message>& out) {
    for (size_t at = 0; at < bytes.size();) {
        size_t room = 0;
        uint8_t* dst = r.dst(room);
        const size_t n = std::min({room, step, bytes.size() - at});
        expect(n > 0, "reader makes room");
        std::memcpy(dst, bytes.data() + at, n);
        at += n;
        if (!r.advance(n)) return false;
        for (wire::Message m; r.next(m);) out.push_back(std::move(m));
    }
    return true;
}

static void test_wire() {
    std::mt19937 rng(7);
    const Shot shot = make_shot(1.0);
    const std::string frame = frame_msg(shot, 5);
    const std::string unknown = wire::encode(200, std::string(70000, 'x').data(), 70000);
    const std::string stream = wire::encode(wire::Hello, json{{"v", 1}}) + unknown + frame +
                               wire::encode(wire::Ping, nullptr, 0) + wire::encode_ack(9);
    for (const size_t step : {(size_t)1, (size_t)3, (size_t)4096, stream.size()}) {
        wire::Reader r;
        std::vector<wire::Message> got;
        expect(feed(r, stream, step, got), "a valid stream is accepted");
        expect(got.size() == 4 && got[0].type == wire::Hello && got[1].type == wire::Frame &&
                   got[2].type == wire::Ping && got[3].type == wire::Ack,
               "messages arrive in order and unknown types are skipped");
        wire::FrameParts p;
        expect(wire::split_frame(got[1].payload, p) && p.n == 5 && p.verts == shot.verts &&
                   got[1].payload.size() - p.jpeg_at == shot.jpeg.size() &&
                   std::equal(shot.jpeg.begin(), shot.jpeg.end(), got[1].payload.begin() + (ptrdiff_t)p.jpeg_at),
               "a frame round-trips");
    }
    for (const uint8_t type : {1, 2, 3, 4, 5, 6, 7, 99}) {   // a claimed length over the limit
        std::string head(1, (char)type);
        const uint32_t n = (uint32_t)wire::max_payload(type) + 1;
        head.append((const char*)&n, 4);
        wire::Reader r;
        std::vector<wire::Message> got;
        expect(!feed(r, head, 5, got), "an oversized message is refused before its payload");
    }

    // Truncated and damaged frames: split_frame may refuse, never misread.
    const std::vector<uint8_t> payload(frame.begin() + 5, frame.end());
    wire::FrameParts p;
    for (size_t n = 0; n < payload.size() - shot.jpeg.size(); n += 1 + n / 50)
        expect(!wire::split_frame({payload.begin(), payload.begin() + (ptrdiff_t)n}, p), "a truncated frame is refused");
    ARKitFace3D face;
    for (int k = 0; k < 3000; ++k) {
        std::vector<uint8_t> bad = payload;
        const size_t head = std::min<size_t>(bad.size(), k % 2 ? 2048 : bad.size());
        for (int j = 0; j < 1 + k % 5; ++j) bad[rng() % head] = (uint8_t)rng();
        if (!wire::split_frame(bad, p)) continue;
        expect(p.jpeg_at < bad.size(), "the picture stays inside the message");
        if (makeup::face_from_record(p.head, p.verts.empty() ? nullptr : p.verts.data(), face, nullptr) && face.valid)
            for (const auto& v : face.verts)
                expect(std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]), "a face is finite");
        makeup::StudioFrame f;
        f.w = shot.head["w"]; f.h = shot.head["h"];
        makeup::decode_frame(bad.data() + p.jpeg_at, bad.size() - p.jpeg_at, f, nullptr);
    }
    for (int k = 0; k < 2000; ++k) {                          // noise
        std::string junk(1 + rng() % 400, '\0');
        for (char& c : junk) c = (char)rng();
        wire::Reader r;
        std::vector<wire::Message> got;
        feed(r, junk, 1 + rng() % 64, got);
        json j;
        wire::parse_object((const uint8_t*)junk.data(), junk.size(), j);
    }

    json j;
    auto parses = [&](const std::string& s) { return wire::parse_object((const uint8_t*)s.data(), s.size(), j); };
    expect(parses("{\"a\":[1,{\"b\":\"]]]]\"}]}"), "JSON parses");
    expect(!parses("[1]") && !parses("") && !parses("{\"a\":") && !parses("{\"a\":\"\xff\"}"), "other input is refused");
    expect(!parses("{\"a\":" + std::string(100000, '[') + std::string(100000, ']') + "}"), "deep JSON is refused");
    std::string wide = "{\"a\":[0";
    for (int i = 0; i < 500000; ++i) wide += ",0";
    expect(!parses(wide + "]}"), "huge JSON is refused");

    json rec = shot.head;
    auto accepted = [&] { return makeup::face_from_record(rec, shot.verts.data(), face, nullptr); };
    expect(accepted() && face.valid && face.has_blend && face.light.kelvin == 5100.f, "a face reads back");
    rec["w"] = 1e9;
    expect(!accepted(), "an absurd size is refused");
    rec = shot.head; rec["model"][0] = 1e300;
    expect(!accepted(), "an absurd matrix is refused");
    rec = shot.head; rec["model"][14] = 0.4;
    expect(accepted() && !face.valid, "a face behind the camera is not drawn");
    std::vector<float> nan = shot.verts;
    nan[100] = NAN;
    expect(!makeup::face_from_record(shot.head, nan.data(), face, nullptr), "NaN is refused");

    for (const char* id : {"", ".", "../x", "a/b", "a\\b"})
        expect(!wire::valid_delete({{"id", id}}), "an id that is not a file name is refused");
    expect(wire::valid_delete({{"id", "soft-glam 2"}}), "a normal id is accepted");
}

static void test_pairing_uri() {
    wire::Pairing p;
    p.name = "Alex & co=100%";
    p.hosts = {"192.168.1.5", "10.0.0.2"};
    p.id = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) p.key.push_back((uint8_t)(i * 37 + 200));
    wire::Pairing q;
    expect(wire::from_uri(wire::to_uri(p), q) && q.name == p.name && q.hosts == p.hosts && q.port == p.port &&
               q.id == p.id && q.key == p.key, "a pairing link round-trips");
    expect(wire::base64url((const uint8_t*)"\xfb\xff\x01", 3) == "-_8B", "base64url alphabet");
    for (const char* bad : {"", "https://x", "popmaker://link?", "popmaker://link?v=1", "popmaker://link?v=2&h=1.2.3.4&p=1&i=0123456789abcdef&k=AA",
                            "popmaker://link?v=1&n=%4&h=1.1.1.1&p=99999&i=0123456789abcdef&k=AA"})
        expect(!wire::from_uri(bad, q), "a broken link is refused");
}

// ── Server ───────────────────────────────────────────────────────────────────

struct Desk {
    makeup::Link link;
    makeup::LinkOptions opt;
    wire::Pairing pair;

    explicit Desk(const std::string& key = "key.json") {
        opt.port = 0;
        opt.key_file = g_tmp + "/" + key;
        opt.name = "Test desk";
        opt.handshake_s = 0.6;
        opt.ping_s = 0.2;
        opt.dead_s = 0.8;
        start();
    }
    void start() {
        expect(link.start(opt), "the server starts: " + link.status().message);
        read_pairing();
    }
    void read_pairing() {
        const auto p = link.pairing();
        // Without a network there is no link to show; the key file still has it.
        if (p) expect(wire::from_uri(p->uri, pair), "the pairing link parses");
        else fail("this test needs a network interface");
        pair.hosts = {"127.0.0.1"};
    }
    bool is(makeup::LinkState s) { return link.status().state == s; }
};

static std::string hello(const std::string& name = "Test phone") {
    return wire::encode(wire::Hello, json{{"v", 1}, {"app", "test"}, {"name", "x"}, {"device", name}});
}
static void join(Client& c, Desk& d, const std::string& name = "Test phone") {
    expect(c.connect(d.pair), "the phone connects: " + c.error());
    expect(c.send(hello(name)), "hello goes out");
    wire::Message m;
    expect(c.receive(m, 5.0) == Client::Got && m.type == wire::Hello, "the desktop says hello first");
    expect(json::parse(m.payload)["name"] == "Test desk", "with its name");
    expect(eventually([&] { return d.link.status().device == name; }), "the phone shows as connected");
}
// Next message that is not a ping.
static bool next(Client& c, wire::Message& m, double s = 5.0) {
    for (const double until = now_s() + s; now_s() < until;) {
        const auto r = c.receive(m, until - now_s());
        if (r == Client::Closed) return false;
        if (r == Client::Got && m.type != wire::Ping) return true;
    }
    return false;
}
static bool closes(Client& c, double s = 5.0) {
    wire::Message m;
    for (const double until = now_s() + s; now_s() < until;)
        if (c.receive(m, 0.1) == Client::Closed) return true;
    return false;
}

static void test_streaming() {
    Desk d;
    Client c;
    join(c, d);
    auto ev = d.link.poll_events();
    expect(ev.size() == 1 && ev[0].kind == makeup::LinkEvent::Connected, "one connected event");

    c.send(frame_msg(make_shot(1.0), 10));
    makeup::LinkFramePtr f;
    expect(eventually([&] { return (f = d.link.latest_frame()) != nullptr; }), "a frame arrives");
    expect(f->index == 10 && f->w == 96 && f->h == 128 && f->rgba && f->rgba[3] == 255 && f->face.valid, "decoded, with its face");
    d.link.ack(*f);
    wire::Message m;
    uint32_t n = 0;
    expect(next(c, m) && m.type == wire::Ack && m.payload.size() == 4, "an ack comes back");
    std::memcpy(&n, m.payload.data(), 4);
    expect(n == 10, "for that frame");

    // No face tracked: the picture still shows. A picture that cannot be
    // decoded is acknowledged, or the phone would wait for it forever.
    Shot bare = make_shot(2.0);
    c.send(wire::encode_frame({{"t", 2.0}, {"w", 96}, {"h", 128}}, 13, nullptr, bare.jpeg.data(), bare.jpeg.size()));
    expect(eventually([&] { f = d.link.latest_frame(); return f->index == 13; }), "a frame without a face arrives");
    expect(!f->face.valid, "without a face");
    expect(d.link.status().dropped == 2, "gaps in the numbering count as dropped");
    c.send(wire::encode_frame(bare.head, 14, bare.verts.data(), (const uint8_t*)"junk", 4));
    expect(next(c, m) && m.type == wire::Ack && m.payload[0] == 14, "a broken picture is acknowledged");
    expect(d.link.latest_frame()->index == 13, "and not shown");

    // The newest frame wins however slowly the studio looks.
    const Shot s = make_shot(3.0);
    for (uint32_t k = 20; k < 60; ++k) c.send(frame_msg(s, k));
    expect(eventually([&] { return d.link.latest_frame()->index == 59; }), "the newest frame wins");
    expect(d.link.status().frames == 43, "all frames were received");

    expect(c.send(wire::encode(77, "future", 6)) && c.send(frame_msg(s, 60)), "an unknown message type");
    expect(eventually([&] { return d.link.latest_frame()->index == 60; }), "is skipped");
    c.send(frame_msg(s, 60));
    expect(closes(c), "a repeated frame number closes the connection");
    expect(eventually([&] { return d.is(makeup::LinkState::Waiting); }) && !d.link.status().message.empty(), "with a reason");
}

static void test_looks() {
    Desk d;
    Client c;
    join(c, d);
    d.link.poll_events();
    const json look = {{"lips", {{"amount", 0.5}}}};
    // A drag: 200 edits in 400 ms go out at 30 Hz, the last one included.
    for (int i = 1; i <= 200; ++i) {
        json l = look;
        l["lips"]["amount"] = i;
        d.link.send_look("glam", l, 1.0, (uint64_t)i);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    int count = 0;
    json last = json::object();
    wire::Message m;
    while (last.value("revision", 0) != 200 && next(c, m)) { ++count; last = json::parse(m.payload); }
    expect(last.value("revision", 0) == 200 && last["look"]["lips"]["amount"] == 200, "the final value arrives");
    expect(count >= 5 && count <= 40, "drags are thinned to 30 Hz, got " + std::to_string(count));

    // Leaving a look sends its last edit before the new one.
    d.link.send_look("a", {{"x", 1}}, 1.0, 1);
    d.link.send_look("a", {{"x", 2}}, 1.0, 2);
    d.link.send_look("b", {{"x", 3}}, 1.0, 1);
    std::vector<std::string> order;
    while (order.empty() || order.back() != "b3") {
        expect(next(c, m), "looks arrive");
        const json j = json::parse(m.payload);
        order.push_back(j["id"].get<std::string>() + j["look"]["x"].dump());
    }
    expect(order.size() >= 2 && order[order.size() - 2] == "a2", "in order");

    // Received looks are not echoed, even through a 32-bit amount; an undo back to one is sent.
    c.send(wire::encode(wire::Look, json{{"id", "p"}, {"look", look}, {"amount", 0.8}, {"revision", 4}}));
    std::vector<makeup::LinkEvent> ev;
    expect(eventually([&] { ev = d.link.poll_events(); return !ev.empty(); }), "a look arrives");
    expect(ev[0].kind == makeup::LinkEvent::Look && ev[0].data["id"] == "p", "as sent");
    d.link.send_look("p", ev[0].data["look"], (double)0.8f, 9);
    d.link.send_look("p", {{"y", 1}}, 0.8, 10);
    expect(next(c, m) && json::parse(m.payload)["revision"] == 10, "a received look is not echoed");
    d.link.send_look("p", look, 0.8, 11);
    expect(next(c, m) && json::parse(m.payload)["revision"] == 11, "going back to it is an edit");

    c.send(wire::encode(wire::Library, json{{"looks", {{{"id", "u1"}, {"look", look}, {"modified", 1700000000}}}}}) +
           wire::encode(wire::Delete, json{{"id", "u0"}}));
    std::vector<makeup::LinkEvent> all;
    expect(eventually([&] {
        for (auto& e : d.link.poll_events()) all.push_back(std::move(e));
        return all.size() == 2;
    }) && all[0].kind == makeup::LinkEvent::Library && all[1].kind == makeup::LinkEvent::Deleted, "library and delete arrive");
    d.link.send_look("gone", look, 1.0, 1);
    d.link.send_look("gone", {{"z", 1}}, 1.0, 2);
    d.link.send_delete("gone");
    d.link.send_library(json::array({{{"id", "u1"}, {"look", look}, {"modified", 1}}}));
    int after = -1;
    while (next(c, m)) {
        if (m.type == wire::Delete) after = 0;
        else if (m.type == wire::Look && after >= 0) fail("an edit follows its look's deletion");
        else if (m.type == wire::Library) break;
    }
    expect(after == 0 && m.type == wire::Library, "delete, then library");
}

static void test_refusals() {
    Desk d;
    wire::Pairing wrong = d.pair;
    wrong.key[5] ^= 1;
    Client c;
    expect(!c.connect(wrong), "a wrong key is refused");
    expect(eventually([&] { return !d.link.status().message.empty(); }), "and explained");
    wrong = d.pair;
    wrong.id = "ffffffffffffffff";
    expect(!c.connect(wrong) && c.error().find("identity") != std::string::npos, "an unknown pairing id is refused by name");

    // Plain bytes instead of TLS.
    const int fd = link_client::tcp_connect("127.0.0.1", d.pair.port, 2.0);
    const std::string raw = hello() + frame_msg(make_shot(1.0), 1);
    (void)!::write(fd, raw.data(), raw.size());
    char buf[256];
    bool closed = false;
    for (const double until = now_s() + 3.0; !closed && link_client::wait_fd(fd, POLLIN, until);)
        closed = ::read(fd, buf, sizeof(buf)) <= 0;
    ::close(fd);
    expect(closed && d.is(makeup::LinkState::Waiting), "plaintext is refused");

    // Other TLS versions and ciphers.
    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    const int fd2 = link_client::tcp_connect("127.0.0.1", d.pair.port, 2.0);
    fcntl(fd2, F_SETFL, fcntl(fd2, F_GETFL) & ~O_NONBLOCK);
    SSL* ssl = SSL_new(ctx);
    SSL_set_fd(ssl, fd2);
    expect(SSL_connect(ssl) != 1, "TLS without the key is refused");
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    ::close(fd2);

    // Hostile openings after a good handshake.
    const std::string openings[] = {frame_msg(make_shot(1.0), 1), wire::encode(wire::Ping, nullptr, 0),
                                    wire::encode(wire::Hello, json{{"v", "1"}}), wire::encode(wire::Hello, json{{"v", 2}}),
                                    wire::encode(wire::Hello, "{", 1), std::string("\x01\xff\xff\xff\xff", 5)};
    for (const auto& o : openings) {
        Client h;
        expect(h.connect(d.pair) && h.send(o) && closes(h), "a bad first message closes the connection");
        expect(d.is(makeup::LinkState::Waiting), "and never counts as connected");
    }
    // And after hello.
    const std::string later[] = {hello(), wire::encode_ack(1), wire::encode(wire::Look, json{{"id", "x"}}),
                                 wire::encode(wire::Look, json{{"id", "../x"}, {"look", json::object()}, {"amount", 1}, {"revision", 1}}),
                                 wire::encode(wire::Library, json{{"looks", 3}}), wire::encode(wire::Delete, json::object()),
                                 wire::encode(wire::Frame, "abc", 3), std::string("\x06\x01\x00\x00\x00x", 6)};
    for (const auto& o : later) {
        Client h;
        join(h, d);
        h.send(o);
        expect(closes(h), "a malformed message closes the connection");
        expect(eventually([&] { return d.is(makeup::LinkState::Waiting); }), "and frees the seat");
    }
    std::mt19937 rng(11);
    for (int k = 0; k < 40; ++k) {
        Client h;
        join(h, d);
        std::string junk(1 + rng() % 5000, '\0');
        for (char& b : junk) b = (char)rng();
        h.send(junk);
    }
    Client ok;
    join(ok, d);
}

static void test_lifecycle() {
    Desk d;
    // Silent connections: closed on time, and never in the phone's way.
    std::vector<int> silent;
    for (int i = 0; i < 20; ++i) silent.push_back(link_client::tcp_connect("127.0.0.1", d.pair.port, 2.0));
    Client a;
    join(a, d, "First");
    const double t0 = now_s();
    for (const int fd : silent) {
        char b;
        expect(link_client::wait_fd(fd, POLLIN, t0 + 3.0) && ::read(fd, &b, 1) <= 0, "a silent connection is closed");
        ::close(fd);
    }

    // A second phone takes over at once.
    Client b;
    join(b, d, "Second");
    expect(closes(a), "a new connection replaces the old one");
    expect(d.link.status().device == "Second", "and stays");

    // Pings keep a quiet phone; silence loses it.
    wire::Message m;
    int pings = 0;
    for (const double until = now_s() + 1.6; now_s() < until;) {
        if (b.receive(m, 0.1) == Client::Got && m.type == wire::Ping) ++pings;
        b.send(wire::encode(wire::Ping, nullptr, 0));
    }
    expect(pings >= 4 && d.is(makeup::LinkState::Connected), "pings keep the connection");
    const double quiet = now_s();
    expect(eventually([&] { return d.is(makeup::LinkState::Waiting); }, 3.0), "a silent phone is given up");
    expect(now_s() - quiet > 0.5, "not too early");
    expect(d.link.status().message == "Lost the connection to Second.", "and named");

    // A phone that keeps talking but stops reading.
    Client c;
    join(c, d);
    const json big = json::array({{{"id", "x"}, {"look", {{"pad", std::string(4 << 20, 'x')}}}, {"modified", 1}}});
    std::atomic<bool> talk{true};
    std::thread talker([&] {
        while (talk && c.send(wire::encode(wire::Ping, nullptr, 0), 0.2)) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    });
    for (int i = 0; i < 20; ++i) d.link.send_library(big);
    const bool gone = eventually([&] { return d.is(makeup::LinkState::Waiting); }, 4.0);
    talk = false;
    talker.join();
    expect(gone, "a phone that stops reading is given up");

    // Forget: dropped now, and the old key is worthless.
    Client e;
    join(e, d);
    const wire::Pairing old = d.pair;
    d.link.forget();
    expect(closes(e), "forget drops the phone");
    expect(!e.connect(old), "the old key no longer works");
    d.read_pairing();
    expect(d.pair.key != old.key && d.pair.id != old.id, "forget makes a new key");
    join(e, d);

    // Closing is quick with a phone on the line, a silent connection and a frame in work.
    const int idle = link_client::tcp_connect("127.0.0.1", d.pair.port, 2.0);
    e.send(frame_msg(make_shot(1.0), 1));
    const double s0 = now_s();
    d.link.stop();
    expect(now_s() - s0 < 1.0, "stop does not hang");
    expect(d.is(makeup::LinkState::Off) && !d.link.pairing() && closes(e), "and closes everything");
    ::close(idle);
    const wire::Pairing before = d.pair;
    d.start();
    expect(d.pair.key == before.key && d.pair.id == before.id, "the key survives a restart");

    makeup::Link second;
    makeup::LinkOptions same = d.opt;
    same.port = d.pair.port;
    expect(!second.start(same) && second.status().state == makeup::LinkState::Off && !second.status().message.empty(),
           "a taken port is reported");
    struct stat st{};
    expect(stat(d.opt.key_file.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600, "the key file is private");
    d.link.stop();
    chmod(d.opt.key_file.c_str(), 0644);
    d.start();
    expect(d.pair.key != before.key, "a key others could read is replaced");
    const auto qr = d.link.pairing();
    expect(qr->size >= 21 && qr->modules.size() == (size_t)(qr->size * qr->size) && qr->modules[0] == 1, "there is a QR code");
}

// ── Captures ─────────────────────────────────────────────────────────────────

static void test_capture() {
    std::string err;
    std::vector<Shot> shots;
    std::string dir;
    {
        auto w = makeup::CaptureWriter::create(g_tmp + "/caps", &err);
        expect(w != nullptr, "a capture is created: " + err);
        dir = w->path();
        for (int i = 0; i < 24; ++i) {
            Shot s = make_shot(100.0 + i / 30.0);
            s.head["cond"] = i < 10 ? "lens" : "blink";
            s.head["settled"] = i % 10 > 2;
            s.head["n"] = i;
            s.head["evil"] = "dropped";
            expect(w->append(s.head, s.verts.data(), s.jpeg.data(), s.jpeg.size(), &err), "a frame is added: " + err);
            shots.push_back(std::move(s));
            if (i == 4) {
                const auto live = makeup::Capture::open(dir, &err);
                expect(live && live->frames().size() == 5, "it opens while recording");
            }
        }
    }
    {   // a recording cut off mid-line, and a line pointing outside the capture
        std::ofstream f(dir + "/frames.jsonl", std::ios::app);
        f << R"({"t":200,"img":"../../secret.jpg","verts":[]})" << "\n" << R"({"t":201,"w":96,"verts":[0.1,0.)";
    }
    auto c = makeup::Capture::open(dir, &err);
    expect(c != nullptr, "the capture reopens: " + err);
    expect(c->frames().size() == 24 && c->frames()[7].number == 7, "with every frame");
    expect(std::fabs(c->seconds() - 24.0 / 30.0) < 1e-6, "and its length");
    expect(c->conditions().size() == 2 && c->conditions()[1].name == "blink" && c->conditions()[1].first == 10 &&
               c->conditions()[1].last == 23 && c->frames()[3].settled && !c->frames()[2].settled, "and its steps");
    expect(c->frame_at(-1.0) == 0 && c->frame_at(5.4 / 30.0) == 5 && c->frame_at(99.0) == 23, "times map to frames");
    json rec;
    std::vector<float> v;
    std::vector<uint8_t> j;
    for (int i = 0; i < 24; ++i) {
        const Shot& s = shots[(size_t)i];
        expect(c->read_raw(i, rec, v, j, &err), "a frame reads back: " + err);
        expect(v == s.verts && j == s.jpeg, "bit for bit");
        for (const char* k : {"t", "w", "h", "model", "view", "proj", "blend", "light", "cond", "settled"})
            expect(rec[k] == s.head[k], std::string("with its ") + k);
        expect(!rec.contains("evil") && !rec.contains("n"), "and nothing undocumented");
    }
    for (int i = 0; i < 60; ++i) {
        const auto f = c->frame_wait(i % 24);
        expect(f && f->index == i % 24 && f->rgba && f->face.valid && f->t == shots[(size_t)(i % 24)].head["t"], "playback loops");
    }
    // Seeking around while the decoder works, then dropping the capture mid-decode.
    std::mt19937 rng(3);
    for (int i = 0; i < 400; ++i) {
        const int k = (int)(rng() % 24);
        const auto f = c->frame(k);
        expect(!f || f->index == k, "a seek never returns another frame");
    }
    expect(!c->frame(-1) && !c->frame(24), "out of range is nothing");
    c.reset();

    fs::remove(dir + "/f0003.jpg");
    { std::ofstream(dir + "/f0005.jpg") << "not a picture"; }
    c = makeup::Capture::open(dir, &err);
    expect(c->frames().size() == 23 && c->frames()[3].number == 4, "a missing picture is left out");
    expect(!c->frame_wait(4) && c->frame_wait(5), "a damaged picture does not stop playback");

    setenv("PMS_CAPTURE_DIR", (g_tmp + "/caps").c_str(), 1);
    const auto list = makeup::list_captures();
    const auto it = std::find_if(list.begin(), list.end(), [&](const auto& i) { return i.path == dir; });
    expect(it != list.end() && it->frames == 23 && it->recorded > 1700000000, "the capture is listed");
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    expect(makeup::capture_thumbnail(dir, 40, rgba, w, h) && w >= 40 && w < 96 && rgba.size() == (size_t)(w * h * 4), "with a thumbnail");
    expect(!makeup::Capture::open(g_tmp, &err) && !err.empty(), "a folder without a capture is refused");
    { auto w0 = makeup::CaptureWriter::create(g_tmp + "/caps", &err); dir = w0->path(); }
    expect(!fs::exists(dir), "an empty recording leaves nothing");
}

static void test_record_link() {
    Desk d;
    Client c;
    join(c, d);
    std::string err;
    expect(d.link.record_start(&err), "recording starts: " + err);
    std::vector<Shot> shots;
    for (uint32_t i = 0; i < 30; ++i) {
        shots.push_back(make_shot(i / 30.0));
        c.send(frame_msg(shots.back(), i));
        expect(eventually([&] { return d.link.status().recorded == (int)i + 1; }), "each frame is recorded");
    }
    const std::string dir = d.link.record_stop();
    expect(!dir.empty() && d.link.status().recording.empty(), "recording stops");
    const auto cap = makeup::Capture::open(dir, &err);
    expect(cap && cap->frames().size() == 30, "a recorded link opens as a capture");
    json rec;
    std::vector<float> v;
    std::vector<uint8_t> j;
    expect(cap->read_raw(29, rec, v, j, nullptr) && v == shots[29].verts && j == shots[29].jpeg, "with the phone's data");
}

// ── serve ────────────────────────────────────────────────────────────────────

static volatile std::sig_atomic_t g_stop = 0;

static int serve(int argc, char** argv) {
    makeup::LinkOptions opt;
    double seconds = 1e18;
    bool record = false;
    json look;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--record") { record = true; continue; }
        if (i + 1 >= argc) { fprintf(stderr, "missing value for %s\n", a.c_str()); return 2; }
        const std::string v = argv[++i];
        if (a == "--port") opt.port = (uint16_t)std::atoi(v.c_str());
        else if (a == "--key-file") opt.key_file = v;
        else if (a == "--seconds") seconds = std::atof(v.c_str());
        else if (a == "--assets") pms_set_asset_root(v);
        else if (a == "--look") {
            std::ifstream f(v);
            look = json::parse(f, nullptr, false);
            if (!wire::valid_look(look)) { fprintf(stderr, "%s is not a look message\n", v.c_str()); return 2; }
        } else { fprintf(stderr, "unknown argument %s\n", a.c_str()); return 2; }
    }
    signal(SIGINT, [](int) { g_stop = 1; });
    signal(SIGTERM, [](int) { g_stop = 1; });
    makeup::Link link;
    if (!link.start(opt)) { fprintf(stderr, "%s\n", link.status().message.c_str()); return 1; }
    std::string err;
    if (record && !link.record_start(&err)) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
    std::shared_ptr<const makeup::LinkPairing> shown;
    makeup::LinkFramePtr frame;
    int measured = 0, count = 0;
    std::vector<float> eyes;
    const double end = now_s() + seconds;
    for (double second = now_s(); !g_stop && now_s() < end;) {
        if (const auto p = link.pairing(); p != shown && p) {
            shown = p;
            printf("%s\n", p->uri.c_str());
            for (int y = -2; y < p->size + 2; y += 2) {      // two rows per line of text
                for (int x = -2; x < p->size + 2; ++x) {
                    auto dark = [&](int yy) {
                        return x >= 0 && yy >= 0 && x < p->size && yy < p->size && p->modules[(size_t)(yy * p->size + x)];
                    };
                    printf("%s", dark(y) ? (dark(y + 1) ? " " : "▄") : (dark(y + 1) ? "▀" : "█"));
                }
                printf("\n");
            }
        }
        if (const auto f = link.latest_frame(); f && f != frame) {
            frame = f;
            ++count;
            if (f->face.eyes.measured) { ++measured; eyes.push_back(f->face.eyes.det_ms); }
            link.ack(*f);
        }
        for (const auto& e : link.poll_events()) {
            static const char* kinds[] = {"connected", "disconnected", "look", "library", "deleted"};
            printf("%s %s\n", kinds[e.kind], e.data.is_null() ? "" : e.data.dump().c_str());
            if (e.kind == makeup::LinkEvent::Connected && look.is_object())
                link.send_look(look["id"], look["look"], look["amount"], look["revision"]);
        }
        if (now_s() - second >= 1.0) {
            second = now_s();
            const auto s = link.status();
            if (s.state == makeup::LinkState::Connected)
                printf("%s: %.1f fps, %.1f ms, %llu received, %llu dropped, %d shown, eyelids on %d\n", s.device.c_str(), s.fps,
                       s.latency_ms, (unsigned long long)s.frames, (unsigned long long)s.dropped, count, measured);
            else printf("waiting. %s\n%s\n%s\n", s.message.c_str(), s.hint.c_str(), s.hint_command.c_str());
        }
        fflush(stdout);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (record) printf("recorded %s\n", link.record_stop().c_str());
    std::sort(eyes.begin(), eyes.end());
    if (!eyes.empty()) printf("eyelid measurement: median %.1f ms\n", eyes[eyes.size() / 2]);
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "serve") return serve(argc, argv);
    signal(SIGPIPE, SIG_IGN);
    char tmp[] = "/tmp/link-smoke-XXXXXX";
    if (!mkdtemp(tmp)) fail("temporary folder");
    g_tmp = tmp;
    setenv("HOME", tmp, 1);            // nothing here may touch real recordings or keys
    setenv("XDG_CONFIG_HOME", tmp, 1);
    setenv("PMS_CAPTURE_DIR", (g_tmp + "/caps").c_str(), 1);
    const std::pair<const char*, void (*)()> tests[] = {
        {"wire format", test_wire}, {"pairing link", test_pairing_uri}, {"streaming", test_streaming},
        {"looks", test_looks}, {"refusals", test_refusals}, {"lifecycle", test_lifecycle},
        {"captures", test_capture}, {"recording", test_record_link}};
    for (const auto& [name, run] : tests) {
        const double t0 = now_s();
        run();
        printf("link smoke: %s ok (%.1f s)\n", name, now_s() - t0);
        fflush(stdout);
    }
    fs::remove_all(tmp);
    printf("link smoke: PASS\n");
    return 0;
}
