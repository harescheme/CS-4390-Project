#!/usr/bin/env bash
set -euo pipefail

script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
project_dir=$(cd -- "$script_dir/.." && pwd)
if (( $# > 1 )); then
    echo "Usage: $0 [CONFIG_FILE]" >&2
    exit 1
fi
config_file=$(realpath -- "${1:-$script_dir/demo.cfg}")
cd -- "$project_dir"
config_dir=$(dirname -- "$config_file")
source "$config_file"
small_file=$(cd "$config_dir" && realpath -- "$SMALL_FILE")
large_file=$(cd "$config_dir" && realpath -- "$LARGE_FILE")
if [[ ! -f $small_file || ! -r $small_file || ! -f $large_file || ! -r $large_file ]]; then
    echo "Set SMALL_FILE and LARGE_FILE in $config_file to readable files." >&2
    exit 1
fi
small_name=$(basename -- "$small_file")
large_name=$(basename -- "$large_file")

for name in "$small_name" "$large_name"; do
    if [[ ! $name =~ ^[a-zA-Z0-9._-]+$ ]]; then
        echo "File names must contain only letters, numbers, dots, underscores, or hyphens." >&2
        exit 1
    fi
done
if [[ $small_name == "$large_name" ]]; then
    echo "The two files must have different names." >&2
    exit 1
fi

for value in "$TRACKER_PORT" "$FIRST_PEER_PORT" "$UPDATE_INTERVAL" "$FIRST_WAVE_DELAY" "$SECOND_WAVE_DELAY" "$FIRST_WAVE_COUNT" "$SECOND_WAVE_COUNT" "$STARTUP_TIMEOUT"; do
    if [[ ! $value =~ ^(0|[1-9][0-9]*)$ || ${#value} -gt 9 ]]; then
        echo "Ports, intervals, and delays must be nonnegative integers." >&2
        exit 1
    fi
done
total_peers=$((2 + FIRST_WAVE_COUNT + SECOND_WAVE_COUNT))
if (( TRACKER_PORT < 1 || TRACKER_PORT > 65535 || FIRST_PEER_PORT < 1 ||
      FIRST_PEER_PORT + total_peers - 1 > 65535 || UPDATE_INTERVAL < 1 ||
      SECOND_WAVE_DELAY < FIRST_WAVE_DELAY || FIRST_WAVE_COUNT < 1 || SECOND_WAVE_COUNT < 1 ||
      STARTUP_TIMEOUT < 1 ||
      (TRACKER_PORT >= FIRST_PEER_PORT && TRACKER_PORT <= FIRST_PEER_PORT + total_peers - 1) )); then
    echo "Invalid ports, interval, or wave delays." >&2
    exit 1
fi

make -C "$project_dir"
run_dir="$script_dir/demo_run"
if [[ -L $run_dir ]]; then
    echo "Refusing to clear a symlink: $run_dir" >&2
    exit 1
fi
rm -rf -- "$run_dir"
mkdir -p "$run_dir"
tracker_pid=
peer_pids=()
input_fds=()
declare -A completed_files=()

cleanup() {
    local pid fd
    for pid in "${peer_pids[@]}" "$tracker_pid"; do
        if [[ -n $pid ]]; then
            kill "$pid" 2>/dev/null || true
        fi
    done
    for fd in "${input_fds[@]}"; do
        exec {fd}>&-
    done
    wait 2>/dev/null || true
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

wait_ready() {
    local pid=$1 log=$2 message=$3
    local deadline=$((SECONDS + STARTUP_TIMEOUT))
    while (( SECONDS < deadline )); do
        if ! kill -0 "$pid" 2>/dev/null; then
            if [[ -f $log ]]; then cat "$log" >&2; fi
            exit 1
        fi
        if [[ -f $log ]] && grep -Fq -- "$message" "$log"; then
            return
        fi
        sleep "$STARTUP_POLL"
    done
    echo "Startup timed out: $log" >&2
    exit 1
}

report_downloads() {
    local number name key message
    for number in "${!peer_pids[@]}"; do
        if (( number <= 2 )); then continue; fi
        if [[ ! -f $run_dir/peer$number/peer.log ]]; then continue; fi
        for name in "$small_name" "$large_name"; do
            key="$number/$name"
            if [[ -n ${completed_files[$key]:-} ]]; then continue; fi
            if message=$(grep -Fm1 -- "File $name download complete, MD5 OK in " "$run_dir/peer$number/peer.log"); then
                echo "Peer$number successfully received $name (MD5 OK) in ${message##*MD5 OK in }"
                completed_files[$key]=1
            fi
        done
    done
}

start_peer() {
    local number=$1 input_fd output_fd
    local dir="$run_dir/peer$number"
    local port=$((FIRST_PEER_PORT + number - 1))
    mkdir -p "$dir/shared"
    printf '%s\n%s\n%s\n' "$TRACKER_PORT" "$TRACKER_IP" "$UPDATE_INTERVAL" > "$dir/clientThreadConfig.cfg"
    printf 'threads = %s\nsegment_size = %s\nchunk_delay_ms = 0\n' "$DOWNLOAD_WORKERS" "$SEGMENT_SIZE" > "$dir/downloadConfig.cfg"
    printf '%s\nshared\n' "$port" > "$dir/serverThreadConfig.cfg"
    { coproc PEER { cd "$dir" && exec "$project_dir/build/peer/peer" > peer.log 2>&1; }; } 2>/dev/null
    input_fd=${PEER[1]}
    output_fd=${PEER[0]}
    exec {output_fd}<&-
    input_fds+=("$input_fd")
    peer_pids[number]=$PEER_PID
    wait_ready "${peer_pids[number]}" "$dir/peer.log" 'Peer server listening'
    echo "Peer$number started (port $port)"
    if (( number <= 2 )); then
        wait_ready "${peer_pids[number]}" "$dir/peer.log" 'createtracker succ'
        local name=$small_name
        if (( number == 2 )); then name=$large_name; fi
        echo "Peer$number: createtracker $name succ"
    else
        echo "Peer$number: REQ LIST"
        echo "Peer$number: GET $small_name.track"
        echo "Peer$number: GET $large_name.track"
        printf 'REQ LIST\nGET %s.track\nGET %s.track\n' "$small_name" "$large_name" >&"$input_fd"
    fi
    report_downloads
}

wait_until() {
    while (( SECONDS < start_time + $1 )); do
        report_downloads
        sleep 1
    done
}

mkdir -p "$run_dir/tracker" "$run_dir/peer1/shared" "$run_dir/peer2/shared"
echo "Copying $small_name to Peer1's shared folder..."
cp -- "$small_file" "$run_dir/peer1/shared/"
echo "Finished copying $small_name."
echo "Copying $large_name to Peer2's shared folder..."
cp -- "$large_file" "$run_dir/peer2/shared/"
echo "Finished copying $large_name."
printf '%s\ntorrents\n%s\n' "$TRACKER_PORT" "$UPDATE_INTERVAL" > "$run_dir/tracker/sconfig"
echo "Logs and shared folders: $run_dir"
start_time=$SECONDS
(cd "$run_dir/tracker" && exec "$project_dir/build/tracker/tracker" > tracker.log 2>&1) &
tracker_pid=$!
wait_ready "$tracker_pid" "$run_dir/tracker/tracker.log" 'Listening on port'
start_peer 1
start_peer 2

wait_until "$FIRST_WAVE_DELAY"
for ((number = 3; number <= 2 + FIRST_WAVE_COUNT; number++)); do
    start_peer "$number"
done

wait_until "$SECOND_WAVE_DELAY"
for ((number = 3 + FIRST_WAVE_COUNT; number <= total_peers; number++)); do
    start_peer "$number"
done

for number in 1 2; do
    kill "${peer_pids[number]}"
    wait "${peer_pids[number]}" 2>/dev/null || true
    unset 'peer_pids[number]'
    echo "Peer$number terminated"
done

echo "Demo running. Press Ctrl+C to stop all remaining processes."
while kill -0 "$tracker_pid" 2>/dev/null; do
    report_downloads
    if (( ${#completed_files[@]} == 2 * (total_peers - 2) )); then
        echo "All downloading peers received both files. Stopping demo."
        exit 0
    fi
    sleep 1
done
wait "$tracker_pid"
