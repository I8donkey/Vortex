// ============================================================
// html_module.cpp — HTML 模块：转义/去转义/去标签/取文本
// 两端一致，均返回标量 str。
// ============================================================
#include "html_module.h"

#include <string>

#include "interpreter.h"
#include "stdlib_register.h"
#include "value.h"

namespace vortex {

static std::string html_escape(const std::string& s) {
    std::string r;
    r.reserve(s.size());
    for (char ch : s) {
        switch (ch) {
            case '&':
                r += "&amp;";
                break;
            case '<':
                r += "&lt;";
                break;
            case '>':
                r += "&gt;";
                break;
            case '"':
                r += "&quot;";
                break;
            case '\'':
                r += "&#39;";
                break;
            default:
                r += ch;
        }
    }
    return r;
}

static std::string html_unescape(const std::string& s) {
    std::string r;
    r.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '&') {
            size_t semi = s.find(';', i);
            if (semi != std::string::npos && semi - i <= 12) {
                std::string ent = s.substr(i + 1, semi - i - 1);
                if (ent == "amp") {
                    r += '&';
                    i = semi;
                    continue;
                }
                if (ent == "lt") {
                    r += '<';
                    i = semi;
                    continue;
                }
                if (ent == "gt") {
                    r += '>';
                    i = semi;
                    continue;
                }
                if (ent == "quot") {
                    r += '"';
                    i = semi;
                    continue;
                }
                if (ent == "apos" || ent == "#39") {
                    r += '\'';
                    i = semi;
                    continue;
                }
                if (ent == "nbsp") {
                    r += ' ';
                    i = semi;
                    continue;
                }
                if (!ent.empty() && ent[0] == '#') {
                    bool ok = true;
                    unsigned long code = 0;
                    for (size_t j = 1; j < ent.size(); ++j) {
                        if (ent[j] < '0' || ent[j] > '9') {
                            ok = false;
                            break;
                        }
                        code = code * 10 + (unsigned long)(ent[j] - '0');
                    }
                    if (ok && code > 0) {
                        r += (char)code;
                        i = semi;
                        continue;
                    }
                }
            }
            r += '&';
        } else {
            r += s[i];
        }
    }
    return r;
}

static std::string html_strip_tags(const std::string& s) {
    std::string r;
    r.reserve(s.size());
    bool in_tag = false;
    for (char ch : s) {
        if (ch == '<') {
            in_tag = true;
            continue;
        }
        if (ch == '>') {
            in_tag = false;
            continue;
        }
        if (!in_tag) r += ch;
    }
    return html_unescape(r);
}

void register_html_module(
    std::unordered_map<std::string, ValuePtr>& std_modules) {
    StdModuleBuilder b("html", std_modules);
    b.impl("html.escape", [](const ValueVec& a) {
        return Value::make_str(html_escape(a[0]->to_string()));
    });
    b.impl("html.unescape", [](const ValueVec& a) {
        return Value::make_str(html_unescape(a[0]->to_string()));
    });
    b.impl("html.strip_tags", [](const ValueVec& a) {
        return Value::make_str(html_strip_tags(a[0]->to_string()));
    });
    b.finish();
}

}  // namespace vortex