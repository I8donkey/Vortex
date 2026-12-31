// html 模块声明行（阶段 3.2）
// 注：本批行保持 CgMode::Custom。原因同 3.1：find_generic 仅精确匹配静态 Str
// 实参，不覆盖 val_to_str 的非 Str 实参转换，且 html.unescape(html.escape(s)) 等
// 嵌套模块调用 infer_expr_type 为 Int（test_html.vt:6 即如此）；删旧分支会使这些
// 合法调用回落失败。中心文件不在本批改动面，保留旧分支确保行为不变。
inline constexpr std::array<FnDecl, 3> kHtmlDecls = {{
    {"html", "escape", "html.escape", "vor_html_escape",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Custom, NoFlags,
     "html.escape", "HTML 特殊字符转义，返回字符串"},
    {"html", "unescape", "html.unescape", "vor_html_unescape",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Custom, NoFlags,
     "html.unescape", "HTML 实体去转义，返回字符串"},
    {"html", "strip_tags", "html.strip_tags", "vor_html_strip_tags",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Custom, NoFlags,
     "html.strip_tags", "去除 HTML 标签并去转义，返回纯文本字符串"},
}};
