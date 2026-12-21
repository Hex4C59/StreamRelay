#include "amf0.hpp"

#include <cstring>

namespace streamrelay::rtmp {

namespace {

constexpr std::uint8_t kMarkerNumber = 0x00;
constexpr std::uint8_t kMarkerBoolean = 0x01;
constexpr std::uint8_t kMarkerString = 0x02;
constexpr std::uint8_t kMarkerObject = 0x03;
constexpr std::uint8_t kMarkerNull = 0x05;
constexpr std::uint8_t kMarkerUndefined = 0x06;
constexpr std::uint8_t kMarkerEcmaArray = 0x08;
constexpr std::uint8_t kMarkerObjectEnd = 0x09;

void write_be16(std::string& out, std::uint16_t value) {
    out.push_back(static_cast<char>((value >> 8) & 0xFF));
    out.push_back(static_cast<char>(value & 0xFF));
}

void write_be32(std::string& out, std::uint32_t value) {
    out.push_back(static_cast<char>((value >> 24) & 0xFF));
    out.push_back(static_cast<char>((value >> 16) & 0xFF));
    out.push_back(static_cast<char>((value >> 8) & 0xFF));
    out.push_back(static_cast<char>(value & 0xFF));
}

void write_be64(std::string& out, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        out.push_back(static_cast<char>((value >> shift) & 0xFF));
    }
}

class Reader {
public:
    explicit Reader(std::string_view input) : input_(input) {}

    bool empty() const { return offset_ >= input_.size(); }
    std::size_t remaining() const { return input_.size() - offset_; }

    bool read_u8(std::uint8_t& value) {
        if (remaining() < 1) {
            return false;
        }
        value = static_cast<std::uint8_t>(input_[offset_++]);
        return true;
    }

    bool read_be16(std::uint16_t& value) {
        if (remaining() < 2) {
            return false;
        }
        value = static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(static_cast<std::uint8_t>(input_[offset_])) << 8) |
            static_cast<std::uint16_t>(static_cast<std::uint8_t>(input_[offset_ + 1])));
        offset_ += 2;
        return true;
    }

    bool read_be32(std::uint32_t& value) {
        if (remaining() < 4) {
            return false;
        }
        value = (static_cast<std::uint32_t>(static_cast<std::uint8_t>(input_[offset_])) << 24) |
                (static_cast<std::uint32_t>(static_cast<std::uint8_t>(input_[offset_ + 1])) << 16) |
                (static_cast<std::uint32_t>(static_cast<std::uint8_t>(input_[offset_ + 2])) << 8) |
                static_cast<std::uint32_t>(static_cast<std::uint8_t>(input_[offset_ + 3]));
        offset_ += 4;
        return true;
    }

    bool read_be64(std::uint64_t& value) {
        if (remaining() < 8) {
            return false;
        }
        value = 0;
        for (std::size_t i = 0; i < 8; ++i) {
            value = (value << 8) | static_cast<std::uint8_t>(input_[offset_ + i]);
        }
        offset_ += 8;
        return true;
    }

    bool read_string(std::string& value) {
        std::uint16_t length = 0;
        if (!read_be16(length) || remaining() < length) {
            return false;
        }
        value.assign(input_.data() + offset_, length);
        offset_ += length;
        return true;
    }

private:
    std::string_view input_;
    std::size_t offset_ = 0;
};

bool decode_value(Reader& reader, Amf0Value& out, std::size_t depth, std::size_t max_depth);

bool decode_properties(Reader& reader, Amf0Value::Properties& out,
                       std::size_t depth, std::size_t max_depth) {
    for (;;) {
        std::uint16_t key_len = 0;
        if (!reader.read_be16(key_len)) {
            return false;
        }
        if (key_len == 0) {
            std::uint8_t marker = 0;
            if (!reader.read_u8(marker) || marker != kMarkerObjectEnd) {
                return false;
            }
            return true;
        }
        if (reader.remaining() < key_len) {
            return false;
        }
        std::string key;
        key.reserve(key_len);
        for (std::uint16_t i = 0; i < key_len; ++i) {
            std::uint8_t ch = 0;
            if (!reader.read_u8(ch)) {
                return false;
            }
            key.push_back(static_cast<char>(ch));
        }
        Amf0Value value;
        if (!decode_value(reader, value, depth, max_depth)) {
            return false;
        }
        out.emplace_back(std::move(key), std::move(value));
    }
}

bool decode_value(Reader& reader, Amf0Value& out, std::size_t depth, std::size_t max_depth) {
    if (depth > max_depth) {
        return false;
    }
    std::uint8_t marker = 0;
    if (!reader.read_u8(marker)) {
        return false;
    }
    switch (marker) {
        case kMarkerNumber: {
            std::uint64_t bits = 0;
            if (!reader.read_be64(bits)) {
                return false;
            }
            double number = 0.0;
            std::memcpy(&number, &bits, sizeof(number));
            out = Amf0Value::make_number(number);
            return true;
        }
        case kMarkerBoolean: {
            std::uint8_t flag = 0;
            if (!reader.read_u8(flag)) {
                return false;
            }
            out = Amf0Value::make_boolean(flag != 0);
            return true;
        }
        case kMarkerString: {
            std::string text;
            if (!reader.read_string(text)) {
                return false;
            }
            out = Amf0Value::make_string(std::move(text));
            return true;
        }
        case kMarkerObject: {
            if (depth == max_depth) {
                return false;
            }
            Amf0Value::Properties props;
            if (!decode_properties(reader, props, depth + 1, max_depth)) {
                return false;
            }
            out = Amf0Value::make_object(std::move(props));
            return true;
        }
        case kMarkerNull:
        case kMarkerUndefined:
            out = Amf0Value::make_null();
            return true;
        case kMarkerEcmaArray: {
            if (depth == max_depth) {
                return false;
            }
            std::uint32_t hint_count = 0;
            if (!reader.read_be32(hint_count)) {
                return false;
            }
            (void)hint_count;
            Amf0Value::Properties props;
            if (!decode_properties(reader, props, depth + 1, max_depth)) {
                return false;
            }
            out = Amf0Value::make_ecma_array(std::move(props));
            return true;
        }
        default:
            return false;
    }
}

void encode_properties(const Amf0Value::Properties& props, std::string& out) {
    for (const auto& entry : props) {
        const auto len = static_cast<std::uint16_t>(entry.first.size());
        write_be16(out, len);
        out.append(entry.first.data(), len);
        encode_amf0(entry.second, out);
    }
    write_be16(out, 0);
    out.push_back(static_cast<char>(kMarkerObjectEnd));
}

}  // namespace

Amf0Value Amf0Value::make_null() {
    Amf0Value value;
    value.type = Amf0Type::kNull;
    return value;
}

Amf0Value Amf0Value::make_number(double number) {
    Amf0Value value;
    value.type = Amf0Type::kNumber;
    value.number = number;
    return value;
}

Amf0Value Amf0Value::make_boolean(bool boolean) {
    Amf0Value value;
    value.type = Amf0Type::kBoolean;
    value.boolean = boolean;
    return value;
}

Amf0Value Amf0Value::make_string(std::string text) {
    Amf0Value value;
    value.type = Amf0Type::kString;
    value.string = std::move(text);
    return value;
}

Amf0Value Amf0Value::make_object(Properties entries) {
    Amf0Value value;
    value.type = Amf0Type::kObject;
    value.properties = std::move(entries);
    return value;
}

Amf0Value Amf0Value::make_ecma_array(Properties entries) {
    Amf0Value value;
    value.type = Amf0Type::kEcmaArray;
    value.properties = std::move(entries);
    return value;
}

const Amf0Value* Amf0Value::find(std::string_view key) const {
    if (type != Amf0Type::kObject && type != Amf0Type::kEcmaArray) {
        return nullptr;
    }
    for (const auto& entry : properties) {
        if (entry.first == key) {
            return &entry.second;
        }
    }
    return nullptr;
}

bool decode_amf0(std::string_view input, std::vector<Amf0Value>& out, std::size_t max_depth) {
    out.clear();
    Reader reader(input);
    while (!reader.empty()) {
        Amf0Value value;
        if (!decode_value(reader, value, 0, max_depth)) {
            out.clear();
            return false;
        }
        out.push_back(std::move(value));
    }
    return true;
}

void encode_amf0(const Amf0Value& value, std::string& out) {
    switch (value.type) {
        case Amf0Type::kNumber: {
            out.push_back(static_cast<char>(kMarkerNumber));
            std::uint64_t bits = 0;
            std::memcpy(&bits, &value.number, sizeof(bits));
            write_be64(out, bits);
            break;
        }
        case Amf0Type::kBoolean:
            out.push_back(static_cast<char>(kMarkerBoolean));
            out.push_back(static_cast<char>(value.boolean ? 1 : 0));
            break;
        case Amf0Type::kString: {
            out.push_back(static_cast<char>(kMarkerString));
            const auto len = static_cast<std::uint16_t>(value.string.size());
            write_be16(out, len);
            out.append(value.string.data(), len);
            break;
        }
        case Amf0Type::kObject:
            out.push_back(static_cast<char>(kMarkerObject));
            encode_properties(value.properties, out);
            break;
        case Amf0Type::kNull:
            out.push_back(static_cast<char>(kMarkerNull));
            break;
        case Amf0Type::kEcmaArray:
            out.push_back(static_cast<char>(kMarkerEcmaArray));
            write_be32(out, static_cast<std::uint32_t>(value.properties.size()));
            encode_properties(value.properties, out);
            break;
    }
}

}  // namespace streamrelay::rtmp
