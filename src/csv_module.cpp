// ============================================================
// csv_module.cpp — CSV 模块（标量导向）
// to_line：字段序列 -> 一行 CSV；count_fields/field_at：按索引取字段；
// quote：字段加引号。全部返回标量，解释器与编译端一致。
// ============================================================
#include "csv_module.h"

#include <string>
#include <vector>

#include "interpreter.h"
#include "stdlib_register.h"
#include "value.h"

namespace vortex {

static bool contains_meta(const std::string& f, char sep) {
    for (char c : f)
        if (c == sep || c == '"' || c == '\n' || c == '\r') return true;
    return false;
}
static std::string csv_quote(const std::string& f, char sep) {
    if (!contains_meta(f, sep)) return f;
    std::string r = "\"";
    for (char c : f) {
        if (c == '"')
            r += "\"\"";
        else
            r += c;
    }
    r += "\"";
    return r;
}
static std::vector<std::string> csv_split(const std::string& line, char sep) {
    std::vector<std::string> out;
    std::string cur;
    bool in_q = false;
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (in_q) {
            if (c == '"') {
                if (i + 1 < line.size() && line[i + 1] == '"') {
                    cur += '"';
                    ++i;
                } else
                    in_q = false;
            } else
                cur += c;
        } else {
            if (c == '"')
                in_q = true;
            else if (c == sep) {
                out.push_back(cur);
                cur.clear();
            } else
                cur += c;
        }
    }
    out.push_back(cur);
    return out;
}

// 单参数 sep 辅助（默认逗号）；sep_pos 指定分隔符在参数里的位置
static char sep_at(size_t sep_pos, const ValueVec& a) {
    if (a.size() > sep_pos) {
        std::string s = a[sep_pos]->to_string();
        if (!s.empty()) return s[0];
    }
    return ',';
}

void register_csv_module(
    std::unordered_map<std::string, ValuePtr>& std_modules) {
    StdModuleBuilder b("csv", std_modules);
    // to_line：至少 1 个字段，可变参数
    b.impl("csv.to_line", [](const ValueVec& a) {
        char sep = ',';
        size_t n = a.size();
        // 若最后一个参数是显式分隔符串，则当作 sep 标记——为避免歧义，to_line
        // 固定用逗号。
        std::string out;
        for (size_t i = 0; i < n; ++i) {
            if (i) out += sep;
            out += csv_quote(a[i]->to_string(), sep);
        }
        return Value::make_str(out);
    });
    b.impl("csv.count_fields", [](const ValueVec& a) {
        char sep = sep_at(1, a);
        return Value::make_int(
            (long long)csv_split(a[0]->to_string(), sep).size());
    });
    b.impl("csv.row", [](const ValueVec& a) {
        char sep = sep_at(1, a);
        auto f = csv_split(a[0]->to_string(), sep);
        auto r = Value::make_list();
        for (auto& s : f) r->list_rep->push_back(Value::make_str(s));
        return r;
    });
    b.impl("csv.field_at", [](const ValueVec& a) {
        char sep = sep_at(2, a);  // 分隔符在第 3 位；第 2 位是索引
        long long idx = 0;
        try {
            idx = std::stoll(a[1]->to_string());
        } catch (...) {
            throw RuntimeError("csv.field_at: bad index");
        }
        auto f = csv_split(a[0]->to_string(), sep);
        if (idx < 0 || idx >= (long long)f.size())
            throw RuntimeError("csv.field_at: index out of range");
        return Value::make_str(f[(size_t)idx]);
    });
    b.impl("csv.quote", [](const ValueVec& a) {
        char sep = sep_at(1, a);
        return Value::make_str(csv_quote(a[0]->to_string(), sep));
    });
    // Parse one row and serialize it canonically with the selected separator.
    b.impl("csv.parse_line", [](const ValueVec& a) {
        char sep = sep_at(1, a);
        auto fields = csv_split(a[0]->to_string(), sep);
        std::string out;
        for (size_t i = 0; i < fields.size(); ++i) {
            if (i) out += sep;
            out += csv_quote(fields[i], sep);
        }
        return Value::make_str(out);
    });
    b.finish();
}

}  // namespace vortex