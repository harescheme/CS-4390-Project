#!/usr/bin/env bash
# Starter script for the final demo, run on the peer computer (settings in demo.cfg):
#   t=0   peer1 (shares the small file) and peer2 (shares the large file) start and send createtracker
#   t=30  peers 3-8 start: REQ LIST, then GET both files, then download them
#   t=90  peers 9-13 start the same way, then peers 1 and 2 are stopped
# The tracker runs on the other computer and must be started first. For a rehearsal on one
# computer, set START_TRACKER=yes in demo.cfg and the script starts the tracker too.
# Each peer's details go to demo_run/logs/peerN.log.
# When every download has finished, the peers keep running and sharing until Ctrl+C.
set -u
cd "$(dirname "$0")" || exit 1
project_dir=$PWD
source ./demo.cfg
if [ "$#" -gt 1 ] || { [ "$#" -eq 1 ] && [ "$1" != "--prepare" ]; }; then
    echo "Usage: $0 [--prepare]"
    exit 1
fi

ALL_PEERS="1 2 $SECOND_GROUP $THIRD_GROUP"
DOWNLOADERS="$SECOND_GROUP $THIRD_GROUP"
declare -A PIDS
TRACKER_PID=""

stop_all() {
    for n in "${!PIDS[@]}"; do kill "${PIDS[$n]}" 2>/dev/null; done
    [ -n "$TRACKER_PID" ] && kill "$TRACKER_PID" 2>/dev/null
    for n in "${!PIDS[@]}"; do wait "${PIDS[$n]}" 2>/dev/null; done
    [ -n "$TRACKER_PID" ] && wait "$TRACKER_PID" 2>/dev/null
    PIDS=()
    TRACKER_PID=""
}
trap stop_all EXIT
trap 'echo; exit 0' INT TERM

say() { printf '[t=%3ds] %s\n' "$SECONDS" "$*"; }

# Starts peer N in its folder with the given options; its details go to logs/peerN.log
start_peer() {
    local n=$1; shift
    (cd "peer$n" && exec "$project_dir/build/peer/peer" "$@" < /dev/null 2> "../logs/peer$n.log") &
    PIDS[$n]=$!
    [[ " $DOWNLOADERS " == *" $n "* ]] && STARTED_AT[$n]=$SECONDS
}

# A file is finished when the peer's download record is gone and the file has the right MD5
declare -A DONE_AT STARTED_AT
REMAINING=0
check_downloads() {
    REMAINING=0
    for n in "${!STARTED_AT[@]}"; do
        for f in "$SMALL_FILE:$SMALL_MD5" "$LARGE_FILE:$LARGE_MD5"; do
            local file=${f%%:*} key="$n:${f%%:*}"
            [ -n "${DONE_AT[$key]:-}" ] && continue
            if [ ! -e "peer$n/cache/$file.progress" ] && [ ! -e "peer$n/cache/$file.track" ] && \
               [ "$(md5sum "peer$n/shared/$file" 2>/dev/null | cut -d' ' -f1)" = "${f##*:}" ]; then
                DONE_AT[$key]=$SECONDS
            else
                REMAINING=$((REMAINING + 1))
            fi
        done
    done
}

# Waits until the given number of seconds since the start, checking downloads meanwhile
wait_until() {
    while [ "$SECONDS" -lt "$1" ]; do
        check_downloads
        sleep 1
    done
}

# ---------- setup (before the clock starts) ----------
mkdir -p demo_run/logs
if ! make -f Makefile > demo_run/logs/build.log 2>&1; then
    echo "Build failed, see demo_run/logs/build.log"; exit 1
fi
cd demo_run || exit 1
seed_dir="$project_dir/demo_files"

# The two shared files, created once with the configured sizes (or put your own files in demo_files/)
mkdir -p "$seed_dir"
if [ "$(stat -c %s "$seed_dir/$SMALL_FILE" 2>/dev/null)" != "$SMALL_SIZE" ]; then
    yes "This is the small shared file of the peer-to-peer demo." | head -c "$SMALL_SIZE" > "$seed_dir/$SMALL_FILE"
fi
if [ "$(stat -c %s "$seed_dir/$LARGE_FILE" 2>/dev/null)" != "$LARGE_SIZE" ]; then
    head -c "$LARGE_SIZE" /dev/urandom > "$seed_dir/$LARGE_FILE"
fi
SMALL_MD5=$(md5sum "$seed_dir/$SMALL_FILE" | cut -d' ' -f1)
LARGE_MD5=$(md5sum "$seed_dir/$LARGE_FILE" | cut -d' ' -f1)

# Fresh peer folders: each peer gets its own config files; peer1 shares only the small file, peer2 only
# the large one, and peers 3-13 start with empty shared folders
for n in $ALL_PEERS; do
    dir="peer$n"
    mkdir -p "$dir"
    rm -rf "$dir/shared" "$dir/cache"
    mkdir -p "$dir/shared"
    printf '%s\n%s\n%s\n' "$TRACKER_PORT" "$TRACKER_IP" "$UPDATE_INTERVAL" > "$dir/clientThreadConfig.cfg"
    printf '%s\n%s\n' "$((PEER_BASE_PORT + n))" "shared" > "$dir/serverThreadConfig.cfg"
    printf 'threads = %s\nsegment_size = %s\nchunk_delay_ms = %s\n' \
        "$DOWNLOAD_THREADS" "$SEGMENT_SIZE" "$CHUNK_DELAY_MS" > "$dir/downloadConfig.cfg"
done
cp "$seed_dir/$SMALL_FILE" peer1/shared/
cp "$seed_dir/$LARGE_FILE" peer2/shared/

echo "Peer computer IP addresses: $(hostname -I)"
echo "Tracker destination: $TRACKER_IP:$TRACKER_PORT"
echo "Demo configuration:"
cat "$project_dir/demo.cfg"
echo "Peer1 shared folder:"
ls -lh "peer1/shared/$SMALL_FILE"
echo "Peer2 shared folder:"
ls -lh "peer2/shared/$LARGE_FILE"
if [ "${1:-}" = "--prepare" ]; then
    echo "Preparation complete. Start the tracker, then run bash ./start_demo.sh."
    exit 0
fi

# Tracker: started here only for a one-computer rehearsal (with no tracker files left from an earlier run)
if [ "$START_TRACKER" = "yes" ]; then
    mkdir -p tracker
    printf '%s\n%s\n%s\n' "$TRACKER_PORT" "$TRACKER_DIR" "$DEAD_PEER_TIMEOUT" > tracker/sconfig
    (cd tracker && rm -rf -- "$TRACKER_DIR" && exec "$project_dir/build/tracker/tracker") > logs/tracker.log 2>&1 &
    TRACKER_PID=$!
    sleep 0.5
fi
if ! (exec 3<> "/dev/tcp/$TRACKER_IP/$TRACKER_PORT") 2>/dev/null; then
    echo "Cannot reach the tracker at $TRACKER_IP:$TRACKER_PORT. Start the tracker from build/tracker on the tracker computer first,"
    echo "and check TRACKER_IP in demo.cfg and the network between the two computers."
    stop_all; exit 1
fi

# ---------- t=0: peers 1 and 2 ----------
SECONDS=0
say "starting peers 1 and 2 (tracker at $TRACKER_IP:$TRACKER_PORT)"
start_peer 1 --share "$SMALL_FILE" "$SMALL_DESCRIPTION"
start_peer 2 --share "$LARGE_FILE" "$LARGE_DESCRIPTION"

# ---------- t=30: peers 3-8 ----------
wait_until "$SECOND_GROUP_TIME"
say "starting peers $SECOND_GROUP"
for n in $SECOND_GROUP; do start_peer "$n" --get "$SMALL_FILE" --get "$LARGE_FILE"; done

# ---------- t=90: peers 9-13, then stop peers 1 and 2 ----------
wait_until "$THIRD_GROUP_TIME"
say "starting peers $THIRD_GROUP"
for n in $THIRD_GROUP; do start_peer "$n" --get "$SMALL_FILE" --get "$LARGE_FILE"; done
for n in 1 2; do
    kill "${PIDS[$n]}" 2>/dev/null     # the peer prints "PeerN terminated" as it stops
    wait "${PIDS[$n]}" 2>/dev/null
    unset "PIDS[$n]"
done

# ---------- wait for every download to finish ----------
check_downloads
while [ "$REMAINING" -gt 0 ] && [ "$SECONDS" -lt "$FINISH_TIMEOUT" ]; do
    sleep 1
    check_downloads
done

echo
if [ "$REMAINING" -eq 0 ]; then
    say "all downloads finished; every peer has both files in its shared folder (MD5 checked)"
    for n in $DOWNLOADERS; do
        echo "Peer$n shared folder:"
        ls -lh "peer$n/shared/$SMALL_FILE" "peer$n/shared/$LARGE_FILE"
    done
    echo "Original large file and Peer13 MD5 checksums:"
    md5sum "$seed_dir/$LARGE_FILE" "peer13/shared/$LARGE_FILE"
else
    say "$REMAINING download(s) did not finish; see demo_run/logs/peerN.log"
fi
for n in $DOWNLOADERS; do
    line=$(printf '  Peer%-3s' "$n")
    for f in "$SMALL_FILE" "$LARGE_FILE"; do
        if [ -n "${DONE_AT[$n:$f]:-}" ]; then
            line+=$(printf '  %s in %3ss' "$f" "$((DONE_AT[$n:$f] - STARTED_AT[$n]))")
        else
            line+="  $f MISSING"
        fi
    done
    echo "$line"
done
echo "Peers $DOWNLOADERS keep running and sharing. Press Ctrl+C to stop them."

# Keep running until Ctrl+C (the trap above stops everything)
while true; do sleep 1; done
