/*
 * peer_client.cpp - Downloader. Adapted from Hieu Tran's multithreaded chunk
 * downloader (worker threads, pwrite of each chunk at its offset, requests
 * spread across peers), extended to use the tracker file, follow the spec's
 * segment/peer selection, update the tracker, and resume after a crash.
 *
 * Strategy (project spec, "Peer Program"):
 *  1. The file is divided into segments of cfg.segmentSize bytes; each
 *     segment is fetched as chunks of at most 1024 bytes.
 *  2. Segments are chosen sequentially, starting at cfg.startPercent of the
 *     file and wrapping around (peers that start together then hold
 *     different parts sooner, so they can serve each other).
 *  3. For each segment the peer with the newest timestamp that has the
 *     segment is tried first; download threads begin at different peers in
 *     that order so they pull from different peers at once. Unreachable
 *     peers are skipped and retried later.
 *  4. Only after a whole segment arrives is the record file updated and an
 *     updatetracker sent with the range this peer now holds.
 * The record file (cache/<file>.record) lets a restarted peer resume instead
 * of starting over. When the file is complete and its MD5 matches the
 * tracker's, the cached tracker file and record are deleted.
 */
#include "md5.h"
#include "messages.h"
#include "net.h"
#include "peer.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <thread>
#include <unistd.h>

namespace {

std::string recordPath(const std::string &name) { return cfg.cacheFolder + "/" + name + ".record"; }
std::string trackPath(const std::string &name) { return cfg.cacheFolder + "/" + name + ".track"; }

// Writes the record file. Caller holds f.m.
void saveRecord(FileState &f) {
    std::string tmp = recordPath(f.name) + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        out << "# download record for " << f.name << "\n"
            << "size " << f.size << "\n"
            << "segment_size " << f.segSize << "\n"
            << "md5 " << f.md5 << "\n"
            << "done ";
        for (uint8_t d : f.done) out << (d ? '1' : '0');
        out << "\n";
    }
    rename(tmp.c_str(), recordPath(f.name).c_str());   // atomic replace
}

// Writes len bytes at offset (pwrite may write less than asked).
bool writeChunk(int fd, const char *buf, size_t len, uint64_t offset) {
    while (len > 0) {
        ssize_t k = pwrite(fd, buf, len, (off_t)offset);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return false;
        buf += k;
        len -= (size_t)k;
        offset += (uint64_t)k;
    }
    return true;
}

enum class ChunkResult { Ok, NoConnection, Refused, Error };

// Requests bytes [start, end) of name from ip:port into buf.
ChunkResult fetchChunk(const std::string &ip, int port, const std::string &name,
                       uint64_t start, uint64_t end, char *buf) {
    int fd = connectTo(ip, port);
    if (fd < 0) return ChunkResult::NoConnection;

    char req[512];
    snprintf(req, sizeof req, REQ_PEER_GET_FILE_CHUNK, name.c_str(),
             (unsigned long long)start, (unsigned long long)end);
    std::string reply;
    ChunkResult r = ChunkResult::Error;
    if (sendAll(fd, req, strlen(req)) && recvLine(fd, reply)) {
        unsigned long long n;
        if (sscanf(reply.c_str(), "<REP data %llu>", &n) == 1 && n == end - start)
            r = recvExact(fd, buf, (size_t)n) ? ChunkResult::Ok : ChunkResult::Error;
        else if (reply + "\n" == RESP_GET_FILE_CHUNK_FAILURE)
            r = ChunkResult::Refused;   // peer does not have these bytes
    }
    close(fd);
    return r;
}

// State shared by the download threads of one file.
struct Job {
    std::shared_ptr<FileState> f;
    int fd = -1;
    std::mutex downMutex;
    std::map<std::string, std::chrono::steady_clock::time_point> downUntil;   // unreachable peers

    bool isDown(const std::string &key) {
        std::lock_guard<std::mutex> l(downMutex);
        auto it = downUntil.find(key);
        return it != downUntil.end() && std::chrono::steady_clock::now() < it->second;
    }
    void markDown(const std::string &key) {
        std::lock_guard<std::mutex> l(downMutex);
        downUntil[key] = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    }

    // Fetches a fresh tracker file at most every cfg.refreshSeconds, so peers
    // that joined (or finished segments) since the download began are used.
    std::mutex refreshMutex;
    std::chrono::steady_clock::time_point lastRefresh = std::chrono::steady_clock::now();
    void maybeRefresh() {
        {
            std::lock_guard<std::mutex> l(refreshMutex);
            auto now = std::chrono::steady_clock::now();
            if (now - lastRefresh < std::chrono::seconds(cfg.refreshSeconds)) return;
            lastRefresh = now;
        }
        TrackerFile fresh;
        if (requestTracker(f->name, fresh, true)) {
            std::lock_guard<std::mutex> l(f->m);
            f->tracker = fresh;
        }
    }
};

// Peers to try for [start, end): holders of the range newest first, rotated by
// thread id so threads spread across peers; then everyone else as a fallback
// (tracker data may be stale, and a peer's server refuses bytes it lacks).
std::vector<PeerEntry> candidatesFor(const TrackerFile &t, uint64_t start, uint64_t end, int tid) {
    std::vector<PeerEntry> holders, others;
    for (const PeerEntry &p : t.peers) {
        if (p.ip == cfg.myIp && p.port == cfg.serverPort) continue;   // not ourselves
        (p.start <= start && end <= p.end ? holders : others).push_back(p);
    }
    auto newestFirst = [](const PeerEntry &a, const PeerEntry &b) { return a.timestamp > b.timestamp; };
    std::stable_sort(holders.begin(), holders.end(), newestFirst);
    std::stable_sort(others.begin(), others.end(), newestFirst);
    if (!holders.empty())
        std::rotate(holders.begin(), holders.begin() + (tid % holders.size()), holders.end());
    holders.insert(holders.end(), others.begin(), others.end());
    return holders;
}

// Downloads one segment. True when every byte of it has been written.
bool downloadSegment(Job &job, size_t seg, int tid) {
    FileState &f = *job.f;
    job.maybeRefresh();
    uint64_t segStart, segEnd;
    TrackerFile tracker;
    {
        std::lock_guard<std::mutex> l(f.m);
        segStart = (uint64_t)seg * f.segSize;
        segEnd = std::min(segStart + f.segSize, f.size);
        tracker = f.tracker;
    }

    char buf[MAX_CHUNK];
    uint64_t pos = segStart;   // progress is kept when switching peers
    for (const PeerEntry &p : candidatesFor(tracker, segStart, segEnd, tid)) {
        std::string key = p.ip + ":" + std::to_string(p.port);
        if (job.isDown(key)) continue;

        logMsg("downloading %llu to %llu bytes of %s from %s %d", (unsigned long long)pos,
               (unsigned long long)segEnd, f.name.c_str(), p.ip.c_str(), p.port);
        while (pos < segEnd) {
            uint64_t end = std::min(pos + MAX_CHUNK, segEnd);
            ChunkResult r = fetchChunk(p.ip, p.port, f.name, pos, end, buf);
            if (r != ChunkResult::Ok) {
                if (r == ChunkResult::NoConnection) {
                    job.markDown(key);
                    logMsg("peer %s %d is unreachable, trying another peer", p.ip.c_str(), p.port);
                }
                break;   // next candidate continues from pos
            }
            if (!writeChunk(job.fd, buf, (size_t)(end - pos), pos)) {
                logMsg("write to %s failed: %s", f.name.c_str(), strerror(errno));
                return false;
            }
            pos = end;
            if (cfg.chunkDelayMs > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(cfg.chunkDelayMs));
        }
        if (pos >= segEnd) break;
    }
    if (pos < segEnd) return false;

    // Segment complete: update the record, then tell the tracker.
    std::pair<uint64_t, uint64_t> held;
    {
        std::lock_guard<std::mutex> l(f.m);
        f.done[seg] = 1;
        saveRecord(f);
        held = heldRange(f);
    }
    updateTracker(f.name, held.first, held.second);
    return true;
}

// Runs the whole download of one file (in its own thread).
void downloadFile(std::shared_ptr<FileState> fp) {
    FileState &f = *fp;
    Job job;
    job.f = fp;
    std::string path = cfg.sharedFolder + "/" + f.name;

    job.fd = open(path.c_str(), O_RDWR | O_CREAT, 0644);
    if (job.fd < 0 || ftruncate(job.fd, (off_t)f.size) < 0) {
        logMsg("cannot create %s: %s", path.c_str(), strerror(errno));
        if (job.fd >= 0) close(job.fd);
        std::lock_guard<std::mutex> l(f.m);
        f.downloading = false;
        return;
    }

    auto started = std::chrono::steady_clock::now();
    size_t nSeg;
    {
        std::lock_guard<std::mutex> l(f.m);
        nSeg = f.done.size();
    }
    size_t first = nSeg ? (size_t)((uint64_t)cfg.startPercent * nSeg / 100) % nSeg : 0;

    for (int attempt = 1;; attempt++) {
        // Segments still missing, in sequential order from the start point.
        std::vector<size_t> todo;
        {
            std::lock_guard<std::mutex> l(f.m);
            for (size_t i = 0; i < nSeg; i++) {
                size_t s = (first + i) % nSeg;
                if (!f.done[s]) todo.push_back(s);
            }
        }

        if (!todo.empty()) {
            std::atomic<size_t> next(0);
            std::vector<std::thread> workers;
            int threads = std::max(1, std::min(cfg.downloadThreads, (int)todo.size()));
            for (int t = 0; t < threads; t++)
                workers.emplace_back([&, t]() {
                    for (size_t i = next++; i < todo.size(); i = next++)
                        downloadSegment(job, todo[i], t);
                });
            for (auto &w : workers) w.join();
        }

        size_t missing = 0;
        {
            std::lock_guard<std::mutex> l(f.m);
            for (uint8_t d : f.done) missing += !d;
        }

        if (missing == 0) {
            // All bytes present: verify the whole file against the tracker MD5.
            fsync(job.fd);
            std::string got = md5File(path);
            std::lock_guard<std::mutex> l(f.m);
            if (got == f.md5) {
                f.complete = true;
                f.downloading = false;
                break;
            }
            logMsg("MD5 mismatch for %s (got %s, expected %s); downloading again",
                   f.name.c_str(), got.c_str(), f.md5.c_str());
            std::fill(f.done.begin(), f.done.end(), 0);
            saveRecord(f);
            continue;
        }

        // Some segments had no reachable source: wait, get a fresh tracker
        // file (peers come and go), and retry the missing ones.
        if (attempt == 1 || attempt % 5 == 0)
            logMsg("%zu segment(s) of %s not available yet; refreshing tracker and retrying",
                   missing, f.name.c_str());
        std::this_thread::sleep_for(std::chrono::seconds(3));
        TrackerFile fresh;
        if (requestTracker(f.name, fresh, true)) {
            std::lock_guard<std::mutex> l(f.m);
            f.tracker = fresh;
        }
    }
    close(job.fd);

    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    remove(trackPath(f.name).c_str());    // spec: delete cached tracker file
    remove(recordPath(f.name).c_str());
    logMsg("File %s download complete: %llu bytes in %.1f s, MD5 %s verified", f.name.c_str(),
           (unsigned long long)f.size, secs, f.md5.c_str());
    updateTracker(f.name, 0, f.size);   // now a full holder of the file
}

} // namespace

bool loadRecord(FileState &f) {
    std::ifstream in(recordPath(f.name));
    if (!in) return false;
    std::string line, key, value;
    uint64_t size = 0, seg = 0;
    std::string md5, bits;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ls(line);
        ls >> key >> value;
        if (key == "size") size = std::stoull(value);
        else if (key == "segment_size") seg = std::stoull(value);
        else if (key == "md5") md5 = value;
        else if (key == "done") bits = value;
    }
    if (size == 0 || seg == 0 || bits.size() != (size + seg - 1) / seg) return false;
    f.size = size;
    f.segSize = seg;
    f.md5 = md5;
    f.done.assign(bits.size(), 0);
    for (size_t i = 0; i < bits.size(); i++) f.done[i] = bits[i] == '1';
    return true;
}

void startDownload(const TrackerFile &t) {
    std::shared_ptr<FileState> f = findFile(t.filename);
    if (!f) f = addFile(t.filename);
    {
        std::lock_guard<std::mutex> l(f->m);
        if (f->complete || f->downloading) return;

        // Resume from the record if it matches this file; otherwise start fresh.
        bool resumed = loadRecord(*f) && f->size == t.filesize && f->md5 == t.md5;
        if (!resumed) {
            f->size = t.filesize;
            f->md5 = t.md5;
            f->segSize = cfg.segmentSize;
            f->done.assign((size_t)((t.filesize + f->segSize - 1) / f->segSize), 0);
        }
        if (f->size == 0) {          // empty file: nothing to fetch
            f->done.clear();
        }
        f->tracker = t;
        f->downloading = true;
        saveRecord(*f);

        size_t have = 0;
        for (uint8_t d : f->done) have += d;
        if (resumed && have > 0)
            logMsg("resuming %s: %zu of %zu segment(s) already downloaded", f->name.c_str(),
                   have, f->done.size());
        else
            logMsg("starting download of %s (%llu bytes, %zu segment(s))", f->name.c_str(),
                   (unsigned long long)f->size, f->done.size());
    }
    std::thread(downloadFile, f).detach();
}
