#include "net/posix_stack.h"
#include "common/log.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <vector>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/resource.h>
#include <sys/socket.h>

namespace carplay {

namespace {
constexpr const char* kTag = "posixnet";

// A phone that leaves Wi-Fi range or the car does not say goodbye. There is no cable whose unplugging
// would tell us, so ask the kernel to: an idle peer is probed, unacknowledged data gives up as well.
void detect_vanished_peer(int fd) {
    const int on = 1, idle_s = 6, interval_s = 2, probes = 3, unacked_ms = 12000;
    ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
    ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle_s, sizeof(idle_s));
    ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval_s, sizeof(interval_s));
    ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &probes, sizeof(probes));
    ::setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &unacked_ms, sizeof(unacked_ms));
}

Ip6Endpoint ep_from_sin(const sockaddr_in& sin) {
    Ip6Endpoint ep;
    ep.port = ntohs(sin.sin_port);
    ep.addr[10] = 0xff;
    ep.addr[11] = 0xff;
    std::memcpy(&ep.addr[12], &sin.sin_addr.s_addr, 4);
    return ep;
}

bool sin_from_ep(const Ip6Endpoint& ep, sockaddr_in& sin) {
    if (!ep.is_v4_mapped()) return false;
    std::memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(ep.port);
    std::memcpy(&sin.sin_addr.s_addr, &ep.addr[12], 4);
    return true;
}
} // namespace

// ---------------- PosixTcpConn ----------------

PosixTcpConn::~PosixTcpConn() {
    if (fd_ >= 0) ::close(fd_);
}

void PosixTcpConn::set_callbacks(DataCb on_data, CloseCb on_close) {
    on_data_ = std::move(on_data);
    on_close_ = std::move(on_close);
}

void PosixTcpConn::close_now() {
    if (closed_) return;
    closed_ = true;
    auto hold = std::move(self_hold_); // the callback may drop the last other reference
    if (fd_ >= 0) {
        if (stack_) stack_->io_unregister(fd_);
        ::close(fd_);
        fd_ = -1;
    }
    tx_buf_.clear();
    if (on_close_) {
        auto cb = std::move(on_close_);
        on_close_ = nullptr;
        cb();
    }
}

void PosixTcpConn::flush_tx() {
    while (!tx_buf_.empty()) {
        ssize_t n = ::send(fd_, tx_buf_.data(), tx_buf_.size(), MSG_NOSIGNAL);
        if (n > 0) {
            tx_buf_.erase(tx_buf_.begin(), tx_buf_.begin() + n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else {
            LOGI(kTag, "send to %s failed: %s", remote_.str().c_str(), std::strerror(errno));
            close_now();
            return;
        }
    }
    bool want = !tx_buf_.empty();
    if (want != want_write_) {
        want_write_ = want;
        if (stack_) stack_->io_update(fd_, POLLIN | (want_write_ ? POLLOUT : 0));
    }
}

bool PosixTcpConn::send_now(const uint8_t* data, size_t len) {
    if (closed_ || fd_ < 0) return false;
    if (len == 0) return true;
    auto keep = self_hold_; // a failed send closes the connection
    tx_buf_.insert(tx_buf_.end(), data, data + len);
    flush_tx();
    return !closed_;
}

void PosixTcpConn::on_event(short revents) {
    auto keep = self_hold_; // stay alive through this dispatch
    (void)keep;
    if (revents & POLLOUT) {
        flush_tx();
        if (closed_) return;
    }
    if (revents & POLLIN) {
        uint8_t buf[16384];
        for (;;) {
            ssize_t n = ::recv(fd_, buf, sizeof(buf), 0);
            if (n > 0) {
                if (auto cb = on_data_) cb(buf, static_cast<size_t>(n)); // a copy: it may be replaced meanwhile
                if (closed_) return;
            } else if (n == 0) {
                close_now();
                return;
            } else if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else {
                LOGI(kTag, "lost %s: %s", remote_.str().c_str(), std::strerror(errno));
                close_now();
                return;
            }
        }
    }
    if (revents & (POLLERR | POLLHUP | POLLNVAL)) close_now();
}

// ---------------- PosixTcpServer ----------------

PosixTcpServer::~PosixTcpServer() {
    if (fd_ >= 0) ::close(fd_);
}

void PosixTcpServer::close_now() {
    auto keep = self_hold_;
    if (fd_ >= 0) {
        if (stack_) stack_->io_unregister(fd_);
        ::close(fd_);
        fd_ = -1;
    }
    self_hold_.reset();
    (void)keep;
}

void PosixTcpServer::on_event(short revents) {
    auto keep = self_hold_;
    (void)keep;
    if (!(revents & POLLIN)) return;
    while (fd_ >= 0) { // the accept callback may close this listener
        sockaddr_in peer{};
        socklen_t plen = sizeof(peer);
        int cfd = ::accept4(fd_, reinterpret_cast<sockaddr*>(&peer), &plen, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == EINTR) continue;
            break;
        }
        detect_vanished_peer(cfd);
        int one = 1;
        ::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        auto conn = std::make_shared<PosixTcpConn>();
        conn->stack_ = stack_;
        conn->fd_ = cfd;
        conn->remote_ = ep_from_sin(peer);
        conn->self_hold_ = conn;
        PosixTcpConn* raw = conn.get();
        stack_->io_register(cfd, POLLIN, [raw](short re) { raw->on_event(re); });
        if (auto cb = on_accept_) cb(conn);
    }
}

// ---------------- PosixUdpSocket ----------------

PosixUdpSocket::~PosixUdpSocket() {
    if (fd_ >= 0) ::close(fd_);
}

void PosixUdpSocket::close_now() {
    auto keep = self_hold_;
    if (fd_ >= 0) {
        if (stack_) stack_->io_unregister(fd_);
        ::close(fd_);
        fd_ = -1;
    }
    self_hold_.reset();
    (void)keep;
}

bool PosixUdpSocket::send_to_now(const Ip6Endpoint& dst, const uint8_t* data, size_t len) {
    if (fd_ < 0) return false;
    sockaddr_in sin{};
    if (!sin_from_ep(dst, sin)) return false;
    ssize_t n = ::sendto(fd_, data, len, MSG_NOSIGNAL,
                         reinterpret_cast<const sockaddr*>(&sin), sizeof(sin));
    return n == static_cast<ssize_t>(len);
}

void PosixUdpSocket::on_event(short revents) {
    auto keep = self_hold_;
    (void)keep;
    if (!(revents & POLLIN)) return;
    uint8_t buf[2048];
    for (;;) {
        sockaddr_in from{};
        socklen_t flen = sizeof(from);
        ssize_t n = ::recvfrom(fd_, buf, sizeof(buf), 0,
                               reinterpret_cast<sockaddr*>(&from), &flen);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (auto cb = on_recv_) cb(ep_from_sin(from), buf, static_cast<size_t>(n));
        if (fd_ < 0) break; // closed inside callback
    }
}

// ---------------- PosixNetStack ----------------

PosixNetStack::PosixNetStack(std::string bind_ip) : bind_ip_(std::move(bind_ip)) {}

PosixNetStack::~PosixNetStack() {
    stop();
}

void PosixNetStack::start() {
    if (running_.exchange(true)) return;
    int pipefd[2];
    if (::pipe2(pipefd, O_NONBLOCK | O_CLOEXEC) == 0) {
        wake_rd_ = pipefd[0];
        wake_wr_ = pipefd[1];
    }
    thread_ = std::thread([this] { io_loop(); });
}

void PosixNetStack::stop() {
    if (!running_.exchange(false)) return;
    wake();
    if (thread_.joinable()) thread_.join();
    if (wake_rd_ >= 0) { ::close(wake_rd_); wake_rd_ = -1; }
    if (wake_wr_ >= 0) { ::close(wake_wr_); wake_wr_ = -1; }
    fds_.clear();
}

void PosixNetStack::set_tick(std::function<void()> cb, uint64_t interval_ms) {
    tick_cb_ = std::move(cb);
    tick_interval_ms_ = interval_ms;
}

void PosixNetStack::wake() {
    if (wake_wr_ >= 0) {
        uint8_t b = 1;
        ssize_t r = ::write(wake_wr_, &b, 1);
        (void)r;
    }
}

void PosixNetStack::post(std::function<void()> fn) {
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        tasks_.push(std::move(fn));
    }
    wake();
}

void PosixNetStack::io_register(int fd, short events, std::function<void(short)> cb) {
    fds_[fd] = FdEntry{events, std::move(cb), ++next_gen_};
}

void PosixNetStack::io_update(int fd, short events) {
    auto it = fds_.find(fd);
    if (it != fds_.end()) it->second.events = events;
}

void PosixNetStack::io_unregister(int fd) {
    fds_.erase(fd);
}

void PosixNetStack::io_loop() {
    // Audio and video arrive here, like on the USB thread for the cable, and need the same priority.
    if (::setpriority(PRIO_PROCESS, 0, -8) != 0) LOGD(kTag, "no priority boost: %s", std::strerror(errno));
    last_tick_ms_ = now_ms();
    std::vector<pollfd> pfds;
    std::vector<uint64_t> gens; // of pfds
    while (running_.load()) {
        pfds.clear();
        gens.assign(1, 0);
        pfds.push_back(pollfd{wake_rd_, POLLIN, 0});
        for (const auto& kv : fds_) {
            pfds.push_back(pollfd{kv.first, kv.second.events, 0});
            gens.push_back(kv.second.gen);
        }
        int timeout = tick_interval_ms_ ? static_cast<int>(tick_interval_ms_) : 50;
        int n = ::poll(pfds.data(), pfds.size(), timeout);
        if (!running_.load()) break;

        if (n > 0 && (pfds[0].revents & POLLIN)) {
            uint8_t drain[256];
            while (::read(wake_rd_, drain, sizeof(drain)) > 0) {}
        }
        // Run posted tasks (may add/remove fds).
        for (;;) {
            std::function<void()> fn;
            {
                std::lock_guard<std::mutex> lk(q_mu_);
                if (tasks_.empty()) break;
                fn = std::move(tasks_.front());
                tasks_.pop();
            }
            fn();
        }
        // Dispatch socket events. A callback may erase fds (even itself), so
        // look each up again before calling and copy the callback. The number may also belong to
        // a newer socket by now, which these events are not about.
        if (n > 0) {
            for (size_t i = 1; i < pfds.size(); ++i) {
                if (pfds[i].revents == 0) continue;
                auto it = fds_.find(pfds[i].fd);
                if (it == fds_.end() || it->second.gen != gens[i]) continue;
                auto cb = it->second.cb;
                cb(pfds[i].revents);
            }
        }
        if (tick_cb_ && tick_interval_ms_) {
            uint64_t t = now_ms();
            if (t - last_tick_ms_ >= tick_interval_ms_) {
                last_tick_ms_ = t;
                tick_cb_();
            }
        }
    }
}

int PosixNetStack::bind_socket(int type, uint16_t& port) {
    int fd = ::socket(AF_INET, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        LOGE(kTag, "socket() failed: %s", std::strerror(errno));
        return -1;
    }
    if (type == SOCK_STREAM) { // for UDP it would let two of our own sockets share a port
        const int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    }
    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    if (::inet_pton(AF_INET, bind_ip_.c_str(), &sin.sin_addr) != 1) {
        LOGE(kTag, "not an IPv4 address: '%s'", bind_ip_.c_str());
        ::close(fd);
        return -1;
    }
    const int tries = port != 0 ? 1 : kPosixPortLast - kPosixPortFirst + 1;
    for (int i = 0; i < tries; ++i) {
        uint16_t p = port;
        if (p == 0) {
            p = next_port_;
            next_port_ = p >= kPosixPortLast ? kPosixPortFirst : static_cast<uint16_t>(p + 1);
        }
        sin.sin_port = htons(p);
        if (::bind(fd, reinterpret_cast<sockaddr*>(&sin), sizeof(sin)) == 0 &&
            (type != SOCK_STREAM || ::listen(fd, 8) == 0)) {
            port = p;
            return fd;
        }
        if (errno != EADDRINUSE) break;
    }
    LOGE(kTag, "bind(%s:%u) failed: %s", bind_ip_.c_str(), port, std::strerror(errno));
    ::close(fd);
    return -1;
}

std::shared_ptr<ITcpServer> PosixNetStack::listen_tcp(uint16_t port, ITcpServer::AcceptCb on_accept) {
    const int fd = bind_socket(SOCK_STREAM, port);
    if (fd < 0) return nullptr;
    auto srv = std::make_shared<PosixTcpServer>();
    srv->stack_ = this;
    srv->fd_ = fd;
    srv->local_port_ = port;
    srv->on_accept_ = std::move(on_accept);
    srv->self_hold_ = srv;
    PosixTcpServer* raw = srv.get();
    io_register(fd, POLLIN, [raw](short re) { raw->on_event(re); });
    LOGI(kTag, "TCP listening on %s:%u", bind_ip_.c_str(), port);
    return srv;
}

std::shared_ptr<IUdpSocket> PosixNetStack::bind_udp(uint16_t port, IUdpSocket::RecvCb on_recv) {
    const int fd = bind_socket(SOCK_DGRAM, port);
    if (fd < 0) return nullptr;
    // The microphone and the clock: ahead of everything else on the radio (DSCP EF, 802.11 voice queue).
    // IP_TOS changes the priority as well, so it comes first.
    const int tos = 0xb8, prio = 6;
    if (::setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos)) != 0 ||
        ::setsockopt(fd, SOL_SOCKET, SO_PRIORITY, &prio, sizeof(prio)) != 0) {
        LOGD(kTag, "no radio priority for UDP: %s", std::strerror(errno));
    }
    auto sock = std::make_shared<PosixUdpSocket>();
    sock->stack_ = this;
    sock->fd_ = fd;
    sock->local_port_ = port;
    sock->on_recv_ = std::move(on_recv);
    sock->self_hold_ = sock;
    PosixUdpSocket* raw = sock.get();
    io_register(fd, POLLIN, [raw](short re) { raw->on_event(re); });
    return sock;
}

} // namespace carplay
