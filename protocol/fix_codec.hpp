#pragma once
#include <cstddef>
#include <string_view>
// FIX 4.2 tag-value encode/decode
namespace fix {
    struct Field { int tag; std::string_view value; };
    int encode(char* buf, std::size_t cap, const Field* fields, int count) noexcept;
    int parseField(const char* buf, std::size_t len, Field& out) noexcept;
}
