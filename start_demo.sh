#!/usr/bin/env bash
# start_demo.sh - Runs the CS 4390 final demo timeline (project spec, "Final Demo"):
#   t = 0 s    tracker, peer1 (shares a small file), peer2 (shares a large file)
#   t = 30 s   peers 3-8 start: LIST, then GET + download both files
#   t = 90 s   peers 9-13 start the same way; then peers 1 and 2 are stopped
# Then it waits until every peer has both files, checks every copy's MD5,
# prints a summary, and stops everything. All settings are in demo.cfg.
#
# Usage: ./start_demo.sh            (Ctrl-C stops the demo early)
# Works with the bash that ships with macOS (3.2) and with Linux.

cd "$(dirname "$0")" || exit 1
source ./demo.cfg || { echo "cannot read demo.cfg"; exit 1; }

RUN=demo_run
PEER_BIN="$(pwd)/peer"
TRACKER_PID=""
PIDS=()                      # PIDS[n] = process id of peer n

md5_of() {                   # md5_of FILE -> hex digest
    if command -v md5sum >/dev/null 2>&1; then md5sum "$1" | cut -d' ' -f1
    else md5 -q "$1"; fi
}

say() { printf '\n========== [t=%3ss] %s ==========\n' "$SECONDS" "$*"; }

stop_all() {
    for pid in "${PIDS[@]}" $TRACKER_PID; do kill -TERM "$pid" 2>/dev/null; done
    wait 2>/dev/null
}
trap 'echo; echo "Demo interrupted."; stop_all; exit 130' INT TERM

# ---------------------------------------------------------------- build and set up
make -s tracker peer || { echo "build failed"; exit 1; }
for f in "$SMALL_FILE" "$LARGE_FILE"; do
    [ -f "$f" ] || { echo "missing demo file $f"; exit 1; }
done
SMALL_NAME=$(basename "$SMALL_FILE"); SMALL_MD5=$(md5_of "$SMALL_FILE")
LARGE_NAME=$(basename "$LARGE_FILE"); LARGE_MD5=$(md5_of "$LARGE_FILE")

rm -rf "$RUN"
mkdir -p "$RUN/logs"

# setup_peer N AUTO_DOWNLOAD START_PERCENT: folder with its own two config files
setup_peer() {
    local n=$1 dir="$RUN/peer$1"
    mkdir -p "$dir/shared"
    printf '%s\n%s\nname Peer%s\nauto_download %s\ndownload_threads %s\nsegment_size %s\nchunk_delay_ms %s\ndownload_start_percent %s\n%s\n' \
        "$TRACKER_PORT" "$TRACKER_IP" "$n" "$2" "$DOWNLOAD_THREADS" "$SEGMENT_SIZE" \
        "$CHUNK_DELAY_MS" "$3" "$UPDATE_INTERVAL" > "$dir/clientThreadConfig.cfg"
    printf '%s\nshared\n' "$((FIRST_PEER_PORT + n - 1))" > "$dir/serverThreadConfig.cfg"
}

# start_peer N: runs one peer in its folder; output to the screen and logs/peerN.log
start_peer() {
    local n=$1
    ( cd "$RUN/peer$n" && exec "$PEER_BIN" </dev/null > >(tee "../logs/peer$n.log") 2>&1 ) &
    PIDS[$n]=$!
}

setup_peer 1 no 0;  cp "$SMALL_FILE" "$RUN/peer1/shared/"
setup_peer 2 no 0;  cp "$LARGE_FILE" "$RUN/peer2/shared/"
# Peers that start together begin their sequential download at different
# points of the file, so they hold different parts and can serve each other.
for n in 3 4 5 6 7 8;   do setup_peer $n yes $(( (n - 3) * 100 / 6 )); done
for n in 9 10 11 12 13; do setup_peer $n yes $(( (n - 9) * 100 / 5 )); done

# ---------------------------------------------------------------- timeline
SECONDS=0
if [ "$START_TRACKER" = "yes" ]; then
    mkdir -p "$RUN/tracker"
    cp tracker "$RUN/tracker/"
    printf '%s\ntorrents\n%s\n' "$TRACKER_PORT" "$TRACKER_DEAD_TIMEOUT" > "$RUN/tracker/sconfig"
    rm -rf "$RUN/tracker/torrents"          # spec: no tracker files before the server starts
    ( cd "$RUN/tracker" && exec ./tracker ) > "$RUN/logs/tracker.log" 2>&1 &
    TRACKER_PID=$!
    sleep 0.5
    kill -0 "$TRACKER_PID" 2>/dev/null || { echo "tracker failed to start:"; cat "$RUN/logs/tracker.log"; exit 1; }
    say "tracker started on port $TRACKER_PORT (its log: $RUN/logs/tracker.log)"
else
    say "using tracker at $TRACKER_IP:$TRACKER_PORT (start it on that machine first, with an empty torrents folder)"
fi

say "starting peer1 (shares $SMALL_NAME) and peer2 (shares $LARGE_NAME)"
start_peer 1
start_peer 2

while [ $SECONDS -lt 30 ]; do sleep 0.2; done
say "starting peers 3-8"
for n in 3 4 5 6 7 8; do start_peer $n; done

while [ $SECONDS -lt 90 ]; do sleep 0.2; done
say "starting peers 9-13"
for n in 9 10 11 12 13; do start_peer $n; done
say "stopping peer1 and peer2"
kill -TERM "${PIDS[1]}" "${PIDS[2]}" 2>/dev/null
wait "${PIDS[1]}" "${PIDS[2]}" 2>/dev/null
PIDS[1]=""; PIDS[2]=""

# ---------------------------------------------------------------- wait for downloads
all_done() {
    local n
    for n in 3 4 5 6 7 8 9 10 11 12 13; do
        for f in "$SMALL_NAME" "$LARGE_NAME"; do
            grep -q "File $f download complete" "$RUN/logs/peer$n.log" 2>/dev/null || return 1
        done
    done
}
until all_done; do
    if [ $SECONDS -ge "$DEMO_TIMEOUT" ]; then say "timed out waiting for downloads"; break; fi
    sleep 1
done

# ---------------------------------------------------------------- summary
say "summary"
printf '%-7s %-28s %-28s\n' "peer" "$SMALL_NAME" "$LARGE_NAME (time)"
ok=0; total=0
for n in 3 4 5 6 7 8 9 10 11 12 13; do
    row=""
    for f in "$SMALL_NAME" "$LARGE_NAME"; do
        total=$((total + 1))
        expect=$SMALL_MD5; [ "$f" = "$LARGE_NAME" ] && expect=$LARGE_MD5
        copy="$RUN/peer$n/shared/$f"
        secs=$(grep "File $f download complete" "$RUN/logs/peer$n.log" 2>/dev/null | sed -E 's/.* in ([0-9.]+) s.*/\1/')
        if [ -f "$copy" ] && [ "$(md5_of "$copy")" = "$expect" ] && [ -n "$secs" ]; then
            ok=$((ok + 1)); cell="MD5 ok (${secs}s)"
        else
            cell="INCOMPLETE"
        fi
        row="$row$(printf '%-29s' "$cell")"
    done
    printf '%-7s %s\n' "peer$n" "$row"
done
echo "$ok of $total downloads complete with matching MD5. Logs: $RUN/logs/"

stop_all
say "demo finished"
