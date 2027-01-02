#ifndef VORTEX_DIAGNOSTICS_H
#define VORTEX_DIAGNOSTICS_H

#include <string>
#include <vector>

namespace vortex {

// 统一诊断模型（阶段 1.2）：词法 / 语法 / 运行期错误共用同一种
//   file:line:col: error: msg
//   | <源码行>
//   |      ^
// 文本格式，避免 main 的 "[Lexer]/[Parse]" 前缀与 parser 自身 "[line:col]"
// 文本各写一套。
struct Diagnostic {
    int line = 1;
    int col = 1;
    std::string message;
};

// 源码按行拆分（0 基下标，显示行号 = index + 1）。
// 行尾 '\r' 去除：源码文件可能是 CRLF（Windows checkout），保留会把 CR 带进
// 诊断输出，与 .err.expected（LF）比对失败。
inline std::vector<std::string> split_source_lines(const std::string& src) {
    std::vector<std::string> lines;
    std::string line;
    for (char c : src) {
        if (c == '\n') {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
            line.clear();
        } else {
            line.push_back(c);
        }
    }
    lines.push_back(line);  // 最后一行（可能为空）
    return lines;
}

// 组装 "path:line:col: error: msg" + 源码上下文 caret；无源码行时只输出消息行
inline std::string format_diagnostic(
    const std::string& path, int line, int col, const std::string& msg,
    const std::vector<std::string>& src_lines) {
    std::string out;
    if (!path.empty())
        out += path + ":" + std::to_string(line) + ":" + std::to_string(col) +
               ": ";
    out += "error: " + msg + "\n";
    if (line >= 1 && size_t(line - 1) < src_lines.size()) {
        const std::string& src_line = src_lines[size_t(line - 1)];
        out += "  | " + src_line + "\n  | ";
        int caret = col < 1 ? 1 : col;
        for (int i = 1; i < caret; ++i) out += ' ';
        out += "^\n";
    }
    return out;
}

}  // namespace vortex

#endif  // VORTEX_DIAGNOSTICS_H
