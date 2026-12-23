// zp100_state_store.h - persistent SendSpin identity and pairing records on JFFS.
//
// sendspin-cpp keeps its static keypair, Pairing PSK and long-term pairing records in a
// SendspinPersistenceProvider, a byte store keyed by fixed names (persistence_keys.h:
// "keypair", "pairing_psk", "rec_<n>", "rec_order", "last_played", "output_delay"). Without
// one the player makes a new identity on every start and forgets every pairing.
//
// This store keeps one file per key in a directory (default /jffs/pp-settings/sendspin):
//   - owner-only (directory 0700, files 0600): the blobs are secrets;
//   - each write goes to "<key>.tmp", is fsync'd, then renamed over "<key>", and the directory
//     is fsync'd, so a power cut leaves the old or the new blob, never a torn one;
//   - a write of the bytes already stored is skipped, sparing the NAND.
// It has no sendspin-cpp dependency so it can be unit-tested on the host.

#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace zp100 {

class StateStore {
public:
    explicit StateStore(std::string dir) : dir_(std::move(dir)) {}

    const std::string& dir() const { return dir_; }

    // Keys come from the library's fixed set; refuse anything that could leave the directory.
    static bool key_ok(std::string_view key) {
        if (key.empty() || key.size() > 64) return false;
        for (char c : key) {
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
        }
        return true;
    }

    // Returns the stored length, or nullopt when absent, unreadable or longer than outsz.
    std::optional<size_t> read(std::string_view key, uint8_t* out, size_t outsz) const {
        std::vector<uint8_t> data;
        if (!load(key, &data) || data.size() > outsz) return std::nullopt;
        if (!data.empty()) std::memcpy(out, data.data(), data.size());
        return data.size();
    }

    bool write(std::string_view key, const uint8_t* data, size_t len) {
        if (!key_ok(key)) return false;
        std::vector<uint8_t> cur;
        if (load(key, &cur) && cur.size() == len &&
            (len == 0 || std::memcmp(cur.data(), data, len) == 0)) {
            return true;  // unchanged: no flash write
        }
        if (!ensure_dir()) return false;
        const std::string path = path_for(key);
        const std::string tmp = path + ".tmp";
        int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        (void)::fchmod(fd, 0600);
        size_t off = 0;
        while (off < len) {
            ssize_t n = ::write(fd, data + off, len - off);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                ::close(fd);
                ::unlink(tmp.c_str());
                return false;
            }
            off += static_cast<size_t>(n);
        }
        if (::fsync(fd) != 0 || ::close(fd) != 0) {
            ::unlink(tmp.c_str());
            return false;
        }
        if (::rename(tmp.c_str(), path.c_str()) != 0) {
            ::unlink(tmp.c_str());
            return false;
        }
        sync_dir();
        return true;
    }

private:
    std::string path_for(std::string_view key) const { return dir_ + "/" + std::string(key); }

    bool load(std::string_view key, std::vector<uint8_t>* out) const {
        if (!key_ok(key)) return false;
        int fd = ::open(path_for(key).c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        out->clear();
        uint8_t buf[256];
        for (;;) {
            ssize_t n = ::read(fd, buf, sizeof buf);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) {
                ::close(fd);
                return false;
            }
            if (n == 0) break;
            out->insert(out->end(), buf, buf + n);
            if (out->size() > 4096) {  // no library blob is this large
                ::close(fd);
                return false;
            }
        }
        ::close(fd);
        return true;
    }

    bool ensure_dir() const {
        struct stat st;
        if (::stat(dir_.c_str(), &st) == 0) return S_ISDIR(st.st_mode);
        if (::mkdir(dir_.c_str(), 0700) != 0 && errno != EEXIST) return false;
        (void)::chmod(dir_.c_str(), 0700);
        return true;
    }

    void sync_dir() const {
        int fd = ::open(dir_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) return;
        (void)::fsync(fd);
        ::close(fd);
    }

    std::string dir_;
};

}  // namespace zp100
