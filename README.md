# CS 4390 Peer-to-Peer File Sharing

A BitTorrent-style file sharing system: a multithreaded **tracker** server keeps
`.track` files listing which peers hold which bytes of each shared file, and
multithreaded **peers** register files, look them up, and download them from
each other in chunks of at most 1024 bytes.

## Build

Linux (gcc/g++) or macOS (Xcode command line tools: `xcode-select --install`).

```
make          # builds ./tracker and ./peer, and peer1/, peer2/, peer3/ (one executable each)
make clean    # removes everything the build created
```

## Run the final demo

One machine (tracker and all 13 peers on this computer):

```
./start_demo.sh
```

The script follows the spec's timeline and prints every peer's messages:

| Time | What happens |
|---|---|
| 0 s | tracker starts with no tracker files; peer1 shares `small_file.bin`, peer2 shares `large_file.txt`; both send createtracker |
| 30 s | peers 3-8 start: LIST, then GET and download both files |
| 90 s | peers 9-13 start the same way, then peer1 and peer2 are stopped ("Peer1 terminated") |
| end | waits until every peer has both files, checks every copy's MD5, prints a summary, stops everything |

The large file takes about 90 s to download (spec: at least 80 s). The whole run
takes about 3 minutes. Peer folders and logs are left in `demo_run/` (the
tracker's own output is in `demo_run/logs/tracker.log`).

Two machines (tracker on machine A, peers on machine B; the spec allows this):

1. On A: `make tracker`, then `rm -rf torrents && ./tracker` (reads `sconfig`).
2. On B: in `demo.cfg` set `TRACKER_IP` to A's IP address and `START_TRACKER=no`.
3. On B: `./start_demo.sh`.

Both machines must be on the same network. See Troubleshooting.

## Run peers by hand

`make` creates `peer1/`, `peer2/` and `peer3/`, each with its own executable and
config files. Put files to share in a peer's `shared/` folder, start `./tracker`,
then in each peer folder run `./peer`.

Each peer accepts typed commands for manual testing (with or without `< >`):

```
REQ LIST
GET large_file.txt.track
createtracker notes.txt 10 my_notes 0123456789abcdef0123456789abcdef 10.0.0.5 6001
updatetracker notes.txt 0 10 10.0.0.5 6001
status        (this peer's files and download progress)
help
```

The reply from the tracker is printed as received. After `GET`, the download
starts automatically.

## Configuration

Every value the programs use is in a configuration file.

`sconfig` (tracker): line 1 port, line 2 tracker folder, optional line 3 dead-peer
timeout in seconds (a peer that sends no updatetracker for this long is removed
from tracker files; 0 = never).

`serverThreadConfig.cfg` (peer): first line listen port, last line shared folder.

`clientThreadConfig.cfg` (peer): line 1 tracker port, line 2 tracker IP, last line
updatetracker interval in seconds (spec default 900). Optional settings may go
between them, one per line:

| Setting | Default | Meaning |
|---|---|---|
| `name Peer3` | `Peer` | identification printed on every message |
| `auto_download yes` | `yes` | at startup, LIST then GET and download every listed file |
| `download_threads 4` | `4` | parallel download threads per file |
| `segment_size 32768` | `32768` | segment size in bytes (multiple of 1024) |
| `chunk_delay_ms 200` | `0` | pause after each chunk (slows downloads for the demo) |
| `download_start_percent 50` | `0` | where in the file sequential download starts |
| `refresh_seconds 5` | `5` | how often a download re-fetches the tracker file |
| `cache_folder cache` | `cache` | local tracker cache and download records |

`demo.cfg`: every setting of the demo script (tracker location, ports, files,
timing).

Each peer finds its own IP address automatically (the address it uses to reach
the tracker).

## Protocol

Peer and tracker messages follow the project spec exactly and are defined in
`messages.h`: `<createtracker ...>`, `<updatetracker ...>`, `<REQ LIST>`,
`<GET filename.track >` and their replies. The tracker answers one command per
connection, then closes it.

Peer to peer (also in `messages.h`):

```
request:  <GET filename start_byte end_byte>\n   bytes [start, end), at most 1024
reply:    <REP data n>\n followed by n bytes
          <GET invalid>\n   over 1024 bytes, bad range, unknown file, or bytes the peer does not have
```

On `GET filename.track`, the peer checks that the MD5 in `<REP GET END md5>`
matches the `MD5:` field of the received tracker file before using it, saves it
to `cache/`, and verifies the finished download against the same MD5.

## Design

**Tracker** (`tracker.c`): the main thread accepts connections and hands each to
a new detached worker thread, which reads one command, replies, and closes the
connection. A mutex protects the tracker files. Tracker files are named
`<filename>.track` and use the spec's format
(`ip:port:start_byte:end_byte:timestamp` per peer). updatetracker adds or
refreshes the sender's entry with the current time and removes peers whose
last update is older than the dead-peer timeout.

**Peer** (`./peer`), one process with these threads:

- *Server thread* (`peer_server.cpp`): accepts chunk requests; one thread per
  connection; enforces the 1024-byte limit strictly and serves only bytes the
  peer has.
- *Download threads* (`peer_client.cpp`): for each file, several threads share
  the work. The file is split into segments, chosen sequentially from
  `download_start_percent` (wrapping around). For each segment the peer with
  the newest timestamp holding it is tried first; threads start at different
  peers so they pull from several at once. Chunks are written at their offset
  with `pwrite`, so they merge into the file in place. Unreachable peers are
  skipped and the tracker file is re-fetched, so the download continues when
  seeds leave. After each complete segment the peer updates its record file
  and sends updatetracker.
- *Periodic thread* (`peer.cpp`): every interval sends updatetracker for each
  file and fetches fresh tracker files for incomplete downloads.
- *Manual command thread* (`peer.cpp`): reads typed commands.

Crash recovery: `cache/<file>.record` lists finished segments. On startup the
peer resumes every download whose tracker file is still in `cache/`, keeping
the segments it has. When a download completes and its MD5 matches, the cached
tracker file and record are deleted.

| File | Contents |
|---|---|
| `tracker.c` | tracker server |
| `messages.h` | protocol message formats shared by tracker and peer |
| `peer.cpp`, `peer.h` | peer main program, configuration, periodic and manual threads |
| `peer_server.cpp` | peer server thread |
| `peer_client.cpp` | multithreaded downloader, record file, resume |
| `tracker_client.cpp` | createtracker, updatetracker, LIST, GET from the peer side |
| `net.cpp`, `net.h` | TCP helpers (full sends/reads, connect timeout, own IP) |
| `md5.cpp`, `md5.h` | MD5 checksum |
| `start_demo.sh`, `demo.cfg` | final demo starter script and its settings |
| `demo_files/` | the small and large demo files |

## Troubleshooting

- **"Address already in use" on a Mac:** AirPlay Receiver listens on ports 5000
  and 7000 (System Settings > General > AirDrop & Handoff). Our defaults
  (9000, 6001-6013) avoid them.
- **Machines cannot reach each other:** UTD campus Wi-Fi blocks laptop-to-laptop
  connections. Use a phone hotspot, and check with `nc -l 9000` on one machine
  and `nc -v <ip> 9000` on the other.
- **Hotspot gives the Mac 192.0.0.2:** that hotspot is IPv6-only; use another one.
- **WSL2:** set `networkingMode=mirrored` in `.wslconfig`, or other machines
  cannot connect to programs running in WSL.
- **macOS firewall prompts:** allow incoming connections for `tracker` and `peer`.

## Sources

- Beej's Guide to Network Programming, https://beej.us/guide/bgnet/ (socket
  patterns: send-all loop, non-blocking connect with timeout, getsockname).
- R. Rivest, RFC 1321, The MD5 Message-Digest Algorithm,
  https://www.rfc-editor.org/rfc/rfc1321 (`md5.cpp` implements it).
- No external libraries; only the C/C++ standard libraries and POSIX sockets
  and threads.
