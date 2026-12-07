/*
 * tracker_client.cpp - Peer side of the peer <-> tracker protocol:
 * createtracker, updatetracker, REQ LIST and GET <file>.track.
 * Message formats come from messages.h and follow the project spec exactly.
 */
#include "messages.h"
#include "net.h"
#include "peer.h"

#include <cstdio>
#include <fstream>
#include <sstream>
#include <unistd.h>

std::string trackerRequest(const std::string &message) {
    int fd = connectTo(cfg.trackerIp, cfg.trackerPort);
    if (fd < 0) {
        logMsg("cannot reach tracker at %s:%d", cfg.trackerIp.c_str(), cfg.trackerPort);
        return "";
    }
    std::string reply;
    // The tracker answers one command per connection, then closes it.
    if (!sendAll(fd, message) || !recvAll(fd, reply)) reply.clear();
    close(fd);
    return reply;
}

// Removes the trailing newline for printing.
static std::string oneLine(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    return s;
}

bool createTracker(const std::string &filename, uint64_t size,
                   const std::string &description, const std::string &md5) {
    std::string desc = description.empty() ? "no_description" : description;
    for (char &c : desc)
        if (c == ' ' || c == '\t') c = '_';   // spaces would split the message fields

    char msg[1024];
    snprintf(msg, sizeof msg, REQ_CREATE_TRACKER, filename.c_str(),
             std::to_string(size).c_str(), desc.c_str(), md5.c_str(),
             cfg.myIp.c_str(), std::to_string(cfg.serverPort).c_str());
    std::string reply = trackerRequest(msg);

    logMsg("createtracker %s %llu %s %s %s %d -> %s", filename.c_str(),
           (unsigned long long)size, desc.c_str(), md5.c_str(), cfg.myIp.c_str(),
           cfg.serverPort, reply.empty() ? "(no reply)" : oneLine(reply).c_str());

    if (reply == RESP_CREATE_TRACKER_SUCCESS) return true;
    if (reply == RESP_CREATE_TRACKER_FILE_EXISTS) {
        // Tracker already lists the file (e.g. this peer restarted): register
        // as a holder of the whole file instead.
        return updateTracker(filename, 0, size);
    }
    return false;
}

bool updateTracker(const std::string &filename, uint64_t start, uint64_t end) {
    char msg[1024];
    snprintf(msg, sizeof msg, REQ_UPDATE_TRACKER, filename.c_str(),
             std::to_string(start).c_str(), std::to_string(end).c_str(),
             cfg.myIp.c_str(), std::to_string(cfg.serverPort).c_str());
    std::string reply = trackerRequest(msg);

    char expected[512];
    snprintf(expected, sizeof expected, RESP_UPDATE_TRACKER_SUCCESS, filename.c_str());
    bool ok = (reply == expected);
    if (!ok)
        logMsg("updatetracker %s %llu %llu failed: %s", filename.c_str(),
               (unsigned long long)start, (unsigned long long)end,
               reply.empty() ? "(no reply)" : oneLine(reply).c_str());
    return ok;
}

bool requestList(std::vector<TrackerFile> &files) {
    files.clear();
    logMsg("List");
    std::string reply = trackerRequest(REQ_LIST_TRACKERS);
    std::istringstream in(reply);
    std::string line;
    int expected = -1;
    bool ended = false;
    while (std::getline(in, line)) {
        if (sscanf(line.c_str(), "<REP LIST %d>", &expected) == 1) continue;
        if (line == "<REP LIST END>") { ended = true; break; }
        int index;
        char name[256], md5[64];
        unsigned long long size;
        if (sscanf(line.c_str(), "<%d %255s %llu %63[^>]>", &index, name, &size, md5) == 4) {
            TrackerFile t;
            t.filename = name;
            t.filesize = size;
            t.md5 = md5;
            files.push_back(t);
        }
    }
    if (!ended || expected != (int)files.size()) {
        logMsg("LIST reply was incomplete");
        return false;
    }
    std::string names;
    for (auto &t : files) names += " " + t.filename;
    logMsg("List returned %d file(s):%s", expected, names.c_str());
    return true;
}

bool requestTracker(const std::string &filename, TrackerFile &out, bool quiet) {
    std::string trackName = filename + ".track";
    if (!quiet) logMsg("Get %s", trackName.c_str());

    // Spec format, including the space before '>'.
    std::string reply = trackerRequest("<GET " + trackName + " >\n");

    const std::string begin = RESP_GET_TRACKER_BEGIN;
    size_t b = reply.find(begin);
    size_t e = reply.find("<REP GET END ");
    if (b == std::string::npos || e == std::string::npos || e < b) {
        logMsg("GET %s failed: %s", trackName.c_str(),
               reply.empty() ? "(no reply)" : oneLine(reply).c_str());
        return false;
    }
    std::string content = reply.substr(b + begin.size(), e - b - begin.size());
    char endMd5[64] = "";
    sscanf(reply.c_str() + e, "<REP GET END %63[^>]>", endMd5);

    // The spec wraps the content as <tracker_file_content >; accept it with or
    // without that wrapper.
    if (content.size() >= 2 && content.front() == '<' && content.back() == '\n' &&
        content[content.size() - 2] == '>')
        content = content.substr(1, content.size() - 3) + "\n";

    // Verify: the MD5 in the END line must match the MD5 field in the content.
    if (!parseTrackerFile(content, out) || out.md5 != endMd5) {
        logMsg("GET %s: MD5 check failed (tracker data discarded)", trackName.c_str());
        return false;
    }

    // Save to the local tracker cache.
    std::ofstream f(cfg.cacheFolder + "/" + trackName, std::ios::trunc);
    f << content;
    if (!f) {
        logMsg("could not save %s to %s/", trackName.c_str(), cfg.cacheFolder.c_str());
        return false;
    }
    if (!quiet)
        logMsg("Got %s: %llu bytes, MD5 %s verified, %zu peer(s) listed", trackName.c_str(),
               (unsigned long long)out.filesize, out.md5.c_str(), out.peers.size());
    return true;
}

bool parseTrackerFile(const std::string &text, TrackerFile &out) {
    out = TrackerFile();
    std::istringstream in(text);
    std::string line;
    bool haveName = false, haveSize = false, haveMd5 = false;
    while (std::getline(in, line)) {
        // trim spaces and CR
        size_t a = line.find_first_not_of(" \t\r");
        size_t z = line.find_last_not_of(" \t\r");
        if (a == std::string::npos) continue;
        line = line.substr(a, z - a + 1);
        if (line[0] == '#') continue;   // comments are ignored, per spec

        if (line.rfind("Filename:", 0) == 0) {
            std::istringstream(line.substr(9)) >> out.filename;
            haveName = !out.filename.empty();
        } else if (line.rfind("Filesize:", 0) == 0) {
            haveSize = (std::istringstream(line.substr(9)) >> out.filesize) ? true : false;
        } else if (line.rfind("Description:", 0) == 0) {
            out.description = line.substr(12);
        } else if (line.rfind("MD5:", 0) == 0) {
            std::istringstream(line.substr(4)) >> out.md5;
            haveMd5 = !out.md5.empty();
        } else {
            // ip:port:start:end:timestamp
            char ip[64];
            int port;
            unsigned long long s, e;
            long long ts;
            if (sscanf(line.c_str(), "%63[^:]:%d:%llu:%llu:%lld", ip, &port, &s, &e, &ts) == 5) {
                PeerEntry p;
                p.ip = ip;
                p.port = port;
                p.start = s;
                p.end = e;
                p.timestamp = ts;
                out.peers.push_back(p);
            }
        }
    }
    return haveName && haveSize && haveMd5;
}
