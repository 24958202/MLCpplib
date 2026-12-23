#include <array>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <expected>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <spawn.h>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

extern char** environ;

struct CommandResult {
    int exit_code{};
    std::string stdout_text;
};

struct HashEntry {
    std::string hash;
    std::string path;
};

std::expected<CommandResult, std::string>
run_b3sum_dir(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;

    std::error_code ec;
    std::vector<std::string> args = {"b3sum", "--"};
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        std::error_code st_ec;
        if (entry.is_regular_file(st_ec) && !st_ec) {
            args.push_back(entry.path().string());
        }
    }
    if (ec) {
        return std::unexpected("directory scan failed: " + ec.message());
    }
    if (args.size() == 2) {
        return CommandResult{0, {}}; // No regular files found
    }

    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& s : args) {
        argv.push_back(s.data());
    }
    argv.push_back(nullptr);

    int out_fds[2]{-1, -1};
    if (::pipe(out_fds) != 0) {
        return std::unexpected(std::error_code(errno, std::generic_category()).message());
    }
    for (int fd : out_fds) {
        const int flags = ::fcntl(fd, F_GETFD);
        if (flags == -1 || ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == -1) {
            const int err = errno;
            ::close(out_fds[0]);
            ::close(out_fds[1]);
            return std::unexpected(std::error_code(err, std::generic_category()).message());
        }
    }

    posix_spawn_file_actions_t actions;
    if (const int rc = ::posix_spawn_file_actions_init(&actions); rc != 0) {
        ::close(out_fds[0]);
        ::close(out_fds[1]);
        return std::unexpected(std::error_code(rc, std::generic_category()).message());
    }
    // dup2 clears FD_CLOEXEC on STDOUT_FILENO in the child
    ::posix_spawn_file_actions_adddup2(&actions, out_fds[1], STDOUT_FILENO);
    ::posix_spawn_file_actions_addclose(&actions, out_fds[0]);
    ::posix_spawn_file_actions_addclose(&actions, out_fds[1]);

    pid_t pid{};
    const int spawn_rc =
        ::posix_spawnp(&pid, "b3sum", &actions, nullptr, argv.data(), environ);
    ::posix_spawn_file_actions_destroy(&actions);
    ::close(out_fds[1]); // Parent must close write end to observe EOF

    if (spawn_rc != 0) {
        ::close(out_fds[0]);
        return std::unexpected(std::error_code(spawn_rc, std::generic_category()).message());
    }

    std::string output;
    std::array<char, 4096> buf{};
    while (true) {
        const ssize_t n = ::read(out_fds[0], buf.data(), buf.size());
        if (n > 0) {
            output.append(buf.data(), static_cast<std::size_t>(n));
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            const int err = errno;
            ::close(out_fds[0]);
            int status{};
            while (::waitpid(pid, &status, 0) == -1 && errno == EINTR) {}
            return std::unexpected(std::error_code(err, std::generic_category()).message());
        }
    }
    ::close(out_fds[0]);

    int status{};
    while (::waitpid(pid, &status, 0) == -1) {
        if (errno != EINTR) {
            return std::unexpected(std::error_code(errno, std::generic_category()).message());
        }
    }

    if (WIFEXITED(status)) {
        return CommandResult{WEXITSTATUS(status), std::move(output)};
    }
    if (WIFSIGNALED(status)) {
        return std::unexpected("killed by signal " + std::to_string(WTERMSIG(status)));
    }
    return std::unexpected("process ended abnormally");
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cerr << "Usage: " << (argc > 0 ? argv[0] : "b3sum_check_main")
                  << " <directory>\n";
        return 2;
    }

    const std::filesystem::path target_dir{argv[1]};
    const auto res = run_b3sum_dir(target_dir);
    if (!res) {
        std::cerr << "Error running b3sum: " << res.error() << '\n';
        return 1;
    }

    if (res->exit_code != 0) {
        std::cerr << "Warning: b3sum exited with status " << res->exit_code << '\n';
    }

    if (res->stdout_text.empty() && res->exit_code == 0) {
        std::cout << "No regular files found in " << target_dir.string() << '\n';
        return 0;
    }

    // Validate that a candidate digest is 64 ASCII hex characters
    auto is_hex_64 = [](std::string_view sv) noexcept {
        if (sv.size() != 64) {
            return false;
        }
        for (unsigned char ch : sv) {
            if (!std::isxdigit(ch)) {
                return false;
            }
        }
        return true;
    };

    std::vector<HashEntry> entries;
    std::size_t parse_errors = 0;

    // Walk stdout_text line by line without extra stream copies
    std::string_view remaining = res->stdout_text;
    while (!remaining.empty()) {
        std::string_view line;
        const std::size_t nl = remaining.find('\n');
        if (nl == std::string_view::npos) {
            line = remaining;
            remaining = {};
        } else {
            line = remaining.substr(0, nl);
            remaining.remove_prefix(nl + 1);
        }

        if (line.empty()) {
            continue;
        }

        const std::string_view original_line = line;

        // b3sum typically prefixes lines with '\' when a filename has '\' or '\n'
        const bool escaped = (line.front() == '\\');
        if (escaped) {
            line.remove_prefix(1);
        } else if (line.back() == '\r') {
            line.remove_suffix(1);
        }

        // Standard line layout: <64 hex chars><two spaces><path>
        if (line.size() <= 66 || line.substr(64, 2) != "  " ||
            !is_hex_64(line.substr(0, 64))) {
            std::cerr << "Warning: skipping unexpected line: " << original_line << '\n';
            ++parse_errors;
            continue;
        }

        std::string hash{line.substr(0, 64)};
        const std::string_view raw_path = line.substr(66);

        std::string path;
        if (!escaped) {
            path.assign(raw_path);
        } else {
            path.reserve(raw_path.size());
            for (std::size_t i = 0; i < raw_path.size(); ++i) {
                if (raw_path[i] == '\\' && i + 1 < raw_path.size()) {
                    ++i;
                    switch (raw_path[i]) {
                        case '\\': path.push_back('\\'); break;
                        case 'n':  path.push_back('\n'); break;
                        case 'r':  path.push_back('\r'); break;
                        default:
                            path.push_back('\\');
                            path.push_back(raw_path[i]);
                            break;
                    }
                } else {
                    path.push_back(raw_path[i]);
                }
            }
        }

        entries.push_back(HashEntry{
            .hash = std::move(hash),
            .path = std::move(path),
        });
    }

    // Read/consume the parsed results
    for (const auto& entry : entries) {
        std::cout << "hash=" << entry.hash << "  path=" << entry.path << '\n';
    }
    std::cout << "Total parsed files: " << entries.size() << '\n';

    if (res->exit_code != 0) {
        return res->exit_code;
    }
    return parse_errors > 0 ? 1 : 0;
}
