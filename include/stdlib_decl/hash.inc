// hash 模块声明行（阶段 3.4，Generic 迁移）
// md5/sha1/sha256 在表中为 3 行独立 Generic 声明（替代旧合并分支）；参数均为
// Conv::ToStr，3.0b 起覆盖非 Str 实参与嵌套调用返回类型推断。
inline constexpr std::array<FnDecl, 3> kHashDecls = {{
    {"hash", "md5", "hash.md5", "vor_hash_md5",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "hash.md5", "计算 MD5 摘要，返回小写十六进制字符串"},
    {"hash", "sha1", "hash.sha1", "vor_hash_sha1",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "hash.sha1", "计算 SHA-1 摘要，返回小写十六进制字符串"},
    {"hash", "sha256", "hash.sha256", "vor_hash_sha256",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "hash.sha256", "计算 SHA-256 摘要，返回小写十六进制字符串"},
}};
