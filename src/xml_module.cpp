// ============================================================
// xml_module.cpp — XML 模块（转义/取文本）
// 两端一致：escape / unescape / parse_text 均返回标量 str。
// ============================================================
#include "xml_module.h"

#include <string>

#include "interpreter.h"
#include "stdlib_register.h"
#include "value.h"

namespace vortex {

static std::string xml_escape(const std::string& s) {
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
                r += "&apos;";
                break;
            default:
                r += ch;
        }
    }
    return r;
}

static std::string xml_unescape(const std::string& s) {
    std::string r;
    r.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '&') {
            size_t semi = s.find(';', i);
            if (semi != std::string::npos && semi - i <= 8) {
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
                if (ent == "apos") {
                    r += '\'';
                    i = semi;
                    continue;
                }
                if (ent.size() > 1 && ent[0] == '#') {
                    unsigned long code = 0;
                    bool ok = true;
                    for (size_t j = 1; j < ent.size(); ++j) {
                        if (ent[j] < '0' || ent[j] > '9') {
                            ok = false;
                            break;
                        }
                        code = code * 10 + (unsigned long)(ent[j] - '0');
                    }
                    if (ok && ent.size() > 1 && ent[1] != '#') {
                        // ent[0]=='#' numeric, ent[1] is first digit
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

// 提取第一个 <tag>...</tag> 的文本内容；找不到返回空串
static std::string xml_parse_text(const std::string& xml,
                                  const std::string& tag) {
    std::string open = "<" + tag;
    size_t pos = xml.find(open);
    if (pos == std::string::npos) return "";
    size_t gt = xml.find('>', pos);
    if (gt == std::string::npos) return "";
    size_t close = xml.find("</" + tag + ">", gt + 1);
    if (close == std::string::npos) return "";
    return xml_unescape(xml.substr(gt + 1, close - gt - 1));
}

void register_xml_module(
    std::unordered_map<std::string, ValuePtr>& std_modules) {
    StdModuleBuilder b("xml", std_modules);
    b.impl("xml.escape", [](const ValueVec& a) {
        return Value::make_str(xml_escape(a[0]->to_string()));
    });
    b.impl("xml.unescape", [](const ValueVec& a) {
        return Value::make_str(xml_unescape(a[0]->to_string()));
    });
    b.impl("xml.parse_text", [](const ValueVec& a) {
        return Value::make_str(
            xml_parse_text(a[0]->to_string(), a[1]->to_string()));
    });
    b.finish();
}

}  // namespace vortex