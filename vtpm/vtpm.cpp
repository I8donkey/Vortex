// ============================================================
// vtpm — Vortex 包管理器：把 .vt 打包成压缩的 .vtp（vortex package）
//
//   vtpm pack [-o out.vtp] file1.vt [file2.vt ...]   # 打包
//   vtpm list <pkg.vtp>                              # 列出条目
//   vtpm extract <pkg.vtp> [-o dir]                  # 解包还原
// ============================================================
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "pack.h"
#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif

static void usage(const char* p) {
    std::printf("Vortex Package Manager (LZMA2 压缩)\n");
    std::printf("Usage:\n");
    std::printf("  %s pack [-o out.vtp] <file.vt> [file2.vt ...]\n", p);
    std::printf("  %s pack [-o out.vtp] <vmake-project-dir>\n", p);
    std::printf("  %s list <pkg.vtp>\n", p);
    std::printf("  %s extract <pkg.vtp> [-o dir]\n", p);
    std::printf("  %s init [dir] [--name <name>]\n", p);
    std::printf("  %s add <name-or-path> [--version <v>]\n", p);
    std::printf(
        "  %s install [dir] [--registry <dir|url>] [<lib|user/lib> ...]\n", p);
    std::printf("  %s config [--list] [<key> [<value>]] | --unset <key>\n", p);
    std::printf(
        "  %s publish [dir] [--registry <dir|url>] [--user <name>]\n"
        "                   [--link <git-url>] [--version <v>] [--no-push]\n",
        p);
    std::printf("Options:\n");
    std::printf(
        "  --project [dir]   also pack every file referenced by the vmake "
        "project\n");
    std::printf(
        "                    (default: the current directory, when it has "
        "VmakeLists.txt)\n");
    std::printf(
        "  --no-project      pack the listed files only, ignoring an enclosing "
        "vmake project\n");
    std::printf(
        "\nA package packed from several .vt files is a library: `import "
        "pkg;`\n");
    std::printf("exposes each entry as a submodule (`pkg.a.func()`).\n");
    std::printf(
        "\ninstall resolves dependencies from vtpm.json, a local .vtp, or the\n"
        "vortex-libs registry (<registry>/<user>/<lib>/lib.json|lib.toml).\n"
        "Lookup order: --registry, $VORTEX_LIBS_DIR, config registry.path,\n"
        "<project>/vortex-libs; a missing default is cloned from\n"
        "$VORTEX_LIBS_URL, config registry.url, or the official repository.\n"
        "Accepts `lib` or `user/lib` names.\n");
    std::printf(
        "\nconfig keys: registry.url, registry.path, cache.dir, publish.user,\n"
        "publish.link, publish.author, publish.license (stored in "
        "vtpm.json).\n");
}

// ==================== 依赖收集（Lib-O3） ====================
// vtpm 不链接前端/解释器，故依赖来源用轻量文本/PE 扫描：
//   * .vt  -> 扫描 extdef ... from "库文件" 子句
//   * .exe/.dll -> 用 objdump -p 读取导入表（递归展开）

static std::string basename_of(const std::string& p) {
    size_t s = p.find_last_of("/\\");
    return s == std::string::npos ? p : p.substr(s + 1);
}

static std::string dir_of(const std::string& p) {
    size_t s = p.find_last_of("/\\");
    return s == std::string::npos ? std::string(".") : p.substr(0, s);
}

static std::string lower_ext(const std::string& p) {
    size_t s = p.find_last_of('.');
    if (s == std::string::npos) return "";
    std::string e = p.substr(s);
    std::transform(e.begin(), e.end(), e.begin(), ::tolower);
    return e;
}

static bool file_exists(const std::string& p) {
    FILE* f = std::fopen(p.c_str(), "rb");
    if (f) {
        std::fclose(f);
        return true;
    }
    return false;
}

// 解析相对依赖路径：绝对路径原样；否则按 baseDir 优先，再按 cwd
static std::string resolve_dep(const std::string& lib,
                               const std::string& baseDir) {
    if (lib.size() >= 2 && lib[1] == ':') return lib;  // Windows 绝对路径
    if (!lib.empty() && (lib[0] == '/' || lib[0] == '\\')) return lib;
    std::string cand = baseDir + "/" + lib;
    if (file_exists(cand)) return cand;
    if (file_exists(lib)) return lib;
    return cand;
}

// 扫描 .vt 源码里的 extdef ... from "库文件" 子句（逐行、忽略 # 注释）
static std::vector<std::string> scan_vt_extdef_libs(const std::string& src) {
    std::vector<std::string> out;
    std::istringstream iss(src);
    std::string line;
    while (std::getline(iss, line)) {
        size_t h = line.find('#');
        if (h != std::string::npos) line = line.substr(0, h);
        if (line.find("extdef") == std::string::npos) continue;
        size_t f = line.find("from");
        if (f == std::string::npos) continue;
        size_t q1 = line.find('"', f);
        if (q1 == std::string::npos) continue;
        size_t q2 = line.find('"', q1 + 1);
        if (q2 == std::string::npos) continue;
        out.push_back(line.substr(q1 + 1, q2 - q1 - 1));
    }
    return out;
}

// 执行命令并捕获 stdout（Windows 用 _popen，POSIX 用 popen）
static std::string run_capture(const std::string& cmd) {
    std::string out;
#ifdef _WIN32
    // 额外包裹一层引号：cmd.exe /c 对以引号开头的命令行会剥掉首尾引号
    FILE* f = _popen(("\"" + cmd + "\"").c_str(), "r");
#else
    FILE* f = popen(cmd.c_str(), "r");
#endif
    if (!f) return out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
#ifdef _WIN32
    _pclose(f);
#else
    pclose(f);
#endif
    return out;
}

#ifdef _WIN32
// 探测 objdump：优先 $VORTEX_GCC_DIR，其次 PATH（where 查找首个命中），
// 最后回退到裸命令名由 cmd 按 PATH 解析。
static std::string resolve_objdump() {
    if (const char* gp = std::getenv("VORTEX_GCC_DIR")) {
        std::string dir(gp);
        for (const char* sep : {"/", "\\"}) {
            for (const char* rel : {"bin/objdump.exe", "objdump.exe"}) {
                std::string cand = dir + sep + rel;
                if (file_exists(cand)) return cand;
            }
        }
    }
    std::string found = run_capture("where objdump.exe 2>NUL");
    std::istringstream iss(found);
    std::string line;
    while (std::getline(iss, line)) {
        size_t a = line.find_first_not_of(" \t\r\n");
        size_t b = line.find_last_not_of(" \t\r\n");
        if (a == std::string::npos) continue;
        std::string path = line.substr(a, b - a + 1);
        if (file_exists(path)) return path;
    }
    return "objdump.exe";
}

// 用 objdump -p 读取 PE 导入的 DLL 名列表
static std::vector<std::string> scan_pe_imports(const std::string& file) {
    std::vector<std::string> names;
    // 归一化为绝对路径（objdump 对 "./" 前缀的路径会报错）
    std::error_code ec;
    std::string abs =
        std::filesystem::absolute(file, ec).lexically_normal().string();
    if (ec) abs = file;
    std::string objdump = resolve_objdump();
    std::string text =
        run_capture("\"" + objdump + "\" -p \"" + abs + "\"");
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        size_t p = line.find("DLL Name:");
        if (p == std::string::npos) continue;
        std::string nm = line.substr(p + 9);
        size_t a = nm.find_first_not_of(" \t\r\n");
        size_t b = nm.find_last_not_of(" \t\r\n");
        if (a == std::string::npos) continue;
        names.push_back(nm.substr(a, b - a + 1));
    }
    return names;
}
#else
static std::vector<std::string> scan_pe_imports(const std::string&) {
    return {};
}
#endif

// ==================== vmake 工程扫描 ====================
// When a directory contains VmakeLists.txt it is a vmake project: pack every
// script (VmakeLists.txt / *.vmake) plus every file the scripts reference,
// keeping paths relative to the project root. This is a text scan on purpose,
// mirroring the extdef scanning above: vtpm stays independent of vmake.

static bool is_abs_path(const std::string& p) {
    if (p.size() >= 2 && p[1] == ':') return true;  // Windows drive
    return !p.empty() && (p[0] == '/' || p[0] == '\\');
}

static std::string join_path(const std::string& a, const std::string& b) {
    if (a.empty() || a == ".") return b;
    if (is_abs_path(b)) return b;
    return a + "/" + b;
}

static bool is_regular_file(const std::string& p) {
    std::error_code ec;
    return std::filesystem::is_regular_file(p, ec);
}

static bool is_directory(const std::string& p) {
    std::error_code ec;
    return std::filesystem::is_directory(p, ec);
}

static std::string normalize_rel(const std::string& p) {
    std::string s = p;
    std::replace(s.begin(), s.end(), '\\', '/');
    while (s.size() > 2 && s[0] == '.' && s[1] == '/') s = s.substr(2);
    return s;
}

// Split one script line into tokens: quoted strings stay whole, '(' ')' ','
// and whitespace separate tokens, '#' starts a comment.
static std::vector<std::string> script_tokens(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    bool inQuote = false;
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (inQuote) {
            if (c == '\\' && i + 1 < line.size() && line[i + 1] == '"') {
                cur += '"';
                ++i;
            } else if (c == '"') {
                inQuote = false;
                out.push_back(cur);
                cur.clear();
            } else
                cur += c;
            continue;
        }
        if (c == '"') {
            inQuote = true;
            continue;
        }
        if (c == '#' && cur.empty()) break;  // comment (outside quotes)
        if (c == '(' || c == ')' || c == ',' || c == ' ' || c == '\t' ||
            c == '\r') {
            if (!cur.empty()) {
                out.push_back(cur);
                cur.clear();
            }
            continue;
        }
        cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// Collect the scripts and referenced files of a vmake project rooted at root.
// Each result is (absolute path, entry name relative to root).
static bool collect_vmake_project(
    const std::string& root,
    std::vector<std::pair<std::string, std::string> >& out, std::string& err) {
    std::set<std::string> visitedScripts;
    std::set<std::string> seenEntries;
    std::vector<std::string> queue;
    queue.push_back(join_path(root, "VmakeLists.txt"));

    while (!queue.empty()) {
        std::string script = queue.back();
        queue.pop_back();
        std::error_code ec;
        std::string canon =
            std::filesystem::weakly_canonical(script, ec).string();
        if (canon.empty()) canon = script;
        if (!visitedScripts.insert(canon).second) continue;

        std::vector<unsigned char> raw;
        if (!vortex::pack::read_file(script, raw, err)) return false;

        auto add_file = [&](const std::string& absPath) {
            std::error_code rec;
            std::string rel =
                std::filesystem::relative(absPath, root, rec).string();
            if (rec || rel.empty() || rel.find("..") == 0)
                rel = basename_of(absPath);
            rel = normalize_rel(rel);
            if (!seenEntries.insert(rel).second) return;
            out.push_back(std::make_pair(absPath, rel));
        };
        add_file(script);

        // Directory arguments (e.g. target_include_directories) contribute
        // headers.
        auto add_dir_headers = [&](const std::string& dir) {
            std::error_code dec;
            for (std::filesystem::recursive_directory_iterator it(dir, dec),
                 end;
                 it != end && !dec; it.increment(dec)) {
                if (!it->is_regular_file(dec)) continue;
                std::string ext = lower_ext(it->path().string());
                if (ext == ".h" || ext == ".hh" || ext == ".hpp" ||
                    ext == ".hxx")
                    add_file(it->path().string());
            }
        };

        const std::string scriptDir = dir_of(script);
        std::string src(raw.begin(), raw.end());
        std::istringstream iss(src);
        std::string line;
        while (std::getline(iss, line)) {
            std::vector<std::string> toks = script_tokens(line);
            if (toks.size() < 2) continue;
            const std::string cmd = toks[0];

            if (cmd == "add_subdirectory") {
                for (size_t i = 1; i < toks.size(); ++i) {
                    if (toks[i].empty() || toks[i][0] == '$') continue;
                    std::string sub = join_path(scriptDir, toks[i]);
                    std::string subScript = join_path(sub, "VmakeLists.txt");
                    if (is_regular_file(subScript)) {
                        queue.push_back(subScript);
                        break;
                    }
                }
                continue;
            }
            if (cmd == "include") {
                for (size_t i = 1; i < toks.size(); ++i) {
                    if (toks[i].empty() || toks[i][0] == '$') continue;
                    std::string cand = join_path(scriptDir, toks[i]);
                    std::string withExt = cand + ".vmake";
                    if (is_regular_file(cand)) {
                        queue.push_back(cand);
                        break;
                    }
                    if (is_regular_file(withExt)) {
                        queue.push_back(withExt);
                        break;
                    }
                }
                continue;
            }
            for (size_t i = 1; i < toks.size(); ++i) {
                const std::string& t = toks[i];
                if (t.empty() || t[0] == '$' || t[0] == '-') continue;
                std::string cand = join_path(scriptDir, t);
                if (is_regular_file(cand)) {
                    add_file(cand);
                    continue;
                }
                if (is_directory(cand)) {
                    add_dir_headers(cand);
                    continue;
                }
                cand = join_path(root, t);  // fall back to project root
                if (is_regular_file(cand)) {
                    add_file(cand);
                    continue;
                }
                if (is_directory(cand)) add_dir_headers(cand);
            }
        }
    }
    return true;
}

// ==================== 包清单（vtpm.json） ====================
struct Manifest {
    std::string name;
    std::string version;
    std::string description;
    std::vector<std::pair<std::string, std::string> >
        deps;  // name -> path or version
    // Project-level settings (registry.url, registry.path, cache.dir,
    // publish.user, ...). Stored as a flat "config" object in vtpm.json.
    std::vector<std::pair<std::string, std::string> > config;
};

static std::string cfg_value(const Manifest& m, const std::string& key) {
    for (const auto& kv : m.config)
        if (kv.first == key) return kv.second;
    return "";
}

static void cfg_set(Manifest& m, const std::string& key,
                    const std::string& value) {
    for (auto& kv : m.config)
        if (kv.first == key) {
            kv.second = value;
            return;
        }
    m.config.push_back(std::make_pair(key, value));
}

static bool cfg_unset(Manifest& m, const std::string& key) {
    for (size_t i = 0; i < m.config.size(); ++i)
        if (m.config[i].first == key) {
            m.config.erase(m.config.begin() + i);
            return true;
        }
    return false;
}

static std::string basename_no_ext(const std::string& p) {
    std::string b = basename_of(p);
    size_t d = b.find_last_of('.');
    return d == std::string::npos ? b : b.substr(0, d);
}

static std::string json_escape(const std::string& s) {
    std::string r;
    for (char c : s) {
        if (c == '"' || c == '\\') r += '\\';
        r += c;
    }
    return r;
}

static std::string json_unescape(const std::string& s) {
    std::string r;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char c = s[++i];
            if (c == 'n')
                r += '\n';
            else if (c == 't')
                r += '\t';
            else if (c == 'r')
                r += '\r';
            else
                r += c;
        } else {
            r += s[i];
        }
    }
    return r;
}

static bool write_manifest(const std::string& dir, const Manifest& m) {
    std::ostringstream oss;
    oss << "{\n";
    oss << "  \"name\": \"" << json_escape(m.name) << "\",\n";
    oss << "  \"version\": \"" << json_escape(m.version) << "\",\n";
    if (!m.description.empty())
        oss << "  \"description\": \"" << json_escape(m.description) << "\",\n";
    oss << "  \"type\": \"library\",\n";
    oss << "  \"dependencies\": {\n";
    for (size_t i = 0; i < m.deps.size(); ++i) {
        oss << "    \"" << json_escape(m.deps[i].first) << "\": \""
            << json_escape(m.deps[i].second) << "\"";
        oss << (i + 1 < m.deps.size() ? ",\n" : "\n");
    }
    oss << "  },\n";
    oss << "  \"config\": {\n";
    for (size_t i = 0; i < m.config.size(); ++i) {
        oss << "    \"" << json_escape(m.config[i].first) << "\": \""
            << json_escape(m.config[i].second) << "\"";
        oss << (i + 1 < m.config.size() ? ",\n" : "\n");
    }
    oss << "  }\n}\n";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::string path = join_path(dir, "vtpm.json");
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    std::string text = oss.str();
    std::fwrite(text.data(), 1, text.size(), f);
    std::fclose(f);
    return true;
}

static bool read_manifest(const std::string& dir, Manifest& m) {
    std::vector<unsigned char> raw;
    std::string err;
    if (!vortex::pack::read_file(join_path(dir, "vtpm.json"), raw, err))
        return false;
    std::string s(raw.begin(), raw.end());
    auto find_str = [&](const char* key) -> std::string {
        std::string pat = std::string("\"") + key + "\"";
        size_t p = s.find(pat);
        if (p == std::string::npos) return "";
        p = s.find(':', p + pat.size());
        if (p == std::string::npos) return "";
        size_t q1 = s.find('"', p);
        if (q1 == std::string::npos) return "";
        size_t q2 = s.find('"', q1 + 1);
        if (q2 == std::string::npos) return "";
        return json_unescape(s.substr(q1 + 1, q2 - q1 - 1));
    };
    m.name = find_str("name");
    m.version = find_str("version");
    m.description = find_str("description");
    // Parse a flat `{ "k": "v", ... }` object under `key`.
    auto parse_object =
        [&](const char* key,
            std::vector<std::pair<std::string, std::string> >& out) {
            size_t dp = s.find(std::string("\"") + key + "\"");
            if (dp == std::string::npos) return;
            size_t open = s.find('{', dp);
            if (open == std::string::npos) return;
            int depth = 0;
            size_t close = std::string::npos;
            for (size_t i = open; i < s.size(); ++i) {
                if (s[i] == '{')
                    ++depth;
                else if (s[i] == '}' && --depth == 0) {
                    close = i;
                    break;
                }
            }
            if (close == std::string::npos || close <= open) return;
            std::string body = s.substr(open + 1, close - open - 1);
            size_t i = 0;
            while (true) {
                size_t k1 = body.find('"', i);
                if (k1 == std::string::npos) break;
                size_t k2 = body.find('"', k1 + 1);
                if (k2 == std::string::npos) break;
                size_t v1 = body.find('"', k2 + 1);
                if (v1 == std::string::npos) break;
                size_t v2 = body.find('"', v1 + 1);
                if (v2 == std::string::npos) break;
                out.push_back(std::make_pair(
                    json_unescape(body.substr(k1 + 1, k2 - k1 - 1)),
                    json_unescape(body.substr(v1 + 1, v2 - v1 - 1))));
                i = v2 + 1;
            }
        };
    parse_object("dependencies", m.deps);
    parse_object("config", m.config);
    return true;
}

static bool copy_file(const std::string& from, const std::string& to) {
    std::vector<unsigned char> data;
    std::string err;
    if (!vortex::pack::read_file(from, data, err)) return false;
    FILE* f = std::fopen(to.c_str(), "wb");
    if (!f) return false;
    std::fwrite(data.data(), 1, data.size(), f);
    std::fclose(f);
    return true;
}

// ==================== 库注册表（vortex-libs） ====================
// Layout: <registry>/<user>/<lib>/{LICENSE,lib.json|lib.toml}
struct LibMeta {
    std::string name;
    std::string author;
    std::string version;
    std::string description;
    std::string link;
    std::string license;
    std::string dir;  // registry entry directory
};

static std::string lower_str(const std::string& s) {
    std::string r = s;
    std::transform(r.begin(), r.end(), r.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return r;
}

static std::string trim_str(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n\"'");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n,;");
    return s.substr(a, b - a + 1);
}

// Read a string field from a minimal JSON document (`"Key": "value"`) or a
// TOML manifest (`Key = "value"`). Both library manifests are flat.
static std::string manifest_field(const std::string& text, const char* key) {
    std::string pat = std::string("\"") + key + "\"";
    size_t p = text.find(pat);
    if (p != std::string::npos) {
        size_t colon = text.find(':', p + pat.size());
        if (colon != std::string::npos) {
            size_t q1 = text.find('"', colon + 1);
            if (q1 != std::string::npos) {
                size_t q2 = text.find('"', q1 + 1);
                if (q2 != std::string::npos)
                    return json_unescape(text.substr(q1 + 1, q2 - q1 - 1));
            }
            size_t e = text.find_first_of(",}\n", colon + 1);
            size_t len =
                (e == std::string::npos) ? std::string::npos : e - colon - 1;
            return trim_str(text.substr(colon + 1, len));
        }
    }
    // TOML: key = "..."
    size_t klen = std::strlen(key);
    for (size_t pos = text.find(key); pos != std::string::npos;
         pos = text.find(key, pos + klen)) {
        if (pos > 0 && (std::isalnum((unsigned char)text[pos - 1]) ||
                        text[pos - 1] == '_'))
            continue;
        size_t eq = text.find('=', pos + klen);
        size_t nl = text.find('\n', pos);
        if (eq == std::string::npos || (nl != std::string::npos && eq > nl))
            continue;
        size_t q1 = text.find('"', eq + 1);
        if (q1 != std::string::npos) {
            size_t q2 = text.find('"', q1 + 1);
            if (q2 != std::string::npos)
                return text.substr(q1 + 1, q2 - q1 - 1);
        }
        size_t e = (nl == std::string::npos) ? std::string::npos : nl;
        return trim_str(text.substr(
            eq + 1, (e == std::string::npos) ? std::string::npos : e - eq - 1));
    }
    return "";
}

static bool read_lib_meta(const std::string& dir, LibMeta& out) {
    std::vector<unsigned char> raw;
    std::string err;
    std::string path = join_path(dir, "lib.json");
    if (!vortex::pack::read_file(path, raw, err)) {
        path = join_path(dir, "lib.toml");
        if (!vortex::pack::read_file(path, raw, err)) return false;
    }
    std::string text(raw.begin(), raw.end());
    out.dir = dir;
    out.name = manifest_field(text, "Name");
    out.author = manifest_field(text, "Author");
    out.version = manifest_field(text, "Version");
    out.description = manifest_field(text, "Description");
    out.link = manifest_field(text, "Link");
    out.license = manifest_field(text, "License");
    if (out.name.empty()) out.name = basename_of(dir);
    return true;
}

// Split a user-supplied library spec into path components. Accepts `lib`,
// `user/lib` and `user\lib`.
static std::vector<std::string> split_spec(const std::string& name) {
    std::vector<std::string> parts;
    std::string cur;
    for (char c : name) {
        if (c == '/' || c == '\\') {
            if (!cur.empty()) parts.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) parts.push_back(cur);
    return parts;
}

static std::string find_child_ci(const std::string& dir,
                                 const std::string& name) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return "";
    for (auto& e : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (e.is_directory(ec) &&
            lower_str(e.path().filename().string()) == lower_str(name))
            return e.path().string();
    }
    return "";
}

static bool find_in_registry(const std::string& registry,
                             const std::string& name, LibMeta& out) {
    std::error_code ec;
    if (!std::filesystem::is_directory(registry, ec)) return false;

    // Direct `user/lib` lookup: <registry>/<user>/<lib> (case-insensitive).
    std::vector<std::string> parts = split_spec(name);
    if (parts.size() == 2) {
        std::string userDir = find_child_ci(registry, parts[0]);
        if (!userDir.empty()) {
            std::string libDir = find_child_ci(userDir, parts[1]);
            if (!libDir.empty() && read_lib_meta(libDir, out)) return true;
        }
    }

    for (auto& user : std::filesystem::directory_iterator(registry, ec)) {
        if (ec || !user.is_directory()) continue;
        std::string userName = user.path().filename().string();
        for (auto& lib : std::filesystem::directory_iterator(user.path(), ec)) {
            if (ec || !lib.is_directory()) continue;
            LibMeta meta;
            if (!read_lib_meta(lib.path().string(), meta)) continue;
            std::string libName = basename_of(lib.path().string());
            if (lower_str(meta.name) == lower_str(name) ||
                lower_str(libName) == lower_str(name) ||
                lower_str(userName + "/" + meta.name) == lower_str(name) ||
                lower_str(userName + "/" + libName) == lower_str(name)) {
                out = meta;
                return true;
            }
        }
    }
    return false;
}

static bool looks_like_url(const std::string& s) {
    return s.find("://") != std::string::npos || s.rfind("git@", 0) == 0;
}

static int run_command(const std::string& cmd) {
    return std::system(cmd.c_str());
}

static std::string cache_root(const Manifest& m,
                              const std::string& projectDir) {
    std::string c = cfg_value(m, "cache.dir");
    return c.empty() ? join_path(projectDir, "vt_modules/.cache") : c;
}

// Clone a registry unless it is already checked out at `dest`.
static bool clone_repo(const std::string& url, const std::string& dest,
                       bool shallow, std::string& err) {
    std::error_code ec;
    if (std::filesystem::exists(join_path(dest, ".git"), ec)) return true;
    std::filesystem::create_directories(dest, ec);
    std::printf("cloning %s -> %s\n", url.c_str(), dest.c_str());
    std::string cmd = "git clone " + std::string(shallow ? "--depth 1 " : "") +
                      "\"" + url + "\" \"" + dest + "\"";
    if (run_command(cmd) != 0) {
        // Leave no half-populated checkout behind: a later retry would
        // otherwise fail with "destination path already exists".
        std::filesystem::remove_all(dest, ec);
        err = "git clone failed: " + url;
        return false;
    }
    return true;
}

// Resolve where the registry lives.
//   --registry > $VORTEX_LIBS_DIR > config registry.path >
//   <project>/vortex-libs
// An explicit URL must clone successfully; the default location falls back to
// cloning $VORTEX_LIBS_URL (or config registry.url, or the official repo), and
// only warns when that fails.
static bool resolve_registry(const Manifest& m, const std::string& projectDir,
                             const std::string& explicitValue, bool softFailure,
                             std::string& registry, std::string& err) {
    std::string value = explicitValue;
    if (value.empty())
        if (const char* env = std::getenv("VORTEX_LIBS_DIR")) value = env;
    if (value.empty()) value = cfg_value(m, "registry.path");
    bool isDefault = false;
    if (value.empty()) {
        value = join_path(projectDir, "vortex-libs");
        isDefault = true;
    }

    if (looks_like_url(value)) {
        std::string cache = join_path(cache_root(m, projectDir), "vortex-libs");
        std::string cloneErr;
        if (!clone_repo(value, cache, true, cloneErr)) {
            err = cloneErr;
            return false;
        }
        registry = cache;
        return true;
    }
    if (isDefault && !is_directory(value)) {
        std::string cache = join_path(cache_root(m, projectDir), "vortex-libs");
        if (is_directory(cache)) {
            registry = cache;
            return true;
        }
        std::string url;
        if (const char* env = std::getenv("VORTEX_LIBS_URL")) url = env;
        if (url.empty()) url = cfg_value(m, "registry.url");
        if (url.empty()) url = "https://github.com/i8donkey/vortex-libs";
        std::string cloneErr;
        if (clone_repo(url, cache, true, cloneErr)) {
            registry = cache;
            return true;
        }
        if (!softFailure) {
            err = cloneErr;
            return false;
        }
        std::fprintf(stderr,
                     "warning: %s; only local packages can be installed\n",
                     cloneErr.c_str());
        registry = value;
        return true;
    }
    registry = value;
    return true;
}

// `git remote get-url origin` of a project directory (empty when absent).
static std::string git_origin(const std::string& dir) {
    std::string cmd = "git -C \"" + dir + "\" remote get-url origin";
#ifdef _WIN32
    cmd += " 2>NUL";
#else
    cmd += " 2>/dev/null";
#endif
    return trim_str(run_capture(cmd));
}

// Recursively collect *.vt under `root`, entry names relative to `root`.
static void collect_vt_sources(
    const std::string& root, const std::string& rel,
    std::vector<std::pair<std::string, std::string> >& out) {
    std::error_code ec;
    for (auto& e :
         std::filesystem::directory_iterator(join_path(root, rel), ec)) {
        if (ec) return;
        std::string nm = e.path().filename().string();
        std::string childRel = rel.empty() ? nm : rel + "/" + nm;
        if (e.is_directory(ec)) {
            if (nm == ".git" || nm == "vt_modules" || nm == "build") continue;
            collect_vt_sources(root, childRel, out);
        } else if (lower_ext(nm) == ".vt") {
            out.push_back(std::make_pair(e.path().string(), childRel));
        }
    }
}

// Build `<libName>.vtp` from the .vt tree at `srcRoot`:
//   * every .vt keeps its relative entry name;
//   * `main.vt` (or a single-file library) is also exposed as `<libName>.vt`,
//     so `import <lib>; <lib>.func()` works;
//   * the LICENSE from `licenseDir` is embedded when present.
static bool package_library(const std::string& srcRoot,
                            const std::string& libName,
                            const std::string& outPath,
                            const std::string& licenseDir, std::string& err) {
    std::vector<std::pair<std::string, std::string> >
        files;  // abs path, entry name
    collect_vt_sources(srcRoot, "", files);
    if (files.empty()) {
        err = "library '" + libName + "' has no .vt sources under " + srcRoot;
        return false;
    }

    std::vector<vortex::pack::Entry> entries;
    std::set<std::string> names;
    auto add = [&](const std::string& path, const std::string& name) -> bool {
        if (!names.insert(name).second) return true;
        std::vector<unsigned char> data;
        std::string readErr;
        if (!vortex::pack::read_file(path, data, readErr)) return false;
        entries.push_back(vortex::pack::Entry{name, data});
        return true;
    };

    bool hasMain = false;
    for (auto& f : files)
        if (f.second == "main.vt") hasMain = true;

    for (auto& f : files) {
        if (!add(f.first, f.second)) {
            err = "cannot read " + f.first;
            return false;
        }
    }
    if (hasMain) {
        for (auto& f : files)
            if (f.second == "main.vt") add(f.first, libName + ".vt");
    } else if (files.size() == 1) {
        add(files[0].first, libName + ".vt");
    }
    for (const char* lname : {"LICENSE", "LICENSE.md", "LICENSE.txt"}) {
        if (licenseDir.empty()) break;
        std::string lp = join_path(licenseDir, lname);
        if (file_exists(lp)) {
            add(lp, lname);
            break;
        }
    }

    std::string writeErr;
    if (!vortex::pack::write(outPath, entries, writeErr)) {
        err = "cannot write " + outPath + ": " + writeErr;
        return false;
    }
    return true;
}

static bool install_from_registry(const std::string& registry,
                                  const std::string& libName,
                                  const std::string& projectDir,
                                  std::string& err) {
    LibMeta meta;
    if (!find_in_registry(registry, libName, meta)) {
        err = "library '" + libName + "' not found in registry " + registry;
        return false;
    }

    // Resolve the library source tree: local Link, the registry entry itself,
    // or a git clone cached under vt_modules/.cache.
    std::string srcRoot;
    if (!meta.link.empty() && !looks_like_url(meta.link)) {
        std::string local = meta.link;
        if (is_directory(join_path(local, "src")))
            local = join_path(local, "src");
        if (!is_directory(local)) {
            err = "Link for '" + meta.name +
                  "' is not a local directory: " + meta.link;
            return false;
        }
        srcRoot = local;
    } else if (!meta.link.empty()) {
        std::string cache =
            join_path(join_path(projectDir, "vt_modules/.cache"), meta.name);
        std::error_code ec;
        bool needsClone =
            !std::filesystem::exists(join_path(cache, ".git"), ec);
        if (needsClone) {
            std::filesystem::create_directories(
                join_path(projectDir, "vt_modules/.cache"), ec);
            std::printf("cloning %s -> %s\n", meta.link.c_str(), cache.c_str());
            std::string cmd =
                "git clone --depth 1 \"" + meta.link + "\" \"" + cache + "\"";
            if (run_command(cmd) != 0) {
                err = "git clone failed for " + meta.link;
                return false;
            }
        }
        srcRoot = is_directory(join_path(cache, "src"))
                      ? join_path(cache, "src")
                      : cache;
    } else {
        // No Link: the registry entry itself holds the sources.
        srcRoot = is_directory(join_path(meta.dir, "src"))
                      ? join_path(meta.dir, "src")
                      : meta.dir;
    }

    std::vector<std::pair<std::string, std::string> >
        files;  // abs path, entry name
    collect_vt_sources(srcRoot, "", files);
    if (files.empty()) {
        err = "library '" + meta.name + "' has no .vt sources under " + srcRoot;
        return false;
    }

    std::string mods = join_path(projectDir, "vt_modules");
    std::error_code ec;
    std::filesystem::create_directories(mods, ec);
    std::string pkgPath = join_path(mods, meta.name + ".vtp");
    if (!package_library(srcRoot, meta.name, pkgPath, meta.dir, err))
        return false;
    std::printf("installed %s %s -> %s\n", meta.name.c_str(),
                meta.version.empty() ? "" : ("v" + meta.version).c_str(),
                pkgPath.c_str());
    return true;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }
    std::string cmd = argv[1];
    using namespace vortex::pack;

    if (cmd == "pack") {
        std::string out = "out.vtp";
        std::vector<std::string> files;
        std::string projectDir;
        bool noProject = false;
        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "-o" && i + 1 < argc) {
                out = argv[++i];
            } else if (a == "--project") {
                projectDir = ".";
                if (i + 1 < argc && argv[i + 1][0] != '-')
                    projectDir = argv[++i];
            } else if (a == "--no-project") {
                noProject = true;
            } else
                files.push_back(a);
        }
        // A directory argument that holds a VmakeLists.txt is a vmake project
        // root.
        std::vector<std::string> plain;
        for (size_t i = 0; i < files.size(); ++i) {
            if (is_directory(files[i]) &&
                is_regular_file(join_path(files[i], "VmakeLists.txt")))
                projectDir = files[i];
            else
                plain.push_back(files[i]);
        }
        files = plain;
        // Default: pack the whole project when the current directory is one.
        if (!noProject && projectDir.empty() &&
            is_regular_file("VmakeLists.txt"))
            projectDir = ".";
        if (files.empty() && projectDir.empty()) {
            std::fprintf(
                stderr,
                "no input files (pass a .vt file, a vmake project dir, or "
                "run inside one)\n");
            return 1;
        }
        std::vector<Entry> entries;
        std::string err;
        std::set<std::string> addedNames;  // 已加入条目的文件名（去重）
        auto add_entry = [&](const std::string& path,
                             const std::string& name) -> bool {
            if (!addedNames.insert(name).second) return true;  // 同名条目已存在
            std::vector<unsigned char> data;
            if (!read_file(path, data, err)) return false;
            entries.push_back(Entry{name, data});
            return true;
        };
        // 收集某文件声明的依赖（.vt: extdef from；.exe/.dll: 导入表），结果入
        // depQueue
        std::vector<std::string> depQueue;
        auto collect_deps = [&](const std::string& file) -> bool {
            std::string ext = lower_ext(file);
            if (ext == ".vt") {
                std::vector<unsigned char> raw;
                if (!read_file(file, raw, err)) return false;
                std::string src(raw.begin(), raw.end());
                for (auto& lib : scan_vt_extdef_libs(src)) {
                    std::string dep = resolve_dep(lib, dir_of(file));
                    if (!file_exists(dep)) {
                        err = "extdef library not found: " + lib;
                        return false;
                    }
                    depQueue.push_back(dep);
                }
            } else if (ext == ".exe" || ext == ".dll") {
                for (auto& nm : scan_pe_imports(file)) {
                    std::string cand = dir_of(file) + "/" + nm;
                    if (file_exists(cand))
                        depQueue.push_back(cand);  // 系统 DLL 找不到则跳过
                }
            }
            return true;
        };

        // 1. vmake 工程：脚本与脚本引用到的全部文件（相对路径作为条目名）
        std::vector<std::pair<std::string, std::string> > projectFiles;
        if (!projectDir.empty()) {
            if (!collect_vmake_project(projectDir, projectFiles, err)) {
                std::fprintf(stderr, "error: %s\n", err.c_str());
                return 1;
            }
            std::printf("vmake project: %s (%zu file(s))\n", projectDir.c_str(),
                        projectFiles.size());
        }
        // 2. 显式输入的文件本体（条目名取 basename）
        // A single .vt input packed with -o <name>.vtp becomes entry <name>.vt
        // so that `import <name>` finds it as a plain module; several inputs
        // form a library package whose entries keep their own names.
        bool singleModule = files.size() == 1 && projectDir.empty() &&
                            lower_ext(files[0]) == ".vt" &&
                            lower_ext(out) == ".vtp";
        for (auto& f : files) {
            std::string entryName =
                singleModule ? basename_no_ext(out) + ".vt" : basename_of(f);
            if (!add_entry(f, entryName)) {
                std::fprintf(stderr, "error: %s\n", err.c_str());
                return 1;
            }
        }
        for (size_t i = 0; i < projectFiles.size(); ++i)
            if (!add_entry(projectFiles[i].first, projectFiles[i].second)) {
                std::fprintf(stderr, "error: %s\n", err.c_str());
                return 1;
            }
        // 3. 递归收集并打包依赖文件（.vt extdef / PE 导入表）
        for (auto& f : files)
            if (!collect_deps(f)) {
                std::fprintf(stderr, "error: %s\n", err.c_str());
                return 1;
            }
        for (size_t i = 0; i < projectFiles.size(); ++i)
            if (!collect_deps(projectFiles[i].first)) {
                std::fprintf(stderr, "error: %s\n", err.c_str());
                return 1;
            }
        std::set<std::string> depSeen;
        for (size_t i = 0; i < depQueue.size(); ++i) {
            std::string dep = depQueue[i];
            if (!depSeen.insert(dep).second) continue;
            if (!add_entry(dep, basename_of(dep))) {
                std::fprintf(stderr, "error: %s\n", err.c_str());
                return 1;
            }
            if (!collect_deps(dep)) {
                std::fprintf(stderr, "error: %s\n", err.c_str());
                return 1;
            }
        }
        if (!write(out, entries, err)) {
            std::fprintf(stderr, "error: %s\n", err.c_str());
            return 1;
        }
        std::printf("packed %zu file(s) -> %s\n", entries.size(), out.c_str());
        return 0;
    }

    if (cmd == "list" || cmd == "extract") {
        if (argc < 3) {
            usage(argv[0]);
            return 1;
        }
        std::string pkg = argv[2];
        std::string outdir = ".";
        if (cmd == "extract") {
            for (int i = 3; i < argc; ++i)
                if (std::string(argv[i]) == "-o" && i + 1 < argc)
                    outdir = argv[++i];
        }
        std::vector<Entry> entries;
        std::string err;
        if (!read_entries(pkg, entries, err)) {
            std::fprintf(stderr, "error: %s\n", err.c_str());
            return 1;
        }
        if (cmd == "list") {
            for (auto& e : entries)
                std::printf("%-30s %zu bytes\n", e.name.c_str(), e.data.size());
        } else {
            std::error_code dec;
            std::filesystem::create_directories(outdir, dec);
            for (auto& e : entries) {
                // Entries may carry a relative path (vmake project mode);
                // refuse absolute paths and '..' so extraction cannot escape
                // outdir.
                if (e.name.empty() || is_abs_path(e.name) ||
                    e.name.find("..") != std::string::npos) {
                    std::fprintf(stderr, "skipped unsafe entry: %s\n",
                                 e.name.c_str());
                    continue;
                }
                std::string path = join_path(outdir, e.name);
                std::filesystem::path pp(path);
                if (pp.has_parent_path())
                    std::filesystem::create_directories(pp.parent_path(), dec);
                FILE* fo = std::fopen(path.c_str(), "wb");
                if (!fo) {
                    std::fprintf(stderr, "cannot write %s\n", path.c_str());
                    return 1;
                }
                std::fwrite(e.data.data(), 1, e.data.size(), fo);
                std::fclose(fo);
                std::printf("extracted %s\n", path.c_str());
            }
        }
        return 0;
    }

    if (cmd == "init") {
        std::string dir = ".";
        std::string name;
        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--name" && i + 1 < argc)
                name = argv[++i];
            else
                dir = a;
        }
        Manifest m;
        bool exists = read_manifest(dir, m);
        if (name.empty())
            name = basename_of(std::filesystem::absolute(dir).string());
        if (!exists || m.name.empty()) m.name = name;
        if (m.version.empty()) m.version = "0.1.0";
        if (!write_manifest(dir, m)) {
            std::fprintf(stderr, "cannot write %s\n",
                         join_path(dir, "vtpm.json").c_str());
            return 1;
        }
        std::printf("%s %s\n", exists ? "updated" : "created",
                    join_path(dir, "vtpm.json").c_str());
        return 0;
    }

    if (cmd == "add") {
        if (argc < 3) {
            usage(argv[0]);
            return 1;
        }
        std::string target;
        std::string version = "*";
        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--version" && i + 1 < argc)
                version = argv[++i];
            else
                target = a;
        }
        if (target.empty()) {
            usage(argv[0]);
            return 1;
        }
        Manifest m;
        read_manifest(".", m);
        if (m.name.empty())
            m.name = basename_of(std::filesystem::absolute(".").string());
        if (m.version.empty()) m.version = "0.1.0";
        std::string key, spec;
        if (file_exists(target)) {
            key = basename_no_ext(target);
            spec = target;
        } else {
            key = target;
            spec = version;
        }
        bool replaced = false;
        for (auto& d : m.deps)
            if (d.first == key) {
                d.second = spec;
                replaced = true;
            }
        if (!replaced) m.deps.push_back(std::make_pair(key, spec));
        if (!write_manifest(".", m)) {
            std::fprintf(stderr, "cannot write vtpm.json\n");
            return 1;
        }
        std::printf("%s %s = %s\n", replaced ? "updated" : "added", key.c_str(),
                    spec.c_str());
        return 0;
    }

    if (cmd == "install") {
        std::string dir = ".";
        bool dirSet = false;
        std::string registryArg;
        std::vector<std::string> explicitLibs;
        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--registry" && i + 1 < argc) {
                registryArg = argv[++i];
            } else if (!dirSet && is_directory(a)) {
                dir = a;
                dirSet = true;
            } else {
                explicitLibs.push_back(a);
            }
        }

        Manifest m;
        bool hasManifest = read_manifest(dir, m);

        // Registry resolution (shared with `publish`): --registry > env >
        // config registry.path > <project>/vortex-libs, with an automatic clone
        // of $VORTEX_LIBS_URL/config registry.url when the default is missing.
        std::string registry, regErr;
        if (!resolve_registry(m, dir, registryArg, /*softFailure=*/true,
                              registry, regErr)) {
            std::fprintf(stderr, "cannot resolve registry: %s\n",
                         regErr.c_str());
            return 1;
        }

        if (!hasManifest && explicitLibs.empty()) {
            std::fprintf(stderr,
                         "no vtpm.json in %s (run `vtpm init`) and no library "
                         "name given\n",
                         dir.c_str());
            return 1;
        }

        std::string mods = join_path(dir, "vt_modules");
        std::error_code ec;
        std::filesystem::create_directories(mods, ec);
        int missing = 0;

        auto install_one = [&](const std::string& name,
                               const std::string& spec) {
            // `user/lib` keeps the full name for the registry lookup, but local
            // files use the leaf part.
            std::string leaf = name;
            size_t slash = name.find_last_of("/\\");
            if (slash != std::string::npos) leaf = name.substr(slash + 1);

            std::string src;
            // 1) a local .vtp path recorded in the manifest
            if (!spec.empty() && file_exists(spec))
                src = spec;
            else if (slash == std::string::npos) {
                // 2) <project>/<name>.vtp
                std::string local = join_path(dir, leaf + ".vtp");
                if (file_exists(local)) src = local;
            }
            if (!src.empty()) {
                std::string dst = join_path(mods, leaf + ".vtp");
                if (!copy_file(src, dst)) {
                    std::fprintf(stderr, "cannot install %s -> %s\n",
                                 src.c_str(), dst.c_str());
                    ++missing;
                    return;
                }
                std::printf("installed %s -> %s\n", leaf.c_str(), dst.c_str());
                return;
            }
            // 3) the vortex-libs registry
            std::string err;
            if (!install_from_registry(registry, name, dir, err)) {
                std::fprintf(stderr, "missing dependency: %s (%s)\n",
                             name.c_str(), err.c_str());
                ++missing;
            }
        };

        if (hasManifest)
            for (auto& d : m.deps) install_one(d.first, d.second);
        for (auto& name : explicitLibs) install_one(name, "");

        if (missing) {
            std::fprintf(stderr, "%d dependence(s) not installed\n", missing);
            if (!std::filesystem::is_directory(registry, ec))
                std::fprintf(
                    stderr,
                    "hint: `vtpm install <user>/<lib>` reads the registry;\n"
                    "  clone it manually: git clone "
                    "https://github.com/i8donkey/vortex-libs\n"
                    "  or pass --registry <dir>\n");
        }
        return missing ? 1 : 0;
    }

    if (cmd == "config") {
        std::vector<std::string> pos;
        bool unset = false, list = false;
        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--unset")
                unset = true;
            else if (a == "--list" || a == "-l")
                list = true;
            else
                pos.push_back(a);
        }
        Manifest m;
        bool exists = read_manifest(".", m);
        auto ensure_defaults = [&]() {
            if (m.name.empty())
                m.name = basename_of(std::filesystem::absolute(".").string());
            if (m.version.empty()) m.version = "0.1.0";
        };

        if (list || pos.empty()) {
            if (!exists || m.config.empty()) {
                std::printf("(no config entries)\n");
                return 0;
            }
            for (auto& kv : m.config)
                std::printf("%s = %s\n", kv.first.c_str(), kv.second.c_str());
            return 0;
        }
        if (unset) {
            if (!exists) {
                std::fprintf(stderr, "no vtpm.json in the current directory\n");
                return 1;
            }
            bool removed = cfg_unset(m, pos[0]);
            write_manifest(".", m);
            std::printf(removed ? "unset %s\n" : "%s was not set\n",
                        pos[0].c_str());
            return removed ? 0 : 1;
        }
        if (pos.size() == 1) {
            std::string v = exists ? cfg_value(m, pos[0]) : "";
            if (v.empty()) {
                std::fprintf(stderr, "%s is not set\n", pos[0].c_str());
                return 1;
            }
            std::printf("%s\n", v.c_str());
            return 0;
        }
        ensure_defaults();
        cfg_set(m, pos[0], pos[1]);
        if (!write_manifest(".", m)) {
            std::fprintf(stderr, "cannot write vtpm.json\n");
            return 1;
        }
        std::printf("%s = %s\n", pos[0].c_str(), pos[1].c_str());
        return 0;
    }

    if (cmd == "publish") {
        std::string dir = ".";
        bool dirSet = false, push = true;
        std::string registryArg, userArg, linkArg, versionArg;
        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--registry" && i + 1 < argc)
                registryArg = argv[++i];
            else if (a == "--user" && i + 1 < argc)
                userArg = argv[++i];
            else if (a == "--link" && i + 1 < argc)
                linkArg = argv[++i];
            else if (a == "--version" && i + 1 < argc)
                versionArg = argv[++i];
            else if (a == "--no-push")
                push = false;
            else if (!dirSet && is_directory(a)) {
                dir = a;
                dirSet = true;
            } else {
                std::fprintf(stderr, "unknown argument: %s\n", a.c_str());
                return 1;
            }
        }

        Manifest m;
        if (!read_manifest(dir, m)) {
            std::fprintf(stderr, "no vtpm.json in %s (run `vtpm init` first)\n",
                         dir.c_str());
            return 1;
        }
        if (m.name.empty())
            m.name = basename_of(std::filesystem::absolute(dir).string());
        std::string version = versionArg.empty()
                                  ? (m.version.empty() ? "0.1.0" : m.version)
                                  : versionArg;
        std::string user =
            userArg.empty() ? cfg_value(m, "publish.user") : userArg;
        if (user.empty()) {
            std::fprintf(stderr,
                         "publish: author is required (--user <name> or "
                         "`vtpm config publish.user <name>`)\n");
            return 1;
        }
        std::string link =
            linkArg.empty() ? cfg_value(m, "publish.link") : linkArg;
        if (link.empty()) link = git_origin(dir);
        if (link.empty()) {
            std::fprintf(
                stderr,
                "publish: Link is required (--link <git-url>, "
                "`vtpm config publish.link <url>`, or a git origin remote)\n");
            return 1;
        }
        std::string author = cfg_value(m, "publish.author");
        if (author.empty()) author = user;
        std::string license = cfg_value(m, "publish.license");
        if (license.empty()) license = "MIT";

        std::string registry, regErr;
        if (!resolve_registry(m, dir, registryArg, /*softFailure=*/false,
                              registry, regErr)) {
            std::fprintf(stderr, "cannot resolve registry: %s\n",
                         regErr.c_str());
            return 1;
        }

        std::string entry = join_path(join_path(registry, user), m.name);
        std::error_code ec;
        std::filesystem::create_directories(entry, ec);

        {
            std::ostringstream js;
            js << "{\n"
               << "  \"Name\": \"" << json_escape(m.name) << "\",\n"
               << "  \"Author\": \"" << json_escape(author) << "\",\n"
               << "  \"Version\": \"" << json_escape(version) << "\",\n"
               << "  \"Description\": \"" << json_escape(m.description)
               << "\",\n"
               << "  \"Link\": \"" << json_escape(link) << "\",\n"
               << "  \"License\": \"" << json_escape(license) << "\"\n}\n";
            std::string text = js.str();
            std::string path = join_path(entry, "lib.json");
            FILE* f = std::fopen(path.c_str(), "wb");
            if (!f) {
                std::fprintf(stderr, "cannot write %s\n", path.c_str());
                return 1;
            }
            std::fwrite(text.data(), 1, text.size(), f);
            std::fclose(f);
        }
        for (const char* lname : {"LICENSE", "LICENSE.md", "LICENSE.txt"}) {
            std::string lp = join_path(dir, lname);
            if (file_exists(lp)) {
                copy_file(lp, join_path(entry, lname));
                break;
            }
        }

        // Also produce the distributable package for a release upload.
        std::string srcRoot =
            is_directory(join_path(dir, "src")) ? join_path(dir, "src") : dir;
        std::string distDir = join_path(dir, "dist");
        std::filesystem::create_directories(distDir, ec);
        std::string pkgPath =
            join_path(distDir, m.name + "-" + version + ".vtp");
        std::string pkgErr;
        if (package_library(srcRoot, m.name, pkgPath, dir, pkgErr))
            std::printf("packed %s\n", pkgPath.c_str());
        else
            std::fprintf(stderr, "warning: cannot build package: %s\n",
                         pkgErr.c_str());

        std::printf("published %s/%s v%s -> %s\n", user.c_str(), m.name.c_str(),
                    version.c_str(), entry.c_str());

        if (push) {
            if (!std::filesystem::exists(join_path(registry, ".git"), ec)) {
                std::printf(
                    "note: %s is not a git repository; the entry was written "
                    "locally\n",
                    registry.c_str());
            } else {
                run_command("git -C \"" + registry + "\" add \"" + user + "/" +
                            m.name + "\"");
                std::string msg =
                    "publish " + user + "/" + m.name + " v" + version;
#ifdef _WIN32
                const char* quiet = " > NUL 2>&1";
#else
                const char* quiet = " > /dev/null 2>&1";
#endif
                run_command("git -C \"" + registry + "\" commit -m \"" + msg +
                            "\"" + quiet);
                if (run_command("git -C \"" + registry + "\" push") != 0) {
                    std::fprintf(stderr,
                                 "git push failed; the commit is kept in %s\n",
                                 registry.c_str());
                    return 1;
                }
                std::printf("pushed to %s\n", registry.c_str());
            }
        }
        return 0;
    }

    usage(argv[0]);
    return 1;
}