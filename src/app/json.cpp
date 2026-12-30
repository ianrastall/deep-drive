#include "json.h"

const Json *Json::get(std::string_view name) const {
    if (kind == OBJECT) for (const Json &j : items) if (j.key == name) return &j;
    return nullptr;
}

namespace {
struct Reader {
    std::string_view s;
    size_t at = 0;

    void space() { while (at < s.size() && (s[at] == ' ' || s[at] == '\t' || s[at] == '\n' || s[at] == '\r')) at++; }
    bool take(char c) {
        space();
        if (at >= s.size() || s[at] != c) return false;
        at++;
        return true;
    }
    bool word(std::string_view w) {
        if (s.substr(at, w.size()) != w) return false;
        at += w.size();
        return true;
    }
    bool hex4(uint32_t &out) {
        if (s.size() - at < 4) return false;
        out = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s[at++];
            const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) return false;
            out = out * 16 + static_cast<uint32_t>(d);
        }
        return true;
    }
    static void put(std::string &out, uint32_t c) {
        auto add = [&](uint32_t b) { out += static_cast<char>(b); };
        if (c < 0x80) add(c);
        else if (c < 0x800) { add(0xC0 | c >> 6); add(0x80 | (c & 63)); }
        else if (c < 0x10000) { add(0xE0 | c >> 12); add(0x80 | (c >> 6 & 63)); add(0x80 | (c & 63)); }
        else { add(0xF0 | c >> 18); add(0x80 | (c >> 12 & 63)); add(0x80 | (c >> 6 & 63)); add(0x80 | (c & 63)); }
    }
    bool string(std::string &out) {
        if (!take('"')) return false;
        while (at < s.size()) {
            const char c = s[at++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') { out += c; continue; }
            if (at >= s.size()) return false;
            switch (s[at++]) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    uint32_t c1, c2;
                    if (!hex4(c1)) return false;
                    if (c1 >= 0xD800 && c1 < 0xDC00 && word("\\u")) {
                        if (!hex4(c2)) return false;
                        if (c2 >= 0xDC00 && c2 < 0xE000) c1 = 0x10000 + ((c1 - 0xD800) << 10) + (c2 - 0xDC00);
                        else { put(out, 0xFFFD); c1 = c2; }
                    }
                    put(out, c1 >= 0xD800 && c1 < 0xE000 ? 0xFFFD : c1);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }
    bool value(Json &out, int depth) {
        space();
        if (at >= s.size() || depth > 32) return false;
        const char c = s[at];
        if (c == '"') { out.kind = Json::STRING; return string(out.text); }
        if (c == '{' || c == '[') {
            const bool object = c == '{';
            const char end = object ? '}' : ']';
            out.kind = object ? Json::OBJECT : Json::ARRAY;
            at++;
            if (take(end)) return true;
            do {
                Json item;
                if (object && (!string(item.key) || !take(':'))) return false;
                if (!value(item, depth + 1)) return false;
                out.items.push_back(std::move(item));
            } while (take(','));
            return take(end);
        }
        const size_t from = at;
        if (word("true") || word("false")) out.kind = Json::BOOLEAN;
        else if (word("null")) out.kind = Json::NOTHING;
        else {
            while (at < s.size() && ((s[at] >= '0' && s[at] <= '9') || s[at] == '-' || s[at] == '+' || s[at] == '.' || s[at] == 'e' || s[at] == 'E')) at++;
            if (at == from) return false;
            out.kind = Json::NUMBER;
        }
        out.text = s.substr(from, at - from);
        return true;
    }
};
}

bool read_json(std::string_view text, Json &out) {
    Reader r{text};
    out = {};
    if (!r.value(out, 0)) return false;
    r.space();
    return r.at == text.size();
}

std::string json_quoted(std::string_view text) {
    static const char hex[] = "0123456789abcdef";
    std::string out = "\"";
    for (char c : text) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (c == '\n') out += "\\n";
        else if (u < 0x20) { out += "\\u00"; out += hex[u >> 4]; out += hex[u & 15]; }
        else out += c;
    }
    return out + '"';
}
