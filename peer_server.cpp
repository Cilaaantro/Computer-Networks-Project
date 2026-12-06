/*
 * peer_server.cpp - The peer's server thread: answers chunk requests from
 * other peers. Adapted from Hieu Tran's standalone peer server (request
 * validation, thread per connection) and turned into a module of ./peer.
 *
 * Protocol (messages.h):
 *   request  <GET filename start end>\n   bytes [start, end), at most 1024
 *   reply    <REP data n>\n then n raw bytes
 *            <GET invalid>\n for a chunk over 1024 bytes, a bad range,
 *            a file we do not have, or bytes we have not downloaded yet.
 */
#include "messages.h"
#include "net.h"
#include "peer.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>

// Handles one request on an accepted connection.
static void handleClientRequest(int clientSocket) {
    std::string request;
    if (!recvLine(clientSocket, request, 512)) return;
    if (!request.empty() && request.back() == '\r') request.pop_back();

    char filename[256];
    unsigned long long start, end;
    char close;
    bool parsed = sscanf(request.c_str(), "<GET %255s %llu %llu%c", filename, &start, &end,
                         &close) == 4 && close == '>';

    std::string name = parsed ? filename : "";
    bool valid = parsed && end > start && end - start <= MAX_CHUNK &&
                 name.find('/') == std::string::npos && name.find("..") == std::string::npos;

    // Only serve bytes this peer actually has.
    uint64_t fileSize = 0;
    if (valid) {
        auto f = findFile(name);
        if (f) {
            std::lock_guard<std::mutex> lock(f->m);
            fileSize = f->size;
            valid = end <= f->size && (f->complete || holdsRange(*f, start, end));
        } else {
            valid = false;
        }
    }

    if (!valid) {
        sendAll(clientSocket, RESP_GET_FILE_CHUNK_FAILURE);
        if (parsed && end > start && end - start > MAX_CHUNK)
            logMsg("rejected request for %llu bytes of %s (limit %d) -> <GET invalid>",
                   end - start, filename, MAX_CHUNK);
        return;
    }

    // Read the chunk straight from its position in the shared file.
    std::string path = cfg.sharedFolder + "/" + name;
    int fd = open(path.c_str(), O_RDONLY);
    char buffer[MAX_CHUNK];
    size_t length = (size_t)(end - start);
    ssize_t got = fd >= 0 ? pread(fd, buffer, length, (off_t)start) : -1;
    if (fd >= 0) ::close(fd);
    if (got != (ssize_t)length || end > fileSize) {
        sendAll(clientSocket, RESP_GET_FILE_CHUNK_FAILURE);
        return;
    }

    char header[64];
    snprintf(header, sizeof header, RESP_PEER_GET_FILE_CHUNK_SUCCESS,
             (unsigned long long)length);
    if (sendAll(clientSocket, header, strlen(header))) sendAll(clientSocket, buffer, length);
}

// Accept loop: every connection is handed to its own detached thread.
static void acceptLoop(int serverSocket) {
    while (true) {
        int clientSocket = accept(serverSocket, nullptr, nullptr);
        if (clientSocket < 0) {
            if (errno != EINTR) perror("accept");
            continue;
        }
#ifdef SO_NOSIGPIPE
        int on = 1;
        setsockopt(clientSocket, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
        timeval io{10, 0};   // a stalled client cannot hold a thread forever
        setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO, &io, sizeof io);
        setsockopt(clientSocket, SOL_SOCKET, SO_SNDTIMEO, &io, sizeof io);

        std::thread([clientSocket]() {
            handleClientRequest(clientSocket);
            ::close(clientSocket);
        }).detach();
    }
}

bool startPeerServer() {
    int serverSocket = socket(AF_INET, SOCK_STREAM, 0);
    if (serverSocket < 0) {
        perror("socket");
        return false;
    }
    int on = 1;
    setsockopt(serverSocket, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)cfg.serverPort);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(serverSocket, (sockaddr *)&addr, sizeof addr) < 0) {
        logMsg("cannot listen on port %d: %s", cfg.serverPort, strerror(errno));
        ::close(serverSocket);
        return false;
    }
    if (listen(serverSocket, 64) < 0) {
        perror("listen");
        ::close(serverSocket);
        return false;
    }
    std::thread(acceptLoop, serverSocket).detach();
    logMsg("server thread listening on port %d, sharing folder \"%s\"", cfg.serverPort,
           cfg.sharedFolder.c_str());
    return true;
}
