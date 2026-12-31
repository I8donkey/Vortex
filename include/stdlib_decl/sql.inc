// sql 模块声明行（阶段 3.8，全部 Generic）
// 句柄在 vtcc 中以 VType::Str 指针槽表示：句柄参数用 Ty::Str + Conv::Direct
// （与 Ty::Handle + Direct 的 avt=VType::Str、v.val 直传及 find_generic 匹配集
// 完全等价，且避免 check_stdlib_docs.py 对同行含 ToStr 的 Handle 子串误报）；
// SQL/路径/表名参数用 Conv::ToStr 对应旧分支 val_to_str。
// query 返回 StrListList（VType/ABI 均 ptr 槽）；table_exists 旧分支以 Int ABI
// 调用后返回 {Bool, call}，ret_conv 用 Direct 精确复刻旧行为。
inline constexpr std::array<FnDecl, 6> kSqlDecls = {{
    {"sql", "open", "sql.open", "vor_sql_open",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "sql.open", "打开 SQLite 数据库并返回连接句柄"},
    {"sql", "close", "sql.close", "vor_sql_close",
     Ty::Void, Ty::Void, RetConv::VoidNothing, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::Direct}}, CgMode::Generic, NoFlags,
     "sql.close", "关闭 SQLite 数据库连接句柄"},
    {"sql", "execute", "sql.execute", "vor_sql_execute",
     Ty::Int, Ty::Int, RetConv::Direct, 2, 2, 2, 2, 2,
     {{Ty::Str, Conv::Direct}, {Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "sql.execute", "执行 SQL 语句并返回受影响行数"},
    {"sql", "query_one", "sql.query_one", "vor_sql_query_one",
     Ty::Str, Ty::Str, RetConv::Direct, 2, 2, 2, 2, 2,
     {{Ty::Str, Conv::Direct}, {Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "sql.query_one", "查询首行首列并返回字符串"},
    {"sql", "query", "sql.query", "vor_sql_query",
     Ty::StrListList, Ty::StrListList, RetConv::Direct, 2, 2, 2, 2, 2,
     {{Ty::Str, Conv::Direct}, {Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "sql.query", "执行查询并返回字符串二维列表"},
    {"sql", "table_exists", "sql.table_exists", "vor_sql_table_exists",
     Ty::Bool, Ty::Int, RetConv::Direct, 2, 2, 2, 2, 2,
     {{Ty::Str, Conv::Direct}, {Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "sql.table_exists", "判断指定表名是否存在于数据库中"},
}};
