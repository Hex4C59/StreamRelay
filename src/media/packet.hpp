#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <vector>

namespace streamrelay::media {

// Read-only compatible payload container backed either by a PayloadPool block (non-owning view
// whose lifetime is managed by PayloadPtr's custom deleter) or by an owned std::vector<uint8_t>.
class PayloadBuffer {
public:
    using value_type = std::uint8_t;

    PayloadBuffer() = default;

    explicit PayloadBuffer(std::size_t count, std::uint8_t value = 0)
        : owned_(count, value), data_(owned_.data()), size_(owned_.size()) {}

    PayloadBuffer(std::initializer_list<std::uint8_t> init)
        : owned_(init), data_(owned_.data()), size_(owned_.size()) {}

    PayloadBuffer(const std::uint8_t* first, const std::uint8_t* last)
        : owned_(first, last), data_(owned_.data()), size_(owned_.size()) {}

    PayloadBuffer(std::vector<std::uint8_t> bytes)
        : owned_(std::move(bytes)), data_(owned_.data()), size_(owned_.size()) {}

    PayloadBuffer(const PayloadBuffer& other)
        : owned_(other.data_, other.data_ + other.size_),
          data_(owned_.data()),
          size_(owned_.size()) {}

    PayloadBuffer& operator=(const PayloadBuffer& other) {
        if (this != &other) {
            owned_.assign(other.data_, other.data_ + other.size_);
            data_ = owned_.data();
            size_ = owned_.size();
        }
        return *this;
    }

    PayloadBuffer(PayloadBuffer&& other) noexcept
        : owned_(std::move(other.owned_)),
          data_(owned_.empty() ? other.data_ : owned_.data()),
          size_(other.size_) {
        other.data_ = nullptr;
        other.size_ = 0;
    }

    PayloadBuffer& operator=(PayloadBuffer&& other) noexcept {
        if (this != &other) {
            owned_ = std::move(other.owned_);
            data_ = owned_.empty() ? other.data_ : owned_.data();
            size_ = other.size_;
            other.data_ = nullptr;
            other.size_ = 0;
        }
        return *this;
    }

    // Creates a non-owning view over a pool-managed memory block.
    static PayloadBuffer from_pool(std::uint8_t* ptr, std::size_t size) {
        PayloadBuffer buf;
        buf.data_ = ptr;
        buf.size_ = size;
        return buf;
    }

    const std::uint8_t* data() const noexcept { return data_; }
    std::uint8_t* data() noexcept { return data_; }
    std::size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }

    const std::uint8_t& operator[](std::size_t index) const noexcept { return data_[index]; }
    std::uint8_t& operator[](std::size_t index) noexcept { return data_[index]; }

    const std::uint8_t* begin() const noexcept { return data_; }
    const std::uint8_t* end() const noexcept { return data_ + size_; }
    std::uint8_t* begin() noexcept { return data_; }
    std::uint8_t* end() noexcept { return data_ + size_; }

    void push_back(std::uint8_t byte) {
        ensure_owned();
        owned_.push_back(byte);
        data_ = owned_.data();
        size_ = owned_.size();
    }

    void resize(std::size_t new_size, std::uint8_t value = 0) {
        ensure_owned();
        owned_.resize(new_size, value);
        data_ = owned_.data();
        size_ = owned_.size();
    }

    void assign(const std::uint8_t* first, const std::uint8_t* last) {
        owned_.assign(first, last);
        data_ = owned_.data();
        size_ = owned_.size();
    }

    template <class InputIt>
    void insert(const std::uint8_t* pos, InputIt first, InputIt last) {
        const std::size_t offset = (data_ != nullptr && pos >= data_ && pos <= data_ + size_)
                                       ? static_cast<std::size_t>(pos - data_)
                                       : size_;
        ensure_owned();
        owned_.insert(owned_.begin() + static_cast<std::ptrdiff_t>(offset), first, last);
        data_ = owned_.data();
        size_ = owned_.size();
    }

    bool operator==(const PayloadBuffer& other) const noexcept {
        if (size_ != other.size_) {
            return false;
        }
        if (size_ == 0) {
            return true;
        }
        return std::memcmp(data_, other.data_, size_) == 0;
    }

    bool operator!=(const PayloadBuffer& other) const noexcept { return !(*this == other); }

private:
    void ensure_owned() {
        if (owned_.empty() && size_ > 0 && data_ != nullptr) {
            owned_.assign(data_, data_ + size_);
            data_ = owned_.data();
        }
    }

    std::vector<std::uint8_t> owned_;
    std::uint8_t* data_ = nullptr;
    std::size_t size_ = 0;
};

using PayloadPtr = std::shared_ptr<const PayloadBuffer>;

enum class Track : std::uint8_t {
    kVideo = 0,
    kAudio = 1,
    kData = 2,
};

enum class Codec : std::uint8_t {
    kUnknown = 0,
    kH264 = 1,
    kAac = 2,
    kMetadata = 3,
};

enum class PacketKind : std::uint8_t {
    kSequenceHeader = 0,
    kMediaFrame = 1,
    kMetadata = 2,
};

struct VideoConfig {
    std::uint8_t nalu_length_size = 4;
    std::vector<std::vector<std::uint8_t>> sps;
    std::vector<std::vector<std::uint8_t>> pps;
    PayloadPtr raw;
};

struct AudioConfig {
    std::uint8_t audio_object_type = 0;
    std::uint8_t sampling_frequency_index = 0;
    std::uint32_t sample_rate = 0;
    std::uint8_t channels = 0;
    PayloadPtr raw;
};

struct MediaPacket {
    Track track = Track::kVideo;
    Codec codec = Codec::kUnknown;
    PacketKind kind = PacketKind::kMediaFrame;
    bool is_idr = false;
    std::uint64_t stream_generation = 0;
    std::uint64_t sequence = 0;
    std::int64_t dts_ms = 0;
    std::int64_t pts_ms = 0;
    std::int32_t cts_ms = 0;
    PayloadPtr payload;

    std::size_t size() const { return payload ? payload->size() : 0; }
};

inline bool payloads_equal(const PayloadPtr& lhs, const PayloadPtr& rhs) {
    if (lhs == rhs) {
        return true;
    }
    if (!lhs || !rhs) {
        return false;
    }
    return *lhs == *rhs;
}

}  // namespace streamrelay::media
