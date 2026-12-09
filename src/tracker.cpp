#include <functional>
#include <map>
#include <mutex>
#include <thread>

#include "config.hpp"
#include "socket_helper.hpp"
#include "trackerfile.hpp"

// One lock protects tracker read/modify/write operations across worker threads.
static std::mutex tracker_mutex;
static size_t peer_timeout = 900;

enum response_status {
    SUCCESS,
    FILE_ERROR,
    FAIL
};

static const char* status_text(response_status status) {
    return status == SUCCESS ? "succ" : status == FILE_ERROR ? "ferr" : "fail";
}

static void reply(int connfd, const std::string& message) {
    socket_writer writer(connfd);
    writer << '<' << message << ">\n";
    writer.flush();
}

static bool remove_dead_peers(tracker_file& file) {
    size_t now = current_timestamp();
    auto old_size = file.peers.size();
    file.peers.erase(
        std::remove_if(file.peers.begin(), file.peers.end(), [&](const auto& peer) {
            return now > peer.timestamp && now - peer.timestamp > peer_timeout;
        }),
        file.peers.end());
    return old_size != file.peers.size();
}

response_status create_tracker_handler_helper(const std::vector<std::string>& args) {
    if (args.size() != 7)
        return FAIL;

    tracker_file file;
    peer_tracker_file peer;
    file.filename = args[1];
    file.description = args[3];
    file.md5 = args[4];

    if (!validate_filename(file.filename) || !validate_filesize(args[2], file.filesize) ||
        !validate_md5(file.md5) || !validate_ip_address(args[5], peer.ip_address) ||
        !validate_port(args[6], peer.port))
        return FAIL;

    peer.start_byte = 0;
    peer.end_byte = file.filesize;
    peer.timestamp = current_timestamp();
    file.peers.push_back(peer);

    std::lock_guard<std::mutex> lock(tracker_mutex);
    if (fs::exists(get_tracker_file_path(file.filename)))
        return FILE_ERROR;
    return write_tracker_file(file.filename, file) ? SUCCESS : FAIL;
}

void create_tracker_handler(int connfd, const std::vector<std::string>& args) {
    reply(connfd, std::string("createtracker ") + status_text(create_tracker_handler_helper(args)));
}

response_status update_tracker_handler_helper(const std::vector<std::string>& args) {
    if (args.size() != 6 || !validate_filename(args[1]))
        return FAIL;

    peer_tracker_file peer;
    if (!validate_start_end_bytes(args[2], args[3], peer.start_byte, peer.end_byte) ||
        !validate_ip_address(args[4], peer.ip_address) || !validate_port(args[5], peer.port))
        return FAIL;

    peer.timestamp = current_timestamp();

    std::lock_guard<std::mutex> lock(tracker_mutex);
    if (!fs::exists(get_tracker_file_path(args[1])))
        return FILE_ERROR;

    tracker_file file;
    if (!read_tracker_file(args[1], file) || peer.end_byte > file.filesize)
        return FAIL;

    remove_dead_peers(file);

    if (file.filesize > 0 && peer.start_byte == peer.end_byte) {
        file.peers.erase(std::remove_if(file.peers.begin(), file.peers.end(), [&](const auto& existing) {
            return existing.ip_address.s_addr == peer.ip_address.s_addr && existing.port == peer.port;
        }), file.peers.end());
        return write_tracker_file(args[1], file) ? SUCCESS : FAIL;
    }

    // Keep disjoint ranges and combine overlapping or adjacent ranges of the same peer.
    // Also perform a refresh
    for (auto& existing : file.peers) {
        if (existing.ip_address.s_addr == peer.ip_address.s_addr && existing.port == peer.port)
            existing.timestamp = peer.timestamp;
    }

    bool merged;
    do {
        merged = false;
        for (auto it = file.peers.begin(); it != file.peers.end(); ++it) {
            if (it->ip_address.s_addr == peer.ip_address.s_addr && it->port == peer.port &&
                it->start_byte <= peer.end_byte && peer.start_byte <= it->end_byte) {
                peer.start_byte = std::min(peer.start_byte, it->start_byte);
                peer.end_byte = std::max(peer.end_byte, it->end_byte);
                file.peers.erase(it);
                merged = true;
                break;
            }
        }
    } while (merged);

    file.peers.push_back(peer);
    return write_tracker_file(args[1], file) ? SUCCESS : FAIL;
}

void update_tracker_handler(int connfd, const std::vector<std::string>& args) {
    std::string filename = args.size() > 1 ? args[1] : "unknown";
    reply(connfd, "updatetracker " + filename + ' ' + status_text(update_tracker_handler_helper(args)));
}

void list_handler(int connfd, const std::vector<std::string>& args) {
    if (args.size() != 2 || args[1] != "LIST") {
        reply(connfd, "REP LIST fail");
        return;
    }

    std::vector<tracker_file> files;
    {
        std::lock_guard<std::mutex> lock(tracker_mutex);
        files = list_tracker_files();
        for (auto& file : files) {
            if (remove_dead_peers(file) && !write_tracker_file(file.filename, file)) {
                reply(connfd, "REP LIST fail");
                return;
            }
        }
    }

    socket_writer writer(connfd);
    writer << "<REP LIST " << files.size() << ">\n";
    int index = 1;
    for (const auto& file : files)
        writer << '<' << index++ << ' ' << file.filename << ' ' << file.filesize << ' ' << file.md5 << ">\n";
    writer << "<REP LIST END>\n";
    writer.flush();
}

void get_handler(int connfd, const std::vector<std::string>& args) {
    if (args.size() != 2 || args[1].size() <= 6 || args[1].substr(args[1].size() - 6) != ".track") {
        reply(connfd, "REP GET fail");
        return;
    }

    tracker_file file;
    {
        std::lock_guard<std::mutex> lock(tracker_mutex);
        if (!read_tracker_file(args[1].substr(0, args[1].size() - 6), file)) {
            reply(connfd, "REP GET ferr");
            return;
        }
        if (remove_dead_peers(file) && !write_tracker_file(file.filename, file)) {
            reply(connfd, "REP GET fail");
            return;
        }
    }

    std::string content = tracker_file_to_string(file);
    socket_writer writer(connfd);
    writer << "<REP GET BEGIN>\n" << content << "<REP GET END " << md5(content) << ">\n";
    writer.flush();
}

static const std::map<std::string, std::function<void(int, const std::vector<std::string>&)>> handlers = {
    {"createtracker", create_tracker_handler},
    {"updatetracker", update_tracker_handler},
    {"REQ", list_handler},
    {"GET", get_handler}
};

static void handle_request(int connfd) {
    socket_reader reader(connfd);
    std::string line;
    if (reader.read_line(line) < 0) return;
    std::cout << "Received " << trim(line) << std::endl;

    auto args = command_args(line);
    auto handler = args.empty() ? handlers.end() : handlers.find(args[0]);
    if (handler == handlers.end()) {
        reply(connfd, "ERROR invalid");
        return;
    }

    handler->second(connfd, args);
}

int main() {
    std::vector<std::string> lines;
    int port;
    if (!read_config_lines("tracker_server.cfg", lines) || (lines.size() != 2 && lines.size() != 3) ||
        !validate_port(lines[0], port) ||
        (lines.size() == 3 && (!parse_size(lines[2], peer_timeout) || peer_timeout == 0))) {
        std::cerr << "tracker_server.cfg needs: listen port, tracker directory, peer timeout in seconds" << std::endl;
        return 1;
    }

    tracker_dir = lines[1];
    try {
        fs::create_directories(tracker_dir);
    } catch (const std::exception& e) {
        std::cerr << e.what() << std::endl;
        return 1;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        std::cerr << "socket() failed" << std::endl;
        return 1;
    }

    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) || listen(fd, SOMAXCONN)) {
        std::cerr << "Cannot listen on port " << port << std::endl;
        close(fd);
        return 1;
    }

    std::cout << "Listening on port " << port << std::endl;

    while (true) {
        int connfd = accept(fd, nullptr, nullptr);
        if (connfd < 0) {
            std::cerr << "accept() failed" << std::endl;
            continue;
        }

        set_socket_timeout(connfd);
        try {
            std::thread([connfd]() {
                try {
                    handle_request(connfd);
                } catch (const std::exception& e) {
                    std::cerr << e.what() << std::endl;
                    reply(connfd, "ERROR fail");
                }
                close(connfd);
            }).detach();
        } catch (const std::exception& e) {
            std::cerr << e.what() << std::endl;
            close(connfd);
        }
    }
}
