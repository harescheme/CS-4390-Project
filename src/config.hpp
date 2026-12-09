#ifndef CONFIG_H
#define CONFIG_H

#include <fstream>
#include <iostream>
#include <string>
#include <vector>
#include <climits>
#include <arpa/inet.h>

#include "utils.hpp"

struct peer_config {
    // peer_client.cfg
    int tracker_port;
    std::string tracker_ip;
    int update_interval;
    int download_workers = 4;
    size_t segment_size = 1048576;
    int retry_interval = 2;

    // peer_server.cfg
    int listen_port;
    std::string shared_dir;
};

// Reads all non-empty lines of a config file. Returns false if it cannot be opened
inline bool read_config_lines(const std::string &path, std::vector<std::string> &lines) {
    std::ifstream file(path);
    if (!file.is_open()) {
        std::cerr << "Failed to open config file: " << path << std::endl;
        return false;
    }

    std::string line;
    while (std::getline(file, line)) {
        line = trim(line);
        if (!line.empty()) {
            lines.push_back(line);
        }
    }
    return true;
}

// Loads both config files into cfg. Returns false (after printing why) on any problem
inline bool load_peer_config(const std::string &client_path, const std::string &server_path, peer_config &cfg) {
    std::vector<std::string> client_lines, server_lines;
    if (!read_config_lines(client_path, client_lines) || !read_config_lines(server_path, server_lines)) {
        return false;
    }
    if (client_lines.size() < 3) {
        std::cerr << client_path << " needs: tracker port, tracker IP, update interval" << std::endl;
        return false;
    }
    if (server_lines.size() < 2) {
        std::cerr << server_path << " needs: listen port, shared folder" << std::endl;
        return false;
    }

    size_t tracker_port, listen_port, interval;
    in_addr ip{};
    if (!parse_size(client_lines[0], tracker_port) || tracker_port == 0 || tracker_port > 65535 ||
        !parse_size(server_lines[0], listen_port) || listen_port == 0 || listen_port > 65535 ||
        !parse_size(client_lines.back(), interval) || interval == 0 || interval > INT_MAX ||
        inet_pton(AF_INET, client_lines[1].c_str(), &ip) != 1) {
        std::cerr << "Invalid port, IPv4 address, or update interval in config files" << std::endl;
        return false;
    }
    cfg.tracker_port = static_cast<int>(tracker_port);
    cfg.tracker_ip = client_lines[1];
    cfg.update_interval = static_cast<int>(interval);
    cfg.listen_port = static_cast<int>(listen_port);
    if (client_lines.size() != 3) {
        size_t workers, segment, retry;
        if (client_lines.size() != 6 || !parse_size(client_lines[2], workers) || workers < 1 || workers > 32 ||
            !parse_size(client_lines[3], segment) || segment < 1024 || segment > 67108864 || segment % 1024 != 0 ||
            !parse_size(client_lines[4], retry) || retry < 1 || retry > INT_MAX) {
            std::cerr << "Invalid download workers, segment size, or retry interval" << std::endl;
            return false;
        }
        cfg.download_workers = static_cast<int>(workers);
        cfg.segment_size = segment;
        cfg.retry_interval = static_cast<int>(retry);
    }
    cfg.shared_dir = server_lines.back();
    return true;
}

#endif
