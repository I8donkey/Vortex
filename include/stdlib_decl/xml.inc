// xml 模块声明行（阶段 3.3，Generic 迁移）
// 参数均为 Conv::ToStr（对应旧分支 val_to_str），3.0b 起 find_generic 覆盖非 Str
// 标量/Json 实参，infer_expr_type 对 Generic 行返回 Str 支持嵌套调用。
inline constexpr std::array<FnDecl, 3> kXmlDecls = {{
    {"xml", "escape", "xml.escape", "vor_xml_escape",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "xml.escape", "XML 特殊字符转义，返回字符串"},
    {"xml", "unescape", "xml.unescape", "vor_xml_unescape",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "xml.unescape", "XML 实体去转义，返回字符串"},
    {"xml", "parse_text", "xml.parse_text", "vor_xml_parse_text",
     Ty::Str, Ty::Str, RetConv::Direct, 2, 2, 2, 2, 2,
     {{Ty::Str, Conv::ToStr}, {Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "xml.parse_text", "提取指定 XML 标签的首个文本内容并去转义"},
}};
