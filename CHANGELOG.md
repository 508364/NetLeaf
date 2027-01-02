# NetLeaf 版本历史

## v3.1.2-01/01-11d（2027-01-02）

### macOS Web 引擎：域名解析不再回退到事件线程同步 DNS

- macOS kqueue 引擎的 `pr_mac_dial` 在解析线程不可用时不再调用同步 `pr_nb_connect`（内部 `getaddrinfo` 会阻塞该引擎全部连接），改为记录告警并按失败路径快速回 502；`pr_dns_start` 契约注释同步更新。
- 与 Linux 同口径支持 `NETLEAF_WEB_DISABLE_DNS_THREAD=1` 显式禁用解析线程；线程/互斥初始化失败告警改为「域名请求将回 502」。
- 验证方式升级：用本机 libkqueue 兼容层编译并**运行** macOS 引擎（此前仅做 clang 条件语法检查）。单请求场景下禁用解析线程时域名请求 0.5 ms 回 502、启用时 7.6 ms 回 502，均满足 <1.5s。多连接场景暴露的数秒 accept 延迟已用改动前的 HEAD 库对照复现，确认为兼容层 close 后残留注册的既有问题，非本轮引入。
- Linux glibc 42/42（137.04 秒），musl 42/42（136.38 秒）；clang macOS 条件语法检查通过；仍无原生 macOS 运行数据。

## v3.1.2-01/01-11c（2027-01-02）

### Linux Web 引擎：域名解析不再回退到事件线程同步 DNS

- 解析线程创建失败或不可用时，域名上游反代与域名 CONNECT 不再在事件循环线程内调用同步 `getaddrinfo`（DNS 卡顿会阻塞该引擎全部连接），改为记录告警并快速回 502：反代走 `pr_proxy_fail`、CONNECT 走 `pr_error_close_async` 异步输出。
- 新增 `NETLEAF_WEB_DISABLE_DNS_THREAD=1` 显式禁用解析线程（用于验证与受限环境），禁用时输出 INFO 说明；线程/互斥初始化失败的告警文案同步改为「域名请求将回 502」。
- `WebEngineTest` 新增用例 s2：禁用解析线程后域名上游与域名 CONNECT 均在 1.5 秒内回 502，且同引擎本地路由仍 200 且不被阻塞。glibc 42/42（137.12 秒），musl 42/42（138.52 秒）。macOS 同类回退留待其平台阶段处理。

## v3.1.2-01/01-11b（2027-01-01）

### Linux Web 反代/TLS 握手失败 502 异步输出

- 事件线程中的 `pr_proxy_fail`（发送 502 路径）与 `pr_tls_hs_fail_linux`（握手失败发送 502）改用 `pr_error_close_async`，与其他解析错误共享异步入队、仅等待 `EPOLLOUT`、发完优雅关闭的路径。
- `pr_error_close_async` 等待写事件时若客户端 fd 已从 epoll 摘除（TLS 非阻塞握手阶段），先 `MOD` 失败后回退 `ADD`，避免 502 响应无人续发。
- `ProxyFirstWriteTest` 新增反代失败 502 故障注入（kind=128，总掩码 255）与拒绝连接路由用例。glibc 42/42（135.10 秒），musl 42/42（136.09 秒）。

## v3.1.2-01/01-11a（2027-01-01）

### Linux Web 解析错误响应异步输出与优雅关闭

- 公共层新增 `nl_filesrv_format_error` 生成与 `nl_filesrv_send_error` 一致的错误头 + HTML 正文，`nl_filesrv_send_error` 复用该格式化函数，避免两处格式漂移。
- Linux epoll 解析分派中的请求行过长/畸形、上传预检失败、CONNECT 权限/头不完整/建连失败、路由 404、头过长、非法 Content-Length 与 TRACE 缓冲失败错误响应改用 `pr_error_close_async`：写入 outbuf 进入新阶段 `PR_PHASE_ERROR_OUT`，仅等待客户端 `EPOLLOUT` 续发，发送完成后 `nl_filesrv_close_graceful` 优雅关闭并回收槽位；缓冲分配失败回退旧路径。
- `ProxyFirstWriteTest` 增加解析 400 故障注入（kind=64，掩码 127），断言错误响应头正文完整且全程非阻塞。glibc 42/42（134.24 秒），musl 42/42（134.18 秒）。

## v3.1.2-01/01-10k（2027-01-01）

### Linux Web 引擎：本地错误响应改走异步输出

- `pr_build_local_response` 的本地 `>=400` 错误响应、plan 构造失败回退 404 与文件打开失败 404 不再直接非阻塞 `send` 后立即关闭，改为 `pr_queue_local_error` 拷入 outbuf、`PR_PHASE_SERVE_OUT`/`EPOLLOUT` 异步续发；清除 KA 与请求 drain 标志，发完后由既有收口关闭连接，访问日志记录状态码。
- `ProxyFirstWriteTest` 新增缺失文件本地 404 故障注入（kind=32，掩码 63）：首批只写 3 字节并注入一次 `EAGAIN`，断言 404 响应头完整、连接正常关闭且全程非阻塞；`WebEngineTest` 新增注册后删除源文件触发本地 plan 404 的正常用例。glibc 42/42（135.78 秒），musl 42/42（135.89 秒）。

## v3.1.2-01/01-10j（2027-01-01）

### MQTT 客户端：TLS 握手总预算修正与非阻塞推进

- 修复 `nl_mqtt_tls_handshake_ex` 截止时刻只记录起始时刻、首次 `WANT_*` 即误判超时的问题：改为 `起始时刻 + timeout_ms`，使握手总预算真正生效。
- MQTT 客户端 TLS 握手期间保持非阻塞 socket，由 `handshake_ex` 在 `WANT_READ/WANT_WRITE` 时按剩余预算等待；可用 `NETLEAF_MQTT_CLIENT_TLS_TIMEOUT_MS` 覆盖 keep-alive 下限 30 秒的默认预算。
- `MqttServerLoopbackTest` 新增 18b 静默 TLS 监听用例：200ms 预算下断言返回 `-1`、耗时 >=150ms 且 <1.5s；在临时 TLS2 构建中 169/169 通过（既有 TLS 收发与 128KB 负载用例不回归）。
- 主树 glibc 42/42（135.14 秒），musl 42/42（133.74 秒）；临时 mbedTLS2 构建需禁用其缺失的 pkgconfig 安装规则（`-DDISABLE_PACKAGE_CONFIG_AND_INSTALL=ON`）。

## v3.1.2-01/01-10i（2027-01-01）

### macOS Web 引擎：裸 TCP 代理包装头异步发送

- macOS kqueue 引擎的 `tcp://` 上游响应包装头不再临时切阻塞 socket：先非阻塞直发 200 包装头，遇到 `EAGAIN` 时剩余字节保存在 `pr_up_buf`/`pr_remain`，进入新阶段 `PRM_PHASE_TCP_REPLY`；等待期间移除客户端与上游 `EVFILT_READ`、仅关注客户端 `EVFILT_WRITE` 防水平触发忙循环。
- 包装头发完后恢复双端读关注、设置 `PR_ST_TCP_HDR` 并回到正常代理泵；等待阶段跳过 HTTP 空闲扫描，写错误/事件错误关闭两端回收槽位，访问日志记录 200。
- 为 macOS 原生 kqueue 慢客户端续发场景补充了实现但本机仍无法运行验证。Linux glibc 42/42（136.14 秒），musl 42/42（136.57 秒）；clang macOS 桩头条件语法检查通过。

## v3.1.2-01/01-10h（2027-01-01）

### macOS Web 引擎：WebSocket 101 握手改为异步发送

- macOS kqueue 引擎的 WS 升级不再临时切阻塞 socket：101 先非阻塞直发，遇到 `EAGAIN` 时把剩余字节放入 `pr_up_buf`、登记仅 `EVFILT_WRITE`（暂停 `EVFILT_READ` 防忙循环）并进入新阶段 `PRM_PHASE_WS_UPGRADE`；发送完成后删除写关注、恢复读关注并切换 `PR_ST_WS` 处理同包残留帧。
- 升级等待阶段跳过 HTTP 空闲扫描，写错误/事件错误统一关闭回收；本次未新增 macOS 原生运行测试。
- Linux glibc 42/42（135.16 秒），musl 42/42（136.21 秒）；clang macOS 桩头条件语法检查通过；macOS 原生运行仍待验证。

## v3.1.2-01/01-10g（2027-01-01）

### HTTP 客户端：TLS 握手保持非阻塞并按总时限推进

- `nl_http_client_connect` 不再在 TCP 建连后切回阻塞态；TLS 握手以 `set_nonblocking + handshake_ex` 按 `WANT_READ/WANT_WRITE` 方向等待，全部步骤共用同一总时限。默认 10 秒，可用 `NETLEAF_HTTP_CLIENT_HANDSHAKE_TIMEOUT_MS` 覆盖；超时/错误回收 TLS 上下文与 socket。明文与 TLS 后续收发继续沿用现有非阻塞限时循环。
- `HttpsWsTest` 新增静默 TLS 监听用例：设置 200ms 握手总时限，连接只监听不返回握手数据的端口，断言返回 NULL 且耗时 <1.5 秒（旧实现会等待约 10 秒）。glibc 42/42（134.49 秒），musl 42/42（134.76 秒）。

## v3.1.2-01/01-10f（2027-01-01）

### 日志访问通道：空闲等待退避与可靠唤醒

- 访问日志后台线程不再固定每 5ms 超时唤醒：活跃突发仍用 5ms 安全超时，静默 50ms 后拉长到 200ms 空闲等待，降低空闲唤醒频率。
- 入队节流后的条件变量通知改为在 `g_acc_cs` 内与等待侧互斥后发出，避免空闲长超时下发生丢失唤醒；生产热路径仍无锁，只有节流后的通知取锁（至多每毫秒一次）。
- `LogSystemTest` 新增访问日志空闲唤醒用例：静默 60ms 后入队，验证后台线程在 150ms 内落盘标记。glibc 42/42（133.57 秒），musl 42/42（133.63 秒）；MinGW 日志目标文件编译通过。

## v3.1.2-01/01-10e（2027-01-01）

### Linux Web 引擎：裸 TCP 代理包装头异步发送

- Linux epoll 引擎的 `tcp://` 上游响应包装头不再临时切阻塞 socket 发送，改为 `PR_PHASE_TCP_REPLY` 异步输出：先暂停上游读关注，包装头立即发送或经 `EPOLLOUT` 续发，完成后恢复客户端/上游读关注并进入正常代理 pump；访问日志记录 200。
- 同时限制 WS 101 与裸 TCP 包装头的等待关注为仅 `EPOLLOUT`，避免等待期间客户端 `EPOLLIN` 水平触发反复唤醒导致忙循环。
- `ProxyFirstWriteTest` 注入覆盖裸 TCP 包装头首次 3 字节短写与一次 `EAGAIN`（掩码 31），断言响应完整且全程保持非阻塞；`WebEngineTest` 新增普通裸 TCP 代理包装头与原始响应体用例。glibc 42/42（134.01 秒），musl 42/42（133.92 秒）。

## v3.1.2-01/01-10d（2027-01-01）

### 共享开关原子化收尾：优化开关、Web 自动清理与 IPC listening

- `nl_optimize_enable/disable/is_enabled` 的 POSIX 实现从 `volatile` 普通读写改为 `__atomic_store_n`/`__atomic_load_n`；Windows 实现统一使用原子访问替代 `InterlockedExchange` + 普通 volatile 读。
- Linux/macOS `nl_web_set_auto_cleanup` 与 Windows 一致改为原子交换注册 `atexit`，避免并发启用时重复注册。
- IPC `listening` 标志（内部结构、POSIX 公共 accept_timeout、Linux/macOS/Windows 平台创建/监听/连接路径）统一原子读写；移除 `nl_mpmc_ring.closed`、reactor `stopped`/`next_timer_id` 的误导性 `volatile`（这些字段已通过原子内建函数访问）。
- 新增 `GlobalFlagsAtomicTest`（8 线程并发切换优化与自动清理开关）并运行双树全量回归：glibc 42/42（132.39 秒），musl 42/42（133.47 秒）；MinGW 目标文件与 clang macOS 条件语法检查通过；未做原生平台运行验证。

## v3.1.2-01/01-10c（2027-01-01）

### Linux Web 引擎：WebSocket 101 握手异步发送

- Linux epoll 事件引擎的 WS 升级响应改用与本地响应相同的非阻塞输出状态机：构造 101 后立即 `pr_flush_local_out`，短写或 `EAGAIN` 时注册 `EPOLLOUT` 续发，不再临时切换阻塞 socket；发送完成后切到 `PR_PHASE_WS` 并处理同包残留帧。
- 新增 `PR_PHASE_WS_UPGRADE` 阶段；该阶段不读取下一 HTTP 请求，发送失败/对端关闭回收槽位，残留数据在 101 完整发出后再进入帧解析。
- `ProxyFirstWriteTest` 扩展故障注入覆盖 101：首次只写 3 字节、再注入一次 `EAGAIN`，断言握手完成、TLS/WS 帧 echo 正常且全程保持非阻塞。glibc 41/41（133.26 秒），musl 41/41（135.34 秒）。
- 同时按规范修正开发版后缀：9k 后进位为 10a（原 9l，Windows TLS 客户端探针）、10b（原 9m，MQTT 落盘线程事件等待）、当前 10c；CHANGELOG 与项目记录已加更正说明。

## v3.1.2-01/01-10b（2027-01-01）

### MQTT 服务端：周期落盘线程改为事件/条件变量唤醒

- 落盘线程不再每 20ms 空轮询 `save_requested`：POSIX 使用每服务端 `pthread_mutex_t`/`pthread_cond_t` 等待请求或停止信号，Windows 使用自动重置事件 `HANDLE`；`nl_mqtt_server_poll` 到间隔置请求后唤醒，`stop` 置停止并唤醒后 join。
- 后台线程仍以 `trylock` 获取 API 锁；拿不到锁时保留请求并 20ms 退避重试，不阻塞事件循环或回调内 stop。创建/销毁负责同步原语初始化与释放；同步原语不可用时 `save_thread_start` 返回失败并回退原有同步落盘路径。
- glibc 41/41（135.57 秒），musl 41/41（134.65 秒）；`MqttServerLoopbackTest`（含周期落盘、磁盘会话恢复）与 `MqttInitAtomicTest` 通过；MinGW 与 clang macOS 条件编译检查通过；未做原生平台运行验证。

## v3.1.2-01/01-10a（2027-01-01）

### Windows IOCP TLS 中继：客户端独立读探针

- TLS 中继客户端与上游使用各自独立的 `pr_iocp_tls_ctx`/`pr_iocp_tls_cli_ctx`、在途标记与 1 字节探针缓冲，可同时在途；探针完成按 socket 方向清除对应标记并推进中继，EOF/错误直接回收槽位。
- 中继泵在客户端探针在途时跳过对同一 socket 的 `recv`，等待完成回调再消费客户端数据；槽位回收、中继启动和 TLS 握手启动时重置客户端探针状态。客户端空闲输入在等待上游响应时不再依赖 500ms 扫描。
- `WinTlsPumpTest` 新增客户端探针在途时不并发读取的断言。glibc 41/41（131.97 秒），musl 41/41（134.27 秒）；MinGW `netleaf_windows.c` 编译通过；未做 Windows 原生 IOCP 运行验证。

## v3.1.2-01/01-9k（2027-01-01）

### 模块初始化串行化与 Windows Web 注册表锁一次初始化

- `nl_modules_init`/`nl_modules_shutdown` 改用静态互斥量串行（POSIX `pthread_mutex_t`、Windows `SRWLOCK_INIT`），`g_modules_initialized` 以原子状态发布；多线程并发首次调用只执行一次核心注册和扩展自动加载，关闭后可再次初始化。新增 `ModuleInitAtomicTest` 用 8 个线程并发调用并验证重新初始化。
- Windows 老版 Web 引擎的进程级 `g_web_servers_mutex` 改用 `INIT_ONCE` 一次性初始化，移除 `nl_web_destroy`/自动清理中的 `DeleteCriticalSection`（全局锁不随单实例销毁）；`nl_web_set_auto_cleanup` 开关改为原子交换，避免重复注册 `atexit`。
- glibc 41/41（133.73 秒），musl 41/41（133.86 秒）；MinGW `netleaf_module.c`、`netleaf_windows.c` 与测试目标编译通过，clang macOS 条件语法检查通过；未做原生 Windows 运行验证。

## v3.1.2-01/01-9j（2027-01-01）

### LinkAgg 池事件：新请求入池即时唤醒等待的宿主

- 请求入池（`nl_lagg_pool_push`）以及新增 IPC 后端后，通过 `nl_reactor_post` 投递 `nl_lagg_pe_tick` 唤醒池事件 owner，挂在 `PE_WAIT_ITEM` 的宿主 FETCH 立即取到 ITEM，不再等待 100ms 周期 tick；周期 tick 与 FETCH 超时兜底保留。
- 池唤醒沿用 `pool_wake_pending` 原子去重，入口受 `server->mutex` 与 `running` 保护；池事件线程 reactor 创建失败或等待硬错误回退线程模式时清除 `pool_event_mode` 并重置去重标记，stop 后不再投递。
- `LinkAggPoolEventTest` 新增 c2：8 次请求到达后宿主取到 ITEM 的总耗时从旧实现的 547ms 降到 6ms（阈值 <200ms）。glibc 40/40（133.82 秒），musl 40/40（134.62 秒）；MinGW 与 clang macOS 条件语法检查通过。

## v3.1.2-01/01-9i（2027-01-01）

### LinkAgg 前端：宿主响应即时唤醒事件循环

- 宿主调用 `nl_lagg_request_respond`（以及 `nl_lagg_request_free` 标记放弃）后，在事件前端模式下通过 `nl_reactor_post` 投递一次 tick 任务，由 `fe_wake_pending` 原子去重，前端 owner 立即检查并回送响应，不再等待 100ms 周期 tick；超时、重试和 tick 兜底保留。
- 唤醒入口在 `server->mutex` 和 `running` 保护下检查 `fe_reactor`，stop 停止 reactor 后不会接受新投递；reactor 创建失败或等待硬错误回退线程模式时清除 `fe_event_mode`。
- `LinkAggPoolEventTest` 新增 b3：8 次宿主响应到前端回送实测总耗时从旧实现的 616ms 降到 4ms（阈值 <200ms）。glibc 40/40（133.72 秒），musl 40/40（134.46 秒）；MinGW 与 clang macOS 条件语法检查通过。

## v3.1.2-01/01-9h（2027-01-01）

### 日志系统：去除自旋等待并修复轮转窗口漏写

- 文件 sink 的轮转/开关改用条件变量等待在途写者归零，写者遇到 `g_rotating` 窗口时等待唤醒而非 `yield` 重试；回调配置写入串行化改用平台互斥量（POSIX `pthread_mutex_t`、Windows `SRWLOCK_INIT`）。
- 修复轮转期间日志被直接跳过的问题：单行日志和访问日志批次原先只在 `g_fd >= 0` 时进入 sink，轮转窗口 `g_fd == -1` 时会漏写；现在处于 `g_rotating` 窗口也进入 sink 等待新 fd。新增并发切换文件 sink 与四线程并发轮转计数回归（`LogSystemTest`），验证全部日志行保留。
- glibc 40/40（133.65 秒），musl 40/40（133.45 秒）；MinGW 目标文件编译与 clang macOS 条件语法检查通过，未做原生平台运行。

## v3.1.2-01/01-9g（2027-01-01）

### MQTT 模块初始化：互斥串行化、注册后发布与独立模块类型

- 客户端和服务端的模块初始化改为静态互斥量串行化（POSIX `pthread_mutex_t`、Windows `SRWLOCK_INIT`），并发等待不再使用原子自旋。注册成功后才以 release 发布可用状态；注册失败回到未初始化，后续调用可重试，避免调用方看到半初始化模块。
- 两个模块原先都声明为 `NL_MODULE_CUSTOM`，而 `nl_module_register` 按类型去重，导致 `mqtt_server` 注册时直接返回成功却未进入注册表。新增 `NL_MODULE_MQTT_SERVER = 11`，客户端使用 `NL_MODULE_MQTT`，服务端使用独立类型，两者都能按类型和名称查询。
- 新增 `MqttInitAtomicTest`：12 个线程同时调用两个模块的初始化各 64 次，检查返回值、可用状态、模块注册表以及 `NL_MODULE_CUSTOM` 未被占用。glibc 40/40（134.56 秒），musl 40/40（133.96 秒）；MinGW 客户端、服务端和测试目标交叉编译通过。

## v3.1.2-01/01-9f（2027-01-01）

### TLS / WSS 契约缓存：原子发布探测结果

- TLS 上游契约和 WSS 会话后端沿用一次性探测锁，加载成功或失败后用 release/acquire 原子状态发布。成功和失败的热路径不再争用探测锁；失败时仍返回空表，不把表更新成已满足。
- 契约表及缺失项说明只在探测锁下写入，发布后只读；WSS 的缺失告警改为原子通知且只触发一次。探测锁统一使用原子交换/存储，去掉 `volatile` 共享变量。
- Linux 新增 `TlsContractCacheTest` 和 `TlsContractFailureTest`，通过测试程序内的扩展符号替身覆盖并发成功、失败探测及告警去重。
- glibc 和 musl 全量各 39/39；MinGW 公共层目标文件编译通过。

## v3.1.2-01/01-9e（2027-01-01）

### 日志回调配置：原子发布函数与上下文

- 使用两个配置槽和 64 位发布序号。函数及上下文均通过原子操作访问，配置写入期间读者可继续使用上一版，回调本身仍同步调用。
- 修复 MinGW 忽略日志来源线程局部属性的问题；访问日志后台停止标志初始化统一使用原子写。
- `LogSystemTest` 增加双写者、四日志线程的上下文配对和回调内替换测试。Web 引擎超时回归统一使用剩余预算等待，失败时记录状态、字节数、错误码和耗时。
- glibc、musl 全量各 37/37；MinGW 严格编译和 clang macOS 条件语法检查通过。

## v3.1.2-01/01-9d（2027-01-01）

### SysInfo：跨线程清缓存不再改写调用方持有的字符串

- 统一 Linux、macOS、Windows 的缓存发布。清理仅原子递增代号，首次采集和刷新由平台锁串行化。同一线程命中当前快照时不加锁，不重复采集。
- 字符串借自调用线程，有效期至该线程刷新快照或退出。需要跨线程传递或长期保存时请先复制。内存单位的读写改为原子操作。
- `LazyAtomicTest` 新增持有字符串期间跨线程停止 SYSINFO、七线程竞争读取与清理、失效后重新加载等验证。未识别的 CPU 型号统一返回 `unknown`。
- Linux glibc 和 musl 全量各 37/37。MinGW 目标文件编译及 clang macOS 声明桩语法检查通过，未做原生平台验证。

## v3.1.2-01/01-9c（2027-01-01）

### Lazy：合并三平台实现，原子发布模块状态

- 删除三份重复的状态表实现，使用静态初始化的公共状态字，不再需要 Windows 首次初始化临界区。已加载、已停止和总开关在同一原子字中更新；组合掩码一次发布，不再暴露仅用于修改位图的中间状态。
- 保留已有导出符号，补全 `nl_lazy_stop_module` 的头文件声明。配置读写不再依赖模块状态锁。系统信息缓存内容仍由平台实现管理。
- 新增 `LazyAtomicTest`，覆盖七线程并发加载、停止和启用配置、组合掩码、全局禁用与清理、线程数边界。
- glibc 和 musl 全量各 37/37；同配置核心库分别减少 280 和 184 字节。MinGW 严格目标文件编译与 clang Apple 条件语法检查通过。

## v3.1.2-01/01-9b（2027-01-01）

### Windows IOCP：持续有完成包时仍执行定时维护

- 每次取完成包前检查维护时钟，避免只有 `WAIT_TIMEOUT` 才检查连接超时、TLS 输入、连接池和暂停接入的恢复。不同消费者共用各周期的原子时间戳，错过多个周期也只执行一次。
- 待写重试、连接池维护、连接扫描分别按 20、200、500ms 节流。无完成上下文的等待硬错误按连续故障记录并退避；携带上下文的失败完成仍正常分派。
- 新增 `IocpScheduleTest`，四个线程共用虚拟时钟，检查持续取包、并发争用、长时间停顿和时间戳跨越 32 位边界。
- glibc、musl 全量各 36/36；MinGW 平台目标文件编译通过。尚未做 Windows 原生 IOCP 负载验证。

## v3.1.2-01/01-9a（2027-01-01）

### Windows Web 引擎：TLS HTTP/1.1 中继按实际发送量续写

- 移除事件中继中对同一缓冲混用 `send` 与重叠 `WSASend` 的路径。短写时只推进实际发送字节，写满后保留余量，客户端恢复写入前不覆盖缓冲。普通代理写完成通知不再推进 TLS 中继。
- TLS 写等待保留原指针和偏移，复用引擎短周期重试。每次最多从上游取四块数据，减少单连接占用引擎锁的时间。移除共享同一在途标记的客户端读探针；上游仍使用读探针，客户端空闲读依赖扫描。
- 新增 `WinTlsPumpTest`，用脚本化 I/O 驱动实际中继函数，验证上下行短写、连续背压、无进展计时和错误退出。未改变事件模式默认值。
- Linux glibc 和 musl 全量各 35/35，MinGW 平台目标文件编译通过；未验证原生 Windows IOCP 运行。

## v3.1.2-01/01-8k（2027-01-01）

### Reactor：隔离同一批次中的旧事件

- Linux epoll 与 macOS kqueue 在注册或修改关注时携带代号。回调中删除并重新注册同一描述符，或从读切换到写时，已返回的旧通知不会交给新回调。
- kqueue 分别摘除读写过滤器，避免因读过滤器不存在而漏删写关注。注册时消除 `EV_SET` 参数内的自增副作用。
- `ReactorRingTest` 新增双连接同时可读、回调内重注册与切换读写方向的跨轮断言。
- glibc、musl 全量各 34/34；Linux 上的 kqueue 和 WSAPoll 兼容运行各 50/50。

## v3.1.2-12/31-8j（2026-12-31）

### Windows Reactor：修复 WSAPoll 首次注册与回调内槽位复用

- 唤醒 socket 固定在第 0 槽，后端独立维护已用范围和空洞数，修复首个业务 socket 无法注册、删除中间槽后尾部连接丢失的问题。
- 回调内删除或复用槽位时清除旧就绪位；新一轮等待前才压缩。无空洞时直接追加，扩容检查大小溢出。
- 新增 `WsaPollBackendTest`，在 Linux 测试目标内以 POSIX poll 适配 Winsock 调用，直接验证 Windows 后端的 270 个注册项、回调内删改、扩容和尾槽保留。
- glibc、musl 全量各 34/34；Windows 后端兼容运行 43/43，MinGW 严格交叉链接通过，未进行 Windows 原生运行验证。

## v3.1.2-12/31-8i（2026-12-31）

### Reactor：限制单轮投递量，合并唤醒并修复停止竞态

- `run_once` 等待前后共处理最多 1024 个队列项；回调持续自投递也会让出执行权给 I/O 与到期定时器。已执行普通任务或仍有积压时只做零超时事件检查。
- 同批投递合并后端通知。清除唤醒后复查停止标志与队列，避免吞掉停止通知。停止后拒绝新定时器；在发布定时器前保存 ID，避免调用方读取已释放的对象。
- 检查 POSIX 与 Windows 唤醒端的非阻塞配置。`ReactorRingTest` 增加有限自投递链、并发投递与消费、回调内停止和停止后注册验证。
- glibc 和 musl 全量各 33/33；Linux libkqueue 兼容测试 43/43，Windows MinGW 语法检查通过。

## v3.1.2-12/31-8h（2026-12-31）

### POSIX IPC：竞争接入与限时读写

- Linux Unix socket 与 macOS TCP IPC 统一非阻塞接入和限时收发。先尝试操作，就绪后重试，其他线程先取走连接或数据时只等剩余预算。普通 accept 仍等待连接，普通 recv 遇 EOF 将长度清零。
- 零超时 connect 不再调用阻塞版本；Linux Unix socket 队列已满时不将 EAGAIN 当作已在建连。macOS 拒绝无法解析为数字 IPv4 的地址。
- 新增 `IpcDeadlineTest`，覆盖零超时探测、双消费者竞争、阻塞接入、EOF 和写入超时。
- glibc、musl 全量各 33/33；macOS TCP 源码在 Linux 兼容环境通过同一专项测试。

## v3.1.2-12/31-8g（2026-12-31）

### LinkAgg 事件模式：等待错误回退与响应续发

- 前端和 POSIX 池事件循环遇到 `nl_reactor_run_once` 错误时不再无条件重复重试；记录组件、端口和返回码，收尾已有连接后回退到线程模式。定时器注册失败保持原有回退行为。
- 事件前端状态码响应优先做一次非阻塞发送，只有短写才挂 WRITE 关注；停止、超限和宿主 DROP 的 503 不再调用可能阻塞的限时发送。
- 非阻塞设置失败的监听、accept 和 IPC 宿主连接直接关闭并记入现有回退路径。Linux `LinkAggWaitFailureTest` 和池事件短写测试固化一次性 wait 失败及 503 `EAGAIN` 续发。
- glibc / musl 全量 CTest 各 32/32。
## v3.1.2-12/31-8f（2026-12-31）

### Linux Web 引擎：首包发送遇到背压时让出事件线程

- 明文反代请求首包、CONNECT 的 200 响应及同包隧道数据不再临时切回阻塞发送。写满时只关注待写方向的单次可写事件，保留偏移，全部写完再恢复读。复用已有槽位缓冲，不新增每连接分配。
- 首包构造失败立即回收连接。等待发送期间仅实际写入才刷新进度，CONNECT 已开始回送成功响应后不再追加 502。
- 新增 Linux `ProxyFirstWriteTest`，仅在测试进程内对三条路径依次注入短写和 `EAGAIN`，检查套接字保持非阻塞、同包隧道数据完整及后续回显。
- Linux glibc、musl 全量 CTest 各 31/31。

## v3.1.2-12/31-8e（2026-12-31）

### macOS Web 引擎：反代与 CONNECT 接入异步建连

- kqueue 主循环不再调用旧线程池的限时阻塞建连。数字 IP 直接发起非阻塞连接，域名优先交给解析线程，解析与等待连接共用超时检查；无法异步解析时仍有同步兜底。
- 反代请求首包、CONNECT 的 200 响应和同包隧道数据改为非阻塞发送。写满后等待单次可写事件，发送完才恢复读；已开始回送 CONNECT 成功响应时不再追加 502。
- `test_web_engine --proxy-connect` 固定单实例并在启动前注册反代路由。Linux libkqueue 兼容环境下 23/23 项通过；该验证不能替代 macOS 实机测试。
- Linux glibc、musl 全量 CTest 各 30/30。

## v3.1.2-12/31-8d（2026-12-31）

### Web 同端口严格双栈监听

- 新增 `NL_WEB_LISTEN_ALL` 和 `NETLEAF_LISTEN_MODE=all`，使用 `::` 通配监听并确认 `IPV6_V6ONLY=0`。双栈不可用时启动失败，不自动降级到 IPv4。原 `DUAL` 保持兼容回退，未配置仍为 `127.0.0.1`。
- `WebBindTest` 增加 API 和环境变量同端口双栈 HTTP、具体 IP/MAC 冲突、IPv6 端口被占时严格拒绝与兼容回退的对照测试。
- glibc / musl 全量均 30/30；新增 `NL_WEB_LISTEN_ALL` 的真实回环双栈、严格失败和 `DUAL` 兼容回退测试通过。

## v3.1.2-12/31-8c（2026-12-31）

### Web 服务端监听地址与 MAC 选卡

- **默认行为变化**：没有配置 API 或监听环境变量时，仅监听 `127.0.0.1`。需要局域网访问的应用应显式指定本机网卡地址或通配地址。其他服务端与反代出站连接不变。
- 新增 `nl_web_set_bind_address`（数字 IPv4/IPv6）与 `nl_web_set_bind_mac`（按 MAC 选择启用网卡上的本地地址）。同时指定时验证地址归属；无匹配、模式冲突均拒绝启动，不回退到通配地址。自动扩容复用启动时地址。
- 保留显式 `nl_web_set_listen_mode` 和环境变量的地址族通配语义。新增 `WebBindTest` 与 Linux `WebBindMacTest`，覆盖实际回环 HTTP、模拟网卡、错误与运行中配置保护。
- glibc / musl 全量均 30/30，MinGW 和 macOS 声明桩语法检查通过，未实测物理网卡绑定。

## v3.1.2-12/31-8b（2026-12-31）

### POSIX 反代：限定上游地址与等待预算

- Linux/macOS 反代不再在解析或建连失败后额外尝试 `127.0.0.1`。需使用本地上游时请显式配置。保留配置主机解析得到的 IPv4/IPv6 候选。
- 限时建连复用 `nl_px_wait_fd`，中断后按剩余时间等待，下一候选也检查总截止时间。恢复阻塞模式或设置收发超时失败时关闭该候选。
- 合并 POSIX 非阻塞候选处理：没有后续候选时直接返回进行中状态，多候选快速失败探测共享 50ms 窗口。`WebEngineTest` 增加不同回环地址同端口的隔离回归。

## v3.1.2-12/31-8a（2026-12-31）

### Web 引擎空闲停止与缩容唤醒（Linux / macOS）

- `nl_web_stop` 在伸缩线程退出后统一唤醒运行实例，再逐个 join；缩容时单独唤醒退役实例。保留日常 1s 空闲等待，不增加周期轮询。
- 共用非阻塞唤醒管道初始化和 DNS 退出清理。macOS 补齐解析线程停止、队列及阶段数组回收，统一 kqueue 监听哨兵。Linux 修复启动参数分配失败时先 join 后清运行标志的顺序，并补齐请求分发返回值。
- `LifecycleStressTest` 使用单调时钟，覆盖自动、固定单实例和双实例的空闲停止，单次上限 700ms。该上限仅用于回归测试，不是对在途 DNS 或业务回调的保证。
- Linux glibc、musl 全量各 28/28。手机 musl 空闲停止实测（自动/单/双实例）82.29 / 1.92 / 2.37 ms；macOS 仅做 clang 声明桩语法检查。

## v3.1.2-12/31-7k（2026-12-31）

### Web 引擎自动扩容：修复突发长连接在冷却期内占满初始槽位后停滞

- Linux/macOS 监督线程每次采样都检查运行实例是否仍满槽，不再仅依赖会被清零的过载计数；扩容后优先从满槽实例迁出符合条件的连接。保留 500ms 扩容冷却和原有空闲缩容规则。
- 初始实例和新增实例都按伸缩上限分配槽容量，保留每实例 64～4096 的边界。显式初始化迁移目标为 -1，避免未收到迁移指令时误指向实例 0。
- 新增 `AutoCapacityTest`：保持已有连接打开，验证突发 96 个请求无需额外建连即可完成。单核环境跳过。Linux musl 修复前 3.5s 仅完成 64 个，修复后 509ms 完成 96 个。
- glibc / musl 全量各 28/28；本机 musl 自动模式 128 并发两轮共 593822 次成功，计时窗口内未观察到错误；占用和 P99 同时上升。macOS 仅做声明桩语法检查。

## v3.1.2-12/31-7j（2026-12-31）

### h2c 下游桥：排队流复用工作线程

- 保持每会话最多 32 个并发回放任务。当前工作线程完成一条流后直接领取下一条排队流，队空或关闭时退出，省去排队流的重复建线程和会话引用交接。
- 取消的排队流跳过业务分发；处理完即释放请求头和正文。关闭标志改为原子访问，发送帧上限和窗口在同一把锁内读取。线程创建失败按实际平台错误码记录，并在释放引用前发送 RST_STREAM。
- 新增 POSIX `H2cQueueTest`：36 条流，取消 1 条，断言 32 个工作线程完成 35 次路由查询及对应响应。会话仍由独立读线程驱动。
- glibc 与 musl 全量 CTest 各 27/27；MinGW 与 clang 条件编译语法检查通过，未做 Windows/macOS 原生运行验证。

## v3.1.2-12/31-7i（2026-12-31）

### H2 事件中继：慢客户端续发与 Windows 启动修复

- 三平台共用响应发送游标，移除 64 KiB 分界和平台暂存副本。每次最多尝试发送 256 KiB，短写按实际字节数推进，写满后保留余量，完成后不会重发。还原响应后释放旧头部和正文缓冲。
- 仅实际 I/O 进展刷新活跃时间；区分上游失败与客户端写失败，后者不追加 502。等待窗口时收到完整提前响应即可结束，分片头块则等待 CONTINUATION。
- Windows 在槽数组分配成功后才初始化元素，移除过早的 OVERLAPPED 判空。H2 的非阻塞写重试不再依赖 IOCP 队列空闲。
- `TlsRelayEventTest` 增加 32 KiB、96 KiB 受限发送缓冲回归，严格校验 512 KiB 端到端响应长度。
- Linux glibc 与 musl 全量各 26/26。Windows 通过 MinGW 语法检查、macOS 通过 clang 声明桩检查，尚未完成这两个平台的原生运行验证。

## v3.1.2-12/31-7h（2026-12-31）

### LinkAgg 启动回退与请求生命周期

- 前端和 POSIX 数据池共用 reactor 启动检查。创建、监听注册、周期定时器或非阻塞设置失败时，记录组件、端口和失败步骤并回退线程模式。IPC 数据池未启动时单独提示仅能进程内拉取。
- 启动成功后才发布 reactor；停止时先唤醒并等待线程退出，再销毁。前端启动失败也会回收先启动的数据池。修复宿主线程自行退出时的节点访问竞争与句柄回收。
- 修复前端超时后访问已释放请求、DROP 或迟到响应的引用泄漏、写关注注册失败后继续读已关闭连接的问题。移除 HTTP 转发时未使用的参数分配，已移交的连接仍计入上限，超限返回完整 503 响应头。
- Linux 新增 `LinkAggFallbackTest` 注入周期定时器注册失败；池协议测试覆盖错误响应 ID、DEBUG 元数据及 503 后继续服务。默认开关不变。
- 验证：Linux glibc、musl 全量 CTest 各 26/26；MinGW 对 LinkAgg 核心语法检查通过，未运行 Windows 实机测试。

## v3.1.2-12/30-7g（2026-12-30）

### 错误日志补强（新增口径第一轮："适当添加日志和报错"）

- **背压触发可观测**（三平台 WARN，仅首次触发记、恢复不刷屏）：Linux/macOS 引擎 ring full（含 cap/overload 计数，连接留在内核 backlog 而非 RST）；Windows ring full accept paused。
- **accept 失败可见**（EMFILE 静默即死修复）：Linux/macOS 引擎与 legacy `accept4` 非 EAGAIN 错误记 ERROR（strerror+errno，"accept stalled for this pass"）；Windows `AcceptEx` 失败记 ERROR（gle+pending 槽位号，随后自动补投）；Windows `nl_server` 槽耗尽拒绝记 WARN。
- **不可达路径防御性诊断**：Linux 背压门后仍 alloc 失败（出现即状态机 bug，"report if seen"）。
- 准绳：只补 ERROR/WARN 级诊断缺口（用户可感知面：背压/accept 链断损/资源耗尽），不加热路径高频行、不用 printf（7f 收敛不回退）。
- 验证：WebEngineTest 160/160、TlsRelayEventTest 26/26、LinkAggPoolEventTest 35/35；MinGW/clang 0 错误；glibc/musl 全量 25 项（见验证记录）。
- 版本号：`3.1.2-12/30-7g`。

## v3.1.2-12/30-7f（2026-12-30）

### 性能/占用/体积专项（第一轮）

- **热路径 stdout 收敛**（三平台，Linux/macOS 各 24 处 `printf` → `nl_log`）：路由注册/移除/更新、HTML/Vue/JSON 文件路由、redirect、`set_redirect_type` 警告——注册路径不再每次打到 stdout（多一次 IO 且不可控），统一进日志系统（级别过滤、文件落盘、callback 皆生效）。保留项：`nl_print_modules`（公开调试 API）、Windows encoding 转码输出（语义即打印）。
- **体积/占用账本**（文档化决策依据）：`libnetleaf` 518KB（.text 261K / .rodata 19K / BSS 含 H2 huff 表 6K）；模块 SO 独立可选（vue/autoroute/autocomplete/errorpage/lang 等 ~72-79K each，不装即不占）；Linux 引擎 per-slot 常驻 ~269B（cap=ncpu×64≤4096 → 最坏 ~1MiB），hbuf 8K/hbuf_out 8K/up_buf 64K 均懒分配仅活跃连接产生；`-O2 + LTO` 已启用，无肥大符号（最大 `nl_web_proxy_engine` 12K 合理）。
- **专项结论**：体积与内存本已三层收敛（Release flags/模块拆分/懒分配），无需为进一步压体积砍准确性——新 goal 口径以账本透明 + 移除无效 IO 为第一轮交付。
- 验证：WebEngineTest 160/160、TlsRelayEventTest 26/26；glibc/musl 全量 25 项（见验证记录）；MinGW/clang 0 错误。
- 版本号：`3.1.2-12/30-7f`。

## v3.1.2-12/30-7e（2026-12-30）

### Web 引擎 h2 上游事件中继 Windows IOCP 同构（opt-in：NETLEAF_WEB_TLS_EVENT=1）

- `src/windows/netleaf_windows.c`：复用 7b 公共层 `nl_px_h2u_ev_*` 步进出（含 api 深拷贝），ALPN=h2 上游交换进 IOCP 引擎、零隧道线程（`PR_WIN_PHASE_TLS_H2RELAY`）：
  - `pr_tls_h2_start/step_win`：DONE 响应一次性入 `pr_up_pend`——慢客户端复用 `IOCP_EV_CLIENT_WRITE` 补发；余量未排空不推进（防覆写），发完即关（Connection: close）；
  - 上游 WANT_READ：`pr_tls_relay_probe_win` MSG_PEEK 探针（TLS_PROBE 完成分支新增 H2RELAY 判定）；WANT_WRITE：want=2 缩短 GQCS 等待 + 扫描专段 ~500ms 推进/60s 关闭；
  - 客户端 READ 完成分支对 H2RELAY 防御性关槽（交换期不挂客户端读）；
  - `pr_tls_h2ev` 数组五处收口（结构/init 判定/free_slot/退出清理/destroy）。
- 验证：MinGW `-fsyntax-only` **0 错误**（无 Windows 实机，运行时欠账与 5e/5h/7d 同口径）；glibc/musl 全量 `ctest` 各 25 项通过（Linux/macOS 不回归）。
- 版本号：`3.1.2-12/30-7e`。至此 h2 中继（Linux 7b / macOS 7c / Windows 7e）三平台事件化收官。

## v3.1.2-12/30-7d（2026-12-30）

### Web 引擎 TLS 中继事件化 Windows IOCP 同构（opt-in：NETLEAF_WEB_TLS_EVENT=1）

- `src/windows/netleaf_windows.c`：与 Linux/macOS（6i/6j）同口径——握手完成后 http/1.1 双向中继进 IOCP 引擎，不再移交隧道线程。Windows 无 reactor，事件感知复用 IOCP 原语：
  - **上游可读/EOF**：MSG_PEEK 读探针（复用 5e 握手 `IOCP_EV_TLS_PROBE` 完成分支；新增 `PR_WIN_PHASE_TLS_RELAY` 阶段分支，客户端/上游探针共享槽标志、`pctx->sock` 区分方向，两端各至多一个在途探针）；
  - **客户端补发**：慢客户端余量复用 `pr_up_pend + IOCP_EV_CLIENT_WRITE`（与普通代理路径同款 WSASend 完成分支）；
  - **客户端可读**：客户端侧 MSG_PEEK 探针完成重入 `pr_tls_relay_step_win` §4（与上游探针同款函数 `pr_tls_relay_probe_cli_win`）；
  - **conn_write WANT**：`want=2` 计数（缩短 GQCS 等待至 20ms）+ 扫描重试（`pr_tls_retry_writes` 跳过中继槽、扫描循环专段 ~500ms 推进）——与 5e 握手同机制；
  - 新增 `pr_tls_pend/pend_len/pend_off` 数组（客户端→上游 WANT 余量 16KB 懒分配）+ `PR_WIN_PHASE_TLS_RELAY`；`PR_ST_TLS` 不再置位（事件仍由引擎处理），60s 无进展关闭；h2 上游仍走隧道线程（后续复用 7b 公共层 ev）。
- 验证：MinGW `-fsyntax-only` 0 错误（无 Windows 实机，运行时验证欠账与 5e/5h 同口径）；glibc/musl 全量 `ctest` 各 25 项通过（Linux/macOS 侧不回归）。
- 版本号：`3.1.2-12/30-7d`。

## v3.1.2-12/30-7c（2026-12-30）

### Web 引擎 h2 上游事件中继 macOS 同构（opt-in：NETLEAF_WEB_TLS_EVENT=1）

- `src/macos/netleaf_macos.c`：与 Linux 7b 同构复用公共层 `nl_px_h2u_ev_*` 步进出——ALPN=h2 上游交换在引擎 kqueue 推进，零隧道线程：
  - `pr_tls_h2_start/step_mac`：复用 6j 的 `pr_tls_relay_filt`（READ/WRITE 独立 filter 挂摘）与 remain/WRITE 补发路径；DONE 一次性消费响应；remain>0 期间不推进且摘上游关注（与 7b 同口径，含同源坑规避——api 由 ev 深拷贝）。
  - 新增 `pr_tls_h2ev` 槽位数组（free_slot/退出清理/destroy 统一收口）；事件分发与每 ~500ms 扫描按 h2ev 判空走专用 step；迁移天然排除（phase != NORMAL 不迁）。
- 验证：clang 桩头（`/tmp/macsdk` + sendfile 桩）`-fsyntax-only` 0 错误（无 macOS 真机，运行时验证欠账与 5d/6j 同口径）；Linux 侧 TlsRelayEventTest 26/26 不回归；glibc/musl 全量 `ctest` 各 25 项通过（见验证记录）。
- 版本号：`3.1.2-12/30-7c`。

## v3.1.2-12/30-7b（2026-12-30）

### Web 引擎 h2 上游事件中继（Linux，opt-in：NETLEAF_WEB_TLS_EVENT=1）

- `src/common/nl_px_h2.{h,c}`：新增上游 H2 交换步进出接口（`nl_px_h2u_ev_create/step/response/destroy`）——与 `nl_px_h2_upstream_run` 同一份帧语义（预流/SETTINGS/HEADERS/CONTINUATION/DATA 窗口推进/响应帧累积/HPACK 还原），拆成显式状态机；TLS 读写只做非阻塞 `conn_read/conn_write`，WANT 时返回方向由调用方挂事件。**关键修复**：`ev->u.api` 原指向调用方栈上 `nl_px_tls_api`，栈帧返回后被复用写坏函数指针（实测 `conn_read=0x4` → SIGBUS）——改为按值深拷贝 `api_copy`，与栈生命周期解耦（三平台公共层受益）。
- `src/linux/netleaf_linux.c`：ALPN=h2 上游握手完成后不再移交隧道线程 `nl_px_h2_upstream_run`，改由引擎 epoll 事件驱动 `pr_tls_h2_step`（复用 6i 的 remain/EPOLLOUT 补发路径写回 HTTP/1.1 响应；DONE 一次性消费响应，remain>0 期间不再推进 step 且摘上游关注防迟到事件错走字节中继）；新增 `pr_tls_h2ev` 槽位数组（free_slot/退出清理/destroy 统一收口）。h2c 明文桥与默认线程模式不变。
- `test/test_tls_relay_event.c`：g 用例新增（h2 上游 200+body、512KB 大响应多帧 DATA+窗口更新、日志确认事件模式；用 `setenv("0")` 而非 `unsetenv` 避免与引擎线程 getenv 并发改 environ），断言 20→26。
- 验证：TlsRelayEventTest 26/26 ×5 连跑稳定（此前 SIGBUS/SIGSEGV 经 core dump + 双层插桩定位为 api 栈地址野指针）；公共层独立驱动程序验证 DONE 72 字节响应正确；glibc/musl 全量 `ctest` 各 25 项通过（见验证记录）。
- 版本号：`3.1.2-12/30-7b`。

## v3.1.2-12/30-7a（2026-12-30）

### legacy worker 池反代建连限时化（三平台）

- `src/linux/netleaf_linux.c` / `src/macos/netleaf_macos.c`：`nl_proxy_connect_upstream` 不再手写阻塞 `getaddrinfo→socket→connect`（阻塞 connect 不受 SO_SNDTIMEO 约束，平台语义不一；且只试首个候选地址），统一改走公共层 `nl_px_connect_timeout`（非阻塞 connect + poll 5s 总预算、IPv4/IPv6 多候选回退、成功后恢复阻塞并保留 5s 收发超时）。解析/建连失败按本机回环重试的旧行为保留，但**仅对非回环目标**重试（回环目标重试同地址只会把预算翻倍 5s→10s）。
- `src/windows/netleaf_windows.c`：同口径——非阻塞 connect + `select` 5s 限时 + SO_ERROR 判定，成功后恢复阻塞并设 5s 收发超时（Windows 阻塞 connect 本就不受 SO_SNDTIMEO 约束，旧实现在挂起上游下会卡到内核 TCP 超时）。
- `test/test_web_engine.c`：新增用例 t `case_legacy_proxy_connect_timeout`（`nl_web_force_legacy_pool(1)` + worker=2：正常反代 200 / 拒绝连接快速 502 <1.5s / 挂起上游 5s 预算超时 502 <8s），WebEngineTest 断言 154→160。
- 验证：WebEngineTest 160/160；MinGW（Windows）/clang 桩头（macOS）语法检查通过；glibc/musl 全量 `ctest` 各 25 项通过（见验证记录）。
- 版本号：`3.1.2-12/30-7a`（6k 进位）。

## v3.1.2-12/30-6k（2026-12-30）

### LinkAgg 池服务宿主连接事件化（POSIX，opt-in：NETLEAF_LINKAGG_EVENT=1）

- `src/linkagg/netleaf_linkagg_core.c`：池服务（跨进程 FETCH/RESP 数据池协议）宿主连接不再每连接建线程——pool 线程即 reactor owner，监听 fd accept 回调建宿主连接状态机（`PE_LINE/PE_WAIT_ITEM/PE_RESP_LINE/PE_PAYLOAD/PE_WRITE`）：
  - 增量读行缓冲凑行解析；FETCH 空池挂 WAIT_ITEM（摘关注），100ms tick 非阻塞重试取池（`nl_lagg_pull(...,0)`），FETCH 自带 timeout 到期回 NONE；
  - ITEM 头+数据 / NONE / ERR 全走写缓冲 + WRITE 关注续发；RESP 按长度收齐 payload 后 `nl_lagg_request_respond`（respond 消耗宿主引用，不再二次 free——修复调试中发现的 double free）；DROP 走既有 abort 语义；
  - reactor 每 fd 单回调，统一 `nl_lagg_pe_on_io` 按阶段路由 READ/WRITE（写阶段只处理 WRITE，防双路重入 use-after-free）；
  - stop：`nl_reactor_stop` 立即唤醒 owner，收尾释放持有请求并关全部连接；reactor 创建失败自动回退线程模式；宿主连接空闲 30s 回收。
- Windows 命名管道句柄非 reactor fd，池保持线程模式（`pool_event_mode` 单独判定，与前端开关联动但平台受限）。
- `test/test_linkagg_pool_event.c` + `test/CMakeLists.txt`：新增 `LinkAggPoolEventTest`（35 断言：空池 NONE / ITEM+RESP 端到端 / 宿主连接复用 / 晚到请求 tick 重试 / DROP→503 / 4 宿主并发 / 在途 stop <3s），全量变 25 项。
- 验证：LinkAggPoolEventTest 35/35；默认与事件模式 LinkAggPullTest 全通过；glibc/musl 全量 `ctest` 各 25 项通过（见验证记录）。
- 版本号：`3.1.2-12/30-6k`。

## v3.1.2-12/30-6j（2026-12-30）

### Web 引擎 TLS 中继事件化 macOS 同构（opt-in：NETLEAF_WEB_TLS_EVENT=1）

- `src/macos/netleaf_macos.c`：与 Linux 6i 同构——HTTPS 上游（ALPN http/1.1）握手完成后双向中继由引擎 kqueue 状态机推进（新增 `PRM_PHASE_TLS_RELAY`），零隧道线程：
  - 会话存 `pr_tls_nb[idx]`（`pr_free_slot` 统一释放）；新增 `pr_tls_pend/pend_len/pend_off` 槽位数组（懒分配 16KB）；上游→客户端余量复用 `pr_up_buf + pr_remain`；双向各至多一个在途块。
  - kqueue 差异适配：读/写独立 filter（`EVFILT_READ/WRITE` 各自 ADD/DELETE，`pr_tls_relay_filt` 统一挂摘）；`EV_EOF` 不直接关（可能带未读数据），进 step 排空后按 recv/`MSG_PEEK` 判定；`EV_ERROR` 直接收口。
  - 防忙等语义与 6i 一致：remain>0 客户端只挂 WRITE、上游全摘；pend>0 客户端全摘、上游 WRITE 仅本轮有进展才挂；每 ~500ms 扫描重试 WANT 余量，60s 无进展整体关闭。
  - 迁移天然排除中继槽（phase != NORMAL 不迁）；退出清理覆盖中继槽；h2 仍线程桥；默认线程模式不变。
- 验证：clang 桩头（`/tmp/macsdk` + sendfile 桩）`-fsyntax-only` 0 错误（本机无 macOS 真机，运行时验证欠账与 5d 同口径）；Linux 侧 TlsRelayEventTest 20/20 不受影响；glibc/musl 全量 `ctest` 各 24 项通过（见验证记录）。
- 版本号：`3.1.2-12/30-6j`。

## v3.1.2-12/30-6i（2026-12-30）

### Web 引擎 TLS 中继事件化（Linux，opt-in：NETLEAF_WEB_TLS_EVENT=1）

- `src/linux/netleaf_linux.c`：HTTPS 上游（ALPN http/1.1）握手完成后不再移交隧道线程，双向中继由引擎 epoll 状态机推进（新增 `PR_PHASE_TLS_RELAY`）：
  - 会话存 `pr_tls_nb[idx]`（`pr_free_slot` 统一释放）；新增 `pr_tls_pend/pend_len/pend_off` 槽位数组（客户端→上游 WANT 余量，懒分配 16KB）。
  - 上游→客户端：`conn_read` 读净明文 → 非阻塞 `send`；慢客户端余量存 `pr_up_buf + pr_remain` 挂 EPOLLOUT 补发。客户端→上游：`recv` 至多一块 → `conn_write`，WANT 余量入 pend，挂上游 EPOLLOUT 续写（背压串行，双向各至多一个在途块）。
  - 防忙等（水平触发）：pend 非空摘客户端监听、remain 非空摘上游监听（排空后重挂）；`conn_write` WANT 且本轮无进展不挂 EPOLLOUT，由每秒空闲扫描重试；60s 无进展整体关闭。
  - 上游 EOF 区分：`conn_read` 返回 0 时 `MSG_PEEK | MSG_DONTWAIT` 探底层（不消费密文、不影响会话），PEEK=0 即 TCP EOF 正常收尾。
  - 退出清理覆盖事件中继槽（引擎自持 fd 照常 close，会话统一释放）；h2 上游仍走线程桥（`nl_px_h2_upstream_run`），默认（未开 env）线程模式语义不变。
- `test/test_tls_relay_event.c` + `test/CMakeLists.txt`：新增 `TlsRelayEventTest`（20 断言：基本 GET/512KB 大响应慢客户端/512KB POST body/8 并发/半截请求早关回收/在途 stop <5s；强制 `NETLEAF_DISABLE_UPSTREAM_H2=1` 锁定 http/1.1 路径），全量变 24 项。
- 验证：TlsRelayEventTest 20/20；glibc/musl 全量 `ctest` 各 24 项通过（见验证记录）。
- 版本号：`3.1.2-12/30-6i`。

## v3.1.2-12/30-6h（2026-12-30）

### LinkAgg 前端事件化（opt-in：NETLEAF_LINKAGG_EVENT=1）

- `src/linkagg/netleaf_linkagg_core.c`：新增前端 reactor 事件模式（默认仍每连接线程，兼容既有语义）。accept 线程即 reactor owner：accept/增量读请求/回响应全部在 owner 线程回调，前端连接不再创建线程。
  - 拉取型后端：请求入池后连接挂 WAIT_RESP 状态（摘除 socket 关注），100ms 周期 tick 检查 responded/aborted/超时重试；宿主 respond 后下一 tick 回送（≤100ms 延迟换零线程等待）；超时重试与 503/健康标记语义与线程版一致。
  - HTTP 后端：转发是阻塞限时流程，仍交独立线程（避免阻塞 owner），请求数据所有权转交。
  - 写响应走 WRITE 关注续发；读/写空闲 3s 超时；连接上限 `NETLEAF_LINKAGG_MAX_CONNS` 同口径；stop 时 `nl_reactor_stop` 立即唤醒 owner，tick 对等待连接补发 503 后关闭，`active_conns` 归零后线程退出。
  - reactor 创建/注册失败自动回退线程模式。
- `src/linkagg/netleaf_linkagg_internal.h`：server 增加 fe_reactor/fe_event_mode/fe_conns/fe_conn_count（owner 线程私有表，无锁）。
- `test/CMakeLists.txt`：新增 `LinkAggPullEventTest`（同一套断言 + NETLEAF_LINKAGG_EVENT=1），事件模式固化进 ctest。
- 验证：默认模式与事件模式 `test_linkagg_pull` 全通过（含停止/半截请求回归）；事件模式 `LifecycleStressTest` 6/6；MinGW 语法检查通过；glibc/musl 全量 `ctest` 各 23 项通过（见验证记录）。
- 版本号：`3.1.2-12/30-6h`。

## v3.1.2-12/30-6g（2026-12-30）

### QUIC 扩展 RNG 懒初始化同类竞争修复（已停支持模块的同根因收尾）

- `src/quic/quictls_handshake.c`：`tls13_rng_ready()` 原 check-then-init 无同步，多线程并发首次握手会双重初始化 mbedTLS DRBG（上下文非线程安全）。改 Windows `INIT_ONCE` / POSIX `pthread_once` 一次性初始化；失败也标记已执行（保持只试一次语义），结果原子发布。
- `src/quic/quic_h3_legacy.c`：`quic_generate_conn_id()` 的函数内 static RNG 同样无同步；改 CAS 抢建状态机（0=未建 1=构建中 2=就绪 3=失败），抢到者独占初始化、其余自旋等待（微秒级），失败发布态保持只试一次与全 0 退化语义。
- 验证：BUILD_QUIC=ON 构建通过；`QuicTlsTest` 中 rfc9001/tls13/hs/recovery/flow/qpack/huff 等 9 项通过；`quic`/`h3srv` 两项失败经基线对照确认为既有问题（未改动代码同样失败，QUIC 已停支持），非本次回归。主构建（默认 QUIC OFF）不受影响；glibc/musl 全量 `ctest` 各 22 项通过（见验证记录）。
- 版本号：`3.1.2-12/30-6g`。

## v3.1.2-12/30-6f（2026-12-30）

### legacy 裸 socket 客户端收发超时选项（三平台）

- `include/netleaf.h`：`nl_socket_option_t` 尾部追加 `NL_OPT_RCVTIMEO_MS` / `NL_OPT_SNDTIMEO_MS`（毫秒；0=恢复阻塞默认，>0 时超时 send/recv 返回 `NL_EAGAIN`），不改变既有枚举值。
- `src/{linux,macos,windows}/netleaf_*.c`：`nl_client_set_option` 实现两个选项（POSIX `struct timeval`，Windows `DWORD` 毫秒）。此前 legacy 客户端 recv/send 无任何超时手段，慢对端可无限占用调用线程；现在调用方可显式设预算。默认行为不变（不设即阻塞，兼容既有语义）。
- `test/test_all.c`：客户端 wrapper 段新增回归——对端保持连接但不回数据，设 200ms 后 `nl_client_recv` 须返回 `NL_EAGAIN` 且 <1.5s；SNDTIMEO 设置成功断言。注意断言须在对端 close 之前（关闭后 recv 返回 EOF 而非超时）。
- 验证：`AllModulesTest` 通过（含新回归）；MinGW 对 Windows 引擎 `-fsyntax-only` 通过；glibc/musl 全量 `ctest` 各 22 项通过（见验证记录）。
- 版本号：`3.1.2-12/30-6f`。

## v3.1.2-12/30-6e（2026-12-30）

### HTTP 客户端明文收发非阻塞化（与 TLS 分支同口径）

- `src/http/netleaf_http_tls_common.inc.c`：`nlh_client_send`/`nlh_client_recv` 的明文分支原为阻塞 send/recv（依赖 SO_SNDTIMEO/SO_RCVTIMEO 单次语义）。改为切非阻塞 + 总预算（io_timeout_ms，默认 30s）等待可写/可读，与 TLS 分支同口径；send 保持"循环发完返回 0"、recv 保持"返回字节数/0=EOF/负=错误"契约；EINTR 视为可重试。
- `src/{linux,macos,windows}/https/netleaf_http_tls_*.c`：新增 `NL_HTTPS_IO_WOULDBLOCK()` 平台宏（POSIX：EAGAIN/EWOULDBLOCK/EINTR；Windows：WSAEWOULDBLOCK/WSAEINTR）。
- 验证：`HttpsWsTest` 43/43、`AllModulesTest` 通过；MinGW 对 Windows https 后端、clang+stub 对 macOS 引擎语法检查通过；glibc/musl 全量 `ctest` 各 22 项通过（见验证记录）。
- 版本号：`3.1.2-12/30-6e`。

## v3.1.2-12/30-6d（2026-12-30）

### LinkAgg 前端 I/O stop 感知：停止时立即结束读等待/转发/发送

- `src/linkagg/netleaf_linkagg_core.c`：`nl_lagg_read_request` / `nl_lagg_forward_http` / `nl_lagg_send_all_timeout` 增加 `server` 参数（可为 NULL 保持独立可用），在每次等待切片后检查 `server->running`，停止时立即结束循环收尾；转发在 connect 前也先检查停止。此前 5g 只让"等宿主响应"感知停止，前端读半截请求/慢后端转发仍会等满 3s/5s 空闲预算才退出，拖慢 `nl_lagg_stop` 的 active_conns 归零。`nl_lagg_send_status`（accept 拒绝路径无 server 上下文）传 NULL 保持原语义。
- `test/test_linkagg_pull.c`：新增第 6 段回归——客户端只发半截请求头（无 \r\n\r\n）使连接线程停在读等待，`nl_lagg_stop` 断言 2000ms 内返回（修复前需等满 3s）。
- 验证：`LinkAggPullTest`（含新回归）、`LifecycleStressTest` 通过；MinGW 对 LinkAgg 核心 `-fsyntax-only` 通过；glibc/musl 全量 `ctest` 各 22 项通过（见验证记录）。
- 版本号：`3.1.2-12/30-6d`。

## v3.1.2-12/30-6c（2026-12-30）

### 剩余扩展同类 static 竞争排查修复：vue/autocomplete/autoroute 标志原子化

- 同根因排查收尾，覆盖 `src/vue`、`src/autocomplete`、`src/autoroute`（tls/tls3/optimize/encoding/android 目录扫描无可变 static）：
  - `netleaf_vue.c`：`g_initialized` init/shutdown 改原子 store(RELEASE)，幂等语义不变。
  - `netleaf_autocomplete.c`：`g_autocomplete_available`/`g_autocomplete_enabled` 改原子（init 先置 enabled/mask、最后 RELEASE 发布 available）；`g_feature_mask` 的 `|=`/`&=` 是读-改-写，新增 CAS 循环助手 `autocomplete_mask_or/andnot`，并发位更新不丢失；查询改原子读。
  - `netleaf_autoroute.c`：available/enabled 改原子，init 幂等置位、available 最后 RELEASE 发布。
- 验证：`ModulesTest`、`AllModulesTest`、`LifecycleStressTest` 通过；MinGW 对三个扩展 `-fsyntax-only` 通过；glibc/musl 全量 `ctest` 各 22 项通过（见验证记录）。
- 版本号：`3.1.2-12/30-6c`。

## v3.1.2-12/30-6b（2026-12-30）

### 核心注册表/扩展开关同类 static 竞争排查修复

- 延续 5i–5l 排查 `src/netleaf_module.c` 与 `src/errorpage`：
  - `netleaf_module.c`：Windows 注册表互斥量 `g_registry_mutex` 的 check-then-init 无同步，多线程并发首次注册会双重 `InitializeCriticalSection`；改用本文件既有 `nl_meta_mutex_init_once` 回调 + `INIT_ONCE`。模块层全局 lazy 开关 `nl_module_lazy_enable` 写改原子（与平台 lazy 实现的原子口径一致）。
  - `netleaf_errorpage.c`：`g_errorpage_available`/`g_errorpage_enabled` 由加载/配置线程写、业务线程读；init 幂等置位改原子（available 最后 RELEASE 发布），enable/is_enabled/is_available 改原子访问。
  - 确认已有保护不改：POSIX 注册表互斥量（静态初始化）、平台 lazy 实现（已原子）、HPACK/lang（前轮已确认）。
- 验证：`ModulesTest`、`AllModulesTest`、`LifecycleStressTest` 通过；MinGW 对 `netleaf_module.c`、`netleaf_errorpage.c` `-fsyntax-only` 通过；glibc/musl 全量 `ctest` 各 22 项通过（见验证记录）。
- 版本号：`3.1.2-12/30-6b`。

## v3.1.2-12/30-6a（2026-12-30）

### 协议/模块层同类 static 竞争排查修复：懒初始化一次性化 + IPC 开关原子化

- 延续 5i–5k 排查 `src/linkagg`、`src/mqtt`、`src/ipc`：
  - `netleaf_linkagg_core.c`：全局 ID 注册表互斥量 `g_id_mutex` 的 check-then-init 无同步，多线程并发首次 `nl_lagg_create`/`nl_lagg_mutex_lock` 会双重初始化互斥量（POSIX 未定义行为）。改为 Windows `INIT_ONCE` / POSIX `pthread_once` 一次性初始化。`nl_lagg_net_init` 的 winsock 懒初始化同样改 `INIT_ONCE`（失败也标记已执行，保持只试一次语义）。
  - `netleaf_mqtt.c` / `netleaf_mqtt_server.c`：`nl_mqtt_init_sock` / `nl_mqtt_server_init_sock` 的 `static ws_started` 无同步，Windows 下多线程并发首次调用重复 `WSAStartup`；改 `INIT_ONCE`。
  - `netleaf_ipc.c`：`g_ipc_enabled` / `g_ipc_available` 由配置线程写、业务线程读，全部读写改 `__atomic_*`（RELAXED），默认可用性判断语义不变。
  - 确认已有保护不改：HPACK 霍夫曼树构建（CAS 状态机 + 独占构建）、lang 计数器（注册路径持锁）。
- 验证：`LinkAggPullTest`、`MqttServerLoopbackTest`、`ModulesTest`、`LifecycleStressTest` 通过；MinGW 对 LinkAgg/MQTT 客户端/服务端 `-fsyntax-only` 通过；glibc/musl 全量 `ctest` 各 22 项通过（见验证记录）。
- 版本号：`3.1.2-12/30-6a`。

## v3.1.2-12/30-5k（2026-12-30）

### 公共层同类 static 竞争排查修复：日志颜色缓存与编码模块标志原子化

- 延续 5i/5j 的同根因排查，覆盖 `src/common`：
  - `nl_logsys.c`：`nl__color_enabled()` 的 `static int cached` 在无锁日志路径（callback 分支、访问日志快路径）被多线程首次并发读写。改为原子缓存：ACQUIRE 读、探测幂等、CAS(RELEASE) 发布结果，避免撕裂读与竞争；探测逻辑（NO_COLOR/isatty/Windows VT）不变。
  - `nl_encoding_common.c`：`g_encoding_module_loaded` 被 `nl_encoding_console_output` 等入口多线程并发 init/查询。init/cleanup 改原子 store(RELEASE)、查询改原子 load(ACQUIRE)，幂等置位语义不变。
  - 排查确认无需改动：`nl_logsys` 的 `hook_done`（持 `nl__acc_lock`）、`g_debug_mode`（已原子）、`nl_proxy_core` 的 `g_tls_state/g_tls_api`（持自旋探测锁）。
- 验证：glibc 构建通过；`LogSystemTest`、`ModulesTest`、`LifecycleStressTest` 6/6 通过；MinGW 对 `nl_logsys.c` `-fsyntax-only` 通过；glibc/musl 全量 `ctest` 各 22 项通过（见验证记录）。
- 版本号：`3.1.2-12/30-5k`。

## v3.1.2-12/30-5j（2026-12-30）

### 同类 static 竞争排查修复：拒绝日志计数器原子化 + Windows Winsock 一次性初始化

- 顺着 5i 的 TSan 根因排查三平台引擎中其余函数内可变 static：
  - `src/linux/netleaf_linux.c`：legacy `nl_server` 两处连接上限拒绝日志计数器 `reject_log` / `reject_log_pool` 为进程级 static，多 server 的 accept 线程并发 `++` 构成同类数据竞争（仅影响日志节流计数）。改为 `__atomic_add_fetch(RELAXED)` 自增并用本地值判节流与打印，语义不变。
  - `src/windows/netleaf_windows.c`：`init_winsock()` 原用无同步的 `static int initialized`，多线程并发首次 create/start 会重复 `WSAStartup` 并竞争读写标志。改用 `INIT_ONCE` + `InitOnceExecuteOnce`（与 `g_connectex_once` 同模式），进程内线程安全恰好初始化一次。
  - macOS 检查无同类可变 static；Windows `charset_module_loaded` 为模块装载路径单线程使用，不在本次范围。
- 验证：glibc 构建通过；`LifecycleStressTest` 6/6、`AllModulesTest` 通过；MinGW 对 Windows 引擎 `-fsyntax-only` 通过；glibc/musl 全量 `ctest` 各 22 项通过（见验证记录）。
- 版本号：`3.1.2-12/30-5j`。

## v3.1.2-12/30-5i（2026-12-30）

### 修复 Linux/macOS Web 引擎 scaler 速率快照的 TSan 数据竞争

- `src/linux/netleaf_linux.c`、`src/macos/netleaf_macos.c`：`nl_web_engine_scaler()` 中的速率快照 `ac_prev` 由函数级 `static`（每进程一份）改为每线程局部自动变量。此前同进程多 server 的 scaler 线程各持自己的 `engine_lock`，却并发读写同一进程级 `static`（读取 `ac_total - ac_prev` 与回写），TSan 报 2 个同一根因的 data race；单 server 部署不受影响，多 server + auto 引擎会偶发误判扩缩容。
- `test/test_lifecycle_stress.c`：新增 `test_multi_server_scaler()` 回归——同进程两个 auto Web server 同时接受连接驱动速率信号、覆盖多个采样周期与扩容冷却窗口后停止销毁，固化多 server scaler 并发路径（TSan 构建下可捕获竞争回归）。
- 验证：`LifecycleStressTest` 6/6 通过；glibc/musl 全量 `ctest` 各 22 项通过（115.63s / 115.48s）。TSan 构建可编译，但本机 proot 环境 TSan 运行时受 `unexpected memory mapping` 限制无法执行（与 SanitizerSmokeTest 相同，按退出码 66 跳过）；竞争消除依据是 static→线程局部的语义修复与新增回归。
- 版本号：`3.1.2-12/30-5i`。

## v3.1.2-12/29-5h（2026-12-29）

### Windows 命名管道 nl_ipc_destroy 去阻塞

- `src/windows/ipc/netleaf_ipc_windows.c`：`nl_ipc_destroy` 跳过 `FlushFileBuffers`（改为 CancelIoEx + DisconnectNamedPipe + CloseHandle），与 `nl_ipc_close_nowait` 同策略；对端不读时销毁监听实例不再阻塞停止/回收路径。
- 验证：MinGW `-fsyntax-only` 通过；glibc/musl 全量 `ctest` 各 22 项通过。
- 版本号：`3.1.2-12/29-5h`。

## v3.1.2-12/29-5g（2026-12-29）

### LinkAgg 停止时中止等待宿主响应

- `src/linkagg/netleaf_linkagg_core.c`：`nl_lagg_wait_for_response` 在等待循环及重试轮次中检查 `req->server->running`，服务停止时立即结束等待（不再等 pull timeout+重试，缩短 `nl_lagg_stop` 等待在途连接的时间）；未响应请求按原有失败路径回 503 并回收。
- `test/test_linkagg_pull.c` 新增停止回归：拉取型后端与 5000ms pull timeout 下客户端请求等待宿主响应时调用 `nl_lagg_stop`，断言 2500ms 内返回且客户端收到 503。
- 验证：`LinkAggPullTest` 通过；glibc/musl 全量 `ctest` 各 22 项通过（见验证记录）。
- 版本号：`3.1.2-12/29-5g`。

## v3.1.2-12/29-5f（2026-12-29）

### LinkAgg 前端连接非阻塞空闲超时 I/O

- `src/linkagg/netleaf_linkagg_core.c`：连接线程入口将客户端 socket 切非阻塞；请求读取、状态/响应发送与 HTTP 后端转发改用 `nl_px_wait_fd` 空闲超时预算（接收 3s、后端 5s，每有进展刷新截止时间）；`nl_lagg_connect_to` 返回非阻塞后端 socket；`on_connect` 回调期间保持原阻塞+超时语义；新增 `nl_lagg_send_all_timeout` 并移除阻塞 `nl_lagg_send_all` 与不再使用的 sleep 辅助。
- 验证：`LinkAggPullTest` 通过；MinGW `-fsyntax-only` 通过；glibc/musl 全量 `ctest` 各 22 项通过。
- 版本号：`3.1.2-12/29-5f`。

## v3.1.2-12/29-5e（2026-12-29）

### Windows 引擎 HTTPS 上游 TLS 握手事件化

- `src/windows/netleaf_windows.c`：新增 `PR_WIN_PHASE_TLS_HS` 阶段及 `pr_tls_nb` / `pr_tls_want` / `pr_tls_probe_active` 槽位数组与读探针 OVERLAPPED 上下文。HTTPS 上游建连后优先用 TLS 契约的 `conn_wrap_nb` / `conn_handshake` / `conn_alpn` 在 IOCP 引擎事件处理中非阻塞推进握手：上游可读就绪由每槽 1 字节 `WSARecv(MSG_PEEK)` 探针（`IOCP_EV_TLS_PROBE`）触发，探针不消费数据；握手等待写（`want=2`）时缩短 `GetQueuedCompletionStatus` 等待并重试。握手完成后按 ALPN 经 `pr_tls_hs_handoff` 建立隧道参数并移交 TLS 隧道线程中继（线程内不再阻塞握手）；失败/探针 EOF 回 502 并回收会话与槽位；无 nb 接口时回退原阻塞握手路径。`pr_free_slot` 与引擎销毁释放未完成握手会话，并清理完成事件迟到路径（`conn_id`/phase 校验）。
- 验证：MinGW 对 `src/windows/netleaf_windows.c` `-fsyntax-only` 通过；本机无 Windows 实机，运行时行为待 Windows 验证；glibc/musl 全量 `ctest` 各 22 项通过。
- 版本号：`3.1.2-12/29-5e`。

## v3.1.2-12/29-5d（2026-12-29）

### macOS 引擎 HTTPS 上游 TLS 握手事件化

- `src/macos/netleaf_macos.c`：新增 `PRM_PHASE_TLS_HS` 阶段与槽位数组 `pr_tls_nb`；HTTPS 上游建连后优先在 kqueue 事件循环中用 TLS 契约的 `conn_wrap_nb`/`conn_handshake`/`conn_alpn` 非阻塞推进握手（客户端读事件摘除，上游 fd 按 want 方向挂载 EVFILT_READ/EVFILT_WRITE）。握手完成按 ALPN 经 `pr_tls_hs_handoff_macos` 建立 owner 并移交隧道线程中继，线程内不再阻塞握手；失败/上游 EOF 或 EV_ERROR 回 502 并回收；`pr_free_slot` 与引擎销毁释放未完成握手会话；无 nb 接口时回退原阻塞隧道路径。
- 修复 `pr_tls_done` 初始化失败检查，`pr_tls_start_tunnel_macos_ex` 参数校验失败时也回收有效槽位。
- 验证：macOS 源文件经 clang（glibc 环境 + 最小 kqueue stub）`-fsyntax-only` 通过；本机无 macOS 实机，运行时行为待在 macOS 上验证；glibc/musl 全量 `ctest` 各 22 项通过（见验证记录）。
- 版本号：`3.1.2-12/29-5d`。

## v3.1.2-12/29-5c（2026-12-29）

### POSIX IPC 限时发送总超时预算与非阻塞发送

- `src/linux/ipc/netleaf_ipc_linux.c`、`src/macos/ipc/netleaf_ipc_macos.c`：`nl_ipc_send_timeout` 在 timeout_ms >= 0 时改为 `send(..., MSG_DONTWAIT)`，用 `CLOCK_MONOTONIC` 计算总截止时间，`EAGAIN/EWOULDBLOCK` 时按剩余预算用 `nl_px_wait_fd` 等待可写；大块数据在限时路径上不会因阻塞 `send` 超出超时预算。timeout_ms < 0 保持原阻塞发送语义。
- `test/test_linkagg_pull.c` 跨平台 IPC 回归新增“对端不读 4MB 时 `nl_ipc_send_timeout(...,200)` 必须失败且在 2s 内返回”的断言。
- 验证：glibc 构建与 `LinkAggPullTest` 通过；glibc 全量 `ctest` 22/22 通过（97.24s）；musl 全量 `ctest` 22/22 通过（96.93s）。
- 版本号：`3.1.2-12/29-5c`。

## v3.1.2-12/29-5b（2026-12-29）

### 新增 nl_ipc_close_nowait 非阻塞关闭接口（Windows 跳过阻塞刷新）

- `include/netleaf_ipc.h` 新增 `nl_ipc_close_nowait(conn)`：用于服务停止/错误清理等不需要等待对端读取的场景；Linux/macOS 与 `nl_ipc_close` 等价（socket shutdown+close 不阻塞），Windows 命名管道跳过 `FlushFileBuffers`（CancelIoEx + DisconnectNamedPipe + CloseHandle），避免对端不读时关闭卡住 stop；未读出的剩余数据可能被丢弃。
- `src/linkagg/netleaf_linkagg_core.c` 的服务端连接清理路径（宿主连接线程退出、停止回收、池 accept 失败/停止清理）改用 `nl_ipc_close_nowait`；`nl_ipc_destroy` 仍保留原语义。
- 验证：`test/test_linkagg_pull.c` 跨平台 IPC 回归调用 `nl_ipc_close_nowait` 通过；glibc、musl 全量 `ctest` 各 22 项通过（105.87s / 96.78s）。
- 版本号：`3.1.2-12/29-5b`。

## v3.1.2-12/29-5a（2026-12-29）

### LinkAgg 宿主池响应发送限时化

- `src/linkagg/netleaf_linkagg_core.c`：宿主连接响应/错误应答发送改用 `nl_ipc_send_timeout(...,500)`；请求数据按 `NL_LAGG_IO_CHUNK` 分块发送，每块发送前检查 `server->running`，对端不读或服务停止时最多阻塞约 500ms 即退出，不再拖住 `nl_lagg_stop` 的线程 join。
- 错误应答发送失败时跳出宿主连接循环（避免继续读/写已失效连接）。
- 验证：`LinkAggPullTest` 通过；MinGW 对 LinkAgg 核心 `-fsyntax-only` 通过；glibc、musl 全量 `ctest` 各 22 项通过（110.97s / 111.00s）。
- 版本号：`3.1.2-12/29-5a`。

## v3.1.2-12/29-4k（2026-12-29）

### Windows 命名管道 IPC 限时接口与 LinkAgg 跨平台去阻塞

- `src/windows/ipc/netleaf_ipc_windows.c`：命名管道实例改用 `FILE_FLAG_OVERLAPPED`；`nl_ipc_accept_timeout`（overlapped `ConnectNamedPipe` + 事件等待/取消，超时重建等待实例）、`nl_ipc_connect_timeout`（`WaitNamedPipe`/`CreateFile` 限时重试）、`nl_ipc_send_timeout`/`nl_ipc_recv_timeout`（overlapped `WriteFile`/`ReadFile` 限时等待，超时 `CancelIoEx`，不修改 out_len）全部实现；阻塞版接口复用同一实现（无限等待）。
- `src/linkagg/netleaf_linkagg_core.c`：池 accept 线程全平台改用 `nl_ipc_accept_timeout(...,500)`；`nl_lagg_stop` 移除 Windows 自连接唤醒与 BYE 发送，全平台直接 join（宿主读线程经 `nl_ipc_recv_timeout(...,500)` 感知停止）。
- `include/netleaf_ipc.h` 更新超时接口平台说明；`test/test_linkagg_pull.c` 新增跨平台 IPC 限时接口回归（accept 超时/连接后 accept、connect 缺端点失败/监听端点成功、recv 超时、send/recv 数据）。
- 验证：glibc `LinkAggPullTest` 通过；MinGW 对 Windows IPC 与 LinkAgg 核心 `-fsyntax-only` 通过；glibc、musl 全量 `ctest` 各 22 项通过（111.31s / 110.99s）。
- 版本号：`3.1.2-12/29-4k`。

## v3.1.2-12/29-4j（2026-12-29）

### 平台扩展专属源码迁入「平台/扩展名」目录

- 按项目目录规则整理平台专属扩展源码（平台核心 `netleaf_<plat>.c`、`nl_px_wait_*`、worker_pool 仍留在平台根目录，通用公共层仍在 `src/common`）：
  - IPC：`src/{linux,macos,windows}/ipc/netleaf_ipc_<plat>.c`；
  - lazy：`src/{linux,macos,windows}/lazy/netleaf_lazy_<plat>.c`；
  - encoding：`src/windows/encoding/netleaf_encoding_windows.c`、`src/android/encoding/netleaf_encoding_bionic.c`；
  - sysinfo：`src/{linux,macos,windows}/sysinfo/netleaf_sysinfo_<plat>.c`、`src/linux/sysinfo/netleaf_sysinfo_version_libc.c`、`src/android/sysinfo/netleaf_sysinfo_version_bionic.c`；
  - https（TLS 传输适配）：`src/{linux,macos,windows}/https/netleaf_http_tls_<plat>.c`。
- 同步更新 `CMakeLists.txt`、`src/ipc/CMakeLists.txt`、相关源码注释与 `docs/android_build.md` 路径引用；历史 CHANGELOG/Project-Record 不回溯修改。
- 验证：glibc/musl 重新配置与构建通过；MinGW 对迁入后的 Windows 扩展源码 `-fsyntax-only` 通过；glibc、musl 全量 `ctest` 各 22 项通过（110.56s / 110.50s）。
- 版本号：`3.1.2-12/29-4j`。

## v3.1.2-12/29-4i（2026-12-29）

### 服务端 running 标志统一原子化（三平台）

- 全项目服务端/引擎生命周期标志 `running` 统一通过 `__atomic_load_n` / `__atomic_store_n` 访问（relaxed）：core HTTP/HTTP2 服务端、WebSocket 优化后端（Linux/macOS/Windows）、LinkAgg（accept/宿主/池服务线程与 start/stop）、旧版 Linux/macOS/Windows 服务端与 Web 引擎、QUIC 服务端、MQTT 服务端及 Windows legacy worker 池；`volatile` 字段改为普通字段，Windows `InterlockedExchange` 统一为原子内建，消除跨线程数据竞争。
- Windows worker 池 `running` 指针改为 `long*`，读取使用原子加载；LinkAgg `nl_lagg_accept_socket` 接受 `int*` 并在 accept 前原子检查停止标志。
- 新增 `LifecycleStressTest`（`test/test_lifecycle_stress.c`）：多轮重复 create/start/stop/destroy 覆盖 core HTTP（并发连接线程）、legacy `nl_server`、Web 引擎、LinkAgg，把反复启停验证固化进 ctest。
- 测试：glibc、musl 全量 `ctest` 各 22 项通过（含新增 `LifecycleStressTest`，5/5 断言）；MinGW 对修改的 Windows 文件 `-fsyntax-only` 通过。
- 备注：4h 的 LinkAgg BYE 清理与 4h 测试环境 SKIP 适配一并验证通过并纳入本次提交。
- 版本号：`3.1.2-12/29-4i`。

## v3.1.2-12/29-4h（2026-12-29）

### LinkAgg 停止路径移除 BYE 阻塞发送（POSIX）

- `nl_lagg_stop` 回收宿主连接节点时，POSIX 下不再先 `nl_ipc_send("BYE\n")`，直接 `nl_lagg_thread_join(node->thread)`：宿主读线程已改为 `nl_ipc_recv_timeout(...,500)` 循环，500ms 内观察到 `server->running=0` 并退出，避免对端不读时阻塞发送卡住 stop。
- Windows 命名管道读线程仍为阻塞读、需 BYE 指示退出，保留原逻辑（`#ifdef _WIN32`）。
- 测试：`LinkAggPullTest` 通过（EXIT=0）。
- 版本号：`3.1.2-12/29-4h`。

## v3.1.2-12/29-4g（2026-12-29）

### LinkAgg 池宿主读线程可在等待时响应停止

- `src/linkagg/netleaf_linkagg_core.c` 的 `nl_lagg_reader_t` 增加 `server` 指针；`nl_lagg_reader_fill` 从阻塞 `nl_ipc_recv` 改为 `nl_ipc_recv_timeout(..., 500)`：超时且 `server->running` 仍为真时继续等待，服务停止（running=0）时返回 -1 退出循环。
- 效果：宿主连接线程在等待宿主发送 FETCH/响应期间，最多 500ms 即可感知 `nl_lagg_stop`，不再依赖无超时阻塞读；`nl_lagg_pool_conn_handle` 循环继续以 `server->running` 为条件。
- 测试：`LinkAggPullTest` 通过（EXIT=0）。
- 版本号：`3.1.2-12/29-4g`。

## v3.1.2-12/29-4f（2026-12-29）

### IPC 限时收发接口

- `include/netleaf_ipc.h` 新增 `nl_ipc_send_timeout(conn, data, len, timeout_ms)` 与 `nl_ipc_recv_timeout(conn, buf, buf_len, out_len, timeout_ms)`；`timeout_ms >= 0` 时按超时等待可写/可读，`< 0` 直接收发；返回 0 成功、-1 失败/超时；`recv_timeout` 对端关闭时返回 0 且 `*out_len=0`。
- 平台实现：Linux/macOS 使用统一等待接口 `nl_px_wait_fd(..., NL_PX_WANT_WRITE/READ, timeout_ms)` 后收发（EAGAIN/EINTR 重试）；Windows 命名管道当前回退原阻塞 `nl_ipc_send/nl_ipc_recv`。
- 测试：`LinkAggPullTest` 新增 IPC 收发断言：无数据时 `nl_ipc_recv_timeout(...,100)` 返回 -1 且不写 out_len；客户端 `nl_ipc_send_timeout` 发送 "hello-ipc"，服务端 `nl_ipc_recv_timeout` 收到相同数据。测试通过。
- 版本号：`3.1.2-12/29-4f`。

## v3.1.2-12/29-4e（2026-12-29）

### LinkAgg 停止路径清理自连接唤醒（POSIX）

- `nl_lagg_stop` 原先通过自连接 `nl_ipc_connect(pool_endpoint)` 唤醒阻塞在 `nl_ipc_accept` 的池服务线程。POSIX 池 accept 已改为 `nl_ipc_accept_timeout(..., 500)` 循环，因此 POSIX 下不再需要该 hack，直接 join 池线程即可（最迟 500ms 内观察到 `running=0` 退出）。
- Windows 命名管道 accept 仍为阻塞，保留原自连接唤醒逻辑（`#ifdef _WIN32`）。
- 测试：`LinkAggPullTest` 通过（ipc endpoint length checks / linkagg pull pool tests，EXIT=0）。
- 版本号：`3.1.2-12/29-4e`。

## v3.1.2-12/29-4d（2026-12-29）

### IPC 限时 connect 接口

- `include/netleaf_ipc.h` 新增 `nl_ipc_connect_timeout(nl_ipc_t* ipc, void** conn, int timeout_ms)`。
- POSIX 实现（Linux/macOS）：socket 置非阻塞发起 connect，`EINPROGRESS` 时用 `nl_px_wait_fd(..., NL_PX_WANT_WRITE, timeout_ms)` 等待并以 `SO_ERROR` 判定结果，成功后恢复原文件状态标志；`timeout_ms <= 0` 走原阻塞 `nl_ipc_connect`。
- Windows 命名管道回退原阻塞 `nl_ipc_connect`。
- 测试：`LinkAggPullTest` 新增 `nl_ipc_connect_timeout` 断言：不存在端点返回失败且无连接；存在监听端点时成功返回连接。
- 版本号：`3.1.2-12/29-4d`。

## v3.1.2-12/29-4c（2026-12-29）

### IPC 限时 accept 接口与 LinkAgg 池 accept 超时化

- `include/netleaf_ipc.h` 新增 `nl_ipc_accept_timeout(nl_ipc_t* ipc, void** conn, int timeout_ms)`：`timeout_ms < 0` 阻塞等待；`0` 非阻塞探测；返回 0 成功、-1 失败/超时。
- 平台实现：Linux/macOS 在监听 fd 上先用统一等待接口 `nl_px_wait_fd(..., NL_PX_WANT_READ, timeout_ms)` 等待可读再 `accept`；Windows 命名管道当前无超时 accept，回退原阻塞 `nl_ipc_accept`。
- `src/linkagg/netleaf_linkagg_core.c` 的 `nl_lagg_pool_accept_thread`：POSIX 改用 `nl_ipc_accept_timeout(..., 500)` 循环，每 500ms 可及时观察 `server->running` 停止标志；Windows 保持原 `nl_ipc_accept`（stop 仍由自连接唤醒）。
- 测试：`LinkAggPullTest` 新增 `nl_ipc_accept_timeout` 断言：无客户端时 100ms 超时返回 -1 且无连接；客户端 `nl_ipc_connect` 后 1000ms 内成功 accept（`LinkAggPullTest` 通过）。
- 版本号：`3.1.2-12/29-4c`。

## v3.1.2-12/29-4b（2026-12-29）

### Sanitizer 测试支持固化（TSan/ASan）

- `CMakeLists.txt` 新增互斥选项 `NETLEAF_ENABLE_TSAN` / `NETLEAF_ENABLE_ASAN`（默认 OFF）；开启后全局追加 `-fsanitize=thread|address -fno-omit-frame-pointer -g` 与对应链接标志。
- `.gitignore` 忽略 `build-asan/`、`build-tsan/`。
- 新增 `test/test_sanitizer_smoke.c` 并在 `test/CMakeLists.txt` 注册 `SanitizerSmokeTest`（仅 sanitizer 构建注册；`SKIP_RETURN_CODE 66` 与 `SKIP_REGULAR_EXPRESSION "unexpected memory mapping"` 使 TSan 运行时不可用的环境记为 Skipped；`FAIL_REGULAR_EXPRESSION` 捕获 TSan/ASan 报告）。
- 验证：常规 glibc 构建 `ctest` 21/21（不注册冒烟测试）；`build-tsan` 中 `SanitizerSmokeTest` 实测 Skipped。
- 版本号：`3.1.2-12/29-4b`。

## v3.1.2-12/29-4a（2026-12-29）

### Linux Web 引擎 HTTPS 上游 TLS 握手事件化

- 新增 `PR_PHASE_TLS_HS` 阶段与槽位数组 `pr_tls_nb`：`pr_proxy_connected()` 在 HTTPS 上游建连后优先用 `nlh_tls_conn_wrap_nb` 创建非阻塞 TLS 会话，由引擎 epoll 事件循环按握手 `want` 方向推进（`pr_tls_hs_step_linux` / `pr_tls_hs_event_linux`）；握手期间客户端 fd 从 epoll 摘除，上游 fd 按方向挂 EPOLLIN/EPOLLOUT。
- 握手完成后按 ALPN 结果（`h2` 或 `http/1.1`）经 `pr_tls_hs_handoff_linux()` 创建 owner 句柄并移交隧道线程做中继（线程参数新增 `tls_conn`/`is_h2`，跳过线程内阻塞握手）；线程上限仍用 `NETLEAF_TLS_THREADS`/`pr_tunnel_thread_try_acquire` 保护，超限回 503；旧 https 扩展无 nb 接口时回退原阻塞握手线程路径。
- 失败/异常路径：握手失败或上游 HUP/ERR 回 502 并回收槽位；`pr_free_slot`/引擎销毁释放未完成握手会话；事件循环在 `PR_PHASE_TLS_HS` 阶段优先处理上游事件。
- 迁移：握手阶段槽位（非 `PR_ST_TLS`、非 READ_REQ）不参与迁移；已完成握手移交隧道的槽位沿用 owner 句柄迁移。
- 测试：`TlsMigrationTest` 静态解析器补齐 `nlh_tls_conn_wrap_nb` / `nlh_tls_conn_handshake` / `nlh_tls_conn_alpn`，20/20 断言通过（覆盖 HTTPS 上游请求、TLS 隧道槽迁移、线程上限 503）。
- 过程修复：handoff 中曾重复释放已转交的 `pr_tls_nb` 会话导致段错误，已改为所有权唯一转交（step 清空 `pr_tls_nb` 后 handoff 不再释放）。
- 验证：glibc `ctest` 21/21、musl `ctest` 21/21。
- 版本号：`3.1.2-12/29-4a`。

## v3.1.2-12/29-3k（2026-12-29）

### TLS 客户端会话非阻塞握手接口（隧道事件化前置契约）

- `src/http/netleaf_https_session.{c,h}` 新增：
  - `nlh_tls_conn_wrap_nb(sock, host, out_alpn)`：创建客户端 TLS 会话并切非阻塞，但不推进握手；
  - `nlh_tls_conn_handshake(conn, sock, &want)`：事件循环驱动的增量握手，返回 1=完成、0=需等待（`want=1` 读 / `2` 写）、-1=失败；
  - `nlh_tls_conn_alpn(conn)`：握手完成后取协商 ALPN。
- 公共层 TLS 契约 `nl_px_tls_api`（`src/common/nl_proxy_core.{h,c}`）扩展可选成员 `conn_wrap_nb` / `conn_handshake` / `conn_alpn` 并在 `nl_px_tls_contract_get()` 中探测绑定；旧版 https 扩展缺这些成员时仍满足原契约（`conn_wrap` 等必选成员不变）。
- 测试：`HttpsWsTest` 新增 `c3` 段（6 项断言）：TCP 连接后 `wrap_nb` → 按 `want` 方向等待并推进握手 → 发 HTTP/1.1 请求 → 读完整 HTTPS 响应；断言由 37→**43**，全部通过。
- 背景：`nlh_tls_conn_wrap` 在握手阶段内部 `poll` 等待会阻塞调用线程；新增非阻塞接口后，Web 引擎 TLS 上游隧道可在事件循环中推进握手（下一阶段接入）。
- 版本号：`3.1.2-12/29-3k`。

## v3.1.2-12/28-3j（2026-12-28）

### 统一 fd 等待接口（消除 select FD_SETSIZE 越界风险）

- 新增跨平台 fd 等待接口（`src/common/nl_px_io.h`）：`nl_px_wait_fd()`、`nl_px_wait_two()`、`nl_px_wait_many()`，返回按位就绪掩码（`NL_PX_WANT_READ` / `NL_PX_WANT_WRITE`）；`timeout_ms == 0` 执行非阻塞 poll（修复初版直接返回 0 导致 MQTT 服务端空闲不处理就绪事件的问题）。
- 平台实现分离（遵循平台专属代码不入公共层）：POSIX 共享实现 `src/common/nl_px_wait_posix.inc.c` 走 `poll()`（无 fd 数值上限），由 `src/linux/nl_px_wait_linux.c`、`src/macos/nl_px_wait_macos.c` include；Windows `src/windows/nl_px_wait_windows.c` 走 `WSAPoll`（`n==0` 用 `Sleep` 纯等待）；`CMakeLists.txt` 按平台接入。
- 替换所有 `select()/FD_SET/FD_ISSET` 业务等待：`src/common/nl_px_tunnel.c`、`nl_px_h2.c`、`nl_px_local.c`、`src/http/netleaf_http_tls_{linux,macos,windows}.c`、`netleaf_https_session.c`、`src/linkagg/netleaf_linkagg_core.c`、`src/mqtt/netleaf_mqtt{,_tls,_server}.c`、`src/tls/netleaf_tls2.c`、`src/tls3/netleaf_tls3.c`、`src/windows/netleaf_windows.c`。
- `src/mqtt/netleaf_mqtt_server.c` 移除 `FD_SETSIZE 4096` 定义，快照 `ent.fd` 改 `intptr_t`，等待统一走 `nl_px_wait_many`。
- 新增 `test/test_px_wait.c`（`PxWaitTest`，17 项断言）：用 `fcntl(F_DUPFD)` 将 fd 抬高到 1100+（> FD_SETSIZE 1024）验证 `wait_fd/two/many` 读就绪、未就绪 `ready=0`、对端关闭就绪，以及零超时非阻塞探测。

### Linux 引擎管道化请求递归改迭代（修复 100 连续管道请求静默崩溃）

- 现象：单连接连续 100 个管道化请求在 auto 引擎下约 60+ 请求后静默崩溃（SIGSEGV 退出 139，无日志）。
- 根因：`src/linux/netleaf_linux.c` 的 `pr_parse_dispatch` 在 keep-alive 复用后对 hbuf 残留下一请求**递归调用自身**；每层栈帧含 `method[16]`、`path[4096]`、`proto[32]` 等约 4KB 局部数组，100 层递归超过引擎线程 512KB 栈导致栈溢出。
- 修复：拆为 `pr_parse_dispatch_once()` 返回“是否仍有残留需立即处理”，`pr_parse_dispatch()` 固定栈帧迭代循环处理（消除递归栈增长）；增加 `PR_PARSE_DISPATCH_MAX_ITERS`（4096）保护，超限打 WARN 日志（slot/待处理字节数）并保留缓冲，防止异常输入长期占用事件循环。
- 新增更多报错日志：首行/请求头超 8KB 未终结、请求行格式错误（slot/fd/字节数）、REST/本地响应发送失败（含 strerror）、本地响应 outbuf、代理缓冲区（hbuf_out/up_key）、请求缓冲（hbuf）、上游缓冲（up_buf）分配失败（含 slot/fd 及失败项）。
- 新增 `test/test_pipeline.c`（`PipelineTest`）：auto 引擎单连接写入 100 个 `GET /p HTTP/1.1`（3100 字节）并断言收到全部 100 个 `HTTP/1.1 200` 状态行；修复前 exit 139，修复后 3/3 PASS。

### 验证

- glibc `ctest` **21/21**（新增 `PxWaitTest`、`PipelineTest`）；musl `ctest` **21/21**。
- `bench_web auto A 4 3` 短时压测（4 客户端 3 秒）：glibc QPS 2535 / 错误 0 / RSS 1364KB；musl QPS 851 / 错误 0 / RSS 2872KB（环境为 Android proot，仅作兼容性观察）。
- Windows mingw 语法检查：`nl_px_wait_windows.c`、`netleaf_windows.c`、`netleaf_mqtt_server.c` 等通过（仅有既有 dllimport 告警）。
- 版本号：`3.1.2-12/28-3j`。

## v3.1.2-12/27-3i（2026-12-27）

### 服务端入口统一忽略 SIGPIPE（POSIX，防止对端断开导致进程退出）

- POSIX 平台在以下入口设置 `signal(SIGPIPE, SIG_IGN)`（只忽略该信号，不改动其他信号处理；Windows 无 SIGPIPE，不涉及）：
  - HTTP 服务端 `nl_http_server_start`（公共事件服务端实现经平台宏 `NLH_EV_IGNORE_SIGPIPE` 调用，覆盖明文事件/线程回退及 HTTPS TLS 写）与 `nl_http2_server_start`（Linux/macOS 平台）；
  - core WebSocket 服务端 `nl_ws_server_start`（Linux/macOS）；
  - LinkAgg `nl_lagg_start`（共用核心文件，POSIX 条件）；
  - IPC `nl_ipc_listen` / `nl_ipc_connect`（Linux/macOS）。
- 背景：引擎/legacy Web worker/MQTT 服务端此前已忽略 SIGPIPE，但对端半关闭或提前断开时，HTTP/HTTPS/WS/LinkAgg/IPC 写路径的 `send`/`write`（含 mbedtls 发送）仍可能触发 SIGPIPE 终止进程。
- 测试：`HttpEventTest` 先恢复 SIGPIPE 默认再启动服务端，断言启动后为 SIG_IGN（断言 55→**56**）；`HttpsWsTest` 的 core WS 段先恢复默认再启动，断言 SIG_IGN（36→**37**）；`LinkAggPullTest` 断言 `nl_lagg_start` 与 `nl_ipc_listen` 后 SIGPIPE 被忽略；全部通过。
- 版本号：`3.1.2-12/27-3i`。

## v3.1.2-12/27-3h（2026-12-27）

### LinkAgg 前端连接可选上限（资源保护）

- `src/linkagg/netleaf_linkagg_core.c` 的接入 accept 循环在完成客户端 socket 超时设置后检查环境变量 `NETLEAF_LINKAGG_MAX_CONNS`（正整数；未设置或 `<=0` 表示不限）：活跃连接数达到上限时直接回 `503 Service Unavailable` 并关闭连接，不触发 `on_connect`、不创建连接线程、请求不进入数据池。默认不限，保持原行为；为 LinkAgg 事件化之前的资源保护。
- 测试：`LinkAggPullTest` 新增连接上限用例：上限=1 时先建立并保持一个连接，再发起第二个请求；断言第二个连接收到 503，且 `nl_lagg_pull` 取不到请求（未进入数据池）；全部通过。
- 版本号：`3.1.2-12/27-3h`。

## v3.1.2-12/27-3g（2026-12-27）

### Web 引擎 TLS/H2C 隧道线程并发上限（可选资源保护）

- 三平台 Web 引擎（`src/linux/netleaf_linux.c`、`src/macos/netleaf_macos.c`、`src/windows/netleaf_windows.c`）在 TLS 上游隧道与 h2c 桥接线程创建前检查可选上限：环境变量 `NETLEAF_ENGINE_TLS_THREADS`（正整数；未设置或 `<=0` 表示不限）设置后，存活隧道线程数（TLS/H2C 共用计数）达到上限时新请求立即返回 `503 Service Unavailable`，不创建新线程。名额以 CAS 预留（Linux/macOS `__atomic_compare_exchange_n`，Windows `InterlockedCompareExchange`），避免并发检查-自增竞态；跨引擎迁移仍沿用既有计数转移。
- 默认不设上限、保持原行为；该上限是 TLS/H2C 隧道状态机事件化之前的资源保护，避免高并发 HTTPS 上游连接创建过多线程。
- 测试：`TlsMigrationTest` 新增“隧道线程上限”用例（7 项断言）：`nl_web_set_engine_threads(...,1)` 单引擎 + `NETLEAF_ENGINE_TLS_THREADS=1`，两个并发 `/slow` 请求中一个成功、另一个被 503 拒绝，且上游 handler 只被访问 1 次；断言 13→**20**，全部通过。
- 版本号：`3.1.2-12/27-3g`。

## v3.1.2-12/27-3f（2026-12-27）

### WebSocket 升级握手支持分片请求（修复 TLS2 构建下 WSS 101 失败）

- 三平台 WebSocket 服务端 `websocket_handshake`（`src/linux/optimize/netleaf_websocket_linux.c`、`src/macos/optimize/netleaf_websocket_macos.c`、`src/windows/optimize/netleaf_websocket_windows.c`）原实现假设一次 `recv` 即可拿到完整 HTTP 升级请求；现改为循环读取拼接到空行结束（`\r\n\r\n`，受 `BUFFER_SIZE-1` 上限约束）后再解析，修复 TCP/TLS 分片请求导致升级失败的问题（TLS2 本地构建下 mbedtls 将升级请求分片，core WS 的 WSS 升级用例此前失败）。
- 测试：`HttpsWsTest` 的 core WS WSS 升级改为分两段写入（间隔 50ms）验证服务端拼接分片，断言数保持 36；TLS2 本地构建 `HttpsWsTest` 由 35/36 变为 36/36。
- 本地 TLS2 构建说明：以临时 `pkgconfig/JoinPaths.cmake` 补桩（未提交）配置；修复后 TLS2 全量 `ctest` 19/19、MQTT over TLS 用例 164/164。
- 版本号：`3.1.2-12/27-3f`。

## v3.1.2-12/27-3e（2026-12-27）

### MQTT 服务端 TLS 数据收发非阻塞化（TLS2 构建本地验证）

- `nl_mqtt_server_tls_accept` 握手完成后不再把 TLS 会话切回阻塞（保持非阻塞）：事件循环对 TLS 客户端的读走 `nl_tls2_recv`（`WANT_*` → 暂无数据），发送经 `nl_mqtt_server_flush_out` 的 TLS 分支续发，慢 TLS 客户端不再阻塞事件循环。
- `nl_mqtt_server_tls_wait_handshake`（同步注入 API `nl_mqtt_server_handle_connection` 专用）在握手完成后将 TLS 会话切回阻塞，保持一次性同步处理语义。
- 测试：`MqttServerLoopbackTest` 新增 MQTT over TLS 回环用例（13 项断言，仅 TLS2 构建编译）：TLS 服务端启动并在独立线程运行事件循环推进客户端阻塞握手、QoS1 订阅/发布/内容校验、128KB 大负载发布不阻塞事件循环且客户端完整收到；TLS2 构建断言 151→**164**。
- 本地验证环境说明：本机 mbedtls 2.x 缺 `pkgconfig/JoinPaths.cmake`，`BUILD_TLS=ON` 无法配置；本轮以临时补桩（未提交）在 `/tmp/build-tls2` 完成 TLS2 构建并运行测试。已知 TLS2 构建下 `HttpsWsTest` 的 core WS WSS 升级用例仍有 1 项失败（TLS3 构建通过），属 TLS2 既有差异，未在本轮处理。
- 版本号：`3.1.2-12/27-3e`。

## v3.1.2-12/27-3d（2026-12-27）

### HTTPS 客户端非阻塞收发等待（单次读写超时与请求总时限对 TLS 生效）

- `nlh_client_connect` 在 TLS 握手成功后调用 `NL_HTTPS_TLS_set_nonblocking(tls_ctx, 1)`；`nlh_client_send/recv` 改为带显式超时预算：TLS 使用非阻塞 TLS 会话循环 + `NL_HTTPS_WAIT_READABLE`/`NL_HTTPS_WAIT_WRITABLE` 等待（受单次超时与总预算约束），明文仍走阻塞 send/recv（`SO_SNDTIMEO`/`SO_RCVTIMEO`）；`nlh_client_read/write` 的等待上限为连接时设定的读写超时（默认 30 秒）。
- 请求流程统一在发送与读取前按 `min(剩余总时限预算, 单次读写超时)` 切片（`nlh_client_slice_ms`）；请求总时限现在也约束发送请求体阶段。
- 三平台 TLS 适配文件新增 `NL_HTTPS_WAIT_READABLE`（`select` 可读等待）；等待宏命名与既有 `NL_HTTPS_WAIT_WRITABLE` 对齐。
- 测试：`HttpsWsTest` 新增 `/slow` 慢响应用例（服务端处理时 sleep 800ms，3 项断言）：`NETLEAF_HTTP_CLIENT_TIMEOUT_MS=200` 下 TLS 请求返回负值且耗时 <2 秒；断言 33→**36**；测试进程忽略 SIGPIPE 以免服务端向已关闭连接写响应时终止测试。
- 版本号：`3.1.2-12/27-3d`。

## v3.1.2-12/27-3c（2026-12-27）

### HTTP 客户端请求总时限与截断响应失败语义

- `nlh_client_request` 增加请求总时限（默认 60 秒，可用 `NETLEAF_HTTP_CLIENT_TOTAL_TIMEOUT_MS` 以毫秒覆盖，`<=0` 表示不限制总时长）：响应读取循环每轮以 `min(剩余预算, 单次读写超时)` 调整 socket 的 `SO_RCVTIMEO`，慢速滴流服务端不再能让请求无限拖长。
- 修正读取错误语义：`recv` 返回 `<0`（超时/错误）时即使已收到部分响应也返回 `NL_HTTP_TLS_UNAVAILABLE` 负值，不再把截断响应当作完整响应返回 200；`struct nl_http_client` 记录连接时确定的单次 IO 超时用于预算切片。
- 配套修复：tls2/tls3 的 `recv` 在收到对端 `close_notify` 时改为返回 0（EOF），不再返回负的读错误码；HTTPS 客户端读错误判失败后不再把正常 TLS 关闭误判为失败。
- 测试：`HttpEventTest` 新增“慢速滴流服务端”用例（4 项断言）：本地服务端先回状态行/头、每 100ms 发 1 字节；设单次超时 300ms、总时限 600ms，断言请求在 3 秒内以负值失败（部分响应不被当 200）；断言 51→**55**，全部通过。
- 版本号：`3.1.2-12/27-3c`。

## v3.1.2-12/27-3b（2026-12-27）

### HTTP 客户端读写超时与空响应错误语义

- `nlh_client_connect`（`src/http/netleaf_http_tls_common.inc.c`）连接成功后为 socket 设置 `SO_RCVTIMEO`/`SO_SNDTIMEO`：默认 30 秒，可用环境变量 `NETLEAF_HTTP_CLIENT_TIMEOUT_MS`（毫秒）覆盖，防止服务端接受连接但不响应时调用方无限阻塞。平台原语经三个 `netleaf_http_tls_*.c` 的 `NLH_HTTPS_SET_IO_TIMEOUT` 宏提供（POSIX `struct timeval` / Windows `DWORD`）。
- `nlh_client_request` 修正空响应语义：未读到任何响应字节（对端立即关闭或读超时）时返回 `NL_HTTP_TLS_UNAVAILABLE` 负值，不再把空响应当作 200。
- 测试：`HttpEventTest` 新增“静默服务端读超时”用例（4 项断言）：`listen` 但不 accept 的端口在 `NETLEAF_HTTP_CLIENT_TIMEOUT_MS=300` 下请求在 3 秒内以负值失败；断言 47→**51**，全部通过。
- 版本号：`3.1.2-12/27-3b`。

## v3.1.2-12/27-3a（2026-12-27）

### 版本号序列切换至 3a

- 版本号由 `3.1.2-12/27-2k` 切换为 `3.1.2-12/27-3a`（`CMakeLists.txt`、`include/netleaf.h`）；无功能改动。

## v3.1.2-12/27-2k（2026-12-27）

### 通用日志 nl_log 输出与配置读取无锁化

- 输出路径：`nl__emit` 与访问日志异步批量写线程的 stderr 输出由 `fwrite(stderr)` 改为 `nl__fd_write(2, ...)`（直接 fd write，不再经过 stdio 锁；与文件 sink 共用写出原语，保持一次 write 语义与字节内容不变）；callback 仍在无锁快照之外调用，回调内再次记日志不会死锁。
- 配置读取：`g_level`、`g_debug_mode` 改为 `__atomic_*` 读写（`nl_log_set_level/get_level`、`nl_debug_enable/is_enabled`、`nl_log_acc/acc_line` 与 `nl__emit` 判定）；回调配置 `g_callback/g_callback_ud` 通过 seqlock 发布（写者串行 + 奇偶序号，读者校验后使用快照，无需取锁，并发设置回调时仅短暂 yield 重试）。
- 测试：`LogSystemTest` 新增 POSIX 并发用例：4 个工作线程各记录 3000 条 ERROR，主线程交替切换级别（WARN/ERROR）与两个回调 500 次，断言 12000 条全部送达且无丢失；全部通过。
- 版本号：`3.1.2-12/27-2k`。

## v3.1.2-12/27-2j（2026-12-27）

### Windows 明文 HTTP 服务端接入公共事件实现（opt-in），公共事件 include 完成跨平台宏化

- `src/http/netleaf_http_event_common.inc.c` 进一步宏化：连接/监听 fd 类型（`NLH_EV_FD_T`）、有效性（`NLH_EV_FD_VALID/INVALID`）、`accept` 长度类型、读写（`NLH_EV_READ/SEND`）、错误判定（`NLH_EV_WOULDBLOCK/INTR`）、关闭/`shutdown`/非阻塞/`setsockopt`/睡眠（`NLH_EV_CLOSE/SHUTDOWN/SET_NONBLOCK/SETSOCKOPT/SLEEP_MS`）与线程原语（`NLH_EV_THREAD_FN/RET/START/JOIN`）；Linux/macOS 在各自平台文件中提供 POSIX 语义宏，行为不变。
- Windows 平台文件 `src/windows/optimize/netleaf_http_windows.c` 增加 winsock/`CreateThread` 语义的对应宏（`SOCKET`、`ioctlsocket`、`recv/send`、`WSAGetLastError` 判定、`closesocket`、`shutdown(SD_BOTH)`、`Sleep`、`CreateThread/WaitForSingleObject`），并包含公共事件实现（`#include "http/netleaf_http_event_common.inc.c"`）；事件路径默认关闭（`NLH_EV_PLAIN_DEFAULT_ON=0`，reactor 的 WSAPoll 后端未实机验证），设置 `NETLEAF_HTTP_EVENT=1` 启用明文事件路径，TLS 事件路径仍需 `NETLEAF_HTTP_EVENT_TLS=1`。
- Windows 原 `nl_http_server_create/destroy/start/stop` 与 setter/attach 生命周期改由公共实现提供；`server_thread` 每连接线程回退路径保留。
- 验证：glibc/musl `ctest` **19/19**（`HttpEventTest` 47/47）；Windows（mingw）与 macOS（clang 桩头）语法检查通过（均未实机）。
- 版本号：`3.1.2-12/27-2j`。

## v3.1.2-12/27-2i（2026-12-27）

### HTTP 服务端事件驱动实现提取为公共 include，macOS 明文 HTTP 服务端可复用事件路径（opt-in）

- 新增 `src/http/netleaf_http_event_common.inc.c`：把原 Linux HTTP 优化层中的事件驱动服务端（reactor 连接管理、H1/H2 增量状态机推进、TLS 非阻塞握手、`nl_http_server_create/destroy/start/stop` 及各 setter/attach 生命周期）提取为平台无关文本 include；平台差异经 `NLH_EV_PLAIN_DEFAULT_ON`、`NLH_EV_ACCEPT_NB`、`NLH_EV_SEND` 宏抹平。
- Linux 保持原行为（`NLH_EV_PLAIN_DEFAULT_ON=1`，明文默认事件路径；TLS 仍由 `NETLEAF_HTTP_EVENT_TLS` 显式开启）。macOS 复用同一实现（`NLH_EV_PLAIN_DEFAULT_ON=0`，默认仍走每连接线程，设置 `NETLEAF_HTTP_EVENT=1` 启用明文事件路径；TLS 事件路径同样需 `NETLEAF_HTTP_EVENT_TLS=1`）；macOS 的 accept 宏用 `accept` + `fcntl(O_NONBLOCK)` + `FD_CLOEXEC` + `SO_NOSIGPIPE` 替代 Linux 的 `accept4`/`MSG_NOSIGNAL`。
- Windows 仍为每连接线程路径（未接入，待后续适配）。
- 验证：glibc/musl `ctest` **19/19**（`HttpEventTest` 47/47、`HttpsWsTest` 33/33 回归通过）；macOS clang 桩头语法检查通过（未实机验证）。
- 版本号：`3.1.2-12/27-2i`。

## v3.1.2-12/27-2h（2026-12-27）

### 裸 socket 客户端封装限时非阻塞连接（nl_client_connect）

- Linux/macOS/Windows 的 `nl_client_connect`（`src/linux/netleaf_linux.c`、`src/macos/netleaf_macos.c`、`src/windows/netleaf_windows.c`）改用 `getaddrinfo`（AF_INET，支持域名解析）+ 5 秒限时非阻塞 `connect`：非阻塞 connect 后 POSIX 以 `poll(POLLOUT)` / Windows 以 `select` 等待可写，并用 `getsockopt(SO_ERROR)` 判定结果，结束后恢复原阻塞标志（后续 `nl_client_send/recv` 语义不变）；仅连接成功才置 `connected=1`（原实现把 EINPROGRESS 也视为已连接）。
- 测试：`AllModulesTest`（`test/test_all.c`）新增 POSIX 裸客户端用例（9 项断言）：本地监听 + `nl_client_connect`/`nl_client_send` 字节往返、已关闭端口快速失败（<1.5s）、不可达地址限时返回（<7.5s）；全部通过。
- 版本号：`3.1.2-12/27-2h`。

## v3.1.2-12/27-2g（2026-12-27）

### HTTP 客户端 wrapper 限时非阻塞连接

- `nl_http_client_connect`（`src/http/netleaf_http_tls_common.inc.c`，netleaf_https 扩展）改为限时（5 秒预算）非阻塞连接：`getaddrinfo` 改为 `AF_UNSPEC`（支持域名与 IPv4/IPv6，原仅 AF_INET 且只取首个候选）；逐候选 `socket` + 非阻塞 `connect`，`EINPROGRESS` 时以 `select` 等待可写并用 `SO_ERROR` 判定结果；成功后恢复阻塞态（后续 TLS 握手与阻塞收发语义不变）。
- 平台适配：Linux/macOS/Windows 的 `netleaf_http_tls_*.c` 增加 `NL_HTTPS_SET_NONBLOCK`、`NL_HTTPS_CONNECT_PENDING`、`NL_HTTPS_NOW_MS`、`NL_HTTPS_WAIT_WRITABLE` 平台宏（POSIX `fcntl`+`select`+`getsockopt` / Windows `ioctlsocket`+`select`+`getsockopt`），公共 `.inc.c` 内不出现平台 `#ifdef`。
- 测试：`HttpEventTest` 新增 HTTP 客户端用例（10 项断言）：另起明文 HTTP 服务验证 `127.0.0.1` 连接与 `GET /` 返回 200、`localhost` 域名连接成功、已关闭端口快速失败（<1s）、不可达地址限时返回（<7s）；断言 37→**47**，通过；`HttpsWsTest` 等既有 HTTP 客户端调用方全量回归通过。
- 版本号：`3.1.2-12/27-2g`。

## v3.1.2-12/27-2f（2026-12-27）

### MQTT 服务端周期落盘后台化（事件循环不写文件）

- `nl_mqtt_server_start` 为启用落盘且 `session_save_interval_sec > 0` 的服务端创建后台落盘线程（POSIX pthread 256KB 栈 / Windows `CreateThread`，20ms 轮询请求标志）：到间隔时 `nl_mqtt_server_poll` 只原子置 `save_requested` 并刷新 `last_save_ms`，不再在事件循环线程调用 `nl_mqtt_server_save_sessions`；后台线程以 `trylock` 获取 API 锁后执行落盘（拿不到锁则保留请求下轮重试，避免与事件循环/回调内 stop 互等）。线程创建失败仅 WARN 并回退原有同步落盘。
- `nl_mqtt_server_stop` 在加锁前先置停止标志并 join 落盘线程（线程只做 trylock，不会与持锁调用方死锁），随后照常断开客户端/compact/释放存储锁；`nl_mqtt_server_destroy` 兜底停止可能残留的落盘线程。显式 `nl_mqtt_server_save_sessions` 仍同步执行。
- 回归测试：`MqttServerLoopbackTest` 新增“服务端周期落盘”用例（6 项断言）：不调用 stop、驱动事件循环约 1.5 秒后落盘文件已由后台线程写出，随后 stop 返回 0 且等待线程退出耗时 <3s；断言总数 145→**151**，全部通过。
- 版本号：`3.1.2-12/27-2f`。

## v3.1.2-12/27-2e（2026-12-27）

### MQTT 客户端 wrapper 限时非阻塞连接与收发处理

- `nl_mqtt_connect`（`src/mqtt/netleaf_mqtt.c`）改用新增的 `nl_mqtt_client_dial` 限时（5 秒）非阻塞连接：`getaddrinfo` 支持域名与 IPv4/IPv6（修复原 `inet_addr` 仅支持 IPv4 字面量），多候选地址按剩余预算依次尝试，`connect` 后以 `select` 可写与 `SO_ERROR` 判定结果；成功返回的 socket 保持非阻塞态。连接失败仍在调用返回前确定（返回 -1），API 语义不变。
- 收发去阻塞：`nl_mqtt_send_output` 把非阻塞 `EAGAIN` 视为“待下次 maintain 重试”（返回 0，不再报错）；`nl_mqtt_handle_incoming` 的 EAGAIN 判断改为跨平台宏（POSIX errno / Windows `WSAGetLastError`）；TLS 握手期间临时恢复阻塞、握手完成后切回非阻塞（TLS 分支未在本机构建）。
- 回归测试：`MqttServerLoopbackTest` 新增“客户端连接”用例（12 项断言）：`localhost` 域名连接（优先解析到 `::1` 时回退 IPv4）成功、已关闭端口快速失败（<1s）、不可达地址限时返回（<7s）；断言总数 133→**145**，全部通过。
- 版本号：`3.1.2-12/27-2e`。

## v3.1.2-12/27-2d（2026-12-27）

### Web 引擎迁移队列无锁化（nl_mpmc_ring 批次环）

- Linux/macOS 引擎的线程内连接迁移队列由自旋锁保护的 `mig_head` 单链表改为无锁批次环 `mig_ring`（`nl_mpmc_ring`，容量 512）：源引擎在安全点把一批导出项封成 `pr_mig_batch_t`（项链表 + pending/skipped/src_failed/t0_ms 账目）一次 `nl_ring_push` 入目标环；目标引擎在安全点与启动自检以 `nl_ring_pop` 消费整批导入并打迁移完成日志，账目语义保持不变。
- 环满/批次分配失败（源侧已摘槽、摘事件）：按导入失败处理，关闭 fd、释放随项转移的缓冲与 TLS 句柄，记 ERROR 并打迁移完成日志（moved=0）；引擎退出时先弹出清空所有批次再销毁环。
- 回归：`WebEngineTest` 154 项、`TlsMigrationTest` 13 项（含 TLS 隧道槽迁移日志断言）通过；glibc 与 musl `ctest` **19/19**。

### 懒加载模块状态表无锁化（Linux/macOS/Windows）

- `netleaf_lazy_*` 三平台实现的 `g_lazy_enabled`、`g_loaded_modules`、`g_enabled_modules`、`g_module_status[]`、`g_thread_count` 改为 `__atomic_*` 读写：`nl_lazy_is_enabled`、`nl_lazy_is_module_loaded`、`nl_lazy_get_module_status`、`nl_lazy_get_thread_count`、`preload` 首查与 `load_*_module` 快路径均无锁；`g_lazy_mutex` 仅保留给加载/卸载状态转换与 `clear_all_cache` 慢路径。
- 验证：`test_all`（含懒加载断言）ALL TESTS PASSED；glibc 与 musl 构建通过；Windows mingw 语法检查与 macOS clang 语法检查通过。
- 版本号：`3.1.2-12/27-2d`。

## v3.1.2-12/27-2c（2026-12-27）

### MQTT 服务端 TLS 握手非阻塞化

- `src/mqtt/netleaf_mqtt_server.c`：服务端 TLS 握手（`nl_mqtt_server_tls_accept`）由阻塞等待改为非阻塞推进：创建 tls2 上下文并 `nl_tls2_set_nonblocking(tls, 1)`，每步 `nl_tls2_handshake_ex(tls, sock, 0)`；返回 `NL_TLS2_WANT_READ/WANT_WRITE` 时记录客户端 `tls_handshaking/tls_want_write` 并返回“进行中”，`nl_mqtt_server_poll` 对握手中的连接按其读写关注监听，并在处理连接前推进握手；握手完成后恢复 `nl_tls2_set_nonblocking(tls, 0)`（TLS 收发保持原有阻塞会话语义，慢 TLS 客户端问题留待后续）。
- 握手超时按 `tls_handshake_timeout_sec` 语义：>0 时记录截止时间并在事件循环中到期断开；<=0 表示不设超时（原实现把 0 传给阻塞握手，会在首个 WANT 立即判超时，与配置注释不符，本次一并修正）。
- `nl_mqtt_server_handle_connection`（外部注入连接的一次性处理 API）内部改用新增的 `nl_mqtt_server_tls_wait_handshake` 同步等待握手完成，保持该 API 语义。
- 同时修正 MQTT TLS 代码中旧的返回码名 `nl_tls2_OK` → `NL_TLS2_OK`（原 TLS 代码路径在启用 `BUILD_TLS` 时无法编译通过）。
- 未实机运行验证：本机 `third-party/mbedtls`（2.x）缺少 `pkgconfig/JoinPaths.cmake`，`BUILD_TLS=ON` 配置失败，无法构建 tls2 与运行 TLS 用例；已启用 `-DNL_MQTT_SERVER_TLS_ENABLE` 对 Linux gcc 与 Windows mingw 做语法检查（无错误）。
- 版本号：`3.1.2-12/27-2c`。

## v3.1.2-12/27-2b（2026-12-27）

### MQTT 服务端事件循环去阻塞（poll 等待不持锁 + 非阻塞写队列）

- **poll 等待移出全局 API 锁**（`src/mqtt/netleaf_mqtt_server.c`）：`nl_mqtt_server_poll` 先在锁内复制本轮关注的 (fd, 客户端 id, 写关注) 快照，锁外执行 `poll`/`select` 等待，返回后再加锁处理事件；等待期间其它线程的 `nl_mqtt_server_publish` / `nl_mqtt_server_stop` / `disconnect_client` 不再被等待阻塞（原实现整轮持锁，外部调用最坏等待 timeout 加事件处理时间）。等待返回后按快照的 (客户端 id, fd) 匹配当前连接表，已断开/复用的连接不会误处理；`nl_mqtt_server_run` 被其它线程 stop 时返回 0 而不是错误码。poll 工作区由 `server->pollfds` 缓存改为本轮局部快照（栈上 64 项，超出堆分配）。
- **非阻塞客户端与每连接写队列**：裸 TCP 客户端 accept 后设非阻塞；`send_all` 优先直接写出，遇 `EAGAIN` 或已有排队时把剩余报文按序追加到该连接的 `out_buf`（上限 4MB，超限断开），`poll` 对有待发数据的连接监听 `POLLOUT` 并在就绪时续发；慢客户端不再阻塞事件循环中的其它连接。`recv` 遇 `EAGAIN` 返回“暂无数据”（不再误判断开）。TLS 客户端保持原有阻塞会话语义（`tls2` 非阻塞握手与发送未纳入本轮）。
- **回归测试**：`test_mqtt_server_loopback.c` 新增两组用例：
  1. 事件循环线程 `nl_mqtt_server_poll(1200ms)` 等待期间，另一线程 `publish` 与 `stop` 均在 400ms 内返回（修复前会被等待阻塞）；
  2. 慢客户端（4KB 接收缓冲、订阅后不读）在线时发布 256KB 负载不阻塞（<1s），正常订阅客户端仍收到完整消息（服务端写队列 + POLLOUT 续发）。
  断言总数 113→**133**，全部通过；glibc 与 musl `ctest` **19/19**。
- **未覆盖 / 遗留**：MQTT 服务端 TLS 握手仍为阻塞握手；会话周期落盘仍在事件循环锁内同步写；`nl_mqtt_server_destroy` 与并发 `poll` 的并发调用要求先停止事件循环（原有约束）；LinkAgg / IPC / 懒加载后续阶段处理。
- **版本号**：`3.1.2-12/27-2b`。

## v3.1.2-12/26-2a（2026-12-26）

### 公共限时建连与 H2 桥接建连超时（POSIX）

- `nl_px_connect_timeout`（`src/common/nl_proxy_core.c`）不再使用阻塞 `connect`：解析后逐候选地址 `socket(O_NONBLOCK)` + 非阻塞 `connect`，`EINPROGRESS` 时以 `poll(POLLOUT)` 按总预算限时等待，成功后恢复阻塞态并保留 5 秒收发超时；全部失败返回 -1。Windows 仍由平台实现。
- Linux H2 桥接的本地连接回调 `pr_local_connect_linux` 改用该限时接口（原先自行阻塞 connect），流式 worker 线程不再被不可达上游无限阻塞。

### macOS 引擎：域名异步解析与非阻塞建连

- `src/macos/netleaf_macos.c` 与 Linux 引擎对齐：数字地址走 `inet_pton` 快路径直接非阻塞 `connect`；域名由每引擎一个解析线程完成 `getaddrinfo` + 非阻塞 `connect`，结果经唤醒管道回投。
- 新增等待阶段（`pr_phase`）：反代/CONNECT 的解析中与连接中，槽位暂停客户端读；连接完成以 `SO_ERROR` 收口，成功后恢复客户端事件并走既有反代 / CONNECT 隧道流程；5 秒超时由空闲扫描判定并回 502；槽位回收/复用由 `pr_conn_id` 与阶段校验丢弃迟到结果。
- 引擎创建/销毁同步管理解析线程与任务队列；解析线程不可用时回退同步解析。未在 macOS 实机验证，仅做 clang 语法检查。

### Windows IOCP 引擎：域名异步解析与 ConnectEx CONNECT

- `src/windows/netleaf_windows.c`：新增每引擎解析线程（`pr_dns_job`/`pr_dns_thread_main`/`pr_dns_submit`），任务结果通过 `PostQueuedCompletionStatus(IOCP_DNS_KEY)` 回投完成处理线程；数字地址经 `pr_win_fast_addr` + `nl_proxy_start_connectex_addr` 直接投递 ConnectEx。
- CONNECT 隧道改用 ConnectEx（`IOCP_EV_CONNECT_TUNNEL_CONNECT`），与反代共用建连成功收口：回 200、转发头后残留、进入隧道泵；ConnectEx 不可用或投递失败时回退同步 `pr_connect_direct`。
- `pr_phase` 标记解析/连接中阶段，空闲扫描按 5 秒预算超时回 502；`pr_conn_id` 递增与阶段校验丢弃迟到完成事件；引擎销毁时停止并 join 解析线程、释放任务队列。未在 Windows 实机验证，以 mingw 交叉语法检查。

### 修复：多候选地址与非阻塞建连收口

- Linux/macOS `pr_nb_connect` 在 `EINPROGRESS` 后先做短 `poll` 探测：快速失败（如 `localhost` 优先解析到 `::1` 而目标仅监听 IPv4 时被 RST）则继续尝试下一候选地址，短窗未决才交引擎 CONNECTING 等待；避免可用 IPv4 候选被忽略而错误回 502。
- Linux `pr_proxy_connect_finish` 按是否已注册 epoll 区分 ADD/MOD：解析线程直接连上（RESOLVING 完成）时上游 fd 尚未注册，原固定 MOD 导致上游响应永远不被监听；修复后域名反代恢复响应转发。

### 测试与验证

- `WebEngineTest` 154 项断言全部通过（glibc、musl 各 19/19）；域名反代与域名 CONNECT 用例覆盖上述修复路径。
- Linux H2 桥接、macOS、Windows 的限时/异步路径未做本机实机验证（Linux 回归全量覆盖其余套件）。
- 版本号 `3.1.2-12/26-2a`。

## v3.1.2-12/26-1f（2026-12-26）

### Linux 引擎域名异步解析（解析线程 + 唤醒管道回投）

- **数字地址快路径**（`src/linux/netleaf_linux.c`）：新增 `pr_nb_connect_addr` 与 `pr_nb_connect_fast`，先以 `inet_pton` 判定 IPv4 / IPv6（含 `[::1]` 去括号形式）直接发起非阻塞连接；非数字字面量返回待解析标记。`pr_nb_connect` 改为解析后对候选地址循环调用地址版 helper，行为不变。
- **每引擎一个解析线程**：域名形式的反代上游与 CONNECT 目标不再在引擎事件循环线程内调用 `getaddrinfo`。任务结构 `pr_dns_job` 记录 host/port/回退标志/槽位，经互斥量与条件变量组成的待解析队列交给解析线程；线程完成「解析 + 非阻塞 connect」后把结果挂入完成队列并写 `wake_pipe` 唤醒引擎。
- **槽位挂起与结果应用**：等待期间槽位处于新增的 `PR_PHASE_PROXY_RESOLVING` / `PR_PHASE_CONNECT_RESOLVING` 阶段，客户端 fd 仅保留 `EPOLLRDHUP`。引擎在 `wake_pipe` 事件中排空完成队列并应用结果：立即连上则恢复客户端读并走原反代 / CONNECT 后续；`EINPROGRESS` 则注册上游 `EPOLLOUT` 转入第132轮 CONNECTING 流程；失败回 502。槽位提前回收时清空 `pr_dns_req[idx]`，迟到的任务按指针不匹配丢弃并关闭其 fd。
- **超时与容错**：解析阶段与建连阶段共用 5 秒预算（每秒扫描按 `pr_last_active_ms` 判定，超时回 502）。解析线程创建失败仅记 WARN，域名请求回退为引擎线程内同步解析。引擎拆卸时在关闭 `wake_pipe` 前置停止标志、广播唤醒、join 线程，再释放队列与完成队列中剩余任务并销毁互斥量/条件变量。
- **不变项**：连接池复用快路径、legacy worker 路径、H2 桥接线程、macOS/Windows 引擎路径不变。
- **回归测试**：`WebEngineTest` 新增 Linux 用例 s（`case_dns_async_proxy`，16 项断言）：域名反代 200 与上游 body、域名 CONNECT 隧道 200 与裸字节 echo、解析后连接失败快速 502、域名挂起期间本地请求 <1.5s 成功、约 5s 后超时 502；断言总数 138→**154**；glibc 与 musl `ctest` **19/19** 通过。
- **版本号**：`3.1.2-12/26-1f`。

## v3.1.2-12/25-1e（2026-12-25）

### Linux 数据驱动引擎上游连接非阻塞化

- **非阻塞建连**（`src/linux/netleaf_linux.c`）：引擎事件循环内的阻塞 `connect`（`nl_proxy_connect_upstream` / `nl_px_connect_timeout`，最长 5 秒且期间整个引擎停摆）改为 `socket(O_NONBLOCK)` 发起连接。立即连上或连接池命中保持原同步后续；返回 `EINPROGRESS` 时槽位进入 `PROXY_CONNECTING` / `CONNECT_CONNECTING` 阶段，客户端 fd 暂停读（只留 `EPOLLRDHUP`，后续请求字节留在内核缓冲），上游 fd 注册 `EPOLLOUT`。
- **完成与失败处理**：上游可写事件到达后以 `getsockopt(SO_ERROR)` 判定结果，成功恢复客户端读并继续原后续（构造上游请求与首包 body、首包发送、HTTPS 契约检查与 TLS 隧道移交、CONNECT 回 200 与头后残留转发）；上游 fd 已注册时后续改挂 `EPOLLIN`，HTTPS 移交隧道线程前先摘除引擎 epoll 注册。失败回 502 并回收两端。CONNECTING 阶段事件在通用 HUP/ERR 分支之前处理，避免上游连接失败被静默断开吞掉。
- **连接超时**：每秒空闲扫描对 CONNECTING 槽位按 `pr_last_active_ms` 判定 5 秒超时，回 502 并回收槽位（超时精度受 1 秒扫描周期约束）。
- **不变项**：连接池复用快路径、legacy worker 线程路径（`nl_proxy_connect_upstream`）、H2 桥接线程内 `pr_local_connect_linux`、macOS/Windows 引擎路径不变；`getaddrinfo` 仍在引擎线程同步执行（列入遗留）。
- **回归测试**：`WebEngineTest` 新增 Linux 用例（以占满 accept 队列的本地监听制造挂起上游，验证挂起期间同引擎本地请求仍在 1.5s 内成功、约 5–6s 超时回 502、上游拒绝连接快速回 502），断言 131→**138**；现有反代、目录转发、WS 代理、CONNECT 用例均走异步建连路径通过；Linux glibc 与 musl `ctest` **19/19** 通过。
- **版本号**：`3.1.2-12/25-1e`。

## v3.1.2-12/25-1d（2026-12-25）

### 通用日志文件 sink 写入去锁（O_APPEND 直写 + 轮转串行）

- **文件 sink 改为裸 fd 直写**（`src/common/nl_logsys.c`）：`FILE* g_file` 替换为以追加方式打开的 fd（POSIX `open(O_WRONLY|O_CREAT|O_APPEND|O_CLOEXEC)`，Windows `_open(_O_APPEND|_O_BINARY)`），写出改为 `write()`/`_write()` 单次系统调用。无用户态缓冲，保留逐行 `fflush` 原有的“崩溃不丢”语义；O_APPEND 下多线程并发追加由内核保证整行写入不交错。
- **写出热路径不取锁**：写者只做一次 `g_inflight` 原子增/减与 `g_fd` 复核，`g_written` 原子累加；`g_lock` 仅用于轮转与开关文件。阈值判定在轮转函数内复检，其它线程已完成轮转时不再重复滚动。
- **轮转期间不丢行**：轮转者持 `g_lock` 把 `g_fd` 置 -1，等待 `g_inflight` 归零后关闭旧 fd，再执行改名链并打开新 fd；窗口内写者短暂让出重试直至新 fd 发布。新文件打开失败时后续写直接返回，与原 `g_file==NULL` 行为一致。
- **语义保持**：`nl_log_set_file` 的路径、阈值、保留数、以已有文件大小为起点及返回码不变；改名链（Windows 先 remove 再 rename）不变；callback 独立于文件 sink、文件不输出 ANSI 颜色不变；访问日志异步通道与 stderr 路径不变。
- **回归测试**：`LogSystemTest`、`LegacyAccessLogIsolationTest` 通过；Linux glibc 与 musl `ctest` **19/19** 通过；8 线程 × 3000 行直写压测 24000 行无缺失无交错，8 线程 × 3000 行（16KB、keep=2）并发轮转压测无死锁，当前文件大小与 `.1/.2` 轮转链符合预期；mingw 语法检查仅余两条与本次无关的既有告警。
- **版本号**：`3.1.2-12/25-1d`。

## v3.1.2-12/23-1c（2026-12-23）

### 访问日志异步通道改为无锁双环（nl_mpmc_ring 复用）

- **无锁双环入队**（`src/common/nl_logsys.c`）：访问日志（`nl_log_acc` / `nl_log_acc_line`）生产侧格式化完成后，经基于 `nl_mpmc_ring` 的**数据环 + 空闲槽环**交给后台线程批量写出：生产者从空闲环取槽、写内容、发布到数据环；后台 drain（或 `nl_log_flush`）从数据环取槽、按 16KB 批量写 stderr/文件后归还空闲槽。槽对象（4096 × 240B）启动时一次性分配，热路径**不取锁、不 malloc**。原互斥量保护的环形槽队列（`g_acc_head/tail`）移除。
- **语义保持**：空闲槽耗尽（等效满环）时原子累加丢弃计数，drain 后以 ERROR 汇总报出；超长行（>240B）仍按既有语义同步写；callback 模式同步分发、级别过滤、文件 sink/轮转不变。
- **唤醒与生命周期**：唤醒仍节流到 1ms，但改为 32 位原子 CAS（只有胜出的生产者调用 `pthread_cond_signal`/`WakeAllConditionVariable`，后台线程 5ms 条件变量超时兜底）；锁仅用于首次启动、后台等待与 fork 子进程重置，不再保护环数据。懒启动幂等；fork 子进程销毁继承的双环并标记懒重启（槽池保留），下次入队时重建，保持“环内容归父进程”语义。
- **回归测试**：`LogSystemTest` 与 `LegacyAccessLogIsolationTest`（4 worker × 16 客户端 × 8 请求，188 行访问日志逐行校验）通过；Linux glibc 与 musl `ctest` **19/19** 通过。

### 非阻塞 TLS 传输适配与 HTTPS/WSS 事件路径（Linux，可选开启）

- **非阻塞 TLS 操作表**（`src/http/netleaf_http_internal.h`）：`nl_http_tls_ops_t` 追加可选的非阻塞回调 `start_nb` / `handshake_nb` / `alpn_nb` / `recv_nb` / `send_nb` / `close_nb`，并定义 `NL_HTTP_TLS_WANT_READ/WRITE` 返回码（与 tls2/tls3 的 `WANT_*` 对齐）。未提供这些回调的操作表（如 macOS/Windows 当前实现）不受影响，仍走每连接线程路径。
- **https 扩展的非阻塞实现**（`src/http/netleaf_http_tls_common.inc.c`）：新增 `nlh_tls_nb_*` 包装 tls2/tls3 的非阻塞模式（`set_nonblocking(1)` + `handshake_ex(...,0)` 增量推进，`recv/send` 返回 `WANT_READ/WANT_WRITE`），并填入 `g_nlh_tls_ops`；`src/http/nl_http_tls_backend.h` 补齐 `NL_HTTPS_TLS_set_nonblocking` / `WANT_READ` / `WANT_WRITE` 别名。
- **Linux HTTPS/WSS 事件路径**（`src/linux/optimize/netleaf_http_linux.c`）：当 TLS 操作表提供非阻塞回调**且**设置环境变量 `NETLEAF_HTTP_EVENT_TLS=1` 时，监听 fd 与 TLS 连接注册到 reactor：accept 后 `start_nb` 建会话，事件回调推进 `handshake_nb` 并按 `WANT_READ/WANT_WRITE` 切换读写关注，握手完成后按 ALPN 选 H1 或 H2 增量状态机，数据收发经 `recv_nb/send_nb`，关闭调用 `close_nb`，全部在 owner 线程完成。
- **为什么默认关闭**：事件路径下同步 handler 在 owner 线程执行，长时间阻塞的 handler 会阻塞该监听上其余连接。现有 `TlsMigrationTest` 的慢响应上游依赖每连接线程的并发 handler 语义，默认开启会导致其迁移窗口错过，因此 TLS 事件路径设为 opt-in；默认仍走原每连接线程路径，行为不变。
- **回归测试**：`HttpsWsTest` 在进程内显式开启 `NETLEAF_HTTP_EVENT_TLS`，验证 HTTPS（含 H2）与 WSS/101 在事件 TLS 路径下通过（33 项断言）；`TlsMigrationTest` 在默认路径下 13 项断言恢复通过；Linux glibc 与 musl `ctest` **19/19** 通过。
- **关闭顺序修正**：事件连接在 `ev_conn_close` 中先释放 H1/H2 状态机（WS `on_close` 在此触发）再销毁 TLS 会话并关闭 fd，保证对端收到回帧/close_notify/EOF 时 `on_close` 已经执行；同时 `HttpsWsTest` 的 CLOSE 断言改为轮询等待计数器到位。修复了 musl 下偶发的 `on_close 恰好 1 次` 失败。

### Linux 明文 h2c 与增量 HTTP/2 连接状态机事件驱动

- **增量 H2 连接状态机**（`src/http/netleaf_http_common.c`，接口见 `netleaf_http_internal.h`）：新增 `nl_http_h2_conn_*`，把阻塞版 `nl_http_run_h2_session` 的「recv 等数据 + write_h2_frame 同步写完整帧」改为「调用方 feed 已收字节 + 从输出缓冲取走待发帧」。协议仍复用 `h2_connection_init` / `h2_process_frame` / `h2_connection_cleanup`，支持 preface 检测与初始 SETTINGS 发送、帧头/载荷拆包累积（帧上限 16384+9，跨多次 feed 的残帧保留）、RFC 8441 Extended CONNECT 与 H2 WebSocket 增量 `nl_ws_session_feed`，逐流发送队列与窗口流控沿用原有实现；输出队列上限 16MB 作背压保护。
- **Linux h2c 接入事件路径**（`src/linux/optimize/netleaf_http_linux.c`）：明文 `nl_http_server` 启用 `enable_http2` 时也走 reactor 事件驱动（此前仅 H1），accept 后按监听配置初始化 H1 或 H2 增量状态机，读/写/关闭语义与 H1 事件路径一致；TLS（`netleaf_https` 经 `tls_ops`）仍走每连接线程。
- **回归测试**：`HttpFramesTest` 新增增量 H2 状态机用例（客户端输入按 5 字节分片喂入：preface + SETTINGS + Extended CONNECT + 掩码 WS DATA），断言 SETTINGS 广告、响应 HEADERS、回推 DATA 内含 TEXT 帧、输出消费后无待发、释放时 on_close 恰好一次，断言 159→**170** 项；`HttpEventTest` 新增 h2c 端到端用例（preface + 空 SETTINGS + GET / HEADERS，解析服务端 SETTINGS/响应 HEADERS/DATA "ok"），断言 29→**37** 项。Linux glibc 与 musl `ctest` **19/19** 通过。

### Linux 明文 HTTP/1.1 服务端改为事件驱动（reactor + 增量连接状态机）

- **增量 H1 连接状态机**（`src/http/netleaf_http_common.c`，接口见 `netleaf_http_internal.h`）：把原先阻塞在 `recv` 上的 `nl_http_run_h1_session` 拆成可喂入的 `nl_http_h1_conn_*`：调用方收字节后 `feed`，再从输出缓冲取走待发字节写回 socket，解析、keep-alive、400/413/431/414、`Expect: 100-continue`、WS 升级与文件响应均与阻塞版同一套扫描/生成逻辑。文件响应只在待发水位低于 64KB 时续读一块，不把整个文件读入内存；输出队列上限 16MB 作背压保护。升级为 WebSocket 后输入交给 core WS 会话增量拆帧，回调内推送进入同一输出队列。
- **Linux 事件驱动服务端**（`src/linux/optimize/netleaf_http_linux.c`）：明文 `nl_http_server`（未启用 `enable_http2` 且未挂载 TLS 传输）的监听 fd 与每个连接都注册到 `nl_reactor`，accept、读写与协议推进都在 owner 线程回调中完成，不再每连接创建一个线程；accept 使用 `accept4(SOCK_NONBLOCK|SOCK_CLOEXEC)`，监听 fd 转为非阻塞，写返回 `EAGAIN` 时改为关注可写事件，待发空且需要关闭后才关闭连接。TLS（`netleaf_https` 经 `tls_ops`）与 h2c（`enable_http2`）仍走原每连接线程路径，未在本轮变更：TLS 传输适配表目前仍是阻塞 recv/send，若直接放进事件线程会卡住整个 owner，需后续先把 TLS 适配非阻塞化。
- **回归测试**：新增 `HttpEventTest`（`test/test_http_event.c`，29 项断言）：keep-alive 连续两条请求（第二条带请求体）、请求头/体分片慢客户端、4 条并发连接、`Connection: close` 后服务端主动关闭、WS Upgrade/101 与掩码 TEXT 帧回显。Linux glibc 与 musl `ctest` **19/19** 通过。
- **范围**：本轮只改了 Linux 平台；macOS 与 Windows 的同类路径仍为每连接线程，待后续迁移。handler 现在在 owner 线程执行，长时间阻塞的 handler 会阻塞该服务器上其余连接。

### 事件驱动基础设施：无锁 MPMC 环与跨平台 reactor

- **无锁有界 MPMC 环**（`src/common/nl_mpmc_ring.{h,c}`）：基于槽位序号发布协议的多生产者多消费者队列，`push`/`pop` 全程无锁、无系统调用；容量向上取 2 的幂，满时返回 `NL_RING_FULL`、空时返回 `NL_RING_EMPTY`，不阻塞也不丢数据；`close` 后拒绝新入队，消费者仍可取完剩余元素再得到 `NL_RING_CLOSED`。队列只搬运调用方持有的 `void*`，不管理元素生命周期；销毁前须先停止全部生产者与消费者。
- **固定 owner 线程的 reactor**（`src/common/nl_reactor.{h,c}`）：每个 reactor 由一个 owner 线程运行，`add/mod/del` 与 IO 回调只在 owner 线程执行，因此连接状态无需加锁；其它线程通过 `nl_reactor_post`（经上述无锁环）或 `nl_reactor_call_later/call_every` 投递任务，`nl_reactor_stop` 可跨线程调用并立即唤醒等待。定时器为 owner 线程私有链表，`cancel_timer` 支持在定时器回调内取消自身。
- **平台后端**：Linux `epoll`、macOS `kqueue`（`nl_reactor_posix.c`，唤醒通道为非阻塞管道）、Windows `WSAPoll`（`nl_reactor_win32.c`，唤醒通道为回环 socket 对）；上层接口一致。Windows 与 macOS 分支未做实机验证。
- **等待语义修正**：`run_once` 取走任务后清空唤醒通道并复查队列，避免上一批任务残留的唤醒字节让下一次等待立即空转返回、未到期定时器被推迟一轮。
- **回归测试**：新增 `ReactorRingTest`（`test/test_reactor.c`，35 项断言）：环的容量/FIFO/满空/关闭语义、4 生产者 × 10000 条并发入队无重复无丢失、socket 读事件、一次性与周期定时器、回调所在线程检查、定时器回调内自取消、跨线程 1000 次 post、跨线程 stop 提前返回。Linux glibc 与 musl `ctest` **18/18** 通过。
- **范围**：本项只提供公共底座并接入构建，尚未改造任何现有服务端或引擎；HTTP/HTTPS/WS/H2 等仍保持每连接线程模型。跨线程投递仍需为每个任务分配一个小对象，无锁的是队列与唤醒路径。

### H2 WebSocket（RFC 8441 Extended CONNECT）与 HTTP/HTTPS 服务端接口澄清

- **H2 WebSocket（RFC 8441）**：core HTTP/2 层新增加 SETTINGS `ENABLE_CONNECT_PROTOCOL`(0x8) 广告与 `:protocol` 伪头解析；收到 `:method=CONNECT` + `:protocol=websocket` 的扩展 CONNECT 时回 `:status=200` HEADERS（不置 END_STREAM）并保持流双向，DATA 帧载荷承载 RFC 6455 帧（客户端→服务端仍强制掩码）。WS 会话重构为 push 模型（`nl_ws_session_init/feed/finish/send`），H1 Upgrade 与 H2 DATA 帧共用同一份 core 帧解析/派发/控制帧逻辑；H2 WS 流释放、RST_STREAM 与连接清理均触发 on_close 恰好一次。`nl_http_server` 与 `nl_https_server` 均可通过 `set_ws_handler` 获得同端口 WS：h1 模式走 Upgrade/101，h2/h2c 模式走 Extended CONNECT。
- **接口澄清**：`nl_http_server_*` 只启动明文 HTTP（HTTP/1.1 或 h2c），不再公开 `nl_http_server_enable_tls` / `nlh_server_enable_tls`；HTTPS 服务端统一由 **`nl_https_server_*`** 启动（`nl_https_server_create/enable_http2/start/stop/destroy/set_handler/set_ws_handler/ws_send`）。旧 `nlh_tls_server_*` / `nlh_tls_ws_send` 保留为 deprecated 兼容别名（转发到 `nl_https_server_*`）。明文 HTTP 服务端新增公共 `nl_http_server_set_ws_handler` / `nl_http_ws_send`（短名 `nlh_server_set_ws_handler` / `nlh_ws_send`）。
- **同端口规则（文档同步）**：h1 的 HTTP 与 h1 WS（Upgrade/101）可同端口；h2 与 h2 WS（RFC 8441 Extended CONNECT）可同端口；h1 连接不能使用 h2 WS（Extended CONNECT），h2 连接也不能使用 h1 WS Upgrade（RFC 9113 禁止 Upgrade），反之亦然。明文 `nl_http_server` 的 `enable_http2` 是监听级开关（h1/h2 互斥）；TLS `nl_https_server` 按 ALPN 每连接选择 h2（Extended CONNECT）或 h1（Upgrade）。
- **回归测试**：`HttpFramesTest` 新增 H2 WebSocket 协议用例（SETTINGS 广告、Extended CONNECT 200、掩码 TEXT 入站、DATA 封装 TEXT 出站、CLOSE 释放、内存流端到端 `nl_http_run_h2_session`），共 144 项断言；`HttpsWsTest` 改用 `nl_https_server_*` 并保留 core HTTPS/WSS/明文路径用例；Linux glibc 与 musl `ctest` **17/17** 通过。
- **H2 WS 逐流发送与窗口流控**：每条 H2 WebSocket 流新增独立发送队列（`ws_out` FIFO）与 `ws_window_blocked` 状态；发送按本流 `window_size` 与连接 `connection_window_size` 取最小可用信用切成 DATA 帧（受 remote max_frame_size 上限约束），窗口不足时只入队不阻塞连接线程，收到流级/连接级 `WINDOW_UPDATE` 后按 FIFO 续发；单流待发队列上限 4MB 作为背压保护。队列仅由连接线程访问（无锁单所有者）。`HttpFramesTest` 新增逐流窗口/连接窗口流控用例，总断言 **159 项**通过。

### HTTPS/WSS 职责修正：https 库回归 tls2/3 与 core HTTP/WS 之间的传输适配层

- **职责边界修正**：core（`netleaf_http_common.c` + 平台 HTTP/WS 实现）只持有 HTTP/1.1、HTTP/2、WS 协议状态机与服务端生命周期；`netleaf_tls2`/`netleaf_tls3` 只提供 TLS 上下文与握手/加解密原语；`netleaf_https` 只做 TLS 传输适配，把 core HTTP 变成 HTTPS、把 core WS 变成 WSS，不再内含独立的 HTTP/WS 服务端协议实现。
- **协议会话下沉 core**：新增 `nl_http_run_h1_session()` / `nl_http_run_h2_session()` / `nl_http_is_ws_upgrade()`（`src/http/netleaf_http_common.c`）与 `nl_ws_session_run()` / `nl_ws_session_send()`（`src/common/nl_ws_frame.c`，经 `NL_WS_API` 导出）。三平台 core HTTP 连接线程（`http_conn_thread`）与 https 扩展的 TLS 连接共用同一套协议循环；删除 https 目标在 `netleaf_http_tls_common.inc.c` 中重复的 H1/H2 会话与 `src/http/nl_http_tls_ws.c/.h`，并移除 https 对 `nl_ws_frame.c` 的重复编译。
- **core HTTP 服务端可直接启用 HTTPS**：`nl_http_server` 结构统一到 `src/http/netleaf_http_internal.h`，新增 TLS 传输适配表（`nl_http_tls_ops_t`）与 `nl_http_server_attach_tls()` / `detach_tls()` / `set_ws_takeover()`；三平台 accept 线程按 TLS 握手协商的 ALPN 选择 core H2/H1 会话并支持同端口 WS 接管。`nl_http_server_enable_tls()` 恢复为真实可用接口（调用后 core HTTP 服务端即变 HTTPS，返回 0 成功），不再固定返回 `NL_HTTP_TLS_UNAVAILABLE`；`nlh_server_enable_tls` 同步恢复。
- **`nlh_tls_server_*` 改为薄封装**：内部即 `nl_http_server_create` + `nl_http_server_enable_tls` + core WS 接管钩子；HTTPS/WSS 同端口复用 core HTTP 与 core WS 会话，不再维护独立 accept 循环与 HTTP/WS 解析。`nlh_tls_ws_send()` 转发 core `nl_ws_session_send()`。
- **core WS 的 WSS 经 https 扩展桥接**：`src/common/nl_ws_tls.c` 不再自行 dlopen `netleaf_tls2/tls3`，改为经扩展系统查找 https 扩展导出的 `nlh_tls_conn_accept/read/write/free`（`netleaf_https_session.c` 新增服务端握手接口 `nlh_tls_conn_accept()`）。
- **联动修复**：Linux/macOS 的 core HTTP 服务端与 WS 服务端 `stop()` 增加 `shutdown()` 唤醒阻塞 `accept`（仅 `close()` 不保证唤醒，曾导致 `nlh_tls_server_stop` 挂起），关闭后置 fd 无效避免 `destroy()` 重复关闭；macOS/Windows 的 H2 会话统一使用 core 累积拼帧逻辑。
- **扩容迁移窗口可靠性**：scaler 在目标管道尚未就绪时也先唤醒源引擎；源 `pr_mig_src_flush` 在目标 `cap` 未发布（引擎尚在 init）时不再消费 `mig_to` 而是保留待重试，引擎主循环见 `mig_to>=0` 将 `epoll_wait`/`kevent` 超时降到 10ms 快速重试，避免高负载下活跃 TLS 隧道槽错过迁移窗口。
- **回归测试**：`test_https_ws.c` 扩展为 34 项断言，新增 core `nl_http_server` + `nl_http_server_enable_tls` 直接 HTTPS、core `nl_ws_server_enable_tls` 经 https 扩展契约 WSS、core 明文 HTTP 路径用例。Linux glibc 与 musl 构建通过，`ctest` **17/17** 通过。
- **版本号**：`3.1.2-12/23-1c`。

## v3.1.1-12/21-1b（2026-12-21）

### TLS 迁移端到端用例、公共层去重与错误日志增强

- **TLS 迁移端到端测试**：新增 `test/test_tls_migration.c`（`TlsMigrationTest`，Linux/macOS + HTTPS 构建启用）。构造慢响应 HTTPS 上游（1.2s）让两个 TLS 隧道槽保持活跃，待上游命中确认槽位进入 `PR_ST_TLS` 且过伸缩冷却后触发 auto 扩容，断言迁移期间两个客户端仍收到完整响应、日志出现 TLS 槽迁移与迁移完成。`ctest` 由 16 项增至 **17 项**。
- **偶发 TLS 握手失败修复**：`nlh_tls_conn_wrap()` 非阻塞握手原实现每步只等 50ms（200 步硬上限），对端并发加载证书或稍慢即误判失败，导致 HTTPS 上游偶发 502；改为按剩余总超时（默认 10s）等待并补充失败/超时日志。并发首次探测 TLS 扩展契约时对 `g_tls_api` 的读写加自旋锁，消除半初始化函数表导致的随机 502。
- **去重提公共层**：TLS/H2 隧道所有权句柄状态机（create/destroy/finish/redirect/rebind/orphan）由 Linux/macOS 各写一份收敛到 `src/common/nl_px_tls_owner.{h,c}`（平台只提供槽位完成标记、唤醒 fd、线程计数回调）；`pr_connect_direct` 收敛为 `nl_px_connect_timeout()`、ring 容量公式收敛为 `nl_px_ring_capacity_from_cpus()`、三平台访问日志槽位辅助收敛为 `nl_px_acc_slot_begin/status/take()`（均位于 `nl_proxy_core.{h,c}`）。
- **错误日志增强**：公共层 HTTPS 隧道（初始写/双向转发/select/recv/握手超时）、H2 桥接与上游 H2（参数/分配/线程创建/握手前校验/上游失败 502）、WSS TLS 后端加载与握手、本地文件路由打开/尺寸/分配失败；平台层 TLS/H2 隧道启动拒绝、参数与 owner 分配失败、线程创建失败；迁移导出/导入 TLS 槽与完成唤醒管道写失败均输出 WARN/ERROR 日志（含引擎/槽位/fd 等标识），不再静默失败。
- **验证**：Linux glibc 与 musl 构建通过，`ctest` **17/17** 通过（含新增 `TlsMigrationTest` 连续多次通过）；`git diff --check` 通过；macOS 无本机工具链未实机编译。

### 线程模式迁移支持 TLS/H2 隧道连接

- **TLS 迁移句柄**：Web 引擎 `nl_web_engine_t`/`nl_web_macos_engine_t` 新增 `pr_tls_hdl`（TLS/H2 隧道所有权句柄数组）与 `pr_tls_owner_t`。隧道线程结束经 `pr_tls_thread_finish()` 把完成标记与唤醒投递到“当前所属引擎槽位”，而非写死源引擎；使 TLS/H2 隧道槽可以在引擎线程间迁移而不中断会话。
- **迁移导出/导入**：`pr_mig_item_t` 增加 `is_tls/ufd/tls_owner` 及相关缓冲所有权字段；源引擎迁移安全点对 `PR_ST_TLS` 槽调用 `pr_mig_export_tls()`，在锁内把句柄 `(eng, idx)` 交给目标并把 `pr_tls_threads` 计数从源转移到目标；目标 `pr_mig_dst_drain()` 为 TLS 项接管槽位状态/缓冲/句柄，不挂 epoll/kqueue，若隧道线程已完成则直接回收。
- **候选与批量**：迁移候选扫描纳入 `PR_ST_TLS` 槽（需有 `pr_tls_hdl`）；批量上限加入目标空闲槽位，降低导入失败概率。
- **引擎退出与异常路径**：TLS 隧道先 shutdown 双方 fd 并等待线程结束，再回收槽位与 `pr_tls_hdl`；待导入队列中的 TLS 项正确关闭双 fd、释放扩展缓冲；目标槽满等异常路径经 `pr_tls_owner_orphan()` 同步接管 `pr_tls_threads` 计数并释放句柄，避免 owner 泄漏、UAF 与 fd 复用误关。
- **平台范围**：Linux 与 macOS 同步实现；Windows IOCP 引擎仍无线程间迁移（既有边界）。
- **验证**：Linux glibc 与 musl 构建通过，`ctest` **16/16** 通过；macOS 本机无工具链，按代码与 API 对照检查未做实机编译。

### 资源占用优化三平台同步

- **macOS**：`nl_server` 监听口与 `nl_client` 默认收发缓冲同步由 256KB 降至 64KB（`NL_DEFAULT_SOCK_BUF` 可覆盖）；新增 `nl_thread_create()` 以 512KB 栈创建监听/worker/引擎/TLS 隧道/文件服务/router 线程（`NL_THREAD_STACK_BYTES` 可覆盖，失败回退默认栈）；Web 引擎每连接 8KB 请求缓冲改为首次 kevent 读事件收到数据时分配，迁移导出尚未收数据的空闲连接时补分配空缓冲。
- **Windows**：`nl_server` 与 `nl_client` 默认收发缓冲同步由 256KB 降至 64KB（`NL_DEFAULT_SOCK_BUF` 可覆盖）；新增 `nl_win_thread_create()` 以 512KB 栈创建核心线程（`NL_THREAD_STACK_BYTES` 可覆盖，创建失败回退默认栈），覆盖监听/IOCP 消费线程/引擎/TLS 隧道/文件服务/router。IOCP 引擎首包缓冲需在 accept 后立即投递 WSARecv，保持原有分配时机；普通 IOCP 服务端接收缓冲已为惰性分配。
- **Android**：复用 Linux 平台源码，自动继承内核缓冲、线程栈与引擎请求缓冲懒分配优化。
- **平台差异说明**：Linux legacy 空闲表为 epoll 单线程路径特有，macOS kqueue legacy 无对应空闲表，Windows 使用 IOCP 连接槽位空闲扫描，无需同步该表结构；三平台默认缓冲、线程栈与引擎请求缓冲行为保持一致。
- **验证**：Linux glibc 与 musl `ctest` **16/16** 通过；macOS/Windows 本机无工具链，按代码与平台 API 对照检查，未做对应实机编译。

### 硬件资源占用优化（Linux）

- **套接字内核缓冲默认值下调**：`nl_server` 监听口与 `nl_client` 默认 `SO_SNDBUF`/`SO_RCVBUF` 由 256KB 降至 64KB（编译期可用 `NL_DEFAULT_SOCK_BUF` 覆盖，运行时可用 `nl_server_set_option` / `nl_client_set_option` 调大）。监听口缓冲会被 `accept` 出的每条连接继承，高连接数场景可显著降低内核缓冲预算。
- **legacy 空闲表按需扩容**：线程局部 `g_legacy_idle` 由固定 4096 条（约 350KB/线程）改为初始 40 条线程局部静态槽 + 超过后翻倍 `realloc` 至上限，线程退出释放；每线程常驻内存降至约 3.5KB，同时 300 连接场景验证扩容与 30s 空闲回收正常。
- **线程栈默认大小下调**：新增 `nl_thread_create()` 统一以 512KB 栈创建监听、worker、引擎、TLS 隧道、文件服务与 router 线程（可用 `NL_THREAD_STACK_BYTES` 覆盖；属性设置失败回退默认栈），降低 8MB/线程的虚拟内存占用。
- **Web 引擎请求缓冲懒分配**：每连接 8KB 首包缓冲 `pr_hbuf` 由 `accept` 时立即分配改为首次收到数据时分配；仅建连不发数据的空闲/慢连接不再占用 8KB/连接。槽迁移时对未收过数据的空闲连接仍补分配空缓冲，保持可迁移语义。
- **验证**：Linux glibc 与 musl 构建通过，`ctest` **16/16** 通过（含 `WebEngineTest`/`LegacyAccessLogIsolationTest` 等）。实测 300 空闲连接进程 RSS 由约 2.2MB 降至约 1.2–1.6MB；10 连接场景 VmSize 由约 26MB 降至约 18MB；300 keep-alive 连接下 300 个响应全部正确。

### Android API 28+ 与扩展系统适配

- **Android API 28+ 构建**：Android 一键脚本默认 `ANDROID_PLATFORM=android-28`，构建核心库及全部扩展库（lang、ipc、linkagg、vue、autocomplete、autoroute、errorpage、tls3、https、mqtt、mqtt_server）；API 28 起启用 Bionic iconv，编码转换可用。修复扩展平台声明中 macOS 大小写不匹配的问题并统一为 `"Windows,Linux,MacOS,Android"`。`netleaf_https`、`netleaf_tls2`、`netleaf_tls3`、`netleaf_quic` 的显式 `pthread` 链接改为 `Threads::Threads`，适配 Android NDK 中 pthread 并入 libc、无独立 `-lpthread` 的链接模型。
- **扩展系统 Android 识别**：模块与扩展元数据新增独立 `platform_android` 平台字段（追加在结构体末尾，保持 ABI 兼容）；`platforms` 字符串新增 Android 识别，`"all"` 标签同时覆盖 Android。Android 不再被 `is_linux()` 误判为 Linux；`nl_extension_supports_platform`、`nl_extension_find_by_platform`、`nl_module_is_platform_supported` 均能识别 Android。核心与各官方扩展的平台元数据补齐 Android。
- **扩展私有目录自动加载**：新增公共工具 `nl_shared_lib_dir()`，Windows 用 `GetModuleHandleExA`/`GetModuleFileNameA`，POSIX 用 `dladdr` 定位核心库所在目录；`nl_ws_tls.c` 复用该实现。Android 上 `nl_modules_init()` 默认扫描核心库所在的 **nativeLibraryDir（应用私有目录）**，找不到时回退 `./extensions`，适配 Android 应用 cwd 为 `/` 的实际环境。
- **文档**：`docs/android_build.md` 说明 API 28+、扩展库必须放在应用私有 `nativeLibraryDir`（或 `jniLibs/<abi>/`）、平台标签 `"all"` 包含 Android；扩展教程与插件文档同步说明 Android 平台标签和目录规则。
- **回归测试**：新增 `PlatformMetadataTest`，覆盖 `all` 包含 Android、仅声明 Linux 的扩展不识别 Android、显式 Android 声明可用、`find_by_platform("android")` 过滤正确。
- **验证**：Linux glibc 与 musl 构建通过，`ctest` **16/16** 通过。

### 编码与优化层公共化去重

- **编码模块公共层**：Linux/macOS/Windows 重复的编码探测、ASCII 判定、中文判断/转换、HTML/JSON/TOML/Vue/内联/日志响应转换包装及模块加载状态收敛到 `src/common/nl_encoding_common.c`；Linux/macOS/Android 共用的 POSIX 转码实现收敛到 `src/common/nl_encoding_posix.c`，iconv 后端移入 `src/common/nl_encoding_iconv.c`。Windows 仅保留 Win32 转码后端与控制台/系统编码查询，并把三份重复的 codepage 转换分支合并为统一路径；删除 `netleaf_encoding_linux.c` 与 `netleaf_encoding_macos.c` 重复文件。
- **优化层公共化**：Linux/macOS 几乎逐字相同的优化层合并为 `src/common/nl_optimize_posix.c`，仅保留 Linux `sendfile`/macOS 降级分支的平台差异；slice 视图与 IoT 配置三平台同构，统一收敛到 `src/common/nl_optimize_common.c`。删除 Linux/macOS 重复优化源文件，Windows 去除重复 slice/IoT 实现。
- **回归测试**：`FullTest` 补充编码探测、HTML 转换、简繁中文判断、slice 共享区间与 IoT 最小配置断言；glibc 与 musl 全量 `ctest` **15/15** 通过。

### 每请求访问日志归属缓存与异步化

- **对端地址连接级缓存**：Linux legacy 监听路径在 `accept4` 时格式化客户端地址并保存到空闲连接表，正常请求访问日志直接复用，移除每请求 `getpeername`；worker 池队列项同时携带 fd 和对端地址，worker 处理连接时不再重复查询。旧共享日志接口保留，缺少缓存时仍回退实时 `getpeername`。
- **访问日志异步化**：新增 `nl_log_acc_line()` 接纳完整访问日志正文，沿用现有有界环与后台批量写入；legacy 与 worker 的正常请求访问日志不再在请求线程同步写 stderr。INFO 过滤与 callback 同步分发语义保持不变。
- **串请求回归测试**：新增 `LegacyAccessLogIsolationTest`，覆盖同连接连续 20 请求、40 个短连接 fd 回收复用、16 个客户端 × 8 请求在 4 个 worker 交错处理；按唯一路径、响应字节数和客户端源端口逐条核对访问日志，并校验访问行总数，检测重复、残留和串连接。
- **验证**：Linux glibc 4.39 与 musl-gcc 构建通过；`ctest` **15/15** 通过（glibc 与 musl 均通过）。keep-alive 请求的固定系统调用从 `epoll_wait`、`read`、`getpeername`、响应 `write`、同步日志 `write` 收敛为 `epoll_wait`、`read`、响应 `write`（`epoll_wait` 可被批处理摊销）。

### Linux 热路径系统调用收敛、glibc/musl 双兼容与 MQTT 启动失败修复

- **热路径系统调用收敛**：Linux 通用/worker/Web worker 路径统一使用 `accept4` 取得所需阻塞模式，移除 accept 后的冗余 `fcntl`（每连接省 2 次系统调用）；删除 `close()` 前多余的 `epoll_ctl(DEL)`（内核在 close 时自动摘除，覆盖 legacy 及引擎正常关闭/上游断开/销毁路径）；legacy 客户端 fd 由边沿触发改为水平触发，每事件只读一次后先解析，避免每次读空再触发一次 `EAGAIN read`。
- **glibc / musl 双兼容**：`src/mqtt/netleaf_mqtt.c` 补齐 `<sys/select.h>`、`<sys/time.h>`，修复 musl 下 `timeval`/`fd_set` 未定义；CMake 在 Linux ARM64 且非 glibc 环境自动检测并添加 `-mno-outline-atomics`，避免 Ubuntu `musl-gcc` 链接 glibc 目标 `libgcc` 的 `lse-init.o` 引用 `__getauxval` 而导致链接失败（不改变 glibc/x86 构建）。
- **MQTT 服务端启动失败修复**：`nl_mqtt_server_start` 在落盘路径分配失败或独占锁获取失败时补齐解锁，修复返回失败后销毁服务端对已加锁互斥量执行 `pthread_mutex_destroy` 的未定义行为（musl 下表现为后续堆破坏/`free` 段错误）。
- **验证**：Linux ARM64 glibc 4.39 构建与 `ctest` **15/15** 通过；musl-gcc（Release，自动启用 `-mno-outline-atomics`）构建与 `ctest` **15/15** 通过。`strace` 对比（含 proot 重复计数）显示：每新建连接减少 2 次 fcntl、1 次 epoll DEL、1 次读空 read，keep-alive 每请求减少 1 次读空 read。

### HTTP/1.1 分块上传与请求边界

- legacy、Web 事件引擎和 nlh HTTP/1 接收路径拒绝 `Content-Length` 与 `Transfer-Encoding` 同现，返回 **400 并关闭连接**，不按其中任一个头继续分发。重复 TE、未知编码、编码链同样拒绝。
- 支持单一 `Transfer-Encoding: chunked`，包括分片到达、二进制数据及空正文。收到完整零块和终止空行后才就地解码，用唯一的 `Content-Length` 替换 TE，交给后续处理。Linux/macOS legacy 按连接暂存未收齐的请求，避免并发上传混用缓冲区。
- **安全与兼容性备注**：这是有界缓冲上传，不是流式写盘。只支持 HTTP/1.1、严格 CRLF 和 1–16 位十六进制块长；不接受块扩展、Trailer 声明、尾字段、同一缓冲区内零块后的多余数据。请等待响应后再复用连接，不要流水线上传。缺少结束块不会交付部分正文。
- **大小限制**：上限按头部、块元数据和正文合计。legacy 和 Web 事件引擎沿用 8192 字节缓冲，无法容纳的分块请求按 400 拒绝；nlh 明文/TLS 默认 64 MiB（含末尾 NUL），超限 413，支持 `Expect: 100-continue`。需要较大上传时使用 nlh 接口。

## v3.1.1-12/15-1a（2026-12-15）

### 合并同类项：JSON+TOML 解析器与错误页渲染收敛公共层、Windows set_reuseport 隐患修复（第112轮）

**背景**：全库重复探测——全部 .c/.h 函数体归一化哈希比对 + difflib 差异量化（跨文件同构函数组 256 组、同名跨文件函数 379 个），按收益排序逐块提取；第三块探测完成后按指示停止合并，仅修复探测中发现的隐患。

**块1——JSON+TOML 解析器收敛**：三引擎各内嵌一份（合计约 2190 行，Linux/Windows 逐字同、macOS 为旧版且 `nl_json_escape` 容量少算），收敛为 `src/common/nl_json_toml.c` 单份 821 行。30 个 API 均已在 netleaf.h 声明，引擎删本地副本后调用点零改动接回，macOS 随之升级到统一实现。

**块2——变量替换与错误页渲染收敛**：`substitute_variables` 五份同构（三引擎 + errorpage/vue 两套实现）与错误页三件套（`get_error_code_string` / `nl_render_error_page` / `nl_make_error_response`，三引擎逐字同）收敛为 `src/common/nl_render.c` 单份，errorpage/vue 经 NL_API 导出调用，容量计算与 HTML 转义行为三平台一致。

**隐患修复——Windows `set_reuseport` 传未初始化变量**：`netleaf_windows.c` 的 `set_reuseport` 将未初始化的栈变量 `opt` 传给 `setsockopt`——SO_REUSEPORT 被工具链定义时选项取值取决于栈上随机值，开关不可控（mingw 未定义该宏走空实现不受影响，定义了该宏的工具链会命中）。修复为 `int opt = 1`（与 Linux/macOS 版一致），分支整理后两路均无未使用变量告警。

**验证**：构建 0 错误 0 警告；ctest **14/14**；mingw `-fsyntax-only` 警告数 82 与改动前逐文件基线一致（零新增）；块1/块2 收敛时已过 clang macOS/Linux 方言检查（0 错误）。

**边界**：块3（socket 选项 set_* ×9，L/M 逐字同、W 差异仅 SOCKET 类型与 const char* cast）按指示不再合并，草稿头文件已撤销未入库；`pr_mig_*`（两平台差异 0.78~0.94 属实质差异）与 optimize 层两平台同构项（Windows API 不同）维持原状。

### 剩余代码全量审计：约 5 万行，未发现新缺陷（第111轮，无代码变更）

**背景**：第110轮审计覆盖约 2 万行后，本轮补齐剩余区域——5 路并行审计（Linux 引擎 / Windows+macOS 引擎 / MQTT / QUIC+TLS2+TLS3 / common+http 剩余），合计约 5 万行，按数据流密集与安全边界选出 20 余个高价值区域逐行核实。

**核实范围与结论**（全部有代码证据，逐行读码判断）：

- **协议解析边界**：MQTT 剩余长度 varint（4 字节上限强制、逐步边界检查）与属性段跳过（64 位下加法不回绕、检查先于跳过）；QUIC varint（1/2/4/8 字节有界）、CRYPTO/STREAM/H3 帧解析（`p+dl>len` 检查先于截断，32 位截断无损因 `quic_hp_remove` 先校验 length ≤ datagram 实际长度）、长包解密路径（`length < pn_len+tag` 与 `pn_offset+pn_len+ct+tag > len` 双重防线）；H2 明文收帧（扩容有界、`memmove` 前移量 ≤ 已消费、协议违规断连）。
- **内存构造**：MQTT PUBLISH 构造（`props_write` 返回 `size_t` 恒非负、容量检查在每步 memcpy 前、scratch 为复用缓冲）；WS 出帧与上游转发 `memmove`（容量检查先于拷贝、64KB 上限显式判定）；Windows `strcpy(g_pr_pre_path)`（源 `path[4096]` 经 `nl_px_parse_request_line` 保证 NUL+截断，两缓冲同大）。
- **并发与生命周期**：`g_pr_pre_route/pre_path` 为 TLS（无跨线程覆盖）；Windows 槽位 alloc/free 配对且 free 时递增 conn_id 作废迟到完成事件；IOCP 消费循环全程在 `pr_loop_cs` 临界区（单线程设计）；MQTT `free(c)` 由调用点注释警示、单线程链表稳定；文件迁移两遍账目数学闭合（pending = moved+skipped+failed）。
- **安全边界**：`nl_access` 凭据恒定时间比较、前缀匹配 fail-safe（截断只致拒绝）、XFF 取最右且校验合法 IP；`nl_uri` 路径遍历防护完整（normalize 拒 `..`/`\0`/控制字符 + 拼接 + realpath 二次校验 + `nl__under` 前缀）；`nl_ws_frame` 掩码 4 字节已计入边界、64 位长度 32 位防护（第4b轮已加固）；`nl_px_pool` 链表摘除与计数配对。

**结论**：第107-110轮修复覆盖充分，本轮未发现新的可利用缺陷，**无代码变更**。备查的边缘观察（不构成缺陷，未改动）：`pr_free_slot` 防重入依赖调用方纪律（conn_id 作废已兜底串台）；MQTT `max_packet_size` 检查在构造后（先构造再丢弃，语义正确）；MQTT topic 来自 2 字节 wire 字段天然 ≤65535，转发长度字段无截断风险。

**验证**：工作区无改动，构建/ctest 状态与第110轮推送一致（14/14、ASan PoC 零报告、三平台语法检查通过）。

### 外部代码审计修复：chunked 解块整数溢出、H2 头块容量下溢、引用计数竞态等八项（第110轮）

**背景**：外部代码审计与压力测试报告（WSL 环境，ASan 动态复现 + 静态走查），结论摘要为高危 1 项（已 ASan 复现）、中危 1 项、低危/健壮性 6 项；回归基线 ctest 14/14。全部修复并入本版本。

**高危：chunked 解块十六进制整数溢出 → 堆越界写（已 ASan 复现）**：`nl_px_h2.c` 的 `nl_h2_dechunk` 与 `nl_px_local.c` 的 `pl_dechunk` 两份逐字相同的实现，chunk-size 十六进制解析 `sz = sz*16+v` 无溢出检查——`FFFFFFFFFFFFFFFF` 回绕后 `off+sz` 加法回绕绕过边界检查，`memcpy` 以近 SIZE_MAX 越界读写（同文件的 `chunk_complete` 早有 `1<<40` 上限，恰是 dechunk 漏了）。修复按报告建议抽公共实现：`nl_proxy_core.c` 新增 `nl_px_dechunk`，加固三处——①解析循环与 `chunk_complete` 同阈值 `1<<40` 上限；②长度比较改减法形式（先确保 `off<=n`）；③`memcpy` 前对输出游标 `w` 再做界内双重防线；两处重复实现删除、调用点接线。ASan 复验（报告同款 PoC 输入）零报告，正常/多块解块回归不变。

**中危：H2 响应头编码容量无符号下溢（`h2_send_headers`）**：容量传 `H2_MAX_FRAME_SIZE - offset`，`offset` 达 16384 后 `size_t` 下溢成巨大值传入 hpack（其内部 `len-offset` 同步越界）→ 堆越界写；事后的截断检查在写入之后救不了，且截断成残缺 HPACK 会让对端解压失步。修复：头块先编码进独立动态缓冲（`h2_enc_append`，容量不足翻倍、256KB 上限与接收侧对齐），再按 16384 拆 **HEADERS + CONTINUATION** 序列（首帧带 END_STREAM 依有无正文，末帧带 END_HEADERS，RFC 7540 §6.10）——超长头块不再越界也不再被截断。

**低危/健壮性六项**：
1. **文件缓存引用计数竞态**（`nl_filesrv.c`）：引入"死亡标记"协议——`rc==-1` 表示已进入释放流程，释放方必须把 `rc` 从 0 CAS 成 -1 才能 free，占位方（hit）把 `rc` 从 ≥0 CAS 成 +1，两动作以 `rc==0` 为前置原子互斥；消除原"先查 retired 再 rc++"两步之间 retire 判定 `rc==0` 并释放的理论 UAF。
2. **HPACK 霍夫曼树懒初始化竞态**：原注释"并发重复写入相同值无正确性影响"不成立——`hpack_huff_tree_nodes++` 读-改-写会交错分配节点、覆盖 child 指针。改原子状态机（0/1/2），CAS 抢到者独占构建，其余线程自旋等待（微秒级）。
3. **WINDOW_UPDATE 窗口计数溢出**：增量按保留位屏蔽（`& 0x7FFFFFFF`）后 64 位求和再 clamp 到 `INT32_MAX`，恶意大增量不再触发有符号溢出 UB 与窗口负数。
4. **PUSH_PROMISE 带 PRIORITY 标志解析错位**：promised_stream_id 原恒从 `payload[0]` 读（拿到依赖流 ID），改为按标志偏移读取，长度检查同步改 `offset+4`。
5. **HPACK 解压错误静默吞掉**：`h2_apply_header_block` 解码失败原 `break` 后返回 0（成功），改返回 -1 上抛，调用方按连接错误处理。
6. **`hpack_set_max_size` 强转**：`uint32→int` 前 clamp 到 `INT32_MAX`，对端宣告超大表容量不再变负。

**PoC 纳入回归（报告建议 5）**：`test_http_frames` 新增两组用例——dechunk 安全回归 6 断言（报告 PoC `FFFFFFFFFFFFFFFF`、`10000000000000000`、声明超量、截断行、正常/多块解块）与 `h2_send_headers` 超长头块分帧 9 断言（24×1000B 头 → 首帧 16384 无 END_HEADERS、次帧 CONTINUATION 带 END_HEADERS、头块未截断）；mock 捕获缓冲 64B→64KB。**94/94 全过**。

**验证**（2 核 Linux）：构建 0 错误 0 警告；ctest **14/14**；ASan PoC 零报告；mingw `-fsyntax-only` error 0 且警告数与改动前逐文件一致（零新增）；clang `-D__APPLE__` 桩 0 错误。

**边界**：审计覆盖 `src/common`、`src/http` 等约 2 万行，其余三平台引擎/MQTT/QUIC/TLS3（约 6 万行）未逐行审计，报告建议后续补齐；H2 头块 256KB 上限与接收侧一致，超限字段跳过而非整响应失败；`nl_access`/`nl_rest`/`nl_ws_*` 审计结论为无可利用高危，未改动。

### 复测建议四项收尾：访问日志快路径、超长 URI 防 RST、auto 扩容 1s 长尾双防线、默认双消费线程（第109轮）

**背景**：Linux 复测报告（8 逻辑核，基于 c589e60）"建议与待办"共 5 项——4 项需代码处置（第 5 项测试进程已清理，无遗留），其中日志开销为重点。全部并入本版本，不新开编号。

**访问日志开销优化（共享层 `nl_logsys.c`，报告实测 Linux -26% / Windows -45%）**：消融实测格式化占 INFO 档全部开销的 95%，故新增 `nl__format_acc` 手工拼接快路径——parts 数组分段 memcpy（前缀/源/级别/时间戳/正文）+ status/tid 手写十进制，省掉双 snprintf 与 msg 中转，"INFO " 按 5 宽度对齐保持列宽，着色开启时回退原 `nl__format_line` 路径。配套第一批优化：访问日志槽改内联结构（`{unsigned short len; char data[240]}`，4096 槽免逐行 malloc，超 240B 罕见行走同步写退化）；后台唤醒 1ms 节流（锁内比较单调时钟，后台 5ms 超时兜底不丢行）；后台线程 16KB 栈缓冲逐行拼批、一次 write 落盘（轮转/fflush 按批）；启动后 `g_acc_running` 原子快速路径省每行 start 锁。A/B 归一化（2 核 Linux，INFO/WARN 档）：优化前 -37%/-45% → 优化后 **-14%/-18%**；行格式与同步路径逐段正则一致、压测行零丢失。

**超长 URI 的 400 响应被 RST 冲掉（Linux/macOS 两平台）**：错误响应写完立即 close，对端窗口未及读走的字节随 RST 复位，>8KB URI 的 400 到不了客户端。公共层新增 `nl_filesrv_close_graceful(fd)`：`shutdown(SHUT_WR)` 半关 → 非阻塞排空已写数据（256KB 上限）→ 仅当确有在途数据或 poll 发现 pending 时才等 10ms → 二轮排空 → close；无残留错误时零等待。引擎错误响应路径（首行未收齐、parse 失败、CONNECT 403、CONNECT 头满、头满、CL 非法共 6 处）全部接线；长 URI 测试 5 档（含 8200/9000/10000 字节）全部稳定收到 400。

**Windows P0-1 收尾：默认消费线程 ≥2（报告建议）**：`nl_web_start` 中 `engine_threads_cfg <= 0`（默认 auto）时取 2 个 IOCP 完成消费线程——慢客户端卡住其一时另一个照常服务，不再出现单线程下 3.3s 全服务停摆；显式 `nl_web_set_engine_threads(1)` 仍尊重用户选择。mingw `-fsyntax-only` error 0，实机效果待 Windows 环境复测。

**auto 首请求 ~1.0s 长尾（Linux+macOS，报告与 epoll_wait 1000ms 吻合）**：DIAG 实证根因为扩容时新引擎线程 init 尚未建 wake_pipe（初值 0），源实例已被连接事件唤醒并抢先完成导出入队，scaler 迟到的 `write(src_wp)` 只让源二次 flush（n_ok=0 早退）不再通知目标——目标首次 `epoll_wait`/`kevent` 睡满 1000ms 超时才自检导入。双防线修复：①目标线程进事件循环前自检 `mig_head` 有项即导入；②scaler 轮询等目标 pipe 就绪（2000×100µs，上限 200ms）后写 src 的同时**直达写 dst**。本机 4/4 组 worst 9.9~12.6ms（修复前 2/3 扩容轮复现 ~1.01s）；迁移回归账目闭合（pending 15 = moved 15 + skipped 0 + failed 0）。

**验证**（2 核 Linux，构建 0 警告 0 错误）：ctest **14/14**；auto 长尾 4/4 组通过；迁移回归账目闭合、60 条 ka 全程 err=0；长 URI 5 档全过；访问日志格式逐段一致、零丢失；mingw error 0；macOS 桩 clang 语法 0 错误。

**边界**：Windows 默认双消费线程与防 RST 修复的实机效果待用户 Windows 环境复测；日志开销剩余 -14%/-18% 主要落在环锁与 write 系统调用本身，进一步降低应按场景关闭访问日志或降档（`nl_log_set_level`），不再压缩异步通道（有界环存在丢行风险）；auto 多核信号差异与迁移分摊收益待用户 wrk2 复测。

### 外部压测报告 P0/P1 修复：本地响应出锁、访问日志异步、accept 空转、TE/CL 走私面（第108轮）

**背景**：外部 Windows 12 核压测与代码审查报告（P0×3 + P1×2）——慢客户端可卡死全服务、默认访问日志拖垮压测吞吐、多线程引擎周期长尾、HTTP 解析存在请求走私面。本批修复跨三平台，能下沉的一律下沉共享层。

**P0-1 慢客户端阻塞全服务（Windows IOCP，报告实测 3.3s 卡死）**：本地响应"发送+收口"整体移出全局 `pr_loop_cs`——新增 `PR_DEFER_LOCAL` 延迟操作：锁内只做 plan 构建/回调/状态快照，锁外执行发送（含 FILE 缓存查询、**锁内读盘装缓存**、WSASend/TransmitFile/send），发完回锁收口（DRAIN/keep/close 校验槽仍 ACTIVE）。慢客户端只卡本消费线程的本连接。溢出兜底（容量 32，单事件至多 1 个，理论不可达）经 CRITICAL_SECTION 递归保持原同步行为。原全局切阻塞删除，快路径（ka=0 CONTENT 锁外发完即关）在执行段自行切阻塞防 EAGAIN 截断。

**P0-2 默认 INFO 访问日志每请求同步 write（共享层，报告实测 QPS 6.6k vs 5.3 万）**：`nl_logsys.c` 新增访问日志异步通道——`nl_log_acc()` 生产侧完成格式化（时间戳/线程 ID 必须是请求发生时刻的）入有界指针环（1024 槽），后台线程 5ms 批量 drain 按当时 sink 写 stderr/文件；ERROR/WARN 及其他 `nl_log` 保持同步（低频、需立即可见），设置了 callback 时访问日志退化为同步分发（既有语义不变）。`nl_log_flush()` 排空（atexit 注册，退出不丢最后 ≤5ms）；POSIX `pthread_atfork` child 处理器清环+懒重启线程（进程模式 fork 硬约束）。`nl__emit` 文件段抽出 `nl__write_file_line` 与后台线程共用（轮转/fflush 语义不变）。

**P0-3 engineThreads>1 周期长尾 200ms~5s（Windows，报告复现）**：`pr_post_accept_slot` 改先查后建——200ms GQCS 超时分支每轮全量补投 16 槽，原实现先 `WSASocket` 再发现槽已占用即建了又销毁，多线程下高频空转 socket 创建/关闭叠加全局锁竞争；现在快速路径一次锁内读跳过已占用槽（零系统调用），claim 双查互斥保留。

**P1-4 HTTP 解析与代理安全（共享层 `nl_proxy_core.c`，三平台同修）**：`nl_px_req_content_length` 与 `nl_px_req_eval` 改为遍历**全部** `Transfer-Encoding` 头——原只查第一个，`TE: identity` + `TE: chunked` 第二个被漏过，chunked 残体绕过 A8 拒绝直接进连接状态机（外部压测实测返回 200 而非 400）；任一 TE 含 chunked、或 TE 头重复出现（合并语义 RFC 7230 §3.3.3 复杂，保守拒绝防走私）一律 -1 → 400。`Connection` 头同轮改全遍历（任一含 close 即不复用）。代理请求重组 `nl_px_build_request` 透传时防御性丢弃 `transfer-encoding`（引擎不支持 chunked，透传会与重组后的 Content-Length 语义冲突）。

**三平台发送超时护栏**：客户端 fd 统一 `SO_SNDTIMEO`（宏 `NL_SEND_TIMEOUT_MS` 默认 10s，可 -D 覆盖）——非阻塞路径不受影响（EAGAIN 立即返回），仅"临时切阻塞发送"路径（101/CONNECT/首包 EAGAIN 补发、legacy `nlfs_write_full`、Windows 锁外发送）生效，对端完全停滞时有界返回；正常慢速传输有进展不触发。Linux/macOS 在 engine+legacy accept 处设置（`set_send_timeout`），Windows 在 `pr_adopt_client_locked` 设置（DWORD 毫秒）。

**迁移日志补齐（TODO 迁移公共要求第 3 条）**：失败路径 ERROR 词条——25 改带参（源/目标引擎+fd）、新增 26 导入挂 epoll 失败（Linux/macOS 检查 `pr_register` 返回值，失败 ERROR+close+failed 计入账目，原先挂失败=僵尸槽静默悬挂）、27 候选项分配失败（源侧 calloc 不再静默进 skipped）；`migration done` 词条 24 增加 `failed` 字段（账目 `pending==moved+skipped+failed` 日志直读）。28-31（通道发送失败回滚/fd 回传失败/进程崩溃恢复/时间基准不一致拒绝）词条注册完毕，阶段三接线时启用。**顺带修复账目缺陷**：原单遍实现在入队时写时点 `skipped`，失败发生在首项之后会丢（验收 skipped=0 未暴露）——改两遍执行（先全部导出账目定稿、再入队），链表可见即数据完整（原"回填"方案有目标线程自检竞态，弃用）。

**验证**（2 核 Linux，构建 0 警告 0 错误）：ctest **14/14**；TE/CL 六用例 6/6（正常 CL 200、chunked 400、**重复 TE 修复点 400**、重复 CL 冲突 400、TE:identity+CL 200、TE:gzip+CL 200）；访问日志异步行数/格式与同步逐字节一致、86251 条压测行零丢失、INFO/WARN/DEBUG 三档吞吐持平（188k~198k，日志不再成瓶颈）；扩容迁移回归——60 条空闲 ka + 86131 短连接风暴 → `migration started (pending 30)` → `done (moved 30, skipped 0, failed 0, 0ms)` 账目闭合、60 条迁移后全部可用；mingw `-fsyntax-only` **error 0**（新警告清零）；macOS 桩头 + `-D__APPLE__` clang 语法 **0 错误**。

**边界**：Windows P0-1/P0-3 实际效果待用户 Windows 环境复测（本机仅语法与逻辑审查；慢客户端专项、多线程长尾、`recv 10060` 对照报告场景回归）；P1 报告中代理路径阻塞 send 已由 SO_SNDTIMEO 有界化（异步化留后续）；chunked 请求体支持仍为 400 拒绝（设计取舍不变，支持解析为独立需求）；P1-5（legacy 开关口径、连接槽上限、缓存边界）按报告建议待核心修复后补测。

### auto 引擎伸缩两阶段改造：新连接速率信号 + 线程内连接迁移（第103/104轮，Linux+macOS）

**背景**：auto 模式压测落后 fixed1 约 15%——`SO_REUSEPORT` 只对新建连接分发，keep-alive 长连接全落老实例；旧扩容信号却按"活跃连接数"判高负载，ka 场景一建连就扩容，新实例永远接不到活（实测 365,481 条请求全在旧实例、新实例 0 条），空转实例只贡献 RSS 与调度开销。

**阶段一（信号）**：`nl_web_engine_t` 加 `accept_total` 累计计数（原子），scaler 扩容判定由 `活跃数 ≥ 16/实例` 改为 **新连接到达速率 > 0**（100ms 窗口差分，负差钳 0）——ka 稳态 rate=0 不再误扩容，短连接高翻转场景照常触发；ring 满背压与缩容判定不动。

**阶段二（迁移）**：用户态 fd 转移让扩容真正分摊存量长连接——源实例在**安全点**（本批事件处理完）把空闲 LOCAL 槽状态导出（`pr_mig_export`，字段与 accept 初始化逐同源，hbuf 所有权转移）→ `EPOLL_CTL_DEL` + `pr_free_slot`（不 close fd）→ 自旋锁队列 → 目标实例 `pr_alloc_slot` + 导入 + 挂 epoll；scaler 扩容成功后通知连接最多的实例执行，限量 `min(空闲, count差/2)`。只迁空闲 LOCAL（TLS/WS/上游在途/代理残留一律不迁），日志 `migration started(pending)/done(moved,skipped,ms)/failed(ERROR)`，账目 `pending==moved+skipped+failed`。macOS 镜像同构（kevent EV_DELETE 只摘读事件、空闲判定按其内联状态位、`pr_seen` 随项迁移）。

**TSan 修复**（验收期抓到 3 处真竞争）：`wake_pipe[1]` 跨线程读写全原子（初始化 RELEASE 发布、读方 ACQUIRE、隧道线程写端同）、`mig_head` 安定点无锁读改原子、harness 计数器原子化——修复后全套插桩复跑 **零报告**。

**验收**（2 核 Linux）：ctest **14/14**；迁移账目单轮与 10 轮反复迁移（扩→迁→缩循环）全闭合、failed=0；DEBUG 档同连接 tid 由源线程切到目标线程、客户端 err=0 零感知；B-10 业务混合（CONTENT/FILE/DIR/PROXY/WS + 宿主回调）基线轮与迁移轮状态码分布逐项一致、body 逐字节、WS 迁移窗口 41+44 轮零中断、回调计数一致；30min 长稳 45 轮 err=0、fd/线程恒定、RSS 平台化；性能三轮中位数 **auto 265,052 ≥ fixed2 264,869**（带内持平、≈fixed1）。

**边界**：本机 2 核 `engine_max=2`，多核环境的信号差异需用户环境 wrk2 复测；Windows 引擎为 IOCP，迁移首版不做（TODO 既定）。

## v3.1.0-12/11-6c（2026-12-11）

### 去重：宿主响应回调链下沉共享层（三平台重复代码合并，第101轮）

**问题**：第95/100轮的宿主响应回调链四函数——`pr_local_type_name`（8行）、`pr_filter_hdr_block`（37行）、`pr_notify_host_response`（18行）、`legacy_send_with_cb`（17行）——在 Linux/macOS/Windows 三份**逐字节重复**（md5 一致），合计 129 行冗余，逻辑改动需三处同步。

**合并**：实现整体下沉 `src/common/nl_filesrv.c`（`nl_filesrv_local_type_name` / `nlfs_filter_hdr_block`（static）/ `nl_filesrv_notify_push` / `nl_filesrv_local_respond`），平台 struct 字段（cb/user/白名单）经新 `nl_filesrv_notify_ctx_t` 上下文传入（struct 定义是平台私有的，无法直接共享代码）。平台侧四函数缩为**薄壳**（组装上下文转调，各 ~5 行），全部调用点（引擎 local、legacy DIR/REDIRECT/CONTENT/FILE、Windows HEAD）零改动。

**体积**：`git diff --stat` 净 **-47 行**（+163/-210），且过滤/推送/类型名/统一响应逻辑从三份变一份，后续修改单点生效。

**验证**：构建 0 警告 0 错误；ctest **14/14**；三分支回调复验（CONTENT/REDIRECT/FILE 的 route、headers、data 参数与去重前一致、响应字节不变）；白名单过滤回归（`content-type` 单头白名单 → headers_len 90→32、线上响应仍全头）；mingw `-fsyntax-only` error 0；三平台括号平衡 OK；`pr_filter_hdr_block` 三平台零残留。

### 修复：legacy 本地路由补宿主响应回调（CONTENT/FILE/REDIRECT，第100轮）

**症状**：legacy 模式（web 引擎 legacy 池，`nl_handle_request_once`）下 `nl_web_add_route` 注册的 CONTENT 路由**不触发宿主响应回调**（`nl_web_set_host_response_cb`）。本版本前文（宿主响应回调小节，87dfcab）声称"legacy local（plan_build 后写头前）——CONTENT/FILE/REDIRECT/DIR 统一经 `nl_px_local_plan_build`，一处覆盖全部本地路由类型"，**与实现不符**：实际仅 DIR 分支进 plan_build（含回调），CONTENT 走静态分支直接 `send_response_ka`、FILE 走缓存分支、REDIRECT 直接拼头写 socket——三者均无回调。

**修复**（`src/linux/netleaf_linux.c`）：新增 legacy 统一助手 `legacy_send_with_cb`——头经共享层新 API `nl_filesrv_build_head` 构造（回调按白名单过滤 headers 需要头在手），触发 `pr_notify_host_response` 后用 `nl_filesrv_send_head_body` 复用同一头单次 writev 发出（零额外系统调用）。三分支接线：
- **CONTENT**：else 静态分支改调助手；`route->content` 为 NULL（add_web_route malloc 失败）**直接报 500**（不发空 CL=0 响应）。
- **FILE**：缓存命中/安装成功/直接发送全部发送点改调助手；FILE 内存可得，按契约 data 传缓冲（仅流式 sendfile 才 NULL）。
- **REDIRECT**：`nl_px_build_redirect_head` 后、write 前补回调（data=NULL、data_len=0），发送字节不变。

共享层新增 `nl_filesrv_build_head`（200 头构造，`send_response_ka` 复用去重）与 `nl_filesrv_send_head_body`（头+body 一次 writev/WSASend）。

**验证**（legacy 池 + 三分支路由 + `nl_web_set_host_response_cb`）：CONTENT → `route="/api CONTENT"`、headers 90B、data=JSON 16B；REDIRECT → `route="/r REDIRECT"`、302 头含 Location、data_len=0；FILE → `route="/f FILE"`、data=文件内容 22B；三者线上响应字节不变（单头+body，第99轮修复未回归）。构建 0 警告 0 错误、ctest 14/14。

**三平台**：macOS/Windows 在各自 `nl_handle_request_once` 镜像同一助手与三分支接线（锁原语 pthread_mutex / CriticalSection、写接口 write / send 按平台原样），`legacy_send_with_cb` 三平台各 6 处（1 定义 + CONTENT + FILE×3）；Windows 独有 P12 HEAD 分支（手动拼头只发头）一并接入回调——头改用 `nl_filesrv_build_head` 构造（格式与原 snprintf 逐字节一致）、`data=NULL, data_len=0`（HEAD 无 body），content NULL 的 500 判定覆盖 HEAD 与 GET 两路。验证：mingw `-fsyntax-only` error 0、三平台括号平衡 OK、`nl_filesrv_send_response_ka` 残留调用点三平台各仅 1 处（helper 内回退路径）。

### 修复：legacy web 池 CONTENT/FILE 路由每个请求发两个相同响应头、body 丢失（第99轮）

**症状**（wrk2/h1load 压测 legacy 模式 `/api` 复现）：每个请求收到**两份完全相同的响应头、body 从不出现**；Content-Length 声明的 body 字节落在第二份头之后，wrk2 不校验 body 内容故 err=0 一直未暴露。

**根因**（strace writev 实证）：共享层 `nlfs_write_full`（头+body 一次 writev 的发送助手，legacy web 池 CONTENT/FILE 路由经 `nl_filesrv_send_response_ka` 走此路径）跨段推进时把**单个局部 `struct iovec cur` 的地址当数组首**传 `writev(&cur, n-idx)`——`&cur` 之后的栈内存并不是 `iov[idx+1]`，第二段发的是野指针内容（本例栈布局下恰好是头缓冲的副本）→ 发出"头+头"、content 段丢失。Windows 版 `WSASend(&cur, n-idx, ...)` 同构同病。属未定义行为，栈布局随编译/优化变化，此前"碰巧正确"的布局在近期构建后翻转暴露。

**修复**（`src/common/nl_filesrv.c`，POSIX/Windows 两分支同构）：发送段改为构造**从 idx 起的临时段数组**（首段带 off 偏移，`m` 段数），`writev(fd, tmp, m)` / `WSASend(fd, tmp, m, ...)`；跨段推进逻辑不变。

**验证**：legacy web 池（`nl_web_force_legacy_pool(1)`）CONTENT `/api` 单请求 = 单头+body、同连接串行双请求各自完整、`Connection: keep-alive/close` 按请求正确；legacy FILE 路由单头+文件内容完整；构建 0 警告 0 错误、ctest **14/14**。裸 nl_server（L634/L795 单发路径）与 REST 分发不经 write_full，复现确认原本正常、未受影响。

### 热路径系统调用合并（strace 实证驱动：accept 顺带取地址 / proxy 首包非阻塞直发 / FILE 内容缓存单发）

**背景**：strace -f -c 全路径实证（改前每请求）：JSON ka 已是 3 个（recv+send+日志 write，最优）；FILE ka 约 10 个（open+fstat+close+sendfile+epoll_ctl×2 等）；proxy 25+ 个（含 getpeername×1、fcntl×5、每请求 socket/connect/close）。按"能合并的合并，不能的记档"逐项处理。

**三项合并**（Linux `netleaf_linux.c`，macOS/Windows 镜像见范围说明）：
1. **accept 顺带取客户端地址（零成本）**：`accept4` 传 `sockaddr_storage` 出参（accept4 本身支持，不增加调用数），格式化存新槽位 `pr_peer_ip`；proxy 构造 XFF 改读槽位——**每请求省 1 个 getpeername**。
2. **proxy 首包发送非阻塞化**：池取出 fd 跳过重复 GET+SET 设非阻塞（池归还不变式：fd 恒非阻塞）；发首包由"切阻塞发+发完恢复"3 次 fcntl 改为非阻塞直发，仅 EAGAIN 时降级切阻塞补发剩余（与旧实现补发语义等价）。新建 fd 每请求 5 个 fcntl → 2 个（注册 epoll 必需），池化 → 0 个。
3. **引擎 FILE 路由接内容缓存（nl_file_cache）**：每请求 stat（mtime+size 复合键，热 reload 保留）→ 锁内 hit；miss 且非 HEAD、≤10MB 锁外读盘回锁安装（每文件一次）；命中且 `fc->len == plan.file_size`（防并发变更致 CL 与 body 不符）且头+body ≤ out_cap → 拼 outbuf 一次 send 发完，不 open；不满足回退 open+sendfile（大文件保持零拷贝）。**HEAD 不再 open**（不带 body）。

**改后实证**：FILE 每请求核心调用 10 → 4（sendfile 0、文件 fd open/close 0、epoll_ctl 每请求 2 → 0，少一轮 EPOLLOUT 往返）；proxy fcntl 5 → 2、getpeername 1 → 0、epoll_ctl 4.6 → 2.1；JSON ka 保持 3。

**性能**（run.py 服务端 CPU 口径，th=32）：**file ka 7.33µs/96.8k → 4.34µs/168.1k（CPU -41%、吞吐 +73%）**；engine1 ka 3.18 → 3.11µs 持平略优；engine1 close 10.70µs（与上节 10.38 同量级）；legacy 对照 2.41µs 未动。

**不能合并的（记档）**：recv/send 方向分离；日志 write 与响应 send 跨 fd（writev 要求同 fd，内核无跨 fd 合并接口）；accept 循环尾 EAGAIN 试探（退出判定）；TCP_NODELAY 每 fd 必需（不从 listen 继承）；新建上游连接的 RCV/SNDTIMEO（超时保护，池化自动省）；close 上游的每请求 connect（连接不可复用，池对 keep-alive 上游生效——探测 poll 换掉 socket+connect+close+setsockopt×2 等约 9 个调用）；epoll_ctl ADD 与 close（内核语义，close 摘 epoll 已在第211轮省显式 DEL）；plan_build 内部 stat（公共层三平台+legacy 共用，改动影响面大于收益）。

**验证**：构建 0 警告 0 错误、ctest 14/14；curl 实测 /small、/proxy/index.html（上游 python http.server）、FILE 均 200 内容一致；压测 ka/file err=0、proxy 6835×200；FILE 热 reload（改文件即生效）、HEAD 不带 body、大文件 sendfile 回退均实测通过。

**范围说明**：macOS/Windows 平台文件已同步镜像（本机无 Apple 工具链，macOS 源码自查）。平台等价落地差异：accept 地址两平台调用本身带出参零额外调用（Windows 走 AcceptEx 地址缓冲直接取 remote 区，免 GetAcceptExSockaddrs，ring 满暂存连接的对端 IP 随 `pr_pending_peer` 同存入槽）；首包发送 Windows 按 WSAEWOULDBLOCK/ioctlsocket FIONBIO 语义降级补发；FILE 单发两平台无 outbuf 状态机，等价为 `writev`/两段 `WSASend` 一次系统调用发完（同 8KB 命中界，大文件仍走 sendfile/TransmitFile 零拷贝）；Windows 另解除 `nl_route_hash_lookup_simple` 的 legacy-only 守卫（引擎 FILE 缓存按 path 查路由需要）。验证：mingw 交叉语法 error 0（含 legacy 宏两态）、三平台括号平衡、`pr_peer_ip` 六类链路齐全、引擎 XFF getpeername 零残留（legacy `nl_handle_request_once` 保留，与 Linux 同类）。

### 访问日志两档化（INFO 紧凑结果行 / DEBUG 原始分发日志）+ 启动端口 INFO + 日志时间戳去时区换算

**两档访问日志**（引擎路径，语义互斥）：
- **INFO 档**（默认）：每请求一行 `"/端点 方法 状态码"`（如 `/small GET 200`、`/nope GET 404`），无对端无字节数。
- **DEBUG 档**：恢复原始分发日志 `方法 路径 <- 对端 (route N)`（带对端与路由类型），**不输出** INFO 紧凑行。
- **WARN 及以上**：两档都不输出。`nl_log_set_level()` 切档。

**生命周期**（存储**按引擎槽位**，`pr_acc/pr_acc_st` 数组随引擎分配；平台侧三助手 `pr_acc_begin/pr_acc_status/pr_acc_flush`，声明与输出格式见 `nl_filesrv.h`）：请求行解析成功 → `pr_acc_begin` 登记 `"路径 方法"`（仅 INFO 级登记，非 malloc 失败路径按需 malloc、flush 即 free）；状态码产生 → `pr_acc_status` 写入槽位；响应完成（`pr_conn_finish`，keep 复用前）或连接关闭（`pr_free_slot` 兜底）→ `pr_acc_flush` 输出并清除，每请求至多一条。**设计教训**：初版用线程局部存储，评审发现引擎事件循环会交错处理多个在途请求（等上游、等客户端可写），后到请求的 begin 会覆盖先到请求的路径——改为按槽位后经 40 路并发 proxy 混合压测（20×200+20×404）验证**零错配**。状态码挂接点：本地路由 build 四分支（404/plan.status）、TRACE 200、REST 响应首行、WS/h2 升级 101、CONNECT 200、**proxy 上游状态行**（`nl_px_upstate` 新增 `resp_status` 字段，`nl_px_feed_response` 头收齐时从首行 `atoi`，随 feed 拷入拷出、reset 清零；写入点在上游字节解析处——上游 `Connection: close` 的响应走"EOF 直接关槽"路径不经完成点，实测 404 场景踩中）。错误响应状态码为唯一例外走线程局部桥：`nl_filesrv_send_error` 只有 fd 拿不到槽位，但其引擎调用点全部同栈直至关槽，`pr_acc_flush` 经 `acc_take_status` 必取走清零（非零窗口不跨请求，legacy/worker 线程写而不读互不影响），错误调用点零改动。

**启动端口 INFO**：Linux/macOS `nl_web_start` 成功路径补 `Web server started on port %d`（引擎与 legacy 两分支；Windows 原有）；nlh `nl_http_server_start`/`nl_http2_server_start` 成功路径补 `HTTP server started on port %d` / `HTTP/2 server started on port %d`（三平台）。nl_server 创建时已有 `Server created on port %d`。

**日志时间戳去时区换算**（`nl_logsys.c`，POSIX）：原每行 `gettimeofday + localtime_r`（时区查询、glibc 内部有锁）改为**启动时记录墙钟基准 + 单调钟基准，每行只读单调钟做加法**：`当前 = 启动时间 + (单调钟 now − 启动时单调钟)`；年月日与"当日零点/次日零点"缓存为整数算术，跨天才调一次 `localtime_r/mktime`。同批热路径削减：`nl__tid()` 线程局部缓存（去掉每行 `syscall(SYS_gettid)`）、换行并入缓冲**单次 write**（去掉每行第二次 write）。代价：NTP 调墙钟不跟随（重启对齐）、DST 切换日时间戳可偏 1 小时（目标环境无 DST，注释注明）；Windows 保持 `GetLocalTime`（无时区库查询的轻量调用，逐行同量级，注释注明取舍）。

**验证**（Linux，构建 0 警告 0 错误，ctest **14/14**）：
- 三档行为实测：INFO = 启动端口 + `/small GET 200` + `/nope GET 404`，无分发行；DEBUG = `Debug mode enabled` + 原始分发行，无紧凑行；WARN = 全静默。同一 keep-alive 连接连续3 请求 → 3 行独立输出。
- proxy 状态链：`/proxy/index.html → 200`、`/proxy/missing.txt → 404`（上游状态，非引擎 404——经 WARN 有无区分）、复用再 200；**40 路并发混合（20×200+20×404）零错配**（按槽位存储的验收用例）。
- 性能（默认 INFO 档=每请求一条紧凑日志，服务端 CPU 口径，th=32）：engine1 ka **3.19µs/req、200k qps**（第96轮无访问日志 2.91µs；第96轮修复前 4.95µs）；legacy ka 2.77µs（无访问日志，不受影响）；engine1 close 10.38µs；ctxt/req 引擎 0.20~0.63 仍低于 legacy 1.01。紧凑行单条成本 ≈0.3µs（时间戳纯算术 + 无 getpeername + 单次 write + tid 缓存）。

**范围说明**：两档语义只作用于引擎访问日志；nl_server 路径沿用 `log_request`（其 INFO 本就含状态码）；legacy worker 池与 nlh 无每请求访问日志，保持不变。macOS/Windows 平台文件镜像经子代理两轮完成（第一轮接两档日志与启动端口，第二轮随按槽位重构转换调用点与槽位数组，`nl_filesrv_acc_*` 三平台零残留）；本机无 Apple 工具链，macOS 源码自查，Windows 过 mingw 交叉语法检查。

### 宿主响应回调（端点 / 设置的头 / 数据 / 来自哪里）

**两个新公共 API**（netleaf.h）：
1. `nl_web_set_host_response_cb(server, cb, user)`——注册宿主响应回调，每次响应完成推送一次 `nl_host_response_t`：**端点**（endpoint，请求路径）、**设置的头**（headers，按白名单过滤后的 `"Name: Value\r\n"` 连续块，上限 8192）、**数据**（data：内存可得的 body；流式如 FILE sendfile 时为 NULL、data_len 为总长度）、**来自哪里**（origin：上游地址或 `"local"` + route：`"路径 类型"` 如 `"/api PROXY"`）。指针仅回调期间有效。
2. `nl_web_set_response_header_filter(server, names, count)`——头白名单（只看指定的头，大小写不敏感；NULL/0 清除=返回全部）。**仅影响回调内容，不改变实际发送的响应。**

**实现**：三平台 `struct nl_web_server` 增 `host_resp_cb/host_resp_user/hdr_filter[32]/hdr_filter_n`；公共过滤与推送 helper（`pr_filter_hdr_block`/`pr_notify_host_response`/`pr_local_type_name`）。触发点：**引擎 local**（`pr_build_local_response` 成功路径）与 **legacy local**（plan_build 后写头前）——CONTENT/FILE/REDIRECT/DIR 统一经 `nl_px_local_plan_build`，一处覆盖全部本地路由类型；FILE 流式按约定 data=NULL+总大小。

**验证**：构建 0 警告 0 错误（期间修复两处插入位置事故：helper 段误插函数体中部、字段插入跨行注释中间，均以锚点脚本校正）；ctest **14/14**；专项 `host_resp_test` **PASS**（curl 请求 `/api`：回调 1 次、endpoint=`/api`、白名单过滤后 headers 仅 content-type 一行、清除白名单后恢复多行、data=`hello-host-resp`、origin=`local`、route=`/api CONTENT`）。

**范围说明**：PROXY 转发响应**有意不接**（代理响应语义与本地路由不同，不在回调覆盖范围）；macOS/Windows 结构字段与 API 同步经子代理完成（源码自查，无本机工具链）。

### 引擎热路径每请求访问日志降级（CPU/请求、吞吐、上下文切换修复）

**问题**（strace 实证）：引擎分发路径 `nl_filesrv_log_dispatch` 默认以 INFO 级每请求打访问日志，单请求 5 个 syscall 中 4 个由此产生（`getpeername` 取对端 + `gettid` 取线程 + 2 次 `write` 写行与换行）；legacy worker 池与 nlh 均无对应日志，引擎独背此税。压测（服务进程独立采样 /proc）：引擎 ka 单请求 CPU 4.95µs / 142k qps，关日志后 3.39µs / 182k——日志占引擎单请求 CPU 三成；且即使把级别调到 WARN 过滤掉输出，`peer_str` 作为 `nl_log` 参数仍先求值，`getpeername` 照付。

**修复**（`src/common/nl_filesrv.c` `nl_filesrv_log_dispatch`，三平台共用）：日志降为 **DEBUG** 级，且在函数入口先判 `nl_log_get_level() > NL_LOG_DEBUG` 再取对端——默认级别下整条路径零开销（一次全局整数比较）。`nl_log_set_level(NL_LOG_DEBUG)` 可完整恢复访问日志（实测 DEBUG 级 106079 条输出、默认级 0 条）。调用点（Linux/macOS/Windows 引擎分发处）与文案不变。

**修复后实测**（同机同窗口，服务端 CPU 口径）：

```
                修复前              修复后（默认级）
engine1 ka      4.95µs/req 142k    2.91µs/req 189k（legacy 同窗 3.65µs/238k）
auto    ka      5.03µs/req 140k    3.05µs/req 217k
engine1 close   12.34µs/req         9.63µs/req（legacy 10.16µs，引擎反超）
128连接 ka      89k qps（崩溃档）   169k qps（auto 194k，legacy 243k）
ctxt/请求       engine 0.27~0.46，legacy 1.00~1.08（引擎低 2~4 倍）
```

**验证**：构建 0 警告 0 错误；ctest **14/14**；ka/close × legacy/engine1/auto × 32/128 连接全矩阵回归，错误数与改前一致。

**遗留观察**（未修，需更多核数环境定位）：引擎单实例高连接（≥128）下吞吐仍比 legacy 低约 30%——CPU/请求已持平，差距在响应批量化的唤醒延迟链（单事件线程批量回包 → 客户端集体唤醒），多实例（auto）可部分回收；多实例扩展效率需在多于 2 核的环境复测。

## v3.1.0-12/07-6b（2026-12-07）

> 版本归属修正：第86/87 轮工作（安全健壮性修补、无头请求与未知方法）归入本条目 6b，不再计入 6a（6a 仅含 12/06 的 REST 路由、访问控制与编译告警修补）。

### 安全与健壮性修补（XFF 截断绕过 / query 越界读 / 空尾项未初始化 / body 静默截断）

**XFF 截断绕过**（`nl_access.c`）：代理头原先复制进 256 字节小缓冲再找最右项——超长 `X-Forwarded-For` 的尾部（紧邻代理追加的真实来源）被截掉，名单按错误 IP 判定可绕过。改为 `acc_hdr_span` **原地定位**（不复制不截断），从值尾部回退逗号取最右项，超长头尾部完整参与判定；顺带省去一次拷贝。

**空尾项未初始化读 + 非法值覆盖**：最右项为空时 `ipbuf` 未写入即被读取（未初始化内存）；非法 IP 文本（如 `not-an-ip`）覆盖 TCP 对端来源后 `inet_pton` 失败不匹配名单——deny 场景等于绕过。修复：`ipbuf` 初始化、空项跳过、候选项 **先经 `inet_pton` 验证合法才覆盖**，非法/空项一律回退 TCP 对端来源。

**长 query 键名越界读**（`nl_rest.c`）：query 预解析中键名截断到 47 后，值长度仍用截断后的 `klen` 计算（`seglen - klen - 1` 被放大），`memcpy` 越过段尾读到相邻内存并串入值——业务回显该参数存在信息泄露。改为用截断前的真实键长计算，值恰好等于实际字节范围。

**body 静默截断执行 handler**（`nl_rest.c` + 三平台 `nl_handle_client`）：`nl_rest_serve` 原先 `min(Content-Length, 已收字节)` 静默缩短 body 交 handler——单次 recv 模型下正常 TCP 分段即触发，handler 拿到不完整请求体。新增返回码 `NL_REST_INCOMPLETE`：body 未收齐**不执行 handler**；`nl_handle_client` 三平台收到后同步补收（正常一包到齐零额外开销），超出请求缓冲回 413。engine/worker 调用前已判齐（引擎按 CL 等待、worker 走 `parse_http_request` 的 INCOMPLETE 等待），不受影响。

**验证**：`test_rest` 扩至 **39/39**（INCOMPLETE/收齐恢复/长键名值完整）、`test_access` 扩至 **49/49**（超长 XFF 尾部不截断/空尾项回退/非法尾项不覆盖）；综合 curl 实测 **26/26**（REST 两条路径 + 分包 POST 头体分次 + token/basic/IP + FRP XFF 开关五场景）；ctest **14/14**；性能无回归（engine1 基线 14038 → 14144、legacy 18624 → 18143 均在噪声带内）。

> 口径澄清：上条"XFF 截断绕过/非法尾项绕过"仅指 **IP 黑白名单层**被错误来源判定影响；Token/Basic 凭据是独立校验层，不依赖来源 IP——IP 层被绕过时凭据门槛依然生效（三层判定顺序：IP 黑名单 → IP 白名单 → 凭据）。

### 无头请求识别 / 未知方法语义 / 测试盲区与移位告警补遗

**无头 HTTP/1.0 请求死等**（三平台 engine REST 接入层）：接入层从请求行之后用 `nl_px_find_hdr_end` 找 4 字节 `\r\n\r\n`——**无头请求**（请求行后即空行，终止符只有 2 字节 `\r\n`）永远找不到，`*hlen < 8192` 时一直 return 等待追加（客户端挂死）。修复：请求行后立即是 `\r\n` 时按**空头区**判定（终止 2 字节、`hdrs_len=0`、body 偏移 `r_hstart+2`，与 serve 内部解析一致），非空头区维持原 4 字节查找。

**未知方法误入 GET 路由**：`nl_px_parse_method` 对未知方法（`BREW` 等）默认返回 `GET`——REST 分发把未知方法当 GET 命中 GET 路由（200）。修复：枚举新增 `NL_METHOD_UNKNOWN = -1`，解析返回 UNKNOWN；REST 分发对 UNKNOWN **不命中任何路由**（含 ANY）——path 命中回 405、否则 404。静态/worker 路径的 `router_find_route(method=-1)` 自然不命中，同样不再误入 GET。

**测试盲区**（"全部通过"不等于无缺陷）：
- **永真断言**：`test_rest` 存在 `cond ? 1 : 1` 三元两分支恒为 1 的 CHECK——无论实现对错都通过。改为验证 body 确实在头块之后（`find_header_block(out)` 后含 `"id":"42"`）。
- **未补 NUL 的 strstr UB**：`rest_build` 分配 `total` 字节不补 `\0`，测试直接 `strstr(out, …)` 读越界（侥幸不崩）。修复：响应缓冲 `malloc(total+1)` 并置 `buf[total]='\0'`（发送仍按 `out_len` 不含 NUL），并新增 `out[out_len]=='\0'` 断言锁死契约。
- **弱断言改精确**：长键名 query 回归从"含 VALUE123 / 不含污染串"两条弱断言合并为精确断言 `"v":"VALUE123"`（带右引号边界，越界串读必失败）。

**405 分支有符号移位补遗**：`allow_mask |= (1 << it->method)` 与 Allow 构造循环 `1 << m`（m 到 31）——有符号 `1<<31` 为 UB（上轮告警修补遗漏项）。改无符号 `1u <<`、`allow_mask` 改 `unsigned`；`it->method<0`（ANY=-1）已有守卫。本项为静态源码修复，随全量构建复跑验证（0 警告）。

**验证**：`test_rest` 扩至 **43/43**（NUL 契约/未知方法 405/404/ANY 不命中/qecho 精确值）、`test_access` 49/49；专项 raw socket 实测 **4/4**（无头 HTTP/1.0 立即 200——修复前死等、`BREW` path→405、无 path→404、正常 GET 回归）；综合实测 26/26 回归；ctest **14/14**；bench engine1 14408（噪声带内）。

### legacy worker 池 keep-alive（h1load ka 模式 err=64 修复与小响应吞吐断崖修复）

**问题**：`force_legacy_pool=1` 的 legacy worker 池为"每请求一连接"设计——响应固定 `Connection: close` 并立即关闭；h1load ka 模式（每线程单连接循环发请求）第 1 请求成功、第 2 请求读到 EOF → err=64（64 线程 × 1 次），keep-alive 压测完全不可用。

**连接级 keep-alive**（三平台 `nl_handle_client` 重构）：拆出 `nl_handle_request_once`（处理单请求，返回 1=可复用 / 0=须关闭 / -1=fd 已由 TLS 隧道内部关闭）+ 外层连接循环（阻塞 recv 复用连接）。判定链：请求侧 `legacy_req_keepalive_buf`（HTTP/1.1 且无 Connection: close）→ 响应侧 `legacy_resp_declares_close`（响应声明 close 则不复用）。各分支落点：
- **FILE/Static content**：`nl_filesrv_send_response_ka`（新增变体）按请求生成 `Connection: keep-alive/close` 头——原共享层固定写 close 是客户端看到 close 的直接来源
- **DIR 目录端点**：`nl_px_local_plan_build` 的 keepalive 参数由固定 0 改传请求判定（错误状态头仍固定 close，`declares_close` 兜底关闭）
- **REDIRECT**：`nl_px_build_redirect_head` keepalive 参数同上
- **REST**：nl_rest 响应不带 Connection 头（HTTP/1.1 默认持久）→ 仅受请求侧判定
- **反代透传 / WS / 各错误响应**：维持关连接（return 0）——透传连接语义不复用、错误后不保持
- **收发超时**：阻塞 recv/send 设 30s（与既有 LEGACY_IDLE_MS 同值）——空闲 ka 连接到期回收，worker 不被挂死

**worker 动态扩容**：keep-alive 连接会持续占用 worker（阻塞等下一请求），固定 16 槽下 64 并发 ka 连接会令 48 个排队饿死（比 err=64 更糟）。start 时 workers 槽位按上限 64 预留（count 仍为 16）；`worker_maybe_grow` **仅在全部 worker 忙碌（active_workers ≥ worker_count，一次原子读即判）且 listen 有积压时**才进入 poll+锁+创建——未全忙时零额外开销（早期版本每 accept 都 poll+抢锁并可能一路建到 64 线程，短连接高 QPS 下 QPS 腰斩，已按基准定位修正）；互斥锁与 `nl_web_stop` 的 running 置 0 配对（stop 在锁内置 0，保证不漏 join）。回退单线程分支不扩容（无人 join）。

**小响应吞吐断崖修复（40ms Nagle 延迟）**：外部复现 h1load ka 长连接场景吞吐异常（4 线程 qps=97、64 线程 qps=397，且 40s 压测时限内跑不完全部请求，被误判为"死挂"）。根因：web 引擎 worker 池 accept（`web_worker_accept`）**漏关 Nagle**——nl_server 双路径与引擎 accept 均已在各自 accept 处关闭，唯独 web worker 池遗漏；keep-alive 连接上响应分段发送（头、body 两次 send）时第二段被 Nagle 扣住，等对端 delayed-ACK（约 40ms/请求）才发出。修复：`web_worker_accept` 补 `set_tcp_nodelay`（Linux 修复 + macOS 同构同步；Windows web worker 池已废弃，AcceptEx 完成处已关闭）。实测同场景：4 线程 qps 97→18698、64 线程 397→18541，单连接 500 请求耗时 20.5s→0.02s；"死挂"实为 40ms×4000=160s 超过压测时限的慢速假象，非死锁（插桩证实全部请求走完响应发送路径）。

**性能基准**（同机同参 `bench_web legacy A 8 4`，全量构建）：旧"每请求一连接" 18514 → 新 keep-alive **15297**。差值来自短连接客户端场景的协议固有代价：服务端响应 `Connection: keep-alive` 后须等客户端 FIN（+1 个往返）才回收连接——与 nginx 等对短连接客户端的行为一致；**keep-alive 复用客户端（h1load ka 模式）无此往返且省去每请求 connect 开销**（该场景修复前 err=64 完全不可用）。引擎主路径不受影响（engine1 13-14k 噪声带内）。

**验证**（Linux 实测；macOS/Windows 同构同步，无本机 SDK 按惯例源码自查）：专项脚本 **7/7 PASS**——req1 响应声明 `Connection: keep-alive`（修复前 close）、req2 同连接再响应（修复前 EOF）、**h1load 式 64 线程 × 单连接 × 10 请求 err=0 / ok=640**（修复前 err=64）、显式 `Connection: close` 请求仍被尊重（响应 close 且服务端关闭）；ctest **14/14** 回归通过。Nagle 修复后复测：4 线程 × 4000 请求 **16000/16000 err=0（0.8s）**、64 线程 × 1000 请求 **64000/64000 err=0（3.3s）**、REST 路径 ka 8000/8000、HTTP/1.0 与显式 close 仍正确关连接；短连接 bench legacy 14694 / engine1 13983（基线带内无回退）。



### 执行路径优化 / 内存占用 / 同类项去重合并（第88轮）

**头区单次定位**（执行路径）：`nl_access_check` 原先 IP 代理头段与凭据段**各扫一遍头区**（`acc_find_hdrs` 调用两次）——合并为进入函数时定位一次、两段复用：同时配置 IP 名单与凭据的请求少一次头区遍历；任一未配置的场景次数不变（`acc_configured` 已短路）。

**同类项去重合并**：
- **`nl_px_hdr_span` 公共化**：nl_access（XFF 最右项、Token/Authorization 头定位）与 `nl_rest_header` 原先各有一份"按行找头名 + 大小写不敏感比较 + 裁空白"循环——收敛为 `nl_proxy_core` 中一份实现，两处调用；bug 修复只落一处。
- **`acc_pref` + `acc_basic_ok`**：Token 分支与仅 Basic 分支原先各写一份大小写前缀比较（`bearer `/`basic `）与 base64 解码恒定时间比对（约 60 行重复）——收敛为两个约 10 行的共享函数，语义逐字保持（含 `strlen(v) > plen` 等价的边界）。

**内存占用**：`rest_build` 响应缓冲 `malloc(total+1)` 补 NUL——以 +1 字节消除 `strstr/strlen` 越界 UB（发送仍按 `out_len`，网络字节不变）；`nl_access_check` 栈缓冲无增长（`ipbuf[64]` 单份复用、`v[512]` token/basic 分支复用单份）；头定位原地指针零拷贝（XFF 场景较修复前的 256 字节复制净省一次 memcpy）。

**验证**：构建 0 警告 0 错误；`test_rest` 43/43、`test_access` 49/49（去重重构后行为逐字回归）；综合实测 26/26；专项实测 4/4；ctest **14/14**；bench engine1 噪声带内（见下方各轮基线）。

### 运行效率与结构优化（三平台解析去重 / 响应 writev 合并 / FILE 路由缓存 / 代理缓冲复用）

**解析与 keep-alive 判定去重**：`parse_http_request`（127 行）与 `legacy_req_keepalive_buf` / `legacy_resp_declares_close` 此前在 Linux/macOS/Windows 各有一份副本（合计约 570 行）——逐字 diff 确认语义一致（差异仅注释措辞与 Windows 缺 `memmem` 的手写扫描），统一下沉 `src/common/nl_proxy_core`：返回码 `NL_PARSE_*` 宏随实现移入头文件，Windows 扫描差异由内部手写匹配消除，三平台调用点经别名宏零改动接回。后续解析类缺陷修复只落一处。三平台 `nl_handle_request_once`（约 400 行 × 3）因依赖各平台结构与 API，本轮不收敛。

**响应发送 writev 合并**：`nl_filesrv_send_response_ka` / `nl_filesrv_send_error` 原先头、body **两次 send**——每请求多一次系统调用，且两次发送都不处理 partial write（只发出一半即返回，客户端按 Content-Length 截读挂死）。合并为单次多段发送（POSIX `writev` / Windows `WSASend` 循环续写，含跨段推进），每请求省 1 次系统调用并修复截断缺陷。

**FILE 路由内容缓存**（三平台）：原实现每请求 `fopen → fseek×2 → ftell → malloc(file_size+1) → fread → fclose → free`——7 步磁盘操作加最大 10MB 的瞬时堆分配（多 worker 并发读同文件时各占一份）。改为 `nl_file_cache`：内容常驻一份（与 CONTENT 路由同理），每请求仅 1 次 `stat` 判定 mtime（纳秒级）+ size 复合键——键变即重读，**热 reload 语义完整保留**（实测改写后 5ms 内新内容生效）。并发安全：槽位指针由路由锁保护，对象内原子引用计数——读者锁内借引用后锁外发送，替换者将旧对象标 `retired`、引用归零才释放；路由销毁与移除路径全部经 `retire` 收口。锁内拷贝路径与类型，顺带修复旧实现解锁后仍使用 `route` 指针的固有风险。

**代理缓冲线程局部复用**（三平台）：反代双向透传缓冲原先每请求 `malloc(65536)` / `free`（分配释放本身的 arena 锁与簿记开销落在热路径上）——改为线程局部静态缓冲懒分配复用，worker 线程数有界、进程退出统一回收。

**验证**：构建 0 警告 0 错误；ctest **14/14**（期间定位并修复 writev 跨段推进缺陷——一次 writev 跨越两个段时后续段已发字节被丢弃导致整段重发，404 响应发两遍被测试"错误响应后真关闭"断言捕获）；bench（改前基线 → 改后）：legacy **B 2011 → 2684（+33%）、C 180 → 297（+65%）、D 9773 → 10616（+8.6%）**、A 15053 → 15080 持平；FILE 热 reload 专项 PASS（初始内容、改写即生效、8 线程并发读 + 60 轮反复改写零撕裂零崩溃）；keep-alive 回归 4 线程 16000/16000（qps 21950）、64 线程 64000/64000（qps 20025）、REST 路径 2000/2000。engine1 的 A/D 场景经 stash 回退对照确认无回退（回退态实测 14992-15099，与改后 15300-15497 同环境差为测量噪声）。macOS/Windows 同构同步，无本机工具链，源码自查（含 `st_mtimespec`/`NL_WIN_TLS`/`LeaveCriticalSection` 与 legacy 宏边界核对）。

### 引擎热路径提速（路由查找接 hash / FILE 取大小 stat 化）

**引擎路由查找接 hash 前置**：`pr_lookup_route`（引擎每请求分发，持 `s->mutex` 全局锁）原为锁内两遍链表遍历——第一遍 strcmp 字面精确 + DIR 前缀，第二遍模式匹配 + 最长前缀，每请求对每条路由做字符串比较。与 legacy 路径同款的 `nl_route_hash_lookup_simple` O(1) 前置：hash 命中（与第一遍字面精确判定完全等价）后做纯指针计数遍历取链表下标（`pr_route_idx` 消费点按下标反查的契约不变，零语义风险），锁内省去全部 strcmp 与模式匹配；hash miss（模式/prefix/DIR 字面不等）回退原两遍遍历。引擎多实例（engineN）下锁竞争是吞吐下降主因，缩短持锁时间的收益随实例数放大。

**引擎 FILE 取大小 stat 化**：`nl_px_local_plan_build` 的 FILE 分支原先为拿一个文件大小走 `fopen → fseek → ftell → fclose` 四步文件系统操作，改 `nl_file_cache_stat` 一次完成（与 legacy 缓存共用同一 stat 封装，三平台含 macOS `st_mtimespec` / Windows `GetFileAttributesExA` 分支）。语义对齐：stat 失败=404，size 取不到/为 0/超限=500。引擎 FILE body 的 sendfile 零拷贝路径保持不变。

**验证**：构建 0 警告 0 错误；ctest **14/14**；同配置 stash 对照（bench 存在双档现象：~15-18k 为常态档、~53-67k 为偶发高峰档，与代码无关——7×2 轮连续复测全部落在常态档，对照须在同档窗口内进行）：engine1 **A 53014 → 54930-55291（+4%）、B 6472 → 7114（+10%）、C 762 → 789（+3.5%）、D 26673 → 27783（+4.2%）**，legacy A 同代码噪声对照 -2% 带内。macOS/Windows 共用 `nl_px_local.c`（自动生效），`pr_lookup_route` 为 Linux 引擎实现，另两平台引擎同构处源码自查。

### 引擎多线程扩展性（全局锁改读写锁分离）

**背景实测**：引擎多实例为 SO_REUSEPORT 架构（每引擎独占 ring、内核四元组分派、无 accept 串行瓶颈，per-engine 槽位与 `__thread` 路由预查缓存均无跨线程共享），但 `struct nl_web_server.mutex` 为单一互斥锁且每请求热路径持锁（`pr_lookup_route` 路由查找、`pr_build_upstream_http` 上游字段复制、CONNECT 名单检查——**三处全是纯读**），4/8 引擎线程在热路径被串行化。另实测确认 bench 默认 8 客户端线程是历史 15-17k 数字的天花板（client32 下 engine1 实达 54526），多实例缩放评估必须加大客户端并发并做同窗口对照。

**改造**：`mutex` 字段 `pthread_mutex_t` → `pthread_rwlock_t`。热路径 3 个纯读点改 `rdlock`（引擎线程并发读，竞争消除）；路由增删与全部生命周期/控制面 API 改 `wrlock`（保持与原互斥锁完全一致的排他语义，非热路径行为零变化）；`unlock` 与 `init/destroy` 同步改名。死锁核查：`pr_lookup_route`/`pr_build_upstream_http` 的全部调用点位于最早 wrlock 区间之前，wrlock 区间内无 rdlock 嵌套。结构为 Linux 局部定义，macOS/Windows 各自实现不受影响。

**验证**：构建 0 警告 0 错误；ctest **14/14**（含 REST/keep-alive/access 专项，锁类型改动未破坏任何路径）；同窗口交错对照（A、client32、3 轮）：e1 中位 17326 / e4 中位 17114 / e8 17509 持平无回退——低档窗口下 e1 单线程已饱和（环境限流），锁竞争收益须在高档窗口或更高并发下显现，本次改造为多线程扩展扫清了结构障碍。

## v3.1.0-12/06-6a（2026-12-06）

### REST 路由能力（两条服务路径接入 + 请求/响应辅助）

**背景**：库只有静态表路由与反代，缺少带路径参数、方法分发的动态 REST 路由，对外接口类应用接入成本高。

**核心层**（平台无关，`include/nl_rest.h` + `src/common/nl_rest.c`，三平台共用）：

- **路由匹配**：按斜杠分段比较；`:name` 捕获单段、尾部独立星号段匹配其后全部路径；按 GET/POST/PUT/DELETE/PATCH 等方法分发（`NL_REST_ANY` 任意方法）；path 命中但方法不符自动回 **405 + Allow 头**
- **请求上下文**：`nl_rest_param`（路径参数）、`nl_rest_query`（query 预解析键值）、`nl_rest_header`（请求头，大小写不敏感）
- **响应辅助**：`nl_rest_resp_status` / `nl_rest_resp_header` / `nl_rest_resp_text` / `nl_rest_resp_json` / `nl_rest_resp_json_obj`（复用 `nl_json_stringify`）/ `nl_rest_resp_html`
- **一站式 `nl_rest_serve()`**：原始请求字节 → 解析 → 匹配 → handler → 完整 HTTP 响应字节；HEAD 自动去 body（Content-Length 保留）、204 去 body

**两条服务路径接入**（无匹配均回退原有处理，可与静态路由/反代共存）：

- **nl_server**：`nl_server_set_rest()` 挂载，legacy 与 worker 两处 handler 调用点优先走 REST
- **Web 引擎**：`nl_web_add_route_handler()` 注册（懒创建路由器），三平台数据驱动引擎在静态表查找前插入 REST 段——Linux epoll / macOS kqueue / Windows IOCP 同构；分包请求（头/body 未齐）保留缓冲等待追加；非 HTTP 字节流（TCP 透传首包）回退原流程按路由类型处理，不破坏隧道
- **方法解析统一**：三平台请求行方法解析改用公共层 `nl_px_parse_method`（9 种方法），修复 PATCH 等此前回退 GET 导致方法分发失准的问题

**示例与文档**：`examples/rest_kv`（Web 引擎 CRUD 全套 + README 手动编译与 curl 命令）；README 新增"REST 路由"特性条目与使用示例章节。

**验证**：构建 0 警告 0 错误；新增 `test_rest` 单测 **32/32 通过**（参数/通配/方法分发/405+Allow/query/HEAD/坏请求）；两条路径 curl 实测 **14/14 通过**（含分包 POST 头体分次到达）；ctest 全量 **13/13 通过**。macOS/Windows 为同构同步（本机无法编译，靠结构对照自查）。

### 访问控制（IP 黑白名单 / Token / HTTP Basic + FRP 代理头选项）

**背景**：服务端缺少认证与来源管控手段，公网暴露时无凭据即可访问，也无法按来源 IP 收敛。

**核心层**（平台无关，`include/nl_access.h` + `src/common/nl_access.c`，三平台共用）：

- **三层判定**（顺序固定）：IP 黑名单命中 → 403；IP 白名单已配置且未命中（含来源未知）→ 403；配置了凭据时须通过其一 → 否则 401（带 `WWW-Authenticate`）。未配置任何凭据时 IP 名单即全部门槛
- **凭据**：Token（`X-API-Key` 或 `Authorization: Bearer`，可注册多个任一匹配）与 HTTP Basic（`Authorization: Basic` 解码比对）同配时任一通过；比对用恒定时间比较防时序侧信道
- **IP 名单**：注册时 `inet_pton` 预解析为二进制，判定只做 `memcmp`；仅精确 IP 匹配（不支持网段）
- **FRP / 反代代理头选项**（`nl_access_set_proxy_peer`，默认关闭）：`NL_ACCESS_PEER_DIRECT` 只认 TCP 对端、代理头一律忽略——客户端可伪造 `X-Forwarded-For` 绕过黑名单，故必须显式开启；`NL_ACCESS_PEER_X_REAL_IP` 优先取 `X-Real-IP`（单跳代理覆盖写）；`NL_ACCESS_PEER_X_FORWARDED_FOR` 取 `X-Forwarded-For` **最右值**（紧邻代理追加的来源，客户端伪造的前缀在左侧不参与）。头缺失回退 TCP 对端，反代后真实客户端参与名单判定、frpc 本地连接不被误封

**两条服务路径接入**（未挂载时调用点指针判空，零开销）：

- **REST 路由**：`nl_rest_set_access()` 挂路由器、`nl_web_set_access()` 挂引擎内部路由器；`nl_rest_serve_from()` 在路由命中（含 405 探测）后、handler 前判定，拒绝响应由本层统一构造（HEAD 去 body 保留 CL）
- **nl_server 全局**：`nl_server_set_access()` 挂载，legacy/worker 调用点进 handler 前判定
- **性能**：纯凭据校验免 `getpeername`（`nl_access_needs_peer` 条件获取）；keep-alive A/B 压测挂载差异为噪声级（约 2~5%，2 核环境波动内），`bench_web` 改动前后 engine1 14038→14711、legacy 18624→18659 无回归

**验证**：构建 0 警告 0 错误；新增 `test_access` 单测 **45/45 通过**（三层顺序/token/basic/恒定比较/代理头三模式/防伪造/守卫集成/1M 快路径）；curl 实测 **19/19 通过**（web token 5 项、nl_server basic 5 项、deny/allow IP 4 项、FRP XFF 开启 4 项与默认忽略 2 项）；ctest 全量 **14/14 通过**。

### 编译告警修补（32 位移位越界 + C99 隐式声明）

**移位越界**：`netleaf_http_common.c` 的 Content-Length 溢出防护写成 `(size_t)1 << 52`——32 位平台（i686/armv7）`size_t` 仅 32 位，移位 ≥ 宽度是 UB 且防护本身失效（clang `-Wshift-count-overflow` 报警）。改为 `val > (SIZE_MAX - 9) / 10`：按平台 `SIZE_MAX` 自适应，严格保证下一步 `val*10+digit` 不越界（64 位上限约 1.8e18，覆盖原 2^52 范围）；补 `<stdint.h>`。

**strcasecmp 隐式声明**：`netleaf_http_tls_common.inc.c` 与 `src/{linux,macos,windows}/optimize/netleaf_http_*.c` 四处 keep-alive 判定用 `strcasecmp` 却未 include `<strings.h>`（部分平台靠上游头传递恰好可见，clang 严格模式报 `-Wimplicit-function-declaration`）。统一补显式 include——Windows 侧为 MinGW 提供的 `<strings.h>`（与 `nl_http_tls_ws.c` 先例一致；`netleaf_module.c` 的 MSVC `_stricmp` 分支不受影响）。

**验证**：clang 17 `-m32 -Wshift-count-overflow` 与 `-std=c99 -Wimplicit-function-declaration` 复现原告警、新写法均干净；gcc 全量构建 0 警告 0 错误；ctest **14/14 通过**。

## v3.1.0-12/05-5c（2026-12-05）

### NL_LANG_ENABLE 编译门控落实（CMake 全局 + 脚本 + 文档）

**问题**：`netleaf_lang.h` 的 API 声明在 `#ifdef NL_LANG_ENABLE` 门控内，未定义该宏时声明被裁剪、`nl_lang_*` 调用静默退化为 no-op 宏（不报错但功能失效）。CMake 路径靠"target 链接 netleaf_lang 时 PUBLIC 传递"自动定义，但存在两类缺口：手动 gcc 编译（文档命令未带 -D）与示例 CMake 的 IMPORTED target（find_library 创建的 target 不继承主工程 PUBLIC 定义）。

**落实**：

- **CMakeLists.txt**：`BUILD_LANG=ON` 时 `add_compile_definitions(NL_LANG_ENABLE)` 全局定义——任何 CMake 构建的 target 都拿到完整声明，漏链 lang 的调用方从"宏退化静默 no-op"变为链接期显式报错；`BUILD_LANG=OFF` 行为不变（退化机制保留）
- **词条表守卫加固**：`nl_log_lang.h` 表条件改为 `NL_LANG_ENABLE && NL_LOG_LANG_IMPL`（仅 `src/lang/netleaf_lang.c` 定义），全局宏下 core 不再生成 static 表（避免 unused 告警回归）
- **5 个编译脚本**（build_all.sh / build_all-Clang.bat / build_macos.sh / build_android.sh / build_android.bat）：cmake 参数显式追加 `-DCMAKE_C_FLAGS=-DNL_LANG_ENABLE` 双保险
- **示例 CMake**：`extension_showcase` target 补 `target_compile_definitions(... NL_LANG_ENABLE)`（IMPORTED target 缺口）
- **文档**（docs/extension_tutorial.md、examples/extension_showcase/README.md）：手动编译命令（Linux/macOS/Windows 与 `-fsyntax-only` 共 6 处）补 `-DNL_LANG_ENABLE`，并注明"不加时声明被门控裁剪、调用静默退化"

**验证**：构建 0 警告 0 错误，ctest **12/12 通过**；flags.make 确认 `netleaf_core` / `netleaf_lang` 均带 `-DNL_LANG_ENABLE`。

## v3.1.0-12/05-5b（2026-12-05）

### 日志来源前缀 [source]（扩展按识别 id 接入）+ 修复对端 IP 显示

**来源前缀**：日志行最前新增 `[来源]` 字段——`[core] [INFO ] [T..] [ts] 消息`。

- 线程局部来源，未设置默认 `core`（netleaf core）；新增 `nl_log_set_source / nl_log_get_source`
- **扩展接入接口** `nl_log_set_source_ext(ext_id)`：与 `nl_extension` 注册表联动——ext_id 必须是已注册扩展的 `library_id`，未注册拒绝（NL_ERROR）；接入后该线程日志行首输出 `[ext_id]`
- 现有唯一带日志的扩展 https 已接入：三平台 `nlh_tls_server_thread` / `nlh_tls_conn_thread` 线程入口设置 `"https"`，TLS 握手/配置失败日志行首输出 `[https]`
- 颜色路径与文件 sink 同步带前缀；`LogSystemTest` 行首断言同步更新

**对端 IP 显示修复**：引擎访问日志的 `peer` 显示 `0.0.0.0:port`。根因——`nl_filesrv_peer_str` 固定用 `sockaddr_in` 接收 `getpeername`，AF_INET6 socket（双栈监听）返回的 `sockaddr_in6`（salen=28）通过 16 字节校验被误解析：`flowinfo` 字段恰好为 0 打印成 `0.0.0.0`，端口字段布局相同所以端口看似正确。改为按 `ss_family` 分派（IPv4/IPv6），v4-mapped `::ffff:a.b.c.d` 显示为纯 v4，纯 IPv6 显示 `[addr]:port`。

**验证**：构建 0 警告 0 错误，ctest **12/12 通过**（LogSystemTest 行首断言更新为 `[core] [INFO ] [T`）。实测：默认 `[core]` 前缀、`set_source_ext("lang")` → `[lang]` 行、bogus id 拒绝、reset 回 `[core]`；引擎/legacy/worker 各场景 peer 显示 `127.0.0.1:port` 正确，中文译文追加不受影响。

## v3.1.0-12/05-5a（2026-12-05）

### 日志英文化 + lang 本地化（英文恒定、译文由 lang 追加）

**症状**：`nl_log` 输出的 39 处中文字面量（访问日志警报、平台事件循环提示、IOCP/TLS 错误等）直接混在日志流里，无英文对照、无本地化机制。

**机制**（安全边界：lang 只能追加、不能篡改原文）：

- 新增 `nl_log_localized(level, code, format, ...)`（[nl_logsys.c](file:///workspace/src/common/nl_logsys.c)）：**英文原文恒定输出**；随后动态解析 lang 扩展的 `nl_lang_get_error`（core 不链接 lang，避免循环依赖），当前语言注册了该 code 的译文、且译文与原文不同（en_us 判重）时，**紧跟再输出一条同 level 的译文行**
- 词条表集中在 [nl_log_lang.h](file:///workspace/src/common/nl_log_lang.h)：`NL_LIB_LOG(0x0009)` 独立词条空间、36 个 `NL_LOGMSG_*` code、en/zh 对照表（en 字段与调用点英文模板逐字一致，zh 占位同构）；表与注册函数在 `NL_LANG_ENABLE` 下生成，core 侧仅取枚举
- 注册落点在 lang 扩展 init（在 lang 中注册）：`nl_lang_init` 调 `NL_LOG_REGISTER_LANG()`
- 39 处中文字面量全部改为英文模板 + `nl_log_localized` 调用（common 3、linux 14、macos 9、windows 9、http 4；三平台同构日志共用 code）

**顺带修复（A1 同构遗漏）**：web 引擎路径缺 `signal(SIGPIPE, SIG_IGN)`——半开连接对端先关后引擎写 404 响应触发 SIGPIPE 杀死整个进程（nl_server/mqtt/router 均已修，引擎漏网）。`nl_web_start` 补齐（Linux/macOS；Windows 无 SIGPIPE）。

**验证**：构建 0 警告 0 错误，ctest **12/12 通过**。实测四组：
1. lang 未加载 → 纯英文
2. lang 已加载 + en_us → 纯英文（译文与原文相同不追加）
3. lang 已加载 + zh_cn → 每条英文后紧跟中文行
4. nl_server legacy/worker 四场景与引擎四场景输出全英文，正常停止无 `accept() failed`，SIGPIPE 修复后半开场景进程存活

## v3.1.0-12/04-4a（2026-12-04）

### 日志覆盖面扩展与停止竞态根治

**症状**：nl_server 与 web 引擎对正常请求、垃圾请求、半开连接三类流量全部零日志——出问题时无从追溯；正常 `Server stopped` 前总伴随一条 `accept() failed: Bad file descriptor` ERROR，让正常关机看似出错。

**根因**：请求处理路径没有访问日志/警报埋点；停止流程先 `close(listen fd)` 再 `pthread_join(listener)`，监听线程阻塞在 accept() 时拿已关闭 fd 返回 EBADF 被当 ERROR 弹出——停止流程的良性竞态。

**改动**：

- **停止竞态根治（Linux/macOS）**：`nl_server_stop` 改为先 join 监听线程再关 listen fd。`running=0` 后监听线程最多一个 epoll_wait 超时（100ms）/ kevent 超时（1s）即退出，join 有界；Windows 本就先 join 后 closesocket，无需改
- **共享层**（`src/common/nl_filesrv.c`、`nl_proxy_core.c`）：新增对端地址格式化 `nl_filesrv_peer_str()`（getpeername+inet_ntop）与方法名 `nl_px_method_name()`；`nl_filesrv_send_error()` 入口统一打 WARN（状态码+原因+对端），一处覆盖三平台 × nl_server/引擎全部错误响应（400/403/404/500/502）
- **nl_server 双路径（legacy + worker 池）**：正常请求 INFO（方法/路径/状态码/响应字节/对端）；垃圾请求 WARN（400 + 首行预览 + 对端）；半开连接 WARN（请求未收齐字节数 + 对端）；空连接 WARN（连上即断）；正常 keep-alive 结束静默。legacy 路径 hangup 分支先读干数据再按解析结果分类；空闲表增 `seen` 字段、worker 增 `served` 标志区分"已处置"与"从未收到请求"
- **web 引擎**：路由分发点 INFO（方法/路径/对端/路由类型）+ 已见标记（Linux 用 `PR_ST_SEEN(0x10)` 位并在 keep-alive 复位时保留，macOS/Windows 状态位 8 个全占改用独立 `pr_seen` 数组）；关闭点按"缓冲有残留→半开 / 未见完整请求→空连接 / 正常结束→静默"三分
- **三平台同步**：Linux 实测验证，macOS/Windows 按同构代码修改并自查（共享层改动天然生效）

**验证**：构建 0 警告 0 错误，ctest **12/12 通过**。实测 nl_server legacy/worker 双路径与 web 引擎的正常 INFO、垃圾 WARN、半开 WARN、空连接 WARN 全部按预期输出，正常 keep-alive 关闭无日志，正常停止无 `accept() failed` ERROR。

### 日志调用点去重（三平台样板收敛共享层）

上一条新增的 5 类日志（正常请求 INFO、垃圾请求 WARN、半开 WARN、空连接 WARN、引擎分发 INFO）在三平台的 nl_server 双路径与引擎里各有同构调用点共约 25 处，每处都内联着相同的 preview 截断/状态码解析/peer 格式化样板。收敛为 `nl_filesrv.c` 中 5 个统一出口（`nl_filesrv_log_request` / `log_bad_request` / `log_half_open` / `log_empty` / `log_dispatch`），平台层调用点缩为一行，日志文案单点维护——后续调整格式只改共享层一处。保留的两处非重复文案：Linux hangup 分支的「对端先关未回400」「对端先关，未响应」是该分支独有语义（macOS/Windows 无 hangup 分类逻辑）。

构建 0 警告 0 错误，ctest **12/12 通过**；三组实测输出与去重前逐行一致。

## v3.1.0-RC1（2026-12-01）

### 跨协议反代可用性修复（h2c body 丢失 / HTTPS 上游 502 / TCP 裸透传）

**症状与根因**：

- **h2c 响应 body 丢失**：h2c 会话响应 200 但 0 字节，客户端报 `Invalid HTTP header field: name: [Content-Type]`。根因是 HPACK 编码器 `hpack_encode_header()` 不将头名小写化，编码出的 `Content-Type` 违反 RFC 7540 §8.2「头名必须小写」，客户端拒收 HEADERS 帧。修复在编码入口统一小写化（同时保证静态表匹配与动态表编解码两端一致）
- **h2c upgrade 升级后断连**：`Upgrade: h2c` 握手已回 101，客户端随即收到断连（curl 56）。根因是升级路径把 HTTP/1.1 升级请求原文灌入会话输入缓冲，而预流（preface）读取优先消费该缓冲，拿请求开头比对 magic 必然失败。修复为升级路径不灌入 `initial`（由 `seed_upgrade` 单独消费），prior-knowledge 路径保持原样
- **HTTPS 上游 502**：`/ssl` 反代回 502，日志报「缺少 nlh_tls_conn_wrap」。根因是 TLS 契约 `nl_px_tls_contract_get()` 首次探测时 https 扩展尚未加载（宿主只调了 web API、未调 `nl_modules_init()`）。修复为契约探测前自动加载扩展（`nl_extension_is_loaded` 判定 + `nl_extension_auto_load()`，扩展注册本身有去重、dlopen 幂等）
- **TCP 裸透传被客户端拒收**：H1 客户端经 `/tcp` 收到 TCP 上游裸字节，curl 报 `HTTP/0.9` 拒收。修复为三平台在 TCP 路由首个上游数据块前包装 `HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n`（TCP 流无长度字段，以 EOF 定界），用 `PR_ST_TCP_HDR(0x20)` 位记录已发、后续裸转发并跳过 framing 解析器

**改动范围**：共享层 `src/http/netleaf_http_common.c`（HPACK 小写化）、`src/common/nl_proxy_core.c`（契约探测自动加载）、`src/common/nl_px_h2.c`（升级路径缓冲），平台层 `src/linux/netleaf_linux.c`、`src/macos/netleaf_macos.c`、`src/windows/netleaf_windows.c`（TCP 包装；Linux 另将 h2c upgrade 检查提升至头收齐处覆盖全部路由，与 macOS/Windows 对齐）。

**验证**：构建 0 警告 0 错误，ctest **12/12 通过**；实测 H1/h2c prior-knowledge/h2c upgrade × 静态/TCP/HTTPS 共 8 场景全部 200 且 body 完整。

### 反代引擎归池僵尸事件修复（P0：上游断开后引擎忙等瘫痪）

**症状**：反代上游连接归池后上游主动断开，引擎线程 CPU 63%+ 忙等，新连接 accept 饿死（curl 000），后续请求全部失败；复现路径「上游 keep-alive 响应 → 归池 → 上游断开」。

**根因**：`pr_conn_release_up`（响应完成归池）与空闲扫描归池两处**只 close 不摘 epoll**——`close()` 会让内核自动摘除（`eventpoll_release`），但池化 fd 被 `nl_px_pool_put` 保留复用、**并未 close**，于是 fd 仍留在 epoll 集内；上游断开产生 EPOLLRDHUP 水平触发永久就绪，事件循环对 `state=0` 的僵尸事件静默 `continue` → `epoll_wait` 立即返回 → 死循环。与 strace 吻合（`epoll_wait=1` 且 events 恒为池化上游槽，1~1.5s 后复现）。

**修复**（`src/linux/netleaf_linux.c`，Linux 独有——macOS 归池前已有 `EV_DELETE`，Windows 走 IOCP 无此问题）：
- 两处归池前补 `epoll_ctl(EPOLL_CTL_DEL)`，与「`pr_conn_close` 靠 close 自动摘除」的既有约定区分开——池化路径**不 close**，必须显式摘
- 事件 data 编码升级为 `fd<<32 | idx | 方向位`（`pr_ev_pack()`，u64 值语义与端序无关；16 处注册点统一），`state=0` 兜底可从高 32 位找回原始 fd
- 事件循环兜底：`state=0` 僵尸事件不再静默跳过，先扫描活跃槽防 fd 号码复用误杀（双字段检查），`epoll_ctl(DEL)` 成功才 `close`（已关闭 fd 的 DEL 必然 ENOENT，内核保证不会误伤）

### IPC endpoint 超长拒绝与内存优化

**关闭遗留项「unix socket sun_path 108 截断」**（本文件 v3.1.0-11/30-3b 自曝）。构建 0 警告 0 错误，ctest **12/12 通过**（含新增回归测试）。

- **`nl_ipc_create` 超长即报错（三平台一致）**：endpoint ≥ 缓冲上限直接返回 NULL，不再静默截断。原缺陷：`memcpy(sun_path, endpoint, strnlen(..., 107))` 截断后 **`unlink(完整路径)` 与 `bind(截断路径)` 指向不同文件**，且客户端 connect 同样截断到同一错误路径——若系统恰有同前缀旧 socket 会**连错服务且零报错**。endpoint 创建后无 setter，create 单点校验覆盖 listen/connect/accept 全部路径；调用方（linkagg 两处）均已判 NULL，安全降级
- **顺带修复 macOS 栈缓冲溢出（真 bug）**：`parse_endpoint` 内部按 `host_len >= 512` 上限拷贝，但 3 个调用点的缓冲均为 `char host[256]`——host 部分 256~511 字符时**越界写栈**。改 `NL_HOST_MAX 256` 超长返 -1（DNS 主机名上限 253，256 足够），`strncpy` 改 `memcpy`（已知长度 + 显式结尾）
- **内存优化**：Linux `struct nl_ipc.endpoint` 由 512 收缩至 **108**（`AF_UNIX sun_path` 硬上限含 NUL），单实例 **520 → 116 字节（-77.7%）**；缓冲即上限，与 create 校验天然自洽。macOS/Windows 无已验证硬上限，保持 512
- **回归测试**（`test_linkagg_pull`，ctest 注册）：600 字符全平台拒绝 + Linux 边界 107 接受 / 108 拒绝

### TCP 引擎优化

**目标：让 TCP 收发路径也快起来。** 构建 0 警告 0 错误，CTest 12/12 通过；bench（场景 A，8 客户端线程 5 秒）：legacy **18420 QPS**（基线 17927，+2.8%），engine1 15243（基线 15336，噪声内——engine1 瓶颈主要在客户端侧连接建立延迟）。

- **engine accept 补关 Nagle（三平台，延迟正确性修复）**：legacy 路径此前已实测「accept 后新连接默认启用 Nagle，小响应包与未发完的请求 ACK 粘连引入约 40ms 延迟」并统一 `set_tcp_nodelay`，但 **engine（web 引擎）三平台 accept 路径全部漏设**——这正是 engine 尾延迟（P99 2000ms）显著差于 legacy 的主因之一。Linux/macOS/Windows 引擎 accept 处均已补上
- **Linux 引擎 accept4**：`accept + 2×fcntl(F_GETFL/F_SETFL)` 3 次系统调用合并为 `accept4(SOCK_NONBLOCK)` 1 次，每连接省 2 次系统调用。macOS 无 `accept4` 保持原样，Windows 走 IOCP 无需改
- **请求头单遍评估 `nl_px_req_eval()`**（公共层）：原热路径 `pr_parse_dispatch` 每请求先调 `nl_px_req_keepalive`（内部完整行扫描：先查 Content-Length、再查 Connection）后又调 `nl_px_req_content_length`（**第三次完整行扫描**），同一请求头被逐行扫 3 遍。新函数一次行遍历同时得出 keep-alive 与 Content-Length，语义与两函数组合完全一致（含 A7 重复 CL 不一致拒绝、chunked 优先判定）。三平台调用点全部切换
- **头终止符定位 `nl_px_find_hdr_end()`**（公共层）：`memchr` 跳到候选 `'\r'`（libc SIMD 加速）替代三平台 4 处逐字节 4 次比较的扫描循环
- **`strcpy` 替代 `snprintf(dst, cap, "%s", src)`**：path 由 `nl_px_parse_request_line` 保证 NUL 结尾且 <4096，三平台 `g_pr_pre_path` 拷贝不再走格式化解析（snprintf 比 memcpy 慢一个量级）
- **`pr_conn_close` 去掉冗余 `epoll_ctl(DEL)`**：`close()` 内核自动把 fd 从 epoll 集摘除（`eventpoll_release`），单线程引擎内无 fd 复用竞态，每连接省 1 次系统调用
- **EPOLLOUT 按需摘除（`PR_ST_EPOUT` 标志位）**：原 `pr_conn_keep` 每个 keep-alive 请求**无条件** `epoll_ctl(MOD)` 摘 EPOLLOUT，但小响应从不挂 EPOLLOUT（只有 send EAGAIN 的慢客户端才挂）——纯浪费 1 次系统调用。新增 `PR_ST_EPOUT(0x08)` 位：5 处挂载点置位、3 处摘除点清位，`pr_conn_keep` 仅在真挂过时才 MOD（慢客户端场景防可写忙等的语义完整保留）

### 审查修复（全项目检查遗留问题）

- **HTTP/2 无正文请求不再挂起**：`h2_dispatch_request` 的 `handler_pending` 原先只看 HEADERS 的 END_STREAM 标志，导致无正文的 GET 被挂起到 DATA 帧才派发，流停在 `OPEN` 而非 `HALF_CLOSED_LOCAL`，3 项状态机断言失败。新增 `h2_request_expects_body()`：声明 content-length 则以它为准，未声明时仅 POST/PUT/PATCH 视为有正文；无正文立即派发，挂起路径保留（保住此前修的 POST body 完整性）
- **语言码严格 `xx_xx` 校验**：`nl_lang_validate_code` 的 lang/country 部分原允许 2-3 位，导致 `zz_bad`（country=3）漏过，与文档 `docs/extension_tutorial.md` 明确的 `xx_xx` 严格 2+2 规范不符。现收紧为均 `== 2`；已注册码仅 `en_us`、`zh_cn`，无兼容影响
- **测试断言纠正**：`nl_lagg_validate_id_format` 对合法 id 返回 `NL_LINKAGG_OK=0`，`test_modules.c` / `test_full.c` 的反向断言（`!= 0`）改为 `== 0`；`test_modules.c` 中 MQTT 可用性断言前补调 `nl_mqtt_init()` / `nl_mqtt_server_init()`（`g_mqtt_available` 仅在 init 内置 1）。ctest **12/12 通过**

### 解析路径优化

- **只复制头部，body 不再重复拷贝**：`nl_http_parse_request` 原先 `malloc(len+1)` 把**含 body 的完整请求**（上限 64MiB）整段复制，随后 body 又要复制进 `req->body`——带 body 的请求等于白做一次 body 级的 `malloc+memcpy+free`。现由 `nl_http_find_terminator` 定位头部终止符，`buffer` 只需 `hlen+1`，body 直接从原始 `data + hlen` 取。**body 字节拷贝次数 2 → 1，峰值瞬时内存减半**（64MiB 请求由约 128MiB 降至 64MiB）。找不到终止符时退回 `len`，行为与原实现一致
- **请求行改手工切分**：`sscanf("%15s %4095s %15s")` 走 locale 感知的通用格式化解析，**实测 200.0 ns/次**；手工定位分隔符 **11.6 ns**，**省 188 ns/请求**。超长直接拒绝而非静默截断，与本项目「头字段超限不再截断」的取向一致；`version` 只取到下一个空白，与 `%15s` 语义一致
- **去掉调用方重复 memset**：4 个服务端路径（linux/macos/windows/TLS）在调 `nl_http_parse_request` 前都 `memset(req, 0, sizeof(*req))`，而该函数**首行已做同样的事**——每个请求白清 12.5KB。`nl_http_request_t` 实测 **12832 字节**，单次 `memset(12832)` **118.8 ns**，4 处已全部移除（保留 `resp` 的 memset，`resp` 没有等价的前置清零）

**3. 三平台同类问题核查**

| 平台 | 事件循环错误处理 | 事件注册返回值 | 结论 |
| --- | --- | --- | --- |
| Linux | `epoll_wait` 出错即 `break` | `epoll_ctl` 未检查 | **本版修复** |
| macOS | `kevent` 出错即 `break`（`netleaf_macos.c:305`） | `kevent(EV_ADD)` 未检查（`:423`） | **本版修复** |
| Windows | `WSAPoll` 返回 ≤0 → `Sleep(10); continue` | `accept` 失败 → `Sleep(10); continue` | 本就正确，无需改 |

macOS 采用与 Linux **完全相同的分级策略**：瞬时错误（`ENOMEM`/`EAGAIN`/`EWOULDBLOCK`/`EBUSY`/`ENOBUFS`）退避 10ms 重试不终止，每连续 100 次告警；致命错误连续重试至 50 次才放弃，且放弃前先置 `server->running = 0`；注册失败即 `close` 并告警。

Windows 之所以无需改，是它本就走了 `prc <= 0 → Sleep(10) → continue` 的重试路径——**这恰好是此次给 Linux/macOS 补上的正确语义**。

**4. 新增 `NL_SERVER_MAX_CONNECTIONS`（默认 4096）**

排查中发现 legacy 路径**没有任何连接数上限**：每个 accept 的 fd 都直接进 epoll，无 cap。连接洪泛下会持续消耗 fd 直至 `RLIMIT_NOFILE`，`epoll_ctl`/`accept` 相继失败，形成资源耗尽。

现新增 `NL_SERVER_MAX_CONNECTIONS`（可被 `-D` 覆盖）。达到上限时 `accept` 出的新连接**立即 `close` 并告警**，不占用 fd、不入事件队列，靠 TCP backlog 自然背压；`server->active_count` 按 `accept→注册`、`关闭→递减` 配对维护，仅作观测用（不参与准入判断，避免与既有连接生命周期重复计数导致永久封顶）。

> 验证：构建 0 警告 0 错误，CTest 12/12 通过。macOS/Windows 无工具链未编译验证；macOS 文件改动前后括号计数一致（-2/-4，源自字符串字面量），结构无误。

### 字节序（Endianness）支持

**排查结论：现有代码本身是安全的，但缺字节序设施。**

全仓扫描三类风险，结果：

| 检查项 | 命中数 | 说明 |
| --- | --- | --- |
| `htons`/`ntohs`/`htonl`/`ntohl` | **62 处** | 网络字节序一律走 POSIX API，天然跨平台 |
| `memcpy` 搬多字节整数（线上数据） | **0** | 唯一命中是 `quictls_recovery.c` 内部 `pns` 数组拷贝，非线上数据 |
| 缓冲区强转整数指针 `*(uint32_t*)` | **0** | 这是最危险的写法（未对齐访问在 MIPS/SPARC/部分 RISC-V 上 SIGBUS），全仓没有 |
| 协议字段手工拼装 | 逐字节 `<<8` | MQTT/WS/HTTP 均为**逐字节显式大端**，与宿主机字节序无关 |

但**全仓没有任何字节序检测宏**（`__BYTE_ORDER__`/`LITTLE_ENDIAN` 零命中），而项目声称支持 ARM / MIPS / RISC-V / **s390x（大端）**——新增代码只能靠猜。

现已在 `include/nl_util.h`（平台无关公共工具层）补上：

- **宿主机字节序检测**：GCC/Clang 走 `__BYTE_ORDER__`（不匹配大端也非小端时 `#error`）；MSVC 恒小端；其余编译器回落小端并注明
- **线上格式读写原语**：`nl_rd_be16/32/64`、`nl_wr_be16/32/64` 与对应 `_le` 版本

原语按**逐字节**实现，因此有三个保证：① 与宿主机字节序无关，同一份代码在大端/小端机器上结果相同；② 天然对齐安全，不像强转 `uint32_t*` 那样在 MIPS/SPARC/部分 RISC-V 上触发 SIGBUS；③ 编译器可优化成单条移位+或运算。网络协议（HTTP/WS/MQTT/TLS/H2/QUIC）一律大端，`_be` 为默认选择，`_le` 留给自定义小端协议。

**已在 `src/common/nl_ws_frame.c` 实际接入**（否则是死代码）：16 位与 64 位长度字段的读写改用 `nl_rd_be16`/`nl_rd_be64`/`nl_wr_be16`/`nl_wr_be64`。`nl_rd_be64` 还顺带补了 **32 位宿主的溢出防护**——`size_t` 为 4 字节时，超大 64 位长度若被截断会变成一个"看似合法"的小长度，随后按它去越界读；现直接拒绝。

**验证**：独立用例覆盖大端/小端读写往返、跨偏移未对齐访问，全部通过；构建 0 警告 0 错误，CTest 12/12（含 WS 帧 12 种长度，覆盖 16/64 位长度字段三段编码）。

> 说明：大端宿主机上的**实际运行验证**需要 s390x/大端模拟环境，本机为小端，未做。

### 高负载下的高可用修复

排查监听循环在宿主机高负载下的失效模式，修两处会导致**服务静默死亡**的问题：

**1. `epoll_wait` 任何非 `EINTR` 错误都终止监听线程**

原实现：

```c
if (nfds == -1) {
    if (errno == EINTR) continue;
    nl_log(NL_LOG_ERROR, ...);
    break;                       // ← 直接退出 while(server->running)
}
```

问题在于 `break` 之后**没有把 `server->running` 置 0**——线程悄悄退出，但上层看到的服务状态仍是"运行中"：accept 停止、`legacy_idle_sweep` 超时扫描停摆，**服务看似存活实则已死**。这正是高负载最典型的失效形态：`ENOMEM`（内存压力）、`EBUSY`/`EAGAIN`/`ENOBUFS`（资源紧张）都是**瞬时**错误，单次出现就打死整个服务。

现已分级处理：

- **瞬时错误**（`ENOMEM`/`EAGAIN`/`EWOULDBLOCK`/`EBUSY`/`ENOBUFS`）：退避 10ms 重试，**不终止服务**；每连续 100 次告警一次，避免刷屏
- **致命错误**（`EBADF`/`EINVAL` 等）：记日志并**连续重试到 50 次**才放弃——单次瞬态异常不再打死服务
- 真正放弃时**先置 `server->running = 0`** 再退出，让上层能感知，杜绝半死状态
- 成功一次即清零连续计数

**2. `epoll_ctl(ADD)` 返回值未检查 → 连接悬挂 + fd 泄漏**

legacy 路径 accept 后直接 `epoll_ctl(...)` 不看结果。高负载下 fd/事件资源耗尽时它会失败，此时该 fd **既不进 epoll 也不会被读**，永远挂在那直到对端超时——连接悬挂、fd 泄漏，且泄漏会加速资源耗尽形成正反馈。

现改为失败即 `close(client_fd)` 并告警后继续，不占用资源。

**未改动**：队列满时的 `pthread_cond_wait` 是正常背压（关停路径有 `pthread_broadcast(&queue_not_full)`，无死锁风险）；accept 内层 `break` 只退出 accept 循环、不退出服务循环，语义正确。

> 验证：构建 0 警告 0 错误，CTest 12/12 通过。属并发路径改动，**未做故障注入测试**（无 server 二进制目标，无法模拟 `epoll_wait` 出错）。

### 畸形请求的状态码修正

`nl_http_parse_request` 只区分 `0` 与 `-2`，而调用方只写了 `if (==0)` 和 `else if (==-2)` 两个分支——**`-1` 没有任何分支接收，`resp->status` 停在初值 200**，畸形请求会回 `200 OK`。TLS 路径虽有 `else`，但也只置 `keep_alive = 0`，状态码同样是 200。

现已区分三种失败：

| 返回码 | 含义 | 状态码 |
| --- | --- | --- |
| `0` | 成功 | 200 |
| `-1` | 请求行格式非法 / 方法·版本字段超长 | **400 Bad Request** |
| `-2` | 头字段超限（值 >4096B / 条目 >64） | 431（原有） |
| `-3` | URI 超过 `NL_HTTP_MAX_PATH` | **414 Request-URI Too Long** |

- 解析侧把原先混在一起的 `-1` 拆开：缺字段/空字段 → `-1`，`path` 超长 → `-3`
- 四个调用方（`netleaf_http_linux.c` / `netleaf_http_macos.c` / `netleaf_http_windows.c` / `netleaf_http_tls_common.inc.c`）补齐 `-3` 与 `else` 分支，均回 `Connection: close`
- 解析返回码回归 6/6：正常 `0`、5000B path `-3`、300B 方法 `-1`、缺版本 `-1`、空请求行 `-1`、首行无 CRLF `-1`

> 说明：该构建配置无 server 二进制目标，**未做端到端 curl 验证**；调用方四份分支结构逐一比对一致，CTest 12/12 通过。

### WebSocket / H2 / UDP 优化与修复

**WebSocket（`src/common/nl_ws_frame.c`）**

- **修复 ≥65536 字节出站帧被静默清空**：`nl_ws_build_frame` 的 8 字节长度循环里 `len >>= 8` 把 `len` 移位到 0，随后 `memcpy(out_frame+10, data, len)` 复制 0 字节、`*out_len = 10`。实测 70000 字节载荷只产出 10 字节头、**0 字节正文**。改为先存原始长度。**这是数据丢失级缺陷**，任何走 WS 发大消息的服务都会中招
- **掩码还原改整字 XOR**：原逐字节 `out[i] = in[i] ^ mask[i%4]`，16KB 帧实测 **11874 ns**；改为把 4 个掩码字节按小端装成 `uint32_t`、整字异步后再逐字节收尾，每个字节结果与原式逐位一致，16KB 帧 **2738 ns（-77%）**
- **两处越界读加固**：① 原只校验 `len < offset+payload_len`，漏算 4 字节掩码，载荷恰在缓冲边界时会越界读 4 字节；② 原用**未裁剪**的 `payload_len` 写结尾 NUL 并回报长度，一旦 `payload_len >= out_cap` 即写越界。现改为 `len < offset+4` + `len-offset-4 < payload_len`，并把写入与回报都裁剪到 `out_cap-1`。当前调用方缓冲都够大，属防御性修正
- 正确性回归：12 种长度（0/1/4/5/125/126/127/1000/65535/65536/70000/200000，覆盖三段长度编码）**全部一致**

**HTTP/2（`src/common/nl_px_h2.c`）**

- `nl_h2_next_header` 找 `"\r\n"` 与 `':'` 由**逐字节比对**改为 `memchr`（libc SIMD 实现），逐行遍历头块时不再每字节两次比较
- `nl_h2_skip_req_header` 加**首字节分派**：候选表首字母只有 `c/k/p/t/u/h/e` 七种，先挡掉再进大小写不敏感比较——原实现每个头都要跑满最多 9 次全串比较

**UDP（`src/linux/netleaf_linux.c`）**

- 边沿触发收包循环里 `inet_ntop` **每个数据报都执行**（每次约上百纳秒），但只有 `udp_handler_v2` 需要对端字符串；改到 v2 分支内，v1 handler 下不再白算

**TCP**：HTTP/1 路径的头扫描与重复扫描已在上两版优化（见 `v3.1.0-11/30-3b`、`v3.1.0-RC1` 解析小节）；此次未再发现 TCP socket 层可安全优化的热点。

### 三平台覆盖核对

| 改动 | 归属 | Linux | macOS | Windows |
| --- | --- | :-: | :-: | :-: |
| WS 帧修复 + 整字掩码（`nl_ws_frame.c`） | `src/common/` 共享 | ✓ | ✓ | ✓ |
| H2 `memchr` + 首字节分派（`nl_px_h2.c`） | `src/common/` 共享 | ✓ | ✓ | ✓ |
| HTTP 解析三处优化（`netleaf_http_common.c`） | `src/http/` 共享 | ✓ | ✓ | ✓ |
| `out_bc` 出参（去重复扫描） | 各平台调用点 | ✓ | ✓ | ✓ |
| 移除调用方重复 `memset` | 各平台调用点 | ✓ | ✓ | ✓ |
| UDP `inet_ntop` 仅 v2 需要时执行 | 各平台独立实现 | ✓ | 本就正确 | ✓ |

> UDP 一项：macOS 原本就把 `inet_ntop` 放在 `udp_handler_v2` 分支内，无需改动；Windows 原为无条件执行，此次加守卫——**守卫必须留在 `WSARecvFrom` 重投该槽之前**，重投后 `addrbuf` 已归还内核，挪到后面会读到下一个包的地址。
>
> macOS / Windows 两平台**无工具链，未编译验证**；`nl_ws_frame.c` 与 `nl_px_h2.c` 已用独立测试覆盖（12 种帧长度全通过）。

### 体积 / 占用 / 启动速度的核查结论

- **启动速度：无可优化项**。全仓无 `__attribute__((constructor))`、无 `GLOBAL__sub_I` 符号、`.init_array` 仅 8 字节（1 项默认条目），`nl_extension_init_all` 是显式公开 API 而非自动执行。`dlopen(RTLD_NOW)` 实测 **145~180 µs**，纯 ELF 重定位开销，**没有可延迟的初始化**
- **体积：0 个无用导出符号**。对 522 个导出符号逐一核查——非公开头且内部引用 ≤1 的为 **0 个**，库无死重。`-ffunction-sections -Wl--gc-sections` 实测仅省 **32 字节**（链接器本已做得足够好），不采纳。TLS 侧 mbedtls 配置**保持不动**
- **占用**：见上文 body 拷贝 2→1、峰值瞬时内存减半

### 实测口径

```
cmake --build build/v4b  → exit 0，warning 0，error 0
ctest                    → 100% tests passed, 0 failed out of 12
.text                    → 287670 字节（上版 287588，+82 字节）
解析（纯头部，min of 10）→ 1082.1 → 893.2 ns（-17.5%）
```

> 说明：`.text` +82 字节来自手工切分分支代码，换取每请求约 307 ns（188 + 119）的解析开销下降。端到端吞吐提升需压测环境确认（`bench-v56-tests/` 不在本工作区）。

### 变更记录（文档）

- 原 `## v3.1.0（2026-11-22）` 标题更正为 `## v3.1.0-11/22-1b（2026-11-22）`，与本仓库「主版本-日期-序号」的既有命名法对齐

## v3.1.0-11/30-3b（2026-11-30）

### 构建告警清零（52 → 0）

- 干净全量重建（`-DCMAKE_BUILD_TYPE=Release -DBUILD_TESTS=ON`）实测 **52 条警告 / 0 错误**，与此前「Linux 零错误零警告」的声称不符。逐类修复至 **0 警告 0 错误**，ctest 12/12：
  - **隐式函数声明 / LTO 类型不匹配（6）**：`CMAKE_C_STANDARD 99` 触发 `__STRICT_ANSI__`，POSIX 原型被隐藏，按文件补 `_GNU_SOURCE`——`nl_logsys.c`（`syscall`/`localtime_r`）、`nl_filesrv.c`（`localtime_r`，**该处 `-Wlto-type-mismatch` 是真隐患**：隐式声明下返回值被当 `int`，与 `time.h` 原型不符）、`test_uri.c`（`symlink`）、`test_mqtt_server_loopback.c`（`usleep`）、`test_variable_substitution.c`（`setenv`）
  - **忽略返回值（2）**：`test_uri.c` 的 `chdir` 改用本文件既有 `CHECK()`
  - **恒真判断（2）**：先查声明再定性——`nl_script_result_t.result` 与 `paths[16][256]` 均为**内嵌数组**，地址不可能为 NULL，删除冗余判断后语义不变；顺带把未初始化栈数组改为 `= {{0}}`
  - **已废弃 API（7）**：内部实现文件定义 `NL_HTTP_INTERNAL_BUILD`（与 9 个平台文件既有约定一致）；`test_http_frames.c` 改用短名 `nlh_resp_file`
  - **未使用函数（14）**：`test_all.c` 7 个是 main() 中被注释禁用的用例（含 "Temporarily disabled for crash debugging"），加 `__attribute__((unused))` 保留待重开；其余为纯死代码，见下节直接删除
  - **-Wpedantic（6）**：`netleaf_module.c` 三处 `dlsym` 强转改 union 转换（照 `PX_TLS_BIND` 既有写法）；`netleaf_mqtt.c` 重复 typedef 收敛到头文件前置声明；两处 `char data[0]` 改 C99 柔性数组成员 `char data[]`（已核对全部用法均为指针访问，布局不变）
  - **strncpy 可能截断（4）**：改 `memcpy + strnlen` 显式限长，前置 `memset` 已保证 NUL 结尾，行为逐字节一致
  - **超长字符串（2）**：`netleaf_vue.c` 内嵌前端资源超 ISO C99 要求的 4095 字节下限，文件级 pragma 抑制并注明原因

### 死代码清理与遗留问题定性

- 删除 7 个 static 死函数（`netleaf_mqtt.c` 6 个、`netleaf_lang.c` 的 `nl_lang_var_free_value`）。**动手前先 `grep include/` 确认零命中**，不涉及任何公开 API；删除前已核对全部 `value_str` 释放路径，确认无内存泄漏
- 此前复测中 5 项「未修」逐项定性：
  - **A7/A8/A9（nlh 面）实为上一批改动已修**——复测所用的 121b250 干净版不含该批改动，diff 可证（CL 解析由 `strtoul` 改纯数字校验 + 重复不一致返 `-2`，chunked 由 `return 1` 改 `return -2`，`netleaf_http_linux.c` 新增发 400 分支）
  - **A4 router 静默连接挂死（本次修复）**：`router_server_thread` 的阻塞 `recv` 完全无超时，一个连上不发数据的连接会卡死整个单线程服务循环。accept 后按本文件既有 5s 约定设 `SO_RCVTIMEO`/`SO_SNDTIMEO`，超时走既有 `close` 分支踢除
  - **legacy keep-alive 属范围误读，按设计非缺陷**：web 引擎 legacy 池是「每请求一连接」的既定设计（注释与 CHANGELOG 同源表述），上方复用声称的字面范围是 legacy 单线程路径且实测有效。已在对应条目补「适用范围澄清」，源码零改动
- **遗留（未修）**：unix socket `sun_path` 仅 108 字节而 `endpoint` 为 512 字节缓冲，超长会被静默截断导致连到错误路径；当前测试未触发，建议改为超长即报错

### HTTP 头扫描性能优化

- `nl_http_ci_prefix` 改 `static inline`，由 `NL_CI_PREFIX` 宏传入 `sizeof(lit)-1`：原先 `lit` 走 `const char*` 形参，编译器折叠不了 `strlen`，每次调用都 `call strlen@plt`，且函数未内联（反汇编实证）
- 头行循环加**首字节分派**：只有 `C/c`、`T/t` 开头的行才进前缀比较，9 头请求的比较调用从约 15 次降到几次
- `nl_http_find_terminator` 由**逐字节 4 字符比较**改为 `memchr` 跳到候选位置再校验（SIMD 加速）——原实现在整个缓冲上每字节做 4 次比较，一次请求上千次；同时转 `static`，原先经内部宏导出为全局符号，同库内调用也要走 PLT
- 同进程 A/B（新旧实现同一二进制内交替计时，8 轮中位数）：**9 头 504.5 → 153.1 ns（-66.3%）**，3 头 -52.2%，1 头 -38.3%

### 消除重复头扫描（内部 API 改动）

- 原先 `nl_http_read_request_full` 内部已扫描，返回后调用方再调 `nl_http_request_body_complete` 把**同一缓冲重扫一遍**才能判 400/413——两步结果完全重复
- `nl_http_read_request_full` 增加 `int* out_bc` 出参（-1 非法 / 0 未收满 / 1 完整，取值与原函数一致），5 处生产调用点改用它，**删除已无调用者的 `nl_http_request_body_complete`**
- 该符号不出现在 `include/` 任何公开头，`NL_HTTP_INT_API` 属内部导出，**不影响外部程序调用的 API**
- 读取路径实测 1186 → 330.7 ns（-72%）；扫描总开销 `2×504.5` → `1×153.1`（-85%）。**均为微基准数据，端到端收益待压测确认**
- **未做**：`nl_http_parse_request` 仍会把头再解析一遍（第 3 遍），合并收益更大但需跨模块传递解析结果，另行安排

### 实测口径

```
cmake --build build/verify-linux  → exit 0，warning 0，error 0
ctest                             → 100% tests passed, 0 failed out of 12
.text                             → 287442 字节（本版起点 287588，净减 146 字节）
```

## v3.1.0-11/28-2b（2026-11-28）

### 合并同类项（三平台去重，第一批）

- **method 解析**：三平台 legacy 路径各 9 行 `else if` 链统一为公共层 `nl_px_parse_method()`（与 `nl_http_parse_method` 语义对齐：区分大小写、未知回 GET）
- **TRACE 响应头**：三平台 `snprintf` 块统一为 `nl_px_trace_header()`（200 + message/http + CL + Connection 随 KA）
- **CONNECT 白名单**：三平台匹配循环统一为 `nl_px_connect_allowed()`（ASCII 折叠大小写，**顺带消除 Linux/macOS `strcasecmp` 与 Windows `_stricmp` 的差异**）、登记主体统一为 `nl_px_connect_allow_add()`（平台层只留互斥锁）、`ok_hdr` 字面量统一为 `NL_PX_CONNECT_OK_HDR` 宏
- 合计 15 处拷贝 → 5 个公共定义，净删约 120 行；`netleaf.h` 枚举经 `netleaf.h` include 复用（无循环依赖）

### WebSocket 帧层公共化（第二批）

- 三份 `src/*/optimize/netleaf_websocket_*.c` 中完全相同的纯逻辑抽为 `src/common/nl_ws_frame.c/.h`：`nl_ws_sec_accept`（SHA1+Base64 转发包装）、`nl_ws_build_101_response`、`nl_ws_parse_frame`（掩码+125/126/127 变长）、`nl_ws_build_frame`（三段式长度）；签名无 fd/平台类型，`CMake NETLEAF_COMMON_SOURCES` 收录
- 三文件各删 96~113 行（合计 317 行），保留 recv/send 薄包装、accept 线程与 `nl_ws_server_*` 结构
- **修复既有握手 bug**：`ws_key += 17` 只跳到 `:`（`Sec-WebSocket-Key:` 实为 18 字节），key 首字节含冒号导致 Sec-WebSocket-Accept 恒错——此前无本地握手测试未暴露，用例 q 接入后立即捕获并修复（`+18`）；独立 WS 服务器同源受益

### WebSocket 进入 Web 引擎（HTTP 与 WS 同端口）

- 新增 `nl_web_add_ws(server, path, on_message, on_close, user_data)`（三平台，`netleaf.h`）：path 精确匹配；路由类型新增 `NL_ROUTE_TYPE_WS`（route 结构加 `ws_on_message/ws_on_close/ws_user_data` 三字段）
- **升级判定**（路由命中 WS 类型后）：`Upgrade: websocket` + `Connection` 含 `upgrade` + `Sec-WebSocket-Key` 非空 → `nl_ws_build_101_response` 发 101 → 切 `PR_PHASE_WS` 帧阶段；不满足升级头按普通路由处理（plan 未命中回 404，行为与现状一致）
- **帧阶段**：累积缓冲按需扩容（单帧入站上限 1MB，超限关连），半帧等下次读事件（复用"未收齐等事件"模式）；完整帧 `nl_ws_parse_frame` 派发——PING 自动回 PONG 后派发、CLOSE 回帧后关连接（`on_close` 每连接恰好一次）、TEXT/BINARY 进 `on_message`；回调内 `nl_web_ws_send` 推送（服务端帧不掩码、单帧出站上限 64KB、回调在事件循环线程内同步执行无跨线程问题）
- **脱离 HTTP 状态机**：升级连接不再走 `pr_conn_finish`/DRAIN/KA 收口，EOF/错误/协议违规直接关；legacy 每请求一连接路径不支持升级；H2/h2c 移交路径不碰
- 测试：新增用例 q（101 + `Sec-WebSocket-Accept` 标准值断言、同端口 conn2 普通 GET 200 并存、掩码 TEXT 帧 echo、CLOSE 后连接断开）
- 实测：Linux/Windows 双平台构建 0 错误、全量 ctest **12/12**（含新增 HttpsWsTest 16 断言；WebEngineTest 126 断言全过）；macOS 同构改动完成代码自查（无本机工具链未编译）

### WSS 同端口（HTTPS 与 WSS，方案②A）

- 新增 `nlh_tls_server_set_ws_handler(srv, on_message, on_close, user_data)` 与 `nlh_tls_ws_send(conn, data, len, opcode)`（`netleaf_http.h`，回调签名与引擎版完全一致可互换，但 conn 为 TLS 会话句柄须用 `nlh_tls_ws_send` 推送）；`struct nlh_tls_server` 加三字段
- **h1 会话升级分支**（三平台 `netleaf_http_tls_*.c` 同构）：parse 成功且注册了 WS 回调 → `nlh_is_ws_upgrade`（`Upgrade` 精确匹配 + `Connection` 多值不区分大小写子串 + Key 非空）→ 发 101 → `nlh_tls_ws_session` 帧循环（阻塞 TLS 收发、每连接一线程，与 h1 会话同模型）；101 构造失败落回普通 handler
- 帧循环与引擎同语义：累积缓冲 1MB 上限、PING 回 PONG 后派发、CLOSE 回帧后结束、结束统一 `on_close` 一次；mbedTLS 单次 16KB 写上限循环发完
- CMake：`netleaf_https` 目标自编一份 `nl_ws_frame.c`（internal 符号不跨 DLL 导出，`netleaf_core` 内那份供 websocket 三平台用）
- **WSS 帧逻辑抽公共**：三平台 tls 文件中完全相同的 WSS 段（升级判定 + 帧循环 + 发送，各 5602 字节）抽为 `src/http/nl_http_tls_ws.c/.h`（`nlh_is_ws_upgrade` / `nlh_tls_ws_run` / `nlh_tls_ws_send`），三平台升级分支改为一行调用——未来帧语义只改一处；宏区（TLS 后端切换）与平台文件 L28-55 一字不差复制，避免头依赖问题。整文件其余部分（客户端 socket API 平台差异大）仍留平台层，仅记录不全抽
- **流式 TLS 客户端 API**：新增 `nlh_client_write(client, data, len)`（循环发完，0 成功/-1 失败）与 `nlh_client_read(client, buf, len)`（阻塞读，>0 字节数 / <=0 关闭），复用既有 static 收发函数，三平台同构；供 WS/自定义协议在 TLS 连接上裸收发（`nlh_client_request` 一发一收模型不适用场景）
- **运行时用例**：新增 `test/test_https_ws.c`（HttpsWsTest，端口 18991，16 断言）——TLS 起服（mbedtls server1 自签，`NL_TEST_CERT_DIR` 宏注入路径不硬编码）、conn1 WS 升级 101 + `Sec-WebSocket-Accept` 标准值、conn2 同端口 HTTPS 200 并存、掩码 TEXT echo、CLOSE 后 `on_close` 恰好 1 次、HTTPS body 校验；Windows 侧测试自行 WSAStartup（不经过引擎）


### HTTP TRACE / CONNECT 方法支持

- 核心枚举 `nl_http_method_t` 新增 `NL_METHOD_TRACE` / `NL_METHOD_CONNECT`，优化层 `nlh_http_method_t` 新增 `NL_HTTP_TRACE` / `NL_HTTP_CONNECT`，`nl_http_parse_method()` 识别两种方法；三平台 legacy 路径 method 字符串解析同步补齐（macOS 顺带补齐缺失的 HEAD/OPTIONS）
- **TRACE 回显（RFC 9110 §9.3.1）**：引擎在 body 剥离**之前**取原始请求字节（剥离会 memmove 掉头块），构造 `200 OK` + `Content-Type: message/http`，body = 请求行+头，`Connection` 随状态机 KA 位；发送后走统一收口，TRACE 后同连接可继续复用；本地路由 404 时按路径正常拒绝
- **CONNECT 真隧道（方案A + 白名单）**：新增 `nl_web_connect_allow(server, host, port)`（最多 16 条、port=0 任意端口、**空名单默认拒绝全部**）；CONNECT 分支插在路由查找之前（`host:port` 查表必 404），按白名单校验（不区分大小写）→ 403；建连失败 502；成功回 `200 Connection Established` 后进入原始字节双向泵（复用现有隧道机），隧道结束双端 close 回收
- 测试：新增用例 o（TRACE 200/message/http/回显请求行与自定义头/keep-alive 复用，8 项断言）、用例 p（本地 echo 服务器隧道往返 + 白名单 403 拒绝）

### WSS（WebSocket over TLS）

- 新增 `nl_ws_server_enable_tls(server, cert_file, key_file)`：独立 WS 服务器可选 TLS（PEM 路径由调用方传入，不硬编码密钥）；未 enable 时与明文行为完全一致
- 新增平台无关运行时后端 `src/common/nl_ws_tls.c/.h`：核心库不直接链接 TLS 扩展（tls3/tls2 反向链接核心，硬链会循环依赖/Windows 构建死锁），改为 dlopen/LoadLibrary 加载 `netleaf_tls3`/`netleaf_tls2` 并解析符号（tls3 优先回退 tls2）；每连接一个服务端 TLS ctx（10s 握手超时），统一 `nl_ws_io_recv/send` 在 conn==NULL 时走明文
- 三平台 WS 线程接线：accept 后 TLS 握手 → HTTP 升级握手 → frame 读写全部走 TLS，关闭前释放 ctx（明文为 no-op）；mbedTLS 单次写 16KB 上限在发送侧循环处理
- 顺带修复 macOS WS 客户端线程野指针（原把已 free 的 fd 指针强转 server），改用 `ws_thread_arg_t` 传递 server+fd（与 Linux 对齐）
- 实测：Linux 自签证书 + `openssl s_client` TLS 握手成功；明文路径 ctest 回归无变化

### 内存优化

- 核实三平台 `pr_free_slot` 回收本就齐全、空载无每槽预分配、`pr_hbuf_out` 本就按需——非泄漏
- **`pr_outbuf` 8KB**：accept 处预分配改为本地路由构造响应时首次懒分配（Linux/macOS）
- **`pr_up_buf` 64KB**：proxy 分发处预分配改为首次收到上游数据时才分配（Linux/macOS）——上游未响应的连接（含 HTTPS 隧道等待期）从 ~72KB/条 降至 ~16KB/条
- 实测（Linux）：空载 1.9MB → 1.79MB；2000 连接 5776KB → 5716KB（本地路由场景差异小，收益主要在 proxy 场景）

### TCP/UDP 通用服务器性能

- **TCP_NODELAY**：Linux/macOS `nl_server` accept 后（worker 池与 legacy 单线程两路径）补设，小响应不再受 Nagle 延迟；Windows AcceptEx 路径已有
- **每连接 malloc 消除**：Linux/macOS worker 路径请求缓冲改 worker 线程级复用、legacy 路径改 listener 线程复用（顺带删除 Linux 死代码缓冲）；Windows UDP 16 槽接收环每包 `malloc/free` 改栈缓冲，消除分配失败丢包分支
- worker 污锁经核实已是最短临界区（入队/出队各一次、处理期不持锁），不合并（有丢唤醒风险）；nl_server 无静态文件 read+send 路径，sendfile 不适用

### Linux 编译警告清理

- `nl_px_local.c` const 丢弃（原地规范化确认可写后强转）；`netleaf_linux.c` `nl_web_open_listen` 第 5 参误传 `&opt` 指针（**真 bug**，改传值）；toml 序列化 switch 补 `NL_TOML_NULL`/default
- `nl_px_h2.c` 4 处 `%s` 格式截断改 `strnlen+memcpy` 有界拷贝；H2 preface 字面量 25B 塞 24B 数组改尺寸 +1；路径/上游拼接 3 处改手写有界拼接（放不下走 404/截断）
- Windows `__declspec(thread)` 在 MinGW 下告警 → `NL_WIN_TLS` 宏按 `_MSC_VER` 分流
- 实测：Linux 构建 0 警告 0 错误；Linux/Windows 双平台全量 ctest **11/11**

### Web 引擎 keep-alive 连接复用与稳定性修复

修复引擎线程模型压测报告中的全部 5 项缺陷（三平台 Linux/Windows/macOS 统一状态机）：

- **keep-alive 语义修正（缺陷1）**：新增公共层 `nl_px_req_keepalive()` / `nl_px_req_content_length()` 判定请求 framing；本地路由统一等完整头后按 ka 设 `PR_ST_KA` 位、剥离 body（未到则记 DRAIN），响应完成走 `pr_conn_finish` 收口——按 KA 位真复用或关闭，响应头 `Connection` 与实际行为一致；错误响应（>=400）固定 `Connection: close`
- **流式响应后连接状态污染（缺陷2）**：SERVE_FILE/SERVE_OUT/proxy 各完成点统一走 finish 收口，文件路由响应完后同连接下一请求不再返回 400；body 分段转发补 `*hlen=0` 防跨段累加
- **连接耗尽 fd 泄漏（缺陷3）**：Linux HUP/ERR 路径两端 fd 均 close+epoll DEL（原上游错误时客户端 fd 泄漏）；macOS EV_ERROR 双端收口、pump 补 `rc==0` 处理、空闲扫描回收前 EV_DELETE
- **引擎线程饥饿（缺陷4）**：新增线程本地路由预查缓存（`g_pr_pre_route`/`g_pr_pre_path`，Linux/macOS `__thread`、Windows `__declspec(thread)`），plan_build 免二次拿路由表锁；Windows dispatch 两次临界区合并为一次
- **proxy 复用（方案E）**：分发时保留 KA 位，完成点（上游 DONE 且无剩余）上游归池 + 客户端按 KA 位复用/关；管道化残留 Linux 递归 dispatch 处理，Windows/macOS 拒绝复用直接关（顺序请求不受影响）
- **DRAIN 阶段**：请求 body 未收完先精确计数收完（Linux 独立事件分支、Windows `pr_post_drain_recv` 按 8KB 分段 post、macOS 同构），再定复用或关闭，防带未读数据 close 触发 RST 冲掉响应
- **测试（缺陷5）**：`test_web_engine.c` 新增长连接用例——l（同连接二次请求 + 404 真关断言）、m（1MB FILE 后复用非 400，Windows SKIP）、n（POST body 延后到达 DRAIN 后复用），断言 75→80
- 实测：Linux/Windows 双平台全量 ctest **11/11**；keep-alive 压测全轮 fail=0，QPS 随引擎线程 1→2→4 递增（15632→23026→25020），500 并发长连接无耗尽；macOS 改动完成代码自查（无本机工具链未编译）

### TLS 三平台全文件去重

- `netleaf_http_tls_{linux,macos,windows}.c` 实测重复度 97%（878/861/855 行，linux↔macos 相同 849 行），差异仅注释与 POSIX/Winsock API。平台无关段全部抽为：
  - `src/http/netleaf_http_tls_common.inc.c`（文本 include，非独立编译单元）：客户端收发/流式 write·read/connect/close/request、TLS 后端宏块、`struct nlh_tls_server`、H2/H1 会话（含 keep-alive 与 WSS 升级分支）、连接处理体 `nlh_tls_conn_process`、回调注册器、destroy、短名转发
  - `src/http/nl_http_tls_backend.h`：`NL_HTTPS_TLS_*` 后端别名（原三份逐字相同的宏块）
- 平台文件只留：系统 include、平台宏（新增 `NL_HTTPS_SEND/RECV/TO_INT/STRDUP` 四个差异抹平宏）、线程入口签名（`void*` / `DWORD WINAPI`）、accept 循环、`create/start/stop`
- 三平台合计净删约 1300 行；今后 TLS 纯逻辑（如帧语义、请求解析）只改一处
- 验证：Linux/Windows 构建 0 错误 0 警告、全量 ctest **12/12**；macOS 同构改动代码自查（无本机工具链）

### 移除 MSVC 支持

- **删除** `build_all.bat`、`build_all-MSVC.bat`；CMake 移除全部 `if(MSVC)` 分支（Release `/O2`、LTO `/GL /LTCG` 提示），Windows 一键脚本保留 `build_all-Clang.bat`（LLVM-MinGW）
- **文档同步**：README.md / README_EN.md / .github README_ZH-CN、PROJECT_STRUCTURE / wiki（README、Installation、Quickstart、Troubleshooting、MQTT、MQTT-Server、Extension）/ docs/extension_tutorial 中 MSVC、Visual Studio Developer Command Prompt、`cl` 链接示例全部替换为 MinGW/LLVM-MinGW 写法
- **移除原因**：
  1. 项目近期全部 Windows 构建与测试均基于 MinGW（`build_mingw_x64`，ctest 12/12），MSVC 脚本长期未维护、未验证（本机无 VS 环境，无法运行验证）
  2. 代码已事实依赖 POSIX 兼容层：Windows 路径使用 `strcasecmp`（MSVC CRT 无此函数，仅 `_stricmp`）、CMake 全局下发 `-Wall -Wextra -Wpedantic`（GCC/Clang 选项）——MSVC 编译当前源码必然失败，保留"文档宣称支持但实际构建不过"属误导
  3. 双工具链适配成本高于收益：Windows 官方支持收敛为 MinGW-w64 / LLVM-MinGW，与 README 既有推荐一致
- 第三方 `third-party/mbedtls*` 内的 MSVC 判断属上游原样保留，不随本次移除

### 审查问题修复（SIGPIPE / MQTT 认证限流 / HTTP 边界）

- **A1 SIGPIPE**：MQTT server init 与 legacy HTTP 两线程入口全局 `signal(SIGPIPE, SIG_IGN)`——half-open 对端首次 write 不再杀死进程
- **A2 MQTT 无凭据 rc=0**：启用认证（`auth_enabled` 或已配回调）时无凭据连接也走认证（username/password 传 NULL 交回调判定），不再因 CONNECT 未带 username 标志而免检直通 CONNACK 0；要求认证却无回调 → CONNACK 5 拒绝
- **A3 max_clients 累计**：限流改按 `active_clients` 在线计数（create ++ / disconnect -- 配对），原误用累计 `total_connections` 导致连过 N 个后永久拒绝新连接
- **A4 静默连接挂死**：legacy 单线程路径补 30s 空闲扫描踢除（原静默连接永久挂在 epfd 无任何超时）；解析改为"头/body 未收齐继续等"——半截请求不再被当完整请求立即响应，缓冲保留等下一包
- **A6 auth_enabled 零引用**：`config.auth_enabled` 接线到 server 字段并在认证判定中生效
- **A7 dup-CL 挂起**：公共层 Content-Length 改行遍历，重复且值不一致 → 非法；legacy body 按 CL 精确截取（原只取第一个头，body 消费错位、状态机等不齐余量而挂起）
- **A8 chunked 挂起**：chunked / 非法请求体统一 **400 拒绝并关闭**（原仅关 keep-alive 后按 cl=0 继续，残体滞留缓冲被当成下一请求解析导致挂起）
- **A9 无效 CL 200**：非法 Content-Length（非数字 / 超大 / dup 冲突）→ 400（原照常按 200 处理）
- **legacy 响应固定 Connection: close**：legacy 单线程路径改为按请求/响应判定复用——请求为 HTTP/1.1 且无 Connection: close、响应也未声明 close 才保持连接；原实现响应后固定关闭。**适用范围澄清**：本条仅指 `nl_server` 单线程 epoll 路径（`listener_thread`，双请求实测复用）；`nl_server` worker 池（`worker_handle_connection`）本就循环读至对端关闭/30s 空闲，顺序双请求同样复用；web 引擎 legacy worker 池（`nl_web_force_legacy_pool(1)` → `nl_handle_client`）按既定设计维持**每请求一连接**——响应固定 `Connection: close`、响应完即关（头与行为一致），keep-alive 客户端第二请求收到 EOF 属预期行为、非缺陷
- **auto ka 比 fixed1 慢 30%**（多实例调度开销 > 收益）：观察项，暂不改动
- 顺带清理本批重编暴露的历史警告：mqtt 重复 typedef（C99）、FD_SET sign-compare（Windows）、`NL_SRV_LOCK` const 丢弃、proxy_core void*→函数指针强转（union 转换）
- 验证：Linux 零错误零警告 + ctest **12/12**；Windows 零错误零警告 + ctest **12/12**
- 同构同步（已完成）：`netleaf_windows.c` / `netleaf_macos.c` 同步——`parse_http_request` 返回码 + 三处调用方分支（半截等齐再处理、非法 400 后关闭）、引擎 `cl<0 → 400`、macOS 双线程 SIGPIPE ignore；Windows 侧 idle 扫描与 keep-alive 原生已有、无需补
- 同构遗留：macOS 单线程路径无 idle 踢除（kqueue 模型，无本机工具链未验证，不盲改）与"一请求一连接"固定关闭设计（BUG-001 既有注释）保持原样

## v3.1.0-11/22-1b（2026-11-22）

### 目录/文件端点

- 新增 `nl_web_add_dir(server, prefix, target)`：把 URL 前缀注册为**端点**，端点指向磁盘**目录或文件**，目标即端点眼中的根目录——`/web` 指向 `~/net/web` 时，对该端点而言 `~/net/web` 就是 `/`，`../` 上跳也保持在该目录内（越根 `..` 忽略不逃逸）
- 路由类型新增 `NL_ROUTE_TYPE_DIR`（三平台 `nl_route_t` 与公共层 `NL_PX_LOCAL_DIR`），结构零新增字段：`path` 存端点前缀、`file_path` 存磁盘根、`is_prefix=1`
- **三阶段路由查找**：① 字面精确（剥 query 不解码）→ ② DIR 字面前缀（最长优先，边界必须是 `/` 或结尾，`/web` 不吞 `/webx`）→ ③ 规范化匹配；优先级 精确 > DIR 前缀 > 其它前缀
- **公共层 lookup 统一改传原始 path**（`nl_px_local_dispatch` / `nl_px_local_plan_build`）：规范化会吃掉端点前缀（`/web/../p` → `/p`），否则 DIR 字面前缀无法命中；`norm_ok` 降级为校验信号——未命中且规范化失败仍 400/404，命中 DIR 则放行进端点内 clamp
- **端点内 clamp 规范化** `nl_uri_normalize_clamp`（`nl_uri.c/.h`）：与全局 `nl_uri_normalize` 同源，`clamp=1` 时越根 `..` 忽略不报 `ESCAPES`；配合 `%` 重编码防双重解码、`nl_uri_resolve_file` realpath 二次校验
- **端点指向文件**：端点即该文件，任意余段（`/single/anything/deep?x=1`）均服务此文件
- **错误映射**：端点根下目标不存在 → 404（`PL_DIR_ENOENT`）；`ESCAPES/EROOT` → 403；ENOSPC → 500；其余规范化错误 → 400
- **注册约定**：前缀去尾 `/`（`/web/` → `/web`）、拒绝根 `/` 与非绝对前缀（防吞掉所有路由）；DIR 路由不参与第③阶段规范化匹配
- **legacy 同步发送路径**（三平台 `nl_handle_client`，`NETLEAF_LEGACY_WORKER_POOL` 下才编译）：normalize 失败改为延迟拒绝（记 `norm_ok` 用原始 path 继续查表）、hash 未命中回退中 DIR 单独按原始 path 字面前缀匹配且优先于其它前缀、命中后复用 `nl_px_local_plan_build` 同步发文件体
- 测试：`test_web_engine.c` 新增 `case_dir_endpoint`（13 项断言：目录根 index、端点内文件/子目录、`/d/../page.html` 与 `/d/../../page.html` clamp 200、越界 `../` 拿端点外诱饵文件 404 且无泄露、文件端点任意余段、`/dx` 不被 `/d` 吞、404、HEAD 无 body、非法端点注册被拒）
- 实测：Windows mingw x64 与 Linux（WSL）双平台构建通过，ctest **11/11** 全绿

### HTTP 客户端/服务端缺陷修复

- `nlh_client_connect` 支持明文 HTTP：`cfg=NULL` 时走非 TLS 路径，不再误报失败
- 修复 64MiB 请求体上限提前约 200 字节判定完成（请求体没收完就回包）的问题
- 新增 `Expect: 100-continue`（100 Continue）支持
- 请求头单个值 1023 字节静默截断 → 按需扩容，超限返回 431（后微调为规范上限 4096）
- `nlh_resp_file` 文件不存在时返回 404，不再返回 200 且连接挂死
- `nlh_server_enable_tls` 桩函数误用风险：补导出符号警告与文档说明
- `nlh_client_request` 输出缓冲区响应切割行为补充说明/辅助

### 头值上限微调与栈占用治理

- `MAX_HEADER_VALUE` 按规范从 1024 调整为 **4096**，超限回 431 不截断；`quic_h3_legacy.c` 同名宏同步
- 初版曾将 `headers[64]×4097B` 整体作为内嵌缓冲（结构体膨胀至约 270KB）并把六个平台服务循环/H2 回包处的 req/resp 改为堆分配；**后续澄清修正**：头值缓冲不再内嵌，改为**按需 `malloc(strlen+1)` 动态分配**（`struct nl_http_header.value` 由数组改为 `char*`），结构体回落到约 9KB，4096 仅作为超限判定值
- 新增释放契约 `nl_http_headers_free()`（`NL_HTTP_INT_API` 导出）：所有 req/resp/stream 销毁前统一释放已分配头值；覆盖六个平台服务循环、H2 两处 resp、H2 流销毁、QUIC/H3 流与回包处（quic 扩展为自包含副本，布局与释放逻辑同步）；HPACK 动态表结构保持不变

### 预构建包库命名与依赖自洽修正

- Linux/macOS 预构建包**不再收录符号链接**：只取真实文件，主文件去版本号重命名为单一名（`libnetleaf.so.3.1.0` → `libnetleaf.so`、`libnetleaf.3.1.0.dylib` → `libnetleaf.dylib`），取代早前的 `cp -Pf` 保链接方案
- Linux 打包用 patchelf 同步包内所有库的 **SONAME / NEEDED / RUNPATH**（NEEDED `libnetleaf.so.3` → `libnetleaf.so`、系统库不动、RUNPATH 改 `$ORIGIN`），否则扩展在干净机器上按旧 SONAME 找不到主库
- **patchelf 缺失回退**：按源文件原 SONAME 在包内补建相对符号链接（`libnetleaf.so.3` → `libnetleaf.so` 等），保证用本包编译 `-lnetleaf` 与运行时 NEEDED 解析不失败（此时 RUNPATH 仍为构建机路径，使用需 `LD_LIBRARY_PATH` 指向包内 `lib/bin`）；回退路径已实测：纯净环境 ldd/dlopen、带符号引用的编译+运行均通过
- macOS 对称修正：用 `install_name_tool` 把包内 dylib 的 **id 与依赖引用**统一改写为 `@rpath/<无版本名>`（含构建机绝对路径引用），系统库自动跳过；工具解析兼容 macOS 主机裸名与 osxcross `<triplet>-` 前缀
- 实测：Linux/ macOS x86_64 打包（有 patchelf/install_name_tool 时）包内 0 符号链接；Linux 纯净环境（`env -i`）ldd/dlopen 扩展通过，无 `LD_LIBRARY_PATH` 时靠 `$ORIGIN` 亦可加载；无 patchelf 回退包亦通过 ldd/dlopen/编译+运行验证

### 版本与构建

- 全部构建脚本版本号统一为 3.1.0（Linux/macOS/Windows MSVC/Windows LLVM-MinGW/Android）
- 两个演示程序（example_server / example_extension）改为可选且默认关闭：`BUILD_EXAMPLES=OFF`（CMake 默认值及所有构建脚本、wiki 文档同步）
- Linux/macOS 预构建包符号链接去重：`cp -f` 改为 `cp -Pf`，`libnetleaf.so` / `.so.N` / `.so.N.N.N` 三份相同内容不再重复占空间（zip 无此问题，Windows 不受影响；**后改为不收链接 + 主文件重命名 + 依赖同步，见上节**）
- 预构建包目录结构重排，包内含顶层目录 `NetLeaf-<版本>-<平台>-<arch>/`：
  - 根：README.md、README_EN.md、LICENSE、netleaf.pc
  - `lib/bin/`：共享库（**`.a` 静态库不再入包**）
  - `lib/cmake/NetLeaf/`：CMake package config
  - `include/`：公共头文件平铺（原 `include/optimize/` 下头文件一并平铺）
- 新增 pkg-config 与 CMake 包配置生成与分发：
  - `cmake/netleaf.pc.in` → 构建时生成 `netleaf.pc`，打包到包根（`prefix=${pcfiledir}` 相对定位，`PKG_CONFIG_PATH=<包根> pkg-config --cflags --libs netleaf`；`libdir=${prefix}/lib/bin`、`includedir=${prefix}/include`）
  - `cmake/NetLeafConfig.cmake.in` + `write_basic_package_version_file` → 生成 `NetLeafConfig.cmake` / `NetLeafConfigVersion.cmake`，打包到 `lib/cmake/NetLeaf/`（`CMAKE_PREFIX_PATH=<包根> find_package(NetLeaf REQUIRED)`，提供 `NetLeaf::netleaf` 及各扩展导入目标）
  - 生成逻辑位于根 `CMakeLists.txt`（输出到 `<build>/pkgmeta/`），各平台打包脚本自动收录

## v3.0.1（2026-11-21）

### 统一日志系统升级

**三平台去重：**
- linux/windows/macos 各 ~120 行重复日志实现（独立级别状态、格式化输出、回调分发、debug 模式）整体下沉为单份平台无关核心 `src/common/nl_logsys.c`（净删约 360 行）；`linux_log`/`windows_log`/`macos_log` 调用点（17/49/12 处）全部改走 `nl_log`

**输出格式增强（级别在前）：**
- `[级别] [T线程ID] [YYYY-MM-DD HH:MM:SS.mmm] 消息`——毫秒级时间戳（旧为秒级）、线程 ID（Linux `gettid` / macOS `pthread_threadid_np` / Windows `GetCurrentThreadId`）、级别定宽对齐 `[INFO ]`

**ANSI 颜色（仅 stderr）：**
- 按级别着色级别字段：DEBUG 青 / INFO 绿 / WARN 黄 / ERROR 红
- 仅控制台启用（Windows 显式开启 `ENABLE_VIRTUAL_TERMINAL_PROCESSING`）；重定向到文件/管道或设置 `NO_COLOR` 环境变量时自动禁用；文件 sink 永不着色（保证落盘内容可被 grep/解析）

**新增 API：**
- `nl_log_set_file(path, max_bytes, keep)` 文件落盘 + 按大小轮转（`path → path.1 → … → path.keep`，兼容 Windows rename 不覆盖语义）；`nl_log_close_file()`；`nl_log_get_level()`

**并发安全：**
- 文件写入/轮转由互斥锁保护（Win `INIT_ONCE`+`CRITICAL_SECTION` / POSIX `PTHREAD_MUTEX_INITIALIZER`），逐条 `fflush` 崩溃不丢日志

**裸 fprintf 收敛：**
- `src/http/netleaf_http_tls_linux.c` 3 处 TLS 失败输出（TLS_create/configure/handshake）改走 `nl_log_error`（受级别过滤/回调/落盘统一管理）

**新增测试：**
- `test/test_log.c`（ctest `LogSystemTest`）：级别过滤、回调分发、debug 模式、文件写入格式断言（毫秒时间戳/线程ID/定宽级别/无 ANSI 转义）、轮转链（`path.1`/`path.2` 存在且 `path.3` 不存在）、close 后不再写
- Windows/Linux 双平台 ctest **11/11 通过**；bench（`engineN A 256×8`）落在 37k~41k 波动区间内，无回归

### QUIC/H3 停止支持（2026-11-21）

- `quic` 扩展因协议栈缺陷无法修复，自 2026-11-21 起**停止支持、不再更新**
- 源码保留，`BUILD_QUIC` 默认 OFF，`QuicTlsTest` 仅在 `BUILD_QUIC=ON` 时注册

**变更说明：**
- stderr 日志格式变为 `[级别] [T线程ID] [时间戳] 消息`（原为 `[时间戳] [级别] 消息`），依赖旧格式的日志解析脚本需适配
- 三平台此前的时间戳格式差异（Windows 与 POSIX 不同）已统一

## v3.0.1（2026-11-08）

### LinkAgg 反向数据池

- 链路聚合改为“宿主主动拉取”：接入请求按端点入池，`nl_lagg_pull()` 拉取、`nl_lagg_request_respond()` 回送；客户端等待超时后重试一次，仍超时标记端点异常并返回 503，宿主恢复拉取后自动转健康
- 新增 `nl_lagg_get_backend_health` / `nl_lagg_set_pull_timeout` / `nl_lagg_get_pool_endpoint` / `nl_lagg_set_pool_service`
- 跨进程数据池服务（FETCH/RESP 协议），Windows 命名管道改为字节模式 + 64KB 缓冲，服务端 accept 改用已连接实例并为下一次 accept 预创建实例
- 三平台重复实现合并为 `src/linkagg/netleaf_linkagg_core.c` 单份共享核心（删除 linux/windows/macos 三个平台副本，减少约 47KB 重复代码）；`nl_lagg_start()` 改为非阻塞启动监听线程
- 新增回归测试 `test/test_linkagg_pull.c`：正常拉取/响应、超时 503 + 健康标记、恢复健康

### TLS2/TLS3 异步模式

- 新增 `nl_tls2_set_nonblocking` / `nl_tls3_set_nonblocking`（含 `is_nonblocking`）
- 异步模式下握手/收发不再内部 select 等待，直接返回 `WANT_READ` / `WANT_WRITE`，由调用方事件循环驱动；同步行为保持不变
- 修复 `handshake()` 因 `setup_done` 未置位而始终返回 INVALID_STATE 的问题

### HTTP/2 / HTTPS 稳定性修复与安卓独立化

**修复:**
- HTTPS/1.1 内存体响应 >16KB 被截断并挂死：三平台 `nlh_tls_write_cb` 改为循环处理部分写（mbedTLS 单次写约 16KB 上限）
- HTTP/2 大响应只发一帧（16,384 B）就卡死：六个写帧实现（TLS 三平台 `io_tls_write_h2_frame` + 明文三平台 `io_write_h2_frame`）全部改为循环写，杜绝部分写截断
- `nlh_resp_file` 在 H2 下返回 200 但 body 为 0：`h2_send_headers` 支持 `file_path` 文件流式 DATA 帧（fopen/fread 分块，EOF 帧带 END_STREAM，两处 handler 调用点补 `free(file_path)`）
- H2 流泄漏可稳定 OOM（单连接 10 万请求 ≈ 890 MB）：新增 `h2_release_stream` 摘链释放；DATA/WINDOW_UPDATE/RST_STREAM 改为“只查不建”，防止迟到帧把已释放流重新分配导致再次泄漏
- H2 流释放语义：`END_STREAM` 发出且状态 `CLOSED` 后立即摘链释放（无 body 响应在 HEADERS 后即释放）；`test_frame_state_machine` 重写为新语义

**性能:**
- `h2_send_headers` 攒批发帧（HEADERS+DATA 同缓冲，约 49KB 批上限，攒满/结束一次写出），减少每请求 TLS 多次小写，提升 QPS

**安卓独立化（minSdk 21）:**
- 平台差异后端拆分：`src/common/netleaf_encoding_backend.h` + `src/linux/netleaf_encoding_iconv.c`（glibc）+ `src/android/netleaf_encoding_bionic.c`（Bionic iconv 按 `__ANDROID_API__ >= 28` 启用，21–27 回退无转码）；运行库版本串同样拆分为 `netleaf_sysinfo_version_libc.c` / `netleaf_sysinfo_version_bionic.c`
- `netleaf_encoding_linux.c` / `netleaf_sysinfo_linux.c` 去除平台分支，`src` 树 `__ANDROID__` 编译分支清零；CMake `elseif(ANDROID)` / `elseif(UNIX)` 源列表分别选文件
- `build_android.sh` / `build_android.bat` 三 ABI（arm64-v8a / armeabi-v7a / x86_64）实测构建通过（NDK r30 / Clang 21，`ANDROID_PLATFORM=android-21`）

**验证:**
- Windows `ctest` 9/9 通过、`test_http_frames` 52/52 断言；Android 三 ABI 构建通过

### 跨协议反代修复与 worker 池显式启用

**跨协议反代 5 项缺陷修复:**
- 扩展自动加载 `.so` 后缀判断差一（`len-4` 比较 3 字符 `".so"`）→ 新增 `nl_has_suffix()`，Linux/macOS 扩展现在可正常自动加载
- 扩展发现顺序调整为**文件名派生优先**（`nl_ext_module_from_filename` → `nl_<mod>_get_extension_info`，校验 `library_id` 与文件名一致）→ 已知符号表兜底；候选列表彻底移除 `*_get_module_info`（其返回结构与 `nl_extension_info_t` 布局不同，强转导致段错误）
- `dlsym` 依赖树误命中修复：`nl_ext_try_symbol()` 校验 `library_id`，加载 `libnetleaf_https.so` 不再因依赖树中 `libnetleaf_lang.so` 的符号而误注册为 `lang`
- `nl_proxy_connect_upstream` 改用新 TLS 契约 `conn_wrap/conn_read/conn_write/conn_free`（`nl_px_tls_contract_get/missing`），不再要求已废弃的 `api.handshake`；worker 路径 HTTPS 改走 `nl_px_tls_tunnel_run`（此前 100% 打成 502）
- `nl_px_h2.c` 移除两处 `0x20` HPACK 动态表容量更新写入（H2 服务端解码器原先不认，整块错位导致 `:path` 丢失）

**HPACK 动态表容量更新解码:**
- `hpack_decode_header` 支持 RFC 7541 §6.3 动态表容量更新（`001xxxxx` 5 位前缀无符号整数）：识别并收缩动态表；空 name 表示该指令非头字段，调用方 `continue` 跳过

**worker 池改为显式启用:**
- Linux/macOS worker 池**默认不启动**，`nl_server_start()` 走纯 epoll/kqueue 就地处理；即使调用 `nl_server_set_concurrency()` / `NL_OPT_CONCURRENCY` 配置了池大小，未显式调用新公开 API `nl_server_start_workers(nl_server_t*)` 则池不运行
- 新增 `nl_server_start_workers()`：在 `nl_server_start()` 之前调用以启用 worker 池（`worker_pool_enabled` 字段门控；UDP 协议不建池）；Windows 为 IOCP 完成线程，该函数为空操作
- 修复 `nl_server_stop()` + `nl_server_destroy()` 双重 `pthread_join` 同一线程导致的段错误（stop 后 `thread_id` 置 0，destroy 判空才 join）

## v3.0.0

> 本版本为大版本升级（2.4.2 → 3.0.0），涵盖 Web 引擎全异步重构（P1-P12）、HTTP/2 协议层补完、HTTPS/2、Windows 通用服务器全 IOCP 化等。版本号升级同步 19 个文件（CMakeLists、netleaf.h、9 个模块头 15 处版本宏、3 个内部头副本、docs/*.md、PROJECT_STRUCTURE.md）。

### Web 引擎（P1-P12，全异步重构）

**引擎架构（P1-P7，Linux 主实现，macOS/Windows 对齐）:**
- 新增 `nl_web_engine_t` 全异步引擎：数据驱动事件循环 + 每连接状态机，输出全部走 outbuf + EPOLLOUT（Linux）/ kevent（macOS）/ IOCP（Windows）异步续写
- 流式 body：MEM/FILE 均 64KB 分块发送，未知长度内容走 chunked 编码，本地路由不再整块分配 64KB 输出缓冲
- P6 多实例：Linux/macOS `SO_REUSEPORT` 多引擎（每引擎独立事件循环与连接池），Windows 为多 IOCP 消费线程
- P7 空闲超时扫描：默认 30s 空闲连接回收（slowloris 防护），500ms 节流扫描
- `force_legacy_pool` 保留为回退开关：有 PROXY 路由时走引擎，无 proxy 路由或强制时回退 worker 池（Windows 通用服务器 `nl_server_*` 路径已彻底退役 worker 池，见下）

**P8 压测基线（bench_web，三模式对比）:**
- 修复引擎多实例 running flag 竞态（QPS 1-2 → 19048，engineN 4 线程）
- 修复 `realpath()` 缓冲区溢出（`abs_path[512]` → `PATH_MAX`，glibc `_FORTIFY_SOURCE` 崩溃）
- 修复 bench 工具慢读模式 recv 覆盖 bug
- 结论：engineN 在 PROXY 场景超过 legacy 池（11044 vs 10638 QPS），10MB 文件场景 RSS 从 165MB 降至 4.3MB（-97%）

**P10 sendfile 零拷贝:**
- 文件路由 BODY_SENDFILE 零拷贝：Linux `sendfile()` / macOS BSD `sendfile()` / Windows `TransmitFile`；文件 0<sz≤10MB 走零拷贝，>10MB 返回 500
- EAGAIN 时记录偏移注册可写事件续传；chunked 模式强制回落分块
- 实测（FILE 1MB：engine1 4.8x / engineN 3.3x；FILE 10MB：engine1 5.9x / engineN 4.9x 提升）
- 修复 SERVE_FILE EAGAIN 时 outbuf 未排空即拉新块覆写未发数据的 bug

**P11 macOS/Windows 引擎对齐:**
- macOS（+543/-306）：引擎子结构抽取、SO_REUSEPORT 多实例、空闲扫描、BSD sendfile、stop 释放路径防 double-close
- Windows（+251/-104）：P7 空闲扫描、conn_id 竞态防护（slot 复用时丢弃过期完成）、TransmitFile、多 IOCP 消费线程（`pr_loop_cs` 临界区串行化）

**P12 测试体系:**
- 新增 9 个集成用例（`test/test_web_engine.c`）：CONTENT / FILE / REDIRECT / PROXY / HEAD / 404 / 连续请求 / slowloris / 客户端断开
- Linux 修复 4 处：HEAD RFC 7231 body 抑制、pr_body_offset 内存泄漏、`nl_web_stop` 先 join 再 close(epfd)、TSan running 读改 `__atomic_load_n` 三处
- Windows 修复 2 处：IOCP 引擎与 worker 池双路径 CONTENT/HEAD 响应修复
- 验证：ASan/TSan 23/23 通过（0 泄漏 0 竞争）、Windows 17/17、ctest 回归全过

**API 补齐（基线遗留）:**
- Linux/macOS 补齐：`nl_web_validate_encoding` / `nl_web_set_redirect_type` / `nl_web_get_redirect_type`
- Windows 补齐：`nl_web_add_html_file` / `nl_web_add_redirect_302`

### HTTP/2 协议层补完

- RFC 7541 Huffman 编解码完整实现
- HPACK 双向动态表（编码/解码各一张），修复 `hpack_decode_header` 字面量长度混读 BUG
- 流状态机 `NL_H2_ST_*`，新增 `h2_send_rst_stream` / `h2_send_goaway`
- 修复 `h2_connection_cleanup` HPACK 动态表泄漏
- `test_http_frames` 扩至 47 断言全部通过

### HTTPS/2（TLS 服务端 + H2 over TLS）

- 新增 `nlh_tls_server_*` 系列 API：TLS 服务端 + ALPN 协商，h2 命名协议分流至 HTTP/2 处理路径
- 修复 enable_tls 配置越界写

### Windows 通用服务器全 IOCP 化（worker 池彻底废弃）

- `nl_server_*`（TCP/HTTP/WEBSOCKET）改为 AcceptEx 预 post + 每连接 OVERLAPPED WSARecv + `GetQueuedCompletionStatus` 完成线程驱动
- 连接槽位状态机 `FREE→ACTIVE→PROCESSING→FREE`（`CLOSING` 等 aborted 完成回收），上限 1024 连接，30s 空闲断开
- `NL_OPT_CONCURRENCY` / `nl_server_set_concurrency` 语义改为 **IOCP 完成线程数**（1..64，默认 4；Linux/macOS 仍为 worker 池）
- UDP 改为 **16 槽 IOCP 接收环**（多条 outstanding WSARecvFrom）：handler 同步执行期间其余槽位仍由内核异步填充，消除 handler 慢时突发丢包；槽位内存活到 closesocket 之后释放
- 修复 AcceptEx 地址缓冲传 NULL+0 / lpBytesReceived 指向栈变量导致的 10014 (WSAEFAULT) 与栈损坏

### 其它

- QUIC/H3 拆出独立 `quic` 扩展（`BUILD_QUIC` 默认 OFF），主库只保留 HTTP/1.1 + HTTP/2

## v2.4.2

**新增:**
- HTTPS 拆出独立库 `netleaf_https`（纯 HTTP 的 `netleaf_http` 不依赖 TLS）
- TLS 扩展拆分：`netleaf_tls2`（mbedTLS 2.28.10）与 `netleaf_tls3`（mbedTLS 3.x，TLS 1.2/1.3）
- MQTT 默认开启：`BUILD_MQTT` / `BUILD_MQTT_SERVER` 默认 `OFF → ON`
- 平台无关公共工具层 `nl_util`；HTTP 短名转接层 `nlh_*`
- MQTT 服务端 + 回环回归测试

**变更:**
- 测试 CMake 拆分至 `test/CMakeLists.txt`；三平台公共 HTTP 逻辑去重（`netleaf_http_common.c`）
- 扩展注册自动依赖检查；`netleaf_lang` 软依赖解耦
- LTO 选项 `NETLEAF_ENABLE_LTO`；H2 动态表指针化（每连接削减 ≈4.7 MB）

**修复:**
- QUIC varint 编码 8 字节档缺上界溢出；H2 帧协议补全 END_HEADERS/CONTINUATION/PUSH_PROMISE
- QUIC 传输层帧补全（RFC 9000）；mbedTLS 3.6 API 移植（12 处）
- HTTP 写完不关 fd → CLOSE-WAIT；UDP handler 缺对端地址（新增 `nl_udp_message_handler_v2`）

## v2.4.1

**Lang 模块增强:**
- 错误码接入多语言：`NL_ERROR_BEGIN/NL_ERROR/NL_ERROR_END` 宏与 `nl_lang_register_errors()`
- 动态变量：`nl_lang_var_set_provider()` / `nl_lang_var_is_dynamic()`
- 外部变量：`nl_lang_var_bind_env()` / `nl_lang_var_load_env()` / `nl_lang_var_load_file()`

**质量与构建:**
- 清理编译告警，修复 MQTT 报文 ID 未初始化等隐患
- 一键脚本全平台交叉编译：Windows(x64/x86/arm64)、Linux(13 架构)、macOS(x86_64/arm64)

## v2.4.0

**Lang 模块增强:**
- 变量替换 `nl_lang_var_*`，模板语法 `{{VAR_NAME}}`，条件表达式（`== != >= <= > <`）
- 脚本引擎回调 `nl_lang_register_script_engine` / `nl_lang_execute_script`（可接入 Lua/Python/JS）

**TLS/SSL 扩展:**
- 内置 mbedTLS 2.28.10 LTS；`nl_tls_*` 通用 API；TLS 1.0-1.3；MQTT TLS 集成；`-DBUILD_TLS=ON`

**MQTT v5.0:**
- 完整协议支持（CONNECT/PUBLISH/SUBSCRIBE/UNSUBSCRIBE，QoS 0/1/2，5.0 属性编解码，主题通配符，遗嘱消息）

**扩展系统:**
- 生命周期/状态/信息查询、批量操作、搜索过滤、热重载、元数据管理 API
- `nl_module_register` 等补 `NL_API` 导出装饰符，修复扩展链接找不到符号

## v2.2.2

**平台支持:**
- ✅ Windows (IOCP) - 完全支持
- ✅ Linux (epoll) - 完全支持
- ✅ macOS (kqueue) - 完全支持（所有模块）

**重要变更 - 静态库支持:**
- ⚠️ **静态库已不再支持** - 由于扩展库需要动态链接以共享全局状态
- 如需静态链接，请使用 v2.2.1 或更早版本
- 所有模块现在仅构建为动态库（DLL/SO）

**新增功能 - 扩展库系统:**
- **功能**: 支持第三方开发者创建动态扩展库
- **文件**: `include/netleaf_module.h`, `src/netleaf_module.c`
- **特性**:
  - 扩展库定义结构 `nl_extension_info_t`
  - 用户定义字段：库名称、库ID、版本、作者、详情（可选，限制50个中文字符）
  - 平台支持字符串：`"Windows,Linux,MacOS"` 或 `"all"`（大小写不限，顺序不限）
  - `library_value` 由主库自动分配，用户无需设置
  - 扩展库自动加载：放入 `extensions/` 目录，`nl_modules_init()` 时自动加载
  - 扩展库注册/注销 API
  - 查询 API：`nl_extension_get_value_by_id()` / `nl_extension_get_id_by_value()`
  - 描述长度验证（最多50个中文字符）
- **示例**: `examples/plugin_example/`
- **文档**: `wiki/Extension.md`

**新增功能 - Web服务器文件热加载 (v2.2.2):**
- **功能**: 支持从外部文件加载HTML/Vue/JSON，修改后刷新立即生效
- **API**:
  - `nl_web_add_html_file(server, path, file_path)` - 从文件加载HTML
  - `nl_web_add_vue_file(server, path, file_path)` - 从文件加载Vue
  - `nl_web_add_json_file(server, path, file_path)` - 从文件加载JSON
- **特性**:
  - 每次请求时重新读取文件内容
  - 最大支持10MB文件
  - 自动获取文件绝对路径
  - 返回值：`NL_OK`/`NL_EINVAL`/`NL_EFILE`/`NL_ENOMEM`
- **平台**: Windows/Linux/macOS（全平台支持）

**新增功能 - HTTP重定向 (v2.2.2):**
- **功能**: 支持配置临时重定向（302）和永久重定向（301），可在运行时切换
- **API**:
  - `nl_web_add_redirect(server, path, target_url)` - 添加重定向
  - `nl_web_set_redirect_type(server, type)` - 运行时设置重定向类型（301/302）
  - `nl_web_get_redirect_type(server)` - 查询当前重定向类型
- **特性**:
  - 支持内部重定向（同服务器路径）
  - 支持外部重定向（完整URL）
  - 默认302临时重定向，可运行时切换为301永久重定向
  - 返回标准HTTP响应头
- **平台**: Windows/Linux/macOS（全平台支持）

**新增功能 - 智能检测 (v2.2.2):**
- **功能**: `nl_web_add_html`、`nl_web_add_vue`、`nl_web_add_json` 自动识别内容类型
- **特性**:
  - URL (`http://`/`https://`) → 自动创建重定向路由
  - 文件路径 → 自动创建热更新路由
  - 静态内容 → 直接作为内联内容处理
- **平台**: Windows/Linux/macOS（全平台支持）

**新增功能 - 运行时动态路由管理 (v2.2.2):**
- **功能**: 在服务器运行期间动态添加、移除、查询和更新路由
- **API**:
  - `nl_web_add_route(server, path, content, content_type)` - 添加静态内容路由
  - `nl_web_remove_route(server, path)` - 移除指定路径的路由
  - `nl_web_get_route_count(server)` - 获取当前路由数量
  - `nl_web_list_routes(server, paths, max_paths)` - 列出所有路由路径
  - `nl_web_update_route(server, path, content, content_type)` - 更新路由内容
- **特性**:
  - 线程安全：使用互斥锁保护路由操作
  - 支持运行时动态修改路由，无需重启服务器
  - 仅支持静态内容类型路由的更新（不支持重定向和文件路由）
- **平台**: Windows/Linux/macOS（全平台支持）

**移除的公开API:**
- 布尔值转换API（`nl_bool_from_string`等）已改为内部静默处理，不再对外暴露

**新增功能 - Vue 后端支持 (netleaf_vue):**
- **功能**: Vue.js 后端支持和 HTML 生成模块
- **文件**: `include/netleaf_vue.h`, `src/vue/netleaf_vue.c`
- **特性**:
  - Vue CDN 配置（unpkg, cdnjs, jsdelivr, local）
  - Vue 代码检测和自动导入
  - HTML 页面生成（带 Vue CDN）
  - 预定义组件生成（系统信息、性能监控）
  - 变量替换支持
- **平台**: Windows/Linux/macOS（全平台支持）

**构建流程简化:**
- `build_all.bat` / `build_all.sh` - 直接运行即可构建
- 自动创建 `extensions/` 目录
- 版本号更新为 2.2.2

**多语言错误消息增强:**
- 支持一个库指定多个同语言文件
- 支持多库共享翻译文件（需显式声明）
- 错误码重复注册检测
- 异步加载支持优化

**模块系统优化:**
- 新增 Vue 模块类型 `NL_MODULE_VUE`
- 新增扩展库管理 API
- 统一的模块注册和管理
- 跨平台兼容性改进

**Bug 修复:**
- 修复 Linux 构建警告（`strdup` 隐式声明、未使用参数）
- 修复 macOS 链接器选项问题（`-fstack-protector-strong` 仅 Linux）
- 修复插件加载中的 `va_list` 未声明问题
- 修复跨平台类型兼容性问题（`HMODULE*` 替换为 `nl_plugin_handle_t*`）
- 修复枚举重复定义问题（`nl_lazy_status_t` → `nl_module_lazy_status_t`）

## v2.2.1

**平台支持:**
- ✅ Windows (IOCP) - 完全支持
- ✅ Linux (epoll) - 完全支持
- ✅ macOS (kqueue) - 主库功能完全支持

**新增功能 - IPC通讯服务 (netleaf_ipc):**
- **功能**: 进程间通讯服务，支持 Windows Named Pipe 和 Linux Unix Domain Socket
- **文件**: `src/ipc/`
  - `netleaf_ipc.c` - 核心模块
  - `src/windows/netleaf_ipc_windows.c` - Windows 实现
  - `src/linux/netleaf_ipc_linux.c` - Linux 实现
- **特性**:
  - 支持服务端监听和客户端连接
  - 跨进程数据传输
  - 线程安全设计
- **平台**: Windows/Linux（macOS暂不支持）

**新增功能 - 同端口链路聚合 (netleaf_linkagg):**
- **功能**: 单端口监听，将请求转发到多个后端（HTTP/IPC）
- **文件**: `src/linkagg/`
  - `netleaf_linkagg.c` - 核心模块
  - `src/windows/netleaf_linkagg_windows.c` - Windows 实现
  - `src/linux/netleaf_linkagg_linux.c` - Linux 实现
- **特性**:
  - 负载均衡策略: Round Robin, Random, Least Connections, Weighted Round Robin
  - 支持 HTTP 和 IPC 后端
  - 同端口路由聚合
- **平台**: Windows/Linux（macOS暂不支持）

**统一模块接口:**
- **功能**: 所有独立模块通过统一接口进行管理
- **文件**: `include/netleaf_module.h`, `src/netleaf_module.c`
- **特性**:
  - 模块信息结构 `nl_module_info_t`
  - 模块注册/注销 API
  - 模块版本、能力、平台支持查询
  - 统一的模块管理 API

**多语言错误消息 (netleaf_lang):**
- **功能**: 统一的多语言错误消息翻译库
- **文件**: `include/netleaf_lang.h`, `src/lang/netleaf_lang.c`
- **特性**:
  - 无限语言支持（en_us, zh_cn, ja_jp, ko_kr 等）
  - 语言代码格式强制 `xx_xx`（忽略大小写）
  - 分开注册语言和错误消息
  - 自定义语言代码和错误码注册
  - 多文件支持（一个库多个语言文件）
  - 多库共享文件（需显示声明）
  - 错误码重复检测
  - 异步加载支持
  - 跨平台：Windows / Linux / macOS
- **平台**: ✅ Windows / ✅ Linux / ✅ macOS

**Bug修复:**
- 修复边缘触发 epoll 循环读取问题
- 修复 socket 双重关闭问题
- 修复内存泄漏问题（Levenshtein栈分配、g_global_matcher释放）
- 修复缓冲区溢出问题
- 修复线程安全问题（原子操作、线程安全时间函数）

**优化:**
- 启用 LTO 链接时优化
- 移除 usleep(100ms) 忙等待，改用 poll
- Bubble sort 替换为 qsort
- 添加安全加固编译标志
- 构建系统优化（OBJECT库避免重复编译）

**构建系统更新:**
- CMake选项: `BUILD_IPC=ON`, `BUILD_LINKAGG=ON`
- ASan支持: `BUILD_ASAN=ON`

## v2.2.0

**平台支持:**
- ✅ Windows (IOCP) - 完全支持
- ✅ Linux (epoll) - 完全支持
- 🔶 macOS (kqueue) - **初步支持**

**新增功能 - macOS平台:**
- `src/macos/` 目录下的完整实现
- kqueue替代epoll作为事件机制
- iconv编码转换（与Linux兼容）
- pthread懒加载机制
- sysctl系统信息获取

**附加模块 (从主库分离，与主库共用版本号):**

### Auto-complete (netleaf_autocomplete)
- **功能**: 自动补全charset标签和自动引入Vue库
- **文件**: `src/autocomplete/`
  - `netleaf_autocomplete.c` - 核心模块
  - `netleaf_charset.c` - Charset自动补全
  - `netleaf_vue_import.c` - Vue自动引入
- **特性**:
  - Charset自动补全：根据统一编码格式添加 `<meta charset>` 和 `<meta name="viewport">`
  - Vue自动引用：检测Vue代码但无引用时自动从CDN引入
  - 灵活启用方式：支持 `true/false`, `on/off`, `yes/no`, `1/0`
  - 单独控制：charset和Vue功能可独立启用/禁用
- **平台**: Windows/Linux/macOS 全部支持

### Auto-route (netleaf_autoroute)
- **功能**: 404时自动查找相近端点并在错误页面提示
- **文件**: `src/autoroute/`
  - `netleaf_autoroute.c` - 核心模块
  - `netleaf_route_matcher.c` - 路由匹配算法
- **特性**:
  - Levenshtein距离算法计算路径相似度
  - 多策略评分：路径段匹配、前缀共有、段数相同
  - 通配符支持：`*` 和 `**`
- **平台**: Windows/Linux/macOS 全部支持

### ErrorPage (netleaf_errorpage)
- **功能**: 支持自定义错误页面模板，强制预留变量区域
- **文件**: `src/errorpage/`
  - `netleaf_errorpage.c` - 完整实现
- **特性**:
  - 独立standalone模块，其他模块不可使用其功能
  - 模板必须预留变量：`{{ERROR_CODE}}`, `{{ERROR_MESSAGE}}`, `{{REQUESTED_PATH}}`, `{{SERVER_VERSION}}`, `{{TIMESTAMP}}`
  - 支持 `{{#if SUGGESTION}}` 条件块
  - 可与Auto-route联动显示路由建议
- **平台**: Windows/Linux/macOS 全部支持

**主库API更新:**
- `nl_web_server_set_error_page()` - 设置自定义错误页面模板
- `nl_web_server_enable_error_suggestions()` - 启用路由建议
- `nl_render_error_page()` - 渲染错误页面
- `nl_make_error_response()` - 生成HTTP错误响应

**构建系统更新:**
- CMake选项: `BUILD_AUTOCOMPLETE=ON`, `BUILD_AUTOROUTE=ON`, `BUILD_ERRORPAGE=ON`
- 所有附加模块默认一起构建，共用主库版本号
- macOS交叉编译toolchain: `cmake/osxcross.cmake`

## v2.1.6

**新增功能 - 编码动态适配:**
- `nl_web_enable_auto_encoding(server, enable)` - 启用/禁用自动编码协商
- `nl_web_is_auto_encoding_enabled(server)` - 检查是否启用自动编码
- `nl_web_set_fallback_encoding(server, encoding)` - 设置回退编码
- `nl_web_get_negotiated_encoding(server)` - 获取协商后的编码
- `nl_encoding_convert(input, len, src_enc, dst_enc)` - 编码转换函数
- `nl_encoding_detect(input, len)` - 自动检测字符串编码
- `nl_encoding_get_system_default()` - 获取系统默认编码

**编码支持:**
- UTF-8
- GBK
- GB2312
- GB18030
- Big5
- ISO-8859-1
- US-ASCII
- UTF-16

**全场景支持:**
- ✅ 控制台输出
- ✅ Web响应
- ✅ HTML页面
- ✅ Vue组件
- ✅ JSON响应
- ✅ TOML响应

**特性:**
- 自动解析客户端Accept-Charset请求头
- 运行时自动转码响应内容
- 双向编码转换（任意编码之间互相转换）
- 跨平台支持（Windows/Linux）
- 懒加载机制：功能拉起使用后自动下线，减少内存占用
- 智能优化：仅对非ASCII字符进行转码，减少性能开销

**编译器编码修复:**
- 默认使用UTF-8编码编译
- 解决中文乱码问题

## v2.1.5

**新增功能:**
- `nl_sys_info_get_os_name()` - 获取操作系统名称
- `nl_sys_info_get_architecture()` - 获取系统架构
- `nl_sys_info_get_cpu_model()` - 获取CPU型号
- `nl_sys_info_get_total_ram()` - 获取总内存（字节）
- `nl_sys_info_get_runtime_version()` - 获取运行库版本
- `nl_sys_info_set_ram_unit(unit)` - 设置RAM进制（1000/1024）
- `nl_sys_info_clear_cache()` - 清除缓存（用于重新加载）
- **懒加载机制**: 系统信息仅在首次调用时加载
- **安全增强**: `nl_web_stop_by_port()` 只能停止本库启动的端口

**RAM进制配置:**
- Linux 默认: 1000进制（符合SI标准）
- Windows 默认: 1024进制（传统二进制）
- 可通过 `nl_sys_info_set_ram_unit(NL_RAM_UNIT_DECIMAL)` 或 `nl_sys_info_set_ram_unit(NL_RAM_UNIT_BINARY)` 切换

**安全更新:**
- 只能停止由本库启动的端口，防止误操作其他进程的端口

**懒加载支持:**
- `nl_lazy_enable(enable)` - 全局启用/禁用懒加载
- `nl_lazy_enable_module(module)` - 启用指定模块的懒加载
- `nl_lazy_disable_module(module)` - 禁用指定模块的懒加载
- `nl_lazy_is_enabled(module)` - 检查模块是否启用懒加载
- `nl_lazy_clear_all_cache()` - 清除所有模块的缓存
- `nl_lazy_preload_module(module)` - 预加载指定模块

**支持懒加载的模块:**
- HTTP (`NL_LAZY_MODULE_HTTP`)
- WebSocket (`NL_LAZY_MODULE_WEBSOCKET`)
- TCP (`NL_LAZY_MODULE_TCP`)
- UDP (`NL_LAZY_MODULE_UDP`)
- TOML (`NL_LAZY_MODULE_TOML`)
- JSON (`NL_LAZY_MODULE_JSON`)
- SysInfo (`NL_LAZY_MODULE_SYSINFO`)

**模块启停与状态管理:**
- `nl_lazy_stop_module(module)` - 停止指定模块并释放资源
- `nl_lazy_get_module_status(module)` - 获取模块状态（未加载/加载中/已加载/停止中/已停止）
- `nl_lazy_is_module_loaded(module)` - 检查模块是否已加载

**多线程优化:**
- `nl_lazy_set_thread_count(count)` - 设置线程池大小（1-256）
- `nl_lazy_get_thread_count()` - 获取当前线程池大小
- 默认线程数: 4
- 支持根据应用场景调整：IO密集型推荐较大线程数，CPU密集型推荐CPU核心数

## v2.1.0

**新增功能:**
- `nl_web_create(port)` - 创建即启动Web服务器
- `nl_web_stop_by_port(port)` - 按端口号停止服务器
- `nl_web_set_auto_cleanup(enable)` - 程序退出时自动清理所有服务器
- `nl_web_set_encoding()` - 设置响应编码
- `nl_web_add_html_with_vars()` - 带变量的HTML页面
- `nl_web_add_vue_with_vars()` - 带变量的Vue页面
- `nl_debug_enable()` - 启用调试模式
- `nl_log_debug()`, `nl_log_info()`, `nl_log_warn()`, `nl_log_error()` - 日志函数
- 自动检测交叉编译工具链
- 异步并发优化，完整的异步IO支持

**Bug修复:**
- 修复服务器端口冲突问题（重复创建相同端口返回现有实例）
- 修复内存泄漏风险（通过`atexit`注册自动清理）
- 修复多线程安全问题（全局服务器列表添加互斥锁保护）

**安全更新:**
- 完善的空指针检查
- 缓冲区溢出防护
- 字符串格式化安全

## v2.0.0

- 初始版本发布
- 支持HTTP/1.1, HTTP/2, HTTP/3
- WebSocket支持
- TCP/UDP基础通信
- 文件服务器功能
- JSON/TOML解析器
- 路由配置API
