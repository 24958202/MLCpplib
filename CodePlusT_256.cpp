#include <algorithm>
#include <array>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <termios.h>
#include <unistd.h>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

namespace fs = std::filesystem;

// RAII wrapper to ensure sensitive strings are cleansed on all exit paths
struct SecretString {
    std::string value;

    ~SecretString() {
        if (!value.empty()) {
            OPENSSL_cleanse(value.data(), value.size());
        }
    }

    SecretString() = default;
    SecretString(const SecretString&) = delete;
    SecretString& operator=(const SecretString&) = delete;
    SecretString(SecretString&&) = default;
    SecretString& operator=(SecretString&&) = default;
};

namespace crypto {

constexpr std::size_t SALT_LEN   = 16;
constexpr std::size_t IV_LEN     = 12;
constexpr std::size_t TAG_LEN    = 16;
constexpr std::size_t KEY_LEN    = 32; // AES-256
constexpr int PBKDF2_ITERS       = 600'000;
constexpr std::size_t HEADER_LEN = SALT_LEN + IV_LEN + TAG_LEN;
constexpr std::size_t MAX_OPENSSL_CHUNK =
    static_cast<std::size_t>(std::numeric_limits<int>::max());

struct EvpCtxDeleter {
    void operator()(EVP_CIPHER_CTX* ctx) const noexcept {
        EVP_CIPHER_CTX_free(ctx);
    }
};
using EvpCtxPtr = std::unique_ptr<EVP_CIPHER_CTX, EvpCtxDeleter>;

std::expected<std::array<std::uint8_t, KEY_LEN>, std::string>
derive_key(std::string_view password, std::span<const std::uint8_t, SALT_LEN> salt) {
    if (password.size() > MAX_OPENSSL_CHUNK) {
        return std::unexpected("Password exceeds maximum supported length.");
    }

    std::array<std::uint8_t, KEY_LEN> key{};
    if (PKCS5_PBKDF2_HMAC(
            password.data(), static_cast<int>(password.size()),
            salt.data(), static_cast<int>(salt.size()),
            PBKDF2_ITERS, EVP_sha256(),
            static_cast<int>(key.size()), key.data()) != 1) {
        return std::unexpected("PBKDF2 key derivation failed.");
    }
    return key;
}

// Output format: [16B Salt][12B IV][16B GCM Tag][Ciphertext...]
std::expected<std::vector<std::uint8_t>, std::string>
encrypt_buffer(std::span<const std::uint8_t> plaintext, std::string_view password) {
    if (plaintext.size() > MAX_OPENSSL_CHUNK) {
        return std::unexpected("Input file exceeds 2 GiB OpenSSL single-shot limit.");
    }

    std::array<std::uint8_t, SALT_LEN> salt{};
    std::array<std::uint8_t, IV_LEN> iv{};

    if (RAND_bytes(salt.data(), static_cast<int>(salt.size())) != 1 ||
        RAND_bytes(iv.data(), static_cast<int>(iv.size())) != 1) {
        return std::unexpected("Failed to generate cryptographically secure random bytes.");
    }

    auto key_res = derive_key(password, salt);
    if (!key_res) return std::unexpected(key_res.error());
    auto key = *key_res;

    EvpCtxPtr ctx(EVP_CIPHER_CTX_new());
    if (!ctx) {
        OPENSSL_cleanse(key.data(), key.size());
        return std::unexpected("Failed to allocate EVP_CIPHER_CTX.");
    }

    if (EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(IV_LEN), nullptr) != 1 ||
        EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, key.data(), iv.data()) != 1) {
        OPENSSL_cleanse(key.data(), key.size());
        return std::unexpected("Failed to initialize AES-256-GCM encryption.");
    }

    std::vector<std::uint8_t> output(HEADER_LEN + plaintext.size());
    int len = 0;
    int total_len = 0;

    if (!plaintext.empty()) {
        if (EVP_EncryptUpdate(ctx.get(), output.data() + HEADER_LEN, &len,
                              plaintext.data(), static_cast<int>(plaintext.size())) != 1) {
            OPENSSL_cleanse(key.data(), key.size());
            return std::unexpected("AES-256-GCM encryption update failed.");
        }
        total_len += len;
    }

    if (EVP_EncryptFinal_ex(ctx.get(), output.data() + HEADER_LEN + total_len, &len) != 1) {
        OPENSSL_cleanse(key.data(), key.size());
        return std::unexpected("AES-256-GCM encryption finalization failed.");
    }
    total_len += len;
    output.resize(HEADER_LEN + static_cast<std::size_t>(total_len));

    std::array<std::uint8_t, TAG_LEN> tag{};
    if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, static_cast<int>(TAG_LEN), tag.data()) != 1) {
        OPENSSL_cleanse(key.data(), key.size());
        return std::unexpected("Failed to retrieve GCM authentication tag.");
    }

    OPENSSL_cleanse(key.data(), key.size());

    // Pack header: Salt | IV | Tag
    std::ranges::copy(salt, output.begin());
    std::ranges::copy(iv,   output.begin() + SALT_LEN);
    std::ranges::copy(tag,  output.begin() + SALT_LEN + IV_LEN);

    return output;
}

std::expected<std::vector<std::uint8_t>, std::string>
decrypt_buffer(std::span<const std::uint8_t> input, std::string_view password) {
    if (input.size() < HEADER_LEN) {
        return std::unexpected("File is too small or corrupted.");
    }

    auto salt       = input.subspan<0, SALT_LEN>();
    auto iv         = input.subspan<SALT_LEN, IV_LEN>();
    auto tag        = input.subspan<SALT_LEN + IV_LEN, TAG_LEN>();
    auto ciphertext = input.subspan(HEADER_LEN);

    if (ciphertext.size() > MAX_OPENSSL_CHUNK) {
        return std::unexpected("Ciphertext exceeds 2 GiB OpenSSL single-shot limit.");
    }

    auto key_res = derive_key(password, salt);
    if (!key_res) return std::unexpected(key_res.error());
    auto key = *key_res;

    EvpCtxPtr ctx(EVP_CIPHER_CTX_new());
    if (!ctx) {
        OPENSSL_cleanse(key.data(), key.size());
        return std::unexpected("Failed to allocate EVP_CIPHER_CTX.");
    }

    if (EVP_DecryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(IV_LEN), nullptr) != 1 ||
        EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr, key.data(), iv.data()) != 1) {
        OPENSSL_cleanse(key.data(), key.size());
        return std::unexpected("Failed to initialize AES-256-GCM decryption.");
    }

    std::vector<std::uint8_t> plaintext(ciphertext.size());
    int len = 0;
    int total_len = 0;

    if (!ciphertext.empty()) {
        if (EVP_DecryptUpdate(ctx.get(), plaintext.data(), &len,
                              ciphertext.data(), static_cast<int>(ciphertext.size())) != 1) {
            OPENSSL_cleanse(key.data(), key.size());
            return std::unexpected("AES-256-GCM decryption update failed.");
        }
        total_len += len;
    }

    // Set expected authentication tag before finalizing
    if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, static_cast<int>(TAG_LEN),
                            const_cast<std::uint8_t*>(tag.data())) != 1) {
        OPENSSL_cleanse(key.data(), key.size());
        return std::unexpected("Failed to set GCM authentication tag.");
    }

    if (EVP_DecryptFinal_ex(ctx.get(), plaintext.data() + total_len, &len) <= 0) {
        OPENSSL_cleanse(key.data(), key.size());
        return std::unexpected("Authentication failed: wrong password or corrupted file.");
    }

    OPENSSL_cleanse(key.data(), key.size());
    plaintext.resize(static_cast<std::size_t>(total_len + len));
    return plaintext;
}

} // namespace crypto

// --- File I/O Helpers ---

std::expected<std::vector<std::uint8_t>, std::string> read_binary_file(const fs::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        return std::unexpected("Failed to open file for reading: " + path.string());
    }

    const auto size = file.tellg();
    if (size < 0) {
        return std::unexpected("Failed to determine file size: " + path.string());
    }

    std::vector<std::uint8_t> buffer(static_cast<std::size_t>(size));
    file.seekg(0, std::ios::beg);
    if (size > 0 && !file.read(reinterpret_cast<char*>(buffer.data()), size)) {
        return std::unexpected("Failed to read file: " + path.string());
    }
    return buffer;
}

std::expected<void, std::string> write_binary_file(const fs::path& path, std::span<const std::uint8_t> data) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) {
        return std::unexpected("Failed to open file for writing: " + path.string());
    }
    if (!data.empty()) {
        file.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    }
    file.flush();
    file.close();
    if (!file) {
        return std::unexpected("Failed to flush/write file completely: " + path.string());
    }
    return {};
}

bool is_target_source_file(const fs::path& path) {
    const auto ext = path.extension().string();
    return ext == ".h" || ext == ".hpp" || ext == ".cpp";
}

// --- Folder Operations ---

void start_en_folder(const fs::path& folder_path, std::string_view password) {
    std::error_code ec;
    if (!fs::exists(folder_path, ec) || !fs::is_directory(folder_path, ec)) {
        std::println(stderr, "Error: Invalid folder path '{}'", folder_path.string());
        return;
    }

    fs::directory_iterator it(folder_path, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        std::println(stderr, "Error: Cannot read directory '{}': {}", folder_path.string(), ec.message());
        return;
    }

    std::size_t success_count = 0;
    for (const auto& entry : it) {
        if (!entry.is_regular_file(ec) || ec || !is_target_source_file(entry.path())) {
            ec.clear();
            continue;
        }

        fs::path out_path = entry.path();
        out_path += "_.bin";
        if (fs::exists(out_path, ec)) {
            std::println(stderr, "[Skip] Output already exists: {}", out_path.filename().string());
            continue;
        }

        auto data = read_binary_file(entry.path());
        if (!data) {
            std::println(stderr, "[Skip] {}", data.error());
            continue;
        }

        auto encrypted = crypto::encrypt_buffer(*data, password);
        if (!encrypted) {
            std::println(stderr, "[Error] {}: {}", entry.path().filename().string(), encrypted.error());
            continue;
        }

        if (auto res = write_binary_file(out_path, *encrypted); !res) {
            std::println(stderr, "[Error] {}", res.error());
            continue;
        }

        // Only remove the original file after the encrypted file is safely flushed and closed
        fs::remove(entry.path(), ec);
        if (ec) {
            std::println(stderr, "[Warning] Encrypted '{}' but failed to remove original: {}",
                         entry.path().filename().string(), ec.message());
            ec.clear();
        } else {
            std::println("Encrypted: {}", entry.path().filename().string());
        }
        ++success_count;
    }

    std::println("Done. Encrypted {} file(s) in '{}'.", success_count, folder_path.string());
}

void start_de_folder(const fs::path& folder_path, std::string_view password) {
    std::error_code ec;
    if (!fs::exists(folder_path, ec) || !fs::is_directory(folder_path, ec)) {
        std::println(stderr, "Error: Invalid folder path '{}'", folder_path.string());
        return;
    }

    fs::directory_iterator it(folder_path, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        std::println(stderr, "Error: Cannot read directory '{}': {}", folder_path.string(), ec.message());
        return;
    }

    constexpr std::string_view suffix = "_.bin";
    std::size_t success_count = 0;

    for (const auto& entry : it) {
        const std::string filename = entry.path().filename().string();
        if (!entry.is_regular_file(ec) || ec || !filename.ends_with(suffix)) {
            ec.clear();
            continue;
        }

        std::string orig_name = filename.substr(0, filename.size() - suffix.size());
        fs::path out_path = entry.path().parent_path() / orig_name;
        if (fs::exists(out_path, ec)) {
            std::println(stderr, "[Skip] Output already exists: {}", orig_name);
            continue;
        }

        auto data = read_binary_file(entry.path());
        if (!data) {
            std::println(stderr, "[Skip] {}", data.error());
            continue;
        }

        auto decrypted = crypto::decrypt_buffer(*data, password);
        if (!decrypted) {
            std::println(stderr, "[Error] {}: {}", filename, decrypted.error());
            continue;
        }

        if (auto res = write_binary_file(out_path, *decrypted); !res) {
            std::println(stderr, "[Error] {}", res.error());
            continue;
        }

        ++success_count;
        std::println("Decrypted: {} -> {}", filename, orig_name);
    }

    std::println("Done. Decrypted {} file(s) in '{}'.", success_count, folder_path.string());
}

// --- Secure Terminal Password Input (RAII) ---

class TermiosGuard {
public:
    TermiosGuard() {
        if (tcgetattr(STDIN_FILENO, &old_settings_) == 0) {
            active_ = true;
            termios new_settings = old_settings_;
            new_settings.c_lflag &= ~static_cast<tcflag_t>(ECHO);
            tcsetattr(STDIN_FILENO, TCSANOW, &new_settings);
        }
    }
    ~TermiosGuard() {
        if (active_) {
            tcsetattr(STDIN_FILENO, TCSANOW, &old_settings_);
        }
    }
    TermiosGuard(const TermiosGuard&) = delete;
    TermiosGuard& operator=(const TermiosGuard&) = delete;

private:
    termios old_settings_{};
    bool active_ = false;
};

std::optional<SecretString> read_password(std::string_view prompt) {
    SecretString secret;
    while (secret.value.empty()) {
        std::print("{}", prompt);
        std::fflush(stdout);

        TermiosGuard guard;
        if (!std::getline(std::cin, secret.value)) {
            std::println("");
            return std::nullopt; // Handle EOF cleanly without infinite loop
        }
        std::println("");
    }
    return secret;
}

int main(int argc, char** argv) {
    if (argc != 2) {
        std::println(stderr, "Usage: {} <folder_path>", argv[0]);
        return 1;
    }

    const fs::path folder_path = argv[1];
    std::println("Target folder: {}", folder_path.string());
    std::println("Select your option:");
    std::println("  1 - Encrypt");
    std::println("  0 - Decrypt");

    int choice = -1;
    if (!(std::cin >> choice) || (choice != 0 && choice != 1)) {
        std::println(stderr, "Invalid option. Please enter 0 or 1.");
        return 1;
    }
    std::cin.ignore(std::numeric_limits<std::streamsize>::max(), '\n');

    auto password = read_password("Enter password: ");
    if (!password) {
        std::println(stderr, "Aborted.");
        return 1;
    }

    if (choice == 1) {
        auto confirm = read_password("Confirm password: ");
        if (!confirm) {
            std::println(stderr, "Aborted.");
            return 1;
        }
        if (password->value != confirm->value) {
            std::println(stderr, "Error: Passwords do not match.");
            return 1;
        }

        std::println("Starting encryption...");
        start_en_folder(folder_path, password->value);
    } else {
        std::println("Starting decryption...");
        start_de_folder(folder_path, password->value);
    }

    return 0;
}
