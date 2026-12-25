#pragma once
// The phone's end of Studio Link for tools: a small blocking TLS client.
#include "makeup/link_wire.h"
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <arpa/inet.h>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

namespace link_client {

namespace wire = makeup::wire;

inline double now_s() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Waits until fd is ready; false after `until` (now_s clock).
inline bool wait_fd(int fd, short events, double until) {
    for (;;) {
        const double left = until - now_s();
        pollfd p{fd, events, 0};
        const int n = ::poll(&p, 1, left <= 0.0 ? 0 : (int)(left * 1e3) + 1);
        if (n > 0) return true;
        if (n == 0 && left <= 0.0) return false;
        if (n < 0 && errno != EINTR) return false;
    }
}

inline int tcp_connect(const std::string& host, uint16_t port, double timeout_s, std::string* err = nullptr) {
    addrinfo hints{}, *found = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    if (const int e = getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &found)) {
        if (err) *err = host + ": " + gai_strerror(e);
        return -1;
    }
    int fd = ::socket(found->ai_family, SOCK_STREAM, 0);
    int e = errno;
    if (fd >= 0) {
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        e = ::connect(fd, found->ai_addr, found->ai_addrlen) == 0 ? 0 : errno;
        if (e == EINPROGRESS) {
            socklen_t n = sizeof(e);
            if (!wait_fd(fd, POLLOUT, now_s() + timeout_s)) e = ETIMEDOUT;
            else getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &n);
        }
    }
    freeaddrinfo(found);
    if (e == 0 && fd >= 0) {
        const int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        return fd;
    }
    if (fd >= 0) ::close(fd);
    if (err) *err = host + ": " + std::strerror(e);
    return -1;
}

class Client {
public:
    Client() = default;
    ~Client() { close(); }
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // Tries every host in the pairing. False leaves the reason in error().
    bool connect(const wire::Pairing& p, double timeout_s = 5.0) {
        close();
        for (const auto& h : p.hosts)
            if ((fd_ = tcp_connect(h, p.port, timeout_s, &error_)) >= 0) break;
        if (fd_ < 0) return false;
        pairing_ = p;
        ctx_ = wire::new_tls_context(false);
        SSL_CTX_set_psk_client_callback(ctx_, &Client::on_psk);
        ssl_ = SSL_new(ctx_);
        SSL_set_app_data(ssl_, this);
        SSL_set_fd(ssl_, fd_);
        const double until = now_s() + timeout_s;
        for (;;) {
            ERR_clear_error();
            const int r = SSL_connect(ssl_);
            if (r == 1) return true;
            if (!wait_for(r, until)) { close(); return false; }
        }
    }
    void close() {
        if (ssl_) SSL_free(ssl_);
        if (ctx_) SSL_CTX_free(ctx_);
        if (fd_ >= 0) ::close(fd_);
        ssl_ = nullptr; ctx_ = nullptr; fd_ = -1;
        in_ = {};
    }

    bool send(const std::string& m, double timeout_s = 10.0) {
        const double until = now_s() + timeout_s;
        for (size_t at = 0; ssl_ && at < m.size();) {
            size_t put = 0;
            ERR_clear_error();
            if (SSL_write_ex(ssl_, m.data() + at, m.size() - at, &put) == 1) at += put;
            else if (!wait_for(0, until)) return false;
        }
        return ssl_ != nullptr;
    }

    enum Result { Closed = -1, Nothing = 0, Got = 1 };
    Result receive(wire::Message& m, double timeout_s) {
        const double until = now_s() + timeout_s;
        while (ssl_) {
            if (in_.next(m)) return Got;
            size_t room = 0, got = 0;
            uint8_t* dst = in_.dst(room);
            ERR_clear_error();
            if (SSL_read_ex(ssl_, dst, room, &got) == 1) {
                if (!in_.advance(got)) { error_ = "malformed message"; return Closed; }
                continue;
            }
            const int e = SSL_get_error(ssl_, 0);
            if (e != SSL_ERROR_WANT_READ) { describe(e); return Closed; }
            if (!wait_fd(fd_, POLLIN, until)) return Nothing;
        }
        return Closed;
    }

    const std::string& error() const { return error_; }
    int fd() const { return fd_; }

private:
    static unsigned on_psk(SSL* ssl, const char*, char* id, unsigned max_id, unsigned char* psk, unsigned max_psk) {
        const wire::Pairing& p = ((Client*)SSL_get_app_data(ssl))->pairing_;
        if (p.id.size() + 1 > max_id || p.key.size() > max_psk) return 0;
        std::memcpy(id, p.id.c_str(), p.id.size() + 1);
        std::memcpy(psk, p.key.data(), p.key.size());
        return (unsigned)p.key.size();
    }
    bool wait_for(int r, double until) {
        const int e = SSL_get_error(ssl_, r);
        if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) { describe(e); return false; }
        if (wait_fd(fd_, e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, until)) return true;
        error_ = "timed out";
        return false;
    }
    void describe(int e) {
        const unsigned long code = ERR_peek_error();
        const char* why = code ? ERR_reason_error_string(code) : nullptr;
        error_ = why ? why : e == SSL_ERROR_SYSCALL && errno ? std::strerror(errno) : "connection closed";
    }

    int fd_ = -1;
    SSL_CTX* ctx_ = nullptr;
    SSL* ssl_ = nullptr;
    wire::Pairing pairing_;
    wire::Reader in_;
    std::string error_;
};

}  // namespace link_client
