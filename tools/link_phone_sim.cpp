// link-phone-sim — behaves like the phone's studio, for testing the desktop
// studio and the protocol without one:
//
//   link-phone-sim <pairing uri> <capture_dir> [--fps N] [--seconds N]
//                  [--name "My phone"] [--host ip[:port]] [--look file.json]
//
// Streams the capture in a loop at its recorded pace (--fps: one frame every
// 1/N s instead), at most two frames ahead of the desktop's acks, dropping
// frames rather than delaying them. Looks, libraries and deletions that arrive
// are printed. Every line typed on stdin is sent as a look message,
// {"id":…,"look":{…},"amount":1,"revision":1}, or as a library {"looks":[…]} or
// a deletion {"id":…}; --look sends one from a file at the start. Reconnects like the phone until --seconds have passed. Once a
// second and at the end: frames sent, dropped, and send → ack latency.
#include "link_client.h"
#include "makeup/capture.h"
#include <algorithm>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

using makeup::json;
namespace wire = makeup::wire;
using link_client::now_s;

static volatile std::sig_atomic_t g_stop = 0;

static void die(const std::string& m) {
    fprintf(stderr, "link-phone-sim: %s\n", m.c_str());
    exit(1);
}

static void print_latency(const char* label, std::vector<double> ms, int sent, int dropped, double seconds) {
    std::sort(ms.begin(), ms.end());
    auto at = [&](double q) { return ms.empty() ? 0.0 : ms[std::min(ms.size() - 1, (size_t)(q * (double)ms.size()))]; };
    printf("%s: %d frames, %.1f fps, %d dropped, latency median %.1f ms, p95 %.1f ms, max %.1f ms\n", label, sent,
           seconds > 0.0 ? sent / seconds : 0.0, dropped, at(0.5), at(0.95), ms.empty() ? 0.0 : ms.back());
    fflush(stdout);
}

static bool typed_message(const std::string& text, std::string& out) {
    json j;
    if (!wire::parse_object((const uint8_t*)text.data(), text.size(), j)) return false;
    if (wire::valid_library(j)) out = wire::encode(wire::Library, j);
    else if (j.size() == 1 && wire::valid_delete(j)) out = wire::encode(wire::Delete, j);
    else if (wire::valid_look(j)) out = wire::encode(wire::Look, j);
    else return false;
    return true;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <pairing uri> <capture_dir> [--fps N] [--seconds N] [--name name] "
                        "[--host ip[:port]] [--look file.json]\n", argv[0]);
        return 2;
    }
    wire::Pairing pair;
    if (!wire::from_uri(argv[1], pair)) die("not a pairing link");
    double fps = 0.0, seconds = 1e18;
    std::string name = "Simulated phone", first_look;
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        if (i + 1 >= argc) die("missing value for " + a);
        const std::string v = argv[++i];
        if (a == "--fps") fps = std::atof(v.c_str());
        else if (a == "--seconds") seconds = std::atof(v.c_str());
        else if (a == "--name") name = v;
        else if (a == "--host") {
            const size_t c = v.find(':');
            pair.hosts = {v.substr(0, c)};
            if (c != std::string::npos) pair.port = (uint16_t)std::atoi(v.c_str() + c + 1);
        } else if (a == "--look") {
            std::ifstream f(v);
            const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            if (!typed_message(text, first_look)) die(v + " is not a look message");
        } else die("unknown argument " + a);
    }
    std::string err;
    const auto cap = makeup::Capture::open(argv[2], &err);
    if (!cap) die(std::string(argv[2]) + ": " + err);
    const int count = (int)cap->frames().size();
    printf("%s: %d frames, %.1f s\n", argv[2], count, cap->seconds());

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, [](int) { g_stop = 1; });
    signal(SIGTERM, [](int) { g_stop = 1; });

    const double end = now_s() + seconds;
    std::vector<double> all_ms;
    int all_sent = 0, all_dropped = 0;
    double streaming = 0.0;
    bool stdin_open = true;
    std::string typed;
    json rec;
    std::vector<float> verts;
    std::vector<uint8_t> jpeg;

    while (!g_stop && now_s() < end) {
        link_client::Client c;
        if (!c.connect(pair)) {
            printf("can't connect: %s\n", c.error().c_str());
            fflush(stdout);
            std::this_thread::sleep_for(std::chrono::seconds(1));
            continue;
        }
        c.send(wire::encode(wire::Hello, json{{"v", 1}, {"app", "link-phone-sim"}, {"name", name}, {"device", name}}));
        if (!first_look.empty()) c.send(first_look);

        struct Flight { uint32_t n; double at; };
        std::deque<Flight> flying;
        std::vector<double> ms;
        const double start = now_s();
        double second = start, last_sent = start, last_heard = start;
        double due = start, clock_base = start;
        int i = 0, sent = 0, dropped = 0, second_sent = 0, second_dropped = 0;
        uint32_t n = 0;
        bool alive = true;
        while (alive && !g_stop && now_s() < end) {
            const double t = now_s();
            if (t >= due) {
                if (flying.size() < 2 && cap->read_raw(i, rec, verts, jpeg, &err)) {
                    const std::string msg = wire::encode_frame(rec, n, verts.data(), jpeg.data(), jpeg.size());
                    flying.push_back({n, now_s()});
                    alive = c.send(msg);
                    last_sent = now_s();
                    ++sent; ++second_sent;
                } else {
                    ++dropped; ++second_dropped;
                }
                ++n;
                if (++i == count) {
                    i = 0;
                    clock_base += cap->seconds();
                }
                due = fps > 0.0 ? start + n / fps : clock_base + cap->frames()[(size_t)i].t;
                if (!alive) break;
            }
            if (t - last_sent >= 2.0) {
                alive = c.send(wire::encode(wire::Ping, nullptr, 0));
                last_sent = t;
            }
            if (t - second >= 1.0) {
                print_latency("  last second", ms.size() > 30 ? std::vector<double>(ms.end() - 30, ms.end()) : ms,
                              second_sent, second_dropped, t - second);
                second = t;
                second_sent = second_dropped = 0;
            }
            if (stdin_open && link_client::wait_fd(0, POLLIN, 0.0)) {
                char buf[4096];
                const ssize_t r = ::read(0, buf, sizeof(buf));
                if (r <= 0) stdin_open = false;
                else typed.append(buf, (size_t)r);
                for (size_t nl; (nl = typed.find('\n')) != std::string::npos; typed.erase(0, nl + 1)) {
                    std::string msg;
                    if (!typed_message(typed.substr(0, nl), msg)) printf("not a message\n");
                    else alive = c.send(msg);
                }
            }
            wire::Message m;
            const auto r = c.receive(m, std::min(std::max(0.0, due - now_s()), 0.05));
            if (r == link_client::Client::Closed) alive = false;
            if (r == link_client::Client::Got) last_heard = now_s();
            if (now_s() - last_heard > 6.0) { printf("the desktop went silent\n"); alive = false; }
            if (r != link_client::Client::Got) continue;
            const std::string text(m.payload.begin(), m.payload.end());
            if (m.type == wire::Ack && m.payload.size() == 4) {
                uint32_t shown;
                std::memcpy(&shown, m.payload.data(), 4);
                while (!flying.empty() && flying.front().n <= shown) {
                    if (flying.front().n == shown) ms.push_back((now_s() - flying.front().at) * 1e3);
                    flying.pop_front();
                }
            } else if (m.type == wire::Hello) printf("connected: %s\n", text.c_str());
            else if (m.type == wire::Look) printf("look: %s\n", text.c_str());
            else if (m.type == wire::Library) printf("library: %s\n", text.c_str());
            else if (m.type == wire::Delete) printf("delete: %s\n", text.c_str());
            fflush(stdout);
        }
        if (!alive) printf("disconnected: %s\n", c.error().c_str());
        streaming += now_s() - start;
        all_sent += sent;
        all_dropped += dropped;
        all_ms.insert(all_ms.end(), ms.begin(), ms.end());
        if (!alive) std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    print_latency("total", all_ms, all_sent, all_dropped, streaming);
    return all_sent > 0 ? 0 : 1;
}
