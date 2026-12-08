#include "common.h"
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>
#include <algorithm>

namespace {
constexpr std::size_t chunk = 65536;
constexpr int control_port = 9000;
const char* root_name = "server_files";

using Parts = std::vector<std::string>;

bool parse_uint(const std::string& s, uint64_t& n) {
    n = 0;
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9' ||
            n > (std::numeric_limits<uint64_t>::max() - static_cast<uint64_t>(c - '0')) / 10) {
            return false;
        }
        n = n * 10 + static_cast<uint64_t>(c - '0');
    }
    return true;
}

// Resolve a relative path against base. "." is allowed, ".." may not escape root.
bool resolve(const Parts& base, const std::string& path, Parts& out) {
    if (path.empty() || path.front() == '/' || path.back() == '/') return false;
    Parts result = base;
    std::size_t start = 0;
    while (start <= path.size()) {
        std::size_t slash = path.find('/', start);
        std::string part = path.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        if (part.empty()) return false;
        if (part == ".") {
            // skip
        } else if (part == "..") {
            if (result.empty()) return false;
            result.pop_back();
        } else {
            result.push_back(part);
        }
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    out = result;
    return true;
}

bool is_prefix(const Parts& prefix, const Parts& path) {
    if (prefix.size() > path.size()) return false;
    return std::equal(prefix.begin(), prefix.end(), path.begin());
}

int open_root(const std::string& name) {
    return open(name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

int open_dir(int root, const Parts& parts) {
    int fd = openat(root, ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    for (const auto& part : parts) {
        int next = openat(fd, part.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        close(fd);
        if (next < 0) return -1;
        fd = next;
    }
    return fd;
}

int open_parent(int root, const Parts& parts, std::string& leaf) {
    if (parts.empty()) return -1;
    Parts parent(parts.begin(), parts.end() - 1);
    int fd = open_dir(root, parent);
    if (fd < 0) return -1;
    leaf = parts.back();
    return fd;
}

bool remove_created(int root, const Parts& target) {
    if (target.empty()) return false;
    Parts parent(target.begin(), target.end() - 1);
    int dir = open_dir(root, parent);
    if (dir < 0) return false;
    int rc = unlinkat(dir, target.back().c_str(), 0);
    close(dir);
    return rc == 0;
}

std::string display_path(const Parts& parts) {
    std::string out;
    for (const auto& part : parts) out += "/" + part;
    return out.empty() ? "/" : out;
}

bool reply(int c, const std::string& line) { return send_line(c, line); }
bool error(int c, const std::string& why) { return reply(c, "ERR " + why); }

bool command_ping(int c, const std::vector<std::string>& args) {
    if (!args.empty()) return error(c, "invalid arguments");
    return reply(c, "OK PONG");
}

bool command_pwd(int c, const Parts& cwd, const std::vector<std::string>& args) {
    if (!args.empty()) return error(c, "invalid arguments");
    return reply(c, "OK " + display_path(cwd));
}

bool command_cd(int c, int root, Parts& cwd, const std::vector<std::string>& args) {
    if (args.size() != 1) return error(c, "invalid arguments");
    Parts target;
    if (!resolve(cwd, args[0], target)) return error(c, "outside root");
    int fd = open_dir(root, target);
    if (fd < 0) return error(c, "not found");
    close(fd);
    cwd = target;
    return reply(c, "OK");
}

bool command_ls(int c, int root, const Parts& cwd, const std::vector<std::string>& args) {
    if (!args.empty()) return error(c, "invalid arguments");
    int fd = open_dir(root, cwd);
    if (fd < 0) return error(c, "not found");
    DIR* dir = fdopendir(fd);
    if (!dir) {
        close(fd);
        return error(c, "not found");
    }

    std::string payload;
    dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0) continue;
        struct stat st {};
        if (fstatat(dirfd(dir), entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        if (S_ISDIR(st.st_mode)) payload += "D ";
        else if (S_ISREG(st.st_mode)) payload += "F ";
        else continue;
        payload += entry->d_name;
        payload += '\n';
    }
    closedir(dir);

    if (!reply(c, "OK " + std::to_string(payload.size()))) return false;
    return payload.empty() || send_all(c, payload.data(), payload.size());
}

bool command_mkdir(int c, int root, const Parts& cwd, const std::vector<std::string>& args) {
    if (args.size() != 1) return error(c, "invalid arguments");
    Parts target;
    if (!resolve(cwd, args[0], target) || target.empty() || target == cwd) return error(c, "invalid path");
    std::string leaf;
    int dir = open_parent(root, target, leaf);
    if (dir < 0) return error(c, "parent not found");
    int rc = mkdirat(dir, leaf.c_str(), 0777);
    int saved = errno;
    close(dir);
    if (rc == 0) return reply(c, "OK");
    if (saved == EEXIST) return error(c, "exists");
    return error(c, "mkdir failed");
}

bool command_rmdir(int c, int root, const Parts& cwd, const std::vector<std::string>& args) {
    if (args.size() != 1) return error(c, "invalid arguments");
    Parts target;
    if (!resolve(cwd, args[0], target) || target.empty() || target == cwd || is_prefix(target, cwd)) return error(c, "invalid path");
    std::string leaf;
    int dir = open_parent(root, target, leaf);
    if (dir < 0) return error(c, "parent not found");
    int rc = unlinkat(dir, leaf.c_str(), AT_REMOVEDIR);
    int saved = errno;
    close(dir);
    if (rc == 0) return reply(c, "OK");
    if (saved == ENOTEMPTY || saved == EEXIST) return error(c, "not empty");
    return error(c, "rmdir failed");
}

bool command_touch(int c, int root, const Parts& cwd, const std::vector<std::string>& args) {
    if (args.size() != 1) return error(c, "invalid arguments");
    Parts target;
    if (!resolve(cwd, args[0], target) || target.empty() || target == cwd) return error(c, "invalid path");
    std::string leaf;
    int dir = open_parent(root, target, leaf);
    if (dir < 0) return error(c, "parent not found");
    int fd = openat(dir, leaf.c_str(), O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0666);
    int saved = errno;
    if (fd >= 0) close(fd);
    close(dir);
    if (fd >= 0) return reply(c, "OK");
    if (saved == ELOOP) return error(c, "symlink");
    return error(c, "touch failed");
}

bool command_rm(int c, int root, const Parts& cwd, const std::vector<std::string>& args) {
    if (args.size() != 1) return error(c, "invalid arguments");
    Parts target;
    if (!resolve(cwd, args[0], target) || target.empty() || target == cwd) return error(c, "invalid path");
    std::string leaf;
    int dir = open_parent(root, target, leaf);
    if (dir < 0) return error(c, "parent not found");
    struct stat st {};
    if (fstatat(dir, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
        close(dir);
        return error(c, "not found");
    }
    if (!S_ISREG(st.st_mode)) {
        close(dir);
        return error(c, "not a regular file");
    }
    int rc = unlinkat(dir, leaf.c_str(), 0);
    int saved = errno;
    close(dir);
    if (rc == 0) return reply(c, "OK");
    (void)saved;
    return error(c, "rm failed");
}

bool command_get(int c, int root, const Parts& cwd, const std::vector<std::string>& args) {
    if (args.size() != 1) return error(c, "invalid arguments");
    Parts target;
    if (!resolve(cwd, args[0], target) || target.empty() || target == cwd) return error(c, "invalid path");
    std::string leaf;
    int dir = open_parent(root, target, leaf);
    if (dir < 0) return error(c, "parent not found");
    int fd = openat(dir, leaf.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    int saved = errno;
    close(dir);
    if (fd < 0) {
        if (saved == ELOOP) return error(c, "symlink");
        return error(c, "not found");
    }
    struct stat st {};
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        close(fd);
        return error(c, "not a regular file");
    }
    uint64_t left = static_cast<uint64_t>(st.st_size);
    if (!reply(c, "OK " + std::to_string(left))) {
        close(fd);
        return false;
    }
    char buffer[chunk];
    while (left > 0) {
        std::size_t take = static_cast<std::size_t>(left < chunk ? left : chunk);
        ssize_t got;
        do { got = read(fd, buffer, take); } while (got < 0 && errno == EINTR);
        if (got <= 0) {
            close(fd);
            return false;
        }
        if (!send_all(c, buffer, static_cast<std::size_t>(got))) {
            close(fd);
            return false;
        }
        left -= static_cast<uint64_t>(got);
    }
    close(fd);
    return true;
}

bool write_all(int fd, const char* data, std::size_t n) {
    while (n > 0) {
        ssize_t written = write(fd, data, n);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        data += written;
        n -= static_cast<std::size_t>(written);
    }
    return true;
}

bool command_put(int c, int root, const Parts& cwd, const std::vector<std::string>& args) {
    if (args.size() != 2) return error(c, "invalid arguments");
    uint64_t length = 0;
    if (!parse_uint(args[1], length)) return false;  // illegal length: close session
    Parts target;
    if (!resolve(cwd, args[0], target) || target.empty() || target == cwd) return error(c, "invalid path");
    std::string leaf;
    int dir = open_parent(root, target, leaf);
    if (dir < 0) return error(c, "parent not found");

    struct stat st {};
    if (fstatat(dir, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
        close(dir);
        return error(c, "exists");
    }
    if (errno != ENOENT) {
        close(dir);
        return error(c, "stat failed");
    }

    int fd = openat(dir, leaf.c_str(),
                    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
    int saved = errno;
    close(dir);
    if (fd < 0) {
        if (saved == EEXIST) return error(c, "exists");
        if (saved == ELOOP) return error(c, "symlink");
        return error(c, "create failed");
    }

    if (!reply(c, "READY")) {
        close(fd);
        remove_created(root, target);
        return false;
    }

    char buffer[chunk];
    uint64_t left = length;
    while (left > 0) {
        std::size_t take = static_cast<std::size_t>(left < chunk ? left : chunk);
        if (!recv_exact(c, buffer, take)) {
            close(fd);
            remove_created(root, target);
            return false;
        }
        if (!write_all(fd, buffer, take)) {
            close(fd);
            remove_created(root, target);
            return false;
        }
        left -= take;
    }
    close(fd);
    return reply(c, "OK");
}

bool handle(int c, int root, Parts& cwd, const std::string& line) {
    std::istringstream in(line);
    std::vector<std::string> words;
    std::string word;
    while (in >> word) words.push_back(word);
    if (words.empty()) return error(c, "empty command");
    const std::string& cmd = words[0];
    std::vector<std::string> args(words.begin() + 1, words.end());

    if (cmd == "PING") return command_ping(c, args);
    if (cmd == "PWD") return command_pwd(c, cwd, args);
    if (cmd == "LS") return command_ls(c, root, cwd, args);
    if (cmd == "CD") return command_cd(c, root, cwd, args);
    if (cmd == "MKDIR") return command_mkdir(c, root, cwd, args);
    if (cmd == "RMDIR") return command_rmdir(c, root, cwd, args);
    if (cmd == "TOUCH") return command_touch(c, root, cwd, args);
    if (cmd == "RM") return command_rm(c, root, cwd, args);
    if (cmd == "GET") return command_get(c, root, cwd, args);
    if (cmd == "PUT") return command_put(c, root, cwd, args);
    if (cmd == "QUIT") {
        if (!args.empty()) return error(c, "invalid arguments");
        reply(c, "OK");
        return false;
    }
    return error(c, "unknown command");
}
}

int main() {
    int root = open_root(root_name);
    if (root < 0) {
        std::perror("server_files");
        return 1;
    }

    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        std::perror("socket");
        close(root);
        return 1;
    }
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);

    sockaddr_in a {};
    a.sin_family = AF_INET;
    a.sin_port = htons(control_port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0 || listen(s, 5) < 0) {
        std::perror("bind/listen");
        close(s);
        close(root);
        return 1;
    }
    std::cout << "Listening on 127.0.0.1:9000" << std::endl;

    for (;;) {
        int c = accept(s, nullptr, nullptr);
        if (c < 0) {
            if (errno == EINTR) continue;
            std::perror("accept");
            break;
        }
        Parts cwd;
        std::string line;
        while (recv_line(c, line)) {
            if (!handle(c, root, cwd, line)) break;
        }
        close(c);
    }
    close(s);
    close(root);
    return 0;
}
