// ============================================================
// sql_module.cpp — SQLite 模块
// ============================================================
#include "sql_module.h"

#include <sqlite3.h>

#include <string>
#include <vector>

#include "interpreter.h"
#include "stdlib_register.h"
#include "value.h"

namespace vortex {

namespace zsql {
struct Conn {
    sqlite3* db = nullptr;
    std::string path;
};
}  // namespace zsql

static long long sql_open_impl(const std::string& path) {
    auto c = new zsql::Conn();
    int rc = sqlite3_open(path.c_str(), &c->db);
    if (rc != SQLITE_OK) {
        std::string msg = sqlite3_errmsg(c->db);
        sqlite3_close(c->db);
        delete c;
        throw RuntimeError("sql.open: " + msg);
    }
    c->path = path;
    return (long long)c;
}
static zsql::Conn* sql_conn_from(long long h) {
    auto c = reinterpret_cast<zsql::Conn*>(h);
    if (!c || !c->db) throw RuntimeError("sql: invalid connection handle");
    return c;
}
static long long val_to_handle(const ValuePtr& v) {
    return std::stoll(v->to_string());
}

void register_sql_module(
    std::unordered_map<std::string, ValuePtr>& std_modules) {
    StdModuleBuilder b("sql", std_modules);
    b.impl("sql.open", [](const ValueVec& a) {
        return Value::make_int(sql_open_impl(a[0]->to_string()));
    });
    b.impl("sql.close", [](const ValueVec& a) {
        auto c = sql_conn_from(val_to_handle(a[0]));
        sqlite3_close(c->db);
        c->db = nullptr;
        delete c;
        return Value::make_none();
    });
    b.impl("sql.execute", [](const ValueVec& a) {
        auto c = sql_conn_from(val_to_handle(a[0]));
        char* err = nullptr;
        int rc = sqlite3_exec(c->db, a[1]->to_string().c_str(), nullptr,
                              nullptr, &err);
        if (rc != SQLITE_OK) {
            std::string m = err ? err : sqlite3_errmsg(c->db);
            if (err) sqlite3_free(err);
            throw RuntimeError("sql.execute: " + m);
        }
        return Value::make_int((long long)sqlite3_changes(c->db));
    });
    b.impl("sql.query_one", [](const ValueVec& a) {
        auto c = sql_conn_from(val_to_handle(a[0]));
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(c->db, a[1]->to_string().c_str(), -1, &st,
                               nullptr) != SQLITE_OK)
            throw RuntimeError(std::string("sql.query_one: ") +
                               sqlite3_errmsg(c->db));
        std::string val;
        if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_count(st) > 0)
            val = (const char*)sqlite3_column_text(st, 0);
        sqlite3_finalize(st);
        return Value::make_str(val);
    });

    b.impl("sql.query", [](const ValueVec& a) {
        auto c = sql_conn_from(val_to_handle(a[0]));
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(c->db, a[1]->to_string().c_str(), -1, &st,
                               nullptr) != SQLITE_OK)
            throw RuntimeError(std::string("sql.query: ") +
                               sqlite3_errmsg(c->db));
        auto rows = Value::make_list();
        while (sqlite3_step(st) == SQLITE_ROW) {
            auto row = Value::make_list();
            int n = sqlite3_column_count(st);
            for (int i = 0; i < n; ++i) {
                const unsigned char* txt = sqlite3_column_text(st, i);
                row->list_rep->push_back(
                    Value::make_str(txt ? (const char*)txt : ""));
            }
            rows->list_rep->push_back(row);
        }
        sqlite3_finalize(st);
        return rows;
    });

    b.impl("sql.table_exists", [](const ValueVec& a) {
        auto c = sql_conn_from(val_to_handle(a[0]));
        sqlite3_stmt* st = nullptr;
        std::string q =
            "SELECT name FROM sqlite_master WHERE type='table' AND name=?1";
        if (sqlite3_prepare_v2(c->db, q.c_str(), -1, &st, nullptr) != SQLITE_OK)
            throw RuntimeError("sql.table_exists: prepare failed");
        sqlite3_bind_text(st, 1, a[1]->to_string().c_str(), -1,
                          SQLITE_TRANSIENT);
        int found = (sqlite3_step(st) == SQLITE_ROW);
        sqlite3_finalize(st);
        return Value::make_bool(found != 0);
    });
    b.finish();
}

}  // namespace vortex