#ifndef VORTEX_OP_SCAN_H
#define VORTEX_OP_SCAN_H

// 顶层 operator 声明的容错扫描：词法期（token 修补）与解析期共用。
// 只识别"看起来像 operator 声明"的片段，遇到无法识别的结构直接跳过，
// 不产生诊断（真正的语法/语义错误由 Parser 负责）。

#include <string>
#include <vector>

#include "lexer.h"
#include "op_table.h"

namespace vortex {

struct OpDeclInfo {
    std::string spelling;  // 已去掉反引号
    char form = 'b';       // 'p' 前缀 / 'b' 二元 / 's' 后缀 / 'x' 方括号
    bool has_bind = false;
    int bind_prec = 0;
    OpAssoc assoc = OpAssoc::Left;
    Token tok;  // 声明位置（operator 关键字）
};

std::vector<OpDeclInfo> scan_operator_decls(const std::vector<Token>& toks);

}  // namespace vortex

#endif  // VORTEX_OP_SCAN_H
