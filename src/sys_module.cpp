// ============================================================
// sys_module.cpp — 系统/运行时模块（参考 Python sys）
// 全部返回标量，解释器与编译器语义一致。
// ============================================================
#include "sys_module.h"

#include <chrono>
#include <cstdlib>
#include <thread>

#include "interpreter.h"
#include "os_module.h"
#include "stdlib_register.h"
#include "value.h"

namespace vortex {

static long long arg_code(const ValuePtr& v, const std::string& fn) {
    if (v->type == ValueType::Int) return v->int_val;
    if (v->type == ValueType::UInt) return (long long)v->uint_val;
    if (v->type == ValueType::Bool) return v->bool_val ? 1 : 0;
    if (v->type == ValueType::Float) return (long long)v->float_val;
    try {
        return std::stoll(v->to_string());
    } catch (...) {
        throw RuntimeError("sys." + fn + ": bad argument");
    }
}

void register_sys_module(
    std::unordered_map<std::string, ValuePtr>& std_modules) {
    StdModuleBuilder b("sys", std_modules);
    b.impl("sys.version",
           [](const ValueVec&) { return Value::make_str("Vortex 1.0"); });
    b.impl("sys.platform", [](const ValueVec&) {
#ifdef _WIN32
        return Value::make_str("windows");
#else
        return Value::make_str("linux");
#endif
    });
    // 单调时钟毫秒
    b.impl("sys.time_ms", [](const ValueVec&) {
        auto n = std::chrono::steady_clock::now().time_since_epoch();
        auto ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(n).count();
        return Value::make_int((long long)ms);
    });
    // 墙钟秒数（浮点）
    b.impl("sys.clock", [](const ValueVec&) {
        double s = std::chrono::duration<double>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
        return Value::make_float(s);
    });
    // 毫秒等待
    b.impl("sys.sleep", [](const ValueVec& a) {
        long long ms = arg_code(a[0], "sleep");
        if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        return Value::make_int(0);
    });
    // 退出进程
    b.impl("sys.exit", [](const ValueVec& a) {
        long long code = a.empty() ? 0 : arg_code(a[0], "exit");
        std::exit((int)code);
        return Value::make_none();
    });
    b.finish();
}

}  // namespace vortex