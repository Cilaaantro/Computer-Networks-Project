/*
 * net.cpp - TCP helpers (see net.h). Based on the patterns in Beej's Guide to
 * Network Programming (https://beej.us/guide/bgnet/): sendall loop,
 * non-blocking connect with a timeout, getsockname for the local address.
 */
#include "net.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0   // macOS: SIGPIPE is ignored process-wide instead
#endif

int connectTo(const std::string &ip, int port, int timeoutMs) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) return -1;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    // Non-blocking connect so an unreachable host fails after timeoutMs
    // instead of the system default (over a minute).
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = connect(fd, (sockaddr *)&addr, sizeof addr);
    if (rc < 0 && errno != EINPROGRESS) { close(fd); return -1; }
    if (rc < 0) {
        fd_set wset;
        FD_ZERO(&wset);
        FD_SET(fd, &wset);
        timeval tv{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
        if (select(fd + 1, nullptr, &wset, nullptr, &tv) <= 0) { close(fd); return -1; }
        int err = 0;
        socklen_t len = sizeof err;
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
        if (err != 0) { close(fd); return -1; }
    }
    fcntl(fd, F_SETFL, flags);   // back to blocking

    // Timeouts for later reads and writes so a stalled peer cannot hang a thread.
    timeval io{timeoutMs / 1000 + 2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &io, sizeof io);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &io, sizeof io);
#ifdef SO_NOSIGPIPE
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
    return fd;
}

bool sendAll(int fd, const void *data, size_t len) {
    const char *p = static_cast<const char *>(data);
    while (len > 0) {
        ssize_t k = send(fd, p, len, MSG_NOSIGNAL);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return false;
        p += k;
        len -= (size_t)k;
    }
    return true;
}

bool sendAll(int fd, const std::string &s) { return sendAll(fd, s.data(), s.size()); }

bool recvLine(int fd, std::string &line, size_t maxLen) {
    line.clear();
    while (line.size() < maxLen) {
        char c;
        ssize_t k = recv(fd, &c, 1, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return false;
        if (c == '\n') return true;
        line += c;
    }
    return false;
}

bool recvExact(int fd, void *buf, size_t len) {
    char *p = static_cast<char *>(buf);
    while (len > 0) {
        ssize_t k = recv(fd, p, len, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return false;
        p += k;
        len -= (size_t)k;
    }
    return true;
}

bool recvAll(int fd, std::string &out, size_t maxLen) {
    out.clear();
    char buf[4096];
    while (out.size() < maxLen) {
        ssize_t k = recv(fd, buf, sizeof buf, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k < 0) return false;
        if (k == 0) return true;
        out.append(buf, (size_t)k);
    }
    return true;
}

std::string localIpToward(const std::string &ip, int port) {
    // A UDP "connect" sends no packets; it only makes the OS pick the local
    // interface/address it would use to reach ip:port.
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) return "";
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return "";
    if (connect(fd, (sockaddr *)&addr, sizeof addr) < 0) { close(fd); return ""; }
    sockaddr_in me{};
    socklen_t len = sizeof me;
    char out[INET_ADDRSTRLEN] = "";
    if (getsockname(fd, (sockaddr *)&me, &len) == 0)
        inet_ntop(AF_INET, &me.sin_addr, out, sizeof out);
    close(fd);
    return out;
}
