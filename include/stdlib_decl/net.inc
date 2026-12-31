// net 模块声明行（阶段 3.9：url_encode/url_decode/http_get 迁 Generic，http_post 留 Custom）
inline constexpr std::array<FnDecl, 4> kNetDecls = {{
    {"net", "url_encode", "net.url_encode", "vor_net_url_encode",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "net.url_encode", "URL 百分号编码，返回编码后字符串"},
    {"net", "url_decode", "net.url_decode", "vor_net_url_decode",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "net.url_decode", "URL 百分号解码，返回解码后字符串"},
    {"net", "http_get", "net.http_get", "vor_net_http_get",
     Ty::Str, Ty::Str, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Str, Conv::ToStr}}, CgMode::Generic, NoFlags,
     "net.http_get", "发起 HTTP GET 请求并返回响应体字符串"},
    // http_post 保持 Custom：解释器 arity 为 2~3 且函数体忽略第 3 参，vtcc 旧分支
    // 同样只取 args[0]/args[1] 且不对第 3 参求值；Generic 发射器会先对全部 c->args
    // 求值且按 nparams 组参，无法零变化表达“2~3 参但忽略多余实参副作用”，故保留旧分支。
    {"net", "http_post", "net.http_post", "vor_net_http_post",
     Ty::Str, Ty::Str, RetConv::Direct, 2, 3, 2, 3, 2,
     {{Ty::Str, Conv::ToStr}, {Ty::Str, Conv::ToStr}}, CgMode::Custom, NoFlags,
     "net.http_post", "发起 HTTP POST 请求并返回响应体字符串"},
}};
