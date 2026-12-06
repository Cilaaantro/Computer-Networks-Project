/*
 * peer.cpp - main() of the peer program: configuration, startup sequence,
 * periodic tracker updates, manual command mode, and clean termination.
 *
 * Startup (project spec):
 *   1. Read clientThreadConfig.cfg and serverThreadConfig.cfg; detect own IP.
 *   2. Start the server thread so other peers can download from us.
 *   3. Resume any incomplete download found in the local tracker cache.
 *   4. createtracker for every complete file in the shared folder (seeding).
 *   5. If auto_download is on: LIST, then GET and download every listed file
 *      this peer does not have.
 *   6. Every <interval> seconds: updatetracker for each file, and fetch a
 *      fresh tracker file for each incomplete download.
 * Ctrl-C or SIGTERM prints "<name> terminated" and exits.
 */
#include "md5.h"
#include "net.h"
#include "peer.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <dirent.h>
#include <fstream>
#include <iostream>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

Config cfg;

// ---------------------------------------------------------------- logging
static std::mutex logMutex;

void logMsg(const char *fmt, ...) {
    char text[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> l(logMutex);
    printf("%s: %s\n", cfg.name.c_str(), text);
    fflush(stdout);
}

// ---------------------------------------------------------------- file registry
static std::mutex filesMutex;
static std::map<std::string, std::shared_ptr<FileState>> files;

std::shared_ptr<FileState> findFile(const std::string &name) {
    std::lock_guard<std::mutex> l(filesMutex);
    auto it = files.find(name);
    return it == files.end() ? nullptr : it->second;
}

std::shared_ptr<FileState> addFile(const std::string &name) {
    std::lock_guard<std::mutex> l(filesMutex);
    auto &slot = files[name];
    if (!slot) {
        slot = std::make_shared<FileState>();
        slot->name = name;
    }
    return slot;
}

std::vector<std::shared_ptr<FileState>> allFiles() {
    std::lock_guard<std::mutex> l(filesMutex);
    std::vector<std::shared_ptr<FileState>> v;
    for (auto &kv : files) v.push_back(kv.second);
    return v;
}

std::pair<uint64_t, uint64_t> heldRange(FileState &f) {
    if (f.complete) return {0, f.size};
    size_t bestStart = 0, bestLen = 0, runStart = 0;
    for (size_t i = 0; i <= f.done.size(); i++) {
        if (i < f.done.size() && f.done[i]) continue;
        if (i - runStart > bestLen) { bestLen = i - runStart; bestStart = runStart; }
        runStart = i + 1;
    }
    if (bestLen == 0) return {0, 0};
    uint64_t start = (uint64_t)bestStart * f.segSize;
    uint64_t end = std::min((uint64_t)(bestStart + bestLen) * f.segSize, f.size);
    return {start, end};
}

bool holdsRange(FileState &f, uint64_t start, uint64_t end) {
    if (f.complete) return end <= f.size;
    if (f.segSize == 0 || end <= start || end > f.size) return false;
    for (uint64_t s = start / f.segSize; s <= (end - 1) / f.segSize; s++)
        if (s >= f.done.size() || !f.done[s]) return false;
    return true;
}

// ---------------------------------------------------------------- configuration
// Non-empty, non-comment lines of a file, trimmed.
static bool readLines(const std::string &path, std::vector<std::string> &lines) {
    std::ifstream in(path);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        size_t a = line.find_first_not_of(" \t\r");
        if (a == std::string::npos || line[a] == '#') continue;
        size_t z = line.find_last_not_of(" \t\r");
        lines.push_back(line.substr(a, z - a + 1));
    }
    return true;
}

static bool toInt(const std::string &s, long long lo, long long hi, long long &out) {
    char *end;
    errno = 0;
    out = strtoll(s.c_str(), &end, 10);
    return errno == 0 && *end == '\0' && !s.empty() && out >= lo && out <= hi;
}

bool loadConfig(Config &c) {
    long long v;
    std::vector<std::string> cl, sl;

    if (!readLines("clientThreadConfig.cfg", cl) || cl.size() < 3) {
        fprintf(stderr, "clientThreadConfig.cfg missing or incomplete: need tracker port, "
                        "tracker IP, ..., update interval (last line)\n");
        return false;
    }
    if (!toInt(cl[0], 1, 65535, v)) { fprintf(stderr, "bad tracker port: %s\n", cl[0].c_str()); return false; }
    c.trackerPort = (int)v;
    c.trackerIp = cl[1];
    if (!toInt(cl.back(), 1, 86400, v)) { fprintf(stderr, "bad update interval: %s\n", cl.back().c_str()); return false; }
    c.interval = (int)v;

    // Optional "key value" settings between line 2 and the last line.
    for (size_t i = 2; i + 1 < cl.size(); i++) {
        std::istringstream ls(cl[i]);
        std::string key, value;
        ls >> key >> value;
        bool ok = true;
        if (key == "name") c.name = value;
        else if (key == "auto_download") c.autoDownload = (value == "yes" || value == "1" || value == "true");
        else if (key == "download_threads") { ok = toInt(value, 1, 32, v); c.downloadThreads = (int)v; }
        else if (key == "segment_size") { ok = toInt(value, MAX_CHUNK, 1 << 26, v) && v % MAX_CHUNK == 0; c.segmentSize = (uint64_t)v; }
        else if (key == "chunk_delay_ms") { ok = toInt(value, 0, 10000, v); c.chunkDelayMs = (int)v; }
        else if (key == "download_start_percent") { ok = toInt(value, 0, 99, v); c.startPercent = (int)v; }
        else if (key == "refresh_seconds") { ok = toInt(value, 1, 3600, v); c.refreshSeconds = (int)v; }
        else if (key == "cache_folder") c.cacheFolder = value;
        else ok = false;
        if (!ok || value.empty()) {
            fprintf(stderr, "clientThreadConfig.cfg: bad setting \"%s\"\n", cl[i].c_str());
            return false;
        }
    }

    if (!readLines("serverThreadConfig.cfg", sl) || sl.size() < 2) {
        fprintf(stderr, "serverThreadConfig.cfg missing or incomplete: need listen port "
                        "(first line) and shared folder (last line)\n");
        return false;
    }
    if (!toInt(sl[0], 1024, 65535, v)) { fprintf(stderr, "bad listen port: %s\n", sl[0].c_str()); return false; }
    c.serverPort = (int)v;
    c.sharedFolder = sl.back();
    return true;
}

// ---------------------------------------------------------------- helpers
static bool fileExists(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}

static std::vector<std::string> listDir(const std::string &dir, const std::string &suffix) {
    std::vector<std::string> out;
    DIR *d = opendir(dir.c_str());
    if (!d) return out;
    while (dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n.empty() || n[0] == '.') continue;
        if (!suffix.empty()) {
            if (n.size() <= suffix.size() || n.compare(n.size() - suffix.size(), suffix.size(), suffix) != 0)
                continue;
            n = n.substr(0, n.size() - suffix.size());
        }
        out.push_back(n);
    }
    closedir(d);
    return out;
}

// GET the tracker file for name and download it if we do not have it.
static void getAndDownload(const std::string &name) {
    auto f = findFile(name);
    if (f) {
        std::lock_guard<std::mutex> l(f->m);
        if (f->complete || f->downloading) return;
    }
    TrackerFile t;
    if (requestTracker(name, t)) startDownload(t);
}

// ---------------------------------------------------------------- startup steps
// Resume downloads left unfinished by an earlier run (tracker files still in cache).
static void resumeIncomplete() {
    for (const std::string &name : listDir(cfg.cacheFolder, ".track")) {
        logMsg("found incomplete download of %s in %s/", name.c_str(), cfg.cacheFolder.c_str());
        TrackerFile t;
        if (requestTracker(name, t)) {
            startDownload(t);
            continue;
        }
        // Tracker unreachable: fall back to the cached copy.
        std::ifstream in(cfg.cacheFolder + "/" + name + ".track");
        std::stringstream ss;
        ss << in.rdbuf();
        if (parseTrackerFile(ss.str(), t)) startDownload(t);
    }
}

// createtracker for every complete file in the shared folder.
static void shareCompleteFiles() {
    for (const std::string &name : listDir(cfg.sharedFolder, "")) {
        std::string path = cfg.sharedFolder + "/" + name;
        struct stat st;
        if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (fileExists(cfg.cacheFolder + "/" + name + ".track") ||
            fileExists(cfg.cacheFolder + "/" + name + ".record"))
            continue;   // partially downloaded, not ours to seed
        if (findFile(name)) continue;

        std::string md5 = md5File(path);
        if (md5.empty()) continue;
        auto f = addFile(name);
        {
            std::lock_guard<std::mutex> l(f->m);
            f->size = (uint64_t)st.st_size;
            f->md5 = md5;
            f->complete = true;
        }
        createTracker(name, (uint64_t)st.st_size, "Shared_by_" + cfg.name, md5);
    }
}

// LIST, then GET + download every file we do not already have.
static void downloadAllListed() {
    std::vector<TrackerFile> listed;
    if (!requestList(listed)) return;
    for (const TrackerFile &t : listed) getAndDownload(t.filename);
}

// Every interval: refresh our entries at the tracker, and fetch fresh tracker
// data for incomplete downloads.
static void periodicLoop() {
    while (true) {
        std::this_thread::sleep_for(std::chrono::seconds(cfg.interval));
        for (auto &f : allFiles()) {
            std::pair<uint64_t, uint64_t> held;
            bool incomplete;
            {
                std::lock_guard<std::mutex> l(f->m);
                held = heldRange(*f);
                incomplete = !f->complete;
            }
            if (held.second > held.first) updateTracker(f->name, held.first, held.second);
            if (incomplete) {
                TrackerFile t;
                if (requestTracker(f->name, t, true)) {
                    std::lock_guard<std::mutex> l(f->m);
                    f->tracker = t;
                }
            }
        }
    }
}

// ---------------------------------------------------------------- manual mode
static void printHelp() {
    printf("Commands (also accepted with <...> brackets):\n"
           "  REQ LIST\n"
           "  GET <filename>.track\n"
           "  createtracker <filename> <filesize> <description> <md5> <ip> <port>\n"
           "  updatetracker <filename> <start_byte> <end_byte> <ip> <port>\n"
           "  status     show this peer's files and download progress\n"
           "  help\n");
    fflush(stdout);
}

static void manualLoop() {
    std::string line;
    while (std::getline(std::cin, line)) {
        // Accept "<...>" as well as bare commands.
        size_t a = line.find_first_not_of(" \t\r");
        if (a == std::string::npos) continue;
        line = line.substr(a);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.front() == '<' && line.back() == '>') {
            line = line.substr(1, line.size() - 2);
            while (!line.empty() && line.back() == ' ') line.pop_back();
        }
        std::istringstream ls(line);
        std::string cmd;
        ls >> cmd;

        if (cmd == "REQ" || cmd == "LIST" || cmd == "list") {
            std::string reply = trackerRequest("<REQ LIST>\n");
            printf("%s", reply.empty() ? "(no reply from tracker)\n" : reply.c_str());
        } else if (cmd == "GET" || cmd == "get") {
            std::string name;
            ls >> name;
            const std::string ext = ".track";
            if (name.size() > ext.size() && name.compare(name.size() - ext.size(), ext.size(), ext) == 0)
                name = name.substr(0, name.size() - ext.size());
            if (name.empty()) { printf("usage: GET <filename>.track\n"); continue; }
            std::string reply = trackerRequest("<GET " + name + ".track >\n");
            printf("%s", reply.empty() ? "(no reply from tracker)\n" : reply.c_str());
            getAndDownload(name);   // spec: download starts once the tracker file arrives
        } else if (cmd == "createtracker" || cmd == "updatetracker") {
            std::string reply = trackerRequest("<" + line + ">\n");
            printf("%s", reply.empty() ? "(no reply from tracker)\n" : reply.c_str());
        } else if (cmd == "status") {
            for (auto &f : allFiles()) {
                std::lock_guard<std::mutex> l(f->m);
                size_t have = 0;
                for (uint8_t d : f->done) have += d;
                printf("  %-24s %10llu bytes  %s\n", f->name.c_str(), (unsigned long long)f->size,
                       f->complete ? "complete" : (std::to_string(have) + "/" +
                                                   std::to_string(f->done.size()) + " segments").c_str());
            }
        } else if (cmd == "help") {
            printHelp();
        } else {
            printf("unknown command \"%s\" (type help)\n", cmd.c_str());
        }
        fflush(stdout);
    }
}

// ---------------------------------------------------------------- main
int main() {
    signal(SIGPIPE, SIG_IGN);   // a peer closing early must not kill us

    // Block SIGINT/SIGTERM in every thread; main waits for them with sigwait.
    sigset_t stopSignals;
    sigemptyset(&stopSignals);
    sigaddset(&stopSignals, SIGINT);
    sigaddset(&stopSignals, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &stopSignals, nullptr);

    if (!loadConfig(cfg)) return 1;

    for (const std::string &dir : {cfg.sharedFolder, cfg.cacheFolder})
        if (!fileExists(dir) && mkdir(dir.c_str(), 0755) != 0) {
            fprintf(stderr, "cannot create folder %s: %s\n", dir.c_str(), strerror(errno));
            return 1;
        }

    cfg.myIp = localIpToward(cfg.trackerIp, cfg.trackerPort);
    if (cfg.myIp.empty()) {
        fprintf(stderr, "cannot determine own IP toward tracker %s:%d\n", cfg.trackerIp.c_str(),
                cfg.trackerPort);
        return 1;
    }
    logMsg("started: IP %s, port %d, tracker %s:%d, update interval %d s", cfg.myIp.c_str(),
           cfg.serverPort, cfg.trackerIp.c_str(), cfg.trackerPort, cfg.interval);

    if (!startPeerServer()) return 1;

    resumeIncomplete();
    shareCompleteFiles();
    if (cfg.autoDownload) downloadAllListed();

    std::thread(periodicLoop).detach();
    if (isatty(STDIN_FILENO)) {
        printf("Manual mode ready; type help for commands.\n");
        fflush(stdout);
    }
    std::thread(manualLoop).detach();

    int sig = 0;
    sigwait(&stopSignals, &sig);
    {
        std::lock_guard<std::mutex> l(logMutex);
        printf("%s terminated\n", cfg.name.c_str());   // spec: e.g. "Peer1 terminated"
        fflush(stdout);
    }
    _exit(0);
}
