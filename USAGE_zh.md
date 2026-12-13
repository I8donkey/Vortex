# Vortex 使用指南

> English version: [USAGE.md](USAGE.md)

**版本：** 1.1

本文是 Vortex 的完整操作参考。README 负责语言参考；本文给出全部 CLI 命令、标准库模块签名、错误处理与回归测试流程。

***

## 1. 组件

| 程序                    | 作用                          |
| --------------------- | --------------------------- |
| `vortex`              | 树遍历**解释器**                  |
| `vtcc`                | **LLVM 原生编译器**（`.vt` → exe） |
| `vortex_editor`       | 集成运行 + 编译的 Qt 编辑器           |
| `vtpm`                | `.vt` → `.vtp` 打包工具（LZMA2）      |
| `vmake`               | CMake 风格构建工具（`.vt` 与 C/C++）  |
| `libvortex_runtime.a` | 编译产物链接的静态运行时库               |

构建后所有二进制发布到 `bin/` 目录。

***

## 2. CLI 参考

### 2.1 `vortex` —— 解释器

```sh
vortex <file.vt> [args...]
```

运行 `.vt` 脚本（解释器执行），支持完整语言。

### 2.2 `vtcc` —— 原生编译器

```
vtcc build <file.vt> [-o out.exe] [-O0|-O1|-O2|-O3] [--asm] [--debug]
vtcc --help
```

**参数**

| 选项           | 说明                         |
| ------------ | -------------------------- |
| `<file.vt>`  | 待编译的源文件                    |
| `-o out.exe` | 输出可执行文件路径（默认 `<file>.exe`） |
| `-O0`        | 最小化优化                      |
| `-O1`        | 基础优化                       |
| `-O2`        | 默认优化级别（缺省使用）               |
| `-O3`        | 激进优化                       |
| `--asm`      | 额外产出 `.s` 汇编清单             |
| `--debug`    | 生成 DWARF 调试信息              |
| `--help`     | 打印帮助                       |

**产物** —— 编译 `foo.vt` 会得到：

- `foo.exe` —— 原生可执行文件（静态链接 `libvortex_runtime.a`）。

- `foo.exe.ll` —— 生成的 LLVM IR（保留用于诊断）。

- `foo.exe.o` —— 目标文件。

- `foo.exe.s` —— 仅 `--asm` 时产生。

**示例**

```sh
vtcc build hello.vt -o hello.exe
./hello.exe            # 直接运行编译产物
```

**调试会话（`--debug`）**

```sh
vtcc build prog.vt -o prog.exe --debug
# prog.exe 携带 DWARF 信息：函数断点、调用栈、近似行号（LLVM 23 格式）。
```

**模块** —— 用户模块（`import <名称>;`）会被内联进编译单元；`import` 在入口脚本所在目录、当前目录及各自的 `vt_modules/` 查找 `<名称>.vt`/`.vtp`。模块自身的 `import` 以**该模块所在目录**为基准解析，因此模块可以导入同目录的兄弟模块。未显式标注类型的函数参数会根据调用点和字符串拼接用法推断，跨模块传递/返回 `str` 已支持。

**优化示例**

```sh
vtcc build prog.vt -O3 --asm
```

***

### 2.3 `vtpm` —— 打包工具（.vt → .vtp，LZMA2/7z 压缩）

```
vtpm pack [-o out.vtp] <file.vt> [file2.vt ...]
vtpm pack [-o out.vtp] <vmake 工程目录>
vtpm list <pkg.vtp>
vtpm extract <pkg.vtp> [-o dir]
vtpm init [dir] [--name <name>]
vtpm add <name-or-path> [--version <v>]
vtpm install [dir] [--registry <dir|url>] [<lib|user/lib> ...]
vtpm config [--list] [<key> [<value>]] | --unset <key>
vtpm publish [dir] [--registry <dir|url>] [--user <name>]
             [--link <git-url>] [--version <v>] [--no-push]
```

- `pack`：把一个或多个 `.vt` 打包为压缩的 `.vtp`；单个 `.vt` 且 `-o name.vtp` 时条目名为 `name.vt`，多个文件则各自保留文件名（库包）。
- `list` / `extract`：列出条目 / 解包还原。
- `init`：在目录中生成包清单 `vtpm.json`（`name`、`version`、`dependencies`）。
- `add`：把依赖写入 `vtpm.json`；参数是本地 `.vtp`/`.vt` 路径时记录路径，否则记录版本号。
- `install`：把依赖安装到 `vt_modules/`，`import` 会自动在该目录查找。
- `config`：读写工程设置（存在 `vtpm.json` 的 `config` 对象）。
- `publish`：按注册表规范生成库条目并（默认）提交推送。

**从 vortex-libs 注册表安装。** `install` 接受 `lib` 或 `user/lib`（大小写不敏感）。每个依赖按以下顺序解析：

1. `vtpm.json` 里记录的本地路径，或工程目录下的 `<name>.vtp`；
2. vortex-libs 注册表：`<registry>/<用户名>/<库名>/lib.json|lib.toml`。

注册表位置优先级：`--registry <dir|url>` → `$VORTEX_LIBS_DIR` → 配置项 `registry.path` → `<工程>/vortex-libs`。

- 显式给出的 URL 必须克隆成功（失败直接退出 1），克隆到 `vt_modules/.cache/vortex-libs`（已有 `.git` 则复用）。
- 使用默认位置且目录不存在时，自动克隆 `$VORTEX_LIBS_URL` → 配置项 `registry.url` → `https://github.com/i8donkey/vortex-libs`；克隆失败只警告，仍可安装本地 `.vtp`。

```sh
git clone https://github.com/i8donkey/vortex-libs
vtpm install                      # 安装 vtpm.json 里的全部依赖
vtpm install mylib                # 只安装某个库
vtpm install alice/mylib          # 指定作者
vtpm install --registry ../vortex-libs mylib
```

**配置（`vtpm config`）。** 键值保存在 `vtpm.json` 的 `config` 中，可覆盖注册表位置/URL、缓存目录与发布信息：

```sh
vtpm config registry.url https://mirror.example/vortex-libs.git
vtpm config registry.path ../vortex-libs
vtpm config cache.dir .cache/vtpm
vtpm config publish.user alice
vtpm config publish.link https://github.com/alice/mylib.git
vtpm config --list
vtpm config registry.path            # 读取
vtpm config --unset registry.path
```

可用键：`registry.url`、`registry.path`、`cache.dir`、`publish.user`、`publish.link`、`publish.author`、`publish.license`。

**发布（`vtpm publish`）。**

```sh
vtpm publish                       # 发布当前工程
vtpm publish --user alice --link https://github.com/alice/mylib.git
vtpm publish --registry ../vortex-libs --no-push
```

- 读取 `vtpm.json` 的 `name`/`version`/`description`；`--user`/`publish.user` 必填，`--link`/`publish.link` 或工程的 `git remote origin` 作为 `Link`。
- 生成 `<registry>/<user>/<name>/{lib.json,LICENSE}`，并额外打包 `dist/<name>-<version>.vtp` 便于随 Release 分发。
- 注册表是 git 仓库时默认 `git add/commit/push` 该条目；`--no-push` 只写本地。

库清单示例（`lib.json`；`lib.toml` 为 `Name = "..."` 形式）：

```json
{
  "Name": "mylib",
  "Author": "alice",
  "Version": "1.0.0",
  "Description": "demo library",
  "Link": "https://github.com/alice/mylib.git",
  "License": "MIT"
}
```

- `Link` 为 git 地址时自动克隆（浅克隆，缓存到 `cache.dir`，默认 `vt_modules/.cache/`）；为本地目录时直接使用；为空时使用注册表目录内的 `src/`。
- 安装产物为 `vt_modules/<库名>.vtp`，条目取自库仓库的 `src/*.vt`（保留相对路径）。
- 若库含 `src/main.vt`，会额外生成 `<库名>.vt` 别名，因此可直接 `import mylib; mylib.func()`；
  库内 `main.vt` 对其他模块的 `import` 会在同一个 `.vtp` 内解析。
- 若库有多个 `.vt` 且没有 `main.vt`，按命名空间使用：`import mylib; mylib.<文件名>.func()`。
- 缺少依赖时返回非 0，并提示先克隆注册表或传入 `--registry`。
- `vt_modules/` 同时被解释器、`vtcc` 与 `vmake` 搜索；vmake 工程的 `.vt` 目标可直接 `import mylib;`。

**库包与命名空间。** 由多个 `.vt` 打成的 `.vtp` 可以直接作为命名空间导入：

```sh
vtpm pack a.vt b.vt -o mylib.vtp
```

```vt
import mylib;
print(mylib.a.func());   # a.vt 中的 func
print(mylib.b.other());  # b.vt 中的 other
```

条目名（去掉 `.vt`）就是子模块名。若包内恰好有 `<包名>.vt` 条目，则按普通单模块解析。

`.vtp` 是私有二进制容器（`VTPD` 头 + 条目表 + LZMA2 压缩负载），首页 Core/解释器/编译器共用 `liblzma` 读写。

**vmake 工程模式。** 当打包目标是 vmake 工程（含 `VmakeLists.txt` 的目录，或当前目录就是工程根）时，`pack` 会把工程脚本引用到的所有东西一并纳入：

- 脚本本身：`VmakeLists.txt`、`include(...)` 的 `.vmake` 模块、`add_subdirectory(...)` 的子目录（递归展开）；
- 脚本中出现的、确实存在的文件：源码（`add_executable`/`add_library`/`target_sources`）、`configure_file` 输入、`install(FILES ...)` 等；
- 脚本中出现的目录里的头文件（如 `target_include_directories` 指定的 include 目录）；
- 条目名保留相对工程根的路径，`extract` 会自动重建子目录。

```sh
vtpm pack . -o demo.vtp          # 在 vmake 工程内：打包整个工程
vtpm pack path/to/project -o demo.vtp
vtpm pack --project path/to/project
vtpm pack --no-project main.cpp  # 只打列出的文件，忽略所在工程
```

文本扫描不会展开 `file(GLOB ...)`（这由 `vmake` 负责），`${VAR}` 这类变量也会跳过。

**自动打包依赖。** `pack` 还会收集并打入程序依赖的文件：

- 对每个 `.vt` 输入，扫描 `extdef ... from "<库>"` 子句，把引用的库加入包（相对 `.vt` 所在目录优先，其次当前目录）。
- 对每个 `.exe`/`.dll` 输入，用 `objdump -p` 读取 PE 导入表，递归加入与输入同目录的导入 DLL（找不到的系统 DLL 跳过）。
- 显式列出的文件按文件名去重并保留原文件名；工程文件保留相对路径。

```sh
# 打入 mymath.vt 以及（经 extdef from 引用的）libzlib.dll
vtpm pack mymath.vt -o mymath.vtp
```

> 打包程序运行时，被带入的 DLL 仍需可解析（放到可执行文件同目录，或在 `PATH` 上）。

### 2.4 用户源码模块（`import <name>.vt` / `.vtp`）

`import` 不仅能导内置/扩展模块，还可导入用户源码模块：

```vt
# mymath.vt
def add(a, b) { return a + b; }
```

```vt
import mymath;
print(mymath.add(2, 3));
```

- 解析顺序：先内置/扩展模块，再按**脚本所在目录 / 当前目录 / 两者的 `vt_modules/`**查找 `<name>.vt` 或 `<name>.vtp`。模块内部的 `import` 以**该模块所在目录**为基准解析，因此兄弟模块不受调用方 cwd 影响。
- `.vtp` 里的条目名为 `<name>.vt`（即 `vtpm pack mymath.vt` 默认产物）。
- 模块顶层 `def`/常量/全局 成为模块成员；解释器每次 `import` 执行一次并缓存。
- 编译器（`vtcc`）同样支持：把模块源码内联进编译单元，模块函数以 `模块名.函数名` 静态链接。类型层面用户函数参数/返回支持 `int`/`float`/`str`/`bool`，未标注参数可由调用点推断。编译端 `int / int` 与解释器一致为真除，`//`、`%` 两端均为 Python floor 语义。

### 2.5 `vmake` — 构建工具

轻量的 CMake 风格配置/构建工具：读取 `VmakeLists.txt`，把选项存进 `VmakeCache.txt`，生成 **Ninja** 构建文件。

| 选项 | 含义 |
|---|---|
| `-S <dir>` | 源码目录（默认 `.`） |
| `-B <dir>` | 构建目录（默认 `.`） |
| `-D <var>[:<type>]=<value>` | 创建/更新缓存条目 |
| `-U <glob>` | 删除匹配的缓存条目 |
| `-G <name>` | 生成器，目前仅实现 `Ninja` |
| `-C <file>` | 在项目文件之前预加载脚本 |
| `--fresh` | 删除 `VmakeCache.txt`/`build.ninja` 后重新配置 |
| `-L[A][H]`、`-LR <regex>` | 列出缓存变量 |
| `--install-prefix <dir>` | 安装前缀（写入缓存） |
| `--project-file <name>` | 指定另一个项目文件名 |
| `-N` | 只解析并打印目标，不写文件 |
| `-P <file>` | 执行脚本 |
| `--build <dir> [--target <t>] [-j <n>]` | 调用 `ninja` |
| `--run <dir> [--target <t>]` | 用解释器运行 `.vt` 目标 |
| `--install <dir>` | 调用 `ninja install` |
| `-E <cmd> ...` | `echo`、`copy`、`copy_if_different`、`make_directory`、`remove`、`remove_directory`、`cat`、`touch`、`compare_files` |

```sh
vmake -S . -B build -G Ninja -DVMAKE_BUILD_TYPE=Debug
vmake --build build -j 8
vmake --install build
```

支持的脚本命令：`vmake_minimum_required`、`project`、`set`/`unset`/`list`（`APPEND`、`PREPEND`、`LENGTH`、`GET`、`FIND`、`JOIN`、`INSERT`、`REMOVE_ITEM`、`REMOVE_AT`、`REVERSE`、`SORT`、`REMOVE_DUPLICATES`、`SUBLIST`、`FILTER`、`TRANSFORM`）、`add_executable`、`add_library`、`target_sources`、`target_include_directories`、`target_link_libraries`、`target_compile_definitions`、`target_compile_options`、`target_link_options`、`add_dependencies`、`set_target_properties`、`if`/`elseif`/`else`、`foreach`、`include`、`add_subdirectory`、`message`、`file(GLOB/MAKE_DIRECTORY/WRITE/COPY/RENAME/DOWNLOAD)`、`get_filename_component`、`configure_file`、`install`、`find_program`/`find_path`/`find_library`、`find_package(Threads|OpenMP)`、`execute_process`、`add_custom_command(OUTPUT)`、`add_custom_target`，以及 `try_compile`（源文件形式）。`${CMAKE_COMMAND}`、`${CMAKE_SOURCE_DIR}`、`${CMAKE_BINARY_DIR}` 及当前目录变体映射到对应的 vmake 路径。

**Vortex（`.vt`）目标。** 源文件为 `.vt` 的目标用 `vtcc` 编译：

```cmake
add_executable(vtapp main.vt)
set_target_properties(vtapp PROPERTIES VT_MAIN main.vt)   # 入口脚本（默认取第一个源）
target_vortex_modules(vtapp lib)                          # 额外的 import 搜索目录
```

```sh
vmake -S . -B build -G Ninja
vmake --build build        # vtcc build vt/main.vt -o bin/vtapp
vmake --run build          # vortex build/vt/main.vt
ninja -C build vtapp-run   # 等价的 Ninja 目标
```

行为说明：

- 配置时会把每个 `.vt` 源以及递归 `import` 到的模块复制进 `<build>/vt/`（并由 Ninja 的 `vcopy` 边保持同步），因此 `import <名称>` 对 `vtcc` 与解释器的解析结果一致，两端看到的是同一份源码。
- 嵌套 `import` 相对**声明它的模块所在目录**解析，所以模块可以引用同目录的其它模块。
- `.vt` 只支持可执行目标；同一目标混用 `.vt` 与 C/C++ 源会报配置错误。
- 不同目录下同名模块（basename 冲突）会报配置错误。
- `VMAKE_VTCC` / `VMAKE_VORTEX` 指定工具；默认优先用 `vmake` 同目录的可执行文件，否则用 `PATH` 上的 `vtcc` / `vortex`。
- `--run` 读取配置时写出的 `<build>/vmake_run.txt` 来定位所选目标的入口脚本。

限制：内置生成器只有 `Ninja`；除 Threads/OpenMP 外的 `find_package` 不会加载 CMake 包配置，只会将对应 `*_FOUND` 置为 `FALSE`；`add_custom_command` 仅支持 `OUTPUT` 形式（不支持 `TARGET`/`PRE_BUILD` 形式）；`try_compile` 支持直接编译源文件，不支持嵌套完整 CMake 工程。相关变量：`VMAKE_CXX_COMPILER`、`VMAKE_C_COMPILER`、`VMAKE_CXX_FLAGS`、`VMAKE_C_FLAGS`、`VMAKE_CXX_STANDARD`、`VMAKE_BUILD_TYPE`、`VMAKE_INSTALL_PREFIX`、`VMAKE_VTCC`、`VMAKE_VORTEX`，以及带 `<CONFIG>` 后缀的变体。

示例工程：`vmake/examples/hello`（C++）与 `vmake/examples/vtapp`（Vortex）。

***

## 3. 语言速查

完整参考见 [README\_zh.md](README_zh.md#语法参考)。语法借鉴 Python，采用显式类型：

```vt
# 注释
import math;

int x = 42;
float f = 1e3;
str s = "hi";

def add(a, b) { return a + b; }
object inc = lambda(v) { return v + 1; };

if (x > 0) { print("pos"); }
for (i in [1, 2, 3]) { print(i); }

# 引用
int v = 5;
~@v = 10;

# 异常
try { int z = int("bad"); }
catch(e) { print("caught: " + e); }
```

### 3.0.1 参数默认值

普通函数和类方法都可以用 `名字 = 表达式` 声明默认参数：

```vt
def greet(name, prefix = "hello") { return prefix + ":" + name; }
print(greet("bob"));          # hello:bob
print(greet("bob", "hi"));    # hi:bob
```

默认表达式会在函数/方法注册时求值一次，并在每次调用省略该实参时再次求值。它位于外围（调用者/注册处）作用域，求值时不会绑定前面的形参名。`vtcc` 会根据非整数默认值推断未显式声明的参数类型；缺少必填参数时在编译期报错。

### 3.0.2 命名参数与可变参数

调用时可以在位置参数之后按形参名传值：

```vt
def greet(name, prefix = "hello") { return prefix + ":" + name; }
print(greet(prefix = "yo", name = "bob"));   # yo:bob

class Box {
    def init(self, value = 5) { self.value = value; }
}
Box b = Box(value = 9);
```

命名参数适用于普通函数、方法、构造器和 lambda。同一个形参不能同时通过位置和命名传值；未知参数名以及仍缺少的必填参数都会报错。

末尾的 `*name` 形参把剩余位置参数收集为一个 list，不能通过命名方式传入。

```vt
def collect(first, *rest) { print(first); print(rest); }
collect(1, 2, 3);   # 1 / [2, 3]
```

`list.sort(lo = 0, hi = len(list), cmp = callback)` 原地排序 `[lo, hi)` 区间。回调接收两个元素，当第一个元素应排在第二个之前时返回 `1`/`true`。`cmp` 可以是 lambda 或具名函数，也可以作为第三个位置参数传入。未提供回调时按元素自然顺序比较。

### 3.0.3 常量

`const name = value;` 与 `const type name = value;` 定义只读绑定，必须提供初值。两个后端都会拒绝对常量名赋值、通过引用别名修改，以及通过 `@name`/`~ptr` 写入。对于 list、dict 和对象，该限制保护的是绑定本身，不递归禁止修改其内容。

### 3.0.4 容器方法与 range

两个后端支持一致的核心容器方法：

- 列表：`append(value[, pos])`、`append(value, count, pos)`、`insert(pos, value)`、`erase(lo[, hi])`（`hi` 含端点）、`clear`、`reverse`、`sort`、`shuffle([lo, hi[, seed]])`、`replace(old, new)` 或 `replace(lo, hi, list)`、`begin`、`end`、`slice(lo[, hi])`（`hi` 不含端点）、`copy`、`contains`、`find`、`count`、`remove`、`len`、`sum([lo, hi])`、`mean([lo, hi])`。
- 字典：`put`、`get`（可带默认值）、`get_str`、`contains`/`has`、`erase`、`pop`（可带默认值）、`setdefault`、`keys`、`values`、`items`、`popitem`、`clear`、`empty`、`copy`、`update`、`len`、`dict.fromkeys(keys[, default])`。
- 集合：`add`/`insert`、`remove`/`erase`、`contains`/`has`、`count`、`min`、`max`、`lower_bound`、`upper_bound`、`empty`、`clear`、`copy`、`union`、`intersection`、`difference`、`symmetric_difference`、`is_subset`、`is_superset`、`is_disjoint`、`len`。
- 无序集合（`undset`）：`insert`、`erase`、`contains`、`count`、`empty`、`clear`、`rehash`、`copy`、`union`、`intersection`、`difference`、`symmetric_difference`、`is_subset`、`is_superset`、`is_disjoint`、`len`。遍历顺序不固定。
- 栈：`push`、`pop`、`top`、`empty`、`len`、`clear`、`contains`、`copy`。
- 队列：`push`、`pop`、`front`、`back`、`empty`、`len`、`clear`、`contains`、`copy`。
- 字符串：`append(text[, pos])`、`append(char, count, pos)`、`erase(lo, hi)`、`replace(old, new)` 或 `replace(lo, hi, text)`、`find`、`count`、`slice`、`to_list`、`len`。两个后端的修改方法都会写回接收者变量。
- 序对/元组：`pair<A, B>(a, b)`、`tuple<A, B, ...>(...)`（显式类型声明也可用 `{...}` 花括号初始化）；序对用 `.first`/`.second`，元组用 `get<0>(t)`、`t.get(i)` 或 `t[i]` 读取字段；另有 `len` 与 `swap(other)`。
- 二进制缓冲区（`bin`）：`bin(str)` 按原始字节复制，`bin(int)` 生成 8 字节小端表示，`bin.encode(text)` 是字符串静态工厂；支持 `append`（字节或另一个 `bin`）、`erase`、`len`、`find`、`count`、`replace`（模式替换或区间替换）、`slice`、`hex`、`decode`、字节下标与 `b[i] = value`、`+` 拼接和 `==` 比较。打印时输出原始字节。

```vt
list<int> xs = [3, 1, 2, 1];
xs.append(4);
xs.insert(1, 9);
print(xs.contains(2));   # true
print(xs.find(1));       # 2
print(xs.count(1));      # 2
xs.reverse();
list<int> part = xs.slice(1, 4);   # 新列表，结束下标不含
xs.erase(0, 1);                    # 删除下标 0..1（含端点）

dict d = {1: 10, 2: 20};
d.put(3, 30);
dict copy = d.copy();
d.erase(1);
print(d.empty());
```

`list<str>` 与 `list<float>` 的 `contains`、`find`、`count`、`remove` 和默认 `sort` 均按元素值比较。`range(start, end[, step])` 生成整数列表，`end` 不含；步长为 0 是运行时错误。字符字面量与 `char(code)`/`unichar(code)` 按文本打印；`int(c)` 得到码点，`str(c)` 得到对应字符串（`char` 为单字节，`unichar` 编码为 UTF-8）。

`format(value[, spec])` 支持整数的 `X`/`x` 十六进制与 `.Nf` 定点格式（如 `format(255, "X")` → `"FF"`，`format(3.14159, ".2f")` → `"3.14"`）。不带格式说明时 `format(x)` 与 `str(x)` 相同，可用于 list、dict、pair、tuple 等复合值。`isinstance(value, "TypeName")` 使用与 `type()` 相同的类型显示名；类实例还会匹配其所有祖先类。

`dict` 字面量写作 `{key: value, ...}`；规范中的 `dict d = [(k, v), ...]` 序对列表形式以及 `dict([(k, v), ...])` 也可用。下标读取带运行时检查：字典缺键抛出 `KeyError`，list/tuple/str/bin 越界抛出 `IndexError`；带默认值的 `get` 不会抛异常。

`uint(x)`/`ulong(x)`（以及 `ushort` 声明别名）生成无符号 64 位值；当任一操作数为无符号值时，十进制打印、`str()`、`format(..., "x")`、算术、`//`、`%`、位移和比较均按无符号语义处理。`0xFFFFFFFFFFFFFFFF` 等十六进制整数字面量同样是无符号值。声明会保留初值的动态符号性（`uint x = -1` 仍表现为有符号 `int`，而 `ulong y = ulong(-1)` 保持无符号）。`enumerate(list[, start])` 返回 `(下标, 值)` 对，`zip(a, b, ...)` 返回元组；二者都可下标访问、通过 `.first`/`.second` 或元组下标解包，并可用 `for` 遍历。

### 3.0.5 删除与重绑定名字

`del x` 删除绑定；再次读取 `x` 会报错，直到重新声明。同一作用域内重新声明会复用原存储，因此捕获过它的闭包能看到新值。`del ~p` 将引用/地址别名指向的目标标记为 `None`；`del *` 清空当前作用域。函数内的 `global x;` 将 `x` 绑定到外层模块作用域；模块顶层的 `global x = value;` 等价于普通全局声明。

### 3.1 类与继承

```vt
class Point {
    int x;
    int y;
    def init(self, x, y) { self.x = x; self.y = y; }   # 构造方法
    def sum(self) { return self.x + self.y; }          # 方法
}

Point p = Point(3, 4);      # 构造 —— 调用 init
print(p.sum());             # 7
p.x = 10;                   # 字段可读写

class Point3(Point) {                              # 单继承
    int z;
    def init(self, x, y, z) { self.x = x; self.y = y; self.z = z; }
    def sum(self) { return self.x + self.y + self.z; }   # 重写
}
class Point4(Point3) { }     # 不写自己的 init —— 继承 Point3 的
Point4 s = Point4(1, 1, 1);
print(s.sum());             # 3
```

- `class` 体内声明字段（`<类型> <名字>;`）与方法（`def 名(self, ...) { ... }`）。
- `class Child(Parent)` 表示**单继承**（最多一个父类）。
- `init(self, ...)` 是构造方法，由 `Child(...)` 调用；子类若不写 `init`，使用最近的祖先的 `init`。
- 方法沿父链查找（子类优先），故 `sum()` 可被重写。
- 字段按「根 → 子」初始化，用 `obj.field` 访问。
- `type(实例)` 返回类名。

### 3.2 运算符重载

```vt
class node {
    int a; int b; int c;
    def init(self, a, b, c) { self.a = a; self.b = b; self.c = c; }
    def merge(self, other: node) { return node(self.a + other.a, self.b + other.b, self.c + other.c); }
}

node operator node x + node y { return x.merge(y); }              # 二元，同类型
node operator node x + int  k { return x.merge(node(k, k, k)); }   # 二元，混合类型
node operator - node x        { return node(-x.a, -x.b, -x.c); }   # 一元前缀
node operator > node x        { return x.merge(x); }               # 一元前缀

node p = node(1, 2, 3);
node r = p + node(10, 20, 30);   # -> 11
node s = -r;                     # 一元
node u = p + 5;                  # 混合操作数
```

- 二元形式：`<返回类型> operator(<优先级>) <左类型> <左名> <运算符> <右类型> <右名> { ... }` —— 为 `(左类型, 右类型)` 组合声明运算符。
- 一元前缀：`<返回类型> operator(<优先级>) <运算符> <类型> <名> { ... }` —— 前缀（`-`、`>`、`<` 等皆可）。
- 一元后缀：`<返回类型> operator(<优先级>) <类型> <名> <运算符> { ... }` —— 书写在操作数之后，函数体内对操作数的赋值会写回调用方变量（操作数须是变量）。
- 方括号形式：`<返回类型> operator(<优先级>) <左类型> <左名> [ <右类型> <右名> ] { ... }` —— 用 `x[i]` 调用，优先于内置下标。
- `def operator(...)` 表示没有显式返回类型（返回 `None`）。
- **优先级**（`>=1`，可省略，默认 1）：多个重载都能匹配时，数字小的优先；同数字时先声明者优先。
- **自定义符号**：运算符可由任意连续的运算符字符组成（如 `++++`、`$`、`$$`）；未与内置运算符冲突即可。
- 分派为**静态**（按操作数类型）；先试左操作数，再试右操作数。
- 声明必须在**顶层** —— 写在 `class` 体内是错误的。

```vt
def operator(1) int a ++++ { a += 5; }        # 后缀：x++++ 使 x 增加 5
int operator(5) $ int a { return a // 7; }    # 前缀：$x
int operator(1) float f [int a] { return (f - int(f)) * a; }   # 方括号：x[3]

int y = 0;
y++++;                                        # y == 5
print($100);                                  # 14
print(2.5[4]);                                # 2
```

> 注：`.vt` 的引用/地址变量与后缀、方括号、自定义符号运算符现在均由解释器和 `vtcc` 支持。`vtcc` 目前要求引用别名的初值必须是具有存储的变量；不支持的形式会在编译期给出明确错误。

### 3.2.1 引用变量与地址变量

```vt
int b = 10;
int ~a = b;      # 引用别名：a 与 b 是同一存储
a += 1;
print(b);        # 11
b = 100;
print(a);        # 100（读取总是指向 b）

int c = 5;
int @p = c;      # 地址变量：p 保存 c 的地址
~p += 1;         # 解引用后写回
print(c);        # 6
print(~p);       # 6
```

- `~name` 声明引用别名，初值必须是变量；对 `name` 的读、写、复合赋值都转发到目标变量。
- `@name` 声明地址变量，初值可以是变量名或一个 `@x` 地址；用 `~name` 读写。
- 别名可以链式传递（`int ~y = x; int ~z = y;` 后写 `z` 即写 `x`）。

`del x, y;` 删除名字绑定；之后再读取或给被删除的名字赋值都会报错。`del *;` 只清空当前作用域。`del ~p;` 不删除地址变量本身，而是把它指向的目标置为 `None`（读取时打印 `None`）；之后重新赋值即可恢复普通值。

在函数或 lambda 内，`global x;` 把 `x` 直接绑定到同名模块级变量，从而绕过同名局部变量。可写成 `global a, b;` 一次声明多个名字；对应模块级变量必须已经存在。在模块顶层，`global x = 初值;` 也会作为显式的模块级变量声明接受。

### 3.3 类型推导（`auto`）与解构

```vt
auto i = 3;                 # int
auto s = "asd";             # str
auto l = [1, 2, 3];         # list
auto t = (1, 2, 3);         # 元组字面量
auto d = {1: 1, 2: 2};      # 字典字面量
auto n = node(7, 8, 9);     # 实例

auto [t0, t1, t2] = t;             # 元组元素，按位置
auto [p, q] = (10, 20);            # pair / 二元组
auto [m, k] = [2, 3];              # 列表元素
auto [x, y, z] = node(4, 5, 6);    # 实例字段（根 → 子）

int add(int a, int b) { return a + b; }   # 显式返回类型
auto twice(int a) { return a * 2; }       # 返回类型推导
```

- `auto` **必须**有初值，类型取自初值。
- 解构只允许与 `auto` 搭配（`auto [a, b] = 表达式;`）。
- 解构出的元素统一按 `int` 处理（无论原类型）。
- 名字数量必须匹配：元组/列表/pair 按长度，实例按沿父链的字段总数。
- 支持来源：元组、pair、列表、类实例；其他来源会报错。
- 函数与方法也可使用 `auto` 返回类型。

### 3.4 异常：`raise` 与类型化 `catch`

```vt
try {
    raise Error("boom");           # 内建错误对象
} catch (Error e) {                # 类型化 catch（匹配 Error 及派生类型）
    print("caught:" + e);          # caught:boom
} finally {
    print("finally");
}

try { raise "plain"; } catch (e) { print(e); }   # 无类型 catch = 全捕获

try {
    int x = int("bad");            # 运行时抛类型化的 ValueError
} catch (ValueError e) {
    print("value-error:" + e);
}
```

- `raise <值>` 抛出；`<值>` 可以是内建错误对象，也可以是任意值。
- 内建错误类型：`Error`（基类）、`TypeError`、`ValueError`、`SintaxError`、`IndexError`、`ZeroDivisionError`。
- `catch (<类型> e)` 匹配 `<类型>` **及其派生类型**；不匹配的异常继续向外层 `try` 传播。
- `catch (e)`（不带类型）捕获一切；`finally` 总会执行。
- 未捕获的异常以消息中止程序。

### 3.5 精确十进制（`extfloat`）

```vt
extfloat a = 0.1ext;
extfloat b = 0.2ext;

print(a + b);              # 0.3
print(0.1 + 0.2ext);       # 0.3
print(1ext / 3ext);        # 0.3333333333333333333333333（25 位有效数字）
print(7ext // 3ext);       # 2
print(7ext % 3ext);        # 1
print(0.1ext ** 3ext);     # 0.001
print(a == 0.1ext);        # true

extfloat d = extfloat("1.25");
print(type(a));            # extfloat
print(int(2.9ext));        # 2  （向零截断）
print(float(0.5ext));      # 0.5
print(str(a));             # 0.1
```

- 字面量带 `ext` 后缀：`1ext`、`0.1ext`。
- `+ - * / // % **`、一元 `-` 与比较（`== < > …`）在十进制上精确运算。
- 与 `int`/`float` 混合运算时另一操作数被精确提升（`a + 1`、`1 + a`、`0.1 + 0.2ext`、`a + 0.5`）。
- 转换：`int()` 向零截断，`float()` 得到二进制 double，`str()` 得到规范十进制文本，`extfloat(str)` 解析。
- 结果精确到 25 位有效数字，两端逐字节一致。

### 3.6 外部 C 函数（`extdef`，Lib-O3）

```vt
extdef cstr zlibVersion() from "../bin/libzlib.dll";
extdef cuint crc32(cuint crc, cstr buf, cuint len) from "../bin/libzlib.dll";

print(zlibVersion());        # 1.3.1
print(crc32(0, "hello", 5)); # 907060870
```

语法：`extdef <c类型> <名字>(<c类型> <形参>, ...) [from "<库文件>"];`

| C 类型   | 含义              | Vortex 值 |
| -------- | ----------------- | --------- |
| `cint`   | 32 位有符号整型   | `int`     |
| `cuint`  | 32 位无符号整型   | `int`     |
| `clong`  | 64 位有符号整型   | `int`     |
| `culong` | 64 位无符号整型   | `int`     |
| `cdouble`| C `double`        | `float`   |
| `cstr`   | `char*`           | `str`     |
| `cptr`   | 不透明指针        | `int`     |

- **解释器**：运行时加载 `from` 指定的库（`LoadLibrary` + `GetProcAddress`）并转换实参/返回值。`cdouble` **形参**会给出明确报错（`cdouble` *返回值*可用）；最多支持 4 个形参。
- **`vtcc`**：发射外部声明；对每个 `from` 的 DLL 用 `gendef` + `dlltool` 生成 MinGW 导入库并加入链接命令 —— 无需手工链接。
- **`vtpm pack`**：把 `from` 引用的 DLL 一起打进包（并对作为输入的 `.exe`/`.dll` 递归扫描 PE 导入表）。
- 运行时该 DLL 必须可被解析（位于可执行文件同目录或在 `PATH` 上）。
- 错误：库缺失报 `cannot load library '<库>'`；符号缺失报 `symbol not found in '<库>'`。

***

## 4. 标准库模块

所有模块都需先 `import`。每个函数在解释器与编译产物中均可用。

### 4.1 `math`

常量：`pi`、`e`、`tau`、`inf`、`nan`。

| 函数                                                | 返回     | 说明                     |
| ------------------------------------------------- | ------ | ---------------------- |
| `sqrt(x)`                                         | double | 平方根                    |
| `cbrt(x)`                                         | double | 立方根                    |
| `pow(x,y)`                                        | double | `x**y`                 |
| `ipow(base,exp)`                                  | long   | 整数快速幂（平方-乘算法）           |
| `exp`、`log(x,base)`、`log2`、`log10`                | double | 对数                     |
| `sin/cos/tan/asin/acos/atan/atan2/sinh/cosh/tanh` | double | 三角函数                   |
| `floor`、`ceil`、`trunc`                            | long   | 取整                     |
| `round(x, ndigits=0)`                             | double | 四舍五入                   |
| `fmod`、`hypot`                                    | double | 浮点取模 / 斜边              |
| `fmin/fmax`、`min/max`、`abs/fabs`                  | 随参     | 最值 / 绝对值（int/float 感知） |
| `gcd`、`lcm`                                       | long   | 最大公约数 / 最小公倍数          |
| `isinf`、`isnan`                                   | bool   | 浮点判断                   |

```vt
import math;
double area = math.pi * 5.0 ** 2;
print(math.gcd(48, 18));   # 6
print(math.lcm(4, 6));     # 12
print(math.ipow(2, 10));   # 1024（精确整数，结果类型为 int）
```

- `ipow(base, exp)` 要求 `exp >= 0`；负指数抛出类型化的 `ValueError`。溢出按二补码回绕，两端一致。
- `gcd` 用绝对值上的欧几里得算法（`gcd(0, 0) == 0`）；`lcm` 为 `|a / gcd(a, b) * b|`（任一参数为 `0` 时结果为 `0`）。

### 4.2 `time`

| 函数                              | 返回            | 说明                              |
| ------------------------------- | ------------- | ------------------------------- |
| `time()`                        | double        | Unix 时间戳（秒）                     |
| `sleep(sec)`                    | None          | 暂停                              |
| `gmtime(ts)`                    | tuple         | UTC `(年,月,日,时,分,秒,星期,年日,isdst)` |
| `localtime(ts)`                 | tuple         | 本地时间元组                          |
| `mktime(t)`                     | double        | `localtime` 的逆                  |
| `strftime(fmt, t)`              | str           | 格式 `%Y %m %d %H %M %S %A %a`    |
| `strptime(s, fmt)`              | tuple         | 解析回去                            |
| `counter()` / `reset_counter()` | double / None | 高精度计时器                          |
| `process_time()`                | double        | CPU 时间                          |

```vt
import time;
tuple utc = time.gmtime(1700000000);
print(time.strftime("%Y-%m-%d", utc));
time.sleep(0.5);
```

### 4.3 `random`（梅森旋转）

| 函数                                                                    | 返回         | 说明          |
| --------------------------------------------------------------------- | ---------- | ----------- |
| `seed(a)`                                                             | None       | 设种子以便复现     |
| `random()`                                                            | double     | \[0,1)      |
| `uniform(a,b)`、`gauss(mu,sigma)`、`expovariate(l)`、`triangular(a,b,m)` | double     | 各种分布        |
| `randint(a,b)`、`randrange(s,e,step)`                                  | long       | 整数          |
| `choice(seq)`                                                         | object     | 取一个元素       |
| `choices(pop,w,k)`、`sample(pop,k)`                                    | list       | 可重复 / 不重复抽样 |
| `shuffle(lst)`                                                        | None       | 原地打乱        |
| `getstate()` / `setstate(s)`                                          | str / None | 保存 / 恢复生成器  |

```vt
import random;
random.seed(42);
print(random.randint(1, 6));
```

### 4.4 `thread`

提供线程、互斥锁、原子量、channel、线程池。

- `run(fn)`、`join(thread)`、`detach(thread)`、`sleep(ms)`、`yield()`、`id()`、`hardware()`。
- `mutex()`、`lock(m)`、`unlock(m)`、`trylock(m)`。
- `atomic(v)`、`atomic_get(a)`、`atomic_set(a, v)`、`atomic_add(a, delta)`、`atomic_cas(a, expected, desired)` → bool。
- `channel(capacity=0)`、`send(ch, value)`、`recv(ch)`、`try_recv(ch)`、`close(ch)`、`len(ch)`。
- `pool(n)`、`pool_submit(pool, fn)`、`pool_size(pool)`、`pool_shutdown(pool)`。

原生编译器目前支持整数 channel 负载和整数原子值。`try_recv` 在通道为空时返回 `None`；有值结果可打印、可与 `None` 比较，也可作为整数参与算术运算。

### 4.5 `log`

结构化日志工具。

### 4.6 `file`

文件系统操作（读写/属性/目录）。编译器后端全部转发。

| 函数                          | 返回         | 说明           |
| --------------------------- | ---------- | ------------ |
| `read(path)`                | str        | 读取整个文件       |
| `write(path, data)`         | None       | 覆盖写入         |
| `append(path, data)`        | None       | 追加写入         |
| `exists(path)`              | bool       | 路径是否存在       |
| `remove(path)`              | bool       | 删除文件/目录      |
| `rename(from,to)`           | bool       | 重命名          |
| `size(path)`                | int        | 字节大小（出错为 -1） |
| `isdir(path)` / `isfile(p)` | bool       | 类型判断         |
| `mkdir(path)`               | bool       | 创建目录（可多级）    |
| `rmdir(path)`               | bool       | 删除目录树        |
| `listdir(path)`             | list\[str] | 目录条目           |

```vt
import file;
file.write("a.txt", "hello\n");
print(file.read("a.txt"));
print(file.exists("a.txt"), file.size("a.txt"));
file.remove("a.txt");
```

### 4.7 `zip`（zlib）

| 函数                    | 返回         | 说明                  |
| --------------------- | ---------- | ------------------- |
| `add(path,name,data)` | None       | 添加或替换条目             |
| `extract(path,name)`  | str        | 读取条目（deflate/store） |
| `count(path)`         | int        | 条目数量                |
| `has(path,name)`      | bool       | 条目是否存在              |
| `names(path)`         | list\[str] | 条目名           |

```vt
import zip;
zip.add("a.zip", "k.txt", "hello hello");
print(zip.extract("a.zip", "k.txt"));
```

### 4.8 `xml` / `html`

轻量标记处理（转义/去转义/取文本）。

- `xml.escape(s)`、`xml.unescape(s)`、`xml.parse_text(xml, tag)`

- `html.escape(s)`、`html.unescape(s)`、`html.strip_tags(s)`

```vt
import xml;
import html;
print(xml.escape("a < b"));               # a &lt; b
print(xml.parse_text("<b>hi</b>", "b"));  # hi
print(html.strip_tags("<p>a &amp; b</p>")); # a & b
```

### 4.9 `sql`（SQLite）

内存或文件型 SQLite，通过不透明连接句柄操作。

| 函数                           | 返回     | 说明                |
| ---------------------------- | ------ | ----------------- |
| `open(path)`                 | handle | 打开数据库（`:memory:`） |
| `close(handle)`              | None   | 关闭数据库             |
| `execute(handle, sql)`       | int    | 受影响行数             |
| `table_exists(handle, name)` | bool   | 表是否存在             |
| `query_one(handle, sql)`     | str    | 第一行第一列            |
| `query(handle, sql)`         | list   | 表行（每行一个字符串列表）     |

```vt
import sql;
import file;
str db = "_vf_test.db"; file.remove(db);
object h = sql.open(db);
sql.execute(h, "CREATE TABLE t(id INTEGER, name TEXT)");
sql.execute(h, "INSERT INTO t VALUES(1, 'Alice')");
print(sql.execute(h, "DELETE FROM t WHERE id=1"));   # 1
sql.close(h);
```

> 说明：编译器后端转发 `open/close/execute/table_exists/query_one/query`。`query_one` 返回首行首列字符串，`query` 返回嵌套字符串列表（每行为一个字符串列表），编译产物支持对其直接 `for-in` 遍历与下标取值（`row[i]`）。
>
> `file.listdir`、`zip.names`、`os.listdir` 等返回字符串列表的函数同样在编译产物中可直接遍历。

### 4.10 `os`（进程与环境）

全部返回标量，解释器与编译产物均可用。

| 函数                      | 返回       | 说明                      |
| ----------------------- | -------- | ----------------------- |
| `getenv(name)`          | str      | 环境变量（未设为空串）             |
| `hasenv(name)`          | bool     | 环境变量是否已设                |
| `setenv(name, val)`     | bool     | 设置环境变量                  |
| `unsetenv(name)`        | bool     | 取消环境变量                  |
| `cwd()` / `chdir(path)` | str/bool | 获取/切换工作目录               |
| `pid()`                 | int      | 进程号                     |
| `platform()`            | str      | `"windows"` / `"linux"` |
| `home()`                | str      | 用户主目录                   |
| `tempdir()`             | str      | 临时目录                    |
| `path_join(a, b)`       | str      | 拼接路径段                   |

```vt
import os;
os.setenv("K", "hello");
print(os.getenv("K"));            # hello
print(os.platform());             # windows
print(os.path_join("a", "b"));    # a/b
```

### 4.11 `regex`（正则表达式，std::regex）

全部返回标量（bool/str/int），解释器与编译产物均可用。

| 函数                          | 返回   | 说明        |
| --------------------------- | ---- | --------- |
| `valid(pattern)`            | bool | 表达式是否可编译  |
| `match(pattern, s)`         | bool | 整个串是否匹配   |
| `search(pattern, s)`        | bool | 是否含匹配子串   |
| `find(pattern, s)`          | str  | 首个匹配子串    |
| `find_all(pattern, s)`      | str  | 全部匹配，逗号分隔 |
| `replace(pattern, s, repl)` | str  | 替换所有匹配    |
| `count(pattern, s)`         | int  | 匹配个数      |

```vt
import regex;
print(regex.match("[0-9]+", "12345"));     # true
print(regex.find_all("\\d+", "a1b2c3"));   # 1, 2, 3
print(regex.replace("\\d+", "x7", "[N]")); # x[N]
```

### 4.12 `json`（递归解析与序列化）

支持标量、数组和对象的递归解析；标量读取接口两端均可用。

| 函数                                                              | 返回        | 说明                |
| --------------------------------------------------------------- | --------- | ----------------- |
| `valid(s)`                                                      | bool      | 是否为合法 JSON        |
| `parse(s)`                                                      | value     | 递归解析对象/数组/标量      |
| `get(s, key)`                                                   | str       | 读取顶层成员；嵌套值保留 JSON 文本 |
| `parse_str(s)`                                                  | str       | 解析 JSON 字符串字面量    |
| `parse_int(s)` / `parse_float(s)`                               | int/float | 解析 JSON 数字        |
| `parse_bool(s)`                                                 | bool      | 解析 true/false     |
| `parse_array(s)`                                                | list      | 旧版数组转字符串列表辅助接口   |
| `stringify_str(v)`                                              | str       | 字符串 JSON 转义       |
| `stringify_int(v)` / `stringify_float(v)` / `stringify_bool(v)` | str       | 标量转 JSON          |
| `stringify(v)`                                                  | str       | 标量、列表/元组或字典转 JSON |

```vt
import json;
print(json.parse_str("\"hi\\n\""));
print(json.parse_int("42"));
print(json.stringify_str("a\"b"));   # "a\"b"

object user = json.parse("{\"name\":\"Alice\",\"tags\":[\"a\",\"b\"]}");
print(json.get(user, "name"));       # Alice
print(json.get(user, "tags"));       # ["a","b"]
print(json.stringify(user));         # 合法紧凑 JSON
print(json.stringify([1, "x", true]));
```

> 说明：解释器中 `json.parse` 返回原生 dict/list/标量；编译器将解析结果保存为规范 JSON 文本，`json.get` 对字符串成员返回解码文本，对嵌套对象/数组返回紧凑 JSON 文本，`json.stringify` 原样返回该文本。两个后端都可递归序列化列表、元组和字符串键字典；字典成员顺序不固定。

### 4.13 `base64`

标准 Base64 编解码。两个函数都返回 `str`，解释器与编译器均可用。

| 函数          | 返回  | 说明                  |
| ----------- | --- | ------------------- |
| `encode(s)` | str | Base64 编码           |
| `decode(s)` | str | Base64 解码（非法输入返回空串） |

```vt
import base64;
str e = base64.encode("hello");   # aGVsbG8=
print(base64.decode(e));          # hello
```

### 4.14 `datetime`

基于 proleptic-Gregorian 公历算法的日期辅助。全部返回标量，解释器与编译器均可用；日期使用 ISO `YYYY-MM-DD`。

| 函数                   | 返回  | 说明                |
| -------------------- | --- | ----------------- |
| `ymd(y, m, d)`       | str | 年月日 → ISO 日期      |
| `to_iso(epoch)`      | str | 纪元秒 → ISO 日期（UTC） |
| `from_iso(iso)`      | int | ISO 日期 → 纪元秒（UTC） |
| `today()`            | str | 今天 ISO 日期（UTC）    |
| `add_days(iso, n)`   | str | 加 `n` 天（可为负）      |
| `days_between(a, b)` | int | `b - a` 天数（带符号）   |

```vt
import datetime;
print(datetime.ymd(2024, 2, 29));          # 2024-02-29（闰年）
print(datetime.add_days("2024-01-01", 31)); # 2024-02-01
print(datetime.days_between("2024-01-01",
                            "2024-02-01")); # 31
```

### 4.15 `game2d`（2D，软件渲染）

图像、精灵、碰撞、绘制：

- 图像：`new_image(w,h)`、`checker_image(w,h,tile)`、`solid_image(w,h,r,g,b)`、`image_size(img)`、`image_w`、`image_h`。

- 精灵：`new_sprite(img,x,y)`、`sprite_move`、`sprite_setpos`、`sprite_pos`、`sprite_angle`、`sprite_scale`、`sprite_visible`、`sprite_collides(a,b)`、`sprite_contains(sp,x,y)`。

- 窗口/主循环：`set_window(w,h,t)`、`set_title`、`width`、`height`、`time`、`dt`、`running`、`set_fps`、`quit`。

- 绘制：`clear(r,g,b)`、`draw_rect`、`draw_circle`、`draw_line`、`draw_text`、`draw_image`、`draw_sprite`、`draw_all_sprites`、`key_down`、`set_key`、`set_mouse`。

```vt
import game2d;
object img = game2d.checker_image(8, 4, 2);
print(game2d.image_size(img));      # (8, 4)
```

### 4.16 `render3d`（软件光栅化）

带 Blinn-Phong 光照与深度缓冲的 CPU 光栅化；`render` 返回图像，尺寸用 `game2d` 校验：

- 场景：`new_scene`、`scene_add_node`、`scene_add_light`、`scene_set_ambient`、`scene_set_fog`。

- 相机：`new_camera_perspective`、`new_camera_ortho`、`camera_lookat`、`camera_set`、`camera_fov`。

- 网格：`mesh_box`、`mesh_sphere`、`mesh_plane`、`mesh_cylinder`；`new_node`、`node_attach_mesh`、`node_set_pos/rot/scale`、`node_add_child`。

- 材质/光源：`new_material`、`material_set_texture`、`new_texture_solid`、`new_texture_checker`、`new_light_dir`、`new_light_point`。

- 渲染：`render(scene, cam, w, h)` → 图像；`render_to_window`。

```vt
import render3d;
import game2d;
object scene = render3d.new_scene();
object cam = render3d.new_camera_perspective();
render3d.camera_lookat(cam, 0,0,5, 0,0,0);
object box = render3d.mesh_box(2.0, 2.0, 2.0);
object n = render3d.new_node(box);
render3d.scene_add_node(scene, n);
object img = render3d.render(scene, cam, 80, 60);
print(game2d.image_size(img));      # (80, 60)
```

### 4.17 `csv`（CSV 编解码，标量）

- `to_line(a...) -> str`：字段序列拼成一行 CSV，自动转义逗号/引号

- `count_fields(line, sep=",") -> int`、`field_at(line, index, sep=",") -> str`

- `quote(field, sep=",") -> str`、`parse_line(line, sep=",") -> str`：解析带引号的字段并输出规范化 CSV

- `row(line, sep=",") -> list[str]`：把一行拆成字符串列表

```vt
import csv;
print(csv.to_line("a", "x, y", "say \"hi\""));   # a,"x, y","say ""hi"""
print(csv.field_at("a;b;c", 1, ";"));            # b
```

### 4.18 `hash`（摘要）

- `md5(s)`、`sha1(s)`、`sha256(s)`：输出小写十六进制 `str`

```vt
import hash;
print(hash.md5("abc"));       # 900150983cd24fb0d6963f7d28e17f72
print(hash.sha256(""));       # e3b0c44298fc1c149afbf4c8996fb924...
```

### 4.19 `text`（字符串工具）

- 大小写：`upper`、`lower`、`title`

- 裁剪：`trim`、`ltrim`、`rtrim`

- 检索：`len`、`find`、`rfind`、`count`、`contains`、`starts_with`、`ends_with`

- 变换：`replace`、`slice`、`repeat`、`pad_left`、`pad_right`

- 字符：`char_at`、`ord`、`chr`

- 占位符插值：`format(fmt, args...)`（连续 `{}` 按序替换）

```vt
import text;
print(text.upper("hi"));                      # HI
print(text.trim("  x  "));                    # x
print(text.format("{} + {} = {}", 2, 3, 5));  # 2 + 3 = 5
print(text.chr(65));                          # A
```

### 4.20 `net`（网络 / HTTP，Windows）

- 编解码：`url_encode(s)`、`url_decode(s)`

- HTTP：`http_get(url) -> str`、`http_post(url, body) -> str`（基于 WinHTTP，返回响应体）

```vt
import net;
print(net.url_encode("a b"));                 # a%20b
print(net.url_decode("a%20b"));               # a b
str body = net.http_get("https://httpbin.org/get");
```

***

## 5. 错误处理与边界情况

- **编译错误**输出到 stderr 并返回非零退出码；例如 g++ 链接失败以 `[Link] g++ failed` 结束。

- **运行时异常**可能来自内建操作（如 `int("bad")` 抛类型化的 `ValueError`）或来自 `raise`。用 `try/catch` 捕获，可按类型过滤（`catch (ValueError e) { ... }`）；未捕获的异常会向上传播并以消息中止程序。内建错误类型：`Error`、`TypeError`、`ValueError`、`SintaxError`、`IndexError`、`ZeroDivisionError`。

- **外部 C 调用（`extdef`）**：库缺失报 `cannot load library '<库>'`，符号缺失报 `symbol not found in '<库>'`（均为运行时错误，可像其他异常一样捕获）。解释器不支持 `cdouble` 形参，且形参最多 4 个。编译端若找不到 `from` 的 DLL 或导入库生成失败，链接步骤以 `[Link] ...` 报错。

- **静态链接产物**：编译出的可执行文件使用 `-static`，无需运行时 DLL。

- **headless 的** **`game2d`/`render3d`**：无 SDL2 时回退到软件渲染，所有脚本保持可无头运行。

- **调试信息**：因 LLVM 23 调试格式原因，逐变量数值可能不精确；请用函数断点/调用栈做可靠单步。

***

## 6. 回归测试

`tests/runtest.ps1` 自动发现 `tests/*.vt`，两种校验方式：

- **正确性测试（推荐）**：存在 `tests/<name>.expected` 时，断言解释器退出码为 0 且 stdout 精确等于期望内容（CRLF/末尾换行不敏感）。若该名字同时位于编译器白名单，还会用 `vtcc` 构建并将原生输出与解释器对比。新增测试只需放入一对 `Foo.vt` + `Foo.expected` 即被自动纳入回归。
- **golden 测试**：无 `.expected` 时用 `vtcc` 编译并运行（含 `--debug` 复核），将 stdout/stderr 与解释器对比，保证两端语义一致。

常用参数：

```sh
powershell -ExecutionPolicy Bypass -File runtest.ps1          # 默认：白名单 + 所有带 .expected 的测试
powershell -ExecutionPolicy Bypass -File runtest.ps1 -a       # -a：把所有 .vt 都纳入 golden 验证
powershell -ExecutionPolicy Bypass -File runtest.ps1 -j 16    # -j：并行 worker 数
powershell -ExecutionPolicy Bypass -File runtest.ps1 -t 20    # -t：单步超时秒数（默认 20）
powershell -ExecutionPolicy Bypass -File runtest.ps1 -InterpOnly       # 只跑解释器（无需 vtcc）
powershell -ExecutionPolicy Bypass -File runtest.ps1 -Retries 2        # 解释器失败后重试次数
powershell -ExecutionPolicy Bypass -File runtest.ps1 -Skip a,b         # 跳过指定用例
powershell -ExecutionPolicy Bypass -File runtest.ps1 -JUnit report.xml # 生成 JUnit XML 报告
```

- `-InterpOnly` 只运行解释器并只要求退出码为 0；CI 在 Linux/macOS 与 release 产物上使用（release 的 `vtcc` 内嵌构建机运行时路径）。
- `-Retries <n>` 在解释器运行失败后重试（默认 1 次），因为线程相关用例偶发竞态。
- `-Skip <名称[,名称...]>` 跳过指定用例；非 Windows 主机自动跳过 `test_ffi`。
- `-JUnit <路径>` 输出 JUnit XML（GitHub Actions 的测试任务会读取并展示）。
- 环境变量 `CI=true` 时脚本不会等待按键。

每个运行/编译步骤超过 `-t` 秒会被强制终止并报 `FAIL (timeout)`，防止挂起测试拖垮整个套件。缺失 `.expected` 且不在白名单的 `.vt` 默认跳过（可用 `-a` 强制运行）。

覆盖用例（须全部通过）：标量与控制流、容器、引用（`@`/`~`）、异常（`raise`、类型化 `catch`）、闭包、类与继承、运算符重载、`auto`/解构、`type()`、`extfloat`、外部 C 调用（`extdef`）、模块（`math`/`time`/`random`/`log`/`file`/`zip`/`xml`/`html`/`sql`/`os`/`regex`/`json`/`base64`/`datetime`/`csv`/`hash`/`text`/`net`）、线程/channel，以及 `game2d`/`render3d`。带 `*.expected` 的测试（如 `test_x`、`test_atomic`、`test_log`、`test_mod_import`、`test_mathmod`）直接做输出精确校验。

> `extdef` 用例（`test_ffi`）会链接 DLL，套件运行前会把 `bin/libzlib.dll` 复制到编译产物旁边。

预期收尾（所有被选中的测试通过；`[n/N]` 总数会随新增测试增长）：

```
[1/N] errtest ... ok
...
================================
ALL PASS
```

CI（`.github/workflows/tests.yml`）在 Linux、Windows、macOS 三平台运行该套件，发布逐用例 JUnit 结果，并额外冒烟测试 `vmake`（C++ 示例与 `.vt` 示例；Windows 上会对比解释器与编译产物输出）。

## 7. 错误提示

运行时错误采用 gcc/clang 风格的 `文件:行:列: error: 消息` 格式，并附出错源码行与 `^` 定位；对未定义名字附带 `did you mean 'xxx'?` 建议：

```
err.vt:3:1: error: Undefined variable: 't'; did you mean 't1'?
  | print(t);
  | ^
```

编译器同样以 `file:line:col`（`Compile error: [codegen] ...`）报告词法/解析/代码生成错误，并对静态可判定的类型错误（如 `str + 数值`）直接报编译错误而非崩溃。

