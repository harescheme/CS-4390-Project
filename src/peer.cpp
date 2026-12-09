// Peer program: shares files with other peers and downloads files from them.
//
//  - A server thread answers <GET filename start end> requests from other peers (at most 1024 bytes each).
//  - Downloads split a file into segments and go through them in order, starting at the segment the fewest
//    peers have (so peers that start together fetch different parts) and wrapping around. Each segment is
//    fetched in 1024-byte chunks from the peer with the newest timestamp; several threads run at once,
//    each on a different peer.
//  - A periodic thread sends updatetracker for every shared file and refreshes the tracker files of
//    incomplete downloads.
//  - Commands can be typed at the prompt, or run automatically with --share / --get (used by the starter script).
#include <iostream>
#include <fstream>
#include <filesystem>
#include <thread>
#include <mutex>
#include <memory>
#include <map>
#include <set>
#include <algorithm>
#include <tuple>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>

#include <unistd.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>

#include "socket_helper.hpp"
#include "config.hpp"
#include "trackerfile.hpp"

namespace fs = std::filesystem;

static peer_config config;
static const fs::path cache_dir = "cache";       // local tracker cache and download progress records
constexpr size_t MAX_CHUNK_SIZE = 1024;          // strict upper limit for one GET between peers
constexpr int SOCKET_TIMEOUT_SECONDS = 5;        // a peer that stops answering is treated as failed
constexpr int RETRY_FAILED_PEER_SECONDS = 10;    // how long a failed peer is skipped before trying it again

static std::string peer_name = "Peer";           // shown at the start of every line, e.g. "Peer3"
static std::string own_ip = "127.0.0.1";         // this peer's IP as seen by the tracker

// -- logging --

static std::mutex log_mutex;

// Prints one demo message on the screen, prefixed with this peer's name; safe to call from any thread
static void log_line(const std::string &message) {
    std::lock_guard<std::mutex> lock(log_mutex);
    std::cout << peer_name << ": " << message << std::endl;
}

// Details (replies, retries, periodic updates, errors) go to stderr: on screen when typing commands by hand,
// in logs/peerN.log when started by the demo script, which keeps the screen to the demo's messages
static void log_detail(const std::string &message) {
    std::lock_guard<std::mutex> lock(log_mutex);
    std::cerr << peer_name << ": " << message << std::endl;
}

// -- download state (shared by the server thread, download threads and periodic thread) --

struct download_state {
    std::string filename;
    size_t filesize = 0;
    std::string md5;
    size_t num_segments = 0;
    fs::path out_path;                        // the file in the shared folder being filled in
    fs::path progress_path;                   // cache/<file>.progress: one finished segment number per line
    fs::path track_path;                      // cache/<file>.track
    int out_fd = -1;

    std::mutex mtx;                           // protects everything below
    std::vector<peer_tracker_file> peers;     // other peers from the latest tracker file
    std::vector<bool> done, in_flight;
    std::map<std::string, int> in_use;        // "ip:port" -> number of threads using it (0 or 1)
    std::map<std::string, long long> retry_after;   // "ip:port" -> time a failed peer may be tried again
    bool finished = false;
    size_t start_seg = 0;                     // where this peer's pass through the segments begins
    size_t waiting_logged_for = SIZE_MAX;     // segment we last printed "waiting for a peer" about

    std::mutex update_mtx;                    // keeps updatetracker messages in order
    size_t reported_start = 0, reported_end = 0;   // byte range last reported to the tracker
};

static std::mutex downloads_mutex;
static std::map<std::string, std::shared_ptr<download_state>> downloads;   // filename -> active download

static std::shared_ptr<download_state> find_download(const std::string &filename) {
    std::lock_guard<std::mutex> lock(downloads_mutex);
    auto it = downloads.find(filename);
    return it == downloads.end() ? nullptr : it->second;
}

static size_t segment_start(const download_state &, size_t seg) {
    return seg * config.segment_size;
}

static size_t segment_end(const download_state &st, size_t seg) {
    return std::min((seg + 1) * config.segment_size, st.filesize);
}

// The longest run of finished segments, as a byte range [start, end); the tracker file holds one
// range per peer, so this is what the peer reports (caller holds st.mtx)
static std::pair<size_t, size_t> held_range(const download_state &st) {
    size_t best_start = 0, best_len = 0;
    for (size_t seg = 0; seg < st.num_segments;) {
        if (!st.done[seg]) {
            seg++;
            continue;
        }
        size_t run_start = seg;
        while (seg < st.num_segments && st.done[seg]) seg++;
        if (seg - run_start > best_len) {
            best_start = run_start;
            best_len = seg - run_start;
        }
    }
    if (best_len == 0) return {0, 0};
    return {segment_start(st, best_start), std::min((best_start + best_len) * config.segment_size, st.filesize)};
}

static std::string ip_string(const struct in_addr &ip) {
    char buf[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &ip, buf, sizeof(buf));
    return buf;
}

static std::string peer_key(const peer_tracker_file &p) {
    return ip_string(p.ip_address) + ":" + std::to_string(p.port);
}

// True if a tracker entry describes this peer itself
static bool is_self(const peer_tracker_file &p) {
    if (p.port != config.listen_port) return false;
    std::string ip = ip_string(p.ip_address);
    return ip == own_ip || ip.rfind("127.", 0) == 0;
}

// -- server --

static void send_peer_reply(int connfd, const std::string &message) {
    socket_writer writer(connfd);
    writer << "<" + message + ">" << '\n';
    if (writer.flush()) {
        log_detail("failed to send response to a peer");
    }
}

// True if this peer has every byte of [start, end) of the file. Files being downloaded only
// count the segments that are finished; other files in the shared folder are complete
static bool holds_range(const std::string &filename, size_t start, size_t end) {
    std::shared_ptr<download_state> st = find_download(filename);
    if (st == nullptr) return true;
    std::lock_guard<std::mutex> lock(st->mtx);
    if (st->finished) return true;
    for (size_t seg = start / config.segment_size; seg * config.segment_size < end; seg++) {
        if (seg >= st->num_segments || !st->done[seg]) return false;
    }
    return true;
}

// Answers <GET filename start_byte end_byte>: <GET ok N>\n followed by N raw bytes,
// <GET invalid> for more than 1024 bytes, <GET ferr> if this peer does not have the bytes
void peer_get_handler(int connfd, const std::vector<std::string> &args) {
    if (args.size() != 4) {
        send_peer_reply(connfd, "GET fail");
        return;
    }

    size_t start_byte, end_byte;
    try {
        start_byte = std::stoul(args[2]);
        end_byte = std::stoul(args[3]);
    } catch (...) {
        send_peer_reply(connfd, "GET fail");
        return;
    }
    if (end_byte <= start_byte) {
        send_peer_reply(connfd, "GET fail");
        return;
    }

    if (end_byte - start_byte > MAX_CHUNK_SIZE) {
        log_detail("rejected GET for " + std::to_string(end_byte - start_byte) + " bytes of " + args[1] +
                  " (limit " + std::to_string(MAX_CHUNK_SIZE) + ")");
        send_peer_reply(connfd, "GET invalid");
        return;
    }

    std::string filename = fs::path(args[1]).filename().string();   // no paths outside the shared folder
    fs::path filepath = fs::path(config.shared_dir) / filename;
    std::error_code ec;
    size_t filesize = fs::file_size(filepath, ec);
    if (ec || end_byte > filesize || !holds_range(filename, start_byte, end_byte)) {
        send_peer_reply(connfd, "GET ferr");
        return;
    }

    int fd = open(filepath.c_str(), O_RDONLY);
    std::string data(end_byte - start_byte, '\0');
    ssize_t n = fd < 0 ? -1 : pread(fd, &data[0], data.size(), start_byte);
    if (fd >= 0) close(fd);
    if (n != static_cast<ssize_t>(data.size())) {
        send_peer_reply(connfd, "GET fail");
        return;
    }

    socket_writer writer(connfd);
    writer << "<GET ok " << data.size() << ">\n" << data;
    if (writer.flush()) {
        log_detail("failed to send data to a peer");
    }
}

// A downloading peer may send several GET requests on one connection; answer them until it closes
static void handle_peer_request(int connfd) {
    socket_reader reader(connfd);
    while (true) {
        std::string line;
        if (reader.read_line(line) < 0) {
            return;
        }

        std::vector<std::string> args = split_string(strip_brackets(line), ' ');
        if (args.empty()) {
            return;
        }

        if (args[0] == "GET") {
            peer_get_handler(connfd, args);
        } else {
            log_detail("unknown request from a peer: " + args[0]);
            return;
        }
    }
}

// Listens for other peers; each connection is handled by its own thread
static void peer_server_loop(int fd) {
    while (true) {
        int connfd = accept(fd, nullptr, nullptr);
        if (connfd < 0) {
            continue;
        }

        std::thread([connfd]() {
            handle_peer_request(connfd);
            close(connfd);
        }).detach();
    }
}

// Opens the listening socket before anything else, so a port clash is reported right away
static int start_peer_server() {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        log_detail("socket() failed");
        return -1;
    }

    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config.listen_port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(fd, (const sockaddr *) &addr, sizeof(addr)) || listen(fd, SOMAXCONN)) {
        log_detail("cannot listen on port " + std::to_string(config.listen_port) + " (is another peer using it?)");
        close(fd);
        return -1;
    }
    std::thread(peer_server_loop, fd).detach();
    return fd;
}

// -- client --

// Connects to ip:port with send/receive timeouts. Returns the socket, or -1 on error
static int connect_to(const std::string &ip, int port) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (!inet_aton(ip.c_str(), &addr.sin_addr)) {
        log_detail("invalid IP address " + ip);
        return -1;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        log_detail("socket() failed");
        return -1;
    }

    // On Linux the send timeout also limits how long connect() may take
    timeval timeout{SOCKET_TIMEOUT_SECONDS, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    if (connect(fd, (const sockaddr *) &addr, sizeof(addr))) {
        close(fd);
        return -1;
    }
    return fd;
}

// Sends one request line wrapped in < >. Returns false if it could not be sent
static bool send_request(int fd, const std::string &request) {
    socket_writer writer(fd);
    writer << "<" + request + ">" << '\n';
    return writer.flush() == 0;
}

// Connects to the tracker and sends one request line. Returns the socket, or -1 on error
static int send_to_tracker(const std::string &request) {
    int fd = connect_to(config.tracker_ip, config.tracker_port);
    if (fd < 0) {
        log_detail("cannot connect to tracker " + config.tracker_ip + ":" + std::to_string(config.tracker_port));
        return -1;
    }
    if (!send_request(fd, request)) {
        log_detail("failed to send request to tracker");
        close(fd);
        return -1;
    }
    return fd;
}

// Connects to a peer and sends one request line. Returns the socket, or -1 on error
static int send_to_peers(const std::string &request, const std::string &serverIP, int serverPort) {
    int fd = connect_to(serverIP, serverPort);
    if (fd < 0) return -1;
    if (!send_request(fd, request)) {
        close(fd);
        return -1;
    }
    return fd;
}

// Sends a request to the tracker and returns its one-line reply without the < > ("" on failure)
static std::string tracker_one_line(const std::string &request) {
    int fd = send_to_tracker(request);
    if (fd < 0) return "";
    socket_reader reader(fd);
    std::string reply;
    if (reader.read_line(reply) < 0) reply.clear();
    close(fd);
    return strip_brackets(reply);
}

// This peer's IP as the tracker sees it: a UDP connect sends nothing but makes the OS pick the interface
static std::string detect_own_ip() {
    std::string ip = "127.0.0.1";
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config.tracker_port);
    if (fd >= 0 && inet_aton(config.tracker_ip.c_str(), &addr.sin_addr) &&
        connect(fd, (const sockaddr *) &addr, sizeof(addr)) == 0) {
        sockaddr_in local{};
        socklen_t len = sizeof(local);
        if (getsockname(fd, (sockaddr *) &local, &len) == 0) {
            ip = ip_string(local.sin_addr);
        }
    }
    if (fd >= 0) close(fd);
    return ip;
}

// -- download --

// Sends updatetracker for the range of a file this peer holds, if it changed since the last report
static void report_progress(download_state &st, bool force) {
    std::lock_guard<std::mutex> update_lock(st.update_mtx);
    std::pair<size_t, size_t> range;
    {
        std::lock_guard<std::mutex> lock(st.mtx);
        range = st.finished ? std::make_pair(size_t(0), st.filesize) : held_range(st);
    }
    auto [start, end] = range;
    if (end == 0 || (!force && start == st.reported_start && end == st.reported_end)) return;

    std::string reply = tracker_one_line("updatetracker " + st.filename + " " + std::to_string(start) + " " +
                                         std::to_string(end) + " " + own_ip + " " + std::to_string(config.listen_port));
    if (reply.size() >= 4 && reply.compare(reply.size() - 4, 4, "succ") == 0) {
        st.reported_start = start;
        st.reported_end = end;
    } else {
        log_detail("updatetracker " + st.filename + " failed (" + (reply.empty() ? "no reply" : reply) + ")");
    }
}

// Downloads bytes [start, end) from one peer over one connection, 1024 bytes per request.
// Returns true and fills data on success
static bool fetch_segment(const std::string &ip, int port, const std::string &filename,
                          size_t start, size_t end, std::string &data) {
    // The first request opens the connection; the rest reuse it
    std::string first = "GET " + filename + " " + std::to_string(start) + " " +
                        std::to_string(std::min(start + MAX_CHUNK_SIZE, end));
    int fd = send_to_peers(first, ip, port);
    if (fd < 0) return false;

    socket_reader reader(fd);
    data.clear();
    bool ok = true;
    for (size_t off = start; off < end && ok; off += MAX_CHUNK_SIZE) {
        size_t chunk_end = std::min(off + MAX_CHUNK_SIZE, end);
        std::string header;
        ok = (off == start ||
              send_request(fd, "GET " + filename + " " + std::to_string(off) + " " + std::to_string(chunk_end))) &&
             reader.read_line(header) == 0 &&
             strip_brackets(header) == "GET ok " + std::to_string(chunk_end - off);
        if (ok) {
            std::string chunk(chunk_end - off, '\0');
            ok = reader.read_data(&chunk[0], chunk.size()) == 0;
            data += chunk;
        }
        if (ok && config.chunk_delay_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(config.chunk_delay_ms));
        }
    }
    close(fd);
    return ok;
}

// One download thread: goes through the segments in order from start_seg and takes the first unfinished one
// that a free peer has, downloads it from the peer with the newest timestamp that has it and that no other
// thread is using, writes it, and reports to the tracker
static void download_worker(std::shared_ptr<download_state> st) {
    while (true) {
        size_t seg = SIZE_MAX;
        peer_tracker_file source{};
        {
            std::lock_guard<std::mutex> lock(st->mtx);
            if (std::find(st->done.begin(), st->done.end(), false) == st->done.end()) return;

            long long now = current_timestamp();
            size_t first_open = SIZE_MAX;   // first segment in order that nobody is working on
            bool first_has_holder = false;
            for (size_t k = 0; k < st->num_segments && seg == SIZE_MAX; k++) {
                size_t candidate = (st->start_seg + k) % st->num_segments;
                if (st->done[candidate] || st->in_flight[candidate]) continue;

                const peer_tracker_file *best = nullptr;
                bool anyone_has_it = false;
                for (const peer_tracker_file &p : st->peers) {
                    if (p.start_byte > segment_start(*st, candidate) || p.end_byte < segment_end(*st, candidate)) continue;
                    std::string key = peer_key(p);
                    if (st->retry_after.count(key) && st->retry_after[key] > now) continue;
                    anyone_has_it = true;
                    if (st->in_use[key] > 0) continue;   // each thread talks to a different peer
                    if (best == nullptr || p.timestamp > best->timestamp) best = &p;
                }
                if (first_open == SIZE_MAX) {
                    first_open = candidate;
                    first_has_holder = anyone_has_it;
                }
                if (best != nullptr) {
                    seg = candidate;
                    source = *best;
                    st->in_flight[seg] = true;
                    st->in_use[peer_key(source)]++;
                }
            }
            if (seg == SIZE_MAX && first_open != SIZE_MAX && !first_has_holder &&
                st->waiting_logged_for != first_open) {
                st->waiting_logged_for = first_open;
                log_detail("waiting for a peer that has bytes " + std::to_string(segment_start(*st, first_open)) +
                         " to " + std::to_string(segment_end(*st, first_open)) + " of " + st->filename);
            }
        }
        if (seg == SIZE_MAX) {
            // Nothing to start right now: other threads hold the free peers, or the tracker data is stale
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }

        size_t start = segment_start(*st, seg), end = segment_end(*st, seg);
        std::string ip = ip_string(source.ip_address);
        {
            // Same form as the demo guidelines: "Peer5 downloading 1024 to 2048 bytes of movie1.avi from <ip> <port>"
            std::lock_guard<std::mutex> lock(log_mutex);
            std::cout << peer_name << " downloading " << start << " to " << end << " bytes of " << st->filename
                      << " from " << ip << " " << source.port << std::endl;
        }

        std::string data;
        bool ok = fetch_segment(ip, source.port, st->filename, start, end, data);
        if (ok) {
            // Write the bytes before recording the segment, so a crash never marks missing data as done
            size_t written = 0;
            while (written < data.size()) {
                ssize_t n = pwrite(st->out_fd, data.data() + written, data.size() - written, start + written);
                if (n <= 0) break;
                written += n;
            }
            ok = written == data.size();
            if (!ok) log_detail("cannot write to " + st->out_path.string());
        }

        {
            std::lock_guard<std::mutex> lock(st->mtx);
            st->in_flight[seg] = false;
            st->in_use[peer_key(source)]--;
            if (ok) {
                st->done[seg] = true;
                std::ofstream(st->progress_path, std::ios::app) << seg << '\n';
            } else {
                // The tracker data may be out of date: skip this peer for a while and use another one
                st->retry_after[peer_key(source)] = current_timestamp() + RETRY_FAILED_PEER_SECONDS;
            }
        }
        if (ok) {
            report_progress(*st, false);   // tell the tracker after each complete segment
        } else {
            log_detail("connection to " + ip + " " + std::to_string(source.port) + " failed, trying another peer");
        }
    }
}

// Runs a download's threads, then checks the finished file
static void run_download(std::shared_ptr<download_state> st) {
    std::vector<std::thread> threads;
    for (int i = 0; i < config.download_threads; i++) {
        threads.emplace_back(download_worker, st);
    }
    for (std::thread &t : threads) t.join();
    close(st->out_fd);

    std::string actual = md5_file(st->out_path.string());
    std::error_code ec;
    if (actual != st->md5) {
        // Start over on the next GET: the stored segments cannot be trusted
        log_detail("file " + st->filename + " failed the MD5 check and was deleted");
        fs::remove(st->out_path, ec);
        fs::remove(st->progress_path, ec);
        std::lock_guard<std::mutex> lock(downloads_mutex);
        downloads.erase(st->filename);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(st->mtx);
        st->finished = true;
    }
    fs::remove(st->progress_path, ec);
    fs::remove(st->track_path, ec);   // the cached tracker file is no longer needed
    log_line("File " + st->filename + " download complete (" + std::to_string(st->filesize) + " bytes, MD5 OK)");
    report_progress(*st, true);
}

// Puts the peers from a tracker file into a download, leaving out this peer itself (caller holds st.mtx)
static void set_download_peers(download_state &st, const tracker_file &tfile) {
    st.peers.clear();
    for (const peer_tracker_file &p : tfile.peers) {
        if (!is_self(p)) st.peers.push_back(p);
    }
}

// Picks where this peer starts going through the segments: among the segments the fewest other peers have,
// the one nearest a point derived from this peer's port. Peers that start at the same time see the same
// tracker data, so the port spreads them over the file and each fetches a different part from the seed
static size_t choose_start_segment(const download_state &st) {
    std::vector<int> holders(st.num_segments, 0);
    for (const peer_tracker_file &p : st.peers) {
        for (size_t seg = 0; seg < st.num_segments; seg++) {
            if (p.start_byte <= segment_start(st, seg) && p.end_byte >= segment_end(st, seg)) holders[seg]++;
        }
    }
    int fewest = *std::min_element(holders.begin(), holders.end());

    const double golden = 0.6180339887498949;   // spreads consecutive ports evenly over [0, 1)
    double spot = config.listen_port * golden;
    size_t preferred = static_cast<size_t>((spot - static_cast<long long>(spot)) * st.num_segments);
    for (size_t k = 0; k < st.num_segments; k++) {
        size_t seg = (preferred + k) % st.num_segments;
        if (holders[seg] == fewest) return seg;
    }
    return 0;
}

// Starts (or resumes) downloading the file described by cache/<file>.track, in the background
static void start_download(const std::string &filename) {
    fs::path track_path = cache_dir / (filename + ".track");
    tracker_file tfile;
    if (!read_tracker_file_at(track_path, tfile)) {
        log_detail("cannot read tracker file " + track_path.string());
        return;
    }

    std::shared_ptr<download_state> existing = find_download(filename);
    if (existing != nullptr) {
        std::lock_guard<std::mutex> lock(existing->mtx);
        if (!existing->finished) {
            set_download_peers(*existing, tfile);   // already downloading: just use the newer peer list
            return;
        }
    }

    auto st = std::make_shared<download_state>();
    st->filename = filename;
    st->filesize = tfile.filesize;
    st->md5 = tfile.md5;
    st->num_segments = (tfile.filesize + config.segment_size - 1) / config.segment_size;
    st->out_path = fs::path(config.shared_dir) / filename;
    st->progress_path = cache_dir / (filename + ".progress");
    st->track_path = track_path;
    st->done.assign(st->num_segments, false);
    st->in_flight.assign(st->num_segments, false);
    set_download_peers(*st, tfile);
    st->start_seg = choose_start_segment(*st);

    std::error_code ec;
    bool have_file = fs::exists(st->out_path, ec) && fs::file_size(st->out_path, ec) == st->filesize;

    // Already complete (e.g. downloaded before): nothing to fetch
    if (have_file && !fs::exists(st->progress_path) && md5_file(st->out_path.string()) == st->md5) {
        fs::remove(track_path, ec);
        log_detail("already have " + filename + ", nothing to download");
        return;
    }

    // Resume: keep the segments recorded as finished, if the partial file is still there
    size_t resumed = 0;
    if (have_file && fs::exists(st->progress_path)) {
        std::ifstream progress(st->progress_path);
        size_t seg;
        while (progress >> seg) {
            if (seg < st->num_segments && !st->done[seg]) {
                st->done[seg] = true;
                resumed++;
            }
        }
    } else {
        fs::remove(st->progress_path, ec);
    }

    st->out_fd = open(st->out_path.c_str(), O_RDWR | O_CREAT | (resumed ? 0 : O_TRUNC), 0644);
    if (st->out_fd < 0 || (!resumed && ftruncate(st->out_fd, st->filesize) != 0)) {
        log_detail("cannot create " + st->out_path.string());
        if (st->out_fd >= 0) close(st->out_fd);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(downloads_mutex);
        downloads[filename] = st;
    }
    if (resumed > 0) {
        log_detail("resuming " + filename + ": " + std::to_string(resumed) + " of " +
                 std::to_string(st->num_segments) + " segments already downloaded");
        report_progress(*st, true);
    } else {
        log_detail("starting download of " + filename + " (" + std::to_string(st->filesize) + " bytes, " +
                 std::to_string(st->num_segments) + " segment(s), starting at byte " +
                 std::to_string(segment_start(*st, st->start_seg)) + ")");
    }
    std::thread(run_download, st).detach();
}

// -- commands --

// Requests <file>.track from the tracker, checks its MD5 and saves it to the cache.
// Returns the file name on success, or "" on failure
static std::string fetch_tracker_file(const std::string &track_name, bool quiet) {
    int fd = send_to_tracker("GET " + track_name);
    if (fd < 0) return "";

    socket_reader reader(fd);
    std::string reply;
    if (reader.read_line(reply) < 0 || strip_brackets(reply) != "REP GET BEGIN") {
        close(fd);
        log_detail("GET " + track_name + " failed: tracker has no such tracker file");
        return "";
    }

    const std::string end_prefix = "REP GET END ";
    std::string content, expected_md5;
    bool complete = false;
    while (true) {
        std::string next;
        if (reader.read_line(next) < 0) break;

        std::string stripped = strip_brackets(next);
        if (stripped.compare(0, end_prefix.size(), end_prefix) == 0) {
            expected_md5 = trim(stripped.substr(end_prefix.size()));
            complete = true;
            break;
        }
        content += next;
    }
    close(fd);

    if (!complete) {
        log_detail("GET " + track_name + " failed: incomplete reply from tracker");
        return "";
    }
    if (md5(content) != expected_md5) {
        log_detail("GET " + track_name + " failed: MD5 mismatch, tracker file discarded");
        return "";
    }

    fs::path cache_path = cache_dir / fs::path(track_name).filename();
    {
        std::ofstream out(cache_path);
        if (!out.is_open() || !(out << content)) {
            log_detail("failed to save tracker file to " + cache_path.string());
            return "";
        }
    }
    std::string filename = cache_path.stem().string();
    if (!quiet) {
        log_detail("tracker file " + track_name + " received, MD5 OK, saved to " + cache_path.string());
    }
    return filename;
}

// REQ LIST: prints the tracker's list of shared files
static void list_command() {
    log_line("REQ LIST");
    int fd = send_to_tracker("REQ LIST");
    if (fd < 0) return;

    socket_reader reader(fd);
    while (true) {
        std::string reply;
        if (reader.read_line(reply) < 0) {
            log_detail("incomplete reply from tracker");
            break;
        }
        reply = strip_brackets(reply);
        log_detail("  " + reply);
        if (reply == "REP LIST END") break;
    }
    close(fd);
}

// GET filename.track: fetches the tracker file, then downloads the file automatically
static void get_command(const std::string &track_name) {
    log_line("GET " + track_name);
    std::string filename = fetch_tracker_file(track_name, false);
    if (!filename.empty()) {
        start_download(filename);
    }
}

// createtracker / updatetracker typed by hand: sent as-is, the reply is printed
static void simple_command(const std::string &line) {
    log_line(line);
    std::string reply = tracker_one_line(line);
    log_detail("  " + (reply.empty() ? "no reply from tracker" : reply));
}

// Shares a complete file from the shared folder: computes its size and MD5 and sends createtracker
static void share_command(const std::string &filename, const std::string &description) {
    fs::path path = fs::path(config.shared_dir) / filename;
    std::error_code ec;
    size_t size = fs::file_size(path, ec);
    std::string file_md5 = ec ? "" : md5_file(path.string());
    if (file_md5.empty()) {
        log_detail("cannot share " + filename + ": not found in " + config.shared_dir);
        return;
    }

    std::string request = "createtracker " + filename + " " + std::to_string(size) + " " + description + " " +
                          file_md5 + " " + own_ip + " " + std::to_string(config.listen_port);
    std::string reply = tracker_one_line(request);
    if (reply == "createtracker succ") {
        log_line(request);
    } else if (reply == "createtracker ferr") {
        // The tracker file exists already (e.g. this peer restarted): just say we have the whole file
        log_detail("tracker file for " + filename + " already exists, sending updatetracker instead");
        log_detail("  " + tracker_one_line("updatetracker " + filename + " 0 " + std::to_string(size) + " " +
                                         own_ip + " " + std::to_string(config.listen_port)));
    } else {
        log_detail(request + " failed (" + (reply.empty() ? "no reply" : reply) + ")");
    }
}

// -- periodic updates --

// Every update interval: sends updatetracker for each file in the shared folder (only printed when the
// shared range changes or the update fails), then refreshes the tracker files of incomplete downloads
static void periodic_loop() {
    std::map<std::string, std::string> last_logged;   // file -> range last printed, "start-end"
    while (true) {
        std::this_thread::sleep_for(std::chrono::seconds(config.update_interval));

        std::error_code ec;
        for (const auto &entry : fs::directory_iterator(config.shared_dir, ec)) {
            if (!entry.is_regular_file()) continue;
            std::string filename = entry.path().filename().string();

            size_t start = 0, end = entry.file_size(ec);
            std::shared_ptr<download_state> st = find_download(filename);
            if (st != nullptr) {
                std::lock_guard<std::mutex> lock(st->mtx);
                if (!st->finished) std::tie(start, end) = held_range(*st);
            } else if (fs::exists(cache_dir / (filename + ".progress"))) {
                continue;   // incomplete file whose download has not been resumed
            }
            if (end == 0) continue;

            std::string request = "updatetracker " + filename + " " + std::to_string(start) + " " +
                                  std::to_string(end) + " " + own_ip + " " + std::to_string(config.listen_port);
            std::string reply = tracker_one_line(request);
            bool ok = reply == "updatetracker " + filename + " succ";
            std::string range = std::to_string(start) + "-" + std::to_string(end);
            if (!ok || last_logged[filename] != range) {
                std::string result = reply.empty() ? "no reply" : reply.substr(reply.find_last_of(' ') + 1);
                log_detail(request + " -> " + result);
                last_logged[filename] = ok ? range : "";
            }
        }

        // Ask for the latest tracker file only for files that are still incomplete
        std::vector<std::shared_ptr<download_state>> active;
        {
            std::lock_guard<std::mutex> lock(downloads_mutex);
            for (auto &[name, st] : downloads) active.push_back(st);
        }
        for (auto &st : active) {
            {
                std::lock_guard<std::mutex> lock(st->mtx);
                if (st->finished) continue;
            }
            if (fetch_tracker_file(st->filename + ".track", true).empty()) continue;
            tracker_file tfile;
            if (read_tracker_file_at(st->track_path, tfile)) {
                std::lock_guard<std::mutex> lock(st->mtx);
                size_t before = st->peers.size();
                set_download_peers(*st, tfile);
                if (st->peers.size() != before) {   // only worth printing when the peer list changed
                    log_detail("refreshed " + st->filename + ".track: " + std::to_string(st->peers.size()) +
                             " other peer(s) listed");
                }
            }
        }
    }
}

// Resumes downloads left unfinished by an earlier run (tracker files still in the cache)
static void resume_incomplete_downloads() {
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(cache_dir, ec)) {
        if (entry.is_regular_file() && entry.path().extension() == ".track") {
            start_download(entry.path().stem().string());
        }
    }
}

// -- termination --

static char terminated_message[64];

// Ctrl+C or the starter script's kill: say so, then exit
static void on_terminate(int) {
    ssize_t ignored = write(STDOUT_FILENO, terminated_message, strlen(terminated_message));
    (void) ignored;
    _exit(0);
}

// Peer name from the folder it runs in: "peer3" -> "Peer3"
static std::string default_peer_name() {
    std::string folder = fs::current_path().filename().string();
    if (folder.empty()) return "Peer";
    folder[0] = static_cast<char>(toupper(folder[0]));
    return folder;
}

static void print_usage() {
    std::cerr << "Usage: ./peer [--name NAME] [--share FILE DESCRIPTION]... [--get FILE]...\n"
                 "  --share  send createtracker for FILE in the shared folder (DESCRIPTION without spaces)\n"
                 "  --get    run REQ LIST, then GET FILE.track and download FILE\n"
                 "Without options, commands are typed at the prompt." << std::endl;
}

int main(int argc, char *argv[]) {
    peer_name = default_peer_name();
    std::vector<std::pair<std::string, std::string>> shares;   // file, description
    std::vector<std::string> gets;
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "--name" && i + 1 < argc) {
            peer_name = argv[++i];
        } else if (arg == "--share" && i + 2 < argc) {
            shares.push_back({argv[i + 1], argv[i + 2]});
            i += 2;
        } else if (arg == "--get" && i + 1 < argc) {
            gets.push_back(argv[++i]);
        } else {
            print_usage();
            return 1;
        }
    }

    if (!load_peer_config("clientThreadConfig.cfg", "serverThreadConfig.cfg", config) ||
        !load_download_config("downloadConfig.cfg", config)) {
        return 1;
    }
    if (config.update_interval < 1) {
        std::cerr << "The update interval in clientThreadConfig.cfg must be at least 1 second" << std::endl;
        return 1;
    }
    std::error_code ec;
    fs::create_directories(config.shared_dir, ec);
    fs::create_directories(cache_dir, ec);
    own_ip = detect_own_ip();

    snprintf(terminated_message, sizeof(terminated_message), "%s terminated\n", peer_name.c_str());
    signal(SIGTERM, on_terminate);
    signal(SIGINT, on_terminate);
    signal(SIGPIPE, SIG_IGN);   // a peer closing early must not kill this process

    if (start_peer_server() < 0) {
        return 1;
    }
    log_detail("started (IP " + own_ip + ", port " + std::to_string(config.listen_port) + ", shared folder " +
             config.shared_dir + ")");

    resume_incomplete_downloads();
    std::thread(periodic_loop).detach();

    for (const auto &[file, description] : shares) {
        share_command(file, description);
    }
    if (!gets.empty()) {
        list_command();
        for (const std::string &file : gets) {
            get_command(file + ".track");
        }
    }

    // Manual commands; when started by the script (no keyboard), keep sharing until killed
    bool interactive = isatty(STDIN_FILENO);
    if (interactive) {
        std::cout << "Commands: REQ LIST | GET <file>.track | createtracker ... | updatetracker ... | quit" << std::endl;
    }
    std::string line;
    while ((!interactive || std::cout << "> ") && std::getline(std::cin, line)) {
        line = trim(line);
        if (line.empty()) continue;
        if (line == "quit") {
            std::cout << terminated_message << std::flush;
            return 0;
        }

        std::vector<std::string> args = split_string(line, ' ');
        const std::string &cmd = args[0];
        if (cmd == "createtracker" || cmd == "updatetracker") {
            simple_command(line);
        } else if (cmd == "REQ" && args.size() == 2 && args[1] == "LIST") {
            list_command();
        } else if (cmd == "GET" && args.size() == 2) {
            get_command(args[1]);
        } else {
            log_detail("unknown command: " + line);
        }
    }

    // No more input: keep serving other peers until the process is killed
    while (true) {
        pause();
    }
}
