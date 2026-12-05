#include "fileio.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

AppendFile::AppendFile(AppendFile&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)), size_(std::exchange(other.size_, 0)) {}

AppendFile& AppendFile::operator=(AppendFile&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = std::exchange(other.fd_, -1);
        size_ = std::exchange(other.size_, 0);
    }
    return *this;
}

AppendFile::~AppendFile() { close(); }

bool AppendFile::open(const std::string& path, AppendFile& out, std::string* error) {
    out.close();
#ifdef _WIN32
    int fd = ::_open(path.c_str(), _O_WRONLY | _O_CREAT | _O_APPEND | _O_BINARY,
                     _S_IREAD | _S_IWRITE);
#else
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
#endif
    if (fd < 0) {
        if (error) *error = "open(" + path + "): " + std::strerror(errno);
        return false;
    }
#ifdef _WIN32
    const long long end = ::_lseeki64(fd, 0, SEEK_END);
#else
    const off_t end = ::lseek(fd, 0, SEEK_END);
#endif
    if (end < 0) {
        if (error) *error = "lseek(" + path + "): " + std::strerror(errno);
#ifdef _WIN32
        ::_close(fd);
#else
        ::close(fd);
#endif
        return false;
    }
    out.fd_ = fd;
    out.size_ = static_cast<uint64_t>(end);
    return true;
}

bool AppendFile::write_all(const void* data, size_t size) {
    if (fd_ < 0) return false;
    const char* p = static_cast<const char*>(data);
    size_t done = 0;
    while (done < size) {
#ifdef _WIN32
        const unsigned chunk = static_cast<unsigned>(std::min<size_t>(size - done, 1u << 30));
        const int n = ::_write(fd_, p + done, chunk);
#else
        const ssize_t n = ::write(fd_, p + done, size - done);
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        done += static_cast<size_t>(n);
        size_ += static_cast<uint64_t>(n);
    }
    return true;
}

bool AppendFile::sync() {
    if (fd_ < 0) return false;
#ifdef _WIN32
    return ::_commit(fd_) == 0;
#elif defined(__APPLE__)
    return ::fcntl(fd_, F_FULLFSYNC) == 0 || ::fsync(fd_) == 0;
#else
    return ::fsync(fd_) == 0;
#endif
}

void AppendFile::close() {
    if (fd_ >= 0) {
#ifdef _WIN32
        ::_close(fd_);
#else
        ::close(fd_);
#endif
        fd_ = -1;
    }
    size_ = 0;
}

bool sync_directory(const std::string& dir) {
#ifdef _WIN32
    (void)dir;
    return true;
#else
    int fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const bool ok = ::fsync(fd) == 0;
    ::close(fd);
    return ok;
#endif
}
