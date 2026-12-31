#include "interpreter.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
#include <sstream>
#include <thread>
#include <unordered_set>

#include "extdecimal.h"
#include "game2d_module.h"
#include "gui_module.h"
#include "lexer.h"
#include "log_module.h"
#include "pack.h"
#include "parser.h"
#include "suggest.h"
#include "thread_module.h"
#include "vortex_modules.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace vortex {

// ============ 随机数生成器（供 random 模块复用） ============
static std::mt19937& get_rng() {
    static std::mt19937 rng((unsigned)std::time(nullptr));
    return rng;
}

// 把可迭代容器展开为元素向量（供 for-in 与推导式复用）
static ValueVec gather_iterable(const ValuePtr& cont) {
    ValueVec elems;
    switch (cont->type) {
        case ValueType::List:
            for (auto& e : *cont->list_rep) elems.push_back(e);
            break;
        case ValueType::Tuple:
            for (auto& e : *cont->tuple_rep) elems.push_back(e);
            break;
        case ValueType::Str:
        case ValueType::UniStr:
            for (char c : cont->str_val)
                elems.push_back(Value::make_char((unsigned char)c));
            break;
        case ValueType::Set:
            for (auto& e : *cont->set_rep) elems.push_back(e);
            break;
        case ValueType::UndSet:
            for (auto& e : *cont->undset_rep) elems.push_back(e);
            break;
        case ValueType::Dict:
            for (auto& [k, v] : *cont->dict_rep) elems.push_back(k);
            break;
        case ValueType::Stack:
            for (auto& e : *cont->stack_rep) elems.push_back(e);
            break;
        case ValueType::Queue:
            for (auto& e : *cont->queue_rep) elems.push_back(e);
            break;
        default:
            throw RuntimeError("Cannot iterate over " + cont->type_name());
            break;
    }
    return elems;
}

// 解构展开：把右值按位置展开为元素序列（实例只展开字段，不展开方法）
static ValueVec unpack_values(const ValuePtr& v) {
    ValueVec elems;
    if (!v) throw RuntimeError("Cannot unpack none");
    switch (v->type) {
        case ValueType::Tuple:
            for (auto& e : *v->tuple_rep) elems.push_back(e);
            return elems;
        case ValueType::List:
            for (auto& e : *v->list_rep) elems.push_back(e);
            return elems;
        case ValueType::Pair:
            elems.push_back(v->pair_rep->first);
            elems.push_back(v->pair_rep->second);
            return elems;
        case ValueType::Instance: {
            // 字段沿父链由根到子依次展开（与实例构造时的初始化顺序一致）
            std::vector<ValuePtr> chain;  // 子 → 父
            auto cit = v->module_rep->find("__class__");
            for (ValuePtr c =
                     (cit != v->module_rep->end() ? cit->second : nullptr);
                 c && c->type == ValueType::Class;) {
                chain.push_back(c);
                auto bit = c->module_rep->find("__base__");
                c = (bit != c->module_rep->end()) ? bit->second : nullptr;
            }
            for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
                auto fit = (*it)->module_rep->find("__fields__");
                if (fit == (*it)->module_rep->end() ||
                    fit->second->type != ValueType::List)
                    continue;
                for (auto& fv : *fit->second->list_rep) {
                    auto vit = v->module_rep->find(fv->str_val);
                    if (vit != v->module_rep->end())
                        elems.push_back(vit->second);
                }
            }
            return elems;
        }
        default:
            throw RuntimeError("Cannot unpack value of type " + v->type_name());
    }
}

// type() 的类型名：class 实例 → 类名；元组 → auto_generated_class(元素类型,...)
static std::string value_type_desc(const ValuePtr& v) {
    if (!v) return "None";
    if (v->type == ValueType::Instance) {
        auto cit = v->module_rep->find("__class__");
        if (cit != v->module_rep->end() &&
            cit->second->type == ValueType::Class) {
            auto nit = cit->second->module_rep->find("__name__");
            if (nit != cit->second->module_rep->end() &&
                nit->second->type == ValueType::Str)
                return nit->second->str_val;
        }
        return "instance";
    }
    if (v->type == ValueType::Tuple) {
        std::string s = "auto_generated_class(";
        for (size_t i = 0; i < v->tuple_rep->size(); ++i) {
            if (i) s += ",";
            s += value_type_desc((*v->tuple_rep)[i]);
        }
        s += ")";
        return s;
    }
    return v->type_name();
}

// ============ Environment ============
void Environment::define(const std::string& name, ValuePtr value,
                         bool is_const) {
    aliases_.erase(name);
    vars_[name] = {std::move(value), is_const};
}
void Environment::define_alias(const std::string& name, Environment* target_env,
                               const std::string& target) {
    vars_.erase(name);
    aliases_[name] = {target_env, target};
}
Environment* Environment::owner_of(const std::string& name) {
    if (vars_.count(name) || aliases_.count(name)) return this;
    return parent_ ? parent_->owner_of(name) : nullptr;
}
bool Environment::has(const std::string& name) const {
    if (vars_.count(name) || aliases_.count(name)) return true;
    return parent_ ? parent_->has(name) : false;
}
ValuePtr& Environment::lookup(const std::string& name) {
    auto ai = aliases_.find(name);
    if (ai != aliases_.end())
        return ai->second.first->lookup(ai->second.second);
    auto it = vars_.find(name);
    if (it != vars_.end()) return it->second.first;
    if (parent_) return parent_->lookup(name);
    throw RuntimeError("Undefined variable: '" + name + "'" +
                       suggest::did_you_mean(name, all_names()));
}
void Environment::assign(const std::string& name, ValuePtr value) {
    auto ai = aliases_.find(name);
    if (ai != aliases_.end()) {
        ai->second.first->assign(ai->second.second, std::move(value));
        return;
    }
    auto it = vars_.find(name);
    if (it != vars_.end()) {
        if (it->second.second)
            throw RuntimeError("Cannot modify const variable: " + name);
        it->second.first = std::move(value);
        return;
    }
    if (parent_) return parent_->assign(name, std::move(value));
    throw RuntimeError("Undefined variable: '" + name + "'" +
                       suggest::did_you_mean(name, all_names()));
}
bool Environment::is_const(const std::string& name) const {
    auto ai = aliases_.find(name);
    if (ai != aliases_.end())
        return ai->second.first->is_const(ai->second.second);
    auto it = vars_.find(name);
    if (it != vars_.end()) return it->second.second;
    return parent_ ? parent_->is_const(name) : false;
}
void Environment::erase(const std::string& name) {
    if (aliases_.erase(name)) return;
    auto it = vars_.find(name);
    if (it != vars_.end()) {
        vars_.erase(it);
        return;
    }
    if (parent_) return parent_->erase(name);
    throw RuntimeError("Undefined variable: '" + name + "'" +
                       suggest::did_you_mean(name, all_names()));
}
void Environment::clear_all() {
    vars_.clear();
    aliases_.clear();
}
std::vector<std::string> Environment::locals() const {
    std::vector<std::string> r;
    for (auto& [k, v] : vars_) r.push_back(k);
    for (auto& [k, v] : aliases_) r.push_back(k);
    return r;
}
std::vector<std::string> Environment::all_names() const {
    std::vector<std::string> r;
    std::vector<const Environment*> chain;
    for (const Environment* e = this; e; e = e->parent_) chain.push_back(e);
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        for (auto& [k, v] : (*it)->vars_)
            r.push_back(k);  // 祖先→自身，优先外层
        for (auto& [k, v] : (*it)->aliases_) r.push_back(k);
    }
    return r;
}

// ============ Interpreter ============
static ValuePtr value_from_uint(unsigned long long v) {
    return Value::make_uint(v);
}

Environment*& Interpreter::current_env_ref() {
    static thread_local std::unordered_map<const Interpreter*, Environment*>
        slots;
    Environment*& env = slots[this];
    if (!env) env = &globals_;
    return env;
}

std::vector<std::unordered_map<std::string, ValuePtr>>&
Interpreter::kwarg_stack_ref() {
    static thread_local std::unordered_map<
        const Interpreter*,
        std::vector<std::unordered_map<std::string, ValuePtr>>>
        stacks;
    return stacks[this];
}

Interpreter::ExcState& Interpreter::cur_exc_ref() {
    static thread_local std::unordered_map<const Interpreter*, ExcState> values;
    return values[this];
}

Interpreter::Interpreter() {
    current_env_ref() = &globals_;
    init_builtins();
    init_modules();
    game2d::Game::bind_interpreter(this);
    // 绑定 thread 模块的全局解释器指针（gui 由编辑器经
    // gui_set_active_interpreter 注入）
    extern Interpreter* g_thread_active_interpreter;
    g_thread_active_interpreter = this;
}

void Interpreter::init_builtins() {
    // 内置函数以 FunctionValue 存放到 globals
    auto reg_builtin =
        [&](const std::string& name, size_t min_args, size_t max_args,
            std::function<ValuePtr(const ValueVec&, Environment&)> fn) {
            auto fv = std::make_shared<FunctionValue>();
            fv->name = name;
            fv->is_builtin = true;
            fv->builtin_fn = [fn, min_args, max_args, name](
                                 const ValueVec& args,
                                 Environment& env) -> ValuePtr {
                if (args.size() < min_args ||
                    (max_args != (size_t)-1 && args.size() > max_args)) {
                    throw RuntimeError("Function '" + name + "' expects " +
                                       std::to_string(min_args) + "~" +
                                       std::to_string(max_args) +
                                       " args, got " +
                                       std::to_string(args.size()));
                }
                return fn(args, env);
            };
            auto v = Value::make_none();
            v->type = ValueType::Function;
            v->fn_rep = fv;
            globals_.define(name, v, true);
        };

    // print
    reg_builtin("print", 0, (size_t)-1,
                [this](const ValueVec& args, Environment&) -> ValuePtr {
                    std::ostringstream oss;
                    for (size_t i = 0; i < args.size(); ++i) {
                        if (i) oss << " ";
                        oss << args[i]->to_string();
                    }
                    oss << "\n";
                    print_output(oss.str());
                    return Value::make_none();
                });

    // input
    reg_builtin("input", 0, 1,
                [this](const ValueVec& args, Environment&) -> ValuePtr {
                    std::string p = args.empty() ? "" : args[0]->to_string();
                    return Value::make_str(read_input(p));
                });

    // type conversion
    reg_builtin("int", 1, 1, [](const ValueVec& a, Environment&) {
        return value_to_int(a[0]);
    });
    reg_builtin("long", 1, 1, [](const ValueVec& a, Environment&) {
        return value_to_long(a[0]);
    });
    reg_builtin("uint", 1, 1, [](const ValueVec& a, Environment&) {
        return value_to_uint(a[0]);
    });
    reg_builtin("ulong", 1, 1, [](const ValueVec& a, Environment&) {
        return value_to_ulong(a[0]);
    });
    reg_builtin("float", 1, 1, [](const ValueVec& a, Environment&) {
        return value_to_float(a[0]);
    });
    reg_builtin("double", 1, 1, [](const ValueVec& a, Environment&) {
        return value_to_float(a[0]);
    });
    reg_builtin("bool", 1, 1, [](const ValueVec& a, Environment&) {
        return value_to_bool(a[0]);
    });
    reg_builtin("str", 1, 1, [](const ValueVec& a, Environment&) {
        return value_to_str(a[0]);
    });
    reg_builtin("unistr", 1, 1, [](const ValueVec& a, Environment&) {
        return value_to_unistr(a[0]);
    });
    reg_builtin("bin", 1, 1, [](const ValueVec& a, Environment&) {
        return value_to_bin(a[0]);
    });
    reg_builtin("char", 1, 1, [](const ValueVec& a, Environment&) {
        auto v = value_to_int(a[0]);
        return Value::make_char((int)v->int_val);
    });
    reg_builtin("unichar", 1, 1, [](const ValueVec& a, Environment&) {
        auto v = value_to_int(a[0]);
        return Value::make_unichar((int)v->int_val);
    });

    // format
    reg_builtin("format", 1, 2, [](const ValueVec& a, Environment&) {
        std::string spec = a.size() >= 2 ? a[1]->to_string() : "";
        return Value::make_str(format_value(a[0], spec));
    });

    // len
    reg_builtin("len", 1, 1, [](const ValueVec& a, Environment&) {
        auto& v = a[0];
        switch (v->type) {
            case ValueType::Str:
            case ValueType::UniStr:
                return value_from_uint(v->str_val.size());
            case ValueType::Bin:
                return value_from_uint(v->bin_val.size());
            case ValueType::List:
                return value_from_uint(v->list_rep->size());
            case ValueType::Stack:
                return value_from_uint(v->stack_rep->size());
            case ValueType::Queue:
                return value_from_uint(v->queue_rep->size());
            case ValueType::Set:
                return value_from_uint(v->set_rep->size());
            case ValueType::UndSet:
                return value_from_uint(v->undset_rep->size());
            case ValueType::Dict:
                return value_from_uint(v->dict_rep->size());
            case ValueType::Tuple:
                return value_from_uint(v->tuple_rep->size());
            default:
                throw RuntimeError("len() not applicable to " + v->type_name());
        }
    });

    // type
    reg_builtin("type", 1, 1, [](const ValueVec& a, Environment&) {
        return Value::make_str(value_type_desc(a[0]));
    });

    // 内建错误类型（构造器）：Error 基类 + 派生；Error("msg") 造出错误值
    for (const char* et :
         {"Error", "TypeError", "ValueError", "IndexError", "KeyError",
          "ZeroDivisionError", "NameError", "RuntimeError", "AssertionError",
          "SintaxError", "SyntaxError"}) {
        std::string etype = et;
        reg_builtin(etype, 0, 1, [etype](const ValueVec& a, Environment&) {
            return Value::make_error(
                etype, a.empty() ? std::string() : a[0]->to_string());
        });
    }

    // range
    reg_builtin("range", 2, 3, [](const ValueVec& a, Environment&) {
        long long start = value_to_int(a[0])->int_val;
        long long end = value_to_int(a[1])->int_val;
        long long step = 1;
        if (a.size() >= 3) step = value_to_int(a[2])->int_val;
        if (step == 0) throw RuntimeError("range step cannot be 0");
        auto lst = Value::make_list();
        if (step > 0)
            for (long long i = start; i < end; i += step)
                lst->list_rep->push_back(Value::make_int(i));
        else
            for (long long i = start; i > end; i += step)
                lst->list_rep->push_back(Value::make_int(i));
        return lst;
    });

    // isinstance: compare against the same display names used by type(), and
    // accept a base class for instances (the language supports single
    // inheritance).
    reg_builtin("isinstance", 2, 2, [](const ValueVec& a, Environment&) {
        std::string tname = a[1]->to_string();
        if (a[0]->type == ValueType::Instance) {
            auto cit = a[0]->module_rep->find("__class__");
            ValuePtr c = cit != a[0]->module_rep->end() ? cit->second : nullptr;
            while (c && c->type == ValueType::Class) {
                auto nit = c->module_rep->find("__name__");
                if (nit != c->module_rep->end() &&
                    nit->second->type == ValueType::Str &&
                    nit->second->str_val == tname)
                    return Value::make_bool(true);
                auto bit = c->module_rep->find("__base__");
                c = bit != c->module_rep->end() ? bit->second : nullptr;
            }
            return Value::make_bool(false);
        }
        return Value::make_bool(value_type_desc(a[0]) == tname);
    });

    // set literal helper
    reg_builtin("__set_literal__", 1, 1, [](const ValueVec& a, Environment&) {
        auto s = Value::make_set();
        auto& lst = *a[0]->list_rep;
        for (auto& e : lst) s->set_rep->insert(e);
        return s;
    });

    // 容器构造空函数：list/set/undset/dict/stack/queue/pair/tuple/make_pair/make_tuple
    reg_builtin("list", 0, 1, [](const ValueVec& a, Environment&) {
        if (a.empty()) return Value::make_list();
        auto r = Value::make_list();
        if (a[0]->type == ValueType::List) {
            for (auto& e : *a[0]->list_rep) r->list_rep->push_back(e);
        } else if (a[0]->type == ValueType::Str) {
            for (char c : a[0]->str_val)
                r->list_rep->push_back(Value::make_char((unsigned char)c));
        } else {
            r->list_rep->push_back(a[0]);
        }
        return r;
    });
    reg_builtin("sum", 1, 1, [](const ValueVec& a, Environment&) {
        auto to_real = [](const ValuePtr& v) -> double {
            return value_to_float(v)->float_val;
        };
        double s = 0;
        if (a[0]->type == ValueType::List) {
            for (auto& e : *a[0]->list_rep) s += to_real(e);
        } else if (a[0]->type == ValueType::Set) {
            for (auto& e : *a[0]->set_rep) s += to_real(e);
        } else {
            s = to_real(a[0]);
        }
        // 若存在浮点元素则返回浮点，否则返回整数
        return s == std::floor(s) ? Value::make_int((long long)s)
                                  : Value::make_float(s);
    });
    reg_builtin("prod", 1, 1, [](const ValueVec& a, Environment&) {
        auto to_real = [](const ValuePtr& v) -> double {
            return value_to_float(v)->float_val;
        };
        double p = 1;
        if (a[0]->type == ValueType::List) {
            for (auto& e : *a[0]->list_rep) p *= to_real(e);
        } else if (a[0]->type == ValueType::Set) {
            for (auto& e : *a[0]->set_rep) p *= to_real(e);
        } else {
            p = to_real(a[0]);
        }
        return p == std::floor(p) ? Value::make_int((long long)p)
                                  : Value::make_float(p);
    });
    reg_builtin("set", 0, 1, [](const ValueVec& a, Environment&) {
        auto r = Value::make_set();
        if (!a.empty()) {
            if (a[0]->type == ValueType::List)
                for (auto& e : *a[0]->list_rep) r->set_rep->insert(e);
            else if (a[0]->type == ValueType::Set)
                for (auto& e : *a[0]->set_rep) r->set_rep->insert(e);
        }
        return r;
    });
    reg_builtin("undset", 0, 1, [](const ValueVec& a, Environment&) {
        auto r = Value::make_undset();
        if (!a.empty()) {
            if (a[0]->type == ValueType::List)
                for (auto& e : *a[0]->list_rep) r->undset_rep->insert(e);
            else if (a[0]->type == ValueType::UndSet)
                for (auto& e : *a[0]->undset_rep) r->undset_rep->insert(e);
        }
        return r;
    });

    // ---------- 函数式内建 ----------
    auto invoke_fn = [this](const ValuePtr& f,
                            const ValueVec& args) -> ValuePtr {
        if (f->type != ValueType::Function || !f->fn_rep)
            throw RuntimeError("Expected a function");
        auto& fv = f->fn_rep;
        if (fv->is_builtin) return fv->builtin_fn(args, *current_env_ref());
        return call_user_function(fv.get(), args);
    };
    // all(iterable)
    reg_builtin("all", 1, 1, [](const ValueVec& a, Environment&) {
        for (auto& e : gather_iterable(a[0]))
            if (!e->truthy()) return Value::make_bool(false);
        return Value::make_bool(true);
    });
    // any(iterable)
    reg_builtin("any", 1, 1, [](const ValueVec& a, Environment&) {
        for (auto& e : gather_iterable(a[0]))
            if (e->truthy()) return Value::make_bool(true);
        return Value::make_bool(false);
    });
    // sorted(iterable [, reverse])
    reg_builtin("sorted", 1, 2, [](const ValueVec& a, Environment&) {
        auto elems = gather_iterable(a[0]);
        bool rev = a.size() >= 2 && a[1]->truthy();
        std::stable_sort(elems.begin(), elems.end(),
                         [](const ValuePtr& x, const ValuePtr& y) {
                             return value_to_float(x)->float_val <
                                    value_to_float(y)->float_val;
                         });
        if (rev) std::reverse(elems.begin(), elems.end());
        auto r = Value::make_list();
        for (auto& e : elems) r->list_rep->push_back(e);
        return r;
    });
    // enumerate(iterable [, start=0]) -> list of (index, value) pairs
    reg_builtin("enumerate", 1, 2, [](const ValueVec& a, Environment&) {
        long long start = a.size() >= 2 ? value_to_int(a[1])->int_val : 0;
        auto elems = gather_iterable(a[0]);
        auto r = Value::make_list();
        long long i = start;
        for (auto& e : elems)
            r->list_rep->push_back(Value::make_pair(Value::make_int(i++), e));
        return r;
    });
    // zip(a, b, ...) -> list of (elem_a, elem_b, ...) pairs
    reg_builtin("zip", 1, (size_t)-1, [](const ValueVec& a, Environment&) {
        std::vector<ValueVec> cols;
        size_t minlen = (size_t)-1;
        for (auto& c : a) {
            cols.push_back(gather_iterable(c));
            if (cols.back().size() < minlen) minlen = cols.back().size();
        }
        if (minlen == (size_t)-1) minlen = 0;
        auto r = Value::make_list();
        for (size_t i = 0; i < minlen; ++i) {
            ValueVec tup;
            for (auto& c : cols) tup.push_back(c[i]);
            r->list_rep->push_back(Value::make_tuple(tup));
        }
        return r;
    });
    // map(fn, iterable)
    reg_builtin("map", 2, 2,
                [this, invoke_fn](const ValueVec& a, Environment& env) {
                    auto elems = gather_iterable(a[1]);
                    auto r = Value::make_list();
                    for (auto& e : elems)
                        r->list_rep->push_back(invoke_fn(a[0], {e}));
                    return r;
                });
    // filter(fn, iterable)
    reg_builtin("filter", 2, 2,
                [this, invoke_fn](const ValueVec& a, Environment& env) {
                    auto elems = gather_iterable(a[1]);
                    auto r = Value::make_list();
                    for (auto& e : elems)
                        if (invoke_fn(a[0], {e})->truthy())
                            r->list_rep->push_back(e);
                    return r;
                });
    // reduce(fn, iterable [, init])
    reg_builtin(
        "reduce", 2, 3, [this, invoke_fn](const ValueVec& a, Environment& env) {
            auto elems = gather_iterable(a[1]);
            size_t i = 0;
            ValuePtr acc;
            if (a.size() >= 3) {
                acc = a[2];
            } else {
                if (elems.empty())
                    throw RuntimeError(
                        "reduce of empty sequence with no initial value");
                acc = elems[0];
                i = 1;
            }
            for (; i < elems.size(); ++i)
                acc = invoke_fn(a[0], {acc, elems[i]});
            return acc;
        });

    reg_builtin("dict", 0, 1, [](const ValueVec& a, Environment&) {
        auto r = Value::make_dict();
        if (!a.empty() && a[0]->type == ValueType::List) {
            for (auto& e : *a[0]->list_rep) {
                if (e->type == ValueType::Tuple && e->tuple_rep->size() == 2) {
                    (*r->dict_rep)[(*e->tuple_rep)[0]] = (*e->tuple_rep)[1];
                } else if (e->type == ValueType::Pair) {
                    (*r->dict_rep)[e->pair_rep->first] = e->pair_rep->second;
                }
            }
        }
        return r;
    });
    reg_builtin("stack", 0, 1, [](const ValueVec& a, Environment&) {
        auto r = Value::make_stack();
        if (!a.empty() && a[0]->type == ValueType::List) {
            for (auto& e : *a[0]->list_rep) r->stack_rep->push_back(e);
        }
        return r;
    });
    reg_builtin("queue", 0, 1, [](const ValueVec& a, Environment&) {
        auto r = Value::make_queue();
        if (!a.empty() && a[0]->type == ValueType::List) {
            for (auto& e : *a[0]->list_rep) r->queue_rep->push_back(e);
        }
        return r;
    });
    reg_builtin("pair", 2, 2, [](const ValueVec& a, Environment&) {
        return Value::make_pair(a[0], a[1]);
    });
    reg_builtin("make_pair", 2, 2, [](const ValueVec& a, Environment&) {
        return Value::make_pair(a[0], a[1]);
    });
    reg_builtin("tuple", 0, 1, [](const ValueVec& a, Environment&) {
        if (a.empty()) return Value::make_tuple({});
        if (a[0]->type == ValueType::List)
            return Value::make_tuple(std::vector<ValuePtr>(
                a[0]->list_rep->begin(), a[0]->list_rep->end()));
        return Value::make_tuple(ValueVec{a[0]});
    });
    reg_builtin(
        "make_tuple", 0, (size_t)-1,
        [](const ValueVec& a, Environment&) { return Value::make_tuple(a); });
}

// 手动实现 strptime：将字符串按 fmt 解析进 std::tm。
// 不依赖 std::get_time（MinGW 对其支持有限），健壮且可移植。
static bool util_strptime(const std::string& s, const std::string& fmt,
                          std::tm& t) {
    static const char* dow_full[] = {"Sunday",    "Monday",   "Tuesday",
                                     "Wednesday", "Thursday", "Friday",
                                     "Saturday"};
    static const char* dow_abbr[] = {"Sun", "Mon", "Tue", "Wed",
                                     "Thu", "Fri", "Sat"};
    static const char* mon_full[] = {
        "January", "February", "March",     "April",   "May",      "June",
        "July",    "August",   "September", "October", "November", "December"};
    static const char* mon_abbr[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                     "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    static const char* am_names[] = {"AM", "PM"};
    size_t i = 0;
    // 依次尝试两组名称（全称/简称），返回是否匹配
    auto match_names = [&](const char* const* full, const char* const* abbr,
                           int n, int& out) -> bool {
        for (int k = 0; k < n; ++k) {
            for (int pass = 0; pass < 2; ++pass) {
                const char* w = pass == 0 ? full[k] : abbr[k];
                size_t len = std::strlen(w);
                if (len == 0 || i + len > s.size()) continue;
                bool ok = true;
                for (size_t x = 0; x < len; ++x)
                    if ((s[i + x] | 32) != (w[x] | 32)) {
                        ok = false;
                        break;
                    }
                if (ok) {
                    i += len;
                    out = k;
                    return true;
                }
            }
        }
        return false;
    };
    auto skip_ws = [&] {
        while (i < s.size() && std::isspace((unsigned char)s[i])) ++i;
    };
    auto num = [&](size_t width, int& out) -> bool {
        int v = 0, cnt = 0;
        while (i < s.size() && std::isdigit((unsigned char)s[i]) &&
               cnt < (int)width) {
            v = v * 10 + (s[i] - '0');
            ++i;
            ++cnt;
        }
        if (cnt == 0) return false;
        out = v;
        return true;
    };
    for (size_t j = 0; j < fmt.size(); ++j) {
        if (fmt[j] == '%' && j + 1 < fmt.size()) {
            char c = fmt[++j];
            int v;
            if (c == '%') {
                if (i < s.size() && s[i] == '%')
                    ++i;
                else
                    return false;
            } else if (c == 'Y') {
                if (!num(4, v)) return false;
                t.tm_year = v - 1900;
            } else if (c == 'y') {
                if (!num(2, v)) return false;
                t.tm_year = (v < 69 ? 2000 : 1900) + v - 1900;
            } else if (c == 'm') {
                if (!num(2, v)) return false;
                t.tm_mon = v - 1;
            } else if (c == 'd' || c == 'e') {
                if (!num(2, v)) return false;
                t.tm_mday = v;
            } else if (c == 'H') {
                if (!num(2, v)) return false;
                t.tm_hour = v;
            } else if (c == 'I') {
                if (!num(2, v)) return false;
                t.tm_hour = v % 12;
            } else if (c == 'M') {
                if (!num(2, v)) return false;
                t.tm_min = v;
            } else if (c == 'S') {
                if (!num(2, v)) return false;
                t.tm_sec = v;
            } else if (c == 'j') {
                if (!num(3, v)) return false;
                t.tm_yday = v - 1;
            } else if (c == 'p') {
                int k = 0;
                bool ok = false;
                for (; k < 2; ++k) {
                    const char* w = am_names[k];
                    size_t len = std::strlen(w);
                    if (len && i + len <= s.size() &&
                        (s[i] | 32) == (w[0] | 32) &&  // 起点一致
                        (s[i + len - 1] | 32) == (w[len - 1] | 32)) {
                        // 全字比较
                        bool e = true;
                        for (size_t x = 0; x < len; ++x)
                            if ((s[i + x] | 32) != (w[x] | 32)) {
                                e = false;
                                break;
                            }
                        if (e) {
                            i += len;
                            ok = true;
                            break;
                        }
                    }
                }
                if (!ok) return false;
                if (k == 1) t.tm_hour += 12;
            } else if (c == 'a' || c == 'A') {
                if (!match_names(dow_full, dow_abbr, 7, v)) return false;
            } else if (c == 'b' || c == 'B' || c == 'h') {
                if (!match_names(mon_full, mon_abbr, 12, v)) return false;
                t.tm_mon = v;
            } else { /* 未知指令：跳过对应字段以保持兼容 */
            }
        } else {
            if (std::isspace((unsigned char)fmt[j])) {
                skip_ws();
                continue;
            }
            if (i >= s.size() || s[i] != fmt[j]) return false;
            ++i;
        }
    }
    return true;
}

void Interpreter::init_modules() {
    // 构造标准库模块：math / time / random
    // 模块函数注册辅助（带参数个数校验）
    auto mk_fn = [](const std::string& mname, const std::string& name,
                    size_t min_a, size_t max_a,
                    std::function<ValuePtr(const ValueVec&)> fn) {
        auto fv = std::make_shared<FunctionValue>();
        fv->name = name;
        fv->is_builtin = true;
        fv->builtin_fn = [mname, name, min_a, max_a, fn](
                             const ValueVec& args, Environment&) -> ValuePtr {
            if (args.size() < min_a ||
                (max_a != (size_t)-1 && args.size() > max_a))
                throw RuntimeError(mname + "." + name + " expects " +
                                   std::to_string(min_a) + "~" +
                                   std::to_string(max_a) + " args, got " +
                                   std::to_string(args.size()));
            return fn(args);
        };
        auto v = Value::make_none();
        v->type = ValueType::Function;
        v->fn_rep = fv;
        return v;
    };
    auto D = [](const ValuePtr& v) -> double {
        return value_to_float(v)->float_val;
    };
    auto L = [](const ValuePtr& v) -> long long {
        return value_to_int(v)->int_val;
    };

    // ================= math =================
    {
        auto mod = Value::make_module();
        auto& u = *mod->module_rep;
        auto add_const = [&](const std::string& n, double v) {
            u[n] = Value::make_float(v);
        };
        auto add = [&](const std::string& n, size_t a0, size_t a1,
                       std::function<ValuePtr(const ValueVec&)> f) {
            u[n] = mk_fn("math", n, a0, a1, std::move(f));
        };
        add_const(
            "pi",
            3.141592653589793238462643383279502884197169399375105820974944);
        add_const(
            "e",
            2.718281828459045235360287471352662497757247093699959574966967);
        add_const(
            "tau",
            6.283185307179586476925286766559005768394338798750211641949888);
        add_const(
            "phi",
            1.618033988749894848204586834365638117720309179805762862135448);
        add_const(
            "sqrt2",
            1.414213562373095048801688724209698078569671875376948073176680);
        add_const(
            "ln2",
            0.693147180559945309417232121458176568075500134360255254120680);
        add_const("inf", HUGE_VAL);
        add_const("nan", NAN);
        add("sqrt", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::sqrt(D(a[0])));
        });
        add("cbrt", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::cbrt(D(a[0])));
        });
        add("pow", 2, 2, [&](const ValueVec& a) {
            return Value::make_float(std::pow(D(a[0]), D(a[1])));
        });
        add("exp", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::exp(D(a[0])));
        });
        add("log", 1, 2, [&](const ValueVec& a) {
            double x = D(a[0]);
            double base = a.size() >= 2 ? D(a[1]) : std::exp(1.0);
            return Value::make_float(std::log(x) / std::log(base));
        });
        add("log2", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::log2(D(a[0])));
        });
        add("log10", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::log10(D(a[0])));
        });
        add("log1p", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::log1p(D(a[0])));
        });
        add("expm1", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::expm1(D(a[0])));
        });
        add("erf", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::erf(D(a[0])));
        });
        add("gamma", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::tgamma(D(a[0])));
        });
        add("lgamma", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::lgamma(D(a[0])));
        });
        add("sin", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::sin(D(a[0])));
        });
        add("cos", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::cos(D(a[0])));
        });
        add("tan", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::tan(D(a[0])));
        });
        add("asin", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::asin(D(a[0])));
        });
        add("acos", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::acos(D(a[0])));
        });
        add("atan", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::atan(D(a[0])));
        });
        add("atan2", 2, 2, [&](const ValueVec& a) {
            return Value::make_float(std::atan2(D(a[0]), D(a[1])));
        });
        add("sinh", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::sinh(D(a[0])));
        });
        add("cosh", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::cosh(D(a[0])));
        });
        add("tanh", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::tanh(D(a[0])));
        });
        add("asinh", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::asinh(D(a[0])));
        });
        add("acosh", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::acosh(D(a[0])));
        });
        add("atanh", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::atanh(D(a[0])));
        });
        add("hypot", 2, 2, [&](const ValueVec& a) {
            return Value::make_float(std::hypot(D(a[0]), D(a[1])));
        });
        add("floor", 1, 1, [&](const ValueVec& a) {
            return Value::make_int((long long)std::floor(D(a[0])));
        });
        add("ceil", 1, 1, [&](const ValueVec& a) {
            return Value::make_int((long long)std::ceil(D(a[0])));
        });
        add("trunc", 1, 1, [&](const ValueVec& a) {
            return Value::make_int((long long)std::trunc(D(a[0])));
        });
        add("round", 1, 2, [&](const ValueVec& a) {
            double x = D(a[0]);
            long long nd = a.size() >= 2 ? L(a[1]) : 0;
            double p = std::pow(10.0, (double)nd);
            return Value::make_float(std::round(x * p) / p);
        });
        add("fmod", 2, 2, [&](const ValueVec& a) {
            return Value::make_float(std::fmod(D(a[0]), D(a[1])));
        });
        add("fabs", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(std::fabs(D(a[0])));
        });
        add("fmin", 2, 2, [&](const ValueVec& a) {
            return Value::make_float(std::fmin(D(a[0]), D(a[1])));
        });
        add("fmax", 2, 2, [&](const ValueVec& a) {
            return Value::make_float(std::fmax(D(a[0]), D(a[1])));
        });
        add("abs", 1, 1, [&](const ValueVec& a) {
            if (a[0]->type == ValueType::Float)
                return Value::make_float(std::fabs(D(a[0])));
            return Value::make_int(std::llabs((long long)L(a[0])));
        });
        add("min", 2, 2, [&](const ValueVec& a) {
            bool f = a[0]->type == ValueType::Float ||
                     a[1]->type == ValueType::Float;
            if (f) return Value::make_float(std::fmin(D(a[0]), D(a[1])));
            return Value::make_int(
                std::min((long long)L(a[0]), (long long)L(a[1])));
        });
        add("max", 2, 2, [&](const ValueVec& a) {
            bool f = a[0]->type == ValueType::Float ||
                     a[1]->type == ValueType::Float;
            if (f) return Value::make_float(std::fmax(D(a[0]), D(a[1])));
            return Value::make_int(
                std::max((long long)L(a[0]), (long long)L(a[1])));
        });
        add("comb", 2, 2, [&](const ValueVec& a) {
            long long n = L(a[0]), k = L(a[1]);
            if (k < 0 || k > n) return Value::make_int(0);
            if (k > n - k) k = n - k;
            long long r = 1;
            for (long long i = 0; i < k; ++i) r = r * (n - i) / (i + 1);
            return Value::make_int(r);
        });
        add("perm", 2, 2, [&](const ValueVec& a) {
            long long n = L(a[0]), k = L(a[1]);
            if (k < 0 || k > n) return Value::make_int(0);
            long long r = 1;
            for (long long i = 0; i < k; ++i) r *= (n - i);
            return Value::make_int(r);
        });
        add("radians", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(D(a[0]) *
                                     (3.14159265358979323846 / 180.0));
        });
        add("degrees", 1, 1, [&](const ValueVec& a) {
            return Value::make_float(D(a[0]) *
                                     (180.0 / 3.14159265358979323846));
        });
        add("copysign", 2, 2, [&](const ValueVec& a) {
            return Value::make_float(std::copysign(D(a[0]), D(a[1])));
        });
        add("remainder", 2, 2, [&](const ValueVec& a) {
            return Value::make_float(std::remainder(D(a[0]), D(a[1])));
        });
        add("factorial", 1, 1, [&](const ValueVec& a) {
            long long n = L(a[0]);
            if (n < 0) throw RuntimeError("math.factorial: negative argument");
            long long r = 1;
            for (long long i = 2; i <= n; ++i) r *= i;
            return Value::make_int(r);
        });
        add("isqrt", 1, 1, [&](const ValueVec& a) {
            long long n = L(a[0]);
            if (n < 0) throw RuntimeError("math.isqrt: negative argument");
            long long r = (long long)std::sqrt((double)n);
            while ((r + 1) * (r + 1) <= n) ++r;
            while (r * r > n) --r;
            return Value::make_int(r);
        });
        // Integer fast exponentiation (square-and-multiply); overflow wraps as
        // two's complement.
        add("ipow", 2, 2, [&](const ValueVec& a) {
            long long base = L(a[0]);
            long long exp = L(a[1]);
            if (exp < 0)
                throw RuntimeError("math.ipow: negative exponent",
                                   "ValueError");
            unsigned long long b = (unsigned long long)base;
            unsigned long long r = 1ULL;
            while (exp > 0) {
                if (exp & 1LL) r *= b;
                b *= b;
                exp >>= 1;
            }
            return Value::make_int((long long)r);
        });
        // Euclid's algorithm on absolute values; gcd(0, 0) == 0.
        add("gcd", 2, 2, [&](const ValueVec& a) {
            long long xv = L(a[0]), yv = L(a[1]);
            unsigned long long x =
                xv < 0 ? 0ULL - (unsigned long long)xv : (unsigned long long)xv;
            unsigned long long y =
                yv < 0 ? 0ULL - (unsigned long long)yv : (unsigned long long)yv;
            while (y != 0) {
                unsigned long long t = x % y;
                x = y;
                y = t;
            }
            return Value::make_int((long long)x);
        });
        // lcm(a, b) = |a / gcd(a, b) * b|; lcm with 0 is 0.
        add("lcm", 2, 2, [&](const ValueVec& a) {
            long long x = L(a[0]), y = L(a[1]);
            if (x == 0 || y == 0) return Value::make_int(0);
            unsigned long long ax =
                x < 0 ? 0ULL - (unsigned long long)x : (unsigned long long)x;
            unsigned long long ay =
                y < 0 ? 0ULL - (unsigned long long)y : (unsigned long long)y;
            unsigned long long ga = ax, gb = ay;
            while (gb != 0) {
                unsigned long long t = ga % gb;
                ga = gb;
                gb = t;
            }
            return Value::make_int((long long)((ax / ga) * ay));
        });
        add("isinf", 1, 1, [&](const ValueVec& a) {
            return Value::make_int(std::isinf(D(a[0])) ? 1 : 0);
        });
        add("isnan", 1, 1, [&](const ValueVec& a) {
            return Value::make_int(std::isnan(D(a[0])) ? 1 : 0);
        });
        add("isfinite", 1, 1, [&](const ValueVec& a) {
            return Value::make_int(std::isfinite(D(a[0])) ? 1 : 0);
        });
        // isclose(a, b[, rel_tol=1e-9 [, abs_tol=0]]) —— 参考 Python
        // math.isclose
        add("isclose", 2, 4, [&](const ValueVec& a) {
            double x = D(a[0]), y = D(a[1]);
            double rel_tol = a.size() >= 3 ? D(a[2]) : 1e-9;
            double abs_tol = a.size() >= 4 ? D(a[3]) : 0.0;
            if (rel_tol < 0.0) rel_tol = 0.0;
            if (abs_tol < 0.0) abs_tol = 0.0;
            const double diff = std::fabs(x - y);
            const double mx = (std::max)(std::fabs(x), std::fabs(y));
            return Value::make_int(
                diff <= (std::max)(rel_tol * mx, abs_tol) ? 1 : 0);
        });
        std_modules_["math"] = mod;
    }

    // ================= time =================
    {
        auto mod = Value::make_module();
        auto& u = *mod->module_rep;
        auto add = [&](const std::string& n, size_t a0, size_t a1,
                       std::function<ValuePtr(const ValueVec&)> f) {
            u[n] = mk_fn("time", n, a0, a1, std::move(f));
        };
        auto tm_to_tuple = [](const std::tm& t) {
            std::vector<ValuePtr> items(9);
            items[0] = Value::make_int(t.tm_year + 1900);
            items[1] = Value::make_int(t.tm_mon + 1);
            items[2] = Value::make_int(t.tm_mday);
            items[3] = Value::make_int(t.tm_hour);
            items[4] = Value::make_int(t.tm_min);
            items[5] = Value::make_int(t.tm_sec);
            items[6] = Value::make_int((t.tm_wday + 6) % 7);
            items[7] = Value::make_int(t.tm_yday + 1);
            items[8] = Value::make_int(0);
            return Value::make_tuple(items);
        };
        // 用于 strptime 的解析（解析结果经 mktime 规范化）
        u["TIME_UTC"] = Value::make_int(0);
        add("time", 0, 0, [&](const ValueVec&) {
            return Value::make_float(
                std::chrono::duration<double>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count());
        });
        add("sleep", 1, 1, [&](const ValueVec& a) {
            std::this_thread::sleep_for(std::chrono::duration<double>(D(a[0])));
            return Value::make_none();
        });
        add("gmtime", 0, 1, [&](const ValueVec& a) {
            double ts =
                a.empty()
                    ? std::chrono::duration<double>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count()
                    : D(a[0]);
            std::time_t t = (std::time_t)ts;
            return tm_to_tuple(*std::gmtime(&t));
        });
        add("localtime", 0, 1, [&](const ValueVec& a) {
            double ts =
                a.empty()
                    ? std::chrono::duration<double>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count()
                    : D(a[0]);
            std::time_t t = (std::time_t)ts;
            return tm_to_tuple(*std::localtime(&t));
        });
        add("mktime", 1, 1, [&](const ValueVec& a) {
            auto& tr = *a[0]->tuple_rep;
            std::tm t;
            std::memset(&t, 0, sizeof(t));
            t.tm_year = (int)L(tr[0]) - 1900;
            t.tm_mon = (int)L(tr[1]) - 1;
            t.tm_mday = (int)L(tr[2]);
            t.tm_hour = (int)L(tr[3]);
            t.tm_min = (int)L(tr[4]);
            t.tm_sec = (int)L(tr[5]);
            return Value::make_float((double)std::mktime(&t));
        });
        add("strftime", 2, 2, [&](const ValueVec& a) {
            std::string fmt = a[0]->str_val;
            auto& tr = *a[1]->tuple_rep;
            std::tm t;
            std::memset(&t, 0, sizeof(t));
            t.tm_year = (int)L(tr[0]) - 1900;
            t.tm_mon = (int)L(tr[1]) - 1;
            t.tm_mday = (int)L(tr[2]);
            t.tm_hour = (int)L(tr[3]);
            t.tm_min = (int)L(tr[4]);
            t.tm_sec = (int)L(tr[5]);
            std::mktime(&t);  // 规范化并计算 weekday/yearday
            char buf[256];
            std::strftime(buf, sizeof(buf), fmt.c_str(), &t);
            return Value::make_str(buf);
        });
        add("strptime", 2, 2, [&](const ValueVec& a) {
            std::string s = a[0]->str_val, fmt = a[1]->str_val;
            std::tm t;
            std::memset(&t, 0, sizeof(t));
            if (!util_strptime(s, fmt, t))
                throw RuntimeError("time.strptime: unable to parse '" + s +
                                   "' with format '" + fmt + "'");
            std::time_t tt = std::mktime(&t);  // 规范化并计算 weekday/yearday
            if (tt != (std::time_t)-1) {
                std::tm* p = std::localtime(&tt);
                if (!p)
                    throw RuntimeError(
                        "time.strptime: cannot resolve parsed time");
                return tm_to_tuple(*p);
            }
            // 日期字段不完整（如仅解析时间）导致 mktime 无法表示：
            // 直接采用解析字段，缺失字段置合理默认值
            if (t.tm_mon < 0) t.tm_mon = 0;
            if (t.tm_mday < 1) t.tm_mday = 1;
            return tm_to_tuple(t);
        });
        // 性能计数器
        static std::chrono::steady_clock::time_point counter_start =
            std::chrono::steady_clock::now();
        add("counter", 0, 0, [&](const ValueVec&) {
            return Value::make_float(
                std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                              counter_start)
                    .count());
        });
        add("reset_counter", 0, 0, [&](const ValueVec&) {
            counter_start = std::chrono::steady_clock::now();
            return Value::make_none();
        });
        add("process_time", 0, 0, [&](const ValueVec&) {
            return Value::make_float((double)std::clock() / CLOCKS_PER_SEC);
        });
        std_modules_["time"] = mod;
    }

    // ================= random =================
    {
        auto mod = Value::make_module();
        auto& u = *mod->module_rep;
        auto add = [&](const std::string& n, size_t a0, size_t a1,
                       std::function<ValuePtr(const ValueVec&)> f) {
            u[n] = mk_fn("random", n, a0, a1, std::move(f));
        };
        auto to_list = [](const ValuePtr& v) -> std::vector<ValuePtr> {
            return {v->list_rep->begin(), v->list_rep->end()};
        };
        u["DEFAULT_SEED"] = Value::make_uint(
            (unsigned)std::time(nullptr));  // 自动：基于系统时间
        add("seed", 1, 1, [&](const ValueVec& a) {
            get_rng().seed(
                (std::mt19937::result_type)value_to_uint(a[0])->uint_val);
            return Value::make_none();
        });
        add("getstate", 0, 0, [&](const ValueVec&) {
            std::ostringstream oss;
            oss << get_rng();
            return Value::make_str(oss.str());
        });
        add("setstate", 1, 1, [&](const ValueVec& a) {
            std::istringstream iss(a[0]->str_val);
            iss >> get_rng();
            return Value::make_none();
        });
        add("random", 0, 0, [&](const ValueVec&) {
            std::uniform_real_distribution<> d(0.0, 1.0);
            return Value::make_float(d(get_rng()));
        });
        add("uniform", 2, 2, [&](const ValueVec& a) {
            std::uniform_real_distribution<> d(D(a[0]), D(a[1]));
            return Value::make_float(d(get_rng()));
        });
        add("randint", 2, 2, [&](const ValueVec& a) {
            long long lo = L(a[0]), hi = L(a[1]);
            std::uniform_int_distribution<long long> d(lo, hi);
            return Value::make_int(d(get_rng()));
        });
        add("getrandbits", 1, 1, [&](const ValueVec& a) {
            long long k = L(a[0]);
            if (k < 0) throw RuntimeError("random.getrandbits: negative k");
            if (k > 63) k = 63;
            std::uniform_real_distribution<> d(0.0, 1.0);
            double r = d(get_rng());
            return Value::make_int((long long)(r * std::ldexp(1.0, (int)k)));
        });
        add("randrange", 2, 3, [&](const ValueVec& a) {
            long long start = L(a[0]), stop = L(a[1]),
                      step = a.size() >= 3 ? L(a[2]) : 1;
            long long n = (stop - start + step - 1) / step;
            std::uniform_int_distribution<long long> d(0, n - 1);
            return Value::make_int(start + d(get_rng()) * step);
        });
        add("choice", 1, 1, [&](const ValueVec& a) {
            auto vec = to_list(a[0]);
            if (vec.empty()) throw RuntimeError("random.choice of empty list");
            std::uniform_int_distribution<size_t> d(0, vec.size() - 1);
            return vec[d(get_rng())];
        });
        add("choices", 1, 3, [&](const ValueVec& a) {
            auto pop = to_list(a[0]);
            bool weighted = a.size() >= 2 && a[1]->type != ValueType::None;
            std::vector<double> w;
            if (weighted) {
                auto& vr = *a[1]->list_rep;
                for (auto& e : vr) w.push_back(D(e));
            }
            long long k = a.size() >= 3 ? L(a[2]) : 1;
            auto r = Value::make_list();
            std::discrete_distribution<size_t> dd(w.begin(), w.end());
            if (weighted) {
                for (long long i = 0; i < k; ++i)
                    r->list_rep->push_back(pop[dd(get_rng())]);
            } else {
                std::uniform_int_distribution<size_t> d(0, pop.size() - 1);
                for (long long i = 0; i < k; ++i)
                    r->list_rep->push_back(pop[d(get_rng())]);
            }
            return r;
        });
        add("shuffle", 1, 1, [&](const ValueVec& a) {
            auto vec = to_list(a[0]);
            std::shuffle(vec.begin(), vec.end(), get_rng());
            auto& L = *a[0]->list_rep;
            auto it = L.begin();
            for (auto& e : vec) {
                *it = e;
                ++it;
            }
            return Value::make_none();
        });
        add("sample", 2, 2, [&](const ValueVec& a) {
            auto pop = to_list(a[0]);
            long long k = L(a[1]);
            std::shuffle(pop.begin(), pop.end(), get_rng());
            auto r = Value::make_list();
            for (long long i = 0; i < k && i < (long long)pop.size(); ++i)
                r->list_rep->push_back(pop[i]);
            return r;
        });
        add("gauss", 2, 2, [&](const ValueVec& a) {
            std::normal_distribution<> d(D(a[0]), D(a[1]));
            return Value::make_float(d(get_rng()));
        });
        add("normalvariate", 2, 2, [&](const ValueVec& a) {
            std::normal_distribution<> d(D(a[0]), D(a[1]));
            return Value::make_float(d(get_rng()));
        });
        add("expovariate", 1, 1, [&](const ValueVec& a) {
            std::exponential_distribution<> d(D(a[0]));
            return Value::make_float(d(get_rng()));
        });
        add("triangular", 2, 3, [&](const ValueVec& a) {
            double lo = D(a[0]), hi = D(a[1]);
            double mode = a.size() >= 3 ? D(a[2]) : (lo + hi) / 2.0;
            if (hi <= lo)
                throw RuntimeError("random.triangular: high must be > low");
            double r =
                std::uniform_real_distribution<double>(0.0, 1.0)(get_rng());
            double c = (mode - lo) / (hi - lo);
            double x =
                (r < c) ? lo + std::sqrt(r * c) * (hi - lo)
                        : mode + (hi - mode) *
                                     (1.0 - std::sqrt((1.0 - r) / (1.0 - c)));
            return Value::make_float(x);
        });
        std_modules_["random"] = mod;
    }

    // ================= 扩展模块：game2d / render3d =================
    register_extension_modules(std_modules_);
}

bool Interpreter::is_builtin(const std::string&) const {
    return false;
}  // not used

// ============ Scope management ============
Environment* Interpreter::enter_scope() {
    auto env = new Environment(current_env_ref());
    current_env_ref() = env;
    return env;
}
void Interpreter::leave_scope() {
    Environment* old = current_env_ref();
    if (old->parent()) current_env_ref() = old->parent();
    delete old;
}

// ============ Run ============
void Interpreter::set_source_for_errors(const std::string& path,
                                        const std::string& src) {
    err_path_ = path;
    err_lines_ = split_source_lines(src);
}

std::string Interpreter::format_error(
    const std::string& msg, const std::vector<std::string>& trace, int line,
    int col) const {
    // 与词法/语法错误共用同一 file:line:col: error: + caret 格式
    std::string out = format_diagnostic(err_path_, line > 0 ? line : cur_line_,
                                        line > 0 ? col : cur_col_, msg,
                                        err_lines_);
    // 调用栈：由内向外逐帧 "at fn (file:line)"
    for (const auto& f : trace) out += "  " + f + "\n";
    return out;
}

// ---- 调用帧 ----
std::vector<Interpreter::CallFrame>& Interpreter::frames_ref() {
    static thread_local std::unordered_map<const Interpreter*,
                                           std::vector<CallFrame>>
        frames;
    return frames[this];
}

void Interpreter::push_frame(const std::string& fn) {
    frames_ref().push_back(CallFrame{fn, cur_line_, cur_col_});
}

void Interpreter::pop_frame() {
    auto& f = frames_ref();
    if (!f.empty()) f.pop_back();
}

std::vector<std::string> Interpreter::snapshot_frames() {
    std::vector<std::string> out;
    const auto& frames = frames_ref();
    out.reserve(frames.size());
    for (auto it = frames.rbegin(); it != frames.rend(); ++it) {
        std::ostringstream oss;
        oss << "at " << (it->fn.empty() ? "<anonymous>" : it->fn) << " ("
            << (err_path_.empty() ? "<script>" : err_path_) << ":" << it->line
            << ")";
        out.push_back(oss.str());
    }
    return out;
}

ValuePtr Interpreter::run(const Program& program) {
    ValuePtr last = Value::make_none();
    try {
        // 预扫描顶层 extdef 声明，支持"先调用后声明"（与编译器端一致）
        for (auto& s : program.stmts) {
            if (s->kind == StmtKind::ExtDef)
                extdefs_[static_cast<const ExtDefStmt*>(s.get())->name] =
                    static_cast<const ExtDefStmt*>(s.get());
        }
        for (auto& s : program.stmts) {
            auto cs = execute(s.get());
            if (cs.type == CtrlFlow::Return)
                return cs.value ? cs.value : Value::make_none();
        }
    } catch (RuntimeError& e) {
        // 未捕获的运行时错误：诊断统一走 stderr，并让调用方拿到非零退出码
        had_runtime_error_ = true;
        std::string text = format_error(e.what(), e.trace(), e.origin_line(),
                                        e.origin_col());
        std::fflush(stdout);  // 让 stderr 诊断排在已产生的 stdout 之后
        std::fputs(text.c_str(), stderr);
        std::fflush(stderr);
        return Value::make_none();
    }
    return last;
}

ControlSignal Interpreter::execute(const Stmt* stmt) {
    if (!stmt) return {};
    if (stmt->line > 0) {
        cur_line_ = stmt->line;
        cur_col_ = stmt->col;
    }
    switch (stmt->kind) {
        case StmtKind::VarDecl:
            return exec_var_decl(static_cast<const VarDeclStmt*>(stmt));
        case StmtKind::ConstDecl:
            return exec_const_decl(static_cast<const ConstDeclStmt*>(stmt));
        case StmtKind::Assign: {
            auto a = static_cast<const AssignStmt*>(stmt);
            evaluate(a->assign.get());
            return {};
        }
        case StmtKind::ExprStmt: {
            auto s = static_cast<const ExprStmt*>(stmt);
            evaluate(s->expr.get());
            return {};
        }
        case StmtKind::Block: {
            auto s = static_cast<const BlockStmt*>(stmt);
            return execute_block(s->stmts);
        }
        case StmtKind::If:
            return exec_if(static_cast<const IfStmt*>(stmt));
        case StmtKind::ForIn:
            return exec_for(static_cast<const ForInStmt*>(stmt));
        case StmtKind::While:
            return exec_while(static_cast<const WhileStmt*>(stmt));
        case StmtKind::Break: {
            ControlSignal c;
            c.type = CtrlFlow::Break;
            return c;
        }
        case StmtKind::Continue: {
            ControlSignal c;
            c.type = CtrlFlow::Continue;
            return c;
        }
        case StmtKind::Return: {
            auto s = static_cast<const ReturnStmt*>(stmt);
            ControlSignal c;
            c.type = CtrlFlow::Return;
            c.value = s->value ? evaluate(s->value.get()) : Value::make_none();
            return c;
        }
        case StmtKind::Del:
            return exec_del(static_cast<const DelStmt*>(stmt));
        case StmtKind::GlobalDecl: {
            auto* gd = static_cast<const GlobalDeclStmt*>(stmt);
            Environment* root = current_env_ref();
            while (root && root->parent()) root = root->parent();
            Environment* function_scope = current_env_ref();
            if (function_scope != root) {
                while (function_scope->parent() &&
                       !function_scope->is_function_scope())
                    function_scope = function_scope->parent();
            }
            for (const auto& name : gd->names) {
                if (!root || !root->has(name))
                    throw RuntimeError("Undefined global variable: '" + name +
                                       "'");
                if (function_scope != root)
                    function_scope->define_alias(name, root, name);
            }
            return {};
        }
        case StmtKind::FunctionDef:
            return exec_function_def(static_cast<const FunctionDefStmt*>(stmt));
        case StmtKind::Import:
            return exec_import(static_cast<const ImportStmt*>(stmt));
        case StmtKind::TryCatch:
            return exec_try(static_cast<const TryCatchStmt*>(stmt));
        case StmtKind::Raise:
            return exec_raise(static_cast<const RaiseStmt*>(stmt));
        case StmtKind::ClassDecl:
            return exec_class(static_cast<const ClassDeclStmt*>(stmt));
        case StmtKind::OperatorDecl:
            return exec_operator_decl(
                static_cast<const OperatorDeclStmt*>(stmt));
        case StmtKind::ExtDef:
            return exec_extdef(static_cast<const ExtDefStmt*>(stmt));
        case StmtKind::Assert: {
            auto s = static_cast<const AssertStmt*>(stmt);
            ValuePtr c = evaluate(s->cond.get());
            if (!c->truthy()) {
                std::string msg = s->message
                                      ? evaluate(s->message.get())->to_string()
                                      : "assertion failed";
                throw RuntimeError("Assertion failed: " + msg);
            }
            return {};
        }
        case StmtKind::Match: {
            auto* m = static_cast<const MatchStmt*>(stmt);
            ValuePtr subj = evaluate(m->subject.get());
            Environment scope(current_env_ref());
            Environment* saved = current_env_ref();
            current_env_ref() = &scope;
            for (auto& cs : m->cases) {
                bool hit;
                if (!cs.pattern) {
                    hit = true;  // default / 通配
                } else if (cs.pattern->kind == ExprKind::Identifier) {
                    // 绑定模式：匹配任意，绑定到 subj
                    auto* id =
                        static_cast<const IdentifierExpr*>(cs.pattern.get());
                    scope.define(id->name, subj, false);
                    hit = true;
                } else {
                    ValuePtr pv = evaluate(cs.pattern.get());
                    hit = value_eq(subj, pv);
                }
                if (hit) {
                    ControlSignal c2 = execute_block(cs.body->stmts);
                    current_env_ref() = saved;
                    return c2;
                }
            }
            current_env_ref() = saved;
            return {};
        }
    }
    return {};
}

ControlSignal Interpreter::execute_block(const std::vector<StmtPtr>& stmts) {
    Environment* saved_env = current_env_ref();
    Environment new_scope(current_env_ref());
    current_env_ref() = &new_scope;
    ControlSignal cs;
    for (auto& s : stmts) {
        cs = execute(s.get());
        if (cs.type != CtrlFlow::None) break;
    }
    current_env_ref() = saved_env;
    return cs;
}

ControlSignal Interpreter::exec_var_decl(const VarDeclStmt* s) {
    // 解构绑定：auto [a, b, c] = 表达式;
    if (s->destructuring) {
        ValuePtr v = evaluate(s->unpack_init.get());
        ValueVec elems = unpack_values(v);
        if (elems.size() != s->names.size())
            throw RuntimeError("Cannot unpack " + std::to_string(elems.size()) +
                               " value(s) into " +
                               std::to_string(s->names.size()) + " name(s)");
        for (size_t i = 0; i < s->names.size(); ++i)
            current_env_ref()->define(s->names[i].first, elems[i], false);
        return {};
    }
    std::string tname = s->type ? s->type->base_name : "object";
    for (size_t idx = 0; idx < s->names.size(); ++idx) {
        auto& name = s->names[idx].first;
        auto& init = s->names[idx].second;
        char sigil = idx < s->sigils.size() ? s->sigils[idx] : 0;
        if (sigil == '~') {
            // Reference alias: all reads/writes of `name` go to the target
            // variable.
            if (!init || init->kind != ExprKind::Identifier)
                throw RuntimeError("reference variable '" + name +
                                   "' requires a variable initializer");
            const std::string& target =
                static_cast<const IdentifierExpr*>(init.get())->name;
            Environment* owner = current_env_ref()->owner_of(target);
            if (!owner)
                throw RuntimeError("Undefined variable: '" + target + "'");
            current_env_ref()->define_alias(name, owner, target);
            continue;
        }
        if (sigil == '@') {
            // Address variable: holds the address of another variable; use
            // `~name` to access it.
            if (!init)
                throw RuntimeError("address variable '" + name +
                                   "' requires an initializer");
            ValuePtr adr;
            if (init->kind == ExprKind::Identifier) {
                const std::string& target =
                    static_cast<const IdentifierExpr*>(init.get())->name;
                Environment* owner = current_env_ref()->owner_of(target);
                if (!owner)
                    throw RuntimeError("Undefined variable: '" + target + "'");
                adr = Value::make_adr(target, owner);
            } else {
                adr = evaluate(init.get());
                if (adr->type != ValueType::MemAdr)
                    throw RuntimeError(
                        "address variable '" + name +
                        "' requires a variable or memory address");
            }
            current_env_ref()->define(name, adr, false);
            continue;
        }
        ValuePtr v;
        if (init) {
            v = evaluate(init.get());
            // `dict d = [(k, v), ...]` converts a pair/tuple list directly.
            if (tname == "dict" && v->type == ValueType::List) {
                auto d = Value::make_dict();
                for (auto& e : *v->list_rep) {
                    if (e->type == ValueType::Pair) {
                        (*d->dict_rep)[e->pair_rep->first] =
                            e->pair_rep->second;
                    } else if (e->type == ValueType::Tuple &&
                               e->tuple_rep->size() == 2) {
                        (*d->dict_rep)[(*e->tuple_rep)[0]] =
                            (*e->tuple_rep)[1];
                    } else {
                        throw RuntimeError(
                            "dict initializer requires (key, value) pairs");
                    }
                }
                v = d;
            }
        } else {
            // 默认构造
            if (tname == "int" || tname == "short" || tname == "long" ||
                tname == "char" || tname == "unichar")
                v = Value::make_int(0);
            else if (tname == "uint" || tname == "ushort" || tname == "ulong")
                v = Value::make_uint(0);
            else if (tname == "float" || tname == "double")
                v = Value::make_float(0.0);
            else if (tname == "bool")
                v = Value::make_bool(false);
            else if (tname == "str" || tname == "unistr")
                v = Value::make_str("");
            else if (tname == "bin")
                v = Value::make_bin({});
            else if (tname == "list")
                v = Value::make_list();
            else if (tname == "stack")
                v = Value::make_stack();
            else if (tname == "queue")
                v = Value::make_queue();
            else if (tname == "set")
                v = Value::make_set();
            else if (tname == "undset")
                v = Value::make_undset();
            else if (tname == "dict")
                v = Value::make_dict();
            else if (tname == "tuple")
                v = Value::make_tuple({});
            else if (tname == "pair")
                v = Value::make_pair(Value::make_none(), Value::make_none());
            else if (tname == "extfloat")
                v = Value::make_ext("0");
            else
                v = Value::make_none();
        }
        current_env_ref()->define(name, v, false);
    }
    return {};
}
ControlSignal Interpreter::exec_const_decl(const ConstDeclStmt* s) {
    ValuePtr v = evaluate(s->value.get());
    current_env_ref()->define(s->name, v, true);
    return {};
}
ControlSignal Interpreter::exec_if(const IfStmt* s) {
    ValuePtr c = evaluate(s->cond.get());
    if (c->truthy()) return execute_block(s->then_body->stmts);
    for (auto& e : s->elif_list) {
        ValuePtr ce = evaluate(e.cond.get());
        if (ce->truthy()) return execute_block(e.body->stmts);
    }
    if (s->else_body) return execute_block(s->else_body->stmts);
    return {};
}
ControlSignal Interpreter::exec_for(const ForInStmt* s) {
    ValuePtr cont = evaluate(s->container.get());
    ValueVec elems;
    if (cont->type == ValueType::List) {
        for (auto& e : *cont->list_rep) elems.push_back(e);
    } else if (cont->type == ValueType::Tuple) {
        for (auto& e : *cont->tuple_rep) elems.push_back(e);
    } else if (cont->type == ValueType::Str ||
               cont->type == ValueType::UniStr) {
        for (char c : cont->str_val)
            elems.push_back(Value::make_char((unsigned char)c));
    } else if (cont->type == ValueType::Set) {
        for (auto& e : *cont->set_rep) elems.push_back(e);
    } else if (cont->type == ValueType::UndSet) {
        for (auto& e : *cont->undset_rep) elems.push_back(e);
    } else if (cont->type == ValueType::Dict) {
        for (auto& [k, v] : *cont->dict_rep) elems.push_back(k);
    } else if (cont->type == ValueType::Stack) {
        for (auto& e : *cont->stack_rep) elems.push_back(e);
    } else if (cont->type == ValueType::Queue) {
        for (auto& e : *cont->queue_rep) elems.push_back(e);
    } else {
        throw RuntimeError("Cannot iterate over " + cont->type_name());
    }
    Environment* saved_env = current_env_ref();
    Environment scope(current_env_ref());
    current_env_ref() = &scope;
    for (auto& e : elems) {
        scope.define(s->var, e, false);
        ControlSignal cs = execute_block(s->body->stmts);
        if (cs.type == CtrlFlow::Break) break;
        if (cs.type == CtrlFlow::Return) {
            current_env_ref() = saved_env;
            return cs;
        }
    }
    current_env_ref() = saved_env;
    return {};
}
ControlSignal Interpreter::exec_while(const WhileStmt* s) {
    while (true) {
        ValuePtr c = evaluate(s->cond.get());
        if (!c->truthy()) break;
        ControlSignal cs = execute_block(s->body->stmts);
        if (cs.type == CtrlFlow::Break) break;
        if (cs.type == CtrlFlow::Return) return cs;
    }
    return {};
}
ControlSignal Interpreter::exec_del(const DelStmt* s) {
    if (s->delete_all) {
        current_env_ref()->clear_all();
        return {};
    }
    for (auto& t : s->targets) {
        if (t->kind == ExprKind::Identifier) {
            auto id = static_cast<const IdentifierExpr*>(t.get());
            current_env_ref()->erase(id->name);
        } else if (t->kind == ExprKind::UnaryOp &&
                   static_cast<const UnaryOpExpr&>(*t).op == "~") {
            // del ~ptr：把指向的值置空
            auto operand = static_cast<const UnaryOpExpr&>(*t).operand.get();
            auto adr = evaluate(operand);
            if (adr->type != ValueType::MemAdr)
                throw RuntimeError("del ~ requires memadr");
            if (adr->adr_rep->env)
                adr->adr_rep->env->assign(adr->adr_rep->var_name,
                                          Value::make_none());
        }
    }
    return {};
}
ControlSignal Interpreter::exec_function_def(const FunctionDefStmt* s) {
    auto fv = std::make_shared<FunctionValue>();
    fv->name = s->name;
    fv->is_builtin = false;
    fv->def = s;
    for (auto& p : s->params) {
        fv->param_names.push_back(p->name);
        fv->default_args.push_back(
            p->default_value ? evaluate(p->default_value.get()) : nullptr);
        if (p->is_vararg) fv->has_vararg = true;
    }
    auto v = Value::make_none();
    v->type = ValueType::Function;
    v->fn_rep = fv;
    current_env_ref()->define(s->name, v, false);
    return {};
}

// 操作数类型名：class 实例 → 类名（取自类对象的 __name__）；其余 → 内建类型名
static std::string op_type_name(const ValuePtr& v) {
    if (!v) return "none";
    if (v->type == ValueType::Instance) {
        auto cit = v->module_rep->find("__class__");
        if (cit != v->module_rep->end() &&
            cit->second->type == ValueType::Class) {
            auto nit = cit->second->module_rep->find("__name__");
            if (nit != cit->second->module_rep->end() &&
                nit->second->type == ValueType::Str)
                return nit->second->str_val;
        }
        return "instance";
    }
    return v->type_name();
}

// Canonical operand type name for overload keys: `double` and `float` values
// are indistinguishable at runtime, so both spellings share one overload slot.
static std::string canon_op_type(const std::string& t) {
    return t == "double" ? "float" : t;
}

// 重载表 key：形如 "op#form#T" / "op#form#T#U"
//   form: 'p' 前缀 / 's' 后缀 / 'b' 二元 / 'x' 方括号
static std::string op_key(const std::string& op, const std::string& lt,
                          const std::string& rt, char form) {
    std::string k = op;
    k += '#';
    k += form;
    k += '#';
    k += canon_op_type(lt);
    if (form == 'b' || form == 'x') {
        k += '#';
        k += canon_op_type(rt);
    }
    return k;
}

ControlSignal Interpreter::exec_class(const ClassDeclStmt* s) {
    // class 对象：module_rep 存方法表（名→FunctionValue），隐藏键 __fields__
    // 存字段名列表
    auto cv = Value::make_module();
    cv->type = ValueType::Class;
    auto& tab = *cv->module_rep;
    // 方法表
    for (auto& m : s->methods) {
        auto fv = std::make_shared<FunctionValue>();
        fv->name = m->name;
        fv->is_builtin = false;
        fv->def = m.get();  // def 指针指向 Program 内节点（运行期间保活）
        for (auto& p : m->params) {
            fv->param_names.push_back(p->name);
            fv->default_args.push_back(
                p->default_value ? evaluate(p->default_value.get()) : nullptr);
            if (p->is_vararg) fv->has_vararg = true;
        }
        auto fnv = Value::make_none();
        fnv->type = ValueType::Function;
        fnv->fn_rep = fv;
        tab[m->name] = fnv;
    }
    // 字段名列表（构造时初始化默认值）
    auto fl = Value::make_list();
    for (auto& f : s->fields) fl->list_rep->push_back(Value::make_str(f.name));
    tab["__fields__"] = fl;
    // 父类：解析并挂到 __base__（单继承，父链查找用）
    if (!s->parent.empty()) {
        if (!current_env_ref()->has(s->parent))
            throw RuntimeError("Unknown parent class '" + s->parent +
                               "' (in class " + s->name + ")");
        ValuePtr base = current_env_ref()->lookup(s->parent);
        if (base->type != ValueType::Class)
            throw RuntimeError("'" + s->parent + "' is not a class (in class " +
                               s->name + ")");
        // 环检测：沿父链上溯，若回到自身则说明存在继承环
        for (ValuePtr c = base; c && c->type == ValueType::Class;) {
            if (c == cv)
                throw RuntimeError("Class inheritance cycle detected: " +
                                   s->name);
            auto bit = c->module_rep->find("__base__");
            c = (bit != c->module_rep->end()) ? bit->second : ValuePtr();
        }
        tab["__base__"] = base;
    }
    // 类名（供 operator 类型匹配与父链回退使用）
    tab["__name__"] = Value::make_str(s->name);
    // 注册 class 名
    current_env_ref()->define(s->name, cv, false);
    classes_[s->name] = cv;
    return {};
}

// ---- operator 重载：登记、查找与调用 ----
ControlSignal Interpreter::exec_operator_decl(const OperatorDeclStmt* s) {
    OpOverload ov;
    ov.decl = s;
    ov.env = current_env_ref();
    ov.priority = s->priority;
    op_overloads_[op_key(s->op, s->left_type, s->right_type, s->form)] = ov;
    return {};
}

// ---- 外部 C 函数（Lib-O3）----
ControlSignal Interpreter::exec_extdef(const ExtDefStmt* s) {
    extdefs_[s->name] = s;
    return {};
}

// 动态调用外部 C 函数：按声明签名构造实参，返回值转回 Vortex 值
// Windows 用 LoadLibraryA/GetProcAddress，POSIX 用 dlopen/dlsym；
// 库路径查找顺序（module_base_ 优先，再 cwd/系统路径）与错误信息两端一致。
ValuePtr Interpreter::call_extern(const ExtDefStmt* ed, const CallExpr* e) {
    if (e->args.size() != ed->params.size())
        throw RuntimeError("extdef '" + ed->name + "' expects " +
                           std::to_string(ed->params.size()) + " args, got " +
                           std::to_string(e->args.size()));
    // 加载库（相对路径先按脚本目录再按 cwd）；空 lib 用宿主进程
    auto load_lib = [&](const std::string& p) -> void* {
        auto it = ext_handles_.find(p);
        if (it != ext_handles_.end() && it->second != nullptr)
            return it->second;
#ifdef _WIN32
        void* h = (void*)LoadLibraryA(p.c_str());
#else
        void* h = dlopen(p.c_str(), RTLD_NOW);
#endif
        // 只缓存成功句柄，失败路径下次仍可重试（例如库后被放置到位）
        if (h) ext_handles_[p] = h;
        return h;
    };
    void* handle = nullptr;
    if (!ed->lib.empty()) {
        if (!module_base_.empty())
            handle = load_lib(module_base_ + "/" + ed->lib);
        if (!handle) handle = load_lib(ed->lib);
    } else {
#ifdef _WIN32
        handle = (void*)GetModuleHandleA(nullptr);
#else
        handle = dlopen(nullptr, RTLD_NOW);
#endif
    }
    if (!handle)
        throw RuntimeError("extdef '" + ed->name + "': cannot load library '" +
                           ed->lib + "'");
#ifdef _WIN32
    void* fp = (void*)GetProcAddress((HMODULE)handle, ed->name.c_str());
#else
    void* fp = dlsym(handle, ed->name.c_str());
#endif
    if (!fp)
        throw RuntimeError("extdef '" + ed->name + "': symbol not found in '" +
                           ed->lib + "'");

    // Evaluate all arguments first and keep them alive for the whole call:
    // cstr arguments hold raw pointers into these strings, and reusing one
    // temporary per iteration would free the previous one too early.
    std::vector<ValuePtr> arg_values;
    arg_values.reserve(e->args.size());
    for (auto& arg : e->args) arg_values.push_back(evaluate(arg.get()));

    // 构造 GPR 实参（最多 4 个）；cdouble 形参不支持
    long long a[4] = {0, 0, 0, 0};
    std::vector<std::string> keep;  // 保活由非 str 转换来的 C 字符串
    keep.reserve(e->args.size());
    for (size_t i = 0; i < e->args.size(); ++i) {
        const std::string& pt = ed->params[i].first;
        const ValuePtr& v = arg_values[i];
        if (i >= 4)
            throw RuntimeError("extdef '" + ed->name +
                               "': interpreter supports at most 4 parameters");
        if (pt == "cint" || pt == "cuint") {
            a[i] = value_to_int(v)->int_val;
        } else if (pt == "clong" || pt == "culong") {
            a[i] = value_to_long(v)->int_val;
        } else if (pt == "cstr") {
            if (v->type == ValueType::Str)
                a[i] = (long long)(uintptr_t)v->str_val.c_str();
            else {
                keep.push_back(v->to_string());
                a[i] = (long long)(uintptr_t)keep.back().c_str();
            }
        } else if (pt == "cptr") {
            a[i] = value_to_long(v)->int_val;
        } else if (pt == "cdouble") {
            throw RuntimeError(
                "extdef '" + ed->name +
                "': interpreter does not support 'cdouble' parameters");
        } else {
            throw RuntimeError("extdef '" + ed->name + "': unknown C type '" +
                               pt + "'");
        }
    }

    // x64 统一调用约定：多余寄存器实参被忽略；cdouble 返回值走 XMM
    using GprFn = long long (*)(long long, long long, long long, long long);
    using DblFn = double (*)(long long, long long, long long, long long);
    const std::string& rt = ed->ret_type;
    if (rt == "cdouble")
        return Value::make_float(((DblFn)(void*)fp)(a[0], a[1], a[2], a[3]));
    long long r = ((GprFn)(void*)fp)(a[0], a[1], a[2], a[3]);
    if (rt == "cint")
        return Value::make_int((long long)(int32_t)(r & 0xffffffffLL));
    if (rt == "cuint")
        return Value::make_int((long long)(uint32_t)(r & 0xffffffffULL));
    if (rt == "clong" || rt == "culong") return Value::make_int(r);
    if (rt == "cstr") {
        const char* p = (const char*)(uintptr_t)r;
        return Value::make_str(p ? p : "");
    }
    // cptr：指针按整型返回
    return Value::make_int(r);
}

// 查重载：先精确匹配 (左类型, 右类型)，再沿左/右操作数的类父链回退；
// 同类候选中优先级数字最小的胜出（同优先级先声明者优先）。
const Interpreter::OpOverload* Interpreter::find_operator(const std::string& op,
                                                          const std::string& lt,
                                                          const std::string& rt,
                                                          char form) const {
    const OpOverload* best = nullptr;
    auto consider = [&](const std::string& a, const std::string& b) {
        auto it = op_overloads_.find(op_key(op, a, b, form));
        if (it == op_overloads_.end()) return;
        if (!best || it->second.priority < best->priority) best = &it->second;
    };
    consider(lt, rt);
    auto chain_of = [&](const std::string& cls) {
        std::vector<std::string> out;
        auto it = classes_.find(cls);
        while (it != classes_.end()) {
            out.push_back(it->first);
            auto bit = it->second->module_rep->find("__base__");
            if (bit == it->second->module_rep->end() ||
                bit->second->type != ValueType::Class)
                break;
            auto nit = bit->second->module_rep->find("__name__");
            if (nit == bit->second->module_rep->end() ||
                nit->second->type != ValueType::Str)
                break;
            it = classes_.find(nit->second->str_val);
        }
        return out;
    };
    auto lc = chain_of(lt);
    for (size_t i = 1; i < lc.size(); ++i) consider(lc[i], rt);
    auto rc = chain_of(rt);
    for (size_t i = 1; i < rc.size(); ++i) consider(lt, rc[i]);
    return best;
}

ValuePtr Interpreter::call_operator(const OpOverload& ov, const ValuePtr& l,
                                    const ValuePtr& r, Environment* lval_env,
                                    const std::string& lval_name) {
    const OperatorDeclStmt* od = ov.decl;
    if (!od) throw RuntimeError("operator body not available");
    // 运算符重载体也是一次调用：同样压帧，错误信息里能看到 "at operator+(...)"
    push_frame("operator" + od->op);
    try {
        ValuePtr v = call_operator_body(ov, l, r, lval_env, lval_name);
        pop_frame();
        return v;
    } catch (RuntimeError& e) {
        if (!e.has_trace()) {
            e.set_trace(snapshot_frames());
            e.set_origin(cur_line_, cur_col_);
        }
        pop_frame();
        throw;
    } catch (...) {
        pop_frame();
        throw;
    }
}

ValuePtr Interpreter::call_operator_body(const OpOverload& ov,
                                         const ValuePtr& l,
                                         const ValuePtr& r,
                                         Environment* lval_env,
                                         const std::string& lval_name) {
    const OperatorDeclStmt* od = ov.decl;
    if (!od) throw RuntimeError("operator body not available");
    // Run the body in the scope where it was declared (for operators imported
    // from a module this is the module's globals, so class/global names
    // resolve).
    Environment* saved = current_env_ref();
    Environment scope(ov.env ? ov.env : current_env_ref());
    current_env_ref() = &scope;
    // A postfix operator mutates its operand in place, so bind the operand name
    // as a reference alias to the caller's variable when one was supplied.
    if (od->form == 's' && lval_env && !lval_name.empty())
        scope.define_alias(od->left_name, lval_env, lval_name);
    else
        scope.define(od->left_name, l, false);
    if ((od->form == 'b' || od->form == 'x') && r)
        scope.define(od->right_name, r, false);
    ControlSignal cs;
    try {
        for (auto& st : od->body->stmts) {
            cs = execute(st.get());
            if (cs.type != CtrlFlow::None) break;
        }
    } catch (...) {
        current_env_ref() = saved;
        throw;
    }
    current_env_ref() = saved;
    if (cs.type == CtrlFlow::Return && cs.value) return cs.value;
    return Value::make_none();
}

void Interpreter::register_extra_module(const std::string& name, ValuePtr mod) {
    std_modules_[name] = std::move(mod);
}

// Parse + run one module source text in a fresh sub-interpreter.
// `keep` (package mode) or `single_holder` (single-module mode) owns it
// afterwards.
ValuePtr Interpreter::build_module_from_source(
    const std::string& module, const std::string& src,
    const std::string& module_dir,
    std::vector<std::unique_ptr<Interpreter>>* keep,
    std::unique_ptr<Interpreter>* single_holder,
    const std::string& package_archive) {
    auto sub = std::make_unique<Interpreter>();
    // Nested imports resolve relative to the module that declares them, so a
    // module pulled in by another module finds its own sibling modules.
    sub->set_module_path(module_dir.empty() ? module_base_ : module_dir);
    // Modules packaged in a .vtp resolve their own imports against that
    // archive.
    sub->package_archive_ = package_archive;

    // 解析并持久保命在 sub 中（否则函数 def 指针悬空）
    vortex::Lexer lexer(src);
    auto toks = lexer.tokenize();
    if (!lexer.errors().empty())
        throw RuntimeError("Module '" + module + "': " + lexer.errors()[0]);
    vortex::Parser parser(toks);
    std::unique_ptr<vortex::Program> up = parser.parse_program();
    if (!up || !parser.errors().empty()) {
        std::string e =
            parser.errors().empty() ? "parse failed" : parser.errors()[0];
        throw RuntimeError("Module '" + module + "': " + e);
    }
    sub->held_prog_ = std::shared_ptr<vortex::Program>(std::move(up));

    std::vector<std::string> before = sub->globals().locals();
    std::unordered_set<std::string> beforeSet(before.begin(), before.end());
    sub->run(*sub->held_prog_);

    // Operator overloads and class registrations declared by the module must be
    // visible to the importing script. Instances returned from the module are
    // then usable with the operators the module defines (e.g. `a + b`), instead
    // of falling back to numeric promotion and failing on 'instance'.
    for (const auto& entry : sub->op_overloads_)
        op_overloads_[entry.first] = entry.second;
    for (const auto& entry : sub->classes_)
        classes_[entry.first] = entry.second;

    auto mod = Value::make_module();
    auto& rep = *mod->module_rep;
    Environment* sub_globals = &sub->globals();
    for (const auto& name : sub->globals().locals()) {
        if (beforeSet.count(name)) continue;            // 跳过内建
        if (!name.empty() && name[0] == '_') continue;  // 私有符号
        ValuePtr v = sub->globals().lookup(name);
        // 顶层函数：包装成绑定“模块
        // globals”为父作用域的调用，使模块内互调/模块全局可解析
        if (v->type == ValueType::Function && v->fn_rep && v->fn_rep->def) {
            auto fv = std::make_shared<FunctionValue>();
            fv->name = name;
            fv->is_builtin = true;
            auto defptr = v->fn_rep->def;
            fv->builtin_fn = [this, sub_globals, defptr](const ValueVec& a,
                                                         Environment&) {
                return this->call_user_function_with_env(defptr, a,
                                                         sub_globals);
            };
            auto wv = Value::make_none();
            wv->type = ValueType::Function;
            wv->fn_rep = fv;
            rep[name] = wv;
        } else {
            rep[name] = v;
        }
    }
    if (keep)
        keep->push_back(std::move(sub));
    else if (single_holder)
        *single_holder = std::move(sub);
    return mod;
}

// `import pkg` where pkg.vtp contains several .vt files (a library package).
// The package becomes a namespace module: pkg.<file>.<function>().
ValuePtr Interpreter::try_load_package_module(const std::string& module) {
    auto join = [](const std::string& dir, const std::string& f) {
        if (dir.empty()) return f;
        char c = dir.back();
        return dir + ((c == '/' || c == '\\') ? "" : "/") + f;
    };
    std::vector<std::string> candidates;
    candidates.push_back(join(module_base_, module + ".vtp"));
    candidates.push_back(module + ".vtp");
    candidates.push_back(
        join(join(module_base_, "vt_modules"), module + ".vtp"));
    candidates.push_back(join("vt_modules", module + ".vtp"));

    std::vector<pack::Entry> entries;
    std::string err;
    for (const auto& path : candidates) {
        std::vector<unsigned char> probe;
        if (!pack::read_file(path, probe, err)) continue;
        if (!pack::read_entries(path, entries, err)) continue;
        // A package holding `<module>.vt` is a plain single module: let
        // load_user_module handle it through find_module_source.
        bool plain = false;
        for (auto& e : entries)
            if (e.name == module + ".vt") plain = true;
        if (plain) return nullptr;

        auto mod = Value::make_module();
        auto& rep = *mod->module_rep;
        bool any = false;
        for (auto& e : entries) {
            const std::string& nm = e.name;
            if (nm.size() < 3) continue;
            if (nm.compare(nm.size() - 3, 3, ".vt") != 0) continue;
            std::string base = nm.substr(0, nm.size() - 3);
            size_t slash = base.find_last_of("/\\");
            if (slash != std::string::npos) base = base.substr(slash + 1);
            std::string src(e.data.begin(), e.data.end());
            if (src.empty() || src.back() != '\n') src.push_back('\n');
            rep[base] =
                build_module_from_source(module + "." + base, src, module_base_,
                                         &package_subs_, nullptr, path);
            any = true;
        }
        if (!any) return nullptr;
        std_modules_[module] = mod;
        return mod;
    }
    return nullptr;
}

ValuePtr Interpreter::load_user_module(const std::string& module) {
    // 已加载 → 直接返回（防重复执行/防环）
    if (auto it = user_modules_.find(module); it != user_modules_.end()) {
        auto mid = std_modules_.find(module);
        if (mid != std_modules_.end()) return mid->second;
    }
    if (auto cached = std_modules_.find(module); cached != std_modules_.end())
        return cached->second;

    // Running inside a packaged library: sibling modules live in the same .vtp,
    // so look there before touching the filesystem.
    if (!package_archive_.empty()) {
        std::vector<unsigned char> entry;
        std::string packErr;
        if (pack::read_entry(package_archive_, module + ".vt", entry,
                             packErr)) {
            std::string src(entry.begin(), entry.end());
            if (src.empty() || src.back() != '\n') src.push_back('\n');
            std::unique_ptr<Interpreter> sub;
            auto mod = build_module_from_source(
                module, src, module_base_, nullptr, &sub, package_archive_);
            user_modules_[module] = std::move(sub);
            return mod;
        }
    }

    // Package namespace (`pkg.vtp` containing a.vt, b.vt, ...)
    if (ValuePtr pkg = try_load_package_module(module)) return pkg;

    std::string src, err, foundPath;
    if (!pack::find_module_source(module, module_base_, src, err, &foundPath))
        throw RuntimeError("Unknown module: '" + module + "' (" + err + ")");

    std::string dir = module_base_;
    bool fromArchive = false;
    if (!foundPath.empty()) {
        size_t slash = foundPath.find_last_of("/\\");
        dir = (slash == std::string::npos) ? "." : foundPath.substr(0, slash);
        std::string ext =
            foundPath.size() > 4 ? foundPath.substr(foundPath.size() - 4) : "";
        fromArchive = (ext == ".vtp");
    }
    std::unique_ptr<Interpreter> sub;
    auto mod = build_module_from_source(module, src, dir, nullptr, &sub,
                                        fromArchive ? foundPath : "");
    user_modules_[module] = std::move(sub);
    return mod;
}
ControlSignal Interpreter::exec_import(const ImportStmt* s) {
    auto it = std_modules_.find(s->module);
    ValuePtr mod;
    if (it != std_modules_.end()) {
        mod = it->second;
    } else {
        // 未命中内置/扩展模块 → 尝试加载用户源码模块 (.vt/.vtp)
        mod = load_user_module(s->module);
    }
    if (!s->is_from) {
        std::string name = s->alias.empty() ? s->module : s->alias;
        current_env_ref()->define(name, mod, true);
    } else {
        auto& rep = *mod->module_rep;
        for (auto& item : s->items) {
            auto mi = rep.find(item);
            if (mi == rep.end())
                throw RuntimeError("Module '" + s->module +
                                   "' has no exported member '" + item + "'");
            current_env_ref()->define(item, mi->second, true);
        }
    }
    return {};
}
ControlSignal Interpreter::exec_try(const TryCatchStmt* s) {
    // 进入 try 前的环境，异常展开会跳过 execute_block 的 current_env_ref() 恢复，
    // 因此必须在此处固定记录，避免捕获后 current_env_ref() 悬空指向已析构作用域。
    Environment* entry_env = current_env_ref();
    try {
        auto cs = execute_block(s->try_body->stmts);
        if (s->finally_body) execute_block(s->finally_body->stmts);
        return cs;
    } catch (const RuntimeError& e) {
        // 类型匹配：未写类型 = 全捕获；写了则精确匹配或父类 Error 兜底
        const bool matched = s->exception_type.empty() ||
                             s->exception_type == e.type() ||
                             s->exception_type == "Error";
        if (!s->catch_body || !matched) {
            if (s->finally_body) execute_block(s->finally_body->stmts);
            throw;  // 不匹配：finally 已执行，继续向上抛
        }
        ControlSignal cs;
        Environment scope(entry_env);
        current_env_ref() = &scope;
        if (!s->exception_var.empty()) {
            // 不写类型 -> 消息字符串（保持既有语义）；写了类型 -> 错误对象
            if (s->exception_type.empty()) {
                scope.define(s->exception_var, Value::make_str(e.message()),
                             false);
            } else {
                // 错误对象保留原始调用栈与出错位置：`raise e;` 可原样重抛
                auto ev = Value::make_error(e.type(), e.message());
                ev->error_rep->trace = e.trace();
                ev->error_rep->line = e.origin_line();
                ev->error_rep->col = e.origin_col();
                scope.define(s->exception_var, ev, false);
            }
        }
        ExcState saved = cur_exc_ref();
        // 被捕获的异常保留原始调用栈与出错位置：`raise;` 重抛时原样输出
        cur_exc_ref() = ExcState{e.type(), e.message(), e.trace(), e.origin_line(),
                                 e.origin_col()};
        try {
            cs = execute_block(s->catch_body->stmts);
        } catch (...) {
            current_env_ref() = entry_env;
            cur_exc_ref() = saved;
            throw;
        }
        current_env_ref() = entry_env;
        cur_exc_ref() = saved;
        if (s->finally_body) execute_block(s->finally_body->stmts);
        return cs;
    }
}

// raise [表达式];  无表达式 = 重抛当前异常
ControlSignal Interpreter::exec_raise(const RaiseStmt* s) {
    if (!s->value) {
        const ExcState& cur = cur_exc_ref();
        if (cur.msg.empty() && cur.type.empty())
            throw RuntimeError("No active exception to re-raise");
        RuntimeError re(cur.msg, cur.type.empty() ? "Error" : cur.type);
        // 重抛沿用被捕获异常的原始调用栈与出错位置
        re.set_trace(cur.frames);
        if (cur.line > 0) re.set_origin(cur.line, cur.col);
        throw re;
    }
    ValuePtr v = evaluate(s->value.get());
    if (!v) throw RuntimeError("Cannot raise none");
    if (v->type == ValueType::Error && v->error_rep) {
        RuntimeError re(v->error_rep->message, v->error_rep->type);
        // 错误对象来自 catch 时保留原始调用栈与出错位置
        if (!v->error_rep->trace.empty()) re.set_trace(v->error_rep->trace);
        if (v->error_rep->line > 0)
            re.set_origin(v->error_rep->line, v->error_rep->col);
        throw re;
    }
    if (v->type == ValueType::Str || v->type == ValueType::UniStr)
        throw RuntimeError(v->str_val, "Error");
    throw RuntimeError(v->to_string(), "Error");
}

// ============ Expressions ============
ValuePtr Interpreter::evaluate(const Expr* e) {
    if (!e) return Value::make_none();
    switch (e->kind) {
        case ExprKind::Literal:
            return eval_literal(static_cast<const LiteralExpr*>(e));
        case ExprKind::Identifier:
            return eval_identifier(static_cast<const IdentifierExpr*>(e));
        case ExprKind::UnaryOp:
            return eval_unary(static_cast<const UnaryOpExpr*>(e));
        case ExprKind::BinaryOp:
            return eval_binary(static_cast<const BinaryOpExpr*>(e));
        case ExprKind::TernaryOp:
            return eval_ternary(static_cast<const TernaryOpExpr*>(e));
        case ExprKind::AssignOp:
            return eval_assign(static_cast<const AssignOpExpr*>(e));
        case ExprKind::Call:
            return eval_call(static_cast<const CallExpr*>(e));
        case ExprKind::MemberAccess:
            return eval_member(static_cast<const MemberAccessExpr*>(e));
        case ExprKind::Subscript:
            return eval_subscript(static_cast<const SubscriptExpr*>(e));
        case ExprKind::ListInit:
            return eval_list_init(static_cast<const ListInitExpr*>(e));
        case ExprKind::DictInit:
            return eval_dict_init(static_cast<const DictInitExpr*>(e));
        case ExprKind::Lambda:
            return eval_lambda(static_cast<const LambdaExpr*>(e));
        case ExprKind::AddressOf:
        case ExprKind::Dereference:
        case ExprKind::Cast:
            return eval_cast(static_cast<const CastExpr*>(e));
        case ExprKind::ListComp:
            return eval_list_comp(static_cast<const ListCompExpr*>(e));
        case ExprKind::DictComp:
            return eval_dict_comp(static_cast<const DictCompExpr*>(e));
    }
    return Value::make_none();
}

ValuePtr Interpreter::eval_literal(const LiteralExpr* e) {
    switch (e->lit_kind) {
        case LiteralExpr::LitKind::Int: {
            // 若前缀是 0x 且值大或前缀明确 -> 由 string 判断
            // 简化：若 uint_val 大过 int 上限用 uint
            if (e->uint_val > (unsigned long long)0x7FFFFFFFFFFFFFFFLL &&
                !e->str_val.empty() && e->str_val[0] == '-') {
                return Value::make_int(e->int_val);
            }
            // 如果是十六进制字面量，保持 unsigned int 语义
            if (e->str_val.size() >= 2 && e->str_val[0] == '0' &&
                (e->str_val[1] == 'x' || e->str_val[1] == 'X')) {
                return Value::make_uint(e->uint_val);
            }
            return Value::make_int(e->int_val);
        }
        case LiteralExpr::LitKind::Float:
            return Value::make_float(e->float_val);
        case LiteralExpr::LitKind::ExtFloat: {
            // 精确十进制字面量：按原始文本解析并规范化为规范文本
            dec::Decimal d;
            try {
                d = dec::parse(e->str_val);
            } catch (...) {
                throw RuntimeError(
                    "invalid extfloat literal: '" + e->str_val + "'",
                    "ValueError");
            }
            return Value::make_ext(dec::format(d));
        }
        case LiteralExpr::LitKind::Bool:
            return Value::make_bool(e->bool_val);
        case LiteralExpr::LitKind::Char:
            return Value::make_char(e->char_val);
        case LiteralExpr::LitKind::String:
            return Value::make_str(e->str_val);
        case LiteralExpr::LitKind::None:
            return Value::make_none();
        case LiteralExpr::LitKind::Unichar:
            return Value::make_unichar(e->char_val);
        case LiteralExpr::LitKind::UniString:
            return Value::make_unistr(e->str_val);
    }
    return Value::make_none();
}

ValuePtr Interpreter::eval_identifier(const IdentifierExpr* e) {
    // Built-in modules are usable without an explicit `import` (matches the
    // compiler, which resolves `math.*` / `thread.*` statically); user
    // variables still win.
    if (!current_env_ref()->has(e->name)) {
        auto it = std_modules_.find(e->name);
        if (it != std_modules_.end()) return it->second;
        // Container type names are valid receivers for static factories
        // such as dict.fromkeys() and bin.encode().
        if (e->name == "dict" || e->name == "bin" || e->name == "set" ||
            e->name == "undset" || e->name == "list" || e->name == "tuple" ||
            e->name == "pair" || e->name == "str")
            return Value::make_module();
    }
    return current_env_ref()->lookup(e->name);
}

ValuePtr Interpreter::eval_unary(const UnaryOpExpr* e) {
    auto& op = e->op;
    if (op == "@") {
        // 取地址：operand 必须是 identifier
        if (e->operand->kind != ExprKind::Identifier)
            throw RuntimeError("'@' requires a variable");
        auto& name = static_cast<const IdentifierExpr&>(*e->operand).name;
        // 确保存在
        (void)current_env_ref()->lookup(name);
        return Value::make_adr(name, current_env_ref());
    }
    if (op == "~") {
        auto operand = evaluate(e->operand.get());
        if (operand->type == ValueType::MemAdr) {
            auto& env =
                operand->adr_rep->env ? *operand->adr_rep->env : *current_env_ref();
            return env.lookup(operand->adr_rep->var_name);
        }
        return value_bit_not(operand);
    }
    auto operand = evaluate(e->operand.get());
    // 用户自定义一元运算符优先（前缀 / 后缀分别查表）
    char form = e->postfix ? 's' : 'p';
    if (auto* od = find_operator(op, op_type_name(operand), "", form)) {
        // Postfix bodies may mutate the operand: pass its storage when it is a
        // variable.
        Environment* lval_env = nullptr;
        std::string lval_name;
        if (e->postfix && e->operand->kind == ExprKind::Identifier) {
            lval_name =
                static_cast<const IdentifierExpr*>(e->operand.get())->name;
            lval_env = current_env_ref()->owner_of(lval_name);
        }
        return call_operator(*od, operand, nullptr, lval_env, lval_name);
    }
    if (op == "!") return value_not(operand);
    if (op == "-") return value_neg(operand);
    if (op == "+") return value_pos(operand);
    throw RuntimeError("Unknown unary operator: " + op);
}

ValuePtr Interpreter::eval_binary(const BinaryOpExpr* e) {
    // 短路逻辑 && / ||
    if (e->op == "&&") {
        auto l = evaluate(e->left.get());
        if (!l->truthy()) return Value::make_bool(false);
        auto r = evaluate(e->right.get());
        return Value::make_bool(r->truthy());
    }
    if (e->op == "||") {
        auto l = evaluate(e->left.get());
        if (l->truthy()) return Value::make_bool(true);
        auto r = evaluate(e->right.get());
        return Value::make_bool(r->truthy());
    }
    auto l = evaluate(e->left.get());
    auto r = evaluate(e->right.get());
    // 用户自定义运算符优先：按 (运算符, 左类型, 右类型) 命中则调用其函数体
    if (auto* od = find_operator(e->op, op_type_name(l), op_type_name(r), 'b'))
        return call_operator(*od, l, r);
    if (e->op == "+") return value_add(l, r);
    if (e->op == "-") return value_sub(l, r);
    if (e->op == "*") return value_mul(l, r);
    if (e->op == "/") return value_div(l, r);
    if (e->op == "//") return value_floordiv(l, r);
    if (e->op == "%") return value_mod(l, r);
    if (e->op == "**") return value_pow(l, r);
    if (e->op == "&") return value_bit_and(l, r);
    if (e->op == "|") return value_bit_or(l, r);
    if (e->op == "^") return value_bit_xor(l, r);
    if (e->op == "<<") return value_shl(l, r);
    if (e->op == ">>") return value_shr(l, r);
    if (e->op == "==") return Value::make_bool(value_eq(l, r));
    if (e->op == "!=") return Value::make_bool(value_ne(l, r));
    if (e->op == "<") return Value::make_bool(value_lt(l, r));
    if (e->op == ">") return Value::make_bool(value_gt(l, r));
    if (e->op == "<=") return Value::make_bool(value_le(l, r));
    if (e->op == ">=") return Value::make_bool(value_ge(l, r));
    throw RuntimeError("Unknown binary operator: " + e->op);
}

ValuePtr Interpreter::eval_ternary(const TernaryOpExpr* e) {
    auto c = evaluate(e->cond.get());
    if (c->truthy()) return evaluate(e->then_e.get());
    return evaluate(e->else_e.get());
}

void Interpreter::perform_assign(ValuePtr& target_ref, const std::string& op,
                                 ValuePtr rhs) {
    if (op == "=") {
        target_ref = rhs;
        return;
    }
    if (op == "+=") {
        target_ref = value_add(target_ref, rhs);
        return;
    }
    if (op == "-=") {
        target_ref = value_sub(target_ref, rhs);
        return;
    }
    if (op == "*=") {
        target_ref = value_mul(target_ref, rhs);
        return;
    }
    if (op == "/=") {
        target_ref = value_div(target_ref, rhs);
        return;
    }
    if (op == "//=") {
        target_ref = value_floordiv(target_ref, rhs);
        return;
    }
    if (op == "%=") {
        target_ref = value_mod(target_ref, rhs);
        return;
    }
    if (op == "**=") {
        target_ref = value_pow(target_ref, rhs);
        return;
    }
    if (op == "&=") {
        target_ref = value_bit_and(target_ref, rhs);
        return;
    }
    if (op == "|=") {
        target_ref = value_bit_or(target_ref, rhs);
        return;
    }
    if (op == "^=") {
        target_ref = value_bit_xor(target_ref, rhs);
        return;
    }
    if (op == "<<=") {
        target_ref = value_shl(target_ref, rhs);
        return;
    }
    if (op == ">>=") {
        target_ref = value_shr(target_ref, rhs);
        return;
    }
    throw RuntimeError("Unknown compound assignment: " + op);
}

ValuePtr& Interpreter::variable_ref(const std::string& name) {
    return current_env_ref()->lookup(name);
}

ValuePtr& Interpreter::resolve_lvalue(const Expr* target) {
    if (target->kind == ExprKind::Identifier) {
        const std::string& name =
            static_cast<const IdentifierExpr*>(target)->name;
        if (current_env_ref()->is_const(name))
            throw RuntimeError("Cannot modify const variable: " + name);
        return variable_ref(name);
    }
    if (target->kind == ExprKind::UnaryOp) {
        auto& u = static_cast<const UnaryOpExpr&>(*target);
        if (u.op == "~") {
            auto adr = evaluate(u.operand.get());
            if (adr->type != ValueType::MemAdr)
                throw RuntimeError("Dereference requires memadr");
            Environment& env =
                adr->adr_rep->env ? *adr->adr_rep->env : *current_env_ref();
            if (env.is_const(adr->adr_rep->var_name))
                throw RuntimeError("Cannot modify const variable: " +
                                   adr->adr_rep->var_name);
            return env.lookup(adr->adr_rep->var_name);
        }
    }
    if (target->kind == ExprKind::Subscript) {
        // a[i] = v
        auto& s = static_cast<const SubscriptExpr&>(*target);
        ValuePtr obj = evaluate(s.object.get());
        ValuePtr idx = evaluate(s.index.get());
        // 我们无法直接返回内部元素的引用，所以改用特殊：此处只用于 AssignOpExpr
        // 中重新写回
        throw RuntimeError(
            "Subscript lvalue assignment not direct reference (use set "
            "method)");
    }
    if (target->kind == ExprKind::MemberAccess) {
        auto& m = static_cast<const MemberAccessExpr&>(*target);
        ValuePtr obj = evaluate(m.object.get());
        if (obj->type == ValueType::Pair) {
            if (m.member == "first") return obj->pair_rep->first;
            if (m.member == "second") return obj->pair_rep->second;
        }
        if (obj->type == ValueType::Instance) {
            auto& tab = *obj->module_rep;
            // 字段必须已存在（由 __fields__ 初始化）；方法不可赋值
            auto it = tab.find(m.member);
            if (it == tab.end() || m.member == "__class__")
                throw RuntimeError("Instance has no field '" + m.member + "'");
            return it->second;
        }
        throw RuntimeError("Member '" + m.member + "' is not assignable on " +
                           obj->type_name());
    }
    throw RuntimeError("Invalid lvalue target");
}

ValuePtr Interpreter::eval_assign(const AssignOpExpr* e) {
    ValuePtr rhs = evaluate(e->value.get());
    // 目标若为 Subscript -> 直接用 obj + idx 写回
    if (e->target->kind == ExprKind::Subscript) {
        auto& s = static_cast<const SubscriptExpr&>(*e->target);
        ValuePtr obj = evaluate(s.object.get());
        ValuePtr idx = evaluate(s.index.get());
        if (obj->type == ValueType::Dict) {
            // dict 下标赋值 d[i] = v（key 可为 int 或 str，与编译器一致）
            if (e->op != "=") {
                auto it = obj->dict_rep->find(idx);
                ValuePtr old = it != obj->dict_rep->end() ? it->second
                                                          : Value::make_int(0);
                perform_assign(old, e->op, rhs);
                (*obj->dict_rep)[idx] = old;
            } else {
                (*obj->dict_rep)[idx] = rhs;
            }
            return rhs;
        }
        long long i;
        if (idx->type == ValueType::Int || idx->type == ValueType::UInt) {
            i = idx->type == ValueType::UInt ? (long long)idx->uint_val
                                             : idx->int_val;
        } else {
            throw RuntimeError(
                "Subscript index must be integer for " + obj->type_name(),
                "TypeError");
        }
        if (obj->type == ValueType::List) {
            if (i < 0 || (size_t)i >= obj->list_rep->size())
                throw RuntimeError("List index out of range", "IndexError");
            auto it = obj->list_rep->begin();
            std::advance(it, i);
            if (e->op == "=")
                *it = rhs;
            else
                perform_assign(*it, e->op, rhs);
            return rhs;
        }
        if (obj->type == ValueType::Str || obj->type == ValueType::UniStr) {
            if (i < 0 || (size_t)i >= obj->str_val.size())
                throw RuntimeError("String index out of range", "IndexError");
            std::string ch = rhs->to_string();
            if (e->op == "=")
                obj->str_val[i] = ch.empty() ? '\0' : ch[0];
            else {
                auto cv = Value::make_char((unsigned char)obj->str_val[i]);
                perform_assign(cv, e->op, rhs);
                obj->str_val[i] = (char)cv->char_val;
            }
            return rhs;
        }
        if (obj->type == ValueType::Bin) {
            if (i < 0 || (size_t)i >= obj->bin_val.size())
                throw RuntimeError("Bin index out of range", "IndexError");
            auto vv = value_to_int(rhs);
            if (e->op == "=")
                obj->bin_val[i] = (unsigned char)vv->int_val;
            else {
                auto cv = Value::make_int(obj->bin_val[i]);
                perform_assign(cv, e->op, rhs);
                obj->bin_val[i] = (unsigned char)cv->int_val;
            }
            return rhs;
        }
        throw RuntimeError("Subscript assignment not supported on " +
                           obj->type_name());
    }
    ValuePtr& ref = resolve_lvalue(e->target.get());
    perform_assign(ref, e->op, rhs);
    return rhs;
}

ValuePtr Interpreter::eval_cast(const CastExpr* e) {
    ValuePtr v = evaluate(e->value.get());
    std::string t = e->target_type;
    if (t == "int") return value_to_int(v);
    if (t == "long") return value_to_long(v);
    if (t == "uint") return value_to_uint(v);
    if (t == "ulong") return value_to_ulong(v);
    if (t == "float" || t == "double") return value_to_float(v);
    if (t == "bool") return value_to_bool(v);
    if (t == "str") return value_to_str(v);
    if (t == "unistr") return value_to_unistr(v);
    if (t == "extfloat") return value_to_extfloat(v);
    if (t == "bin") return value_to_bin(v);
    if (t == "char") {
        auto vi = value_to_int(v);
        return Value::make_char((int)vi->int_val);
    }
    if (t == "unichar") {
        auto vi = value_to_int(v);
        return Value::make_unichar((int)vi->int_val);
    }
    // 否则当作容器构造函数调用
    ValueVec args = {v};
    return call_builtin(t, args);
}

ValuePtr Interpreter::eval_call(const CallExpr* e) {
    // 外部 C 函数调用（Lib-O3）：按名字命中 extdef 即动态调用
    if (e->callee->kind == ExprKind::Identifier) {
        const std::string& nm =
            static_cast<const IdentifierExpr*>(e->callee.get())->name;
        auto eit = extdefs_.find(nm);
        if (eit != extdefs_.end()) return call_extern(eit->second, e);
    }
    // Static container methods: dict.fromkeys(keys [, default]) and
    // bin.encode(text [, encoding]).
    std::string static_dict_method;
    std::string static_bin_method;
    if (e->callee->kind == ExprKind::MemberAccess) {
        auto* ma = static_cast<const MemberAccessExpr*>(e->callee.get());
        if (ma->object->kind == ExprKind::Identifier) {
            const std::string& obj_name =
                static_cast<const IdentifierExpr*>(ma->object.get())->name;
            if (obj_name == "dict" && ma->member == "fromkeys")
                static_dict_method = ma->member;
            if (obj_name == "bin" && ma->member == "encode")
                static_bin_method = ma->member;
        }
    }
    ValuePtr callee = (static_dict_method.empty() && static_bin_method.empty())
                          ? evaluate(e->callee.get())
                          : Value::make_none();
    ValueVec args;
    for (auto& a : e->args) args.push_back(evaluate(a.get()));
    // 命名参数：压入当前调用栈帧，供内置方法（如 sort 的 cmp）读取
    std::unordered_map<std::string, ValuePtr> kwargs;
    for (auto& [kn, kv] : e->kwargs) {
        if (kwargs.count(kn))
            throw RuntimeError("Multiple values for argument '" + kn + "'");
        kwargs[kn] = evaluate(kv.get());
    }
    kwarg_stack_ref().push_back(kwargs);
    struct KwargGuard {
        Interpreter* i;
        ~KwargGuard() { i->kwarg_stack_ref().pop_back(); }
    } guard{this};
    if (!static_dict_method.empty()) {
        if (args.empty())
            throw RuntimeError("fromkeys expects at least one argument");
        auto r = Value::make_dict();
        ValuePtr def = args.size() >= 2 ? args[1] : Value::make_none();
        if (!args[0]->list_rep)
            throw RuntimeError("fromkeys expects a list of keys");
        for (auto& k : *args[0]->list_rep) (*r->dict_rep)[k] = def;
        return r;
    }
    if (!static_bin_method.empty()) {
        if (args.empty())
            throw RuntimeError("encode expects a string");
        ValuePtr text = value_to_str(args[0]);
        return Value::make_bin(
            std::vector<unsigned char>(text->str_val.begin(),
                                       text->str_val.end()));
    }
    if (callee->type == ValueType::Class) {
        // 构造实例：字段默认值 + __class__；若定义 __init__ 则调用之
        auto inst = Value::make_module();
        inst->type = ValueType::Instance;
        auto& tab = *inst->module_rep;
        tab["__class__"] = callee;
        // 字段默认值：沿父链由根到子依次初始化（子类重复声明同名字段则子类生效）
        std::vector<ValuePtr> chain;  // 子 → 父
        for (ValuePtr c = callee; c && c->type == ValueType::Class;) {
            chain.push_back(c);
            auto bit = c->module_rep->find("__base__");
            c = (bit != c->module_rep->end()) ? bit->second : ValuePtr();
        }
        for (auto it2 = chain.rbegin(); it2 != chain.rend(); ++it2) {
            auto fit = (*it2)->module_rep->find("__fields__");
            if (fit == (*it2)->module_rep->end()) continue;
            for (auto& fv2 : *fit->second->list_rep) {
                std::string fname = fv2->str_val;
                // 简单默认值：数值 0 / 空字符串
                tab[fname] = Value::make_int(0);
            }
        }
        // 调用 init(self, args...)（构造方法名 init；沿父链查找，子类优先）
        for (auto& c : chain) {
            auto iit = c->module_rep->find("init");
            if (iit != c->module_rep->end() &&
                iit->second->type == ValueType::Function) {
                ValueVec full;
                full.push_back(inst);
                for (auto& a : args) full.push_back(a);
                call_user_function(iit->second->fn_rep.get(), full, &kwargs);
                break;
            }
        }
        return inst;
    }
    if (callee->type == ValueType::Function) {
        if (callee->fn_rep->is_builtin) {
            if (callee->fn_rep->builtin_kwargs_fn && !kwargs.empty())
                return callee->fn_rep->builtin_kwargs_fn(
                    args, *current_env_ref(), kwargs);
            return callee->fn_rep->builtin_fn(args, *current_env_ref());
        } else {
            return call_user_function(callee->fn_rep.get(), args, &kwargs);
        }
    }
    // 若 callee 是 member access 的包装已不存在；此处不可能是 method
    throw RuntimeError("Cannot call non-function: " + callee->type_name());
}

// 沿 __base__ 父链查找类方法（子类优先）；未找到返回 nullptr
static ValuePtr find_class_method(const ValuePtr& cls,
                                  const std::string& name) {
    for (ValuePtr c = cls; c && c->type == ValueType::Class;) {
        auto it = c->module_rep->find(name);
        if (it != c->module_rep->end() &&
            it->second->type == ValueType::Function)
            return it->second;
        auto bit = c->module_rep->find("__base__");
        c = (bit != c->module_rep->end()) ? bit->second : ValuePtr();
    }
    return nullptr;
}

ValuePtr Interpreter::eval_member(const MemberAccessExpr* e) {
    ValuePtr obj = evaluate(e->object.get());
    // 模块成员：常量或函数（如 math.pi / math.sqrt）
    if (obj->type == ValueType::Module) {
        auto it = obj->module_rep->find(e->member);
        if (it == obj->module_rep->end())
            throw RuntimeError("Module has no member '" + e->member + "'");
        return it->second;
    }
    // class 对象：访问方法表（静态，返回方法 def 的 FunctionValue；含父链查找）
    if (obj->type == ValueType::Class) {
        auto it = obj->module_rep->find(e->member);
        if (it != obj->module_rep->end()) return it->second;
        auto m = find_class_method(obj, e->member);
        if (m) return m;
        throw RuntimeError("Class has no member '" + e->member + "'");
    }
    // 实例：字段读取；若是方法，返回绑定 self 的可调用
    if (obj->type == ValueType::Instance) {
        auto& tab = *obj->module_rep;
        // 先查字段
        auto fit = tab.find(e->member);
        if (fit != tab.end()) return fit->second;
        // 查方法（存于 __class__）
        auto cit = tab.find("__class__");
        if (cit != tab.end() && cit->second->type == ValueType::Class) {
            auto m = find_class_method(cit->second, e->member);
            if (m) {
                auto fnv = m->fn_rep;
                // 绑定方法：调用时 self 前置
                ValuePtr self_keep = obj;
                auto bound = std::make_shared<FunctionValue>();
                bound->name = e->member;
                bound->is_builtin = true;
                bound->builtin_fn = [this, self_keep, fnv](
                                        const ValueVec& args,
                                        Environment& env) -> ValuePtr {
                    ValueVec full;
                    full.push_back(self_keep);
                    for (auto& a : args) full.push_back(a);
                    return call_user_function(fnv.get(), full);
                };
                bound->builtin_kwargs_fn =
                    [this, self_keep, fnv](
                        const ValueVec& args, Environment&,
                        const std::unordered_map<std::string, ValuePtr>& kwargs)
                    -> ValuePtr {
                    ValueVec full;
                    full.push_back(self_keep);
                    for (auto& a : args) full.push_back(a);
                    return call_user_function(fnv.get(), full, &kwargs);
                };
                auto bv = Value::make_none();
                bv->type = ValueType::Function;
                bv->fn_rep = bound;
                return bv;
            }
        }
        throw RuntimeError("Instance has no member '" + e->member + "'");
    }
    // pair.first / pair.second 直接读取
    if (obj->type == ValueType::Pair) {
        if (e->member == "first") return obj->pair_rep->first;
        if (e->member == "second") return obj->pair_rep->second;
    }
    // 返回一个 method 包装（用 Function 对象，标记 method）
    auto fv = std::make_shared<FunctionValue>();
    fv->name = e->member;
    fv->is_builtin = true;
    ValuePtr obj_keep = obj;
    std::string method = e->member;
    fv->builtin_fn = [this, obj_keep, method](const ValueVec& args,
                                              Environment&) {
        return call_method(obj_keep, method, args);
    };
    auto v = Value::make_none();
    v->type = ValueType::Function;
    v->fn_rep = fv;
    return v;
}

ValuePtr Interpreter::eval_subscript(const SubscriptExpr* e) {
    ValuePtr obj = evaluate(e->object.get());
    ValuePtr idx = evaluate(e->index.get());
    // User-defined bracket operator `f[a]` takes precedence over built-in
    // indexing.
    if (auto* od =
            find_operator("[]", op_type_name(obj), op_type_name(idx), 'x'))
        return call_operator(*od, obj, idx);
    if (obj->type == ValueType::List) {
        long long i = idx->type == ValueType::UInt ? (long long)idx->uint_val
                                                   : idx->int_val;
        if (i < 0 || (size_t)i >= obj->list_rep->size())
            throw RuntimeError("List index out of range", "IndexError");
        auto it = obj->list_rep->begin();
        std::advance(it, i);
        return *it;
    }
    if (obj->type == ValueType::Tuple) {
        long long i = idx->type == ValueType::UInt ? (long long)idx->uint_val
                                                   : idx->int_val;
        if (i < 0 || (size_t)i >= obj->tuple_rep->size())
            throw RuntimeError("Tuple index out of range", "IndexError");
        return (*obj->tuple_rep)[(size_t)i];
    }
    if (obj->type == ValueType::Str || obj->type == ValueType::UniStr) {
        long long i = idx->type == ValueType::UInt ? (long long)idx->uint_val
                                                   : idx->int_val;
        if (i < 0 || (size_t)i >= obj->str_val.size())
            throw RuntimeError("String index out of range", "IndexError");
        return Value::make_char((unsigned char)obj->str_val[(size_t)i]);
    }
    if (obj->type == ValueType::Bin) {
        long long i = idx->type == ValueType::UInt ? (long long)idx->uint_val
                                                   : idx->int_val;
        if (i < 0 || (size_t)i >= obj->bin_val.size())
            throw RuntimeError("Bin index out of range", "IndexError");
        return Value::make_int(obj->bin_val[(size_t)i]);
    }
    if (obj->type == ValueType::Dict) {
        auto it = obj->dict_rep->find(idx);
        if (it == obj->dict_rep->end())
            throw RuntimeError("Key not found", "KeyError");
        return it->second;
    }
    throw RuntimeError("Subscript not supported on " + obj->type_name());
}

ValuePtr Interpreter::eval_list_init(const ListInitExpr* e) {
    auto r = Value::make_list();
    for (auto& el : e->elements) r->list_rep->push_back(evaluate(el.get()));
    return r;
}

ValuePtr Interpreter::eval_dict_init(const DictInitExpr* e) {
    auto r = Value::make_dict();
    for (auto& p : e->pairs) {
        auto k = evaluate(p.key.get());
        auto v = evaluate(p.value.get());
        (*r->dict_rep)[k] = v;
    }
    return r;
}

ValuePtr Interpreter::eval_lambda(const LambdaExpr* e) {
    auto fv = std::make_shared<FunctionValue>();
    fv->name = "<lambda>";
    fv->is_builtin = false;
    // 构造 AST 片段（使用空 body 语句列表）
    // 简化：用 FunctionValue.def = nullptr；我们把 lambda.body 存放在捕获 env
    // 由于 FunctionDefStmt 是复杂对象，这里我们把 lambda 包装成一种带 env
    // 闭包的 builtin 但更简单：构造 FunctionDefStmt 并附加到
    // fv，使用当前作用域做闭包（简化——动态查找）
    auto def = std::make_unique<FunctionDefStmt>();
    def->name = "<lambda>";
    for (auto& p : e->params) {
        def->params.push_back(std::make_unique<ParamDecl>());
        auto& np = def->params.back();
        np->name = p->name;
        np->default_value =
            p->default_value ? std::move(p->default_value) : nullptr;
        np->is_vararg = p->is_vararg;
    }
    def->body = std::make_unique<BlockStmt>();
    for (auto& s : e->body)
        def->body->stmts.push_back(std::move(const_cast<StmtPtr&>(s)));

    Environment* closure_env = current_env_ref();
    fv->def = def.get();
    fv->closure_env = closure_env;
    // 需要保持 def 存活：使用捕获 shared_ptr 放在 builtin_fn 里
    auto def_holder = std::shared_ptr<FunctionDefStmt>(def.release());
    fv->is_builtin = true;
    fv->builtin_fn = [this, def_holder, closure_env](const ValueVec& args,
                                                     Environment&) {
        return call_user_function_with_env(def_holder.get(), args, closure_env);
    };
    fv->builtin_kwargs_fn =
        [this, def_holder, closure_env](
            const ValueVec& args, Environment&,
            const std::unordered_map<std::string, ValuePtr>& kwargs) {
            return call_user_function_with_env(def_holder.get(), args,
                                               closure_env, &kwargs);
        };
    auto v = Value::make_none();
    v->type = ValueType::Function;
    v->fn_rep = fv;
    return v;
}

// 列表推导式 [expr for var in iterable if cond]
ValuePtr Interpreter::eval_list_comp(const ListCompExpr* e) {
    ValuePtr cont = evaluate(e->container.get());
    ValueVec elems = gather_iterable(cont);
    auto out = Value::make_list();
    Environment scope(current_env_ref());
    Environment* saved = current_env_ref();
    current_env_ref() = &scope;
    for (auto& el : elems) {
        scope.define(e->var, el, false);
        if (e->cond && !evaluate(e->cond.get())->truthy()) continue;
        out->list_rep->push_back(evaluate(e->element.get()));
    }
    current_env_ref() = saved;
    return out;
}

// 字典推导式 {k: v for var in iterable if cond}
ValuePtr Interpreter::eval_dict_comp(const DictCompExpr* e) {
    ValuePtr cont = evaluate(e->container.get());
    ValueVec elems = gather_iterable(cont);
    auto out = Value::make_dict();
    Environment scope(current_env_ref());
    Environment* saved = current_env_ref();
    current_env_ref() = &scope;
    for (auto& el : elems) {
        scope.define(e->var, el, false);
        if (e->cond && !evaluate(e->cond.get())->truthy()) continue;
        ValuePtr k = evaluate(e->key.get());
        ValuePtr v = evaluate(e->value.get());
        (*out->dict_rep)[k] = v;
    }
    current_env_ref() = saved;
    return out;
}

ValuePtr Interpreter::call_user_function(
    const FunctionValue* fn, const ValueVec& args,
    const std::unordered_map<std::string, ValuePtr>* kwargs) {
    return call_user_function_with_env(fn->def, args, current_env_ref(),
                                       kwargs);
}

// 为 lambda 提供
ValuePtr call_user_function_with_env(const FunctionDefStmt* def,
                                     const ValueVec& args,
                                     Environment* parent_env);

// ============ 内置方法调用 ============
static ListRep::iterator list_iter(const ValuePtr& lst, long long i) {
    auto it = lst->list_rep->begin();
    std::advance(it, i);
    return it;
}

ValuePtr Interpreter::call_method(const ValuePtr& obj, const std::string& m,
                                  const ValueVec& args) {
    auto argc = args.size();
    switch (obj->type) {
        case ValueType::List: {
            auto& L = *obj->list_rep;
            long long n = (long long)L.size();
            auto ulong_arg = [&](size_t i, long long def) -> long long {
                if (i >= argc) return def;
                auto v = value_to_int(args[i]);
                return v->int_val;
            };
            if (m == "append") {
                long long pos = argc >= 3 ? ulong_arg(2, n)
                                          : (argc >= 2 ? ulong_arg(1, n) : n);
                if (argc >= 2 && (args[1]->type == ValueType::Int ||
                                  args[1]->type == ValueType::UInt)) {
                    // append(t, count, pos?)
                    long long count = ulong_arg(1, 1);
                    pos = argc >= 3 ? ulong_arg(2, n) : n;
                    auto it = list_iter(obj, pos);
                    for (long long i = 0; i < count; ++i)
                        it = L.insert(it, args[0]);
                } else {
                    auto it = list_iter(obj, pos);
                    L.insert(it, args[0]);
                }
                return Value::make_none();
            }
            if (m == "insert") {
                L.insert(list_iter(obj, ulong_arg(0, 0)), args[1]);
                return Value::make_none();
            }
            if (m == "erase") {
                long long l = ulong_arg(0, 0), r = ulong_arg(1, n - 1);
                L.erase(list_iter(obj, l), list_iter(obj, r + 1));
                return Value::make_none();
            }
            if (m == "remove") {
                for (auto it = L.begin(); it != L.end(); ++it) {
                    if (value_eq(*it, args[0])) {
                        L.erase(it);
                        return Value::make_bool(true);
                    }
                }
                return Value::make_bool(false);
            }
            if (m == "len") return value_from_uint(L.size());
            if (m == "begin") return Value::make_int(0);
            if (m == "end") return value_from_uint(L.size());
            if (m == "clear") {
                L.clear();
                return Value::make_none();
            }
            if (m == "contains") {
                for (auto& e : L)
                    if (value_eq(e, args[0])) return Value::make_bool(true);
                return Value::make_bool(false);
            }
            if (m == "find") {
                long long i = 0;
                for (auto& e : L) {
                    if (value_eq(e, args[0])) return Value::make_int(i);
                    ++i;
                }
                return Value::make_int(-1);
            }
            if (m == "count") {
                long long c = 0;
                for (auto& e : L)
                    if (value_eq(e, args[0])) ++c;
                return Value::make_int(c);
            }
            if (m == "replace") {
                if (args.size() >= 3 &&
                    (args[0]->type == ValueType::Int ||
                     args[0]->type == ValueType::UInt) &&
                    (args[1]->type == ValueType::Int ||
                     args[1]->type == ValueType::UInt) &&
                    args[2]->type == ValueType::List) {
                    long long l = ulong_arg(0, 0), r = ulong_arg(1, n - 1);
                    auto repl_list = args[2]->list_rep;
                    auto lit = list_iter(obj, l), rit = list_iter(obj, r + 1);
                    lit = L.erase(lit, rit);
                    lit = L.insert(lit, repl_list->begin(), repl_list->end());
                } else {
                    for (auto& e : L)
                        if (value_eq(e, args[0])) e = args[1];
                }
                return Value::make_none();
            }
            if (m == "reverse") {
                L.reverse();
                return Value::make_none();
            }
            if (m == "slice") {
                long long start = ulong_arg(0, 0), end = ulong_arg(1, n);
                auto r = Value::make_list();
                long long i = 0;
                for (auto it = L.begin(); it != L.end(); ++it, ++i) {
                    if (i >= start && i < end) r->list_rep->push_back(*it);
                }
                return r;
            }
            if (m == "sort") {
                long long l = ulong_arg(0, 0), r = ulong_arg(1, n);
                ValuePtr cmpfn;
                bool has_cmp = false;
                // 支持命名参数 cmp = fn
                if (!kwarg_stack_ref().empty()) {
                    auto kit = kwarg_stack_ref().back().find("cmp");
                    if (kit != kwarg_stack_ref().back().end()) {
                        cmpfn = kit->second;
                        has_cmp = true;
                    }
                }
                if (argc >= 3) {
                    cmpfn = args[2];
                    has_cmp = true;
                }
                // 取出 [l,r) 并排序
                auto it_l = list_iter(obj, l), it_r = list_iter(obj, r);
                ValueVec v(it_l, it_r);
                if (has_cmp && cmpfn && cmpfn->type == ValueType::Function) {
                    std::sort(v.begin(), v.end(),
                              [&](const ValuePtr& a, const ValuePtr& b) {
                                  ValueVec aa = {a, b};
                                  ValuePtr res;
                                  if (cmpfn->fn_rep->is_builtin)
                                      res = cmpfn->fn_rep->builtin_fn(
                                          aa, *this->current_env_ref());
                                  else
                                      res = call_user_function(
                                          cmpfn->fn_rep.get(), aa);
                                  auto w = value_to_int(res);
                                  return w->int_val == 1;
                              });
                } else {
                    std::sort(v.begin(), v.end(), ValueCompare());
                }
                // 写回
                L.erase(it_l, it_r);
                auto ins_it = list_iter(obj, l);
                for (auto& e : v) {
                    ins_it = L.insert(ins_it, e);
                    ++ins_it;
                }
                return Value::make_none();
            }
            if (m == "shuffle") {
                long long l = ulong_arg(0, 0), r = ulong_arg(1, n);
                auto it_l = list_iter(obj, l), it_r = list_iter(obj, r);
                ValueVec v(it_l, it_r);
                std::shuffle(v.begin(), v.end(), get_rng());
                L.erase(it_l, it_r);
                auto ins_it = list_iter(obj, l);
                for (auto& e : v) {
                    ins_it = L.insert(ins_it, e);
                    ++ins_it;
                }
                return Value::make_none();
            }
            if (m == "sum") {
                long long l = ulong_arg(0, 0), r = ulong_arg(1, n);
                long long sum = 0;
                long long i = 0;
                for (auto it = L.begin(); it != L.end(); ++it, ++i) {
                    if (i >= l && i < r) {
                        auto vi = value_to_int(*it);
                        sum += vi->int_val;
                    }
                }
                return Value::make_int(sum);
            }
            if (m == "mean") {
                long long l = ulong_arg(0, 0), r = ulong_arg(1, n);
                double sum = 0;
                long long cnt = 0;
                long long i = 0;
                for (auto it = L.begin(); it != L.end(); ++it, ++i) {
                    if (i >= l && i < r) {
                        auto v = value_to_float(*it);
                        sum += v->float_val;
                        ++cnt;
                    }
                }
                return Value::make_float(cnt == 0 ? 0.0 : sum / cnt);
            }
            if (m == "copy") {
                auto r = Value::make_list();
                for (auto& e : L) r->list_rep->push_back(e);
                return r;
            }
            throw RuntimeError("list has no method: " + m);
        }
        case ValueType::Str:
        case ValueType::UniStr: {
            std::string& S = obj->str_val;
            auto ulong_arg = [&](size_t i, size_t def) -> size_t {
                if (i >= argc) return def;
                return (size_t)value_to_int(args[i])->int_val;
            };
            if (m == "append") {
                size_t pos = argc >= 3 ? ulong_arg(2, S.size()) : S.size();
                if (argc >= 2 && (args[1]->type == ValueType::Int ||
                                  args[1]->type == ValueType::UInt)) {
                    // append(char, count, pos)
                    char c = (char)value_to_int(args[0])->int_val;
                    size_t cnt = ulong_arg(1, 0);
                    if (pos > S.size()) pos = S.size();
                    S.insert(pos, cnt, c);
                } else {
                    std::string t = args[0]->to_string();
                    if (pos > S.size()) pos = S.size();
                    S.insert(pos, t);
                }
                return Value::make_none();
            }
            if (m == "erase") {
                size_t l = ulong_arg(0, 0), r = ulong_arg(1, S.size() - 1);
                if (l > S.size()) l = S.size();
                if (r >= S.size()) r = S.size() - 1;
                if (l <= r) S.erase(l, r - l + 1);
                return Value::make_none();
            }
            if (m == "len") return value_from_uint(S.size());
            if (m == "find") {
                std::string sub = args[0]->to_string();
                size_t p = S.find(sub);
                return Value::make_int(p == std::string::npos ? -1
                                                              : (long long)p);
            }
            if (m == "count") {
                std::string sub = args[0]->to_string();
                if (sub.empty()) return Value::make_int(0);
                long long cnt = 0;
                size_t p = 0;
                while ((p = S.find(sub, p)) != std::string::npos) {
                    ++cnt;
                    p += sub.size();
                }
                return Value::make_int(cnt);
            }
            if (m == "replace") {
                if (argc >= 3 && (args[0]->type == ValueType::Int ||
                                  args[0]->type == ValueType::UInt)) {
                    size_t l = ulong_arg(0, 0), r = ulong_arg(1, S.size() - 1);
                    std::string rep = args[2]->to_string();
                    if (l > S.size()) l = S.size();
                    if (r >= S.size()) r = S.size() - 1;
                    if (l <= r) S.replace(l, r - l + 1, rep);
                } else {
                    std::string a = args[0]->to_string(),
                                b = args[1]->to_string();
                    if (!a.empty()) {
                        size_t p = 0;
                        while ((p = S.find(a, p)) != std::string::npos) {
                            S.replace(p, a.size(), b);
                            p += b.size();
                        }
                    }
                }
                return Value::make_none();
            }
            if (m == "slice") {
                size_t start = ulong_arg(0, 0), end = ulong_arg(1, S.size());
                if (start > S.size()) start = S.size();
                if (end > S.size()) end = S.size();
                return Value::make_str(S.substr(start, end - start));
            }
            if (m == "to_list") {
                auto r = Value::make_list();
                for (unsigned char c : S)
                    r->list_rep->push_back(Value::make_char(c));
                return r;
            }
            throw RuntimeError("str has no method: " + m);
        }
        case ValueType::Bin: {
            auto& B = obj->bin_val;
            auto ulong_arg = [&](size_t i, size_t def) -> size_t {
                if (i >= argc) return def;
                return (size_t)value_to_int(args[i])->int_val;
            };
            if (m == "append") {
                size_t pos = argc >= 2 ? ulong_arg(1, B.size()) : B.size();
                if (args[0]->type == ValueType::Bin) {
                    B.insert(B.begin() + pos, args[0]->bin_val.begin(),
                             args[0]->bin_val.end());
                } else {
                    unsigned char b =
                        (unsigned char)value_to_int(args[0])->int_val;
                    B.insert(B.begin() + pos, b);
                }
                return Value::make_none();
            }
            if (m == "erase") {
                size_t l = ulong_arg(0, 0), r = ulong_arg(1, B.size() - 1);
                if (l <= r && r < B.size())
                    B.erase(B.begin() + l, B.begin() + r + 1);
                return Value::make_none();
            }
            if (m == "len") return value_from_uint(B.size());
            if (m == "find") {
                auto& P = args[0]->bin_val;
                auto it = std::search(B.begin(), B.end(), P.begin(), P.end());
                return Value::make_int(
                    it == B.end() ? -1 : (long long)(it - B.begin()));
            }
            if (m == "count") {
                auto& P = args[0]->bin_val;
                if (P.empty()) return Value::make_int(0);
                long long cnt = 0;
                auto it = B.begin();
                while ((it = std::search(it, B.end(), P.begin(), P.end())) !=
                       B.end()) {
                    ++cnt;
                    it += P.size();
                }
                return Value::make_int(cnt);
            }
            if (m == "replace") {
                if (argc >= 3 && (args[0]->type == ValueType::Int ||
                                  args[0]->type == ValueType::UInt)) {
                    size_t l = ulong_arg(0, 0), r = ulong_arg(1, B.size() - 1);
                    auto& N = args[2]->bin_val;
                    if (l <= r && r < B.size())
                        B.erase(B.begin() + l, B.begin() + r + 1);
                    B.insert(B.begin() + l, N.begin(), N.end());
                } else {
                    auto& O = args[0]->bin_val;
                    auto& N = args[1]->bin_val;
                    if (!O.empty()) {
                        size_t off = 0;
                        while (true) {
                            auto it = std::search(B.begin() + off, B.end(),
                                                  O.begin(), O.end());
                            if (it == B.end()) break;
                            off = it - B.begin();
                            B.erase(it, it + O.size());
                            B.insert(B.begin() + off, N.begin(), N.end());
                            off += N.size();
                        }
                    }
                }
                return Value::make_none();
            }
            if (m == "slice") {
                size_t start = ulong_arg(0, 0), end = ulong_arg(1, B.size());
                if (start > B.size()) start = B.size();
                if (end > B.size()) end = B.size();
                std::vector<unsigned char> nv(B.begin() + start,
                                              B.begin() + end);
                return Value::make_bin(nv);
            }
            if (m == "hex") {
                static const char* hex = "0123456789ABCDEF";
                std::string s;
                for (unsigned char b : B) {
                    s += hex[b >> 4];
                    s += hex[b & 0xF];
                }
                return Value::make_str(s);
            }
            if (m == "decode") {
                // 简易 UTF-8 转 Unicode string（直接 byte->char，不严谨但可用）
                std::string s(B.begin(), B.end());
                return Value::make_unistr(s);
            }
            throw RuntimeError("bin has no method: " + m);
        }
        case ValueType::Stack: {
            auto& S = *obj->stack_rep;
            if (m == "push") {
                S.push_back(args[0]);
                return Value::make_none();
            }
            if (m == "pop") {
                if (S.empty()) throw RuntimeError("Empty stack");
                auto v = S.back();
                S.pop_back();
                return v;
            }
            if (m == "top") {
                if (S.empty()) throw RuntimeError("Empty stack");
                return S.back();
            }
            if (m == "empty") return Value::make_bool(S.empty());
            if (m == "len") return value_from_uint(S.size());
            if (m == "clear") {
                S.clear();
                return Value::make_none();
            }
            if (m == "contains") {
                for (auto& e : S)
                    if (value_eq(e, args[0])) return Value::make_bool(true);
                return Value::make_bool(false);
            }
            if (m == "copy") {
                auto r = Value::make_stack();
                for (auto& e : S) r->stack_rep->push_back(e);
                return r;
            }
            throw RuntimeError("stack has no method: " + m);
        }
        case ValueType::Queue: {
            auto& Q = *obj->queue_rep;
            if (m == "push") {
                Q.push_back(args[0]);
                return Value::make_none();
            }
            if (m == "pop") {
                if (Q.empty()) throw RuntimeError("Empty queue");
                auto v = Q.front();
                Q.pop_front();
                return v;
            }
            if (m == "front") {
                if (Q.empty()) throw RuntimeError("Empty queue");
                return Q.front();
            }
            if (m == "back") {
                if (Q.empty()) throw RuntimeError("Empty queue");
                return Q.back();
            }
            if (m == "empty") return Value::make_bool(Q.empty());
            if (m == "len") return value_from_uint(Q.size());
            if (m == "clear") {
                Q.clear();
                return Value::make_none();
            }
            if (m == "contains") {
                for (auto& e : Q)
                    if (value_eq(e, args[0])) return Value::make_bool(true);
                return Value::make_bool(false);
            }
            if (m == "copy") {
                auto r = Value::make_queue();
                for (auto& e : Q) r->queue_rep->push_back(e);
                return r;
            }
            throw RuntimeError("queue has no method: " + m);
        }
        case ValueType::Set: {
            auto& S = *obj->set_rep;
            if (m == "insert") {
                auto r = S.insert(args[0]);
                return Value::make_bool(r.second);
            }
            if (m == "erase") return Value::make_bool(S.erase(args[0]) > 0);
            if (m == "contains") return Value::make_bool(S.count(args[0]) > 0);
            if (m == "empty") return Value::make_bool(S.empty());
            if (m == "len") return value_from_uint(S.size());
            if (m == "clear") {
                S.clear();
                return Value::make_none();
            }
            if (m == "min") {
                if (S.empty()) throw RuntimeError("Empty set");
                return *S.begin();
            }
            if (m == "max") {
                if (S.empty()) throw RuntimeError("Empty set");
                auto it = S.end();
                --it;
                return *it;
            }
            if (m == "lower_bound") {
                auto it = S.lower_bound(args[0]);
                if (it == S.end())
                    throw RuntimeError("lower_bound: no such element");
                return *it;
            }
            if (m == "upper_bound") {
                auto it = S.upper_bound(args[0]);
                if (it == S.end())
                    throw RuntimeError("upper_bound: no such element");
                return *it;
            }
            if (m == "count") return value_from_uint(S.count(args[0]));
            if (m == "union") return value_union(obj, args[0]);
            if (m == "intersection") return value_intersection(obj, args[0]);
            if (m == "difference") return value_difference(obj, args[0]);
            if (m == "symmetric_difference")
                return value_symmetric_diff(obj, args[0]);
            if (m == "is_subset")
                return Value::make_bool(std::all_of(
                    S.begin(), S.end(), [&](const ValuePtr& e) {
                        return args[0]->set_rep &&
                               args[0]->set_rep->count(e) > 0;
                    }));
            if (m == "is_superset")
                return Value::make_bool(std::all_of(
                    args[0]->set_rep->begin(), args[0]->set_rep->end(),
                    [&](const ValuePtr& e) { return S.count(e) > 0; }));
            if (m == "is_disjoint")
                return Value::make_bool(std::none_of(
                    S.begin(), S.end(), [&](const ValuePtr& e) {
                        return args[0]->set_rep &&
                               args[0]->set_rep->count(e) > 0;
                    }));
            if (m == "copy") {
                auto r = Value::make_set();
                for (auto& e : S) r->set_rep->insert(e);
                return r;
            }
            throw RuntimeError("set has no method: " + m);
        }
        case ValueType::UndSet: {
            auto& S = *obj->undset_rep;
            if (m == "insert") {
                auto r = S.insert(args[0]);
                return Value::make_bool(r.second);
            }
            if (m == "erase") return Value::make_bool(S.erase(args[0]) > 0);
            if (m == "contains") return Value::make_bool(S.count(args[0]) > 0);
            if (m == "empty") return Value::make_bool(S.empty());
            if (m == "len") return value_from_uint(S.size());
            if (m == "clear") {
                S.clear();
                return Value::make_none();
            }
            if (m == "count") return value_from_uint(S.count(args[0]));
            if (m == "union") return value_union(obj, args[0]);
            if (m == "intersection") return value_intersection(obj, args[0]);
            if (m == "difference") return value_difference(obj, args[0]);
            if (m == "symmetric_difference")
                return value_symmetric_diff(obj, args[0]);
            if (m == "rehash") { /* noop */
                return Value::make_none();
            }
            if (m == "copy") {
                auto r = Value::make_undset();
                for (auto& e : S) r->undset_rep->insert(e);
                return r;
            }
            throw RuntimeError("undset has no method: " + m);
        }
        case ValueType::Dict: {
            auto& D = *obj->dict_rep;
            if (m == "put") {
                D[args[0]] = args[1];
                return Value::make_none();
            }
            if (m == "get") {
                auto it = D.find(args[0]);
                if (it != D.end()) return it->second;
                if (argc >= 2) return args[1];
                throw RuntimeError("Key not found");
            }
            if (m == "get_str") {
                auto it = D.find(args[0]);
                if (it != D.end())
                    return Value::make_str(it->second->to_string());
                if (argc >= 2) return Value::make_str(args[1]->to_string());
                throw RuntimeError("Key not found");
            }
            if (m == "has") return Value::make_bool(D.count(args[0]) > 0);
            if (m == "erase") return Value::make_bool(D.erase(args[0]) > 0);
            if (m == "pop") {
                auto it = D.find(args[0]);
                if (it != D.end()) {
                    auto v = it->second;
                    D.erase(it);
                    return v;
                }
                if (argc >= 2) return args[1];
                throw RuntimeError("Key not found");
            }
            if (m == "popitem") {
                if (D.empty()) throw RuntimeError("Empty dict");
                auto it = D.begin();
                auto k = it->first;
                auto v = it->second;
                D.erase(it);
                return Value::make_pair(k, v);
            }
            if (m == "setdefault") {
                auto it = D.find(args[0]);
                if (it != D.end()) return it->second;
                D[args[0]] = argc >= 2 ? args[1] : Value::make_none();
                return D[args[0]];
            }
            if (m == "keys") {
                auto r = Value::make_list();
                for (auto& [k, v] : D) r->list_rep->push_back(k);
                return r;
            }
            if (m == "values") {
                auto r = Value::make_list();
                for (auto& [k, v] : D) r->list_rep->push_back(v);
                return r;
            }
            if (m == "items") {
                auto r = Value::make_list();
                for (auto& [k, v] : D)
                    r->list_rep->push_back(Value::make_pair(k, v));
                return r;
            }
            if (m == "len") return value_from_uint(D.size());
            if (m == "empty") return Value::make_bool(D.empty());
            if (m == "clear") {
                D.clear();
                return Value::make_none();
            }
            if (m == "update") {
                auto& d2 = *args[0]->dict_rep;
                for (auto& [k, v] : d2) D[k] = v;
                return Value::make_none();
            }
            if (m == "copy") {
                auto r = Value::make_dict();
                for (auto& [k, v] : D) (*r->dict_rep)[k] = v;
                return r;
            }
            if (m == "fromkeys") {
                auto r = Value::make_dict();
                ValuePtr def = argc >= 2 ? args[1] : Value::make_none();
                if (!args[0]->list_rep)
                    throw RuntimeError("fromkeys expects a list of keys");
                for (auto& k : *args[0]->list_rep) (*r->dict_rep)[k] = def;
                return r;
            }
            throw RuntimeError("dict has no method: " + m);
        }
        case ValueType::Tuple: {
            auto& T = *obj->tuple_rep;
            if (m == "len") return value_from_uint(T.size());
            if (m == "get") {
                size_t i = (size_t)value_to_int(args[0])->int_val;
                if (i >= T.size())
                    throw RuntimeError("tuple index out of range",
                                       "IndexError");
                return T[i];
            }
            if (m == "swap") {
                auto t2 = args[0]->tuple_rep;
                if (t2->size() != T.size())
                    throw RuntimeError("tuple size mismatch");
                std::swap_ranges(T.begin(), T.end(), t2->begin());
                return Value::make_none();
            }
            throw RuntimeError("tuple has no method: " + m);
        }
        case ValueType::Pair: {
            if (m == "swap") {
                auto p2 = args[0]->pair_rep;
                std::swap(obj->pair_rep->first, p2->first);
                std::swap(obj->pair_rep->second, p2->second);
                return Value::make_none();
            }
            throw RuntimeError("pair has no method: " + m);
        }
        default:
            throw RuntimeError(obj->type_name() +
                               " does not support method call");
    }
}

ValuePtr Interpreter::call_builtin(const std::string& name,
                                   const ValueVec& args) {
    if (globals_.has(name)) {
        ValuePtr v = globals_.lookup(name);
        if (v->type == ValueType::Function && v->fn_rep &&
            v->fn_rep->is_builtin) {
            return v->fn_rep->builtin_fn(args, *current_env_ref());
        }
    }
    throw RuntimeError("Unknown function: " + name);
}

ValuePtr Interpreter::call_user_function_with_env(
    const FunctionDefStmt* def, const ValueVec& args, Environment* parent_env,
    const std::unordered_map<std::string, ValuePtr>* kwargs) {
    if (!def) throw RuntimeError("Function body not available");
    // 调用帧：出错时 format_error 用它打印 "at fn (file:line)" 链
    push_frame(def->name.empty() ? "<lambda>" : def->name);
    try {
        ValuePtr v = call_user_function_impl(def, args, parent_env, kwargs);
        pop_frame();
        return v;
    } catch (RuntimeError& e) {
        // 最内层调用边界首次快照：原始调用栈 + 出错位置；继续上抛时保持原样
        if (!e.has_trace()) {
            e.set_trace(snapshot_frames());
            e.set_origin(cur_line_, cur_col_);
        }
        pop_frame();
        throw;
    } catch (...) {
        pop_frame();
        throw;
    }
}

ValuePtr Interpreter::call_user_function_impl(
    const FunctionDefStmt* def, const ValueVec& args, Environment* parent_env,
    const std::unordered_map<std::string, ValuePtr>* kwargs) {
    if (!def) throw RuntimeError("Function body not available");
    Environment* saved = nullptr;
    Environment scope(parent_env);
    scope.set_function_scope(true);
    saved = current_env_ref();
    current_env_ref() = &scope;

    size_t np = def->params.size();
    std::vector<ValuePtr> bound(np);
    std::vector<bool> filled(np, false);
    size_t vararg_index = np;
    for (size_t i = 0; i < np; ++i) {
        if (def->params[i]->is_vararg) {
            vararg_index = i;
            break;
        }
    }
    if (args.size() > np && vararg_index == np) {
        current_env_ref() = saved;
        throw RuntimeError("Too many arguments for function '" + def->name +
                           "'");
    }
    size_t positional =
        vararg_index < np ? std::min(args.size(), vararg_index) : args.size();
    for (size_t i = 0; i < positional; ++i) {
        bound[i] = args[i];
        filled[i] = true;
    }
    if (kwargs) {
        for (const auto& [name, value] : *kwargs) {
            size_t found = np;
            for (size_t i = 0; i < np; ++i) {
                if (def->params[i]->name == name) {
                    found = i;
                    break;
                }
            }
            if (found == np || def->params[found]->is_vararg) {
                current_env_ref() = saved;
                throw RuntimeError("Unexpected keyword argument '" + name +
                                   "' for function '" + def->name + "'");
            }
            if (filled[found]) {
                current_env_ref() = saved;
                throw RuntimeError("Multiple values for argument '" + name +
                                   "'");
            }
            bound[found] = value;
            filled[found] = true;
        }
    }
    for (size_t i = 0; i < np; ++i) {
        auto& p = def->params[i];
        if (p->is_vararg) {
            auto lst = Value::make_list();
            for (size_t j = vararg_index; j < args.size(); ++j)
                lst->list_rep->push_back(args[j]);
            scope.define(p->name, lst, false);
            continue;
        }
        if (!filled[i] && p->default_value) {
            // Evaluate the default expression in the enclosing environment.
            Environment* tmp = current_env_ref();
            current_env_ref() = parent_env;
            bound[i] = evaluate(p->default_value.get());
            current_env_ref() = tmp;
            filled[i] = true;
        }
        if (!filled[i]) {
            current_env_ref() = saved;
            throw RuntimeError("Missing argument '" + p->name + "'");
        }
        scope.define(p->name, bound[i], false);
    }
    ControlSignal cs;
    for (auto& s : def->body->stmts) {
        cs = execute(s.get());
        if (cs.type == CtrlFlow::Return) break;
        if (cs.type != CtrlFlow::None) break;
    }
    current_env_ref() = saved;
    if (cs.type == CtrlFlow::Return && cs.value) return cs.value;
    return Value::make_none();
}

// 声明在 Interpreter 中由 eval_lambda 使用的辅助
void exec_source_interpreter(Interpreter* interp, const std::string& src);

void Interpreter::exec_source(const std::string& src) {
    Lexer lex(src);
    auto toks = lex.tokenize();
    for (auto& e : lex.errors()) print_output("[LexerError] " + e + "\n");
    if (!lex.errors().empty()) return;
    Parser parser(toks);
    auto prog = parser.parse_program();
    for (auto& e : parser.errors()) print_output("[ParseError] " + e + "\n");
    if (!parser.errors().empty()) return;
    run(*prog);
}

}  // namespace vortex

// 在 namespace vortex 内部调用的前置声明实现
namespace vortex {
ValuePtr call_user_function_with_env(const FunctionDefStmt* def,
                                     const ValueVec& args,
                                     Environment* parent_env) {
    // 通过构造一个临时 Interpreter 不方便；实际此函数是 Interpreter 的成员
    // 但上面我们在 Interpreter 类里已经实现了
    // call_user_function_with_env；此处为转发 由于 lambda
    // 捕获中使用了闭包指针+捕获方式，这里保留但不使用。
    return Value::make_none();
}
}  // namespace vortex
