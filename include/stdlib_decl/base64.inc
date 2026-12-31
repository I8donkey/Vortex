// base64 模块声明行（阶段 3.1）
// 注：本批行保持 CgMode::Custom。原因：3.0 find_generic 仅按 params[].abi 与
// infer_expr_type 静态类型精确匹配，不覆盖 Conv::ToStr 对非 Str 实参（如
// base64.encode(42)）的转换，且嵌套模块调用 infer_expr_type 返回 Int；删旧分支
// 会丢失旧链回落导致合法调用报“不支持的模块调用”。中心文件不在本批改动面。
inline constexpr std::array<FnDecl, 2> kBase64Decls = {{
    {"base64", "encode", "base64.encode", "vor_base64_encode",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Custom, NoFlags,
     "base64.encode", "Base64 编码，返回字符串"},
    {"base64", "decode", "base64.decode", "vor_base64_decode",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Custom, NoFlags,
     "base64.decode", "Base64 解码，返回字符串"},
}};
