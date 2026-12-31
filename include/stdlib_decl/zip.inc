// zip 模块声明行（阶段 3.6，全部 Generic）
// 句柄外的路径/名称/数据参数均为 ToStr；add 返回 Void 用 VoidNothing；
// has 旧分支以 Int ABI 调用后直接返回 {Bool, call}，ret_conv 用 Direct 精确复刻；
// names 返回 StrList（VType 与 ABI 均为指针槽），与旧分支返回元数据一致。
inline constexpr std::array<FnDecl, 5> kZipDecls = {{
    {"zip", "add", "zip.add", "vor_zip_add",
     Ty::Void, Ty::Void, RetConv::VoidNothing, 3, 3, 3, 3, 3,
     {{Ty::Str, Conv::ToStr}, {Ty::Str, Conv::ToStr}, {Ty::Str, Conv::ToStr}},
     CgMode::Generic, NoFlags, "zip.add", "向 zip 归档添加或替换一个条目"},
    {"zip", "extract", "zip.extract", "vor_zip_extract",
     Ty::Str, Ty::Str, RetConv::Direct, 2, 2, 2, 2, 2,
     {{Ty::Str, Conv::ToStr}, {Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "zip.extract", "提取 zip 归档中指定条目的内容字符串"},
    {"zip", "count", "zip.count", "vor_zip_count",
     Ty::Int, Ty::Int, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "zip.count", "返回 zip 归档中的条目数量"},
    {"zip", "has", "zip.has", "vor_zip_has",
     Ty::Bool, Ty::Int, RetConv::Direct, 2, 2, 2, 2, 2,
     {{Ty::Str, Conv::ToStr}, {Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "zip.has", "判断 zip 归档中是否存在指定条目"},
    {"zip", "names", "zip.names", "vor_zip_names",
     Ty::StrList, Ty::StrList, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "zip.names", "返回 zip 归档内全部条目名称列表"},
}};
