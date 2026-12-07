/*
 * peer.h - Shared declarations for the peer program.
 *
 * The peer is one process with several threads:
 *   - server thread (peer_server.cpp): serves file chunks to other peers
 *   - download threads (peer_client.cpp): fetch chunks of a file in parallel
 *   - periodic thread (peer.cpp): updatetracker every interval, refreshes
 *     tracker files for incomplete downloads
 *   - manual command thread (peer.cpp): lets a user type tracker commands
 * Tracker communication lives in tracker_client.cpp.
 */
#ifndef PEER_H
#define PEER_H

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#define MAX_CHUNK 1024   // spec: strict maximum bytes per peer GET

// ---------- configuration (clientThreadConfig.cfg + serverThreadConfig.cfg) ----------
struct Config {
    // clientThreadConfig.cfg: line 1 tracker port, line 2 tracker IP,
    // last line update interval (seconds). Optional "key value" lines between.
    int trackerPort = 0;
    std::string trackerIp;
    int interval = 900;              // default 15 minutes, per spec
    std::string name = "Peer";       // identification printed on every log line
    bool autoDownload = true;        // LIST + GET + download every tracked file at startup
    int downloadThreads = 4;         // parallel download threads per file
    uint64_t segmentSize = 32768;    // bytes per segment (multiple of MAX_CHUNK)
    int chunkDelayMs = 0;            // pause after each chunk, to slow demo downloads
    int startPercent = 0;            // where in the file sequential download starts
    int refreshSeconds = 5;          // how often a download re-fetches the tracker file
    std::string cacheFolder = "cache";

    // serverThreadConfig.cfg: line 1 listen port, last line shared folder.
    int serverPort = 0;
    std::string sharedFolder;

    std::string myIp;                // detected at startup, not configured
};
extern Config cfg;

bool loadConfig(Config &c);

// ---------- logging ----------
// Prints "<name>: <message>" as one line, safe to call from any thread.
void logMsg(const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;

// ---------- tracker file ----------
struct PeerEntry {
    std::string ip;
    int port = 0;
    uint64_t start = 0, end = 0;     // byte range [start, end) the peer has
    long long timestamp = 0;
};

struct TrackerFile {
    std::string filename, description, md5;
    uint64_t filesize = 0;
    std::vector<PeerEntry> peers;
};

// Parses tracker file text (spec format; '#' lines ignored). False if malformed.
bool parseTrackerFile(const std::string &text, TrackerFile &out);

// ---------- local file state (shared by server and downloader) ----------
struct FileState {
    std::mutex m;
    std::string name, md5;
    uint64_t size = 0, segSize = 0;
    std::vector<uint8_t> done;       // one flag per segment
    bool complete = false;
    bool downloading = false;
    TrackerFile tracker;             // latest tracker data for an incomplete file
};

std::shared_ptr<FileState> findFile(const std::string &name);
std::shared_ptr<FileState> addFile(const std::string &name);
std::vector<std::shared_ptr<FileState>> allFiles();

// Largest contiguous byte range this peer holds, as [start, end). {0,0} if none.
std::pair<uint64_t, uint64_t> heldRange(FileState &f);   // caller holds f.m
// True if every byte of [start, end) is held. Caller holds f.m.
bool holdsRange(FileState &f, uint64_t start, uint64_t end);

// ---------- tracker client (tracker_client.cpp) ----------
// Sends one message to the tracker and returns its whole reply ("" on failure).
std::string trackerRequest(const std::string &message);
bool createTracker(const std::string &filename, uint64_t size,
                   const std::string &description, const std::string &md5);
bool updateTracker(const std::string &filename, uint64_t start, uint64_t end);
// LIST: fills (filename, size, md5) entries. False on failure.
bool requestList(std::vector<TrackerFile> &files);
// GET <name>.track: verifies MD5, saves to cache, parses. False on failure.
bool requestTracker(const std::string &filename, TrackerFile &out, bool quiet = false);

// ---------- peer server (peer_server.cpp) ----------
bool startPeerServer();

// ---------- downloader (peer_client.cpp) ----------
// Starts downloading (or resumes) the file described by t, in background threads.
void startDownload(const TrackerFile &t);
// Loads an incomplete download's record from the cache. False if none.
bool loadRecord(FileState &f);

#endif
