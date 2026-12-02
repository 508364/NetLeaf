<div align="center">
  <img src="./Logo.svg" width="72" height="72" alt="NetLeaf Logo">
  <h1>NetLeaf</h1>
  <p><b>NetLeaf</b> 是一个现代化的、高性能的网络库，采用 <b>NL扩展系统</b> 架构，支持跨平台运行（Windows/Linux/macOS/Android）。提供 TCP/UDP、HTTP、WebSocket 和 MQTT 协议支持，内置智能路由、自动补全、多语言等扩展模块。</p>
  <img src="https://img.shields.io/badge/NetLeaf-v3.1.0-blue?style=for-the-badge" alt="NetLeaf Version">
  <img src="https://img.shields.io/badge/NL%E6%89%A9%E5%B1%95%E7%B3%BB%E7%BB%9F-Active-green?style=for-the-badge" alt="NL Extension System">
  <a href="https://github.com/Mbed-TLS/mbedtls"><img src="https://img.shields.io/badge/TLS-mbedTLS%202.28.10-brightgreen?style=for-the-badge" alt="mbedTLS"></a>
  <a href="https://mqttt.com"><img src="https://img.shields.io/badge/MQTT-5.0/3.1.1-yellow?style=for-the-badge" alt="MQTT v5.0/3.1.1"></a>
  <a href="https://opensource.org/license/BSD-3-Clause"><img src="https://img.shields.io/badge/License-BSD%203--Clause-blue?style=for-the-badge" alt="License"></a>
  <a href="https://en.cppreference.com/c"><img src="https://img.shields.io/badge/C-99%2F11-red?style=for-the-badge" alt="C Standard"></a>
</div>

**平台支持:**
- ✅ Windows (IOCP) - 完全支持
- ✅ Linux (epoll) - 完全支持
- ✅ macOS (kqueue) - 完全支持
- ✅ Android (Bionic) - 核心库交叉编译支持（arm64-v8a/armeabi-v7a/x86_64），扩展系统暂不支持（代码保留、后续跟进）

**重要变更 (v2.4.0):**
- ⚠️ 静态库已不再支持，仅提供动态库（DLL/SO）
- 原因：扩展库需要动态链接以共享全局状态
- 如需静态链接，请使用 v2.2.1 或更早版本
- 新增 Lang 模块变量替换功能：`{{VAR_NAME}}` 和 `{{<var>nl.lang.VAR</var>}}` 格式
- 新增完整扩展生命周期管理 API
- 新增扩展搜索、过滤、元数据管理 API

**仓库地址:**
- GitHub: [https://github.com/508364/NetLeaf](https://github.com/508364/NetLeaf)
- Gitee: [https://gitee.com/x508364/NetLeaf](https://gitee.com/x508364/NetLeaf)

## 快速开始

### Windows

在命令提示符（MSYS2 / LLVM-MinGW 环境）中运行：

```cmd
build_all-Clang.bat
```

> 自动构建 Windows x64 / x86 / ARM64 三个架构并打包为 ZIP。

### Linux/WSL

```bash
chmod +x build.sh
./build.sh
```

或指定架构：

```bash
./build.sh x86
./build.sh arm
./build.sh arm64
```

### 全架构构建

```bash
# Linux - 自动检测可用交叉编译工具链
./build_all.sh

# Windows（LLVM-MinGW）
build_all-Clang.bat
```

### Android 构建（移动端）

```bash
# Linux / WSL / macOS
./build_android.sh          # 构建全部三 ABI
./build_android.sh aarch64  # 仅 arm64-v8a

# Windows
build_android.bat
```

支持 `arm64-v8a`（推荐）/`armeabi-v7a`/`x86_64`，`minSdkVersion` 21。
需 Android NDK r25+，脚本自动探测 NDK 路径（环境变量 `ANDROID_NDK*`/`NDK_HOME` → SDK `ndk/` 目录取版本号最大者；已实测 NDK r30 / Clang 21，三 ABI 构建通过）。

> **范围说明**：Android 一键脚本**仅构建核心库**（`netleaf_core`），产物为
> `libnetleaf.so` + 公共头文件（不含扩展共享库）；**扩展系统（NL Extension）
> 暂不支持 Android 运行时**，但源码与构建配置保留，后续按扩展逐个跟进。
> 平台差异后端已拆分至 `src/android/`（Bionic），`src` 树 `__ANDROID__` 编译分支清零。

详细指南见 `docs/android_build.md`。

## 输出位置

构建完成后：

```
build/
├── bin/Release/netleaf.dll (Windows) | libnetleaf.so (Linux) | libnetleaf.dylib (macOS)
└── lib/Release/netleaf.lib (Windows导入库) | libnetleaf.a (Linux符号库)
```

注：v2.4.0 仅提供动态库，静态库已不再支持。

## 使用示例

### 1. 一行代码启动Web服务器

```c
#include "netleaf.h"

int main() {
    nl_serve_dashboard(8080, "My Dashboard");
    
    while (1) {
        Sleep(1000);  // Windows
        // sleep(1);  // Linux
    }
    return 0;
}
```

### 2. 内联HTML

```c
#include "netleaf.h"

int main() {
    nl_web_server_t* server = nl_web_create(8080);
    nl_web_add_html(server, "/", 
        "<!DOCTYPE html>"
        "<html><body>"
        "<h1>Hello NetLeaf!</h1>"
        "</body></html>");
    nl_web_start(server);
    
    while (1) Sleep(1000);
    nl_web_destroy(server);
    return 0;
}
```

### 3. 文件热加载（v2.2.2新增）

```c
#include "netleaf.h"

int main() {
    nl_web_server_t* server = nl_web_create(8080);
    
    // 从文件加载HTML - 修改index.html后刷新立即生效
    nl_web_add_html_file(server, "/", "index.html");
    
    // 从文件加载Vue
    nl_web_add_vue_file(server, "/app", "app.vue");
    
    // 从文件加载JSON
    nl_web_add_json_file(server, "/data", "data.json");
    
    while (1) Sleep(1000);
    return 0;
}
```

### 4. HTTP重定向（v2.2.2新增）

支持302临时重定向和301永久重定向，可在运行时切换。

```c
#include "netleaf.h"

int main() {
    nl_web_server_t* server = nl_web_create(8080);
    
    // 添加重定向（默认使用当前设置的重定向类型）
    nl_web_add_redirect(server, "/old", "/new");
    nl_web_add_redirect(server, "/google", "https://google.com");
    
    // 运行时切换为301永久重定向
    nl_web_set_redirect_type(server, NL_REDIRECT_PERMANENT);
    nl_web_add_redirect(server, "/moved", "/new-location");
    
    // 查询当前重定向类型
    nl_redirect_type_t type = nl_web_get_redirect_type(server);
    
    while (1) Sleep(1000);
    return 0;
}
```

### 5. 智能检测（v2.2.2新增）

`nl_web_add_html`、`nl_web_add_vue`、`nl_web_add_json` 自动识别内容类型：
- URL (`http://`/`https://`) → 自动创建重定向路由
- 文件路径 → 自动创建热更新路由
- 静态内容 → 直接作为内联内容处理

```c
// 传入URL → 自动重定向
nl_web_add_html(server, "/goto", "https://google.com");

// 传文件路径 → 自动热加载
nl_web_add_html(server, "/", "index.html");

// 传静态HTML → 内联内容
nl_web_add_html(server, "/hello", "<h1>Hello</h1>");
```

### 6. 运行时动态路由管理（v2.2.2新增）

在服务器运行期间添加、移除、查询和更新路由。

```c
#include "netleaf.h"

int main() {
    nl_web_server_t* server = nl_web_create(8080);
    
    // 运行时添加新路由
    nl_web_add_route(server, "/api/status", "{\"status\":\"ok\"}", "application/json");
    
    // 查询路由数量
    int count = nl_web_get_route_count(server);
    printf("Routes: %d\n", count);
    
    // 列出所有路由
    char* paths[32];
    for (int i = 0; i < 32; i++) paths[i] = (char*)calloc(256, 1);
    int n = nl_web_list_routes(server, paths, 32);
    for (int i = 0; i < n; i++) printf("%s\n", paths[i]);
    
    // 更新路由内容
    nl_web_update_route(server, "/api/status", 
        "{\"status\":\"maintenance\"}", "application/json");
    
    // 移除路由
    nl_web_remove_route(server, "/api/status");
    
    while (1) Sleep(1000);
    return 0;
}
```

**API:**
- `nl_web_add_route()` - 添加静态内容路由
- `nl_web_remove_route()` - 移除指定路径的路由
- `nl_web_get_route_count()` - 获取当前路由数量
- `nl_web_list_routes()` - 列出所有路由路径
- `nl_web_update_route()` - 更新路由内容

### 7. TCP服务器

```c
#include "netleaf.h"
#include <stdio.h>

void on_data(const char* data, size_t len, char** response, size_t* response_size, void* user_data) {
    *response = (char*)malloc(len + 1);
    memcpy(*response, data, len);
    (*response)[len] = '\0';
    *response_size = len;
}

int main() {
    nl_server_t* server = nl_server_create(NL_PROTO_TCP, 8080);
    nl_serve(8080, on_data, NULL);
    
    while (1) Sleep(1000);
    return 0;
}
```

## 更新日志

**v3.1.0-RC1（2026-12-01）:**
- 跨协议反代可用性修复：h2c 响应 body 丢失（HPACK 编码头名未小写化）、h2c upgrade 回 101 后断连（升级请求原文误入预流缓冲）、HTTPS 上游 502（TLS 契约探测时 https 扩展未加载）、TCP 透传裸字节被按 HTTP/0.9 拒收（三平台包装 `HTTP/1.1 200` 头 + EOF 定界）
- 反代引擎归池僵尸事件修复（P0）：上游断开后归池 fd 仍留在 epoll 集，EPOLLRDHUP 水平触发导致引擎忙等瘫痪（accept 饿死、新连接 000）。归池前补 `epoll_ctl(DEL)`；事件 data 编码升级 `fd<<32|idx`，`state=0` 兜底可回收漏摘 fd。Linux 独有路径（macOS 有 `EV_DELETE`、Windows 走 IOCP）
- IPC endpoint 超长拒绝：`nl_ipc_create` 超长 endpoint 三平台一致报错，关闭 unix socket `sun_path` 108 字节静默截断遗留项；修复 macOS `parse_endpoint` 栈溢出；Linux endpoint 缓冲 512 → 108（单实例 -77.7%）。ctest 12/12
- TCP 引擎优化：engine 三平台 accept 补关 Nagle（消除小响应约 40ms 粘连延迟）；Linux 引擎 `accept4`；请求头单遍评估 `nl_px_req_eval()`（每请求 3 次全头扫描 → 1 次）；memchr/SIMD 定位头终止符；去掉 close 前冗余 `epoll_ctl(DEL)`；`PR_ST_EPOUT` 按需摘除。bench legacy 18420 QPS（+2.8%）
- 审查修复：HTTP/2 无正文 GET 不再挂起；语言码严格 `xx_xx` 校验；测试断言纠正。ctest 12/12 通过

**v3.1.0（2026-11-22）:**
- nlh_* HTTP 协议层修复：补 `100 Continue` 握手（4MB 上传 1.007s → 23ms）；头字段超限回 `431` 不再静默截断；请求体超 64MiB 总上限回 `413` 不再提前回 200；修复头扫描漏掉最后一个头行（`Content-Length` 恒丢失）
- `nlh_resp_file` 文件不存在改回 `404 + 空正文`（旧为 200+头 后 0 字节挂死 655s）
- 明文 HTTP 客户端：`nlh_client_connect(host, port, NULL)`；新增 `nlh_resp_body_offset()` 切割原始响应；`nlh_server_enable_tls` 标记 deprecated 并输出运行时错误提示
- 版本 3.1.0；双平台 ctest 11/11 通过（新增 HttpFramesTest 边界用例组）

**v3.0.1（2026-11-21）:**
- 统一日志系统：三平台重复日志实现下沉为单份平台无关核心 `src/common/nl_logsys.c`（净删约 360 行）；毫秒级时间戳 + 线程 ID + 级别定宽对齐，控制台按级别着色（遵循 `NO_COLOR`）；新增文件落盘 + 按大小轮转（`nl_log_set_file` / `nl_log_close_file`）与级别查询（`nl_log_get_level`）；`http_tls` 裸 `fprintf` 收敛为 `nl_log_error`；新增回归测试 `LogSystemTest`（Windows/Linux 双平台 11/11 通过）
- QUIC/H3 停止支持：`quic` 扩展因协议栈缺陷无法修复，自 2026-11-21 起停止支持、不再更新（源码保留、`BUILD_QUIC` 默认 OFF）

**v3.0.1（2026-11-13）:**
- HTTP/2 / HTTPS 稳定性修复：HTTPS/1.1 >16KB 内存体响应截断挂死、H2 大响应单帧卡死、`nlh_resp_file` 在 H2 下 body=0、H2 长连接累计请求流泄漏 OOM
- TLS 写性能：`h2_send_headers` 攒批发帧（HEADERS+DATA 同缓冲），减少小写、提升 QPS
- 安卓独立化（minSdk 21）：平台后端拆分至 `src/android/`（Bionic），三 ABI（arm64-v8a / armeabi-v7a / x86_64）实测构建通过

**v3.0.1（2026-11-15）:**
- 跨协议反代 5 项缺陷修复：`.so` 后缀差一（Linux/macOS 扩展无法自动加载）、扩展发现改文件名派生优先并移除 `get_module_info` 误用（段错误）、`dlsym` 校验 `library_id` 防跨模块误注册、`nl_proxy_connect_upstream` 改用新 `conn_wrap` TLS 契约（修复 HTTPS/H2 上游 100% 502）、移除 H2 侧 HPACK 容量更新写入错位
- HPACK 动态表容量更新解码：`hpack_decode_header` 支持 RFC 7541 §6.3，不再整块错位丢 `:path`
- worker 池显式启用：Linux/macOS worker 池默认不启动（纯 epoll/kqueue），需在 `nl_server_start()` 前调用新 API `nl_server_start_workers()` 才建池；修复 stop+destroy 双重 join 段错误

**查看完整版本历史:** [CHANGELOG.md](CHANGELOG.md)

## Wiki - 最佳实践

### 推荐配置

#### 1. 启用自动清理（强烈推荐）

为了防止程序退出时内存泄漏，建议在程序初始化时启用自动清理功能：

```c
#include "netleaf.h"

int main() {
    // 启用程序退出时自动清理所有服务器资源
    nl_web_set_auto_cleanup(1);
    
    // 创建服务器（创建即启动）
    nl_web_server_t* server = nl_web_create(8080);
    
    // ... 添加路由和业务逻辑 ...
    
    while (1) {
        // 主循环
    }
    
    // 程序退出时会自动调用 nl_web_destroy 清理所有服务器
    return 0;
}
```

**为什么推荐启用：**
- ✅ 防止内存泄漏
- ✅ 自动释放所有服务器资源（socket、线程、内存）
- ✅ 确保程序优雅退出
- ✅ 特别适合守护进程或服务类应用

**默认行为：**
- 默认关闭（`nl_web_set_auto_cleanup(0)`）
- 如需手动管理，使用 `nl_web_destroy(server)` 或 `nl_web_stop_by_port(port)`

#### 2. 多服务器管理

```c
// 创建多个服务器
nl_web_server_t* server1 = nl_web_create(8080);
nl_web_server_t* server2 = nl_web_create(8081);

// 按端口停止指定服务器
nl_web_stop_by_port(8080);

// 程序退出时自动清理所有剩余服务器
```

#### 3. 编译选项

**Debug模式（开发阶段）：**
```c
nl_debug_enable();  // 启用详细日志输出（级别降到 DEBUG）
```

**日志API（三平台统一实现）：**
```c
nl_log_set_level(NL_LOG_INFO);          // 设置日志级别（DEBUG/INFO/WARN/ERROR）
nl_log_get_level();                     // 查询当前级别
nl_log_set_callback(cb, ud);            // 自定义回调（设置后不写 stderr）
nl_log_set_file("app.log", 10<<20, 3);  // 文件落盘：10MB 轮转、保留 3 份历史
nl_log_close_file();                    // 关闭文件 sink
```

控制台输出按级别着色（DEBUG 青 / INFO 绿 / WARN 黄 / ERROR 红，遵循 `NO_COLOR`）：
```text
[INFO ] [T12345] [2026-11-20 17:30:45.123] 消息内容
 ^级别(定宽5)  ^线程ID        ^毫秒级时间戳
```
文件 sink 落盘格式相同但永不着色，写满后按 `path → path.1 → … → path.keep` 轮转。

**Release模式（生产环境）：**
```c
// 默认关闭调试日志，仅输出 WARN 及以上
```

#### 4. 系统信息组件（懒加载）

获取非敏感的系统信息，采用懒加载机制，仅在首次调用时加载。

```c
#include "netleaf.h"

int main() {
    // 设置RAM进制（可选，默认平台相关）
    nl_sys_info_set_ram_unit(NL_RAM_UNIT_BINARY);  // 1024进制
    
    // 获取系统信息（首次调用时懒加载）
    const char* os_name = nl_sys_info_get_os_name();
    const char* arch = nl_sys_info_get_architecture();
    const char* cpu = nl_sys_info_get_cpu_model();
    int64_t ram = nl_sys_info_get_total_ram();  // 字节数
    const char* runtime = nl_sys_info_get_runtime_version();
    
    printf("OS: %s\n", os_name);
    printf("Architecture: %s\n", arch);
    printf("CPU: %s\n", cpu);
    printf("Total RAM: %lld bytes\n", (long long)ram);
    printf("Runtime: %s\n", runtime);
    
    // 清除缓存（如需重新加载）
    nl_sys_info_clear_cache();
    
    return 0;
}
```

**RAM进制说明：**
- **NL_RAM_UNIT_DECIMAL (1000)**: Linux默认，符合SI标准（1 KB = 1000 bytes）
- **NL_RAM_UNIT_BINARY (1024)**: Windows默认，传统二进制（1 KB = 1024 bytes）

**安全性：**
- 仅获取非敏感信息：系统名称、架构、CPU型号、RAM总量、运行库版本
- 不收集任何个人信息或敏感数据

#### 5. 全局懒加载配置

所有组件支持懒加载机制，仅在首次使用时才加载，减轻启动时的性能消耗。

```c
#include "netleaf.h"

int main() {
    // 全局启用懒加载（默认已启用）
    nl_lazy_enable(1);
    
    // 禁用特定模块的懒加载（立即加载）
    nl_lazy_disable_module(NL_LAZY_MODULE_HTTP);
    
    // 启用特定模块的懒加载
    nl_lazy_enable_module(NL_LAZY_MODULE_WEBSOCKET);
    
    // 检查模块是否启用懒加载
    if (nl_lazy_is_enabled(NL_LAZY_MODULE_TCP)) {
        printf("TCP模块懒加载已启用\n");
    }
    
    // 预加载指定模块（提前加载，避免首次调用延迟）
    nl_lazy_preload_module(NL_LAZY_MODULE_ALL);
    
    // 清除所有模块缓存（重新触发懒加载）
    nl_lazy_clear_all_cache();
    
    return 0;
}
```

**支持懒加载的模块:**

| 模块 | 常量 | 说明 |
|------|------|------|
| HTTP | `NL_LAZY_MODULE_HTTP` | HTTP服务器组件 |
| WebSocket | `NL_LAZY_MODULE_WEBSOCKET` | WebSocket组件 |
| TCP | `NL_LAZY_MODULE_TCP` | TCP通信组件 |
| UDP | `NL_LAZY_MODULE_UDP` | UDP通信组件 |
| TOML | `NL_LAZY_MODULE_TOML` | TOML解析组件 |
| JSON | `NL_LAZY_MODULE_JSON` | JSON解析组件 |
| SysInfo | `NL_LAZY_MODULE_SYSINFO` | 系统信息组件 |
| 全部 | `NL_LAZY_MODULE_ALL` | 所有组件 |

**懒加载API:**
- `nl_lazy_enable(enable)` - 全局启用/禁用懒加载
- `nl_lazy_enable_module(module)` - 启用指定模块的懒加载
- `nl_lazy_disable_module(module)` - 禁用指定模块的懒加载
- `nl_lazy_is_enabled(module)` - 检查模块是否启用懒加载
- `nl_lazy_clear_all_cache()` - 清除所有模块的缓存
- `nl_lazy_preload_module(module)` - 预加载指定模块
- `nl_lazy_stop_module(module)` - 停止指定模块（释放资源）
- `nl_lazy_get_module_status(module)` - 获取模块状态
- `nl_lazy_is_module_loaded(module)` - 检查模块是否已加载
- `nl_lazy_set_thread_count(count)` - 设置线程池大小（1-256）
- `nl_lazy_get_thread_count()` - 获取当前线程池大小

**模块状态:**

| 状态 | 常量 | 说明 |
|------|------|------|
| 未加载 | `NL_LAZY_STATUS_UNLOADED` | 模块尚未加载 |
| 加载中 | `NL_LAZY_STATUS_LOADING` | 模块正在加载 |
| 已加载 | `NL_LAZY_STATUS_LOADED` | 模块已加载完成 |
| 停止中 | `NL_LAZY_STATUS_STOPPING` | 模块正在停止 |
| 已停止 | `NL_LAZY_STATUS_STOPPED` | 模块已停止 |

**使用示例 - 模块启停:**

```c
#include "netleaf.h"

int main() {
    // 预加载HTTP模块
    nl_lazy_preload_module(NL_LAZY_MODULE_HTTP);
    
    // 检查模块状态
    if (nl_lazy_is_module_loaded(NL_LAZY_MODULE_HTTP)) {
        printf("HTTP模块已加载\n");
    }
    
    // 设置线程池大小（优化多线程性能）
    nl_lazy_set_thread_count(8);
    printf("线程池大小: %d\n", nl_lazy_get_thread_count());
    
    // 使用后停止模块，释放资源
    nl_lazy_stop_module(NL_LAZY_MODULE_HTTP);
    
    return 0;
}
```

**多线程优化:**

懒加载系统支持线程池配置，默认使用4个线程。根据应用场景调整线程数可以获得更好的性能：
- **IO密集型应用**: 推荐设置较大线程数（如CPU核心数的2倍）
- **CPU密集型应用**: 推荐设置为CPU核心数

#### 6. 编码格式支持

支持多种字符编码格式，防止数据返回时出现字符崩溃问题。

```c
#include "netleaf.h"

int main() {
    nl_web_server_t* server = nl_web_create(8080);
    
    // 设置响应编码
    nl_web_set_encoding(server, NL_ENCODING_UTF8);
    // 或使用其他编码：NL_ENCODING_GBK, NL_ENCODING_BIG5, NL_ENCODING_GB2312等
    
    // 验证编码格式
    if (nl_web_validate_encoding(NL_ENCODING_GBK)) {
        nl_web_set_encoding(server, NL_ENCODING_GBK);
    }
    
    return 0;
}
```

**支持的编码格式：**
| 编码 | 常量 | 说明 |
|------|------|------|
| UTF-8 | `NL_ENCODING_UTF8` | Unicode（默认） |
| GBK | `NL_ENCODING_GBK` | 简体中文 |
| GB2312 | `NL_ENCODING_GB2312` | 简体中文（旧版） |
| GB18030 | `NL_ENCODING_GB18030` | 中文国家标准 |
| ISO-8859-1 | `NL_ENCODING_ISO8859_1` | 西欧语言 |
| US-ASCII | `NL_ENCODING_US_ASCII` | ASCII |
| UTF-16 | `NL_ENCODING_UTF16` | Unicode（16位） |
| Big5 | `NL_ENCODING_BIG5` | 繁体中文 |

#### 6. 错误处理与警告

启用警告功能，获得更详细的错误提示。

```c
#include "netleaf.h"

int main() {
    // 启用警告功能
    nl_web_enable_warnings(1);
    
    nl_web_server_t* server = nl_web_create(8080);
    if (!server) {
        nl_warning_t warn;
        if (nl_web_get_last_warning(&warn)) {
            printf("警告: %s\n", nl_warning_message(warn));
        }
    }
    
    return 0;
}
```

**警告类型：**
| 警告 | 说明 |
|------|------|
| `NL_WARN_PORT_IN_USE` | 端口已被占用 |
| `NL_WARN_INVALID_ENCODING` | 无效的编码格式 |
| `NL_WARN_MEMORY_LIMIT` | 内存使用接近限制 |
| `NL_WARN_CONNECTION_LIMIT` | 连接数达到上限 |
| `NL_WARN_INVALID_CONFIG` | 无效的配置参数 |
| `NL_WARN_BUFFER_OVERFLOW` | 缓冲区溢出风险 |

#### 9. 内联HTML/Vue支持

### 10. 文件服务

```c
// 一行代码服务静态文件
nl_serve_files("./public", 8080);
```

### 11. API路由

```c
nl_router_t* router = nl_router_create();
nl_router_add_route(router, "/api/hello", NL_METHOD_GET, my_handler, NULL);
nl_router_set_static_dir(router, "./public");
nl_router_serve(router, 8080);
```

## 构建脚本

### Windows

```cmd
build_all-Clang.bat
```

自动构建 x64、x86、ARM64 架构并打包为ZIP格式。

### Linux/WSL

```bash
chmod +x build_all.sh
./build_all.sh
```

自动检测已安装的交叉编译工具链并构建所有可用架构。

## 链接你的项目

### Windows (MinGW/GCC)

```bash
gcc myapp.c -I include -L build/lib -lnetleaf -lws2_32 -o myapp.exe
```

### Linux (GCC)

```bash
gcc myapp.c -I include -L build/lib -lnetleaf -lpthread -o myapp
```

## 功能特性

✅ **TCP/UDP** - 完整的网络协议支持  
✅ **HTTP/1.1, HTTP/2** - 全HTTP协议栈（HTTP/3/QUIC 已拆为独立 `quic` 扩展，**已停止支持，不再更新**）  
✅ **内联HTML/Vue** - 直接在代码中嵌入响应式界面  
✅ **现代CSS** - 美观的渐变和动画效果  
✅ **跨平台** - Windows (IOCP) + Linux (epoll) + macOS (kqueue) 🔶  
✅ **宽可用库** - 简洁统一的输出结构  
✅ **无外部依赖** - 仅使用系统API  
✅ **多架构支持** - x86, x64, ARM, ARM64

## API参考

### Web服务器API

```c
// 创建服务器
nl_web_server_t* nl_web_create(int port);
void nl_web_destroy(nl_web_server_t* server);
int nl_web_start(nl_web_server_t* server);
void nl_web_stop(nl_web_server_t* server);

// 添加路由
void nl_web_add_html(nl_web_server_t* server, const char* path, const char* html);
void nl_web_add_vue(nl_web_server_t* server, const char* path, const char* vue_code);
void nl_web_add_json(nl_web_server_t* server, const char* path, const char* json);

// 一行代码启动
int nl_serve_html(int port, const char* html);
int nl_serve_vue(int port, const char* vue_code);
```

更多API请查看 `include/netleaf.h`。

## 附加模块

以下模块是从主库分离出来的独立库，与主库共用版本号(v3.1.0)

### 1. Auto-complete 模块 (netleaf_autocomplete)

**功能：** 自动补全内联HTML/Vue代码中缺失的编码声明，以及自动引入Vue库。

**特性：**
- **Charset自动补全**: 根据程序设置的统一编码格式自动添加 `<meta charset>` 和 `<meta name="viewport">` 标签
- **Vue自动引用**: 检测Vue代码但没有Vue引用时，自动从CDN引入Vue库
- **独立功能控制**: charset和Vue功能可以单独启用/禁用
- **灵活启用方式**: 支持 `1/0`、`true/false`、`on/off`、`yes/no`（大小写不敏感）

**平台支持：**
- ✅ Windows - 使用系统API
- ✅ Linux - 使用系统API
- ✅ macOS - 使用系统API

**使用示例：**
```c
#include "netleaf_autocomplete.h"

int main() {
    // 初始化模块
    nl_autocomplete_init();
    
    // 设置统一编码格式
    nl_autocomplete_set_encoding("UTF-8");
    
    // 启用模块（支持字符串）
    nl_autocomplete_enable_ex("true");  // 或 "on", "yes", "1"
    
    // 单独控制功能
    nl_autocomplete_enable_feature(NL_AUTOCOMPLETE_FEATURE_CHARSET);  // 启用charset
    nl_autocomplete_disable_feature(NL_AUTOCOMPLETE_FEATURE_VUE);     // 禁用Vue
    
    // 处理HTML
    const char* html = "<html><body>Hello</body></html>";
    char* result = nl_autocomplete_process_html(html, strlen(html), NULL);
    
    // result: <html><head><meta charset="UTF-8">...</head><body>Hello</body></html>
    
    free(result);
    return 0;
}
```

**构建选项：** `BUILD_AUTOCOMPLETE=ON` (默认)

---

### 2. Auto-route 模块 (netleaf_autoroute)

**功能：** 404时自动查找相近端点并在错误页面提示。

**特性：**
- **智能路由匹配**: 使用Levenshtein距离算法计算路径相似度
- **多策略评分**: 考虑路径段匹配、前缀共有、段数相同等因素
- **通配符支持**: 支持 `*` 和 `**` 通配符模式
- **灵活启用方式**: 支持 `1/0`、`true/false`、`on/off`、`yes/no`

**平台支持：**
- ✅ Windows - 完全支持
- ✅ Linux - 完全支持
- ✅ macOS - 完全支持

**使用示例：**
```c
#include "netleaf_autoroute.h"

int main() {
    // 初始化模块
    nl_autoroute_init();
    
    // 启用模块
    nl_autoroute_enable_ex("true");
    
    // 获取全局路由匹配器
    nl_route_matcher_t* matcher = nl_autoroute_get_global_matcher();
    
    // 添加已知路由
    nl_route_matcher_add_route(matcher, "/api/users");
    nl_route_matcher_add_route(matcher, "/api/products");
    nl_route_matcher_add_route(matcher, "/dashboard");
    
    // 查找相似路由
    char* suggestion = nl_route_matcher_find_similar(matcher, "/api/user", 0.4);
    // suggestion: "/api/users" (相似度0.75)
    
    free(suggestion);
    return 0;
}
```

**构建选项：** `BUILD_AUTOROUTE=ON` (默认)

---

### 3. ErrorPage 模块 (netleaf_errorpage)

**功能：** 支持自定义错误页面模板，强制预留变量区域，可与Auto-route联动。

**特性：**
- **模板系统**: 支持自定义HTML模板
- **变量替换**: 必须预留 `{{ERROR_CODE}}`、`{{ERROR_MESSAGE}}`、`{{REQUESTED_PATH}}` 等变量
- **条件块**: 支持 `{{#if SUGGESTION}}...{{/if}}` 条件块
- **独立运行**: 模块未加载时错误页面功能不生效

**重要声明：**
- 该模块独立且standalone
- 其他模块不能使用此模块的功能
- 如果该模块未编译/加载，错误页面功能将不可用

**平台支持：**
- ✅ Windows - 完全支持
- ✅ Linux - 完全支持
- ✅ macOS - 完全支持

**使用示例：**
```c
#include "netleaf_errorpage.h"

int main() {
    // 初始化模块
    nl_errorpage_init();
    
    // 启用模块
    nl_errorpage_enable_ex("true");
    
    // 设置自定义模板（必须包含所有必需变量）
    const char* template = 
        "<html><head><title>{{ERROR_CODE}} {{ERROR_MESSAGE}}</title></head>"
        "<body><h1>{{ERROR_CODE}} {{ERROR_MESSAGE}}</h1>"
        "<p>Path: {{REQUESTED_PATH}}</p>"
        "{{#if SUGGESTION}}<p>Did you mean: <a href=\"{{SUGGESTION}}\">{{SUGGESTION}}</a></p>{{/if}}"
        "<footer>Server: {{SERVER_VERSION}} at {{TIMESTAMP}}</footer></body></html>";
    
    nl_errorpage_set_template(404, template);
    
    // 生成错误响应
    nl_errorpage_vars_t vars = {
        .status_code = 404,
        .error_message = "Not Found",
        .requested_path = "/badpath",
        .suggestion = "/correctpath",
        .server_version = "MyApp v1.0"
    };
    
    char* response = nl_errorpage_make_response(404, &vars);
    
    free(response);
    return 0;
}
```

**必需变量：**
| 变量 | 说明 |
|------|------|
| `{{ERROR_CODE}}` | HTTP状态码 |
| `{{ERROR_MESSAGE}}` | 状态码描述 |
| `{{REQUESTED_PATH}}` | 请求路径 |
| `{{SERVER_VERSION}}` | 服务器版本 |
| `{{TIMESTAMP}}` | 错误时间戳 |

**可选变量：**
| 变量 | 说明 |
|------|------|
| `{{SUGGESTION}}` | Auto-route提供的路由建议 |

**构建选项：** `BUILD_ERRORPAGE=ON` (默认)

### 4. IPC 模块 (netleaf_ipc)

**功能：** 进程间通讯服务，支持 Windows Named Pipe 和 Linux Unix Domain Socket。

**特性：**
- 服务端监听和客户端连接
- 跨进程数据传输
- 线程安全设计
- 数据回调、连接/断开回调

**平台支持：**
- ✅ Windows - Named Pipe
- ✅ Linux - Unix Domain Socket
- ❌ macOS - 不支持

**路径格式：**
- Windows: `\\.\pipe\<name>`
- Linux: 文件系统路径（如 `/tmp/ipc_socket`）

**构建选项：** `BUILD_IPC=ON` (默认)

### 5. LinkAgg 模块 (netleaf_linkagg)

**功能：** 同端口链路聚合，单端口监听转发到多个后端。

**特性：**
- 负载均衡策略: Round Robin, Random, Least Connections, Weighted Round Robin
- 支持 HTTP 和 IPC 后端
- 同端口路由聚合
- 后端数量限制: 512个（索引 0-511）
- 端口 ID 格式: `xxx.xxx`

**平台支持：**
- ✅ Windows - 需要 IPC 模块支持
- ✅ Linux - 需要 IPC 模块支持
- ❌ macOS - 不支持（依赖 IPC 模块）

**状态：** Beta 版本

**构建选项：** `BUILD_LINKAGG=ON` (默认)

### 6. Lang 模块 (netleaf_lang)

**功能：** 多语言错误消息翻译库。

**特性：**
- 无限语言支持（en_us, zh_cn, ja_jp, ko_kr 等）
- 语言代码格式强制 `xx_xx`（忽略大小写）
- 分开注册语言和错误消息
- 自定义语言代码和错误码注册
- 多文件支持（一个库多个语言文件）
- 多库共享文件（需显示声明）
- 错误码重复检测
- 异步加载支持

**平台支持：**
- ✅ Windows - 完全支持
- ✅ Linux - 完全支持
- ✅ macOS - 完全支持

**使用示例：**
```c
#include "netleaf_lang.h"

int main() {
    // 设置语言
    nl_lang_set("zh_cn");  // 或 "en_us", "ja_jp" 等
    
    // 获取错误消息
    const char* msg = nl_lang_get_error(NL_LIB_LINKAGG, -9);
    printf("错误: %s\n", msg);
    // 输出: "不接入，ID被占用"
    
    // 分开注册语言
    nl_lang_register_language(NL_LIB_LINKAGG, "ja_jp");
    nl_lang_set_error(NL_LIB_LINKAGG, -9, "ja_jp", "IDが使用中");
    
    return 0;
}
```

**构建选项：** `BUILD_LANG=ON` (默认)

### 7. Vue 模块 (netleaf_vue)

**功能：** Vue.js 后端支持和 HTML 生成。

**特性：**
- Vue CDN 配置（unpkg、cdnjs、jsdelivr、local）
- Vue 代码检测和自动导入
- HTML 页面生成（带 Vue CDN）
- 预定义组件（Counter、Dashboard、Form）
- 变量替换支持

**平台支持：**
- ✅ Windows - 完全支持
- ✅ Linux - 完全支持
- ✅ macOS - 完全支持

**使用示例：**
```c
#include "netleaf_vue.h"

int main() {
    // 初始化模块
    nl_vue_init();
    
    // 生成计数器页面
    char* counter = nl_vue_generate_counter("计数器");
    if (counter) {
        printf("%s\n", counter);
        free(counter);
    }
    
    // 生成仪表盘页面
    char* dashboard = nl_vue_generate_dashboard("监控面板");
    if (dashboard) {
        printf("%s\n", dashboard);
        free(dashboard);
    }
    
    // 清理
    nl_vue_shutdown();
    return 0;
}
```

**构建选项：** `BUILD_VUE=ON` (默认)
