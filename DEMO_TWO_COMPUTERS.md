# Final demo with two computers

Use the root-level `start_demo.sh` and `demo.cfg` for this guide. Set up both computers using the sections below, then follow the presentation checklist in order for the assessed demo.

| Computer | Runs |
|---|---|
| A | Tracker server |
| B | `start_demo.sh`, which starts peers 1–13 |

Both computers need the project source, Linux or WSL, Bash, Make, a C++17 compiler, and OpenSSL development headers. On Ubuntu or Debian, install the build dependencies with:

```bash
sudo apt update
sudo apt install build-essential libssl-dev
```

Run the following commands from the project root on each computer.

## 1. Start the tracker on computer A

Find computer A's LAN IPv4 address:

```bash
hostname -I
```

Use an address computer B can reach, for example `192.168.1.10`. With WSL, its private address may require additional network configuration. Verify connectivity in step 2 before starting the demo.

Build the program:

```bash
make -f Makefile
```

Edit `build/tracker/sconfig` with the listening port, tracker directory, and dead-peer timeout, one per line:

```bash
printf '1234\ntorrents\n25\n' > build/tracker/sconfig
```

Before each demo, stop any previous tracker with Ctrl+C, then clear its tracker files and start it:

```bash
mkdir -p build/tracker/torrents
rm -f -- build/tracker/torrents/*.track
(cd build/tracker && ./tracker)
```

Keep this terminal open. Allow incoming TCP port **1234** through computer A's firewall if required.

## 2. Configure computer B

Edit the root-level `demo.cfg`. Set computer A's reachable address and disable the local tracker:

```bash
TRACKER_IP=192.168.1.10
TRACKER_PORT=1234
START_TRACKER=no
```

Replace the example address with computer A's address. `127.0.0.1` would connect to computer B itself.

The remote tracker reads its settings from computer A's `build/tracker/sconfig`. Changing `TRACKER_DIR` or `DEAD_PEER_TIMEOUT` in computer B's `demo.cfg` does not configure the remote tracker.

Keep these settings for the required timeline:

```bash
PEER_BASE_PORT=6000
UPDATE_INTERVAL=10
SECOND_GROUP_TIME=30
SECOND_GROUP="3 4 5 6 7 8"
THIRD_GROUP_TIME=90
THIRD_GROUP="9 10 11 12 13"
FINISH_TIMEOUT=300
```

Peers listen on ports **6001–6013**. Ensure those ports are available and local connections between the peers are permitted. The numbered demo guidelines specify six peers in the first group, although their introductory sentence says five.

Check the tracker connection from computer B:

```bash
bash -c 'exec 3<>/dev/tcp/192.168.1.10/1234'
```

Use the same address and port as `demo.cfg`. No output and exit status zero indicate a successful connection. A refused connection usually means the tracker is not listening at that address and port. A timeout suggests a routing or firewall problem.

### Configuration filenames

Use these names exactly. The C++ programs read them from their working directory.

| File | Location | Format |
|---|---|---|
| `sconfig` | `build/tracker/` on computer A, or `demo_run/tracker/` for a local rehearsal | Tracker port, tracker-file directory, dead-peer timeout, one per line |
| `clientThreadConfig.cfg` | Each `demo_run/peerN/` folder on computer B | Tracker port, tracker IP, update interval in seconds, one per line |
| `serverThreadConfig.cfg` | Each `demo_run/peerN/` folder on computer B | Peer listening port, shared folder, one per line |
| `downloadConfig.cfg` | Each `demo_run/peerN/` folder on computer B | Download settings as `key = value` |

Examples are in `config/` with `.example` appended to each filename. `make` creates `build/tracker/sconfig` from its example if missing and preserves later edits. No root-level `sconfig` is needed. The demo script writes the peer configs automatically. A peer obtains its own IP automatically, so its own IP is not stored in these files.

For a manual peer run, enter `demo_run/peerN/` and run `../../build/peer/peer` after configuring its files.

## 3. Choose the shared files and transfer settings

The script uses `demo_files/` on computer B. It generates files when they are missing or their sizes differ from the configured sizes. To use your own files, put them in that folder and set their filenames and exact byte sizes in `demo.cfg`. Check sizes with:

```bash
stat -c '%n: %s bytes' demo_files/*
```

**A size mismatch causes the script to replace the corresponding file.** Back up any files you want to preserve.

Use a small first file and a larger second file. For generated demo data, one possible starting point is:

```bash
SMALL_FILE=small.bin
SMALL_SIZE=65536
SMALL_DESCRIPTION=Small_demo_file
LARGE_FILE=large.bin
LARGE_SIZE=6912871
LARGE_DESCRIPTION=Large_demo_file
DOWNLOAD_THREADS=2
SEGMENT_SIZE=65536
CHUNK_DELAY_MS=25
```

`CHUNK_DELAY_MS` pauses after each successful 1024-byte request to simulate a slower connection. Rehearse with the selected files and settings to confirm the large file takes at least **80 seconds to download**. Initial file generation, copying, and checksum preparation happen before the demo clock starts and do not count toward that requirement.

The peers must collectively obtain every part of the large file before the original seeds stop at 90 seconds. If later downloads stall, inspect the peer logs for missing ranges and adjust the file size or transfer settings during rehearsal.

## 4. Run the demo on computer B

```bash
bash ./start_demo.sh
```

Compiled programs stay in `build/`. All demo peer folders, logs, and the optional local tracker run under ignored `demo_run/`. The script remains in the project root and can be launched from any working directory. Original shared files stay in `demo_files/`.

The script builds the programs, prepares the files, recreates each peer's `shared` and `cache` folders, writes its configuration, and checks the tracker connection. Previous downloaded files and progress in those peer folders are cleared.

Once preparation finishes, the clock starts:

| Time | Event |
|---|---|
| 0 seconds | Peers 1 and 2 start and register their small and large files |
| 30 seconds | Peers 3–8 start, request LIST, and request both files |
| 90 seconds | Peers 9–13 start and request both files, then peers 1 and 2 stop |
| Afterward | The script waits for completion, checks file MD5 values, and prints a summary |

The terminal shows peer activity and a final summary with each file's elapsed time or `MISSING`. The summary timings are measured from each downloading peer's startup and include work done before completion is detected.

## 5. Inspect results and stop

On computer B:

- Downloaded files are in `demo_run/peerN/shared/`.
- Peer details are in `demo_run/logs/peerN.log`.
- Build output is in `demo_run/logs/build.log`.
- Incomplete download records remain in `demo_run/peerN/cache/` until completion or the next demo run.

For example:

```bash
tail -f demo_run/logs/peer9.log
md5sum demo_files/large.bin demo_run/peer9/shared/large.bin
```

Use your configured large filename. Matching hashes confirm that peer's copy matches the original.

This script keeps peers running and sharing after the summary, including when `FINISH_TIMEOUT` is reached. Press **Ctrl+C on computer B** to stop the script and its peers. Then press **Ctrl+C on computer A** to stop the tracker.

For another run, clear the tracker files on computer A before restarting its tracker, then run the script again on computer B.

## Presentation commands in order

Run every command from the project root on the specified computer. Second terminals must also be opened in the project root.

### 1. Computer A: build and show its IP

```bash
make -f Makefile
hostname -I
```

Write down the reachable LAN IP, for example `192.168.1.10`.

### 2. Computer A: configure the tracker and show its empty folder

Stop any previous tracker first with Ctrl+C.

```bash
printf '1234\ntorrents\n25\n' > build/tracker/sconfig
mkdir -p build/tracker/torrents
rm -f -- build/tracker/torrents/*.track
cat build/tracker/sconfig
ls -la build/tracker/torrents
```

### 3. Computer B: configure and prepare the peers

```bash
hostname -I
nano demo.cfg
```

Set these values using computer A's actual IP, then save the file:

```bash
TRACKER_IP=192.168.1.10
START_TRACKER=no
```

Prepare the demo:

```bash
bash ./start_demo.sh --prepare
```

This builds the programs and shows the config and files in Peer1 and Peer2's shared folders. No tracker or peers are started yet.

### 4. Computer A: start the tracker

```bash
(cd build/tracker && ./tracker)
```

Leave this terminal running.

### 5. Computer B: start the timed demo

```bash
bash ./start_demo.sh
```

Keep this terminal visible for registration messages, peer launches at 30 and 90 seconds, and seed termination messages. Segment transfers and their source peers are logged in `demo_run/logs/peerN.log`. To show them for a peer, run `tail -f demo_run/logs/peer3.log` in a second terminal.

### 6. Computer A: show the created tracker files

After the two `createtracker` messages appear, use a second terminal:

```bash
ls -lh build/tracker/torrents/*.track
cat build/tracker/torrents/*.track
```

### 7. Computer B: show downloaded files and matching checksums

After completion, use a second terminal:

```bash
source ./demo.cfg

for n in {3..13}; do
    echo "Peer$n shared folder:"
    ls -lh "demo_run/peer$n/shared/$SMALL_FILE" "demo_run/peer$n/shared/$LARGE_FILE"
done

md5sum "demo_files/$LARGE_FILE" "demo_run/peer13/shared/$LARGE_FILE"
```

The final two checksum values must match. The script also prints these file listings and checksum evidence automatically when all downloads finish.

### 8. Stop the demo

Press **Ctrl+C in computer B's demo terminal**, then **Ctrl+C in computer A's tracker terminal**.

### Short design answers

- **Tracker:** stores file metadata, peer endpoints, available byte ranges, and timestamps. File data travels directly between peers.
- **Discovery:** LIST finds files and GET retrieves a tracker whose checksum is verified before use.
- **Downloads:** workers fetch different segments from different available peers. Each request is at most 1024 bytes. Each download independently shuffles its segment order and prefers sources with the newest timestamps. Random ordering reduces synchronized requests but does not guarantee every segment survives seed termination.
- **Sharing updates:** completed segments are advertised immediately. Periodic updates refresh availability and incomplete downloads' peer lists.
- **Failures:** failed peers are temporarily skipped while workers try other sources. The tracker removes peers whose updates expire.
- **Restart:** cached trackers and progress records allow incomplete downloads to resume.
- **Integrity:** final file MD5 must match the tracker before a download is reported complete.
- **Configuration:** the peer learns its own IP from its network connection. Tracker address, listening ports, shared directories, and update intervals are configured before startup.

### Rehearsal result

A local test with shuffled segment orders and the normal 0/30/90-second timeline still lost access to large-file segments when the seeds stopped. All small-file downloads finished, but the large-file downloads stalled. Randomization alone does not ensure that the remaining peers collectively retain every segment. Resolve that coverage issue before relying on the final demo.
