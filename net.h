/*
 * net.h - Small TCP helpers shared by the peer program.
 * All sends handle partial writes; all reads handle data split across
 * TCP segments. Works on Linux and macOS.
 */
#ifndef NET_H
#define NET_H

#include <cstddef>
#include <string>

// Connects to ip:port, giving up after timeoutMs. Applies the same timeout to
// later reads/writes on the socket. Returns the socket fd or -1.
int connectTo(const std::string &ip, int port, int timeoutMs = 3000);

// Sends exactly len bytes. Returns false on error.
bool sendAll(int fd, const void *data, size_t len);
bool sendAll(int fd, const std::string &s);

// Reads one line ending in '\n' (newline not stored). False on error/EOF/too long.
bool recvLine(int fd, std::string &line, size_t maxLen = 1024);

// Reads exactly len bytes. False on error or early EOF.
bool recvExact(int fd, void *buf, size_t len);

// Reads until the peer closes the connection (or maxLen). False on error.
bool recvAll(int fd, std::string &out, size_t maxLen = 1 << 20);

// IP address of this machine as seen on the connection to ip:port
// (the address other peers can reach us at). "" on failure.
std::string localIpToward(const std::string &ip, int port);

#endif
