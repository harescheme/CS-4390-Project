#include "trackerfile.hpp"

fs::path tracker_dir = "torrents";

const std::set<std::string> valid_keys {"Filename", "Filesize", "Description", "MD5"};

fs::path get_tracker_file_path(const std::string& filename) {
    return tracker_dir / (filename + ".track");
}

// Reads a tracker file completely and populates the tracker_file struct. Returns true on success, false on failure.
bool read_tracker_file(const std::string& filename, tracker_file& tfile) {
    if (!validate_filename(filename)) return false;
    fs::path filepath = get_tracker_file_path(filename);
    std::ifstream file(filepath);
    if (!file.is_open()) {
        std::cerr << "Failed to open tracker file: " << filename << std::endl;
        return false;
    }

    return parse_tracker_file(file, filename, tfile);
}

bool parse_tracker_file(std::istream& file, const std::string& filename, tracker_file& tfile) {
    if (!validate_filename(filename)) return false;
    tfile = tracker_file{};
    std::map<std::string, std::string> metadata;
    std::string line;
    while (std::getline(file, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') {
            continue;   // skip comments
        }

        size_t colon_pos = line.find(':');
        if (colon_pos == std::string::npos) {
            std::cerr << "Invalid line in tracker file: " << line << std::endl;
            return false;
        }

        // Key-value pairs must be in valid_key, otherwise treated as peer
        std::string key = line.substr(0, colon_pos);
        std::string value = trim(line.substr(colon_pos + 1));
        if (valid_keys.find(key) == valid_keys.end()) {
            // Try to parse as a peer line
            peer_tracker_file peer;
            if (!parse_peer_line(line, peer)) return false;
            tfile.peers.push_back(peer);

            continue;
        }
        if (metadata.find(key) != metadata.end()) {
            std::cerr << "Duplicate key in tracker file: " << key << std::endl;
            return false;
        }

        metadata[key] = value;
    }

    for (const std::string& key : valid_keys) {
        if (key != "Description" && metadata.find(key) == metadata.end()) {
            std::cerr << "Missing key in tracker file: " << key << std::endl;
            return false;
        }
    }

    tfile.filename = metadata["Filename"];

    if (tfile.filename != filename || !validate_filesize(metadata["Filesize"], tfile.filesize)) return false;
    for (const auto& peer : tfile.peers) {
        if (peer.end_byte > tfile.filesize) return false;
    }

    tfile.description = metadata["Description"];

    if (!validate_md5(metadata["MD5"])) {
        std::cerr << "Invalid MD5 hash in tracker file: " << metadata["MD5"] << std::endl;
        return false;
    }
    tfile.md5 = metadata["MD5"];

    return !file.bad();
}

// Parses a peer line in the tracker file
bool parse_peer_line(const std::string& line, peer_tracker_file& peer) {
    std::vector<std::string> tokens = split_string(line, ':');
    if (tokens.size() != 5) {
        std::cerr << "Invalid peer line: " << line << std::endl;
        return false;
    }

    if (!validate_ip_address(tokens[0], peer.ip_address)) {
        std::cerr << "Invalid IP address in peer line: " << tokens[0] << std::endl;
        return false;
    }

    if (!validate_port(tokens[1], peer.port)) {
        std::cerr << "Invalid port in peer line: " << tokens[1] << std::endl;
        return false;
    }

    if (!validate_start_end_bytes(tokens[2], tokens[3], peer.start_byte, peer.end_byte)) {
        std::cerr << "Invalid start or end byte in peer line: " << tokens[2] << ", " << tokens[3] << std::endl;
        return false;
    }

    if (!validate_timestamp(tokens[4], peer.timestamp)) {
        std::cerr << "Invalid timestamp in peer line: " << tokens[4] << std::endl;
        return false;
    }

    return true;
}

// Converts a tracker file struct to a string representation
std::string tracker_file_to_string(const tracker_file& tfile) {
    std::stringstream ss;
    ss << "Filename: " << tfile.filename << '\n';
    ss << "Filesize: " << tfile.filesize << '\n';
    ss << "Description: " << tfile.description << '\n';
    ss << "MD5: " << tfile.md5 << '\n';

    for (const auto& peer : tfile.peers) {
        char ip_str[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &peer.ip_address, ip_str, sizeof(ip_str));
        ss << ip_str << ":" << peer.port << ":" << peer.start_byte
           << ":" << peer.end_byte << ":" << peer.timestamp << "\n";
    }

    return ss.str();
}

// Writes a tracker file struct to a file using its string representation
bool write_tracker_file(const std::string& filename, const tracker_file& tfile) {
    if (!validate_filename(filename)) return false;
    fs::path filepath = get_tracker_file_path(filename);
    // Replace only after a complete write, preserving the old file on failure.
    fs::path temporary = filepath.string() + ".tmp";
    std::ofstream file(temporary);
    file << tracker_file_to_string(tfile);
    file.close();
    std::error_code ec;
    if (!file.fail()) {
        fs::rename(temporary, filepath, ec);
        if (!ec) return true;
    }
    fs::remove(temporary, ec);
    std::cerr << "Failed to write tracker file: " << filename << std::endl;
    return false;
}

// Lists all tracker files available on the server. Could consider caching in memory, but this project is simple enough.
std::vector<tracker_file> list_tracker_files() {
    std::vector<tracker_file> files;
    for (const auto& entry : fs::directory_iterator(tracker_dir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".track") {
            tracker_file tfile;
            if (read_tracker_file(entry.path().stem().string(), tfile)) {
                files.push_back(tfile);
            }
        }
    }
    return files;
}


// Validation helper functions

bool validate_filename(const std::string& filename) {
    return !filename.empty() && filename != "." && filename != ".." &&
           filename.find_first_of("/\\ <>\t\r\n:") == std::string::npos;
}

bool validate_filesize(const std::string& text, size_t& value) {
    return parse_size(text, value);
}

bool validate_md5(const std::string& md5) {
    return md5.length() == 32 && std::all_of(md5.begin(), md5.end(), [](unsigned char c) { return std::isxdigit(c); });
}

bool validate_ip_address(const std::string& ip_address_str, struct in_addr& ip_address) {
    return inet_pton(AF_INET, ip_address_str.c_str(), &ip_address) == 1;
}

bool validate_port(const std::string& port_str, int& port) {
    size_t value;
    if (!validate_filesize(port_str, value) || value == 0 || value > 65535) return false;
    port = static_cast<int>(value);
    return true;
}

bool validate_start_end_bytes(const std::string& start_str, const std::string& end_str, size_t& start_byte, size_t& end_byte) {
    if (!validate_filesize(start_str, start_byte)) {
        return false;
    }
    if (!validate_filesize(end_str, end_byte)) {
        return false;
    }
    return start_byte <= end_byte;
}

bool validate_timestamp(const std::string& timestamp_str, size_t& timestamp) {
    return validate_filesize(timestamp_str, timestamp);
}
