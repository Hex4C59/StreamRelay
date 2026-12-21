#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace streamrelay::rtmp {

constexpr std::size_t kAmf0MaxDepth = 16;

enum class Amf0Type : std::uint8_t {
    kNumber = 0x00,
    kBoolean = 0x01,
    kString = 0x02,
    kObject = 0x03,
    kNull = 0x05,
    kEcmaArray = 0x08,
};

struct Amf0Value {
    using Properties = std::vector<std::pair<std::string, Amf0Value>>;

    Amf0Type type = Amf0Type::kNull;
    double number = 0.0;
    bool boolean = false;
    std::string string;
    Properties properties;

    static Amf0Value make_null();
    static Amf0Value make_number(double value);
    static Amf0Value make_boolean(bool value);
    static Amf0Value make_string(std::string value);
    static Amf0Value make_object(Properties entries = {});
    static Amf0Value make_ecma_array(Properties entries = {});

    const Amf0Value* find(std::string_view key) const;
};

bool decode_amf0(std::string_view input, std::vector<Amf0Value>& out,
                 std::size_t max_depth = kAmf0MaxDepth);
void encode_amf0(const Amf0Value& value, std::string& out);

}  // namespace streamrelay::rtmp
