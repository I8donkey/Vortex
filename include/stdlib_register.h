// ============================================================
// stdlib_register.h — 阶段 3 解释器侧声明表注册辅助
//
// Header-only；仅供解释器侧（src/*_module.cpp、src/interpreter.cpp 等）包含。
// StdModuleBuilder 按模块 FnDecl 行生成 FunctionValue，保持模块键、函数名、
// 常量与 arity 报错文案逐字一致（variadic 的 0xFF 还原为 (size_t)-1）。
// ============================================================
#ifndef VORTEX_STDLIB_REGISTER_H
#define VORTEX_STDLIB_REGISTER_H

#include <functional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "stdlib_decl.h"
#include "value.h"

namespace vortex {

using InterpFn = std::function<ValuePtr(const ValueVec&, Environment&)>;

// 与现有各模块 mk_fn 完全一致的 FunctionValue 构造与 arity 校验文案
inline ValuePtr make_stdlib_fn(const std::string& mname,
                               const std::string& name, size_t min_a,
                               size_t max_a, InterpFn fn) {
    auto fv = std::make_shared<FunctionValue>();
    fv->name = name;
    fv->is_builtin = true;
    fv->builtin_fn = [mname, name, min_a, max_a, fn = std::move(fn)](
                         const ValueVec& args, Environment& env) -> ValuePtr {
        if (args.size() < min_a ||
            (max_a != (size_t)-1 && args.size() > max_a))
            throw RuntimeError(mname + "." + name + " expects " +
                               std::to_string(min_a) + "~" +
                               std::to_string(max_a) + " args, got " +
                               std::to_string(args.size()));
        return fn(args, env);
    };
    auto v = Value::make_none();
    v->type = ValueType::Function;
    v->fn_rep = fv;
    return v;
}

inline ValuePtr make_stdlib_fn(const stdlib::FnDecl& d, InterpFn fn) {
    const size_t min_a = static_cast<size_t>(d.interp_min);
    const size_t max_a =
        (d.interp_max == stdlib::kVariadicArity)
            ? static_cast<size_t>(-1)
            : static_cast<size_t>(d.interp_max);
    return make_stdlib_fn(d.module ? d.module : "",
                          d.name ? d.name : "", min_a, max_a, std::move(fn));
}

class StdModuleBuilder {
   public:
    StdModuleBuilder(const char* module,
                     std::unordered_map<std::string, ValuePtr>& std_modules)
        : StdModuleBuilder(module, std_modules, stdlib::module_decls(module)) {}

    // 允许显式传入声明行视图（测试或非全局表场景；行会被拷贝持有）
    StdModuleBuilder(const char* module,
                     std::unordered_map<std::string, ValuePtr>& std_modules,
                     stdlib::ModuleDecls decls)
        : module_(module ? module : ""),
          std_modules_(std_modules),
          mod_(Value::make_module()) {
        auto it = std_modules_.find(module_);
        if (it != std_modules_.end() && it->second &&
            it->second->type == ValueType::Module && it->second->module_rep)
            mod_ = it->second;  // 复用已有模块对象，保留此前写入的常量
        else
            mod_ = Value::make_module();
        if (decls.rows && decls.count > 0)
            rows_.assign(decls.rows, decls.rows + decls.count);
    }

    // 2 参实现（可访问 Environment&，如 game2d）
    void impl(const char* interp_entry, InterpFn fn) {
        if (!interp_entry || !*interp_entry || !fn)
            throw std::runtime_error("StdModuleBuilder: invalid impl entry");
        const std::string key(interp_entry);
        if (impls_.count(key))
            throw std::runtime_error("StdModuleBuilder: duplicate impl '" +
                                     key + "'");
        impls_[key] = std::move(fn);
    }

    // 1 参实现（忽略 Environment&，与既有模块 lambda 形态一致）
    void impl(const char* interp_entry,
              std::function<ValuePtr(const ValueVec&)> fn) {
        if (!fn)
            throw std::runtime_error("StdModuleBuilder: null impl function");
        impl(interp_entry,
             InterpFn([fn = std::move(fn)](const ValueVec& args,
                                          Environment&) -> ValuePtr {
                 return fn(args);
             }));
    }

    // 模块项表引用（供模块常量在 finish() 前写入；finish 不会清空它）
    std::unordered_map<std::string, ValuePtr>& module_rep() {
        return *mod_->module_rep;
    }

    void add_const(const char* name, ValuePtr v) {
        if (!name || !*name) throw std::runtime_error("StdModuleBuilder: empty const name");
        module_rep()[name] = std::move(v);
    }

    // 遍历本模块声明行生成 FunctionValue 并写入 module_rep，最后一次性写入 std_modules。
    void finish() {
        if (finished_)
            throw std::runtime_error("StdModuleBuilder: finish called twice");

        // 收集表内全部 interp_entry（含 EditorOnly/VtccOnly 行，允许但不强制为其绑 impl）
        std::unordered_set<std::string> table_entries;
        for (const auto& d : rows_) {
            if (d.interp_entry && *d.interp_entry)
                table_entries.insert(d.interp_entry);
        }
        for (const auto& kv : impls_) {
            if (!table_entries.count(kv.first))
                throw std::runtime_error(
                    "StdModuleBuilder: impl '" + kv.first +
                    "' has no declaration row in module '" + module_ + "'");
        }

        for (const auto& d : rows_) {
            if (d.flags & (stdlib::EditorOnly | stdlib::VtccOnly)) continue;
            const std::string entry =
                d.interp_entry ? d.interp_entry : std::string();
            auto it = impls_.find(entry);
            if (it == impls_.end())
                throw std::runtime_error(
                    "StdModuleBuilder: missing impl for '" + entry +
                    "' in module '" + module_ + "'");
            if (!d.name || !*d.name)
                throw std::runtime_error(
                    "StdModuleBuilder: row with empty name in module '" +
                    module_ + "'");
            module_rep()[d.name] = make_stdlib_fn(d, it->second);
        }

        // 模块键以 builder 构造时传入的 module 为准（text 模块为 "text"）
        std_modules_[module_] = mod_;
        finished_ = true;
    }

   private:
    std::string module_;  // std_modules 键 / 模块名（如 "text"）
    std::unordered_map<std::string, ValuePtr>& std_modules_;
    ValuePtr mod_;
    std::vector<stdlib::FnDecl> rows_;
    std::unordered_map<std::string, InterpFn> impls_;
    bool finished_ = false;
};

}  // namespace vortex

#endif  // VORTEX_STDLIB_REGISTER_H
