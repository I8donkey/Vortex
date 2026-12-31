// base64 模块声明行（阶段 3.1，Generic 迁移）
// 参数均为 Conv::ToStr（对应旧分支 val_to_str），3.0b 起 find_generic 覆盖非 Str
// 标量/Json 实参，infer_expr_type 对 Generic 行返回 Str 支持嵌套调用。
inline constexpr std::array<FnDecl, 2> kBase64Decls = {{
    {"base64", "encode", "base64.encode", "vor_base64_encode",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "base64.encode", "Base64 编码，返回字符串"},
    {"base64", "decode", "base64.decode", "vor_base64_decode",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "base64.decode", "Base64 解码，返回字符串"},
}};
