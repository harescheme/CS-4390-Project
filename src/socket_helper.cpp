#include "socket_helper.hpp"
#include <cerrno>

// Constructor
socket_reader::socket_reader(int connfd) : connfd(connfd) {
    std::fill(buffer, buffer + BUFFER_SIZE, 0);
}

// Reads one line from the socket. Returns 0 on success, < 0 for error
int socket_reader::read_line(std::string& line) {
    while (true) {
        while (buffer_index < buffer_bytes) {
            line += buffer[buffer_index++];
            if (line.back() == '\n') {
                return 0;
            }
        }
        int bytes_read = refresh_buffer();
        if (bytes_read < 0) {
            return bytes_read;
        }
        if (bytes_read == 0) {
            // End of stream
            return -1;
        }
    }
}

// Refreshes the internal buffer. Returns the number of bytes read, or < 0 for error
int socket_reader::refresh_buffer() {
    do {
        buffer_bytes = recv(connfd, buffer, BUFFER_SIZE, 0);
    } while (buffer_bytes < 0 && errno == EINTR);
    if (buffer_bytes < 0) {
        std::cerr << "Error reading from socket" << std::endl;
        return buffer_bytes;
    }
    buffer_index = 0;
    return buffer_bytes;
}

int socket_reader::read_data(char* out, size_t n) {
    size_t got = 0;
    while (got < n) {
        if (buffer_index >= buffer_bytes && refresh_buffer() <= 0) return -1;
        size_t take = std::min(n - got, (size_t)(buffer_bytes-buffer_index));
        std::memcpy(out + got, buffer + buffer_index, take);
        buffer_index += take;
        got += take;
    }
    return 0;
}

socket_writer::socket_writer(int connfd) : connfd(connfd) {}

// Flushes the internal buffer after appending data using the << operator.
// Returns 0 on success, < 0 for error
int socket_writer::flush() {
    std::string data = buffer.str();
    size_t total_bytes_sent = 0;
    while (total_bytes_sent < data.size()) {
        ssize_t bytes_sent = send(connfd, data.c_str() + total_bytes_sent, data.size() - total_bytes_sent, MSG_NOSIGNAL);
        if (bytes_sent < 0 && errno == EINTR) continue;
        if (bytes_sent <= 0) {
            std::cerr << "Error writing to socket" << std::endl;
            return -1;
        }
        total_bytes_sent += bytes_sent;
    }

    // Clear the buffer after sending
    buffer.str("");
    buffer.clear();
    return 0;
}


// Bound waits when a remote peer stops responding, including connect() on Linux.
void set_socket_timeout(int fd) {
    timeval timeout{5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
}
