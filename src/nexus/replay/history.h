#pragma once

#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(HFT_HISTORY_ZLIB)
#include <zlib.h>
#endif

#include "nexus/core/platform.h"

namespace nexus::replay {

// BinaryFILE stores a big-endian length followed by one ITCH message.
// The two-byte length excludes the prefix itself.
class HistoryReader {
    static constexpr std::size_t block_bytes = 1U << 20;
    std::vector<char> buffer_;
    std::ifstream file_;
#if defined(HFT_HISTORY_ZLIB)
    std::unique_ptr<gzFile_s, decltype(&gzclose)> gzip_{nullptr, gzclose};
#endif

    std::size_t read(char* dst, std::size_t bytes) {
#if defined(HFT_HISTORY_ZLIB)
        if (gzip_) {
            const int n = gzread(gzip_.get(), dst, static_cast<unsigned>(bytes));
            if (n > 0) return static_cast<std::size_t>(n);
            int error{};
            const char* message = gzerror(gzip_.get(), &error);
            if (n < 0 || (error != Z_OK && error != Z_STREAM_END))
                throw std::runtime_error(std::string("Cannot decompress history: ") +
                                         (message ? message : "unknown error"));
            return 0;
        }
#endif
        file_.read(dst, static_cast<std::streamsize>(bytes));
        if (file_.bad() || (file_.fail() && !file_.eof())) throw std::runtime_error("History read failed");
        return static_cast<std::size_t>(file_.gcount());
    }

public:
    explicit HistoryReader(const std::string& path)
        : buffer_(block_bytes), file_(path, std::ios::binary) {
        if (!file_) throw std::runtime_error("Cannot open history file");
        char prefix[2];
        if (!file_.read(prefix, sizeof(prefix))) throw std::runtime_error("Missing BinaryFILE length");
        if (hft::load_be<std::uint16_t>(prefix) == 0x1f8b) {
            file_.close();
#if defined(HFT_HISTORY_ZLIB)
            gzip_.reset(gzopen(path.c_str(), "rb"));
            if (!gzip_ || gzbuffer(gzip_.get(), 128 * 1024) != 0)
                throw std::runtime_error("Cannot open gzip history");
#else
            throw std::runtime_error("Gzip history requires a build with zlib");
#endif
        } else {
            file_.seekg(0);
            if (!file_) throw std::runtime_error("History input must be seekable");
        }
    }

    // A message view expires when its callback returns. At most one partial
    // record crosses a block boundary, regardless of the size of the archive.
    template<class Handler>
    std::uint64_t scan(std::uint64_t limit, Handler&& handle) {
        std::uint64_t count = 0;
        std::size_t carry = 0;
        for (;;) {
            const auto n = read(buffer_.data() + carry, buffer_.size() - carry);
            if (!n) {
                if (carry) throw std::runtime_error("Truncated BinaryFILE record " + std::to_string(count + 1));
                if (!count) throw std::runtime_error("Empty history file");
                return count;
            }
            const char* p = buffer_.data();
            const char* const end = p + carry + n;
            while (end - p >= 2) {
                const auto length = hft::load_be<std::uint16_t>(p);
                if (length < 11) throw std::runtime_error("Short ITCH record " + std::to_string(count + 1));
                if (end - p < length + 2) break;
                handle(p + 2, length, ++count);
                if (count == limit) return count;
                p += length + 2;
            }
            carry = static_cast<std::size_t>(end - p);
            if (carry) std::memmove(buffer_.data(), p, carry);
        }
    }
};

}  // namespace nexus::replay
