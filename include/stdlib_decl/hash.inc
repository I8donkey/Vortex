// hash 模块声明行（阶段 3.4）
// 注：md5/sha1/sha256 在旧 CodeGen 中为同一合并分支，表中对应 3 行独立声明；
// 本批保持 CgMode::Custom、保留合并旧分支。原因同 3.1：find_generic 仅精确匹配
// 静态 Str 实参，而旧分支 val_to_str 支持 hash.md5(123) 等非 Str 实参，嵌套模块
// 调用 infer_expr_type 亦为 Int；删旧分支会丢失旧链回落、改变合法程序行为。
inline constexpr std::array<FnDecl, 3> kHashDecls = {{
    {"hash", "md5", "hash.md5", "vor_hash_md5",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Custom, NoFlags,
     "hash.md5", "计算 MD5 摘要，返回小写十六进制字符串"},
    {"hash", "sha1", "hash.sha1", "vor_hash_sha1",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Custom, NoFlags,
     "hash.sha1", "计算 SHA-1 摘要，返回小写十六进制字符串"},
    {"hash", "sha256", "hash.sha256", "vor_hash_sha256",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Custom, NoFlags,
     "hash.sha256", "计算 SHA-256 摘要，返回小写十六进制字符串"},
}};
