#pragma once

#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace lr::json {

struct Value {
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<Value> arr;
    std::map<std::string, Value> obj;

    bool is_null() const { return type == Type::Null; }
    bool is_bool() const { return type == Type::Bool; }
    bool is_number() const { return type == Type::Number; }
    bool is_string() const { return type == Type::String; }
    bool is_array() const { return type == Type::Array; }
    bool is_object() const { return type == Type::Object; }

    const Value* get(const std::string& key) const {
        if (type != Type::Object) return nullptr;
        auto it = obj.find(key);
        return (it != obj.end()) ? &it->second : nullptr;
    }

    std::string get_str(const std::string& key, const std::string& def = {}) const {
        const Value* v = get(key);
        return (v && v->is_string()) ? v->str : def;
    }

    bool get_bool(const std::string& key, bool def = false) const {
        const Value* v = get(key);
        return (v && v->is_bool()) ? v->b : def;
    }

    double get_num(const std::string& key, double def = 0.0) const {
        const Value* v = get(key);
        return (v && v->is_number()) ? v->num : def;
    }

    int get_int(const std::string& key, int def = 0) const {
        const Value* v = get(key);
        return (v && v->is_number()) ? static_cast<int>(v->num) : def;
    }
};

namespace detail {

inline void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

class Parser {
public:
    explicit Parser(const std::string& s) : s_(s) {}

    bool parse(Value& out) {
        skip_ws();
        if (!parse_value(out, 0)) return false;
        skip_ws();
        return pos_ == s_.size();
    }

private:
    const std::string& s_;
    size_t pos_ = 0;

    void skip_ws() {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n')) {
            ++pos_;
        }
    }

    bool parse_hex4(uint32_t& out) {
        if (pos_ + 4 > s_.size()) return false;
        out = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s_[pos_++];
            out <<= 4;
            if (c >= '0' && c <= '9') out |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') out |= static_cast<uint32_t>(10 + c - 'a');
            else if (c >= 'A' && c <= 'F') out |= static_cast<uint32_t>(10 + c - 'A');
            else return false;
        }
        return true;
    }

    bool parse_string(std::string& out) {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        out.clear();
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) return false;
                char esc = s_[pos_++];
                switch (esc) {
                    case '"':  out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/'); break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!parse_hex4(cp)) return false;
                        // Handle UTF-16 surrogate pair
                        if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 2 <= s_.size() &&
                            s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            uint32_t low = 0;
                            if (!parse_hex4(low)) return false;
                            if (low >= 0xDC00 && low <= 0xDFFF) {
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                            }
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default: return false;
                }
            } else {
                if (static_cast<unsigned char>(c) < 0x20) return false;
                out.push_back(c);
            }
        }
        return false;
    }

    bool parse_value(Value& out, int depth) {
        if (depth > 64) return false;
        skip_ws();
        if (pos_ >= s_.size()) return false;
        char c = s_[pos_];

        if (c == '"') {
            out.type = Value::Type::String;
            return parse_string(out.str);
        }
        if (c == '{') {
            out.type = Value::Type::Object;
            ++pos_;
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == '}') { ++pos_; return true; }
            for (;;) {
                skip_ws();
                std::string k;
                if (!parse_string(k)) return false;
                skip_ws();
                if (pos_ >= s_.size() || s_[pos_] != ':') return false;
                ++pos_;
                Value v;
                if (!parse_value(v, depth + 1)) return false;
                out.obj[std::move(k)] = std::move(v);
                skip_ws();
                if (pos_ < s_.size() && s_[pos_] == ',') { ++pos_; continue; }
                if (pos_ < s_.size() && s_[pos_] == '}') { ++pos_; return true; }
                return false;
            }
        }
        if (c == '[') {
            out.type = Value::Type::Array;
            ++pos_;
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == ']') { ++pos_; return true; }
            for (;;) {
                Value v;
                if (!parse_value(v, depth + 1)) return false;
                out.arr.push_back(std::move(v));
                skip_ws();
                if (pos_ < s_.size() && s_[pos_] == ',') { ++pos_; continue; }
                if (pos_ < s_.size() && s_[pos_] == ']') { ++pos_; return true; }
                return false;
            }
        }
        if (s_.compare(pos_, 4, "true") == 0) {
            out.type = Value::Type::Bool; out.b = true; pos_ += 4; return true;
        }
        if (s_.compare(pos_, 5, "false") == 0) {
            out.type = Value::Type::Bool; out.b = false; pos_ += 5; return true;
        }
        if (s_.compare(pos_, 4, "null") == 0) {
            out.type = Value::Type::Null; pos_ += 4; return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            size_t start_pos = pos_;
            size_t p = pos_;
            if (s_[p] == '-') ++p;
            if (p >= s_.size()) return false;
            if (s_[p] == '0') {
                ++p;
                if (p < s_.size() && s_[p] >= '0' && s_[p] <= '9') return false;
            } else if (s_[p] >= '1' && s_[p] <= '9') {
                while (p < s_.size() && s_[p] >= '0' && s_[p] <= '9') ++p;
            } else {
                return false;
            }
            if (p < s_.size() && s_[p] == '.') {
                ++p;
                if (p >= s_.size() || s_[p] < '0' || s_[p] > '9') return false;
                while (p < s_.size() && s_[p] >= '0' && s_[p] <= '9') ++p;
            }
            if (p < s_.size() && (s_[p] == 'e' || s_[p] == 'E')) {
                ++p;
                if (p < s_.size() && (s_[p] == '+' || s_[p] == '-')) ++p;
                if (p >= s_.size() || s_[p] < '0' || s_[p] > '9') return false;
                while (p < s_.size() && s_[p] >= '0' && s_[p] <= '9') ++p;
            }
            std::string num_str = s_.substr(start_pos, p - start_pos);
            char* end = nullptr;
            double val = std::strtod(num_str.c_str(), &end);
            if (end != num_str.c_str() + num_str.size() || !std::isfinite(val)) return false;
            out.type = Value::Type::Number;
            out.num = val;
            pos_ = p;
            return true;
        }
        return false;
    }
};

} // namespace detail

inline bool parse(const std::string& text, Value& out) {
    out = Value{};
    detail::Parser p(text);
    return p.parse(out);
}

inline std::string escape_string(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

} // namespace lr::json
