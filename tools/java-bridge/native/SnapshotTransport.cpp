// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "SnapshotTransport.hpp"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <poll.h>
#include <sys/socket.h>

namespace spzr::java_bridge {
bool sendSnapshotFrame(int fd, const std::vector<std::uint8_t>& frame,
                       std::chrono::milliseconds timeout) noexcept {
    constexpr std::size_t kMaxFrame = 4 + 52 + 262144;
    if (fd < 0 || frame.size() < 20 || frame.size() > kMaxFrame ||
        timeout.count() <= 0 || timeout.count() > 30000) return false;
    const auto declared = (std::uint32_t(frame[0]) << 24) | (std::uint32_t(frame[1]) << 16) |
                          (std::uint32_t(frame[2]) << 8) | frame[3];
    if (declared != frame.size() - 4) return false;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::size_t offset = 0;
    while (offset < frame.size()) {
        const auto remaining = deadline - std::chrono::steady_clock::now();
        if (remaining <= std::chrono::steady_clock::duration::zero()) return false;
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count();
        const int wait = static_cast<int>(std::max<std::int64_t>(1, std::min<std::int64_t>(ms, INT_MAX)));
        pollfd pfd{fd, POLLOUT, 0};
        int ready = poll(&pfd, 1, wait);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
        if (!(pfd.revents & POLLOUT)) continue;
        const auto sent = send(fd, frame.data() + offset, frame.size() - offset,
                               MSG_DONTWAIT | MSG_NOSIGNAL);
        if (sent < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (sent <= 0) return false;
        offset += static_cast<std::size_t>(sent);
    }
    return true;
}
}
