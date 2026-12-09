// Tracker server: keeps one tracker file per shared file in the torrents folder and answers
// REQ LIST, GET, createtracker and updatetracker. Every connection is handled by its own worker
// thread, which sends one reply and closes the connection.
#include <iostream>
#include <map>
#include <functional>
#include <mutex>
#include <thread>

#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>

#include "socket_helper.hpp"
#include "trackerfile.hpp"
#include "utils.hpp"

// Settings read from sconfig
static int tracker_port = 0;
static long long dead_peer_timeout = 0;   // seconds without an update before a peer is removed

// Worker threads share the tracker files, so every read-modify-write of them holds this lock
static std::mutex tracker_mutex;

// Serializes log lines from different worker threads
static std::mutex log_mutex;
static void log_line(const std::string& message) {
    std::lock_guard<std::mutex> lock(log_mutex);
    std::cout << "Tracker: " << message << std::endl;
}

enum response_status {
    SUCCESS = 0,
    FILE_ERROR = 1,
    FAIL = 2
};

static const char* status_word(response_status status) {
    return status == SUCCESS ? "succ" : (status == FILE_ERROR ? "ferr" : "fail");
}

// Sends one reply line; the caller closes the connection afterwards
static void send_reply(int connfd, const std::string& reply) {
    socket_writer writer(connfd);
    writer << reply;
    if (writer.flush()) {
        std::cerr << "Tracker: failed to send response" << std::endl;
    }
}

// Tracker Server-ONLY handlers

// createtracker filename filesize description md5 ip-address port-number
response_status create_tracker_handler_helper(const std::vector<std::string>& args) {
    tracker_file tfile;
    tfile.filename = args[1];

    if (!validate_filename(tfile.filename)) {
        std::cerr << "Tracker: invalid filename: " << args[1] << std::endl;
        return FAIL;
    }

    if (!validate_filesize(args[2], tfile.filesize)) {
        std::cerr << "Tracker: invalid filesize: " << args[2] << std::endl;
        return FAIL;
    }

    tfile.description = args[3];
    tfile.md5 = args[4];

    if (!validate_md5(tfile.md5)) {
        std::cerr << "Tracker: invalid MD5: " << args[4] << std::endl;
        return FAIL;
    }

    peer_tracker_file peer;
    if (!validate_ip_address(args[5], peer.ip_address)) {
        std::cerr << "Tracker: invalid IP address: " << args[5] << std::endl;
        return FAIL;
    }

    if (!validate_port(args[6], peer.port)) {
        std::cerr << "Tracker: invalid port: " << args[6] << std::endl;
        return FAIL;
    }

    // Only seeds send createtracker, so the creator holds the whole file
    peer.start_byte = 0;
    peer.end_byte = tfile.filesize;
    peer.timestamp = current_timestamp();
    tfile.peers.push_back(peer);

    std::lock_guard<std::mutex> lock(tracker_mutex);
    if (fs::exists(get_tracker_file_path(tfile.filename))) {
        return FILE_ERROR;
    }
    if (!write_tracker_file(tfile.filename, tfile)) {
        std::cerr << "Tracker: failed to write tracker file: " << tfile.filename << std::endl;
        return FAIL;
    }
    return SUCCESS;
}

void create_tracker_handler(int connfd, const std::vector<std::string>& args) {
    response_status status = FAIL;
    if (args.size() == 7) {
        status = create_tracker_handler_helper(args);
    } else {
        std::cerr << "Tracker: wrong number of arguments for createtracker" << std::endl;
    }
    send_reply(connfd, std::string("<createtracker ") + status_word(status) + ">\n");
    log_line("createtracker " + (args.size() > 1 ? args[1] : "?") + " from " +
             (args.size() == 7 ? args[5] + ":" + args[6] : "?") + " -> " + status_word(status));
}

// updatetracker filename start_byte end_byte ip-address port-number
response_status update_tracker_handler_helper(const std::vector<std::string>& args) {
    std::string filename = args[1];
    if (!validate_filename(filename)) {
        std::cerr << "Tracker: invalid filename: " << args[1] << std::endl;
        return FAIL;
    }

    peer_tracker_file peer;
    if (!validate_start_end_bytes(args[2], args[3], peer.start_byte, peer.end_byte)) {
        std::cerr << "Tracker: invalid start or end byte: " << args[2] << ", " << args[3] << std::endl;
        return FAIL;
    }

    if (!validate_ip_address(args[4], peer.ip_address)) {
        std::cerr << "Tracker: invalid IP address: " << args[4] << std::endl;
        return FAIL;
    }

    if (!validate_port(args[5], peer.port)) {
        std::cerr << "Tracker: invalid port: " << args[5] << std::endl;
        return FAIL;
    }

    long long now = current_timestamp();
    peer.timestamp = now;

    std::lock_guard<std::mutex> lock(tracker_mutex);
    if (!fs::exists(get_tracker_file_path(filename))) {
        return FILE_ERROR;
    }
    tracker_file tfile;
    if (!read_tracker_file(filename, tfile)) {
        return FAIL;
    }
    if (peer.end_byte > tfile.filesize) {
        return FAIL;
    }

    // A peer is identified by IP and port, since one machine can run several peers
    auto it = std::find_if(tfile.peers.begin(), tfile.peers.end(), [&](const peer_tracker_file& p) {
        return p.ip_address.s_addr == peer.ip_address.s_addr && p.port == peer.port;
    });
    if (it == tfile.peers.end()) {
        tfile.peers.push_back(peer);
    } else {
        *it = peer;
    }

    // Remove dead peers: those whose last update is older than the allowed interval
    size_t before = tfile.peers.size();
    tfile.peers.erase(std::remove_if(tfile.peers.begin(), tfile.peers.end(), [&](const peer_tracker_file& p) {
        return now - static_cast<long long>(p.timestamp) > dead_peer_timeout;
    }), tfile.peers.end());
    if (tfile.peers.size() < before) {
        log_line("removed " + std::to_string(before - tfile.peers.size()) + " dead peer(s) from " + filename + ".track");
    }

    if (!write_tracker_file(filename, tfile)) {
        std::cerr << "Tracker: failed to write tracker file: " << filename << std::endl;
        return FAIL;
    }
    return SUCCESS;
}

void update_tracker_handler(int connfd, const std::vector<std::string>& args) {
    response_status status = FAIL;
    if (args.size() == 6) {
        status = update_tracker_handler_helper(args);
    } else {
        std::cerr << "Tracker: wrong number of arguments for updatetracker" << std::endl;
    }
    std::string filename = args.size() > 1 ? args[1] : "?";
    send_reply(connfd, "<updatetracker " + filename + " " + status_word(status) + ">\n");
    // Peers send updatetracker after every segment and periodically, so only problems are printed
    if (status != SUCCESS) {
        log_line("updatetracker " + filename + " " + (args.size() == 6 ? args[2] + "-" + args[3] + " from " +
                 args[4] + ":" + args[5] : "?") + " -> " + status_word(status));
    }
}

// REQ LIST: sends every tracker file's name, size and MD5
void list_handler(int connfd, const std::vector<std::string>& args) {
    if (args.size() != 2 || args[1] != "LIST") {
        std::cerr << "Tracker: invalid request for LIST" << std::endl;
        return;
    }

    std::vector<tracker_file> tracker_files;
    {
        std::lock_guard<std::mutex> lock(tracker_mutex);
        tracker_files = list_tracker_files();
    }

    socket_writer writer(connfd);
    writer << "<REP LIST " << tracker_files.size() << ">\n";
    int index = 1;
    for (const auto& tfile : tracker_files) {
        writer << '<' << index << ' ' << tfile.filename << ' ' << tfile.filesize << ' ' << tfile.md5 << ">\n";
        index++;
    }
    writer << "<REP LIST END>\n";
    if (writer.flush()) {
        std::cerr << "Tracker: failed to send response" << std::endl;
    }
    log_line("LIST -> " + std::to_string(tracker_files.size()) + " file(s)");
}

// GET filename.track: sends the tracker file followed by the MD5 of its content
void get_handler(int connfd, const std::vector<std::string>& args) {
    const std::string suffix = ".track";
    if (args.size() != 2 || args[1].size() <= suffix.size() ||
        args[1].compare(args[1].size() - suffix.size(), suffix.size(), suffix) != 0) {
        std::cerr << "Tracker: invalid GET request" << std::endl;
        return;   // closing without a reply tells the peer the request failed
    }

    std::string name = args[1].substr(0, args[1].size() - suffix.size());
    tracker_file tfile;
    bool found;
    {
        std::lock_guard<std::mutex> lock(tracker_mutex);
        found = validate_filename(name) && fs::exists(get_tracker_file_path(name)) && read_tracker_file(name, tfile);
    }
    if (!found) {
        log_line("GET " + args[1] + " -> not found");
        return;
    }

    std::string tfile_str = tracker_file_to_string(tfile);
    socket_writer writer(connfd);
    writer << "<REP GET BEGIN>\n" << tfile_str << "<REP GET END " << md5(tfile_str) << ">\n";
    if (writer.flush()) {
        std::cerr << "Tracker: failed to send response" << std::endl;
    }
    log_line("GET " + args[1] + " -> " + std::to_string(tfile.peers.size()) + " peer(s)");
}

// Reads one request and dispatches it to its handler
static void handle_request(int connfd) {
    socket_reader reader(connfd);
    std::string line;
    if (reader.read_line(line) < 0) {
        return;
    }

    std::vector<std::string> args = split_string(strip_brackets(line), ' ');
    if (args.empty()) {
        std::cerr << "Tracker: empty request received" << std::endl;
        return;
    }

    if (args[0] == "createtracker") {
        create_tracker_handler(connfd, args);
    } else if (args[0] == "updatetracker") {
        update_tracker_handler(connfd, args);
    } else if (args[0] == "REQ") {
        list_handler(connfd, args);
    } else if (args[0] == "GET") {
        get_handler(connfd, args);
    } else {
        std::cerr << "Tracker: unknown request: " << args[0] << std::endl;
    }
}

// sconfig: line 1 port, line 2 shared folder for tracker files, line 3 seconds before a silent peer is dead
static bool load_sconfig(const std::string& path) {
    std::ifstream file(path);
    if (!file.is_open()) {
        std::cerr << "Failed to open config file: " << path << std::endl;
        return false;
    }
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(file, line)) {
        line = trim(line);
        if (!line.empty() && line[0] != '#') {
            lines.push_back(line);
        }
    }
    if (lines.size() < 3) {
        std::cerr << path << " needs: port, shared folder, dead peer timeout (seconds)" << std::endl;
        return false;
    }
    try {
        tracker_port = std::stoi(lines[0]);
        dead_peer_timeout = std::stoll(lines[2]);
    } catch (...) {
        std::cerr << "Invalid number in " << path << std::endl;
        return false;
    }
    tracker_dir = lines[1];
    return tracker_port > 0 && tracker_port <= 65535 && dead_peer_timeout > 0;
}

int main() {
    if (!load_sconfig("sconfig")) {
        return 1;
    }

    std::error_code ec;
    fs::create_directories(tracker_dir, ec);
    if (ec) {
        std::cerr << "Cannot create folder " << tracker_dir << std::endl;
        return 1;
    }

    // socket
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        std::cerr << "socket() failed" << std::endl;
        return 1;
    }

    // SO_REUSEADDR lets the program reuse IP:PORT after restart
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(tracker_port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(fd, (const sockaddr *) &addr, sizeof(addr))) {
        std::cerr << "bind() failed on port " << tracker_port << std::endl;
        return 1;
    }
    if (listen(fd, SOMAXCONN)) {
        std::cerr << "listen() failed" << std::endl;
        return 1;
    }
    log_line("listening on port " + std::to_string(tracker_port) + ", tracker files in " + tracker_dir.string());

    while (true) {
        int connfd = accept(fd, nullptr, nullptr);
        if (connfd < 0) {
            std::cerr << "Tracker: error accepting connection" << std::endl;
            continue;
        }

        // Each request is handed to its own worker thread, which closes the connection after replying
        std::thread([connfd]() {
            handle_request(connfd);
            shutdown(connfd, SHUT_RDWR);
            close(connfd);
        }).detach();
    }
}
