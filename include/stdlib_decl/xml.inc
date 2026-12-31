// xml 模块声明行（阶段 3.3）
// 注：本批行保持 CgMode::Custom。原因同 3.1：find_generic 仅精确匹配静态 Str
// 实参，不覆盖 val_to_str 的非 Str 实参转换（如 xml.escape(123)），嵌套调用或
// 动态表达式静态推断为 Int 时亦无法命中；删旧分支会丢失旧链回落、改变合法程序
// 行为。中心文件不在本批改动面，保留旧分支。
inline constexpr std::array<FnDecl, 3> kXmlDecls = {{
    {"xml", "escape", "xml.escape", "vor_xml_escape",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Custom, NoFlags,
     "xml.escape", "XML 特殊字符转义，返回字符串"},
    {"xml", "unescape", "xml.unescape", "vor_xml_unescape",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Custom, NoFlags,
     "xml.unescape", "XML 实体去转义，返回字符串"},
    {"xml", "parse_text", "xml.parse_text", "vor_xml_parse_text",
     Ty::Str, Ty::Str, RetConv::Direct, 2, 2, 2, 2, 2,
     {{Ty::Str, Conv::ToStr}, {Ty::Str, Conv::ToStr}}, CgMode::Custom, NoFlags,
     "xml.parse_text", "提取指定 XML 标签的首个文本内容并去转义"},
}};
