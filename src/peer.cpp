#include <iostream>
#include <fstream>
#include <filesystem>
#include <thread>
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <memory>
#include <set>
#include <limits>
#include <chrono>
#include <fcntl.h>
#include <sys/stat.h>

#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>

#include "socket_helper.hpp"
#include "config.hpp"
#include "trackerfile.hpp"

namespace fs = std::filesystem;

static peer_config config;
static const fs::path cache_dir = "cache";
constexpr size_t MAX_CHUNK_SIZE = 1024;

static std::atomic<bool> stopping{false};
static std::mutex update_mutex;
static std::condition_variable update_wakeup;

struct fd_handle {
    int value = -1;
    ~fd_handle() { reset(); }
    void reset(int fd = -1) {
        if (value >= 0) close(value);
        value = fd;
    }
};

struct download_state {
    tracker_file tracker;
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    std::mutex mutex, announce_mutex;
    std::vector<char> completed;
    size_t segment_size = 0, header_size = 0;
    bool finished = false;
    fd_handle output, progress;
    std::thread thread;
};

static std::mutex downloads_mutex;
static std::map<std::string, std::shared_ptr<download_state>> downloads;
static std::atomic<uint32_t> own_address{0};
static int active_connections = 0;

static bool fetch_tracker(const std::string& filename, std::string& content);
static std::string tracker_reply(const std::string& request);
static void start_download(const tracker_file& file);

static std::shared_ptr<download_state> find_download(const std::string& name) {
    std::lock_guard<std::mutex> lock(downloads_mutex);
    auto it = downloads.find(name);
    return it == downloads.end() ? nullptr : it->second;
}

static bool available(const std::string& name, size_t begin, size_t end) {
    auto state = find_download(name);
    if (!state) return !fs::exists(cache_dir / (name + ".track")) &&
                       !fs::exists(cache_dir / (name + ".progress"));
    std::lock_guard<std::mutex> lock(state->mutex);
    if (end > state->tracker.filesize) return false;
    for (size_t index = begin / state->segment_size; index <= (end - 1) / state->segment_size; ++index)
        if (state->completed[index] != '1') return false;
    return true;
}

// -- server --

static void send_peer_reply(int connfd, const std::string &message) {
    socket_writer writer(connfd);
    writer << "<" + message + ">" << '\n';
    if (writer.flush()) {
        std::cerr << "Failed to send response" << std::endl;
    }
}

void peer_get_handler(int connfd, const std::vector<std::string> &args, fd_handle& file, std::string& opened_name) {
    if (args.size() != 4) {
        std::cerr << "Invalid number of arguments for peer GET" << std::endl;
        send_peer_reply(connfd, "GET fail");
        return;
    }

    size_t start_byte, end_byte;
    if (!parse_size(args[2], start_byte) || !parse_size(args[3], end_byte) || end_byte <= start_byte ||
        args[1].empty() || args[1] == "." || args[1] == ".." ||
        args[1].find_first_of("/\\:") != std::string::npos) {
        send_peer_reply(connfd, "GET fail");
        return;
    }

    if (end_byte - start_byte > MAX_CHUNK_SIZE) {
        std::cerr << "Rejected GET for " << (end_byte - start_byte) << " bytes (limit " << MAX_CHUNK_SIZE << ")" <<
                std::endl;
        send_peer_reply(connfd, "GET invalid");
        return;
    }

    if (!available(args[1], start_byte, end_byte)) {
        send_peer_reply(connfd, "GET ferr");
        return;
    }
    if (opened_name != args[1] || file.value < 0) {
        file.reset(open((fs::path(config.shared_dir) / args[1]).c_str(), O_RDONLY));
        opened_name = args[1];
    }
    struct stat info{};
    if (file.value < 0 || fstat(file.value, &info) != 0 || !S_ISREG(info.st_mode) ||
        end_byte > static_cast<size_t>(info.st_size)) {
        send_peer_reply(connfd, "GET ferr");
        return;
    }
    std::string data(end_byte - start_byte, '\0');
    size_t got = 0;
    while (got < data.size()) {
        ssize_t count = pread(file.value, data.data() + got, data.size() - got, start_byte + got);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { send_peer_reply(connfd, "GET fail"); return; }
        got += count;
    }

    socket_writer writer(connfd);
    writer << "<GET ok " << data.size() << ">\n" << data;
    if (writer.flush()) {
        std::cerr << "Failed to send response" << std::endl;
        return;
    }
}

static void handle_peer_request(int connfd) {
    socket_reader reader(connfd);
    fd_handle file;
    std::string opened_name;
    while (!stopping) {
        std::string line;
        if (reader.read_line(line) < 0) return;
        auto args = command_args(line);
        if (!args.empty() && args[0] == "GET") peer_get_handler(connfd, args, file, opened_name);
        else send_peer_reply(connfd, "GET fail");
    }
}

// Each peer connection has its own thread
static int open_peer_listener() {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config.listen_port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) || listen(fd, SOMAXCONN)) {
        close(fd);
        return -1;
    }
    return fd;
}

static void peer_server_loop(int fd) {
    while (!stopping) {
        int connfd = accept(fd, nullptr, nullptr);
        if (connfd < 0) {
            if (!stopping) std::cerr << "Error accepting connection" << std::endl;
            continue;
        }
        set_socket_timeout(connfd);
        {
            std::lock_guard<std::mutex> lock(update_mutex);
            ++active_connections;
        }
        try {
            std::thread([connfd]() {
                try { handle_peer_request(connfd); }
                catch (const std::exception& e) {
                    std::cerr << e.what() << std::endl;
                    send_peer_reply(connfd, "GET fail");
                }
                close(connfd);
                {
                    std::lock_guard<std::mutex> lock(update_mutex);
                    --active_connections;
                }
                update_wakeup.notify_all();
            }).detach();
        } catch (const std::exception& e) {
            std::cerr << e.what() << std::endl;
            close(connfd);
            {
                std::lock_guard<std::mutex> lock(update_mutex);
                --active_connections;
            }
            update_wakeup.notify_all();
        }
    }
}

// -- client --

// Connects to the tracker and sends one request line. Returns the socket, or -1 on error
static int send_to_tracker(const std::string &request, bool add_address = false) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        std::cerr << "socket() failed" << std::endl;
        return -1;
    }

    set_socket_timeout(fd);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config.tracker_port);
    if (!inet_aton(config.tracker_ip.c_str(), &addr.sin_addr)) {
        std::cerr << "Invalid IP address given" << std::endl;
        close(fd);
        return -1;
    }

    if (connect(fd, (const sockaddr *) &addr, sizeof(addr))) {
        std::cerr << "connect() to tracker " << config.tracker_ip << ":" << config.tracker_port << " failed" <<
                std::endl;
        close(fd);
        return -1;
    }

    sockaddr_in local{};
    socklen_t length = sizeof(local);
    char ip[INET_ADDRSTRLEN];
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&local), &length) != 0 ||
        !inet_ntop(AF_INET, &local.sin_addr, ip, sizeof(ip))) {
        close(fd);
        return -1;
    }
    own_address = local.sin_addr.s_addr;
    std::string message = strip_brackets(request);
    if (add_address) message += std::string(" ") + ip + " " + std::to_string(config.listen_port);
    socket_writer writer(fd);
    writer << "<" + message + ">" << '\n';
    if (writer.flush()) {
        std::cerr << "Failed to send request" << std::endl;
        close(fd);
        return -1;
    }
    return fd;
}

// commands

// createtracker / updatetracker
void simple_command(const std::string &line, const std::vector<std::string> &args) {
    if (args.empty()) return;
    if (args[0] == "createtracker") {
        size_t size;
        try {
            fs::path path = fs::path(config.shared_dir) / (args.size() > 1 ? args[1] : "");
            if (args.size() != 7 || fs::path(args[1]).filename() != args[1] ||
                !parse_size(args[2], size) || !fs::is_regular_file(path) ||
                fs::file_size(path) != size || file_md5(path.string()) != lowercase(args[4])) {
                std::cerr << "createtracker requires a complete shared file with matching size and MD5" << std::endl;
                return;
            }
        } catch (const std::exception& e) {
            std::cerr << e.what() << std::endl;
            return;
        }
    }
    int fd = send_to_tracker(line);
    if (fd < 0) return;

    socket_reader reader(fd);
    std::string reply;
    if (reader.read_line(reply) < 0) {
        std::cerr << "No reply from tracker" << std::endl;
    } else {
        std::cout << strip_brackets(reply) << std::endl;
    }
    close(fd);
}

// REQ LIST
void list_command(const std::string &line, const std::vector<std::string> &args) {
    if (args.size() != 2 || args[1] != "LIST") {
        std::cerr << "Usage: REQ LIST" << std::endl;
        return;
    }
    int fd = send_to_tracker(line);
    if (fd < 0) return;

    socket_reader reader(fd);
    while (true) {
        std::string reply;
        if (reader.read_line(reply) < 0) {
            std::cerr << "Incomplete reply from tracker" << std::endl;
            break;
        }
        reply = strip_brackets(reply);
        std::cout << reply << std::endl;
        if (reply == "REP LIST END" || reply == "REP LIST fail") break;
    }
    close(fd);
}

static bool fetch_tracker(const std::string& filename, std::string& content) {
    int fd = send_to_tracker("GET " + filename);
    if (fd < 0) return false;
    socket_reader reader(fd);
    std::string reply;
    if (reader.read_line(reply) < 0 || strip_brackets(reply) != "REP GET BEGIN") {
        std::cerr << "GET failed: " << trim(reply) << std::endl;
        close(fd);
        return false;
    }
    content.clear();
    std::string expected_md5;
    while (true) {
        std::string next;
        if (reader.read_line(next) < 0) break;
        auto fields = command_args(next);
        if (fields.size() == 4 && fields[0] == "REP" && fields[1] == "GET" && fields[2] == "END") {
            expected_md5 = fields[3];
            break;
        }
        content += next;
    }
    close(fd);
    if (expected_md5.empty() || md5(content) != lowercase(expected_md5)) {
        std::cerr << "GET failed: incomplete tracker or MD5 mismatch" << std::endl;
        return false;
    }
    return true;
}

void get_command(const std::string&, const std::vector<std::string>& args) {
    if (args.size() != 2 || fs::path(args[1]).filename() != args[1] ||
        fs::path(args[1]).extension() != ".track") {
        std::cerr << "Usage: GET filename.track" << std::endl;
        return;
    }
    std::string content;
    if (!fetch_tracker(args[1], content)) return;
    tracker_file file;
    std::istringstream input(content);
    if (!parse_tracker_file(input, args[1].substr(0, args[1].size() - 6), file)) {
        std::cerr << "GET failed: invalid tracker content" << std::endl;
        return;
    }
    if (auto state = find_download(file.filename)) {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->tracker.filesize != file.filesize || lowercase(state->tracker.md5) != lowercase(file.md5)) {
            std::cerr << "GET failed: tracker identity changed" << std::endl;
            return;
        }
    }
    fs::path cache_path = cache_dir / args[1];
    fs::path temporary = cache_path.string() + ".tmp";
    std::ofstream out(temporary, std::ios::binary);
    out << content;
    out.close();
    std::error_code ec;
    if (out) fs::rename(temporary, cache_path, ec);
    if (!out || ec) {
        fs::remove(temporary, ec);
        std::cerr << "Failed to save tracker file to " << cache_path << std::endl;
        return;
    }
    std::cout << "Tracker file " << args[1] << " received, MD5 OK, saved to " << cache_path << std::endl;
    start_download(file);
}

static bool matches_metadata(const std::string& content, const std::string& name,
                             size_t size, const std::string& hash) {
    std::istringstream input(content);
    std::map<std::string, std::string> metadata;
    std::string line;
    while (std::getline(input, line)) {
        auto colon = line.find(':');
        if (colon != std::string::npos) metadata[line.substr(0, colon)] = trim(line.substr(colon + 1));
    }
    return metadata["Filename"] == name && metadata["Filesize"] == std::to_string(size) && lowercase(metadata["MD5"]) == hash;
}

static std::string tracker_reply(const std::string& request) {
    int fd = send_to_tracker(request, true);
    if (fd < 0) return "";
    socket_reader reader(fd);
    std::string response;
    if (reader.read_line(response) < 0) response.clear();
    close(fd);
    return strip_brackets(response);
}

static void write_at(int fd, const char* data, size_t size, size_t offset) {
    while (size) {
        ssize_t count = pwrite(fd, data, size, static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw std::runtime_error("Cannot save download progress");
        data += count;
        size -= count;
        offset += count;
    }
}

static void initialize_download(download_state& state) {
    const auto& file = state.tracker;
    if (file.filesize > static_cast<size_t>(std::numeric_limits<off_t>::max()))
        throw std::runtime_error("File is too large for this system");
    fs::path path = fs::path(config.shared_dir) / file.filename;
    fs::path record = cache_dir / (file.filename + ".progress");
    state.segment_size = config.segment_size;
    std::ifstream saved(record, std::ios::binary);
    std::string header;
    bool resumed = false;
    if (std::getline(saved, header)) {
        auto fields = command_args(header);
        size_t size, segment;
        if (fields.size() == 3 && lowercase(fields[0]) == lowercase(file.md5) &&
            parse_size(fields[1], size) && size == file.filesize && parse_size(fields[2], segment) &&
            segment >= MAX_CHUNK_SIZE && segment <= 67108864 && segment % MAX_CHUNK_SIZE == 0) {
            state.segment_size = segment;
            state.completed.resize(size / segment + (size % segment != 0));
            saved.read(state.completed.data(), state.completed.size());
            resumed = saved.gcount() == static_cast<std::streamsize>(state.completed.size()) &&
                      saved.peek() == std::char_traits<char>::eof() &&
                      std::all_of(state.completed.begin(), state.completed.end(), [](char bit) { return bit == '0' || bit == '1'; });
        }
    }
    bool exists = fs::exists(path);
    size_t old_size = exists ? fs::file_size(path) : 0;
    if (exists && !resumed) {
        if (old_size != file.filesize || file_md5(path.string()) != lowercase(file.md5))
            throw std::runtime_error("Existing shared file has no matching progress record: " + file.filename);
        state.completed.assign(file.filesize / state.segment_size + (file.filesize % state.segment_size != 0), '1');
        return;
    }
    if (!resumed) state.completed.assign(file.filesize / state.segment_size + (file.filesize % state.segment_size != 0), '0');
    for (size_t i = 0; i < state.completed.size(); ++i) {
        size_t end = i * state.segment_size + std::min(state.segment_size, file.filesize - i * state.segment_size);
        if (!exists || end > old_size) state.completed[i] = '0';
    }
    header = lowercase(file.md5) + ' ' + std::to_string(file.filesize) + ' ' + std::to_string(state.segment_size) + '\n';
    state.header_size = header.size();
    fs::path temporary = record.string() + ".tmp";
    state.progress.reset(open(temporary.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644));
    if (state.progress.value < 0) throw std::runtime_error("Cannot open progress record");
    write_at(state.progress.value, header.data(), header.size(), 0);
    write_at(state.progress.value, state.completed.data(), state.completed.size(), header.size());
    if (fsync(state.progress.value) != 0) throw std::runtime_error("Cannot checkpoint download");
    fs::rename(temporary, record);
    state.output.reset(open(path.c_str(), O_RDWR | O_CREAT, 0644));
    if (state.output.value < 0 || ftruncate(state.output.value, static_cast<off_t>(file.filesize)) != 0 ||
        fdatasync(state.output.value) != 0) throw std::runtime_error("Cannot create shared download: " + file.filename);
}

static std::string peer_key(const peer_tracker_file& peer) {
    return std::to_string(peer.ip_address.s_addr) + ':' + std::to_string(peer.port);
}

struct peer_connection {
    fd_handle socket;
    std::unique_ptr<socket_reader> reader;
    std::string endpoint;

    bool read(const peer_tracker_file& peer, const std::string& name, size_t begin, size_t end, char* data) {
        bool reused = socket.value >= 0 && endpoint == peer_key(peer);
        if (read_chunk(peer, name, begin, end, data)) return true;
        return reused && read_chunk(peer, name, begin, end, data);
    }

    bool read_chunk(const peer_tracker_file& peer, const std::string& name, size_t begin, size_t end, char* data) {
        std::string key = peer_key(peer);
        if (endpoint != key || socket.value < 0) {
            socket.reset(::socket(AF_INET, SOCK_STREAM, 0));
            if (socket.value < 0) return false;
            set_socket_timeout(socket.value);
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = htons(peer.port);
            address.sin_addr = peer.ip_address;
            if (connect(socket.value, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
                socket.reset();
                return false;
            }
            endpoint = key;
            reader = std::make_unique<socket_reader>(socket.value);
        }
        socket_writer writer(socket.value);
        writer << "<GET " << name << ' ' << begin << ' ' << end << ">\n";
        std::string response;
        size_t count;
        if (writer.flush() == 0 && reader->read_line(response) == 0) {
            auto fields = command_args(response);
            if (fields.size() == 3 && fields[0] == "GET" && fields[1] == "ok" &&
                parse_size(fields[2], count) && count == end - begin && reader->read_data(data, count) == 0) return true;
        }
        socket.reset();
        return false;
    }
};

static void announce_download(const std::shared_ptr<download_state>& state, bool verify_file = true) {
    std::lock_guard<std::mutex> announcing(state->announce_mutex);
    std::vector<std::pair<size_t, size_t>> ranges;
    std::string name;
    bool finished;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        name = state->tracker.filename;
        finished = state->finished;
        for (size_t i = 0; i < state->completed.size(); ++i) {
            if (state->completed[i] != '1') continue;
            size_t begin = i * state->segment_size;
            size_t end = begin + std::min(state->segment_size, state->tracker.filesize - begin);
            if (!ranges.empty() && ranges.back().second == begin) ranges.back().second = end;
            else ranges.emplace_back(begin, end);
        }
        if (state->finished && state->tracker.filesize == 0) ranges.emplace_back(0, 0);
    }
    if (finished && verify_file) {
        fs::path path = fs::path(config.shared_dir) / name;
        if (!fs::is_regular_file(path) || fs::file_size(path) != state->tracker.filesize ||
            file_md5(path.string()) != lowercase(state->tracker.md5)) {
            tracker_reply("updatetracker " + name + " 0 0");
            return;
        }
    }
    for (auto range : ranges) {
        if (stopping) break;
        std::string response = tracker_reply("updatetracker " + name + ' ' + std::to_string(range.first) + ' ' + std::to_string(range.second));
        if (finished && response == "updatetracker " + name + " ferr")
            tracker_reply("createtracker " + name + ' ' + std::to_string(state->tracker.filesize) +
                          " shared_file " + state->tracker.md5);
    }
}

static void refresh_download(const std::shared_ptr<download_state>& state) {
    tracker_file file;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->finished) return;
        file = state->tracker;
    }
    std::string content;
    if (!fetch_tracker(file.filename + ".track", content)) return;
    std::istringstream input(content);
    tracker_file fresh;
    if (!parse_tracker_file(input, file.filename, fresh) || fresh.filesize != file.filesize ||
        lowercase(fresh.md5) != lowercase(file.md5)) {
        std::cerr << "Tracker identity changed for " << file.filename << std::endl;
        return;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    state->tracker.peers = std::move(fresh.peers);
}

static void download_loop(const std::shared_ptr<download_state>& state) {
    std::set<std::string> rejected, sources;
    if (std::find(state->completed.begin(), state->completed.end(), '1') != state->completed.end()) sources.insert("unknown");
    announce_download(state);
    while (!stopping) {
        std::atomic<size_t> next{0};
        std::atomic<bool> disk_error{false};
        std::set<std::string> failed = rejected;
        std::vector<std::thread> workers;
        auto worker = [&](int number) {
            peer_connection connection;
            try {
                while (!stopping && !disk_error) {
                    size_t index = next++;
                    std::vector<peer_tracker_file> peers;
                    {
                        std::lock_guard<std::mutex> lock(state->mutex);
                        if (index >= state->completed.size()) return;
                        if (state->completed[index] == '1') continue;
                        peers = state->tracker.peers;
                    }
                    {
                        std::lock_guard<std::mutex> lock(state->mutex);
                        peers.erase(std::remove_if(peers.begin(), peers.end(), [&](const auto& peer) {
                            return failed.count(peer_key(peer)) ||
                                   (peer.ip_address.s_addr == own_address && peer.port == config.listen_port);
                        }), peers.end());
                    }
                    if (peers.empty()) return;
                    std::rotate(peers.begin(), peers.begin() + number % peers.size(), peers.end());
                    std::stable_sort(peers.begin(), peers.end(), [](const auto& a, const auto& b) { return a.timestamp > b.timestamp; });
                    size_t begin = index * state->segment_size;
                    size_t end = begin + std::min(state->segment_size, state->tracker.filesize - begin);
                    if (std::none_of(peers.begin(), peers.end(), [&](const auto& peer) {
                        return peer.start_byte < end && peer.end_byte > begin;
                    })) continue;
                    std::vector<char> buffer(end - begin);
                    std::set<std::string> used;
                    size_t offset = begin;
                    for (; offset < end && !stopping;) {
                        bool received = false;
                        for (const auto& peer : peers) {
                            if (peer.start_byte > offset || peer.end_byte <= offset ||
                                (peer.ip_address.s_addr == own_address && peer.port == config.listen_port)) continue;
                            size_t chunk_end = offset + std::min({MAX_CHUNK_SIZE, end - offset, peer.end_byte - offset});
                            std::string key = peer_key(peer);
                            {
                                std::lock_guard<std::mutex> lock(state->mutex);
                                if (failed.count(key)) continue;
                            }
                            if (connection.read(peer, state->tracker.filename, offset, chunk_end, buffer.data() + offset - begin)) {
                                if (used.insert(key).second) {
                                    char ip[INET_ADDRSTRLEN];
                                    inet_ntop(AF_INET, &peer.ip_address, ip, sizeof(ip));
                                    std::cout << ("Peer " + std::to_string(config.listen_port) + " downloading " +
                                        std::to_string(begin) + "-" + std::to_string(end) + " bytes of " + state->tracker.filename +
                                        " from " + ip + ' ' + std::to_string(peer.port)) << std::endl;
                                }
                                offset = chunk_end;
                                received = true;
                                break;
                            }
                            std::lock_guard<std::mutex> lock(state->mutex);
                            failed.insert(key);
                        }
                        if (!received) break;
                    }
                    if (offset < end || stopping) continue;
                    write_at(state->output.value, buffer.data(), buffer.size(), begin);
                    if (fdatasync(state->output.value) != 0) throw std::runtime_error("Cannot save file segment");
                    {
                        std::lock_guard<std::mutex> lock(state->mutex);
                        write_at(state->progress.value, "1", 1, state->header_size + index);
                        if (fdatasync(state->progress.value) != 0) throw std::runtime_error("Cannot save segment record");
                        state->completed[index] = '1';
                        sources.insert(used.begin(), used.end());
                    }
                    std::lock_guard<std::mutex> announcing(state->announce_mutex);
                    tracker_reply("updatetracker " + state->tracker.filename + ' ' + std::to_string(begin) + ' ' + std::to_string(end));
                }
            } catch (const std::exception& e) {
                disk_error = true;
                std::cerr << e.what() << std::endl;
            }
        };
        try {
            for (int i = 0; i < config.download_workers; ++i) workers.emplace_back(worker, i);
        } catch (const std::exception& e) {
            disk_error = true;
            std::cerr << e.what() << std::endl;
        }
        for (auto& thread : workers) thread.join();
        if (stopping) return;
        bool complete;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            complete = std::all_of(state->completed.begin(), state->completed.end(), [](char bit) { return bit == '1'; });
        }
        if (complete) {
            double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - state->started).count();
            if (file_md5((fs::path(config.shared_dir) / state->tracker.filename).string()) == lowercase(state->tracker.md5)) {
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->finished = true;
                }
                announce_download(state, false);
                state->output.reset();
                state->progress.reset();
                fs::remove(cache_dir / (state->tracker.filename + ".progress"));
                fs::remove(cache_dir / (state->tracker.filename + ".track"));
                std::ostringstream message;
                message << "File " << state->tracker.filename << " download complete, MD5 OK in "
                        << std::fixed << std::setprecision(3) << seconds << " seconds";
                std::cout << message.str() << std::endl;
                return;
            }
            std::cerr << "File MD5 mismatch for " << state->tracker.filename << ", retrying" << std::endl;
            std::lock_guard<std::mutex> announcing(state->announce_mutex);
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                std::fill(state->completed.begin(), state->completed.end(), '0');
                write_at(state->progress.value, state->completed.data(), state->completed.size(), state->header_size);
                if (fdatasync(state->progress.value) != 0) throw std::runtime_error("Cannot reset segment record");
            }
            tracker_reply("updatetracker " + state->tracker.filename + " 0 0");
            if (sources.size() == 1 && !sources.count("unknown")) rejected.insert(*sources.begin());
            sources.clear();
        }
        refresh_download(state);
        std::unique_lock<std::mutex> lock(update_mutex);
        update_wakeup.wait_for(lock, std::chrono::seconds(config.retry_interval), [] { return stopping.load(); });
    }
}

static void start_download(const tracker_file& file) {
    if (auto existing = find_download(file.filename)) {
        std::lock_guard<std::mutex> lock(existing->mutex);
        existing->tracker.peers = file.peers;
        if (existing->finished) fs::remove(cache_dir / (file.filename + ".track"));
        return;
    }
    auto state = std::make_shared<download_state>();
    state->tracker = file;
    initialize_download(*state);
    {
        std::lock_guard<std::mutex> lock(downloads_mutex);
        downloads.emplace(file.filename, state);
    }
    try {
        state->thread = std::thread([state]() {
            try { download_loop(state); }
            catch (const std::exception& e) { std::cerr << "Download failed: " << e.what() << std::endl; }
        });
    } catch (...) {
        std::lock_guard<std::mutex> lock(downloads_mutex);
        downloads.erase(file.filename);
        throw;
    }
}

static std::vector<std::shared_ptr<download_state>> current_downloads() {
    std::lock_guard<std::mutex> lock(downloads_mutex);
    std::vector<std::shared_ptr<download_state>> result;
    for (const auto& item : downloads) result.push_back(item.second);
    return result;
}

static void resume_downloads() {
    std::vector<fs::path> cached;
    for (const auto& entry : fs::directory_iterator(cache_dir))
        if (entry.is_regular_file() && entry.path().extension() == ".track") cached.push_back(entry.path());
    for (const auto& path : cached) {
        try {
            std::ifstream input(path);
            tracker_file file;
            if (parse_tracker_file(input, path.stem().string(), file)) start_download(file);
        } catch (const std::exception& e) { std::cerr << e.what() << std::endl; }
    }
}

static void refresh_shared_files() {
    for (const auto& entry : fs::directory_iterator(config.shared_dir)) {
        if (stopping) return;
        try {
            if (!entry.is_regular_file()) continue;
            std::string name = entry.path().filename().string();
            if (name.find_first_of("/\\ <>\t\r\n:") != std::string::npos) continue;
            if (find_download(name) || fs::exists(cache_dir / (name + ".track")) ||
                fs::exists(cache_dir / (name + ".progress"))) continue;
            size_t size = entry.file_size();
            std::string hash = file_md5(entry.path().string());
            if (entry.file_size() != size) continue;
            std::string response = tracker_reply("createtracker " + name + ' ' + std::to_string(size) +
                                                 " shared_file " + hash);
            if (response == "createtracker ferr") {
                std::string content;
                if (!fetch_tracker(name + ".track", content)) continue;
                if (!matches_metadata(content, name, size, hash)) {
                    std::cerr << "Not sharing " << name << ": tracker describes a different file" << std::endl;
                    continue;
                }
                response = tracker_reply("updatetracker " + name + " 0 " + std::to_string(size));
            }
            std::cout << "Peer " << config.listen_port << ": " << name << ' ' << response << std::endl;
        } catch (const std::exception& e) {
            std::cerr << e.what() << std::endl;
        }
    }
}

static void tracker_update_loop() {
    while (!stopping) {
        try {
            refresh_shared_files();
            for (auto state : current_downloads()) {
                announce_download(state);
                refresh_download(state);
            }
        }
        catch (const std::exception& e) { std::cerr << e.what() << std::endl; }
        std::unique_lock<std::mutex> lock(update_mutex);
        update_wakeup.wait_for(lock, std::chrono::seconds(config.update_interval), [] { return stopping.load(); });
    }
}

int main() {
    if (!load_peer_config("peer_client.cfg", "peer_server.cfg", config)) {
        return 1;
    }
    try {
        fs::create_directories(config.shared_dir);
        fs::create_directories(cache_dir);
    } catch (const std::exception& e) {
        std::cerr << e.what() << std::endl;
        return 1;
    }
    int listener = open_peer_listener();
    if (listener < 0) {
        std::cerr << "Cannot listen on port " << config.listen_port << std::endl;
        return 1;
    }
    std::cout << "Peer server listening on port " << config.listen_port << std::endl;
    std::thread server(peer_server_loop, listener);
    resume_downloads();
    std::thread updater(tracker_update_loop);

    std::cout << "Commands: REQ LIST | GET <file>.track | createtracker ... | updatetracker ... | quit" << std::endl;
    std::string line;
    while (std::cout << "> " && std::getline(std::cin, line)) {
        line = trim(line);
        if (line.empty()) continue;
        if (line == "quit") break;

        std::vector<std::string> args = command_args(line);
        if (args.empty()) continue;
        std::string cmd = args[0];

        try {
            if (cmd == "createtracker" || cmd == "updatetracker") {
                std::cout << "Sent to tracker: " << line << std::endl;
                simple_command(line, args);
            } else if (cmd == "REQ") {
                std::cout << "Sent to tracker: " << line << std::endl;
                list_command(line, args);
            } else if (cmd == "GET") {
                std::cout << "Sent to tracker: " << line << std::endl;
                get_command(line, args);
            } else {
                std::cerr << "Unknown command: " << cmd << std::endl;
            }
        } catch (const std::exception& e) {
            std::cerr << e.what() << std::endl;
        }
    }
    {
        std::lock_guard<std::mutex> lock(update_mutex);
        stopping = true;
    }
    update_wakeup.notify_all();
    shutdown(listener, SHUT_RDWR);
    server.join();
    close(listener);
    updater.join();
    for (auto state : current_downloads()) {
        if (state->thread.joinable()) state->thread.join();
    }
    std::unique_lock<std::mutex> lock(update_mutex);
    update_wakeup.wait(lock, [] { return active_connections == 0; });
    return 0;
}
