#include "llm/filter/filter.hpp"

#include "string/string_utils.hpp"

#include <cctype>
#include <string>

namespace media::llm::filter {
namespace {

bool is_zero_width(unsigned char c)
{
    return c == 0xAD;
}

bool is_ascii_space(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

void append_utf8_skip_invisibles(std::string& out, std::string_view in)
{
    for (std::size_t i = 0; i < in.size();) {
        const unsigned char c = static_cast<unsigned char>(in[i]);
        if (c == 0x1B) {
            ++i;
            if (i < in.size() && in[i] == '[') {
                ++i;
                while (i < in.size()) {
                    const unsigned char d = static_cast<unsigned char>(in[i++]);
                    if (d >= 0x40 && d <= 0x7E)
                        break;
                }
            }
            continue;
        }
        if (c < 0x80) {
            if (c == 0x7F || (c < 0x20 && c != '\n' && c != '\t' && c != '\r')) {
                ++i;
                continue;
            }
            out.push_back(static_cast<char>(c));
            ++i;
            continue;
        }
        // UTF-8: drop U+200B..U+200F, U+202A..U+202E, U+2060..U+2069, U+FEFF, U+00AD
        if (c == 0xE2 && i + 2 < in.size()) {
            const unsigned char c1 = static_cast<unsigned char>(in[i + 1]);
            const unsigned char c2 = static_cast<unsigned char>(in[i + 2]);
            if (c1 == 0x80 && c2 >= 0x8B && c2 <= 0x8F) {
                i += 3;
                continue;
            }
            if (c1 == 0x80 && c2 >= 0xAA && c2 <= 0xAE) {
                i += 3;
                continue;
            }
            if (c1 == 0x81 && c2 >= 0xA0 && c2 <= 0xA9) {
                i += 3;
                continue;
            }
        }
        if (c == 0xEF && i + 2 < in.size()
            && static_cast<unsigned char>(in[i + 1]) == 0xBB
            && static_cast<unsigned char>(in[i + 2]) == 0xBF) {
            i += 3;
            continue;
        }
        if (c == 0xC2 && i + 1 < in.size()
            && is_zero_width(static_cast<unsigned char>(in[i + 1]))) {
            i += 2;
            continue;
        }
        out.push_back(static_cast<char>(c));
        ++i;
    }
}

std::string collapse_whitespace(std::string_view in)
{
    std::string out;
    out.reserve(in.size());
    bool pending_space = false;
    for (unsigned char c : in) {
        if (is_ascii_space(c)) {
            pending_space = !out.empty();
            continue;
        }
        if (pending_space) {
            out.push_back(' ');
            pending_space = false;
        }
        out.push_back(static_cast<char>(c));
    }
    return out;
}

} // namespace

std::string normalize_text(std::string_view text, bool enabled)
{
    if (!enabled)
        return media::strutil::lower_ascii(std::string(text));
    std::string stripped;
    stripped.reserve(text.size());
    append_utf8_skip_invisibles(stripped, text);
    return media::strutil::lower_ascii(collapse_whitespace(stripped));
}

} // namespace media::llm::filter
