<div align="center">
  <img src="Logo.svg" width="72" height="72" alt="NetLeaf Logo">
  <h1>NetLeaf</h1>
  <p><b>NetLeaf</b> 是一个现代化的、高性能的跨平台网络库（Windows/Linux/macOS/Android），采用 <b>NL扩展系统</b> 架构。提供 TCP/UDP、HTTP/1.1 + HTTP/2、WebSocket、MQTT v5.0 协议支持，内置全异步 Web 引擎、TLS/SSL 加密、智能路由、多语言等扩展模块。</p>
  <img src="https://img.shields.io/badge/NetLeaf-v3.1.0-blue?style=for-the-badge" alt="NetLeaf Version">
  <img src="https://img.shields.io/badge/NL%E6%89%A9%E5%B1%95%E7%B3%BB%E7%BB%9F-Active-green?style=for-the-badge" alt="NL Extension System">
  <a href="https://github.com/Mbed-TLS/mbedtls"><img src="https://img.shields.io/badge/TLS-mbedTLS%202.28/3.6-brightgreen?style=for-the-badge" alt="mbedTLS"></a>
  <a href="https://mqttt.com"><img src="https://img.shields.io/badge/MQTT-5.0/3.1.1-yellow?style=for-the-badge" alt="MQTT v5.0/3.1.1"></a>
  <a href="https://opensource.org/license/BSD-3-Clause"><img src="https://img.shields.io/badge/License-BSD%203--Clause-blue?style=for-the-badge" alt="License"></a>
  <a href="https://en.cppreference.com/c"><img src="https://img.shields.io/badge/C-99%2F11-red?style=for-the-badge" alt="C Standard"></a>
</div>

## 特性

- **NL扩展系统** - 动态模块加载、依赖管理、生命周期管理与热重载

- **跨平台** - Windows (x86\_64/i686/arm64), Linux（glibc / musl）, macOS, Android（核心库，arm64-v8a/armeabi-v7a/x86\_64）

- **多协议** - TCP, UDP, HTTP/1.1, HTTP/2, WebSocket, MQTT v3.1.1/v5.0（HTTP/3 QUIC 为独立可选 `quic` 扩展，**已停止支持，不再更新**）

- **统一日志系统（v3.0.1）** - 三平台共享单实现：毫秒级时间戳 + 线程 ID + 级别定宽对齐（`[INFO ] [T12345] [2026-11-20 17:30:45.123] 消息`），控制台按级别着色（DEBUG 青 / INFO 绿 / WARN 黄 / ERROR 红，遵循 `NO_COLOR`），可选文件落盘 + 按大小轮转（`nl_log_set_file`）

- **全异步 Web 引擎（v3.0.0）** - 数据驱动事件引擎，流式 body 64KB 分块 + chunked 编码，SO_REUSEPORT 多实例，30s 空闲超时扫描（slowloris 防护）

- **sendfile 零拷贝（v3.0.0）** - 大文件静态路由走 Linux `sendfile` / macOS BSD `sendfile` / Windows `TransmitFile`，实测提升 3~6 倍、内存 -97%

- **HTTP/2 完整实现（v3.0.0）** - HPACK 双向动态表 + RFC 7541 Huffman 编解码、流状态机、RST_STREAM/GOAWAY

- **HTTPS/2（v3.0.0）** - `nlh_tls_server_*` TLS 服务端 + ALPN h2 协商，H2 over TLS

- **TLS/SSL 加密** - `netleaf_tls2`（mbedTLS 2.28.10 LTS，TLS 1.0-1.3）与 `netleaf_tls3`（mbedTLS 3.6.x，TLS 1.2/1.3）

- **H1 核心服务端并发可配置** - Linux/macOS 需先调用 `nl_server_start_workers()` 显式启用 worker 池（默认纯 epoll/kqueue 就地处理），Windows 全 IOCP 完成线程（1..64）；UDP Windows 侧 16 槽接收环防突发丢包

- **智能路由 / 多语言 / Vue 集成** - 404 路由建议、国际化错误消息、后端 Vue 组件生成

- **REST 路由（v3.1.0）** - 路径参数（`/users/:id`）、尾部通配、按 GET/POST/PUT/DELETE/PATCH 分发（path 命中方法不符自动 405 + Allow 头），请求头/query 读取与 JSON/HTML/text 响应辅助；`nl_server` 与全异步 Web 引擎两条路径共用（`nl_rest.h`）

- **访问控制（v3.1.0）** - IP 黑白名单、Token（`X-API-Key`/`Bearer`）、HTTP Basic 三层判定，REST 路由守卫与 `nl_server` 全局两种挂载；FRP/反代场景可选信任 `X-Forwarded-For`/`X-Real-IP` 取真实客户端（默认不信任防伪造绕过）（`nl_access.h`）

- **IPC / 链接聚合** - 命名管道/Unix Socket 进程间通信、同端口负载均衡

- **动态编码** - UTF-8/GBK/Big5 等自动协商与转码

## 项目结构

```mermaid
flowchart TD
    ROOT["NetLeaf/"]

    subgraph LIB["运行时库（均为 SHARED）"]
        direction LR
        A1[libnetleaf.dll 核心]
        A2[libnetleaf_https.dll]
        A3[libnetleaf_tls2.dll]
        A4[libnetleaf_tls3.dll]
        A5[libnetleaf_quic.dll 可选（已停止支持）]
        A6[libnetleaf_mqtt.dll]
        A7[libnetleaf_mqtt_server.dll]
        A8[libnetleaf_lang.dll]
        A9[libnetleaf_ipc.dll]
        A10[libnetleaf_linkagg.dll]
        A11[libnetleaf_vue.dll]
        A12[libnetleaf_autocomplete.dll]
        A13[libnetleaf_autoroute.dll]
        A14[libnetleaf_errorpage.dll]
    end

    subgraph INC["include/ 公共头文件"]
        direction LR
        B1["netleaf.h / netleaf_module.h / nl_util.h"]
        B2["optimize/netleaf_http.h · netleaf_websocket.h · netleaf_optimize.h"]
        B3["netleaf_tls2.h · netleaf_tls3.h · netleaf_quic.h"]
        B4["netleaf_mqtt.h · netleaf_mqtt_server.h · netleaf_mqtt_tls.h"]
        B5["netleaf_lang.h · netleaf_vue.h · netleaf_vue_assets.h"]
        B6["netleaf_ipc.h · netleaf_linkagg.h · netleaf_autocomplete.h · netleaf_autoroute.h · netleaf_errorpage.h"]
    end

    subgraph SRC["src/ 源代码"]
        direction TB
        C0[common/nl_util.c 公共工具]
        C1[http/ 公共 HTTP 逻辑 + 短名转接层 nlh_*]
        C2[quic/ QUIC/H3 扩展（已停止支持，不再更新）]
        C3["tls/(tls2) tls3/ MQTT/"]
        C4["lang/ vue/ ipc/ linkagg/ autocomplete/ autoroute/ errorpage/"]
        C5[windows/ linux/ macos/ 平台实现 + optimize/]
    end

    ROOT --> LIB
    ROOT --> INC
    ROOT --> SRC
    ROOT --> D1["third-party/mbedtls (2.28.10 LTS) + mbedtls3 (3.6.x)"]
    ROOT --> D2["examples/ example_all_features · plugin_example · plugin_template · extension_showcase"]
    ROOT --> D3["test/ ctest 集成用例 + bench_web 压测工具"]
    ROOT --> D4["build_all.sh / build_all-Clang.bat / build_macos.sh"]
    ROOT --> D5["CMakeLists.txt / test/CMakeLists.txt"]
    ROOT --> D6["wiki/ 中英文文档 · docs/ 专题文档"]
```

## 构建要求

- CMake 3.20+

- C 编译器：Clang / GCC（Windows 仅支持 MSYS2/MinGW 或 LLVM-MinGW；v3.1.0-11/28-4 起移除 MSVC，原因见 CHANGELOG）

- Linux/macOS: GCC/Clang；Linux 支持 glibc 与 musl（Ubuntu/Debian 可安装 `musl-tools` 后使用 `musl-gcc`）；Android: NDK r25+（交叉编译，见 [docs/android_build.md](docs/android_build.md)）

- mbedTLS 已内置于 `third-party/mbedtls/`（2.28.10，tls2）与 `third-party/mbedtls3/`（3.6.x，tls3），无需额外安装

## 构建方法

### CMake 选项

| 选项 | 默认值 | 说明 |
| --- | --- | --- |
| `BUILD_MQTT` / `BUILD_MQTT_SERVER` | ON | MQTT 客户端 / 服务端 |
| `BUILD_TLS3` | ON | 构建 `netleaf_tls3`（mbedTLS 3.x，TLS 1.2/1.3） |
| `BUILD_TLS` | OFF | 构建 `netleaf_tls2`（mbedTLS 2.28.10），与 `BUILD_TLS3` 互斥 |
| `BUILD_QUIC` | OFF | QUIC/H3 独立扩展（主库不含 QUIC）——**已停止支持，不再更新** |
| `BUILD_LANG` | ON | 多语言错误消息 |
| `BUILD_TESTS` / `BUILD_EXAMPLES` | OFF | 测试 / 示例 |
| `NETLEAF_ENABLE_LTO` | OFF | LTO（仅加 `-flto`，不提升优化等级） |

### 标准构建（Windows）

```bash
cmake -B build -G "MinGW Makefiles" ^
    -DCMAKE_C_COMPILER=x86_64-w64-mingw32-clang.exe ^
    -DCMAKE_MAKE_PROGRAM=C:\msys64\mingw64\bin\make.exe ^
    -DBUILD_TESTS=ON
cmake --build build --config Release
ctest --test-dir build --output-on-failure
```

### Linux / macOS

```bash
# Linux（或直接使用一键脚本）
cmake -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTS=ON
cmake --build build --config Release
ctest --test-dir build --output-on-failure

# Linux musl（Ubuntu/Debian 先安装 musl-tools）
cmake -B build-musl -DCMAKE_C_COMPILER=musl-gcc \
      -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTS=ON
cmake --build build-musl -j
ctest --test-dir build-musl --output-on-failure

# macOS 一键脚本
chmod +x build_macos.sh && ./build_macos.sh

# Windows 一键脚本（LLVM-MinGW）
build_all-Clang.bat
```

## 使用示例

### 基本 HTTP 服务器

```c
#include "netleaf.h"
#include "optimize/netleaf_http.h"
#include <stdio.h>

/* HTTP 处理器：纯 C 函数指针。
 * 注意：*response 必须为堆分配（malloc/calloc/realloc），
 * 传入字符串字面量 / 静态缓冲会在服务端 free(response) 时崩溃；无响应时置 NULL。 */
static void on_http(const nl_http_request_t* req, nl_http_response_t* resp, void* ud) {
    (void)ud;
    const char* path = nlh_req_path(req);

    if (strcmp(path, "/api/hello") == 0) {
        nlh_resp_status(resp, 200);
        nlh_resp_header(resp, "Content-Type", "application/json");
        nlh_resp_body(resp, "{\"message\": \"Hello, NetLeaf!\"}", 38);
    } else {
        nlh_resp_status(resp, 404);
        nlh_resp_body(resp, "Not Found", 9);
    }
}

int main(void) {
    nl_http_server_t* server = nlh_server_create(8080);
    if (!server) {
        return 1;
    }

    nlh_server_set_handler(server, on_http, NULL);
    nlh_server_start(server);
    printf("Server running on http://0.0.0.0:8080\n");

    nlh_server_stop(server);
    nlh_server_destroy(server);
    return 0;
}
```

> **接口短名转接层（`nlh_*`）**：HTTP/H2 接口提供一一对应的短名转接层
> （`nlh_server_create` / `nlh_req_method` / `nlh_resp_body` …），签名与原长名完全一致、无告警，为推荐用法。
> 原长名（`nl_http_*` / `nl_http2_*`）保留 deprecated 仅作过渡。短名随核心库导出，
> 实现见 `src/http/netleaf_http_shortnames.c`，头文件 `include/optimize/netleaf_http.h`。

### 反向代理 / 混合路由（全异步引擎，Beta）

> 三平台实现：Linux `epoll` / macOS `kqueue` / Windows `IOCP`（无 `FD_SETSIZE` 限制）。
> **混合路由**：同一 server 内 proxy + static + content + redirect + file 可共存。
> `nl_web_start` 检测到 proxy 路由时自动拉起全异步引擎（不分配 worker 池；v3.0.0 支持多实例与 sendfile 零拷贝）。

```c
#include "netleaf.h"

int main(void) {
    nl_web_server_t* server = nl_web_create(8080);
    nl_web_add_proxy(server, "/api/",  "http://127.0.0.1:9000"); // 透明转发 API
    nl_web_add_proxy(server, "/cache/", "tcp://127.0.0.1:6379"); // TCP 透传 Redis
    nl_web_add_html_file(server, "/docs/", "./docs/index.html");  // 文件热加载 + sendfile
    nl_web_start(server);
    // ...
    nl_web_stop(server);
    nl_web_destroy(server);
    return 0;
}
```

**目录（前缀）转发 `nl_web_add_proxy_dir`**（nginx `location` 语义）——把整个目录
下的请求转发到上游，命中规则为**精确匹配 > 最长前缀**：

```c
nl_web_add_proxy_dir(server, "/api/",     "http://127.0.0.1:9000");      // 全路径透传
nl_web_add_proxy_dir(server, "/api/v2/",  "http://127.0.0.1:9000/v2/");  // 剥前缀 + 拼 URI
```

- **upstream 不带 URI**：命中后完整原始路径（含 query）原样透传
  （等价 nginx `proxy_pass http://backend;`）；
- **upstream 带 URI**：剥离命中前缀后拼接 URI，query 原样保留
  （`/api/foo?a=1` → 上游 `/v1/foo?a=1`，等价 nginx `proxy_pass http://backend/v1/;`）；
- 前缀边界由尾斜杠控制：`/api/` 不匹配 `/apifoo`；可与 `nl_web_add_proxy`
  精确路由混合共存，精确匹配永远优先。

### REST 路由（路径参数 / 方法分发）

> `nl_rest.h`（平台无关，随核心库导出）。两条服务路径共用同一套注册与 handler：
> `nl_server` 走 `nl_server_set_rest`，Web 引擎走 `nl_web_add_route_handler`。
> 无匹配时回退原有 handler / 静态路由，可与反代、静态内容共存。

```c
#include "netleaf.h"
#include "nl_rest.h"

static void on_get_user(const nl_rest_req_t* req, nl_rest_resp_t* resp, void* ud) {
    (void)ud;
    const char* id = nl_rest_param(req, "id");              // /users/:id 捕获
    const char* v  = nl_rest_query((nl_rest_req_t*)req, "verbose");  // ?verbose=1
    char buf[128];
    snprintf(buf, sizeof(buf), "{\"id\":\"%s\",\"verbose\":%s}",
             id, v ? "true" : "false");
    nl_rest_resp_json(resp, buf);                           // application/json
}

static void on_create_user(const nl_rest_req_t* req, nl_rest_resp_t* resp, void* ud) {
    (void)ud;
    nl_rest_resp_status(resp, 201);
    nl_rest_resp_header(resp, "X-REST", "1");
    nl_rest_resp_json(resp, "{\"ok\":true}");               // req->body 为原始请求体
}

int main(void) {
    nl_web_server_t* server = nl_web_create(8080);

    nl_web_add_route_handler(server, NL_METHOD_GET,    "/users/:id",   on_get_user,   NULL);
    nl_web_add_route_handler(server, NL_METHOD_POST,   "/users",       on_create_user, NULL);
    nl_web_add_route_handler(server, NL_METHOD_ANY,    "/health",      on_get_user,   NULL);

    nl_web_start(server);
    /* curl localhost:8080/users/42?verbose=1  -> {"id":"42","verbose":true}
     * curl -X POST localhost:8080/users       -> 201 {"ok":true}
     * curl -X PATCH localhost:8080/users/42   -> 405 + Allow 头        */
    nl_web_stop(server);
    nl_web_destroy(server);
    return 0;
}
```

- **路径参数**：`:name` 捕获单段（`nl_rest_param` 读取）；尾部独立星号段匹配其后全部路径（如 `/files/` 加星号段捕获 `a/b/c.txt`）。
- **方法分发**：同一 pattern 可按方法分别注册；`NL_REST_ANY` 匹配任意方法；path 命中但方法不符自动回 405 并带 `Allow` 头。
- **请求上下文**：`nl_rest_query` 读 query 键值（预解析，最多 8 项）、`nl_rest_header` 读请求头（大小写不敏感）。
- **响应辅助**：`nl_rest_resp_status` / `nl_rest_resp_header` / `nl_rest_resp_text` / `nl_rest_resp_json` / `nl_rest_resp_json_obj`（复用 `nl_json_stringify`）/ `nl_rest_resp_html`。
- **nl_server 路径**：`nl_rest_router_t* r = nl_rest_router_create(); nl_rest_add(r, ...); nl_server_set_rest(server, r);`（不接管所有权，销毁由调用方负责）。
- 完整可运行示例见 [examples/rest_kv](file:///workspace/examples/rest_kv/README.md)（内存 KV 的 CRUD 全套 + curl 体验命令）。

### 访问控制（IP 名单 / Token / Basic Auth）

> `nl_access.h`（平台无关，随核心库导出）。REST 路由与 `nl_server` 两条路径共用同一套配置对象；未挂载时调用点指针判空，对现有服务零开销。

```c
#include "netleaf.h"
#include "nl_rest.h"     /* nl_rest_set_access / nl_web_set_access */
#include "nl_access.h"

int main(void) {
    nl_access_t* acc = nl_access_create();
    nl_access_deny_ip(acc, "203.0.113.7");          /* 黑名单：命中 403 */
    nl_access_allow_ip(acc, "10.0.0.0");            /* 白名单：配置后仅名单内放行 */
    nl_access_add_token(acc, "my-api-key");         /* X-API-Key / Bearer 任一匹配 */
    nl_access_set_basic(acc, "admin", "s3cret");    /* HTTP Basic 凭据 */
    nl_access_set_realm(acc, "api");                /* 401 弹窗域名提示 */

    /* FRP / 反代后取真实客户端 IP（默认不信任，须显式开启）：
     * 只有紧邻代理会写/追加这些头，客户端自带的伪造前缀在 XFF 左侧不参与 */
    nl_access_set_proxy_peer(acc, NL_ACCESS_PEER_X_FORWARDED_FOR);
    /* 或 NL_ACCESS_PEER_X_REAL_IP（代理覆盖写 X-Real-IP 的场景） */

    nl_web_server_t* server = nl_web_create(8080);
    nl_web_add_route_handler(server, NL_METHOD_GET, "/ping", on_ping, NULL);
    nl_web_set_access(server, acc);     /* REST 路由守卫：命中后 handler 前判定 */

    /* nl_server 全局挂载（进 handler 前判定，覆盖非 REST 请求）：
     * nl_server_set_access(server, acc); */

    nl_web_start(server);
    /* curl localhost:8080/ping                -> 401 + WWW-Authenticate
     * curl -H 'X-API-Key: my-api-key' ...     -> 200
     * curl -u admin:s3cret ...                -> 200                     */
    nl_web_stop(server);
    nl_web_destroy(server);
    nl_access_destroy(acc);            /* 挂载不接管所有权，销毁由调用方负责 */
    return 0;
}
```

- **判定顺序**：IP 黑名单 → IP 白名单（配置了就必须命中，来源未知按未命中拒绝）→ 凭据（token/basic 任一，未配置凭据时 IP 名单即全部门槛）；401 带 `WWW-Authenticate: Basic`，403 为 JSON 错误体。
- **FRP 场景**：frpc 与 NetLeaf 同机时 TCP 对端是 `127.0.0.1`，开 `X_FORWARDED_FOR` 后按头内真实客户端判名单，本地连接不被误封；不开则头被忽略（客户端伪造 `X-Forwarded-For` 无法绕过黑名单）。
- **性能**：未挂载零开销；纯凭据校验免 `getpeername`，挂载 A/B 压测差异在噪声级。

### MQTT 客户端

```c
#include "netleaf.h"
#include "netleaf_mqtt.h"
#include <stdio.h>

void on_connect(int rc, void* userdata) {
    printf("MQTT connected with result: %d\n", rc);
}

void on_message(const char* topic, const void* payload, size_t len,
                int qos, int retain, void* userdata) {
    printf("Received [%s] (qos=%d retain=%d): %.20s...\n",
           topic, qos, retain, (const char*)payload);
}

int main(void) {
    nl_mqtt_client_t* client = nl_mqtt_create();

    nl_mqtt_connect_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.client_id     = "netleaf_client_001";
    opts.keep_alive    = 60;
    opts.clean_session = 1;

    nl_mqtt_connect(client, "broker.hivemq.com", 1883, &opts, on_connect);
    nl_mqtt_subscribe(client, "netleaf/#", &(nl_mqtt_sub_opts_t){.qos = 1}, on_message, NULL);

    while (nl_mqtt_get_status(client) == NL_MQTT_CONNECTED) {
        nl_mqtt_maintain(client, 1000);
    }

    nl_mqtt_destroy(client);
    return 0;
}
```

## NL扩展系统

NL扩展系统是 NetLeaf 的运行时动态扩展框架：动态库自动发现（放入 `extensions/` 目录，`nl_modules_init()` 时加载）、依赖声明（`nl_extension_dependency_t`，缺失时注册返回 -2）、生命周期与热重载管理。

```c
#include "netleaf_module.h"

// 扩展定义
NL_EXTENSION_DEFINE(
    my_ext, "My Extension", "1.0.0", "Author",
    "My custom extension", "Windows,Linux,MacOS",
    NL_CAP_THREAD_SAFE,
    my_init, my_shutdown, my_is_available, my_version);

// 使用
nl_extension_init_all();
nl_extension_info_t* info = nl_extension_access("lang");
int count = nl_extension_find_by_capability(NL_CAP_SERVER, servers, 10);
nl_extension_reload_all();
nl_extension_shutdown_all();
```

详见 [wiki/Extension.md](wiki/Extension.md) 与 `examples/plugin_example/`、`examples/plugin_template/`。

## 测试

```bash
ctest --test-dir build --output-on-failure
```

注册测试：`ModulesTest` / `FullTest` / `VariableSubstitutionTest` / `AllModulesTest` / `MqttFramesTest` / `HttpFramesTest` / `MqttServerLoopbackTest` / `WebEngineTest` / `LogSystemTest` / `PxWaitTest` / `PipelineTest` / `QuicTlsTest`（BUILD_QUIC 时，QUIC 已停止支持）。压测工具 `test/bench_web.c` 覆盖 CONTENT/FILE/PROXY/慢客户端场景。

## 文档

完整文档见 [wiki/](wiki/Home.md)：快速入门、安装指南、功能特性、API 参考、示例代码、问题排查，以及 TLS、MQTT、Vue、IPC、Lang、LinkAgg、扩展开发等专题页。变更明细见 [CHANGELOG.md](CHANGELOG.md)。

## 更新日志

### v3.1.2-12/30-6i（2026-12-30）

- **Web 引擎 TLS 中继事件化（Linux，opt-in）**：`NETLEAF_WEB_TLS_EVENT=1` 时 HTTPS 上游（http/1.1）握手后双向中继进引擎 epoll 状态机（零隧道线程）；慢客户端/慢上游余量挂 EPOLLOUT 补发，防水平触发忙等；h2 仍线程桥、默认线程模式不变。新增 `TlsRelayEventTest`（20 断言）固化回归。

### v3.1.2-12/30-6h（2026-12-30）

- **LinkAgg 前端事件化（opt-in）**：`NETLEAF_LINKAGG_EVENT=1` 启用 reactor 前端——accept/读/写全在 owner 线程，拉取型后端零线程等待宿主响应（100ms tick 回送）；HTTP 后端仍线程转发；stop 立即唤醒并补发 503。新增 `LinkAggPullEventTest` 固化事件模式回归。

### v3.1.2-12/30-6g（2026-12-30）

- **QUIC RNG 懒初始化竞争修复**：quictls 握手与 h3 连接 ID 生成的 RNG check-then-init 改一次性初始化/CAS 抢建（已停支持模块的同根因收尾）；基线对照确认 QuicTlsTest 两项失败为既有问题。

### v3.1.2-12/30-6f（2026-12-30）

- **legacy 客户端收发超时选项**：新增 `NL_OPT_RCVTIMEO_MS`/`NL_OPT_SNDTIMEO_MS`（三平台 `nl_client_set_option`），慢对端不再无限占用调用线程；默认阻塞语义不变；`AllModulesTest` 新增 200ms recv 超时回归。

### v3.1.2-12/30-6e（2026-12-30）

- **HTTP 客户端明文收发非阻塞化**：明文 send/recv 改非阻塞 + io_timeout 总预算等待（与 TLS 分支同口径），不再依赖 SO_*TIMEO 单次语义；三平台新增 `NL_HTTPS_IO_WOULDBLOCK` 宏。

### v3.1.2-12/30-6d（2026-12-30）

- **LinkAgg 前端 I/O stop 感知**：读请求/HTTP 转发/限时发送在等待切片后检查 `server->running`，停止时立即收尾（此前仅等宿主响应感知停止）；`LinkAggPullTest` 新增半截请求 stop 2s 内返回回归。

### v3.1.2-12/30-6c（2026-12-30）

- **剩余扩展同类竞争修复收尾**：vue/autocomplete/autoroute 的 available/enabled/initialized 标志改原子；autocomplete `feature_mask` 读-改-写改 CAS 循环，并发位更新不丢失。全仓可变 static 排查至此闭环。

### v3.1.2-12/30-6b（2026-12-30）

- **核心注册表/扩展开关同类竞争修复**：Windows 注册表互斥量改 `INIT_ONCE` 一次性初始化（原 check-then-init 并发双重初始化）；模块 lazy 全局开关与 errorpage available/enabled 标志改原子访问。

### v3.1.2-12/30-6a（2026-12-30）

- **协议/模块层同类 static 竞争修复**：LinkAgg 全局 ID 互斥量改 `pthread_once`/`INIT_ONCE` 一次性初始化（原 check-then-init 并发双重初始化）；LinkAgg/MQTT 客户端/服务端 winsock 懒初始化改 `INIT_ONCE`；IPC 开关/可用性读写改原子。HPACK 霍夫曼构建与 lang 计数器确认已有保护。

### v3.1.2-12/30-5k（2026-12-30）

- **公共层同类 static 竞争修复**：日志颜色缓存 `cached` 改原子读 + CAS 发布（无锁日志路径多线程首次并发）；编码模块标志 `g_encoding_module_loaded` init/cleanup/查询改原子访问。`hook_done`/`g_debug_mode`/TLS 契约探测确认已有锁或原子保护，无需改动。

### v3.1.2-12/30-5j（2026-12-30）

- **同类 static 竞争排查修复**：Linux legacy 服务端两处连接上限拒绝日志计数器改原子自增（多 server accept 线程并发）；Windows `init_winsock` 改 `INIT_ONCE` 线程安全一次性初始化，消除并发首次 create/start 的重复 WSAStartup 与标志竞争。

### v3.1.2-12/30-5i（2026-12-30）

- **修复 Web 引擎 scaler 速率快照数据竞争**：Linux/macOS `nl_web_engine_scaler` 的 `ac_prev` 从进程级 `static` 改为线程局部变量，消除同进程多 server 并发读写（TSan 2 个同根因 data race）；`LifecycleStressTest` 新增多 server auto scaler 并发回归。

### v3.1.2-12/29-5h（2026-12-29）

- **Windows 命名管道 nl_ipc_destroy 去阻塞**：销毁监听实例跳过 `FlushFileBuffers`，改为 CancelIoEx + DisconnectNamedPipe + CloseHandle，对端不读时不再阻塞回收路径。

### v3.1.2-12/29-5g（2026-12-29）

- **LinkAgg 停止中止等待宿主响应**：`nl_lagg_wait_for_response` 检查 `server->running`，停止后立即退池并回 503，`nl_lagg_stop` 不再等 pull timeout 与重试；`LinkAggPullTest` 新增 2500ms 内停止回归断言。

### v3.1.2-12/29-5f（2026-12-29）

- **LinkAgg 前端连接非阻塞空闲超时 I/O**：连接线程内客户端 socket 切非阻塞，请求读取、状态/响应发送与 HTTP 后端转发走 `nl_px_wait_fd` 空闲超时预算（按进展刷新）；`on_connect` 回调期间保持原阻塞+超时语义。

### v3.1.2-12/29-5e（2026-12-29）

- **Windows 引擎 HTTPS 上游 TLS 握手事件化**：新增 `PR_WIN_PHASE_TLS_HS`，IOCP 引擎用 `MSG_PEEK` 读探针和写等待重试推进非阻塞握手，完成后移交隧道线程中继；失败回 502 并回收；无 nb 接口回退阻塞路径。

### v3.1.2-12/29-5d（2026-12-29）

- **macOS 引擎 HTTPS 上游 TLS 握手事件化**：新增 `PRM_PHASE_TLS_HS`，kqueue 事件循环按握手 `want` 方向驱动非阻塞 TLS 握手，完成后移交隧道线程中继；失败回 502，无 nb 接口回退阻塞路径；`pr_tls_nb` 会话由槽位/引擎销毁释放。

### v3.1.2-12/29-5c（2026-12-29）

- **POSIX IPC 限时发送强化**：`nl_ipc_send_timeout` 用 `MSG_DONTWAIT` + 单调时钟总预算，大块数据也能按超时返回；`LinkAggPullTest` 增大块超时回归。

### v3.1.2-12/29-5b（2026-12-29）

- **新增 `nl_ipc_close_nowait`**：Windows 命名管道跳过 `FlushFileBuffers` 非阻塞关闭；LinkAgg 服务端连接清理改用该接口，避免慢对端卡住 stop。

### v3.1.2-12/29-5a（2026-12-29）

- **LinkAgg 宿主池响应发送限时化**：响应/错误应答改用 `nl_ipc_send_timeout(...,500)`，数据分块发送并检查 running，避免慢宿主卡住 stop。

### v3.1.2-12/29-4k（2026-12-29）

- **Windows 命名管道 IPC 去阻塞**：accept/connect/send/recv 限时接口用 overlapped I/O 实现；LinkAgg 全平台改用 500ms 超时 accept/读，停止路径不再依赖自连接唤醒或 BYE。

### v3.1.2-12/29-4j（2026-12-29）

- **平台扩展目录整理**：IPC/lazy/encoding/sysinfo/https 的平台专属源码迁入 `src/<平台>/<扩展名>/`，同步更新 CMake 与文档引用，不改平台核心文件位置。

### v3.1.2-12/29-4i（2026-12-29）

- **服务端 running 标志统一原子化**：HTTP/HTTP2、WebSocket、LinkAgg、legacy 服务端/Web 引擎、QUIC、MQTT、Windows worker 池的 `running` 读写全部改为 `__atomic_load_n/__atomic_store_n`；新增 `LifecycleStressTest` 固化多轮启停回归。

### v3.1.2-12/29-4h（2026-12-29）

- **LinkAgg 停止路径清理 BYE 阻塞发送（POSIX）**：宿主读线程已 500ms 超时感知 stop，stop 直接 join；Windows 保留 BYE。

### v3.1.2-12/29-4g（2026-12-29）

- **LinkAgg 宿主读线程停止响应**：`nl_lagg_reader_fill` 改用 `nl_ipc_recv_timeout(...,500)` 并在超时后检查 `server->running`，停止时及时退出；`LinkAggPullTest` 通过。

### v3.1.2-12/29-4f（2026-12-29）

- **IPC 限时收发**：新增 `nl_ipc_send_timeout` / `nl_ipc_recv_timeout`（POSIX 用统一等待接口，Windows 回退阻塞）；`LinkAggPullTest` 补收发断言。

### v3.1.2-12/29-4e（2026-12-29）

- **LinkAgg 停止路径清理**：POSIX 池 accept 已用 500ms 超时，`nl_lagg_stop` 移除 POSIX 下的自连接唤醒（Windows 保留）；`LinkAggPullTest` 通过。

### v3.1.2-12/29-4d（2026-12-29）

- **IPC 限时 connect**：新增 `nl_ipc_connect_timeout`（POSIX 非阻塞 connect + 等待可写 + SO_ERROR；Windows 回退阻塞）；`LinkAggPullTest` 补断言。

### v3.1.2-12/29-4c（2026-12-29）

- **IPC 限时 accept**：新增 `nl_ipc_accept_timeout`（POSIX 用统一等待接口超时，Windows 回退阻塞）；LinkAgg 池 accept 线程在 POSIX 改用 500ms 超时循环。
- **验证**：`LinkAggPullTest` 新增超时 accept 断言并通过；glibc/musl `ctest` 21/21。

### v3.1.2-12/29-4b（2026-12-29）

- **Sanitizer 测试支持**：`NETLEAF_ENABLE_TSAN` / `NETLEAF_ENABLE_ASAN` 构建选项（互斥）与 `SanitizerSmokeTest`（仅 sanitizer 构建注册；环境不支持 TSan 时按 Skipped 处理）；`.gitignore` 忽略 `build-asan/`、`build-tsan/`。

### v3.1.2-12/29-4a（2026-12-29）

- **Linux 引擎 HTTPS 上游 TLS 握手事件化**：新增 `PR_PHASE_TLS_HS`，引擎事件循环按 want 方向驱动非阻塞 TLS 握手，完成后移交隧道线程中继；失败的握手回 502 并回收，槽位迁移/线程上限语义保持。
- **验证**：`TlsMigrationTest` 20/20；glibc/musl `ctest` 21/21。

### v3.1.2-12/29-3k（2026-12-29）

- **TLS 非阻塞握手接口**：`nlh_tls_conn_wrap_nb` / `nlh_tls_conn_handshake` / `nlh_tls_conn_alpn`，并扩展公共层 TLS 契约 `nl_px_tls_api`（`conn_wrap_nb` / `conn_handshake` / `conn_alpn` 可选）；为 Web 引擎 TLS 上游隧道事件化做准备。
- **验证**：`HttpsWsTest` 新增非阻塞握手断言（37→43）；glibc/musl `ctest` 21/21。

### v3.1.2-12/28-3j（2026-12-28）

- **统一 fd 等待接口**：新增 `nl_px_wait_fd/two/many`（POSIX `poll`、Windows `WSAPoll`），替换全项目 `select()/FD_SET` 等待，消除 fd ≥ FD_SETSIZE(1024) 越界写风险；`PxWaitTest` 用 fd 1100+ 验证（17 项断言）。
- **管道化请求崩溃修复**：Linux 引擎 `pr_parse_dispatch` 递归改固定栈帧迭代（100 个连续管道请求不再耗尽 512KB 线程栈），增加迭代上限与更多错误日志（超长请求行/头、写失败、各类缓冲分配失败）；`PipelineTest` 验证 100 个管道请求全部 200。
- **验证**：glibc/musl `ctest` **21/21**；`bench_web auto A 4 3` glibc QPS 2535 / musl 851（0 错误）；Windows mingw 语法检查通过。

### v3.1.2-12/27-3i（2026-12-27）

- **服务端 SIGPIPE 防护**：POSIX 下 HTTP/HTTP2/WS/LinkAgg/IPC 服务入口启动时忽略 SIGPIPE，避免对端断开时写回（含 TLS 发送）终止进程；Windows 不涉及。
- **验证**：`HttpEventTest`（断言 55→56）、`HttpsWsTest`（36→37）、`LinkAggPullTest` 新增 SIGPIPE 忽略断言；glibc/musl `ctest` 19/19；Windows/macOS 语法检查通过。

### v3.1.2-12/27-3h（2026-12-27）

- **LinkAgg 连接上限**：`NETLEAF_LINKAGG_MAX_CONNS` 可选设置前端活跃连接上限，超限新连接直接 503、不创建连接线程/不进入数据池（默认不限）。
- **验证**：`LinkAggPullTest` 新增上限用例（保持一个连接后第二个请求 503 且 pull 取不到）；glibc/musl `ctest` 19/19；Windows 语法检查通过。

### v3.1.2-12/27-3g（2026-12-27）

- **Web 引擎隧道线程上限**：`NETLEAF_ENGINE_TLS_THREADS` 可选设置 TLS/H2C 隧道线程并发上限，超限新请求立即 503（CAS 预留名额，默认不限）；作为事件化前的资源保护。
- **验证**：`TlsMigrationTest` 新增加上限并发用例（断言 13→20）；glibc/musl `ctest` 19/19；Windows/macOS 语法检查通过。

### v3.1.2-12/27-3f（2026-12-27）

- **WebSocket 升级握手分片修复**：三平台 `websocket_handshake` 循环读取拼接到 `\r\n\r\n`，不再假设一次 recv 拿到完整请求；`HttpsWsTest` 的 WSS 升级分两段写入验证。
- **验证**：glibc/musl `ctest` 19/19；TLS2 临时构建（补桩未提交）`ctest` 19/19、`HttpsWsTest` 36/36、MQTT over TLS 164/164。

### v3.1.2-12/27-3e（2026-12-27）

- **MQTT 服务端 TLS 收发非阻塞**：握手后保持非阻塞 TLS 会话，事件循环读 `WANT` 视为暂无数据、出站缓冲经 TLS `flush_out` 续发；同步 `handle_connection` 路径仍切回阻塞。TLS2 本地构建验证：新增 MQTT over TLS 回环用例（13 项断言，断言 151→164）。
- **验证**：主配置 glibc/musl `ctest` 19/19；TLS2 构建 MQTT 用例 164/164；Windows/macOS 语法检查通过（TLS2 本地验证为临时补桩，未提交）。

### v3.1.2-12/27-3d（2026-12-27）

- **HTTPS 客户端超时生效**：TLS 握手后切非阻塞 TLS 会话，发送/读取走带时限的等待循环（明文仍阻塞 send/recv）；请求总时限也约束发送阶段；三平台新增 `NL_HTTPS_WAIT_READABLE`。
- **验证**：`HttpsWsTest` 新增 `/slow` 慢响应用例（3 项断言），断言 33→36；glibc/musl `ctest` 19/19；Windows/macOS 语法检查通过。

### v3.1.2-12/27-3c（2026-12-27）

- **HTTP 客户端请求总时限**：默认 60s（`NETLEAF_HTTP_CLIENT_TOTAL_TIMEOUT_MS` 可覆盖），按剩余预算切片设置 SO_RCVTIMEO；读错误/超时（含已收部分字节）返回负值，不再把截断响应当 200。tls2/tls3 收到对端 close_notify 改返回 0（EOF），避免 HTTPS 正常关闭被误判。
- **验证**：`HttpEventTest` 新增慢速滴流服务端用例，断言 51→55；glibc/musl `ctest` 19/19；Windows/macOS 语法检查通过。

### v3.1.2-12/27-3b（2026-12-27）

- **HTTP 客户端读写超时**：连接后设置 SO_RCVTIMEO/SO_SNDTIMEO（默认 30s，可用 `NETLEAF_HTTP_CLIENT_TIMEOUT_MS` 覆盖）；未读到任何响应字节时请求返回负值（不再伪装 200）。
- **验证**：`HttpEventTest` 新增静默服务端读超时用例，断言 47→51；glibc/musl `ctest` 19/19；Windows/macOS 语法检查通过。

### v3.1.2-12/27-3a（2026-12-27）

- 版本号序列由 `2k` 切换至 `3a`（`CMakeLists.txt` / `include/netleaf.h`），无功能改动。

### v3.1.2-12/27-2k（2026-12-27）

- **通用日志无锁化**：stderr 输出改直接 fd 写（去掉 stdio 锁）；级别/调试开关原子读写；回调配置 seqlock 无锁快照（并发设置不丢消息）。
- **验证**：`LogSystemTest` 新增并发切换压力用例，全部通过；glibc/musl `ctest` 19/19；Windows/macOS 语法检查通过。

### v3.1.2-12/27-2j（2026-12-27）

- **Windows 明文 HTTP 服务端接入公共事件实现（opt-in）**：公共事件 include 完成 fd/IO/错误/线程/监听生命周期的跨平台宏化；Windows 提供 winsock/CreateThread 宏并包含该实现，默认仍走每连接线程路径，`NETLEAF_HTTP_EVENT=1` 启用事件路径；Linux/macOS 行为不变。
- **验证**：glibc/musl `ctest` 19/19；Windows（mingw）/macOS（clang 桩头）语法检查通过（未实机）。

### v3.1.2-12/27-2i（2026-12-27）

- **HTTP 服务端事件实现公共化 + macOS 接入（opt-in）**：新增 `netleaf_http_event_common.inc.c`（事件连接/生命周期/非阻塞 TLS 复用）；Linux 行为不变，macOS 可设 `NETLEAF_HTTP_EVENT=1` 走事件路径；Windows 仍为每连接线程。
- **验证**：glibc/musl `ctest` 19/19；`HttpEventTest` 47/47、`HttpsWsTest` 33/33；macOS 桩头语法检查通过（未实机）。

### v3.1.2-12/27-2h（2026-12-27）

- **裸 socket 客户端封装**：Linux/macOS/Windows `nl_client_connect` 改 `getaddrinfo`（域名）+ 5 秒限时非阻塞连接（poll/select + SO_ERROR，结束后恢复阻塞标志，仅成功置 connected）。
- **验证**：`AllModulesTest` 新增客户端用例（9 项断言）；glibc/musl `ctest` 19/19；Windows/macOS 语法检查通过。

### v3.1.2-12/27-2g（2026-12-27）

- **HTTP 客户端 wrapper**：`nl_http_client_connect` 改限时（5s）非阻塞连接（`AF_UNSPEC` 支持域名/IPv6、多候选回退、`select`+`SO_ERROR` 判定；连接后恢复阻塞态）；Linux/macOS/Windows 平台适配文件新增相应连接宏。
- **验证**：`HttpEventTest` 新增客户端连接用例，断言 37→47；glibc/musl `ctest` 19/19；Windows/macOS 语法检查通过。

### v3.1.2-12/27-2f（2026-12-27）

- **MQTT 服务端周期落盘后台化**：启用落盘且配置间隔时创建后台落盘线程；事件循环只置请求标志（不写文件），后台线程 trylock 取 API 锁后落盘，拿不到锁则下轮重试；stop 先停线程再 compact（避免与回调内 stop 死锁），destroy 兜底停线程。
- **验证**：`MqttServerLoopbackTest` 新增周期落盘用例，断言 145→151；glibc/musl `ctest` 19/19；Windows mingw 语法检查通过。

### v3.1.2-12/27-2e（2026-12-27）

- **MQTT 客户端 wrapper**：`nl_mqtt_connect` 改限时（5s）非阻塞连接（`getaddrinfo` 支持域名与 IPv4/IPv6、多候选回退、`select`+`SO_ERROR` 判定）；发送遇 `EAGAIN` 保留余量待下次 maintain，接收 EAGAIN 判断跨平台化；TLS 握手期间临时阻塞。
- **验证**：`MqttServerLoopbackTest` 新增客户端连接用例，断言 133→145；glibc/musl `ctest` 19/19；Linux/Windows 语法检查通过。

### v3.1.2-12/27-2d（2026-12-27）

- **Web 引擎迁移队列无锁化**：Linux/macOS 引擎迁移队列由自旋锁单链表改为 `nl_mpmc_ring` 批次环（源入批、目标整批导入；环满按导入失败回收；退出清空后销毁）。
- **懒加载状态表无锁化**：Linux/macOS/Windows 懒加载模块的启用/加载/状态/线程数字段改原子读写，查询与加载快路径无锁。
- **验证**：glibc/musl `ctest` 19/19；`WebEngineTest` 154 项、`TlsMigrationTest` 13 项、`test_all` 通过；macOS/Windows 语法检查通过。

### v3.1.2-12/27-2c（2026-12-27）

- **MQTT 服务端 TLS 握手非阻塞化**：`nl_mqtt_server_tls_accept` 改为非阻塞推进（WANT_READ/WANT_WRITE 挂起、事件循环按读写关注推进、完成后恢复阻塞会话），`handle_connection` 用同步等待兼容；修正 `tls_handshake_timeout_sec<=0` 语义与旧常量名 `nl_tls2_OK`→`NL_TLS2_OK`。
- **验证**：glibc 与 musl `ctest` 19/19（非 TLS 构建）；TLS 分支 Linux/Windows 语法检查通过（本机 mbedtls 2.x 缺 `JoinPaths.cmake`，`BUILD_TLS=ON` 无法配置）。

### v3.1.2-12/27-2b（2026-12-27）

- **MQTT 服务端事件循环去阻塞**：`nl_mqtt_server_poll` 的 poll/select 等待移出全局 API 锁（外部 publish/stop/disconnect 不再被等待阻塞，等待返回后按 (客户端 id, fd) 快照匹配）；裸 TCP 客户端改非阻塞，慢客户端数据进入每连接写队列（上限 4MB）并由 `POLLOUT` 续发。
- **验证**：`MqttServerLoopbackTest` 新增并发与慢客户端用例，断言 113→133；glibc 与 musl `ctest` 19/19。

### v3.1.2-12/26-2a（2026-12-26）

- **公共限时建连**：`nl_px_connect_timeout` 改非阻塞 connect + poll 限时；Linux H2 桥接本地连接回调改用该接口。
- **macOS 引擎**：域名异步解析线程 + 非阻塞建连（解析中/连接中阶段、5s 超时回 502、迟到结果按连接代号丢弃）。
- **Windows IOCP 引擎**：域名异步解析线程（`IOCP_DNS_KEY` 完成包回投）+ ConnectEx 覆盖 CONNECT 隧道，建连成功收口复用。
- **修复**：Linux/macOS `pr_nb_connect` 多候选快速失败探测；Linux 解析线程直接连上时上游 fd 以 ADD 注册（原固定 MOD 导致响应不被读取）。
- **验证**：glibc 与 musl `ctest` 19/19，`WebEngineTest` 154 项断言；macOS/Windows 仅语法检查。

### v3.1.2-12/26-1f（2026-12-26）

- **Linux 引擎域名异步解析**：域名上游与 CONNECT 目标不再在引擎事件循环线程内调 `getaddrinfo`——数字地址走 `inet_pton` 快路径直接非阻塞连接，域名任务交给每引擎一个解析线程（解析 + 非阻塞 connect），完成后经 `wake_pipe` 唤醒引擎应用结果；槽位以新增 RESOLVING 阶段挂起并暂停客户端读，解析与建连共用 5 秒超时，失败回 502，过期结果丢弃并关闭 fd。解析线程创建失败回退同步解析。`WebEngineTest` 新增域名反代 / 域名 CONNECT / 失败 502 / 挂起不阻塞用例，断言 154 项，ctest 19/19。

### v3.1.2-12/25-1e（2026-12-25）

- **Linux 引擎上游非阻塞建连**：事件循环内阻塞 `connect` 改为 `O_NONBLOCK` 发起，`EINPROGRESS` 时槽位进入 CONNECTING 阶段（客户端暂停读、上游注册 `EPOLLOUT`），可写事件以 `SO_ERROR` 判定后继续原代理 / HTTPS 隧道 / CONNECT 流程或回 502；5 秒建连超时由空闲扫描兜底。`WebEngineTest` 新增挂起上游不阻塞引擎、超时与拒绝连接 502 用例，断言 138 项，ctest 19/19。

### v3.1.2-12/25-1d（2026-12-25）

- **通用日志文件 sink 无锁化**：文件 sink 由 stdio `FILE*` 改为追加模式裸 fd，写出路径不取锁（`g_inflight` 原子公告、`g_fd` 复核、直接 `write`），轮转与开关文件持锁串行并等待在途写者退出；逐行落盘、轮转链、callback 与级别语义不变，ctest 19/19。
- **访问日志异步通道无锁双环**：`nl_log_acc` / `nl_log_acc_line` 经 `nl_mpmc_ring` 数据环与空闲槽环交给后台批量写出，槽池启动时一次性分配，入队不取锁、不 malloc；槽耗尽按原语义计数并在 drain 汇总报 ERROR。

### v3.1.2-12/23-1c（2026-12-23）

- **H2 WebSocket 与同端口 WS**：新增 RFC 8441 Extended CONNECT（`SETTINGS ENABLE_CONNECT_PROTOCOL`、`:protocol=websocket`、200 HEADERS 后 DATA 隧道），`nl_http_server`（h2c / h1）与 `nl_https_server`（ALPN h2 / h1）均可通过 `set_ws_handler` 提供同端口 WS。端口共存规则：h1 HTTP+WS（Upgrade/101）可同端口；h2+h2 WS（Extended CONNECT）可同端口；h1 连接不能使用 h2 WS，h2 连接也不能使用 h1 WS Upgrade，反之亦然（明文监听由 `enable_http2` 选择 h1/h2，TLS 由 ALPN 每连接选择）。
- **HTTP/HTTPS 服务端接口分工**：`nl_http_server_*` 只启动明文 HTTP（不再公开 `nl_http_server_enable_tls` / `nlh_server_enable_tls`）；HTTPS 服务端统一使用 `nl_https_server_*`（旧 `nlh_tls_server_*` 为兼容别名）。明文 HTTP WS 公共接口为 `nl_http_server_set_ws_handler` / `nl_http_ws_send`。
- **HTTPS/WSS 职责修正**：`netleaf_https` 回归 tls2/3 与 core HTTP/WS 之间的 TLS 传输适配层——core 持有 HTTP/1.1、HTTP/2、WS 协议状态机与 HTTP/WS 服务端，`netleaf_tls2/tls3` 提供 TLS 原语，https 库只负责把 core HTTP/WS 包装成 HTTPS/WSS（`nl_http_server_enable_tls` 恢复可用、`nlh_tls_server_*` 改为 core 服务端薄封装、core WS 的 WSS 经 https 扩展契约桥接）。移除 https 目标重复的 H1/H2 会话与 WS 帧实现；`test_https_ws` 扩展至 34 项断言覆盖 core HTTPS/WSS/明文路径，ctest 17/17。

### v3.1.0-RC1（2026-12-01）

- **跨协议反代可用性修复**：h2c 响应 body 丢失（HPACK 编码头名未小写化，违反 RFC 7540 §8.2 被客户端拒收）、h2c upgrade 升级握手回 101 后断连（升级请求原文误入预流读取缓冲）、HTTPS 上游 502（TLS 契约探测时 https 扩展未加载）、TCP 透传裸字节被 curl 按 HTTP/0.9 拒收（三平台改为首个上游数据块前包装 `HTTP/1.1 200` 头、EOF 定界）
- **反代引擎归池僵尸事件修复（P0）**：上游断开后归池 fd 仍留在 epoll 集，EPOLLRDHUP 水平触发导致引擎忙等瘫痪（accept 饿死、新连接 000）。归池前补 `epoll_ctl(DEL)`；事件 data 编码升级 `fd<<32|idx`，`state=0` 兜底可回收漏摘 fd。Linux 独有路径（macOS 有 `EV_DELETE`、Windows 走 IOCP）
- **IPC endpoint 超长拒绝**：`nl_ipc_create` 超长 endpoint 三平台一致报错返回 NULL，关闭「unix socket `sun_path` 108 字节静默截断导致连错路径」遗留项；顺带修复 macOS `parse_endpoint` 按 512 拷入 `host[256]` 的栈溢出；Linux `endpoint` 缓冲 512 → 108（单实例 -77.7%）。新增边界回归测试，ctest 12/12
- **TCP 引擎优化**：engine 三平台 accept 补关 Nagle（`set_tcp_nodelay`，消除小响应约 40ms 粘连延迟——legacy 已修而 engine 漏设）；Linux 引擎 `accept4` 合并 accept+2×fcntl；请求头单遍评估 `nl_px_req_eval()`（原每请求 3 次全头行扫描 → 1 次）；`nl_px_find_hdr_end()` 用 memchr/SIMD 定位头终止符；`pr_conn_close` 去掉冗余 `epoll_ctl(DEL)`（close 自动摘除）；`PR_ST_EPOUT` 标志位让 keep-alive 只在真挂过 EPOLLOUT 时才 MOD。bench 场景 A：legacy 18420 QPS（+2.8%）
- **审查修复**：HTTP/2 无正文 GET 不再挂起（`h2_request_expects_body()`，3 项流状态机断言修复）；语言码严格 `xx_xx`（2+2）校验；测试断言纠正。**ctest 12/12 通过**

### v3.1.0（2026-11-22）

- **`nlh_*` HTTP 协议层修复**：补 `100 Continue` 握手（curl >1MB 上传白等 1s → 4MB 实测 23ms）；头字段超限（值 >4096B 规范上限 / 条目 >64）回 `431` 不再静默截断；请求体超 64MiB 总上限回 `413` 不再提前回 200 脏数据；修复请求头扫描漏掉最后一个头行（`Content-Length` 恒丢失）的连带缺陷
- **`nlh_resp_file` 缺文件回 404**：文件不存在时立即 `404 + 空正文`（旧为 200+头 后 0 字节挂死，实测 655s）
- **明文 HTTP 客户端**：`nlh_client_connect(host, port, NULL)` 支持不走 TLS 的明文路径；`nlh_client_request` 文档明确 `out_buf` 为原始响应并新增 `nlh_resp_body_offset()` 切割辅助
- **`nlh_server_enable_tls` 防误用**：标记 deprecated 并在调用时输出运行时错误日志，提示改用 `nlh_tls_server_*`
- **版本 3.1.0**；双平台 ctest 11/11 通过（新增 HttpFramesTest 边界用例组）

### v3.0.1（2026-11-21）

- **统一日志系统**：三平台重复日志实现（各 ~120 行）下沉为单份平台无关核心 `src/common/nl_logsys.c`（净删约 360 行）；时间戳精确到毫秒、输出携带线程 ID、级别定宽对齐；新增文件落盘 + 按大小轮转（`nl_log_set_file` / `nl_log_close_file`）与级别查询（`nl_log_get_level`）；控制台输出按级别着色（遵循 `NO_COLOR`）；`http_tls` 裸 `fprintf` 收敛为 `nl_log_error`；新增回归测试 `LogSystemTest`（Windows/Linux 双平台 11/11 通过）
- **QUIC/H3 停止支持**：`quic` 扩展因协议栈缺陷无法修复，自 2026-11-21 起停止支持、不再更新（源码保留、`BUILD_QUIC` 默认 OFF）

### v3.0.1（2026-11-08）

- **LinkAgg 反向数据池**：链路聚合改为"宿主主动拉取"——接入请求按端点入池，`nl_lagg_pull()` 拉取、`nl_lagg_request_respond()` 回送；客户端等待超时后重试一次，仍超时标记端点异常并返回 503，宿主恢复拉取后自动转健康
- **TLS2/TLS3 非阻塞异步**：新增 `nl_tls2_set_nonblocking()` / `nl_tls3_set_nonblocking()`，握手/收发直接返回 `WANT_READ`/`WANT_WRITE` 由事件循环驱动；修复 `handshake()` 始终返回 INVALID_STATE 的问题
- **公共代码提取**：三平台 LinkAgg 重复实现合并为单份共享核心 `netleaf_linkagg_core.c`（约省 47KB）；`nl_lagg_start()` 改为非阻塞启动
- **Windows 命名管道字节模式**：64KB 缓冲，任意大小载荷正常收发；新增回归测试 `test_linkagg_pull`
- **HTTP/2 / HTTPS 稳定性修复（2026-11-13）**：HTTPS/1.1 大于 16KB 的内存体响应与 H2 大响应截断挂死修复（写路径循环处理部分写）；`nlh_resp_file` 在 H2 下 body 为 0 修复（文件流式 DATA 帧）；H2 流在 END_STREAM/CLOSED 后立即摘链释放，修复长连接累计请求 OOM；H2 发帧攒批减少 TLS 小写、提升 QPS
- **安卓独立化（minSdk 21）**：平台差异后端拆入 `src/android/`（Bionic iconv 按 API 28 启用、运行库版本串），三 ABI 交叉编译实测通过（NDK r30）
- **跨协议反代 5 项缺陷修复（2026-11-15）**：`.so` 后缀差一导致 Linux/macOS 扩展无法自动加载修复；扩展发现改为文件名派生优先并移除 `get_module_info` 误用（段错误）、`dlsym` 校验 `library_id` 防跨模块误注册；`nl_proxy_connect_upstream` 改用新 `conn_wrap` TLS 契约（修复 HTTPS/H2 上游 100% 502）；移除 H2 侧 HPACK 容量更新写入错位
- **HPACK 动态表容量更新解码**：`hpack_decode_header` 支持 RFC 7541 §6.3 容量更新指令，不再整块错位丢 `:path`
- **worker 池显式启用（2026-11-15）**：Linux/macOS worker 池默认不启动（纯 epoll/kqueue），配置了并发度也需在 `nl_server_start()` 前调用新 API `nl_server_start_workers()` 才建池；修复 stop+destroy 双重 join 段错误

### v3.0.0（2026-10-31）

- **Web 引擎全异步重构（P1-P12）**：`nl_web_engine_t` 事件引擎 + 流式 body/chunked + 多实例 + 30s 空闲扫描；P8 压测（PROXY 超 legacy 池、10MB 文件 RSS -97%）；P10 sendfile/TransmitFile 零拷贝（3.3~5.9x）；P11 macOS/Windows 对齐；P12 测试体系（9 用例，ASan/TSan 全过）
- **HTTP/2 补完**：HPACK 双动态表 + RFC 7541 Huffman、流状态机、RST_STREAM/GOAWAY（47 断言）
- **HTTPS/2**：`nlh_tls_server_*` TLS 服务端 + ALPN h2 分流
- **Windows 全 IOCP 化**：`nl_server_*` worker 池退役，AcceptEx 预 post + 完成线程；UDP 16 槽接收环
- **QUIC/H3 拆出**独立 `quic` 扩展（`BUILD_QUIC` 默认 OFF）

> v2.4.2 及更早版本的变更见 [CHANGELOG.md](CHANGELOG.md)。

## 版本历史

| 版本 | 日期 | 更新内容 |
| --- | --- | --- |
| 3.1.2-12/30-6i | 2026-12-30 | Web engine TLS relay eventization on Linux (opt-in NETLEAF_WEB_TLS_EVENT=1): http/1.1 upstream relay runs in engine epoll state machine (zero tunnel threads), EPOLLOUT remainder flush both directions, level-trigger busy-loop guards, h2 stays threaded; TlsRelayEventTest (20 asserts) added; glibc/musl ctest 24/24 |
| 3.1.2-12/30-6h | 2026-12-30 | LinkAgg frontend eventization (opt-in NETLEAF_LINKAGG_EVENT=1): reactor owner-thread accept/read/write, zero-thread pull waits via 100ms tick, HTTP backends stay threaded; LinkAggPullEventTest added |
| 3.1.2-12/30-6g | 2026-12-30 | QUIC RNG lazy-init race fix (discontinued module, same-root-cause closure): quictls via pthread_once/INIT_ONCE, h3 conn-id via CAS build state machine; baseline-confirmed pre-existing QuicTlsTest failures unrelated |
| 3.1.2-12/30-6f | 2026-12-30 | Legacy nl_client socket options NL_OPT_RCVTIMEO_MS/SNDTIMEO_MS on all platforms (ms; 0=blocking default); AllModulesTest 200ms recv-timeout regression |
| 3.1.2-12/30-6e | 2026-12-30 | HTTP client plaintext send/recv nonblocking with io_timeout budget (same policy as TLS branch); NL_HTTPS_IO_WOULDBLOCK macro on all three platforms |
| 3.1.2-12/30-6d | 2026-12-30 | LinkAgg frontend I/O stop-aware: read/forward/send check server->running after each wait slice; half-request stop regression (<2s) added to LinkAggPullTest |
| 3.1.2-12/30-6c | 2026-12-30 | Final static race sweep: vue/autocomplete/autoroute flags atomized; autocomplete feature_mask read-modify-write via CAS loop; repo-wide mutable-static audit closed |
| 3.1.2-12/30-6b | 2026-12-30 | Core registry/extension-flag static race sweep: Windows registry mutex via INIT_ONCE; module lazy global switch and errorpage available/enabled flags atomized |
| 3.1.2-12/30-6a | 2026-12-30 | Protocol/module static race sweep: LinkAgg global ID mutex via pthread_once/INIT_ONCE; LinkAgg+MQTT winsock lazy init via INIT_ONCE; IPC enable/available flags atomized |
| 3.1.2-12/30-5k | 2026-12-30 | Common-layer static race sweep: log color cache atomized (atomic load + CAS publish); encoding module flag atomic init/cleanup/query; hook_done/debug/TLS-probe confirmed already guarded |
| 3.1.2-12/30-5j | 2026-12-30 | Same-root-cause static race sweep: Linux legacy reject-log counters atomized; Windows init_winsock switched to INIT_ONCE thread-safe one-time init |
| 3.1.2-12/30-5i | 2026-12-30 | Fix TSan data race in Linux/macOS web engine scaler: per-process static `ac_prev` rate snapshot changed to per-thread local; LifecycleStressTest adds multi-server auto-scaler regression |
| 3.1.2-12/29-5h | 2026-12-29 | Windows named-pipe nl_ipc_destroy skips blocking FlushFileBuffers (CancelIoEx + DisconnectNamedPipe + CloseHandle, same policy as nl_ipc_close_nowait) |
| 3.1.2-12/29-5g | 2026-12-29 | LinkAgg 停止时中止等待宿主响应（nl_lagg_wait_for_response 检查 server->running，及时回 503）；LinkAggPullTest 新增停止耗时回归；glibc/musl 全量 ctest 22/22 |
| 3.1.2-12/29-5f | 2026-12-29 | LinkAgg 前端连接非阻塞空闲超时 I/O（请求读/状态写/HTTP 后端转发用 nl_px_wait_fd 空闲预算）；LinkAggPullTest 通过，MinGW 语法检查通过，glibc/musl 全量 ctest 22/22 |
| 3.1.2-12/29-5e | 2026-12-29 | Windows Web 引擎 HTTPS 上游 TLS 握手事件化（PR_WIN_PHASE_TLS_HS；IOCP 读探针/写重试驱动非阻塞握手，完成后移交线程中继，失败回 502）；MinGW 语法检查通过，glibc/musl 全量 ctest 22/22 |
| 3.1.2-12/29-5d | 2026-12-29 | macOS Web 引擎 HTTPS 上游 TLS 握手事件化（PRM_PHASE_TLS_HS；kqueue 驱动非阻塞握手，完成后移交线程中继，失败回 502）；clang 语法校验通过，glibc/musl 全量 ctest 22/22 |
| 3.1.2-12/29-5c | 2026-12-29 | POSIX nl_ipc_send_timeout 改为 MSG_DONTWAIT + 单调时钟总超时预算，大块数据限时返回；LinkAggPullTest 增大块超时断言 |
| 3.1.2-12/29-5b | 2026-12-29 | 新增 nl_ipc_close_nowait（Windows 命名管道跳过阻塞 FlushFileBuffers）；LinkAgg 服务端连接清理改用非阻塞关闭 |
| 3.1.2-12/29-5a | 2026-12-29 | LinkAgg 宿主池响应/错误应答改用限时 IPC 发送，数据分块并检查 running，避免慢宿主阻塞 stop；LinkAggPullTest 通过 |
| 3.1.2-12/29-4k | 2026-12-29 | Windows 命名管道 IPC 实现限时 accept/connect/send/recv（overlapped I/O）；LinkAgg 停止路径全平台移除自连接唤醒/BYE；跨平台 IPC 超时回归测试 |
| 3.1.2-12/29-4j | 2026-12-29 | 平台扩展专属源码迁入 src/<平台>/<扩展名>/ 目录（ipc/lazy/encoding/sysinfo/https）；CMake 与文档引用同步更新 |
| 3.1.2-12/29-4i | 2026-12-29 | 服务端 running 标志全项目原子化；新增 LifecycleStressTest 反复启停回归；glibc/musl 全量测试各 22 项通过（4h 合并验证） |
| 3.1.2-12/29-4h | 2026-12-29 | LinkAgg 停止路径 POSIX 移除 BYE 阻塞发送（宿主读线程 500ms 超时感知 stop，直接 join）；LinkAggPullTest 通过 |
| 3.1.2-12/29-4g | 2026-12-29 | LinkAgg 宿主读线程改用 nl_ipc_recv_timeout 500ms 超时检查 running；LinkAggPullTest 通过 |
| 3.1.2-12/29-4f | 2026-12-29 | 新增 nl_ipc_send_timeout/nl_ipc_recv_timeout（POSIX 超时等待，Windows 回退阻塞）；LinkAggPullTest 补断言 |
| 3.1.2-12/29-4e | 2026-12-29 | LinkAgg 停止路径移除 POSIX 自连接唤醒（池 accept 已 500ms 超时；Windows 保留）；LinkAggPullTest 通过 |
| 3.1.2-12/29-4d | 2026-12-29 | 新增 nl_ipc_connect_timeout（POSIX 非阻塞 connect，Windows 回退阻塞）；LinkAggPullTest 补断言 |
| 3.1.2-12/29-4c | 2026-12-29 | 新增 nl_ipc_accept_timeout（POSIX 超时 accept，Windows 回退阻塞）；LinkAgg 池 accept 线程 POSIX 改用 500ms 超时循环；LinkAggPullTest 补断言 |
| 3.1.2-12/29-4b | 2026-12-29 | 新增 NETLEAF_ENABLE_TSAN/NETLEAF_ENABLE_ASAN 构建选项与 SanitizerSmokeTest（环境不支持 TSan 时 Skipped）；常规 ctest 21/21 |
| 3.1.2-12/29-4a | 2026-12-29 | Linux Web 引擎 HTTPS 上游 TLS 握手事件化（PR_PHASE_TLS_HS；握手完成移交线程中继，失败回 502）；TlsMigrationTest 20/20；glibc/musl ctest 21/21 |
| 3.1.2-12/29-3k | 2026-12-29 | TLS 客户端非阻塞握手接口（nlh_tls_conn_wrap_nb/handshake/alpn）并扩展 TLS 契约；HttpsWsTest 37→43；glibc/musl ctest 21/21 |
| 3.1.2-12/28-3j | 2026-12-28 | 统一 fd 等待接口（poll/WSAPoll 替代 select，消除 FD_SETSIZE 越界）；Linux 引擎管道化请求递归改迭代（修复 100 管道请求崩溃）并补充错误日志；glibc/musl ctest 21/21 |
| 3.1.2-12/27-3i | 2026-12-27 | POSIX 服务端入口忽略 SIGPIPE（HTTP/HTTP2/WS/LinkAgg/IPC），防对端断开写回杀进程；新增 SIGPIPE 忽略断言 |
| 3.1.2-12/27-3h | 2026-12-27 | LinkAgg 前端连接可选上限 NETLEAF_LINKAGG_MAX_CONNS（超限 503、不建线程/不入池）；LinkAggPullTest 新增上限用例 |
| 3.1.2-12/27-3g | 2026-12-27 | Web 引擎 TLS/H2C 隧道线程可选并发上限（NETLEAF_ENGINE_TLS_THREADS，超限 503，CAS 预留）；TlsMigrationTest 断言 13→20 |
| 3.1.2-12/27-3f | 2026-12-27 | WebSocket 升级握手支持分片请求（三平台循环拼接到 \r\n\r\n）；修复 TLS2 构建 WSS 升级失败；HttpsWsTest WSS 升级分两段写入验证 |
| 3.1.2-12/27-3e | 2026-12-27 | MQTT 服务端 TLS 数据收发非阻塞化（握手后保持非阻塞、flush_out TLS 续发、同步注入 API 切回阻塞）；TLS2 本地补桩构建新增 MQTT over TLS 回环用例（断言 151→164） |
| 3.1.2-12/27-3d | 2026-12-27 | HTTPS 客户端非阻塞 TLS 收发等待：单次读写超时与请求总时限对 TLS 生效，发送阶段计入总时限；HttpsWsTest 新增慢响应用例（断言 33→36） |
| 3.1.2-12/27-3c | 2026-12-27 | HTTP 客户端请求总时限（默认 60s，环境变量可覆盖）+ 截断响应/读超时返回负值；HttpEventTest 断言 51→55 |
| 3.1.2-12/27-3b | 2026-12-27 | HTTP 客户端读写超时（默认 30s，环境变量可覆盖）+ 空响应返回负值；HttpEventTest 断言 47→51 |
| 3.1.2-12/27-3a | 2026-12-27 | 版本号序列切换至 3a（无功能改动） |
| 3.1.2-12/27-2k | 2026-12-27 | 通用 nl_log 输出与配置无锁化：stderr 直写 fd（去 stdio 锁）、级别/调试开关原子、回调 seqlock 快照；LogSystemTest 新增并发切换用例 |
| 3.1.2-12/27-2j | 2026-12-27 | 公共 HTTP 事件 include 完成跨平台宏化；Windows 服务端接入同一事件实现（NETLEAF_HTTP_EVENT=1 启用，默认线程路径）；Linux/macOS 行为不变，Windows/macOS 仅语法检查 |
| 3.1.2-12/27-2i | 2026-12-27 | HTTP 服务端事件实现提取为公共 include（netleaf_http_event_common.inc.c）；macOS 复用同一实现并可经 NETLEAF_HTTP_EVENT=1 启用明文事件路径（默认线程路径不变，未实机）；Windows 待适配 |
| 3.1.2-12/27-2h | 2026-12-27 | 裸 socket 客户端封装 nl_client_connect 限时非阻塞连接（getaddrinfo 域名解析、poll/select+SO_ERROR、恢复阻塞标志）；AllModulesTest 新增客户端用例（9 项断言） |
| 3.1.2-12/27-2g | 2026-12-27 | HTTP 客户端 wrapper 限时非阻塞连接（AF_UNSPEC 域名/IPv6、多候选回退、select+SO_ERROR；三平台平台宏适配）；HttpEventTest 断言 37→47 |
| 3.1.2-12/27-2f | 2026-12-27 | MQTT 服务端周期落盘后台化：事件循环只置请求标志，后台落盘线程 trylock 取 API 锁写文件，stop 先停线程再 compact；MqttServerLoopbackTest 断言 145→151 |
| 3.1.2-12/27-2e | 2026-12-27 | MQTT 客户端 wrapper 去阻塞：限时非阻塞连接（getaddrinfo 域名/IPv6、多候选回退、select+SO_ERROR），非阻塞发送 EAGAIN 保留余量、接收 EAGAIN 跨平台判定；MqttServerLoopbackTest 断言 133→145 |
| 3.1.2-12/27-2d | 2026-12-27 | Web 引擎迁移队列无锁化（Linux/macOS，nl_mpmc_ring 批次环替代自旋锁链表）与懒加载状态表无锁化（三平台原子读写）；glibc/musl ctest 19/19，WebEngineTest 154、TlsMigrationTest 13 项通过 |
| 3.1.2-12/27-2c | 2026-12-27 | MQTT 服务端 TLS 握手非阻塞化（WANT_READ/WANT_WRITE 挂起、事件循环推进、超时语义修正、handle_connection 同步兼容）；修正旧常量名 nl_tls2_OK；TLS 分支 Linux/Windows 语法检查通过（本机无法构建 tls2） |
| 3.1.2-12/27-2b | 2026-12-27 | MQTT 服务端事件循环去阻塞：poll/select 等待移出全局锁（外部 publish/stop 不被阻塞），裸 TCP 客户端非阻塞 + 每连接写队列（4MB 上限 + POLLOUT 续发，慢客户端不阻塞事件循环）；新增并发/慢客户端用例（断言 133）；glibc/musl ctest 19/19 |
| 3.1.2-12/26-2a | 2026-12-26 | 公共层限时建连（非阻塞 connect + poll）与 H2 桥接限时；macOS 引擎域名异步解析和非阻塞建连；Windows IOCP 引擎 DNS 解析线程 + ConnectEx CONNECT；修复多候选快速失败与解析直连时上游 fd 注册；`WebEngineTest` 154 项断言 |
| 3.1.2-12/26-1f | 2026-12-26 | Linux 引擎域名异步解析：数字地址 `inet_pton` 快路径 + 每引擎解析线程（解析与非阻塞 connect 移出事件循环，结果经 wake_pipe 回投）；RESOLVING 阶段挂起槽位、5s 预算超时回 502、过期结果丢弃；`WebEngineTest` 154 项断言 |
| 3.1.2-12/25-1e | 2026-12-25 | Linux 引擎上游连接非阻塞化：`O_NONBLOCK` 发起 connect、CONNECTING 阶段挂 EPOLLOUT 并以 SO_ERROR 收口，覆盖反代 / HTTPS 隧道 / CONNECT；5s 建连超时与拒绝连接回 502；`WebEngineTest` 138 项断言 |
| 3.1.2-12/25-1d | 2026-12-25 | 通用日志文件 sink 改为 O_APPEND 裸 fd 无锁直写、轮转持锁串行且轮转窗口不丢行；访问日志异步通道改为 `nl_mpmc_ring` 无锁双环（槽池一次性分配、入队零锁零 malloc） |
| 3.1.2-12/23-1c | 2026-12-23 | HTTPS/WSS 职责修正：https 库只做 tls2/3 与 core HTTP/WS 的传输适配；core HTTP 服务端恢复 `nl_http_server_enable_tls`、`nlh_tls_server_*` 变薄封装、core WS 的 WSS 经 https 契约桥接；移除 https 重复协议会话与 WS 帧实现；`test_https_ws` 34 项断言 |
| 3.1.0 | 2026-11-22 | `nlh_*` HTTP 协议修复（100-continue、431 头超限、413 总上限、头扫描漏末行）；`nlh_resp_file` 缺文件回 404；明文 HTTP 客户端（`cfg=NULL`）与 `nlh_resp_body_offset` 响应切割；`nlh_server_enable_tls` deprecated 防误用 |
| 3.0.1 | 2026-11-08 | LinkAgg 反向数据池（宿主主动拉取、超时重试、健康标记）；TLS2/TLS3 非阻塞异步模式；三平台共享核心 netleaf_linkagg_core.c；Windows 命名管道字节模式；修复 TLS 握手 INVALID_STATE；HTTP/2/HTTPS 大响应截断与流泄漏 OOM 修复、安卓后端独立化（2026-11-13）；跨协议反代 5 项缺陷修复、HPACK 容量更新解码、Linux/macOS worker 池改为 `nl_server_start_workers()` 显式启用（2026-11-15）；统一日志系统（毫秒时间戳/线程ID/颜色/文件轮转）、QUIC/H3 停止支持（2026-11-21） |
| 3.0.0 | 2026-10-31 | Web 引擎全异步重构（sendfile 零拷贝、多实例、测试体系）；HTTP/2 补完；HTTPS/2；Windows 全 IOCP 化 + UDP 16 槽接收环；QUIC 拆出独立扩展 |
| 2.4.2 | 2026-09-30 | HTTPS/TLS 重构（`netleaf_https` 独立、tls2/tls3 拆分）；MQTT 默认开启；`nl_util` 公共工具层；H2/QUIC 帧补全；Android 构建支持 |
| 2.4.1 | 2026-09-24 | Lang 错误码接入多语言、动态/外部变量；清理编译告警；全平台交叉编译 |
| 2.4.0 | 2026-09-19 | MQTT v5.0 完整协议、TLS/SSL 集成（mbedTLS）、NL扩展系统 API 增强 |
| 2.2.2 | 2026-09-09 | 扩展库系统、文件热加载、HTTP 重定向、运行时路由管理 |
| 2.2.1 | 2026-09-01 | IPC 通讯、同端口链路聚合、多语言错误消息 |
| 2.2.0 | 2026-08-25 | macOS 平台支持；Auto-complete / Auto-route / ErrorPage 模块 |
| 2.1.0 | 2026-08-20 | 路由修正、动态编码、懒加载 |
| 2.0.0 | 2026-08-15 | 重构为模块化架构 |

## 许可证

BSD 3-Clause License - 详见 [LICENSE](LICENSE) 文件

## 开源项目来源

| 项目 | 用途 | 许可证 | 仓库链接 |
| --- | --- | --- | --- |
| **mbedTLS** | TLS/SSL 加密库 | Apache 2.0 / GPL v2.0 | [Mbed-TLS/mbedTLS](https://github.com/Mbed-TLS/mbedTLS) |
| **MQTT Specification** | MQTT v5.0 协议规范 | EPL-2.0 / EDL 1.0 | [mqtt.org](https://mqtt.org/) |
| **Paho MQTT C** | MQTT C 客户端参考实现 | EPL-2.0 / EDL 1.0 | [eclipse/paho.mqtt.c](https://github.com/eclipse/paho.mqtt.c) |

### mbedTLS 集成说明

本项目内置 mbedTLS 源码：`third-party/mbedtls/`（2.28.10 LTS，供 `netleaf_tls2`）与 `third-party/mbedtls3/`（3.6.x，供 `netleaf_tls3`）。

> ⚠️ **安全提示（不推荐 TLS 1.0 / 1.1）**
> TLS 1.0 与 TLS 1.1 已被 [RFC 8996](https://www.rfc-editor.org/rfc/rfc8996) 正式废弃，存在已知弱点，**不建议在新项目或生产环境中使用**。
> 请把 `nl_tls2_config_t` 的 `min_proto` 设为 `NL_TLS2_PROTO_TLS1_2`（或更高）。

详细 API 见 `include/netleaf_tls2.h` / `include/netleaf_tls3.h` 与 [wiki/TLS.md](wiki/TLS.md)。

欢迎提交 Issue 和 Pull Request！

***
