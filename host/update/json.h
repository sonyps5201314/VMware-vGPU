// json.h：够读 GitHub REST 应答的小 JSON 解析器（对象、数组、字符串、数字、true/false/null）。
// 字符串按 UTF-8 解析成 std::wstring（\uXXXX 含代理对）；数字只存原文的 double。出错返回空值并给出位置。
#pragma once

#include <windows.h>

#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace json {

struct Value {
    enum class Type { Null, Bool, Number, String, Array, Object } type = Type::Null;
    bool b = false;
    double n = 0;
    std::wstring s;
    std::vector<Value> a;
    std::vector<std::pair<std::wstring, Value>> o;  // 保持原顺序；键少，线性查找即可

    const Value* Get(std::wstring_view key) const {
        if (type != Type::Object) return nullptr;
        for (const auto& [k, v] : o) {
            if (k == key) return &v;
        }
        return nullptr;
    }
    std::wstring Str(std::wstring_view key) const {
        const Value* v = Get(key);
        return v && v->type == Type::String ? v->s : std::wstring();
    }
    double Num(std::wstring_view key, double fallback = 0) const {
        const Value* v = Get(key);
        return v && v->type == Type::Number ? v->n : fallback;
    }
    bool Bool(std::wstring_view key, bool fallback = false) const {
        const Value* v = Get(key);
        return v && v->type == Type::Bool ? v->b : fallback;
    }
};

class Parser {
public:
    explicit Parser(std::string_view text) : t_(text) {}

    bool Parse(Value& out) {
        Skip();
        if (!ParseValue(out, 0)) return false;
        Skip();
        return i_ == t_.size() || Fail();
    }
    size_t ErrorAt() const { return err_; }

private:
    std::string_view t_;
    size_t i_ = 0;
    size_t err_ = 0;

    bool Fail() {
        err_ = i_;
        return false;
    }
    void Skip() {
        while (i_ < t_.size() && (t_[i_] == ' ' || t_[i_] == '\t' || t_[i_] == '\r' || t_[i_] == '\n')) ++i_;
    }
    bool Lit(std::string_view w) {
        if (t_.substr(i_, w.size()) != w) return Fail();
        i_ += w.size();
        return true;
    }
    bool ParseValue(Value& v, int depth) {
        if (depth > 64 || i_ >= t_.size()) return Fail();
        const char c = t_[i_];
        if (c == '{') return ParseObject(v, depth);
        if (c == '[') return ParseArray(v, depth);
        if (c == '"') {
            v.type = Value::Type::String;
            return ParseString(v.s);
        }
        if (c == 't') {
            v.type = Value::Type::Bool;
            v.b = true;
            return Lit("true");
        }
        if (c == 'f') {
            v.type = Value::Type::Bool;
            v.b = false;
            return Lit("false");
        }
        if (c == 'n') {
            v.type = Value::Type::Null;
            return Lit("null");
        }
        if (c == '-' || (c >= '0' && c <= '9')) return ParseNumber(v);
        return Fail();
    }
    bool ParseNumber(Value& v) {
        const size_t start = i_;
        if (t_[i_] == '-') ++i_;
        while (i_ < t_.size() && ((t_[i_] >= '0' && t_[i_] <= '9') || t_[i_] == '.' || t_[i_] == 'e' || t_[i_] == 'E' ||
                                  t_[i_] == '+' || t_[i_] == '-')) {
            ++i_;
        }
        const std::string s(t_.substr(start, i_ - start));
        char* end = nullptr;
        v.type = Value::Type::Number;
        v.n = strtod(s.c_str(), &end);
        if (!end || *end) {
            i_ = start;
            return Fail();
        }
        return true;
    }
    static int Hex(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }
    bool Hex4(uint32_t& u) {
        if (i_ + 4 > t_.size()) return Fail();
        u = 0;
        for (int k = 0; k < 4; ++k) {
            const int d = Hex(t_[i_ + static_cast<size_t>(k)]);
            if (d < 0) return Fail();
            u = u * 16 + static_cast<uint32_t>(d);
        }
        i_ += 4;
        return true;
    }
    bool ParseString(std::wstring& out) {
        ++i_;  // "
        std::string utf8;
        while (true) {
            if (i_ >= t_.size()) return Fail();
            const char c = t_[i_++];
            if (c == '"') break;
            if (static_cast<unsigned char>(c) < 0x20) return Fail();
            if (c != '\\') {
                utf8 += c;
                continue;
            }
            if (i_ >= t_.size()) return Fail();
            const char e = t_[i_++];
            switch (e) {
                case '"': utf8 += '"'; break;
                case '\\': utf8 += '\\'; break;
                case '/': utf8 += '/'; break;
                case 'b': utf8 += '\b'; break;
                case 'f': utf8 += '\f'; break;
                case 'n': utf8 += '\n'; break;
                case 'r': utf8 += '\r'; break;
                case 't': utf8 += '\t'; break;
                case 'u': {
                    uint32_t u = 0;
                    if (!Hex4(u)) return false;
                    if (u >= 0xD800 && u <= 0xDBFF) {  // 高代理：后面要跟 \uDC00..DFFF
                        uint32_t lo = 0;
                        if (i_ + 2 > t_.size() || t_[i_] != '\\' || t_[i_ + 1] != 'u') return Fail();
                        i_ += 2;
                        if (!Hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) return Fail();
                        u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                    } else if (u >= 0xDC00 && u <= 0xDFFF) {
                        return Fail();
                    }
                    // 编回 UTF-8，最后整体转宽字符
                    if (u < 0x80) {
                        utf8 += static_cast<char>(u);
                    } else if (u < 0x800) {
                        utf8 += static_cast<char>(0xC0 | (u >> 6));
                        utf8 += static_cast<char>(0x80 | (u & 0x3F));
                    } else if (u < 0x10000) {
                        utf8 += static_cast<char>(0xE0 | (u >> 12));
                        utf8 += static_cast<char>(0x80 | ((u >> 6) & 0x3F));
                        utf8 += static_cast<char>(0x80 | (u & 0x3F));
                    } else {
                        utf8 += static_cast<char>(0xF0 | (u >> 18));
                        utf8 += static_cast<char>(0x80 | ((u >> 12) & 0x3F));
                        utf8 += static_cast<char>(0x80 | ((u >> 6) & 0x3F));
                        utf8 += static_cast<char>(0x80 | (u & 0x3F));
                    }
                    break;
                }
                default: return Fail();
            }
        }
        out.clear();
        if (!utf8.empty()) {
            const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
            if (n <= 0) return Fail();
            out.resize(static_cast<size_t>(n));
            MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
        }
        return true;
    }
    bool ParseArray(Value& v, int depth) {
        v.type = Value::Type::Array;
        ++i_;
        Skip();
        if (i_ < t_.size() && t_[i_] == ']') {
            ++i_;
            return true;
        }
        while (true) {
            Value item;
            Skip();
            if (!ParseValue(item, depth + 1)) return false;
            v.a.push_back(std::move(item));
            Skip();
            if (i_ >= t_.size()) return Fail();
            if (t_[i_] == ',') {
                ++i_;
                continue;
            }
            if (t_[i_] == ']') {
                ++i_;
                return true;
            }
            return Fail();
        }
    }
    bool ParseObject(Value& v, int depth) {
        v.type = Value::Type::Object;
        ++i_;
        Skip();
        if (i_ < t_.size() && t_[i_] == '}') {
            ++i_;
            return true;
        }
        while (true) {
            Skip();
            if (i_ >= t_.size() || t_[i_] != '"') return Fail();
            std::wstring key;
            if (!ParseString(key)) return false;
            Skip();
            if (i_ >= t_.size() || t_[i_] != ':') return Fail();
            ++i_;
            Skip();
            Value item;
            if (!ParseValue(item, depth + 1)) return false;
            v.o.emplace_back(std::move(key), std::move(item));
            Skip();
            if (i_ >= t_.size()) return Fail();
            if (t_[i_] == ',') {
                ++i_;
                continue;
            }
            if (t_[i_] == '}') {
                ++i_;
                return true;
            }
            return Fail();
        }
    }
};

}  // namespace json
