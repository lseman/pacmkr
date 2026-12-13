#include "pacmkr/core/checksum.h"
#include "pacmkr/core/error.h"
#include "pacmkr/core/process.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <memory>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
#include <openssl/evp.h>
#endif

namespace pacmkr::checksum {
namespace {
namespace fs = std::filesystem;

process::FileDescriptor open_regular(const fs::path& path) {
    if (path.native().find('\0') != std::string::npos)
        throw package_error("invalid hash input path");
    process::FileDescriptor input{open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)};
    struct stat status{};
    if (input.get() < 0 || fstat(input.get(), &status) != 0 || !S_ISREG(status.st_mode))
        throw package_error("cannot open regular hash input: " + path.string());
    return input;
}

#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
class Sha256 {
public:
    Sha256() : context_(EVP_MD_CTX_new(), EVP_MD_CTX_free) {
        if (!context_ || EVP_DigestInit_ex(context_.get(), EVP_sha256(), nullptr) != 1)
            throw package_error("cannot initialize SHA-256");
    }
    void update(const void* data, std::size_t size) {
        if (EVP_DigestUpdate(context_.get(), data, size) != 1)
            throw package_error("cannot update SHA-256");
    }
    std::string finish() {
        std::array<unsigned char, EVP_MAX_MD_SIZE> digest;
        unsigned size{};
        if (EVP_DigestFinal_ex(context_.get(), digest.data(), &size) != 1 || size != 32)
            throw package_error("cannot finish SHA-256");
        constexpr char hex[] = "0123456789abcdef";
        std::string result(64, '0');
        for (unsigned index = 0; index < size; ++index) {
            result[2 * index] = hex[digest[index] >> 4];
            result[2 * index + 1] = hex[digest[index] & 15];
        }
        return result;
    }
private:
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context_;
};

std::string hash_file(const fs::path& path) {
    auto input = open_regular(path);
    Sha256 digest;
    std::array<char, 64 * 1024> buffer;
    for (;;) {
        const auto count = process::read_retry(input.get(), buffer.data(), buffer.size());
        if (count < 0) throw package_error("cannot read hash input: " + path.string());
        if (count == 0) break;
        digest.update(buffer.data(), static_cast<std::size_t>(count));
    }
    return digest.finish();
}

std::string hash_text(const std::string& text) {
    Sha256 digest;
    digest.update(text.data(), text.size());
    return digest.finish();
}
#else
std::string hash(int input) {
    process::FileDescriptor stable_input;
    int copy;
    do { copy = fcntl(input, F_DUPFD_CLOEXEC, STDERR_FILENO + 1); } while (copy < 0 && errno == EINTR);
    if (copy < 0) throw package_error("cannot preserve hash input");
    stable_input = process::FileDescriptor{copy};
    int descriptors[2];
    if (process::pipe_cloexec(descriptors) != 0) throw package_error("cannot create hash pipe");
    process::FileDescriptor reader{descriptors[0]}, writer{descriptors[1]};
    const auto pid = fork();
    if (pid < 0) throw package_error("cannot start archive hash");
    if (pid == 0) {
        reader.reset();
        if (dup2(writer.get(), STDOUT_FILENO) < 0 || dup2(stable_input.get(), STDIN_FILENO) < 0) _exit(127);
        writer.reset();
        stable_input.reset();
        execlp("sha256sum", "sha256sum", "--binary", static_cast<char*>(nullptr));
        _exit(127);
    }
    process::Child child{pid};
    writer.reset();
    std::string output;
    std::array<char, 4096> buffer;
    for (;;) {
        const auto count = read(reader.get(), buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) { reader.reset(); throw package_error("cannot read archive hash"); }
        if (count == 0) break;
        if (output.size() + static_cast<std::size_t>(count) > 1024 * 1024) {
            reader.reset();
            throw package_error("invalid archive hash output");
        }
        output.append(buffer.data(), static_cast<std::size_t>(count));
    }
    const std::string suffix{" *-\n"};
    if (child.wait().value_or(1) != 0 || output.size() != 64 + suffix.size() ||
        output.compare(64, suffix.size(), suffix) != 0 ||
        !std::all_of(output.begin(), output.begin() + 64, [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        })) throw package_error("cannot hash build input");
    return output.substr(0, 64);
}

std::string hash_text(const std::string& text) {
    struct Close { void operator()(FILE* file) const { std::fclose(file); } };
    const std::unique_ptr<FILE, Close> file(std::tmpfile());
    if (!file || fcntl(fileno(file.get()), F_SETFD, FD_CLOEXEC) < 0 ||
        std::fwrite(text.data(), 1, text.size(), file.get()) != text.size() ||
        std::fflush(file.get()) != 0 || lseek(fileno(file.get()), 0, SEEK_SET) < 0)
        throw package_error("cannot prepare cache fingerprint");
    return hash(fileno(file.get()));
}

std::string hash_file(const fs::path& path) {
    auto input = open_regular(path);
    return hash(input.get());
}

#endif

} // namespace

std::string sha256_file(const std::filesystem::path& path) { return hash_file(path); }
std::string sha256_text(const std::string& text) { return hash_text(text); }
}
