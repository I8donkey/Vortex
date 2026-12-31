// csv 模块声明行（阶段 3.12：5 个可选 sep 行 Generic，to_line 变参 Custom）
// 可选 sep 省略时用 DefKind::NullPtr（对应旧 csSepOrNull 的空指针默认），提供时
// 走 Conv::ToStr；row 的 runtime 符号为 vor_csv_parse_row。
// to_line 保持 Custom：变参逐字段 quote 后以逗号拼接（内部用 toStre 转换），
// 非单次固定 runtime 调用可表达；interp_max = kVariadicArity 还原 (size_t)-1。
inline constexpr std::array<FnDecl, 6> kCsvDecls = {{
    {"csv", "quote", "csv.quote", "vor_csv_quote",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 2, 1, 2, 2,
     {{Ty::Str, Conv::ToStr, DefKind::None, 0, 0.0, nullptr},
      {Ty::Str, Conv::ToStr, DefKind::NullPtr, 0, 0.0, nullptr}},
     CgMode::Generic, NoFlags, "csv.quote", "按需给 CSV 字段加引号转义"},
    {"csv", "count_fields", "csv.count_fields", "vor_csv_count_fields",
     Ty::Int, Ty::Int, RetConv::Direct, 1, 2, 1, 2, 2,
     {{Ty::Str, Conv::ToStr, DefKind::None, 0, 0.0, nullptr},
      {Ty::Str, Conv::ToStr, DefKind::NullPtr, 0, 0.0, nullptr}},
     CgMode::Generic, NoFlags, "csv.count_fields", "统计 CSV 行的字段个数"},
    {"csv", "field_at", "csv.field_at", "vor_csv_field_at",
     Ty::Str, Ty::Str, RetConv::Direct, 2, 3, 2, 3, 3,
     {{Ty::Str, Conv::ToStr, DefKind::None, 0, 0.0, nullptr},
      {Ty::Int, Conv::ToInt, DefKind::None, 0, 0.0, nullptr},
      {Ty::Str, Conv::ToStr, DefKind::NullPtr, 0, 0.0, nullptr}},
     CgMode::Generic, NoFlags, "csv.field_at", "返回 CSV 行指定索引处的字段"},
    {"csv", "row", "csv.row", "vor_csv_parse_row",
     Ty::StrList, Ty::StrList, RetConv::Direct, 1, 2, 1, 2, 2,
     {{Ty::Str, Conv::ToStr, DefKind::None, 0, 0.0, nullptr},
      {Ty::Str, Conv::ToStr, DefKind::NullPtr, 0, 0.0, nullptr}},
     CgMode::Generic, NoFlags, "csv.row", "将 CSV 行解析为字符串列表"},
    {"csv", "parse_line", "csv.parse_line", "vor_csv_parse_line",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 2, 1, 2, 2,
     {{Ty::Str, Conv::ToStr, DefKind::None, 0, 0.0, nullptr},
      {Ty::Str, Conv::ToStr, DefKind::NullPtr, 0, 0.0, nullptr}},
     CgMode::Generic, NoFlags, "csv.parse_line", "解析 CSV 行并输出规范化 CSV 串"},
    {"csv", "to_line", "csv.to_line", nullptr,
     Ty::Str, Ty::Str, RetConv::Direct, 1, kVariadicArity, 1, kVariadicArity, 0,
     {}, CgMode::Custom, Variadic, "csv.to_line",
     "将多个字段按 CSV 规则引用后以逗号拼接为一行（变参）"},
}};
