// html 模块声明行（阶段 3.2，Generic 迁移）
// 参数均为 Conv::ToStr（对应旧分支 val_to_str），3.0b 起 find_generic 覆盖非 Str
// 标量/Json 实参，infer_expr_type 对 Generic 行返回 Str 支持嵌套调用。
inline constexpr std::array<FnDecl, 3> kHtmlDecls = {{
    {"html", "escape", "html.escape", "vor_html_escape",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "html.escape", "HTML 特殊字符转义，返回字符串"},
    {"html", "unescape", "html.unescape", "vor_html_unescape",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "html.unescape", "HTML 实体去转义，返回字符串"},
    {"html", "strip_tags", "html.strip_tags", "vor_html_strip_tags",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "html.strip_tags", "去除 HTML 标签并去转义，返回纯文本字符串"},
}};
