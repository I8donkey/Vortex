// ============================================================
// base64_module.cpp — Base64 编解码模块
// encode(s)->str / decode(s)->str，全部返回标量。
// ============================================================
#include "base64_module.h"

#include <string>

#include "interpreter.h"
#include "stdlib_register.h"
#include "value.h"

namespace vortex {

static const char B64_ENC[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static std::string b64_encode(const std::string& in) {
    std::string out;
    out.reserve(((in.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= in.size()) {
        unsigned v = ((unsigned)(unsigned char)in[i] << 16) |
                     ((unsigned)(unsigned char)in[i + 1] << 8) |
                     ((unsigned)(unsigned char)in[i + 2]);
        out += B64_ENC[(v >> 18) & 63];
        out += B64_ENC[(v >> 12) & 63];
        out += B64_ENC[(v >> 6) & 63];
        out += B64_ENC[v & 63];
        i += 3;
    }
    size_t rem = in.size() - i;
    if (rem == 1) {
        unsigned v = (unsigned)(unsigned char)in[i] << 16;
        out += B64_ENC[(v >> 18) & 63];
        out += B64_ENC[(v >> 12) & 63];
        out += "==";
    } else if (rem == 2) {
        unsigned v = ((unsigned)(unsigned char)in[i] << 16) |
                     ((unsigned)(unsigned char)in[i + 1] << 8);
        out += B64_ENC[(v >> 18) & 63];
        out += B64_ENC[(v >> 12) & 63];
        out += B64_ENC[(v >> 6) & 63];
        out += "=";
    }
    return out;
}

static int b64_val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static std::string b64_decode(const std::string& in) {
    std::string out;
    out.reserve((in.size() / 4) * 3);
    int buf = 0;
    int bits = 0;
    for (char c : in) {
        if (c == '=' || c == ' ' || c == '\n' || c == '\r' || c == '\t')
            continue;
        int v = b64_val(c);
        if (v < 0) return out;  // 非法字符：返回已解码部分
        buf = (buf << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += (char)((buf >> bits) & 0xFF);
        }
    }
    return out;
}

void register_base64_module(
    std::unordered_map<std::string, ValuePtr>& std_modules) {
    StdModuleBuilder b("base64", std_modules);
    b.impl("base64.encode", [](const ValueVec& a) {
        return Value::make_str(b64_encode(a[0]->to_string()));
    });
    b.impl("base64.decode", [](const ValueVec& a) {
        return Value::make_str(b64_decode(a[0]->to_string()));
    });
    b.finish();
}

}  // namespace vortex