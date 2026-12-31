// ============================================================
// net_module.cpp — 网络模块（url_encode/decode + http_get/post）
// 核心逻辑共享自 net_core.h，解释器与编译端一致。
// ============================================================
#include "net_module.h"

#include <string>

#include "interpreter.h"
#include "net_core.h"
#include "stdlib_register.h"
#include "value.h"

namespace vortex {

void register_net_module(
    std::unordered_map<std::string, ValuePtr>& std_modules) {
    StdModuleBuilder b("net", std_modules);
    b.impl("net.url_encode", [](const ValueVec& a) {
        return Value::make_str(net_url_encode(a[0]->to_string()));
    });
    b.impl("net.url_decode", [](const ValueVec& a) {
        return Value::make_str(net_url_decode(a[0]->to_string()));
    });
    b.impl("net.http_get", [](const ValueVec& a) {
        try {
            return Value::make_str(net_http(a[0]->to_string(), "GET", ""));
        } catch (const std::exception& e) {
            throw RuntimeError(std::string("net.http_get: ") + e.what());
        }
    });
    b.impl("net.http_post", [](const ValueVec& a) {
        std::string body = a[1]->to_string();
        try {
            return Value::make_str(net_http(a[0]->to_string(), "POST", body));
        } catch (const std::exception& e) {
            throw RuntimeError(std::string("net.http_post: ") + e.what());
        }
    });
    b.finish();
}

}  // namespace vortex