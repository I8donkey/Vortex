// ============================================================
// file_module.cpp — 文件系统模块（参考 Python os.path / open）
//
// 提供统一的文件读 / 写 / 追加、存在性、删除、改名、大小、
// 目录判断与目录列举。解释器端直接返回原生 Value。
// ============================================================
#include "file_module.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "interpreter.h"
#include "stdlib_register.h"
#include "value.h"

namespace vortex {
namespace fs = std::filesystem;

void register_file_module(
    std::unordered_map<std::string, ValuePtr>& std_modules) {
    StdModuleBuilder b("file", std_modules);
    b.impl("file.read", [](const ValueVec& a) {
        std::string p = a[0]->to_string();
        std::ifstream f(p, std::ios::binary);
        if (!f) throw RuntimeError("file.read: cannot open file");
        std::ostringstream oss;
        oss << f.rdbuf();
        return Value::make_str(oss.str());
    });
    // readlines(path)：把文件按换行拆成字符串列表
    b.impl("file.readlines", [](const ValueVec& a) {
        std::string p = a[0]->to_string();
        std::ifstream f(p, std::ios::binary);
        if (!f) throw RuntimeError("file.readlines: cannot open file");
        std::ostringstream oss;
        oss << f.rdbuf();
        std::string content = oss.str();
        auto r = Value::make_list();
        size_t pos = 0;
        while (true) {
            size_t nl = content.find('\n', pos);
            if (nl == std::string::npos) {
                r->list_rep->push_back(Value::make_str(content.substr(pos)));
                break;
            }
            std::string line = content.substr(pos, nl - pos);
            if (!line.empty() && line.back() == '\r')
                line.pop_back();  // 兼容 CRLF
            r->list_rep->push_back(Value::make_str(line));
            pos = nl + 1;
        }
        return r;
    });
    b.impl("file.write", [](const ValueVec& a) {
        std::ofstream f(a[0]->to_string(), std::ios::binary | std::ios::trunc);
        if (!f) throw RuntimeError("file.write: cannot open file");
        f << a[1]->to_string();
        return Value::make_none();
    });
    b.impl("file.append", [](const ValueVec& a) {
        std::ofstream f(a[0]->to_string(), std::ios::binary | std::ios::app);
        if (!f) throw RuntimeError("file.append: cannot open file");
        f << a[1]->to_string();
        return Value::make_none();
    });
    b.impl("file.exists", [](const ValueVec& a) {
        std::error_code ec;
        return Value::make_bool(fs::exists(a[0]->to_string(), ec));
    });
    b.impl("file.remove", [](const ValueVec& a) {
        std::error_code ec;
        return Value::make_bool(fs::remove(a[0]->to_string(), ec));
    });
    b.impl("file.rename", [](const ValueVec& a) {
        std::error_code ec;
        fs::rename(a[0]->to_string(), a[1]->to_string(), ec);
        return Value::make_bool(!ec);
    });
    b.impl("file.size", [](const ValueVec& a) {
        std::error_code ec;
        auto sz = fs::file_size(a[0]->to_string(), ec);
        return Value::make_int(ec ? -1 : (long long)sz);
    });
    b.impl("file.isdir", [](const ValueVec& a) {
        std::error_code ec;
        return Value::make_bool(fs::is_directory(a[0]->to_string(), ec));
    });
    b.impl("file.isfile", [](const ValueVec& a) {
        std::error_code ec;
        return Value::make_bool(fs::is_regular_file(a[0]->to_string(), ec));
    });
    b.impl("file.mkdir", [](const ValueVec& a) {
        std::error_code ec;
        fs::create_directories(a[0]->to_string(), ec);
        return Value::make_bool(!ec);
    });
    b.impl("file.rmdir", [](const ValueVec& a) {
        std::error_code ec;
        return Value::make_bool(fs::remove_all(a[0]->to_string(), ec) > 0);
    });
    b.impl("file.listdir", [](const ValueVec& a) {
        auto r = Value::make_list();
        std::error_code ec;
        std::vector<std::string> names;
        for (fs::directory_iterator it(a[0]->to_string(), ec), end; it != end;
             it.increment(ec)) {
            if (ec) break;
            names.push_back(it->path().filename().string());
        }
        std::sort(names.begin(), names.end());  // 排序保证确定性输出
        for (auto& n : names) r->list_rep->push_back(Value::make_str(n));
        return r;
    });
    b.finish();
}

}  // namespace vortex