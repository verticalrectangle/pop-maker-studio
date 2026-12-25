// link.cpp — the Studio Link server (see link.h).
#include "link.h"
#include "qrcodegen.hpp"
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <ifaddrs.h>
#include <mutex>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>
#ifdef __linux__
#include <linux/tcp.h>     // tcpi_min_rtt; glibc's older copy lacks it
#else
#include <netinet/tcp.h>
#endif

namespace fs = std::filesystem;

namespace makeup {
namespace {

constexpr double kLookInterval = 1.0 / 30.0;
constexpr size_t kMaxPending = 8;                 // connections that have not said hello
constexpr size_t kMaxOutBytes = 32u << 20;        // a phone that stopped reading
constexpr size_t kMaxEvents = 256;                // a UI that stopped polling
constexpr size_t kMaxEventBytes = 32u << 20;
constexpr size_t kReadTurn = 2u << 20;            // bytes per connection before the others get a turn
constexpr size_t kRecordQueue = 8;

double now_s() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void prepare_fd(int fd) {
    fcntl(fd, F_SETFD, FD_CLOEXEC);               // the app starts ffmpeg and others
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

std::string host_name() {
    char buf[256] = {};
    if (gethostname(buf, sizeof(buf) - 1) != 0 || !buf[0]) return "Desktop";
    std::string n = buf;
    return n.substr(0, n.find('.'));
}

// A phone's name is shown as is: one line, bounded, cut between characters.
std::string display_name(const json& hello) {
    std::string raw;
    for (const char* k : {"device", "name"})
        if (raw.empty() && hello.contains(k) && hello[k].is_string()) raw = hello[k].get<std::string>();
    std::string s;
    for (unsigned char c : raw)
        if (c >= 0x20 && c != 0x7f) s += (char)c;
    if (s.size() > 64) {
        size_t n = 64;
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) --n;
        s.resize(n);
    }
    return s.empty() ? "Phone" : s;
}

// ── Local network ────────────────────────────────────────────────────────────

struct Address { std::string ip, subnet; int rank = 0; };

// IPv4 addresses a phone on the same network can reach, best first. VPN
// tunnels and the bridges of virtual machines and containers are left out.
std::vector<Address> lan_addresses() {
    std::vector<Address> v;
    ifaddrs* all = nullptr;
    if (getifaddrs(&all) != 0) return v;
    for (const ifaddrs* a = all; a; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || !a->ifa_netmask) continue;
        if (!(a->ifa_flags & IFF_UP) || !(a->ifa_flags & IFF_RUNNING)) continue;
        if (a->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) continue;
        const std::string name = a->ifa_name;
        bool is_virtual = false;
        for (const char* p : {"virbr", "docker", "br-", "veth", "vmnet", "vboxnet", "tun", "tap",
                              "wg", "zt", "tailscale", "podman", "cni", "lxc", "lxd", "utun", "bridge"})
            is_virtual |= name.compare(0, std::strlen(p), p) == 0;
        if (is_virtual) continue;
        const in_addr ip = ((const sockaddr_in*)a->ifa_addr)->sin_addr;
        const uint32_t mask = ((const sockaddr_in*)a->ifa_netmask)->sin_addr.s_addr;
        const uint32_t host = ntohl(ip.s_addr);
        Address out;
        char buf[INET_ADDRSTRLEN];
        out.ip = inet_ntop(AF_INET, &ip, buf, sizeof(buf));
        const in_addr net{ip.s_addr & mask};
        out.subnet = std::string(inet_ntop(AF_INET, &net, buf, sizeof(buf))) + "/" +
                     std::to_string(__builtin_popcount(mask));
        const bool private_net = (host >> 24) == 10 || (host >> 20) == 0xAC1 || (host >> 16) == 0xC0A8;
        const bool self_assigned = (host >> 16) == 0xA9FE;
        out.rank = self_assigned ? 2 : private_net ? 0 : 1;
        v.push_back(std::move(out));
    }
    freeifaddrs(all);
    std::stable_sort(v.begin(), v.end(), [](const Address& a, const Address& b) { return a.rank < b.rank; });
    if (v.size() > 4) v.resize(4);                // keeps the QR code easy to scan
    return v;
}

// The rules of a firewall are only readable by root, but whether one is on and
// refuses connections by default is not. That is as much as can be known here,
// so the wording stays at "may".
std::string firewall_command(uint16_t port, const std::string& subnet) {
    auto setting = [](const char* path, const std::string& key) {
        std::ifstream f(path);
        for (std::string line; std::getline(f, line);)
            if (line.compare(0, key.size() + 1, key + "=") == 0) {
                line.erase(0, key.size() + 1);
                line.erase(std::remove(line.begin(), line.end(), '"'), line.end());
                return line;
            }
        return std::string();
    };
    const std::string p = std::to_string(port);
    if (setting("/etc/ufw/ufw.conf", "ENABLED") == "yes" &&
        setting("/etc/default/ufw", "DEFAULT_INPUT_POLICY") != "ACCEPT")
        return "sudo ufw allow from " + subnet + " to any port " + p + " proto tcp";
    std::error_code ec;
    if (fs::exists("/sys/fs/cgroup/system.slice/firewalld.service", ec))
        return "sudo firewall-cmd --permanent --add-port=" + p + "/tcp && sudo firewall-cmd --reload";
    return {};
}

// ── Key file ─────────────────────────────────────────────────────────────────

struct Secret {
    std::string id;
    std::vector<uint8_t> key;
    bool reached = false;   // a phone got through from the network before: no firewall hint
};

std::string default_key_file() {
    const char* xdg = getenv("XDG_CONFIG_HOME");
    const char* home = getenv("HOME");
    const std::string base = (xdg && *xdg) ? std::string(xdg)
                             : home        ? std::string(home) + "/.config"
                                           : std::string("/tmp");
    return base + "/pop-maker-studio/studio_link.json";
}

bool new_secret(Secret& s) {
    uint8_t id[8];
    s.key.resize(32);
    if (RAND_bytes(id, sizeof(id)) != 1 || RAND_bytes(s.key.data(), (int)s.key.size()) != 1) return false;
    char hex[17];
    for (int i = 0; i < 8; ++i) snprintf(hex + i * 2, 3, "%02x", id[i]);
    s.id = hex;
    s.reached = false;
    return true;
}

bool load_secret(const std::string& path, Secret& s) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    char buf[1024];
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    struct stat st{};
    // A key others could read may already be known to them.
    const bool is_private = fstat(fd, &st) == 0 && (st.st_mode & 077) == 0;
    ::close(fd);
    if (n <= 0 || !is_private) return false;
    const json j = json::parse(buf, buf + n, nullptr, false);
    if (!j.is_object() || !j.contains("id") || !j["id"].is_string() || !j.contains("key") || !j["key"].is_string())
        return false;
    s.id = j["id"].get<std::string>();
    const auto r = j.find("reached");
    s.reached = r != j.end() && r->is_boolean() && r->get<bool>();
    return wire::valid_pairing_id(s.id) && wire::from_base64url(j["key"].get<std::string>(), s.key) &&
           s.key.size() == 32;
}

bool save_secret(const std::string& path, const Secret& s) {
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    const std::string tmp = path + ".new";
    ::unlink(tmp.c_str());
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    const std::string text = json{{"id", s.id}, {"key", wire::base64url(s.key.data(), s.key.size())},
                                  {"reached", s.reached}}.dump() + "\n";
    const bool ok = ::write(fd, text.data(), text.size()) == (ssize_t)text.size() && fsync(fd) == 0;
    ::close(fd);
    if (ok && std::rename(tmp.c_str(), path.c_str()) == 0) return true;
    ::unlink(tmp.c_str());
    return false;
}

}  // namespace

// ── Server ───────────────────────────────────────────────────────────────────

struct Link::Impl {
    struct Conn {
        Impl* owner = nullptr;
        int   fd = -1;
        SSL*  ssl = nullptr;
        bool  secure = false;          // TLS handshake done
        bool  wants_write = false;     // the handshake waits for room to send
        bool  more = false;            // stopped reading at kReadTurn
        bool  asked_key = false, old_key = false;
        bool  greeted = false;         // said hello: this is the phone
        bool  remote = false;          // came in over the network, not from this computer
        wire::Reader in;
        std::deque<std::string> out;
        size_t out_at = 0, out_bytes = 0;
        double opened = 0.0, last_rx = 0.0, last_tx = 0.0, stalled = 0.0, msg_start = 0.0;
        int64_t last_n = -1, ack_sent = -1;

        ~Conn() {
            if (ssl) {
                ERR_clear_error();
                if (secure) SSL_shutdown(ssl);    // best effort; the socket never blocks
                SSL_free(ssl);
                ERR_clear_error();
            }
            if (fd >= 0) ::close(fd);
        }
        void queue(std::string m) {
            if (out.empty()) stalled = now_s();
            out_bytes += m.size();
            out.push_back(std::move(m));
        }
    };
    struct Raw {
        std::shared_ptr<LinkFrame> frame;
        std::vector<uint8_t> payload;
        wire::FrameParts parts;
    };

    // Set by start(), then only read by the threads.
    LinkOptions opt;
    uint16_t port = 0;
    int      listen_fd = -1;
    int      wake_fd[2] = {-1, -1};
    SSL_CTX* ctx = nullptr;
    std::thread net, worker;

    // Network thread only.
    std::vector<std::unique_ptr<Conn>> pending;
    std::unique_ptr<Conn> phone;
    std::vector<Address> addresses;    // written with mu held, for forget()
    double addresses_at = -1e9, look_sent = -1e9;

    // Everything below is shared.
    mutable std::mutex mu;
    std::mutex key_file_mu;            // taken before mu
    std::condition_variable work;
    bool running = false, stopping = false, drop_all = false;
    Secret   secret;
    LinkStatus st;
    std::shared_ptr<const LinkPairing> pair;
    uint64_t session = 0;              // counts connections; current one while connected
    std::vector<LinkEvent> events;
    size_t   event_bytes = 0;
    std::deque<Raw> raw;               // received, not yet decoded
    LinkFramePtr latest;
    bool     latest_taken = false;
    std::deque<std::string> commands;  // library and delete messages, in order
    std::string look_id, look_msg;     // waiting for its turn at 30 Hz
    std::string synced;                // the look both sides show
    int64_t  ack_n = -1;
    std::deque<double> arrivals;       // the last two seconds
    std::deque<float>  latencies;
    float    rtt_ms = 0.f;

    std::mutex rec_mu;                 // taken before mu; held while a frame is written
    std::unique_ptr<CaptureWriter> writer;
    std::string recorded_dir;

    ~Impl() { stop(); }

    void wake_net() {
        const char b = 0;
        if (wake_fd[1] >= 0) (void)!::write(wake_fd[1], &b, 1);   // full pipe: already awake
    }
    void wake_ui() const { if (opt.wake) opt.wake(); }

    // ── Start and stop ───────────────────────────────────────────────────────
    bool fail(const std::string& why) {
        close_all();
        std::lock_guard<std::mutex> lk(mu);
        st = LinkStatus{};
        st.message = why;
        return false;
    }

    void close_all() {
        if (listen_fd >= 0) ::close(listen_fd);
        for (int& f : wake_fd) { if (f >= 0) ::close(f); f = -1; }
        if (ctx) SSL_CTX_free(ctx);
        listen_fd = -1;
        ctx = nullptr;
    }

    bool start(const LinkOptions& o) {
        stop();
        opt = o;
        if (opt.name.empty()) opt.name = host_name();
        if (opt.key_file.empty()) opt.key_file = default_key_file();
        {
            std::lock_guard<std::mutex> lk(mu);
            if (!load_secret(opt.key_file, secret) && (!new_secret(secret) || !save_secret(opt.key_file, secret)))
                secret.key.clear();
        }
        if (secret.key.empty()) return fail("The pairing key can't be saved. Check that your home folder has free space.");
        if (::pipe(wake_fd) != 0) return fail("The phone link can't start: too many files are open.");
        prepare_fd(wake_fd[0]);
        prepare_fd(wake_fd[1]);
        if (!(ctx = wire::new_tls_context(true))) return fail("This computer's OpenSSL doesn't support the phone link.");
        SSL_CTX_set_psk_server_callback(ctx, &Impl::on_psk);

        listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd < 0) return fail("This computer has no network.");
        prepare_fd(listen_fd);
        const int one = 1;
        setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        a.sin_port = htons(opt.port);
        if (::bind(listen_fd, (const sockaddr*)&a, sizeof(a)) != 0 || ::listen(listen_fd, 16) != 0)
            return fail(errno == EADDRINUSE
                            ? "The phone link is already open in another window of this app."
                            : std::string("The phone link can't start: ") + std::strerror(errno) + ".");
        socklen_t len = sizeof(a);
        getsockname(listen_fd, (sockaddr*)&a, &len);
        port = ntohs(a.sin_port);

        {
            std::lock_guard<std::mutex> lk(mu);
            st = LinkStatus{};
            st.state = LinkState::Waiting;
            running = true;
            stopping = drop_all = false;
        }
        addresses.clear();
        addresses_at = -1e9;
        refresh_addresses();
        net = std::thread([this] { net_main(); });
        worker = std::thread([this] { worker_main(); });
        return true;
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lk(mu);
            if (!running) { st = LinkStatus{}; return; }
            stopping = true;
        }
        work.notify_all();
        wake_net();
        net.join();
        worker.join();
        close_all();
        std::lock_guard<std::mutex> rec(rec_mu);
        std::lock_guard<std::mutex> lk(mu);
        running = false;
        st = LinkStatus{};
        pair.reset();
        latest.reset();
        raw.clear();
        events.clear();
        event_bytes = 0;
        writer.reset();
        reset_session();
    }

    void reset_session() {             // mu held
        commands.clear();
        look_id.clear();
        look_msg.clear();
        synced.clear();
        ack_n = -1;
        arrivals.clear();
        latencies.clear();
        rtt_ms = 0.f;
        st.device.clear();
        st.frames = st.dropped = 0;
    }

    // ── Pairing ──────────────────────────────────────────────────────────────
    void refresh_addresses() {         // network thread, or start() before it runs
        addresses_at = now_s();
        std::vector<Address> now = lan_addresses();
        const bool same = std::equal(now.begin(), now.end(), addresses.begin(), addresses.end(),
                                     [](const Address& a, const Address& b) { return a.ip == b.ip && a.subnet == b.subnet; });
        std::unique_lock<std::mutex> lk(mu);
        if (same && pair) return;
        addresses = std::move(now);
        update_pairing();
        lk.unlock();
        wake_ui();
    }

    void update_pairing() {            // mu held
        update_hint();
        if (addresses.empty()) { pair.reset(); return; }
        wire::Pairing p;
        p.name = opt.name;
        for (const auto& a : addresses) p.hosts.push_back(a.ip);
        p.port = port;
        p.id = secret.id;
        p.key = secret.key;
        auto out = std::make_shared<LinkPairing>();
        out->uri = wire::to_uri(p);
        const auto qr = qrcodegen::QrCode::encodeText(out->uri.c_str(), qrcodegen::QrCode::Ecc::MEDIUM);
        out->size = qr.getSize();
        out->modules.resize((size_t)out->size * (size_t)out->size);
        for (int y = 0; y < out->size; ++y)
            for (int x = 0; x < out->size; ++x)
                out->modules[(size_t)y * (size_t)out->size + (size_t)x] = qr.getModule(x, y);
        pair = std::move(out);
    }

    void update_hint() {               // mu held
        st.hint.clear();
        st.hint_command.clear();
        if (addresses.empty()) {
            st.hint = "This computer isn't on a network. Connect it to the same Wi-Fi or router as your phone.";
            return;
        }
        if (secret.reached) return;
        st.hint_command = firewall_command(port, addresses[0].subnet);
        if (!st.hint_command.empty())
            st.hint = "This computer's firewall may be blocking your phone. This command lets it in:";
    }

    static unsigned on_psk(SSL* ssl, const char* identity, unsigned char* psk, unsigned max) {
        Conn* c = (Conn*)SSL_get_app_data(ssl);
        std::lock_guard<std::mutex> lk(c->owner->mu);
        const Secret& s = c->owner->secret;
        c->asked_key = true;
        if (!identity || s.id != identity || s.key.size() > max) {
            c->old_key = true;
            return 0;                  // the phone gets "unknown PSK identity"
        }
        std::memcpy(psk, s.key.data(), s.key.size());
        return (unsigned)s.key.size();
    }

    // ── Network thread ───────────────────────────────────────────────────────
    void net_main() {
        sigset_t pipe_only;            // a phone that vanishes mid-write must not end the app
        sigemptyset(&pipe_only);
        sigaddset(&pipe_only, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &pipe_only, nullptr);

        std::vector<pollfd> fds;
        for (;;) {
            double timeout = 0.0;
            {
                std::lock_guard<std::mutex> lk(mu);
                if (stopping) break;
                if (drop_all) {
                    drop_all = false;
                    pending.clear();
                    disconnected("");
                }
            }
            const double t = now_s();
            if (t - addresses_at > 5.0) refresh_addresses();
            timeout = 5.0;
            if (phone) timeout = std::min(timeout, serve_phone(t));
            for (size_t i = 0; i < pending.size();) {
                const double left = pending[i]->opened + opt.handshake_s - t;
                if (left <= 0.0) { pending.erase(pending.begin() + (ptrdiff_t)i); continue; }
                timeout = std::min(timeout, pending[i]->more ? 0.0 : left);
                ++i;
            }

            fds.clear();
            fds.push_back({wake_fd[0], POLLIN, 0});
            fds.push_back({listen_fd, POLLIN, 0});
            if (phone) fds.push_back({phone->fd, (short)(POLLIN | (phone->out.empty() ? 0 : POLLOUT)), 0});
            const size_t first = fds.size();
            for (const auto& c : pending) fds.push_back({c->fd, (short)(c->wants_write ? POLLOUT : POLLIN), 0});
            const int n = ::poll(fds.data(), (nfds_t)fds.size(), (int)std::ceil(std::max(0.0, timeout) * 1e3));
            if (n < 0 && errno != EINTR) break;
            if (n < 0) continue;

            if (fds[0].revents) {
                char sink[64];
                while (::read(wake_fd[0], sink, sizeof(sink)) == (ssize_t)sizeof(sink)) {}
            }
            // The phone first: a finished handshake below may replace it.
            if (phone && (phone->more || (fds[2].revents & (POLLIN | POLLHUP | POLLERR)))) {
                std::string why;
                if (!receive(*phone, why)) {
                    std::lock_guard<std::mutex> lk(mu);
                    disconnected(why);
                }
            }
            for (size_t i = 0, f = first; f < fds.size(); ++f) {
                std::string why;
                const bool open = (!fds[f].revents && !pending[i]->more) || greet(*pending[i], why);
                if (open && !pending[i]->greeted) { ++i; continue; }
                std::unique_ptr<Conn> c = std::move(pending[i]);
                pending.erase(pending.begin() + (ptrdiff_t)i);
                if (c->greeted) phone = std::move(c);   // welcome() closed the previous one
                if (open) continue;
                if (phone && phone->greeted && !c) {
                    std::lock_guard<std::mutex> lk(mu);
                    disconnected(why);
                } else if (!why.empty()) {
                    note(why);
                }
            }
            if (fds[1].revents) accept_all();
        }
        pending.clear();
        phone.reset();
    }

    void accept_all() {
        for (int k = 0; k < 16; ++k) {
            sockaddr_in a{}, self{};
            socklen_t len = sizeof(a), self_len = sizeof(self);
#ifdef __linux__
            const int fd = ::accept4(listen_fd, (sockaddr*)&a, &len, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
            const int fd = ::accept(listen_fd, (sockaddr*)&a, &len);
            if (fd >= 0) prepare_fd(fd);
#endif
            if (fd < 0) return;
            const int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            auto c = std::make_unique<Conn>();
            c->owner = this;
            c->fd = fd;
            c->opened = c->last_rx = c->last_tx = now_s();
            c->remote = (ntohl(a.sin_addr.s_addr) >> 24) != 127 &&
                        getsockname(fd, (sockaddr*)&self, &self_len) == 0 &&
                        self.sin_addr.s_addr != a.sin_addr.s_addr;
            c->ssl = SSL_new(ctx);
            if (!c->ssl || SSL_set_fd(c->ssl, fd) != 1) continue;
            SSL_set_app_data(c->ssl, c.get());
            // Silent connections must not keep the phone out: the oldest one goes.
            if (pending.size() >= kMaxPending) pending.erase(pending.begin());
            pending.push_back(std::move(c));
        }
    }

    // Handshake, then the phone's hello. False: close the connection.
    bool greet(Conn& c, std::string& why) {
        if (!c.secure) {
            ERR_clear_error();
            const int r = SSL_accept(c.ssl);
            if (r != 1) {
                const int e = SSL_get_error(c.ssl, r);
                c.wants_write = e == SSL_ERROR_WANT_WRITE;
                if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) return true;
                // Known id but a failed handshake: the key itself is another one.
                if (c.old_key || (c.asked_key && e == SSL_ERROR_SSL))
                    why = "A phone tried to connect with an old code. Scan the new one on it.";
                return false;
            }
            c.secure = true;
            c.wants_write = false;
        }
        return receive(c, why);
    }

    // The first message. From here on this connection is the phone.
    bool welcome(Conn& c, const wire::Message& m, std::string& why) {
        json j;
        if (m.type != wire::Hello || !wire::parse_object(m.payload.data(), m.payload.size(), j)) return false;
        const auto v = j.find("v");
        if (v == j.end() || !v->is_number_integer()) return false;
        if (*v != wire::kVersion) {
            why = *v > wire::kVersion ? "The app on your phone is newer than this one. Update Pop Maker Studio here."
                                      : "The app on your phone is too old. Update it and try again.";
            return false;
        }
        c.greeted = true;
        c.queue(wire::encode(wire::Hello, json{{"v", wire::kVersion}, {"app", "pop-maker-studio"}, {"name", opt.name}}));
        phone.reset();
        bool first_time = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            reset_session();
            raw.clear();
            ++session;
            st.state = LinkState::Connected;
            st.device = display_name(j);
            st.message.clear();
            events.erase(std::remove_if(events.begin(), events.end(), [](const LinkEvent& e) {
                return e.kind == LinkEvent::Connected || e.kind == LinkEvent::Disconnected;
            }), events.end());
            events.push_back({LinkEvent::Connected, json()});
            first_time = c.remote && !secret.reached;
            if (first_time) {
                secret.reached = true;
                update_hint();
            }
        }
        if (first_time) save_current_secret();
        wake_ui();
        return true;
    }

    bool save_current_secret() {
        std::lock_guard<std::mutex> file(key_file_mu);
        Secret s;
        { std::lock_guard<std::mutex> lk(mu); s = secret; }
        return save_secret(opt.key_file, s);
    }

    void note(const std::string& text) {
        {
            std::lock_guard<std::mutex> lk(mu);
            if (st.state != LinkState::Waiting || st.message == text) return;
            st.message = text;
        }
        wake_ui();
    }

    void disconnected(const std::string& why) {   // mu held
        if (!phone) return;
        phone.reset();
        reset_session();
        raw.clear();
        st.state = LinkState::Waiting;
        st.message = why;
        events.push_back({LinkEvent::Disconnected, json()});
        wake_ui();
    }

    // Reads what has arrived and handles every whole message. False: close,
    // with the reason to show, if there is one.
    bool receive(Conn& c, std::string& why) {
        c.more = false;
        for (size_t turn = 0; turn < kReadTurn;) {
            size_t room = 0;
            uint8_t* dst = c.in.dst(room);
            const bool was_mid = c.in.mid_message();
            size_t got = 0;
            ERR_clear_error();
            if (SSL_read_ex(c.ssl, dst, room, &got) != 1) {
                const int e = SSL_get_error(c.ssl, 0);
                if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) return true;
                return false;          // the phone left
            }
            turn += got;
            c.last_rx = now_s();
            bool ok = c.in.advance(got);
            if (!was_mid) c.msg_start = c.last_rx;
            for (wire::Message m; ok && c.in.next(m);) ok = handle(c, m, why);
            if (!ok) {
                if (why.empty()) why = "The phone sent something this version can't read. Update the app on both.";
                return false;
            }
        }
        c.more = true;
        return true;
    }

    bool handle(Conn& c, wire::Message& m, std::string& why) {
        if (!c.greeted) return welcome(c, m, why);
        json j;
        switch (m.type) {
            case wire::Ping: return true;
            case wire::Frame: return on_frame(c, m);
            case wire::Look:
                return wire::parse_object(m.payload.data(), m.payload.size(), j) && wire::valid_look(j) &&
                       push_event(LinkEvent::Look, std::move(j), m.payload.size(), why);
            case wire::Library:
                return wire::parse_object(m.payload.data(), m.payload.size(), j) && wire::valid_library(j) &&
                       push_event(LinkEvent::Library, std::move(j), m.payload.size(), why);
            case wire::Delete:
                return wire::parse_object(m.payload.data(), m.payload.size(), j) && wire::valid_delete(j) &&
                       push_event(LinkEvent::Deleted, std::move(j), m.payload.size(), why);
            default: return false;     // a second hello, or an ack, which only the desktop sends
        }
    }

    static std::string look_key(const std::string& id, const json& look, double amount) {
        // Amounts pass through 32-bit floats in an editor; compare what it can show.
        return id + '\n' + std::to_string(std::lround(amount * 1000.0)) + '\n' +
               look.dump(-1, ' ', false, json::error_handler_t::replace);
    }

    bool push_event(LinkEvent::Kind kind, json data, size_t bytes, std::string& why) {
        std::lock_guard<std::mutex> lk(mu);
        if (kind == LinkEvent::Look) {
            synced = look_key(data["id"].get<std::string>(), data["look"], data["amount"].get<double>());
            look_id.clear();           // the phone wrote last
            look_msg.clear();
            if (!events.empty() && events.back().kind == kind && events.back().data["id"] == data["id"]) {
                events.back().data = std::move(data);
                return true;
            }
        }
        if (events.size() >= kMaxEvents || event_bytes + bytes > kMaxEventBytes) {
            why = "The phone sent more than this computer could take in.";
            return false;
        }
        event_bytes += bytes;
        events.push_back({kind, std::move(data)});
        wake_ui();
        return true;
    }

    bool on_frame(Conn& c, wire::Message& m) {
        Raw r;
        if (!wire::split_frame(m.payload, r.parts) || (int64_t)r.parts.n <= c.last_n) return false;
        auto f = std::make_shared<LinkFrame>();
        if (!face_from_record(r.parts.head, r.parts.verts.empty() ? nullptr : r.parts.verts.data(), f->face, nullptr))
            return false;
        f->index = r.parts.n;
        f->t = f->face.t;
        f->w = f->face.w;
        f->h = f->face.h;
        f->received = c.last_rx;
        f->transfer = c.last_rx - c.msg_start;
        const uint64_t skipped = c.last_n < 0 ? 0 : (uint64_t)(r.parts.n - c.last_n - 1);
        c.last_n = r.parts.n;
        r.frame = std::move(f);
        r.payload = std::move(m.payload);
        {
            std::lock_guard<std::mutex> lk(mu);
            r.frame->session = session;
            ++st.frames;
            st.dropped += skipped;
            arrivals.push_back(c.last_rx);
            while (arrivals.front() < c.last_rx - 2.0) arrivals.pop_front();
            raw.push_back(std::move(r));
            while (raw.size() > (st.recording.empty() ? 1 : kRecordQueue)) {
                raw.pop_front();
                ++st.dropped;
            }
        }
        work.notify_one();
        return true;
    }

    // Sends what is due and checks for silence. Returns how long the thread
    // may sleep; the phone may be gone afterwards.
    double serve_phone(double t) {
        Conn& c = *phone;
        double look_due = 1e9;
        {
            std::lock_guard<std::mutex> lk(mu);
            const bool silent = t - c.last_rx > opt.dead_s;
            if (silent || (!c.out.empty() && t - c.stalled > opt.dead_s) || c.out_bytes > kMaxOutBytes) {
                disconnected("Lost the connection to " + st.device + ".");
                return 5.0;
            }
            for (auto& m : commands) c.queue(std::move(m));
            commands.clear();
            if (c.out.size() < 4) {    // behind a slow network only the newest of these counts
                if (ack_n > c.ack_sent) {
                    c.queue(wire::encode_ack((uint32_t)ack_n));
                    c.ack_sent = ack_n;
                    rtt_ms = tcp_rtt_ms(c.fd);
                }
                if (!look_id.empty()) {
                    look_due = look_sent + kLookInterval - t;
                    if (look_due <= 0.0) {
                        c.queue(std::move(look_msg));
                        look_id.clear();
                        look_msg.clear();
                        look_sent = t;
                        look_due = 1e9;
                    }
                }
            }
        }
        if (c.out.empty() && t - c.last_tx >= opt.ping_s) c.queue(wire::encode(wire::Ping, nullptr, 0));
        if (!send(c)) {
            std::lock_guard<std::mutex> lk(mu);
            disconnected("Lost the connection to " + st.device + ".");
            return 5.0;
        }
        if (c.more) return 0.0;
        const double quiet = c.out.empty() ? c.last_tx + opt.ping_s : c.stalled + opt.dead_s;
        return std::max(0.0, std::min({look_due, quiet - t, c.last_rx + opt.dead_s - t + 1e-3}));
    }

    bool send(Conn& c) {
        while (!c.out.empty()) {
            const std::string& m = c.out.front();
            size_t put = 0;
            ERR_clear_error();
            if (SSL_write_ex(c.ssl, m.data() + c.out_at, m.size() - c.out_at, &put) != 1) {
                const int e = SSL_get_error(c.ssl, 0);
                return e == SSL_ERROR_WANT_WRITE || e == SSL_ERROR_WANT_READ;
            }
            c.last_tx = c.stalled = now_s();
            c.out_at += put;
            if (c.out_at < m.size()) continue;
            c.out_bytes -= m.size();
            c.out_at = 0;
            c.out.pop_front();
        }
        return true;
    }

    static float tcp_rtt_ms(int fd) {
#ifdef __linux__
        // The smoothed value counts the phone's delayed ACKs as distance.
        tcp_info i{};
        socklen_t n = sizeof(i);
        if (getsockopt(fd, IPPROTO_TCP, TCP_INFO, &i, &n) == 0) return (float)i.tcpi_min_rtt * 1e-3f;
#else
        (void)fd;
#endif
        return 0.f;
    }

    // ── Decoding thread ──────────────────────────────────────────────────────
    void worker_main() {
        for (;;) {
            std::deque<Raw> batch;
            {
                std::unique_lock<std::mutex> lk(mu);
                work.wait(lk, [&] { return stopping || !raw.empty(); });
                if (stopping) return;
                batch.swap(raw);
                st.dropped += batch.size() - 1;
            }
            Raw& r = batch.back();
            const bool ok = decode_frame(r.payload.data() + r.parts.jpeg_at, r.payload.size() - r.parts.jpeg_at,
                                         *r.frame, nullptr);
            {
                std::lock_guard<std::mutex> lk(mu);
                if (st.state == LinkState::Connected && r.frame->session == session) {
                    if (!ok) {             // it will never be shown; do not keep the phone waiting
                        ++st.dropped;
                        ack_n = std::max(ack_n, r.frame->index);
                    } else {
                        if (latest && latest->session == session && !latest_taken) ++st.dropped;
                        latest = std::move(r.frame);
                        latest_taken = false;
                    }
                }
            }
            if (ok) wake_ui();
            else wake_net();
            record(batch);                 // after showing it: the disk may be slow
        }
    }

    void record(const std::deque<Raw>& batch) {
        std::lock_guard<std::mutex> rec(rec_mu);
        std::string err;
        for (const Raw& r : batch) {
            if (!writer) return;
            if (r.parts.verts.empty()) continue;   // a capture is faces; its tools need every mesh
            if (writer->append(r.parts.head, r.parts.verts.data(), r.payload.data() + r.parts.jpeg_at,
                               r.payload.size() - r.parts.jpeg_at, &err)) {
                recorded_dir = writer->path();
                std::lock_guard<std::mutex> lk(mu);
                st.recorded = writer->frames();
            } else {
                writer.reset();
                std::lock_guard<std::mutex> lk(mu);
                st.recording.clear();
                st.message = err;
            }
        }
    }
};

// ── Public calls ─────────────────────────────────────────────────────────────

Link::Link() : impl_(std::make_unique<Impl>()) {}
Link::~Link() = default;

bool Link::start(const LinkOptions& opt) { return impl_->start(opt); }
void Link::stop() { impl_->stop(); }

LinkStatus Link::status() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    LinkStatus s = impl_->st;
    const auto& a = impl_->arrivals;
    if (a.size() > 1 && now_s() - a.back() < 1.0 && a.back() > a.front())
        s.fps = (double)(a.size() - 1) / std::max(a.back() - a.front(), 0.5);
    if (!impl_->latencies.empty()) {
        std::vector<float> v(impl_->latencies.begin(), impl_->latencies.end());
        std::nth_element(v.begin(), v.begin() + (ptrdiff_t)(v.size() / 2), v.end());
        s.latency_ms = v[v.size() / 2];
    }
    return s;
}

std::shared_ptr<const LinkPairing> Link::pairing() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->pair;
}

void Link::forget() {
    Impl& m = *impl_;
    if (m.opt.key_file.empty()) m.opt.key_file = default_key_file();
    Secret fresh;
    const bool made = new_secret(fresh);
    {
        std::lock_guard<std::mutex> lk(m.mu);
        if (made) m.secret = std::move(fresh);
        m.drop_all = true;
        if (m.running) m.update_pairing();
    }
    if (!made || !m.save_current_secret()) {
        std::lock_guard<std::mutex> lk(m.mu);
        m.st.message = "The new pairing key can't be saved. Check that your home folder has free space.";
    }
    m.wake_net();
}

LinkFramePtr Link::latest_frame() {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->latest_taken = true;
    return impl_->latest;
}

void Link::ack(const LinkFrame& f) {
    Impl& m = *impl_;
    {
        std::lock_guard<std::mutex> lk(m.mu);
        if (m.st.state != LinkState::Connected || f.session != m.session || f.index <= m.ack_n) return;
        m.ack_n = f.index;
        m.latencies.push_back((float)((now_s() - f.received + f.transfer) * 1e3) + m.rtt_ms * 0.5f);
        if (m.latencies.size() > 60) m.latencies.pop_front();
    }
    m.wake_net();
}

void Link::send_look(const std::string& id, const json& look, double amount, uint64_t revision) {
    Impl& m = *impl_;
    std::string key = Impl::look_key(id, look, amount);
    {
        std::lock_guard<std::mutex> lk(m.mu);
        if (m.st.state != LinkState::Connected || key == m.synced) return;
        // The last edit of the look being left must still arrive.
        if (!m.look_id.empty() && m.look_id != id) m.commands.push_back(std::move(m.look_msg));
        m.synced = std::move(key);
        m.look_id = id;
        m.look_msg = wire::encode(wire::Look, json{{"id", id}, {"look", look}, {"amount", amount}, {"revision", revision}});
    }
    m.wake_net();
}

void Link::send_library(const json& looks) {
    Impl& m = *impl_;
    std::string msg = wire::encode(wire::Library, json{{"looks", looks}});
    {
        std::lock_guard<std::mutex> lk(m.mu);
        if (m.st.state != LinkState::Connected) return;
        m.commands.push_back(std::move(msg));
    }
    m.wake_net();
}

void Link::send_delete(const std::string& id) {
    Impl& m = *impl_;
    {
        std::lock_guard<std::mutex> lk(m.mu);
        if (m.st.state != LinkState::Connected) return;
        if (m.look_id == id) {         // an edit arriving after the delete would bring it back
            m.look_id.clear();
            m.look_msg.clear();
        }
        m.commands.push_back(wire::encode(wire::Delete, json{{"id", id}}));
    }
    m.wake_net();
}

std::vector<LinkEvent> Link::poll_events() {
    std::vector<LinkEvent> out;
    std::lock_guard<std::mutex> lk(impl_->mu);
    out.swap(impl_->events);
    impl_->event_bytes = 0;
    return out;
}

bool Link::record_start(std::string* err) {
    Impl& m = *impl_;
    std::lock_guard<std::mutex> rec(m.rec_mu);
    if (m.writer) return true;
    m.recorded_dir.clear();
    m.writer = CaptureWriter::create(capture_roots().front(), err);
    if (!m.writer) return false;
    std::lock_guard<std::mutex> lk(m.mu);
    m.st.recording = m.writer->path();
    m.st.recorded = 0;
    return true;
}

std::string Link::record_stop() {
    Impl& m = *impl_;
    std::lock_guard<std::mutex> rec(m.rec_mu);
    m.writer.reset();
    std::lock_guard<std::mutex> lk(m.mu);
    m.st.recording.clear();
    return std::exchange(m.recorded_dir, {});
}

}  // namespace makeup
