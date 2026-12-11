#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>

#include <curl/curl.h>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

volatile std::sig_atomic_t g_interrupted = 0;

void handle_sigint(int) noexcept {
    g_interrupted = 1;
}

struct CliArgs {
    std::string url;
    fs::path output_dir = ".";
    fs::path output_file;
    std::string token;
    bool show_help = false;
    bool parse_ok = true;
    std::string error_msg;
};

struct DownloadState {
    int fd = -1;
    bool write_error = false;
    curl_off_t resume_offset = 0;
    std::chrono::steady_clock::time_point attempt_start{};
    std::chrono::steady_clock::time_point last_draw{};
};

std::string derive_filename_from_url(std::string_view url) {
    // Strip query string and fragment
    if (const auto q_pos = url.find_first_of("?#"); q_pos != std::string_view::npos) {
        url = url.substr(0, q_pos);
    }
    // Trim trailing slashes
    while (!url.empty() && url.back() == '/') {
        url.remove_suffix(1);
    }
    const auto slash_pos = url.rfind('/');
    if (slash_pos != std::string_view::npos && slash_pos + 1 < url.size()) {
        return std::string(url.substr(slash_pos + 1));
    }
    return "downloaded_file.bin";
}

CliArgs parse_cli(int argc, char* argv[]) {
    CliArgs args;
    bool dir_provided = false;

    if (const char* env_token = std::getenv("HF_TOKEN"); env_token != nullptr) {
        args.token = env_token;
    }

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            args.show_help = true;
            return args;
        }
        if (arg == "-o" || arg == "--output" || arg == "-d" || arg == "--dir") {
            if (i + 1 >= argc) {
                args.parse_ok = false;
                args.error_msg = "Missing directory path after " + std::string(arg);
                return args;
            }
            args.output_dir = argv[++i];
            dir_provided = true;
        } else if (arg == "-t" || arg == "--token") {
            if (i + 1 >= argc) {
                args.parse_ok = false;
                args.error_msg = "Missing token after " + std::string(arg);
                return args;
            }
            args.token = argv[++i];
        } else if (arg.starts_with('-')) {
            args.parse_ok = false;
            args.error_msg = "Unknown option: " + std::string(arg);
            return args;
        } else if (args.url.empty()) {
            args.url = std::string(arg);
        } else if (!dir_provided) {
            args.output_dir = fs::path(arg);
            dir_provided = true;
        } else {
            args.parse_ok = false;
            args.error_msg = "Unexpected extra argument: " + std::string(arg);
            return args;
        }
    }

    if (args.url.empty()) {
        args.parse_ok = false;
        args.error_msg = "Download URL is required.";
        return args;
    }

    if (args.output_dir.empty()) {
        args.output_dir = ".";
    }

    const std::string filename = derive_filename_from_url(args.url);
    args.output_file = args.output_dir / filename;

    return args;
}

void print_usage(std::string_view prog_name) {
    std::println(
        "Usage:\n"
        "  {} <url> [output_dir] [-o <output_dir>] [-t <hf_token>]\n\n"
        "Options:\n"
        "  -o, --output <dir>    Destination directory (defaults to current directory '.')\n"
        "  -d, --dir <dir>       Alias for --output\n"
        "  -t, --token <token>   Hugging Face Bearer token (also reads $HF_TOKEN)\n"
        "  -h, --help            Show this help message\n\n"
        "Examples:\n"
        "  {} \"https://huggingface.co/city96/LTX-Video-gguf/resolve/main/ltx-video-2b-v0.9-Q8_0.gguf\"\n"
        "  {} \"https://huggingface.co/city96/LTX-Video-gguf/resolve/main/ltx-video-2b-v0.9-Q8_0.gguf\" ./models\n"
        "  {} \"https://huggingface.co/city96/LTX-Video-gguf/resolve/main/LTX-Video-VAE-BF16.safetensors\" -o ./models",
        prog_name,
        prog_name,
        prog_name,
        prog_name);
}

std::string format_bytes(double bytes) {
    constexpr std::string_view units[] = {"B", "KB", "MB", "GB", "TB"};
    int unit_idx = 0;
    while (bytes >= 1024.0 && unit_idx < 4) {
        bytes /= 1024.0;
        ++unit_idx;
    }
    if (unit_idx == 0) {
        return std::format("{:.0f} {}", bytes, units[unit_idx]);
    }
    return std::format("{:.2f} {}", bytes, units[unit_idx]);
}

std::string format_duration(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0.0) {
        return "--:--";
    }
    const auto total_sec = static_cast<long long>(seconds);
    const auto hrs = total_sec / 3600;
    const auto mins = (total_sec % 3600) / 60;
    const auto secs = total_sec % 60;
    if (hrs > 0) {
        return std::format("{:02d}:{:02d}:{:02d}", hrs, mins, secs);
    }
    return std::format("{:02d}:{:02d}", mins, secs);
}

void render_progress_bar(curl_off_t current, curl_off_t total, double speed_bps, bool finished = false) {
    constexpr int bar_width = 36;
    constexpr std::string_view green = "\033[1;32m";
    constexpr std::string_view dim   = "\033[90m";
    constexpr std::string_view reset = "\033[0m";

    double ratio = (total > 0)
                       ? std::clamp(static_cast<double>(current) / static_cast<double>(total), 0.0, 1.0)
                       : 0.0;
    int filled = static_cast<int>(std::round(ratio * bar_width));
    if (finished && total > 0) {
        filled = bar_width;
        ratio = 1.0;
    }

    std::string bar;
    bar.reserve(bar_width * 4 + 32);
    bar += green;
    for (int i = 0; i < filled; ++i) {
        bar += "█";
    }
    bar += reset;
    bar += dim;
    for (int i = filled; i < bar_width; ++i) {
        bar += "░";
    }
    bar += reset;

    const std::string downloaded_str = format_bytes(static_cast<double>(current));
    const std::string total_str = (total > 0) ? format_bytes(static_cast<double>(total)) : "unknown";
    const std::string speed_str = format_bytes(speed_bps) + "/s";
    const double remaining_bytes = (total > current) ? static_cast<double>(total - current) : 0.0;
    const std::string eta_str = (speed_bps > 1.0 && total > 0)
                                    ? format_duration(remaining_bytes / speed_bps)
                                    : "--:--";

    std::print("\r\033[K[{}] {:>6.2f}% | {}/{} | {} | ETA {}{}",
               bar,
               ratio * 100.0,
               downloaded_str,
               total_str,
               speed_str,
               eta_str,
               finished ? "\n" : "");
    std::fflush(stdout);
}

size_t write_callback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    const size_t total_bytes = size * nmemb;
    auto* state = static_cast<DownloadState*>(userdata);
    if (!state || state->fd < 0) {
        return 0;
    }

    size_t written_total = 0;
    while (written_total < total_bytes) {
        const ssize_t n = ::write(state->fd, ptr + written_total, total_bytes - written_total);
        if (n < 0) {
            if (errno == EINTR) continue;
            state->write_error = true;
            return 0;
        }
        written_total += static_cast<size_t>(n);
    }
    return written_total;
}

int progress_callback(void* clientp,
                      curl_off_t dltotal,
                      curl_off_t dlnow,
                      curl_off_t /*ultotal*/,
                      curl_off_t /*ulnow*/) {
    if (g_interrupted) {
        return 1; // Clean abort on Ctrl+C
    }

    auto* state = static_cast<DownloadState*>(clientp);
    const auto now = std::chrono::steady_clock::now();

    const bool is_done = (dltotal > 0 && dlnow >= dltotal);
    if (!is_done && (now - state->last_draw) < 100ms) {
        return 0;
    }
    state->last_draw = now;

    const curl_off_t total_bytes = (dltotal > 0) ? (state->resume_offset + dltotal) : 0;
    const curl_off_t current_bytes = state->resume_offset + dlnow;

    const double elapsed_sec = std::chrono::duration<double>(now - state->attempt_start).count();
    const double speed_bps = (elapsed_sec > 0.05) ? (static_cast<double>(dlnow) / elapsed_sec) : 0.0;

    render_progress_bar(current_bytes, total_bytes, speed_bps, false);
    return 0;
}

bool is_retryable_curl_code(CURLcode code) noexcept {
    switch (code) {
        case CURLE_COULDNT_RESOLVE_HOST:
        case CURLE_COULDNT_RESOLVE_PROXY:
        case CURLE_COULDNT_CONNECT:
        case CURLE_PARTIAL_FILE:
        case CURLE_OPERATION_TIMEDOUT:
        case CURLE_SEND_ERROR:
        case CURLE_RECV_ERROR:
        case CURLE_GOT_NOTHING:
        case CURLE_SSL_CONNECT_ERROR:
        case CURLE_HTTP2:
        case CURLE_HTTP2_STREAM:
            return true;
        default:
            return false;
    }
}

bool verify_gguf_header(const fs::path& filepath) {
    const int fd = ::open(filepath.c_str(), O_RDONLY);
    if (fd < 0) return false;
    char magic[4]{};
    const ssize_t n = ::read(fd, magic, 4);
    ::close(fd);
    return n == 4 &&
           magic[0] == 'G' && magic[1] == 'G' && magic[2] == 'U' && magic[3] == 'F';
}

} // namespace

int main(int argc, char* argv[]) {
    const CliArgs args = parse_cli(argc, argv);

    if (args.show_help) {
        print_usage(argv[0]);
        return 0;
    }
    if (!args.parse_ok) {
        std::println(stderr, "[Error] {}\n", args.error_msg);
        print_usage(argv[0]);
        return 1;
    }

    // Validate and create the target output directory
    std::error_code ec;
    if (fs::exists(args.output_dir, ec)) {
        if (!fs::is_directory(args.output_dir, ec)) {
            std::println(stderr, "[Error] Output path '{}' exists and is not a directory.",
                         args.output_dir.string());
            return 1;
        }
    } else {
        fs::create_directories(args.output_dir, ec);
        if (ec) {
            std::println(stderr, "[Error] Failed to create directory '{}': {}",
                         args.output_dir.string(), ec.message());
            return 1;
        }
    }

    std::signal(SIGINT, handle_sigint);
    curl_global_init(CURL_GLOBAL_DEFAULT);

    CURL* curl = curl_easy_init();
    if (!curl) {
        std::println(stderr, "[Error] Failed to initialize libcurl.");
        curl_global_cleanup();
        return 1;
    }

    struct curl_slist* headers = nullptr;
    if (!args.token.empty()) {
        const std::string auth_header = "Authorization: Bearer " + args.token;
        headers = curl_slist_append(headers, auth_header.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    }

    DownloadState state{};

    // Persistent libcurl settings (reused across reconnects for DNS/TLS session caching)
    curl_easy_setopt(curl, CURLOPT_URL, args.url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "hf-cpp23-downloader/2.1");
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 262144L); // 256 KB receive buffer
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 15L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &state);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_callback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &state);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);

    std::println("URL   : {}", args.url);
    std::println("Folder: {}", args.output_dir.string());
    std::println("File  : {}", args.output_file.string());

    int attempt = 0;
    int backoff_sec = 2;
    constexpr int max_backoff_sec = 30;
    bool completed = false;

    while (!g_interrupted && !completed) {
        ++attempt;

        const int fd = ::open(args.output_file.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd < 0) {
            std::println(stderr, "\n[Error] Cannot open '{}' for writing: {}",
                         args.output_file.string(), std::strerror(errno));
            break;
        }

        const off_t existing_off = ::lseek(fd, 0, SEEK_END);
        if (existing_off < 0) {
            std::println(stderr, "\n[Error] Failed to seek file '{}': {}",
                         args.output_file.string(), std::strerror(errno));
            ::close(fd);
            break;
        }

        const auto existing_size = static_cast<curl_off_t>(existing_off);
        const auto now = std::chrono::steady_clock::now();

        state.fd = fd;
        state.write_error = false;
        state.resume_offset = existing_size;
        state.attempt_start = now;
        state.last_draw = now - 1s;

        curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE, existing_size);

        const CURLcode res = curl_easy_perform(curl);

        ::fsync(fd);
        const off_t new_off = ::lseek(fd, 0, SEEK_END);
        ::close(fd);
        state.fd = -1;

        const curl_off_t new_size = (new_off >= 0) ? static_cast<curl_off_t>(new_off) : existing_size;

        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

        if (g_interrupted) {
            std::println("\n[Paused] Interrupted by user. Re-run to resume from {}.",
                         format_bytes(static_cast<double>(new_size)));
            break;
        }

        if (state.write_error) {
            std::println(stderr, "\n[Fatal Error] Disk write failed (check free space or permissions).");
            break;
        }

        if (new_size > existing_size) {
            backoff_sec = 2;
        }

        if (res == CURLE_OK) {
            render_progress_bar(new_size, new_size, 0.0, true);
            completed = true;
            break;
        }

        // HTTP 416 means local file is already >= remote file size
        if (http_code == 416) {
            render_progress_bar(new_size, new_size, 0.0, true);
            std::println("[Info] Remote server reports file is already completely downloaded.");
            completed = true;
            break;
        }

        if (is_retryable_curl_code(res) || http_code == 429 || (http_code >= 500 && http_code < 600)) {
            std::println("\n[Disconnected] {} (HTTP {}). Resuming from {} in {}s (attempt #{})...",
                         curl_easy_strerror(res),
                         http_code,
                         format_bytes(static_cast<double>(new_size)),
                         backoff_sec,
                         attempt + 1);

            for (int i = 0; i < backoff_sec * 10 && !g_interrupted; ++i) {
                std::this_thread::sleep_for(100ms);
            }
            backoff_sec = std::min(backoff_sec * 2, max_backoff_sec);
        } else {
            std::println(stderr, "\n[Fatal Error] {} (HTTP {}).", curl_easy_strerror(res), http_code);
            break;
        }
    }

    if (headers) {
        curl_slist_free_all(headers);
    }
    curl_easy_cleanup(curl);
    curl_global_cleanup();

    if (completed) {
        if (args.output_file.extension() == ".gguf") {
            if (verify_gguf_header(args.output_file)) {
                std::println("[Verified] Valid GGUF header confirmed.");
            } else {
                std::println(stderr, "[Warning] File downloaded, but GGUF magic header check failed.");
                return 1;
            }
        }
        return 0;
    }

    return 1;
}
