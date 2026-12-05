#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

// Minimal append-only file with explicit durability control. Uses raw file descriptors
// (not iostreams) so that write errors, partial writes and fsync results are observable.
class AppendFile {
public:
    AppendFile() = default;
    AppendFile(const AppendFile&) = delete;
    AppendFile& operator=(const AppendFile&) = delete;
    AppendFile(AppendFile&& other) noexcept;
    AppendFile& operator=(AppendFile&& other) noexcept;
    ~AppendFile();

    // Opens (creating if necessary) `path` for appending.
    static bool open(const std::string& path, AppendFile& out, std::string* error = nullptr);

    bool write_all(const void* data, size_t size);  // loops over partial writes / EINTR
    bool sync();                                    // fsync (F_FULLFSYNC on macOS)
    void close();
    bool is_open() const { return fd_ >= 0; }
    uint64_t size() const { return size_; }         // bytes in the file (initial + appended)

private:
    int fd_ = -1;
    uint64_t size_ = 0;
};

// Flushes directory metadata (new files / renames) to disk. Best effort; a no-op on Windows.
bool sync_directory(const std::string& dir);
