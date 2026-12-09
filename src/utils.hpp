#ifndef UTILS_H
#define UTILS_H

#include <chrono>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>
#include <openssl/evp.h>

std::vector<std::string> split_string(const std::string& str, char delimiter);

std::string trim(const std::string& str);

std::string lowercase(std::string text);

std::string md5(const std::string& str);
std::string file_md5(const std::string& path);
bool parse_size(const std::string& text, size_t& value);
std::vector<std::string> command_args(const std::string& line);

std::string strip_brackets(std::string s);

long long current_timestamp();

#endif