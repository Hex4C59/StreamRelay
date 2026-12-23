#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace streamrelay::hls {

constexpr std::size_t kTsPacketSize = 188;
constexpr std::uint8_t kTsSyncByte = 0x47;

constexpr std::uint16_t kPidPat = 0x0000;
constexpr std::uint16_t kPidPmt = 0x1000;
constexpr std::uint16_t kPidVideo = 0x0100;
constexpr std::uint16_t kPidAudio = 0x0101;

constexpr std::uint8_t kStreamTypeH264 = 0x1B;
constexpr std::uint8_t kStreamTypeAac = 0x0F;

// Standard MPEG-2 CRC-32 (polynomial 0x04C11DB7, initial value 0xFFFFFFFF, MSB-first).
std::uint32_t mpeg2_crc32(const std::uint8_t* data, std::size_t size);

// Hand-written 188-byte MPEG-TS muxer for one H.264/AAC stream segment.
class TsMuxer {
public:
    void start_segment();
    void reset_counters();

    void write_pat_pmt();
    void write_video(const std::uint8_t* annexb_data, std::size_t size, std::int64_t pts_ms,
                     std::int64_t dts_ms, bool is_idr);
    void write_audio(const std::uint8_t* adts_data, std::size_t size, std::int64_t pts_ms);

    std::size_t current_size() const noexcept { return buffer_.size(); }
    bool empty() const noexcept { return buffer_.empty(); }
    const std::vector<std::uint8_t>& bytes() const noexcept { return buffer_; }
    std::vector<std::uint8_t> take_segment();

private:
    void write_psi_packet(std::uint16_t pid, std::uint8_t& cc, const std::uint8_t* section,
                          std::size_t section_len);
    void write_pes_packets(std::uint16_t pid, std::uint8_t& cc,
                           const std::vector<std::uint8_t>& pes, bool with_pcr,
                           std::uint64_t pcr_base_90k, bool random_access);

    std::vector<std::uint8_t> buffer_;
    std::uint8_t cc_pat_ = 0;
    std::uint8_t cc_pmt_ = 0;
    std::uint8_t cc_video_ = 0;
    std::uint8_t cc_audio_ = 0;
    bool psi_written_ = false;
};

}  // namespace streamrelay::hls
