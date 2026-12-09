
#include "utils.hpp"
#include <fstream>
#include <algorithm>
#include <stdexcept>
#include <cctype>

// Self explanatory, splits a string by a delimiter
std::vector<std::string> split_string(const std::string& str, char delimiter) {
    std::vector<std::string> tokens;
    std::stringstream ss(str);
    std::string token;
    while (std::getline(ss, token, delimiter)) {
        tokens.push_back(token);
    }
    return tokens;
}

std::string trim(const std::string& str) {
    size_t first = str.find_first_not_of(" \t\n\r");
    if (first == std::string::npos) {
        return ""; // string is all whitespace
    }
    size_t last = str.find_last_not_of(" \t\n\r");
    return str.substr(first, last - first + 1);
}

std::string lowercase(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
    return text;
}

static std::string finish_md5(EVP_MD_CTX* ctx) {
    unsigned char hash[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    int ok = EVP_DigestFinal_ex(ctx, hash, &length);
    EVP_MD_CTX_free(ctx);
    if (ok != 1) throw std::runtime_error("MD5 failed");
    std::stringstream ss;
    for (unsigned int i = 0; i < length; ++i)
        ss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(hash[i]);
    return ss.str();
}

static EVP_MD_CTX* start_md5() {
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx || EVP_DigestInit_ex(ctx, EVP_md5(), nullptr) != 1) {
        EVP_MD_CTX_free(ctx);
        throw std::runtime_error("Cannot initialize MD5");
    }
    return ctx;
}

std::string md5(const std::string& str) {
    EVP_MD_CTX* ctx = start_md5();
    if (EVP_DigestUpdate(ctx, str.data(), str.size()) != 1) {
        EVP_MD_CTX_free(ctx);
        throw std::runtime_error("MD5 failed");
    }
    return finish_md5(ctx);
}

std::string file_md5(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("Cannot read " + path);
    EVP_MD_CTX* ctx = start_md5();
    char buffer[8192];
    while (file.read(buffer, sizeof(buffer)) || file.gcount()) {
        if (EVP_DigestUpdate(ctx, buffer, file.gcount()) != 1) {
            EVP_MD_CTX_free(ctx);
            throw std::runtime_error("MD5 failed");
        }
    }
    if (!file.eof()) {
        EVP_MD_CTX_free(ctx);
        throw std::runtime_error("Error reading " + path);
    }
    return finish_md5(ctx);
}

bool parse_size(const std::string& text, size_t& value) {
    if (text.empty() || !std::all_of(text.begin(), text.end(),
            [](unsigned char c) { return c >= '0' && c <= '9'; })) return false;
    try {
        size_t used;
        value = std::stoul(text, &used);
        return used == text.size();
    } catch (...) {
        return false;
    }
}

std::vector<std::string> command_args(const std::string& line) {
    std::istringstream input(strip_brackets(line));
    std::vector<std::string> args;
    std::string arg;
    while (input >> arg) args.push_back(arg);
    return args;
}

// trim + strip angle brackets
std::string strip_brackets(std::string s) {
    s = trim(s);
    if (s.size() >= 2 && s.front() == '<' && s.back() == '>') {
        s = s.substr(1, s.size() - 2);
    }
    return s;
}

long long current_timestamp() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();
}
