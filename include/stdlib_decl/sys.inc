// sys 模块声明行（阶段 3.7，全部 Generic）
// platform 的 vtcc 旧分支调用跨模块 runtime 符号 vor_os_platform，如实登记于
// rt_symbol（解释器侧 #ifdef 分支原样保留于 sys_module.cpp）；exit 为 0~1 可选参，
// 省略时 DefKind::Int 默认 0，与旧分支 c->args.empty() ? getInt64(0) : ... 一致。
inline constexpr std::array<FnDecl, 6> kSysDecls = {{
    {"sys", "version", "sys.version", "vor_sys_version",
     Ty::Str, Ty::Str, RetConv::Direct, 0, 0, 0, 0, 0,
     {}, CgMode::Generic, NoFlags, "sys.version", "返回解释器/运行时版本字符串"},
    {"sys", "platform", "sys.platform", "vor_os_platform",
     Ty::Str, Ty::Str, RetConv::Direct, 0, 0, 0, 0, 0,
     {}, CgMode::Generic, NoFlags, "sys.platform", "返回平台标识字符串"},
    {"sys", "time_ms", "sys.time_ms", "vor_sys_time_ms",
     Ty::Int, Ty::Int, RetConv::Direct, 0, 0, 0, 0, 0,
     {}, CgMode::Generic, NoFlags, "sys.time_ms", "返回单调时钟毫秒数"},
    {"sys", "clock", "sys.clock", "vor_sys_clock",
     Ty::Float, Ty::Float, RetConv::Direct, 0, 0, 0, 0, 0,
     {}, CgMode::Generic, NoFlags, "sys.clock", "返回墙钟秒数（浮点）"},
    {"sys", "sleep", "sys.sleep", "vor_sys_sleep",
     Ty::Int, Ty::Int, RetConv::Direct, 1, 1, 1, 1, 1,
     {{Ty::Int, Conv::ToInt}}, CgMode::Generic, NoFlags,
     "sys.sleep", "按毫秒数休眠并返回 0"},
    {"sys", "exit", "sys.exit", "vor_sys_exit",
     Ty::Void, Ty::Void, RetConv::VoidNothing, 0, 1, 0, 1, 1,
     {{Ty::Int, Conv::ToInt, DefKind::Int, 0, 0.0, nullptr}}, CgMode::Generic,
     NoFlags, "sys.exit", "以指定退出码退出进程，默认退出码 0"},
}};
