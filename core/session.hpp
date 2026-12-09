// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "log.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/socket.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>

// Session beacon: the core's only link to userspace services. A launcher that
// follows bridge sessions exports a random endpoint and listens on the abstract
// socket named by it and the render node. Each bridged device holds one silent
// connection for its lifetime; closing it ends the session. The core never
// waits for, or reads from, the service. Address and variable keep their
// pre-0.4.0 form so an older installed service keeps working.
namespace muxlessSession {

inline constexpr const char *endpointVariable = "MUXLESS_VR_PROFILE_ENDPOINT";
inline constexpr size_t endpointLength = 32; // Hex of 128 random bits.

inline bool validEndpoint(const char *token) {
    return token && std::strlen(token) == endpointLength &&
           std::strspn(token, "0123456789abcdef") == endpointLength;
}

struct Address {
    sockaddr_un value{};
    socklen_t size{}; // 0: no valid endpoint in the environment.
};

inline Address address(dev_t device) {
    Address a;
    const char *token = std::getenv(endpointVariable);
    if (!validEndpoint(token))
        return a;
    a.value.sun_family = AF_UNIX;
    const int length = std::snprintf(a.value.sun_path + 1, sizeof(a.value.sun_path) - 1,
                                     "muxless-vr-profile-v2:%s:%u:%u", token, major(device), minor(device));
    a.size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + length);
    return a;
}

class Beacon {
public:
    Beacon() = default;
    Beacon(Beacon &&other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Beacon &operator=(Beacon &&other) noexcept {
        std::swap(fd_, other.fd_);
        return *this;
    }
    ~Beacon() {
        if (fd_ >= 0)
            close(fd_);
    }

    // Starts a session for a bridged device on this render node. Never blocks;
    // without an endpoint or a listening service the bridge runs as before.
    static Beacon start(dev_t renderNode) {
        Beacon beacon;
        const auto target = address(renderNode);
        if (!target.size) {
            muxlessLog::line("wmr-v3: session: no service endpoint; GPU power profile unchanged\n");
            return beacon;
        }
        const int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd < 0 || connect(fd, reinterpret_cast<const sockaddr *>(&target.value), target.size)) {
            muxlessLog::line("wmr-v3: session: service for render node %u:%u unavailable (%s)\n",
                             major(renderNode), minor(renderNode), std::strerror(errno));
            if (fd >= 0)
                close(fd);
            return beacon;
        }
        // Abstract names are visible to every user: only this user's service
        // (the helper drops to the user before serving) may hold the session.
        ucred peer{};
        socklen_t size = sizeof(peer);
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) || peer.uid != getuid()) {
            muxlessLog::line("wmr-v3: session: endpoint served by another user; GPU power profile unchanged\n");
            close(fd);
            return beacon;
        }
        beacon.fd_ = fd;
        muxlessLog::line("wmr-v3: session: started for render node %u:%u\n", major(renderNode), minor(renderNode));
        return beacon;
    }

private:
    int fd_{-1};
};

} // namespace muxlessSession
