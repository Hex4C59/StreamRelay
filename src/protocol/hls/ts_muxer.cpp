#include "protocol/hls/ts_muxer.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace streamrelay::hls {
namespace {

constexpr std::uint64_t kPtsMask33 = 0x1FFFFFFFFULL;

std::uint64_t ms_to_90khz(std::int64_t ms) {
    // Wrap negative or large timestamps cleanly into 33-bit 90 kHz clock domain.
    const std::uint64_t u = static_cast<std::uint64_t>(ms);
    return (u * 90ULL) & kPtsMask33;
}

void write_pes_timestamp(std::uint8_t prefix_nibble, std::uint64_t ts90k,
                         std::vector<std::uint8_t>& out) {
    const std::uint64_t t = ts90k & kPtsMask33;
    out.push_back(static_cast<std::uint8_t>(((prefix_nibble & 0x0Fu) << 4) |
                                            (((t >> 30) & 0x07u) << 1) | 0x01u));
    out.push_back(static_cast<std::uint8_t>((t >> 22) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((((t >> 15) & 0x7Fu) << 1) | 0x01u));
    out.push_back(static_cast<std::uint8_t>((t >> 7) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(((t & 0x7Fu) << 1) | 0x01u));
}

void write_pcr_6bytes(std::uint64_t pcr_base_90k, std::uint8_t* dst) {
    const std::uint64_t base = pcr_base_90k & kPtsMask33;
    const std::uint16_t ext = 0;
    dst[0] = static_cast<std::uint8_t>((base >> 25) & 0xFFu);
    dst[1] = static_cast<std::uint8_t>((base >> 17) & 0xFFu);
    dst[2] = static_cast<std::uint8_t>((base >> 9) & 0xFFu);
    dst[3] = static_cast<std::uint8_t>((base >> 1) & 0xFFu);
    dst[4] = static_cast<std::uint8_t>(((base & 0x01u) << 7) | 0x7Eu | ((ext >> 8) & 0x01u));
    dst[5] = static_cast<std::uint8_t>(ext & 0xFFu);
}

void append_be32(std::uint32_t v, std::vector<std::uint8_t>& out) {
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

}  // namespace

std::uint32_t mpeg2_crc32(const std::uint8_t* data, std::size_t size) {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < size; ++i) {
        crc ^= static_cast<std::uint32_t>(data[i]) << 24;
        for (int bit = 0; bit < 8; ++bit) {
            if ((crc & 0x80000000u) != 0u) {
                crc = (crc << 1) ^ 0x04C11DB7u;
            } else {
                crc <<= 1;
            }
        }
    }
    return crc;
}

void TsMuxer::start_segment() {
    buffer_.clear();
    psi_written_ = false;
}

void TsMuxer::reset_counters() {
    cc_pat_ = 0;
    cc_pmt_ = 0;
    cc_video_ = 0;
    cc_audio_ = 0;
}

void TsMuxer::write_psi_packet(std::uint16_t pid, std::uint8_t& cc, const std::uint8_t* section,
                               std::size_t section_len) {
    std::array<std::uint8_t, kTsPacketSize> pkt{};
    pkt.fill(0xFFu);

    pkt[0] = kTsSyncByte;
    pkt[1] = static_cast<std::uint8_t>(0x40u | ((pid >> 8) & 0x1Fu));  // PUSI=1
    pkt[2] = static_cast<std::uint8_t>(pid & 0xFFu);
    pkt[3] = static_cast<std::uint8_t>(0x10u | (cc & 0x0Fu));          // payload only
    cc = static_cast<std::uint8_t>((cc + 1u) & 0x0Fu);

    pkt[4] = 0x00u;  // pointer_field
    std::memcpy(pkt.data() + 5, section, section_len);

    buffer_.insert(buffer_.end(), pkt.begin(), pkt.end());
}

void TsMuxer::write_pat_pmt() {
    // PAT section: table_id(0x00) + section_length(13) + tsid(1) + ver(0)/cur(1) + sec(0/0)
    //              + program 1 -> PMT PID 0x1000 + CRC32(4)
    std::vector<std::uint8_t> pat;
    pat.reserve(16);
    pat.push_back(0x00u);  // table_id = PAT
    pat.push_back(0xB0u);  // section_syntax_indicator=1, '0', reserved='11', section_length high=0
    pat.push_back(0x0Du);  // section_length = 13 (5 header + 4 program + 4 CRC)
    pat.push_back(0x00u);
    pat.push_back(0x01u);  // transport_stream_id = 1
    pat.push_back(0xC1u);  // reserved=11, version=0, current_next=1
    pat.push_back(0x00u);  // section_number = 0
    pat.push_back(0x00u);  // last_section_number = 0
    pat.push_back(0x00u);
    pat.push_back(0x01u);  // program_number = 1
    pat.push_back(static_cast<std::uint8_t>(0xE0u | ((kPidPmt >> 8) & 0x1Fu)));
    pat.push_back(static_cast<std::uint8_t>(kPidPmt & 0xFFu));
    append_be32(mpeg2_crc32(pat.data(), pat.size()), pat);
    write_psi_packet(kPidPat, cc_pat_, pat.data(), pat.size());

    // PMT section: table_id(0x02) + section_length(23) + program(1) + PCR_PID(0x0100)
    //              + H.264(0x1B, PID 0x0100) + AAC(0x0F, PID 0x0101) + CRC32(4)
    std::vector<std::uint8_t> pmt;
    pmt.reserve(26);
    pmt.push_back(0x02u);  // table_id = PMT
    pmt.push_back(0xB0u);
    pmt.push_back(0x17u);  // section_length = 23 (9 header + 5 video + 5 audio + 4 CRC)
    pmt.push_back(0x00u);
    pmt.push_back(0x01u);  // program_number = 1
    pmt.push_back(0xC1u);  // reserved=11, version=0, current_next=1
    pmt.push_back(0x00u);  // section_number = 0
    pmt.push_back(0x00u);  // last_section_number = 0
    pmt.push_back(static_cast<std::uint8_t>(0xE0u | ((kPidVideo >> 8) & 0x1Fu)));  // PCR_PID
    pmt.push_back(static_cast<std::uint8_t>(kPidVideo & 0xFFu));
    pmt.push_back(0xF0u);
    pmt.push_back(0x00u);  // program_info_length = 0

    // Video ES entry: H.264
    pmt.push_back(kStreamTypeH264);
    pmt.push_back(static_cast<std::uint8_t>(0xE0u | ((kPidVideo >> 8) & 0x1Fu)));
    pmt.push_back(static_cast<std::uint8_t>(kPidVideo & 0xFFu));
    pmt.push_back(0xF0u);
    pmt.push_back(0x00u);

    // Audio ES entry: AAC (ADTS)
    pmt.push_back(kStreamTypeAac);
    pmt.push_back(static_cast<std::uint8_t>(0xE0u | ((kPidAudio >> 8) & 0x1Fu)));
    pmt.push_back(static_cast<std::uint8_t>(kPidAudio & 0xFFu));
    pmt.push_back(0xF0u);
    pmt.push_back(0x00u);

    append_be32(mpeg2_crc32(pmt.data(), pmt.size()), pmt);
    write_psi_packet(kPidPmt, cc_pmt_, pmt.data(), pmt.size());

    psi_written_ = true;
}

void TsMuxer::write_pes_packets(std::uint16_t pid, std::uint8_t& cc,
                                const std::vector<std::uint8_t>& pes, bool with_pcr,
                                std::uint64_t pcr_base_90k, bool random_access) {
    std::size_t pos = 0;
    bool first = true;
    while (pos < pes.size()) {
        std::array<std::uint8_t, kTsPacketSize> pkt{};
        const std::size_t remaining = pes.size() - pos;
        const bool need_pcr = first && with_pcr;

        // Minimum adaptation field bytes if PCR is required: 1 (length) + 1 (flags) + 6 (PCR) = 8.
        const std::size_t min_af_total = need_pcr ? 8u : 0u;
        const std::size_t max_payload = 184u - min_af_total;
        const bool need_stuffing = remaining < max_payload;
        const bool has_af = need_pcr || need_stuffing;

        pkt[0] = kTsSyncByte;
        pkt[1] = static_cast<std::uint8_t>((first ? 0x40u : 0x00u) | ((pid >> 8) & 0x1Fu));
        pkt[2] = static_cast<std::uint8_t>(pid & 0xFFu);
        pkt[3] = static_cast<std::uint8_t>((has_af ? 0x30u : 0x10u) | (cc & 0x0Fu));
        cc = static_cast<std::uint8_t>((cc + 1u) & 0x0Fu);

        std::size_t offset = 4;
        if (has_af) {
            const std::size_t payload_len = std::min(remaining, max_payload);
            const std::size_t af_total = 184u - payload_len;
            const std::size_t af_len = af_total - 1u;  // excluding the 1-byte length field itself
            pkt[offset++] = static_cast<std::uint8_t>(af_len);
            if (af_len > 0) {
                std::uint8_t flags = 0x00u;
                if (first && random_access) {
                    flags |= 0x40u;  // random_access_indicator
                }
                if (need_pcr) {
                    flags |= 0x10u;  // PCR_flag
                }
                pkt[offset++] = flags;
                if (need_pcr) {
                    write_pcr_6bytes(pcr_base_90k, pkt.data() + offset);
                    offset += 6;
                }
                const std::size_t af_end = 4u + af_total;
                while (offset < af_end) {
                    pkt[offset++] = 0xFFu;
                }
            }
            std::memcpy(pkt.data() + offset, pes.data() + pos, payload_len);
            pos += payload_len;
        } else {
            std::memcpy(pkt.data() + offset, pes.data() + pos, 184u);
            pos += 184u;
        }

        buffer_.insert(buffer_.end(), pkt.begin(), pkt.end());
        first = false;
    }
}

void TsMuxer::write_video(const std::uint8_t* annexb_data, std::size_t size, std::int64_t pts_ms,
                          std::int64_t dts_ms, bool is_idr) {
    if (annexb_data == nullptr || size == 0) {
        return;
    }
    if (!psi_written_) {
        write_pat_pmt();
    }

    const std::uint64_t pts_90k = ms_to_90khz(pts_ms);
    const std::uint64_t dts_90k = ms_to_90khz(dts_ms);

    std::vector<std::uint8_t> pes;
    pes.reserve(19u + size);
    pes.push_back(0x00u);
    pes.push_back(0x00u);
    pes.push_back(0x01u);
    pes.push_back(0xE0u);  // video stream_id
    pes.push_back(0x00u);
    pes.push_back(0x00u);  // PES_packet_length = 0 (unbounded, legal for video in TS)
    pes.push_back(0x80u);  // '10' marker
    pes.push_back(0xC0u);  // PTS_DTS_flags = 11 (both PTS and DTS)
    pes.push_back(0x0Au);  // PES_header_data_length = 10
    write_pes_timestamp(0x03u, pts_90k, pes);
    write_pes_timestamp(0x01u, dts_90k, pes);
    pes.insert(pes.end(), annexb_data, annexb_data + size);

    write_pes_packets(kPidVideo, cc_video_, pes, /*with_pcr=*/is_idr, dts_90k,
                      /*random_access=*/is_idr);
}

void TsMuxer::write_audio(const std::uint8_t* adts_data, std::size_t size, std::int64_t pts_ms) {
    if (adts_data == nullptr || size == 0) {
        return;
    }
    if (!psi_written_) {
        write_pat_pmt();
    }

    const std::uint64_t pts_90k = ms_to_90khz(pts_ms);
    const std::size_t pes_len = 3u + 5u + size;
    const std::uint16_t pes_len_field =
        pes_len <= 0xFFFFu ? static_cast<std::uint16_t>(pes_len) : 0u;

    std::vector<std::uint8_t> pes;
    pes.reserve(14u + size);
    pes.push_back(0x00u);
    pes.push_back(0x00u);
    pes.push_back(0x01u);
    pes.push_back(0xC0u);  // audio stream_id
    pes.push_back(static_cast<std::uint8_t>((pes_len_field >> 8) & 0xFFu));
    pes.push_back(static_cast<std::uint8_t>(pes_len_field & 0xFFu));
    pes.push_back(0x80u);  // '10' marker
    pes.push_back(0x80u);  // PTS_DTS_flags = 10 (PTS only)
    pes.push_back(0x05u);  // PES_header_data_length = 5
    write_pes_timestamp(0x02u, pts_90k, pes);
    pes.insert(pes.end(), adts_data, adts_data + size);

    write_pes_packets(kPidAudio, cc_audio_, pes, /*with_pcr=*/false, 0, /*random_access=*/false);
}

std::vector<std::uint8_t> TsMuxer::take_segment() {
    std::vector<std::uint8_t> out;
    out.swap(buffer_);
    psi_written_ = false;
    return out;
}

}  // namespace streamrelay::hls
