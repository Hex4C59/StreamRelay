#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <vector>

namespace streamrelay {

// Only [begin_, end_) is pending. Storage grows on demand and is reused.
class Buffer {
public:
    explicit Buffer(std::size_t limit) : limit_(limit) {}
    std::size_t size() const { return end_ - begin_; }
    const char* data() const { return bytes_.data() + begin_; }

    char* reserve_tail(std::size_t count) {
        if (count > limit_ - size()) {
            return nullptr;
        }
        if (end_ + count > bytes_.size()) {
            if (begin_) {
                std::memmove(bytes_.data(), data(), size());
                end_ -= begin_;
                begin_ = 0;
            }
            if (end_ + count > bytes_.size()) {
                bytes_.resize(std::min(limit_, std::max(bytes_.size() * 2, end_ + count)));
            }
        }
        return bytes_.data() + end_;
    }
    void commit(std::size_t count) { end_ += count; }

    void consume(std::size_t count) {
        begin_ += count;
        if (begin_ == end_) {
            begin_ = end_ = 0;
        }
    }

private:
    std::size_t limit_;
    std::vector<char> bytes_;
    std::size_t begin_ = 0;
    std::size_t end_ = 0;
};

}  // namespace streamrelay
