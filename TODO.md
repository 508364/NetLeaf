# 待办事项

> 记录已确认但尚未着手处理的问题。修复完成后移入对应版本的 CHANGELOG，并从本表删除或标记已关闭。

## 待办

### Windows 压测与代码审查发现的阻塞 I/O / 日志 / 多线程长尾问题（P0×3 + P1×2，第107轮记录，**第108轮已修复**）

**状态**：**P0×3 与 P1-4 已修复**（2026-12-16，第108轮，提交 88afcec+7a5f032，修复详情见 CHANGELOG v3.1.1-12/15-1a）；**P0-1 收尾已于第109轮完成**（Windows 默认消费线程 ≥2，见下方复测报告小节）；P1-5 按报告建议待核心修复后补测；**Windows 实机复测待用户环境**（本机仅 mingw 语法 0 错误 + 逻辑审查）。来源为外部压测与代码审查报告（Windows，12 逻辑核，keep-alive 3~5s 压测 + 代码走查），全文存于 `.uploads/`。

> 平台归属需注意：本仓库 Linux/macOS/Windows 三平台源码分立，报告测试与行号均在 **Windows（IOCP）** 上；其中共享层问题三平台同在，平台特定问题需对照各自源码核实后再改（修复前逐条复核，不照抄报告结论）。

**P0-1：慢客户端同步发送卡死全服务（已复现，Windows）**

- 现象：单客户端慢读 10MB 文件约 3.3s，期间其他连接 `/small` 延迟 3304/3313ms；慢客户端结束后恢复。
- 根因（报告定位）：`src/windows/netleaf_windows.c:4274` 完成流程内同步 `TransmitFile`、`:4264-4266` 同步 `send`，且均在全局 `pr_loop_cs` 临界区内（`:4820-4826`）——单个慢连接阻塞即串行卡住全部连接处理，DoS 入口。
- 修复方向：发送改异步 IOCP 或移出全局锁；慢客户端发送超时/断开机制。

**P0-2：默认 INFO 访问日志每请求同步写 stderr，压测 QPS 断崖（已实测，共享层）**

- 现象：INFO 档日志重定向下 4 线程 QPS ≈ 6.6k 且秒级卡顿；关 INFO 后恢复 ≈ 5.3 万；日志 3 秒增长约 2.5MB。
- 代码位置（报告定位）：`src/common/nl_filesrv.c:477-480` `nl_filesrv_acc_emit` 在 `NL_LOG_INFO` 每请求调 `nl_log`。
- 备注：本机 Linux 第97轮已做两档化（INFO 紧凑行 + 单次 write + 时间戳纯算术，实测单条 ≈0.3µs），**Linux 表现与报告差异大**，疑与 Windows `stderr` 同步语义/重定向阻塞有关——修复前先在 Windows 复现归因，不直接改默认档位。
- 修复方向：默认关闭访问日志或降级；热路径改异步/批量写。

**P0-3：engineThreads > 1 周期性长尾 200ms~5s 与 `recv 10060` 超时（已复现，Windows）**

- 现象：engine=2/3/4、8 连接以上出现周期性 200~450ms 同步长尾（engine=1 无）；`/file1m` 16t 出现 10060、`/file10m` 8t 出现 5.01s 最大延迟；CPU 未打满，可排除算力不足。
- 重点怀疑（报告定位）：完成线程 `GetQueuedCompletionStatus` 200ms 超时空转分支 → `pr_repost_accept_slots` 遍历 16 槽；`pr_post_accept_slot` 先 `WSASocket` 后查槽位占用、占用再 `closesocket`（约 3001-3031 行）——多线程下反复建销毁 socket + 全局 `pr_loop_cs` 竞争。
- 修复方向：先修"槽位占用仍创建销毁 socket"，再评估全局临界区粒度与 timeout 分支；修复前 Windows 默认单引擎线程。

**P1-4：HTTP 协议兼容与代理安全风险（实测 + 代码审查，共享层为主）**

- `Transfer-Encoding: chunked` 请求返回 400（无 chunked 请求体支持）；
- 重复 `Transfer-Encoding` 头（identity + chunked 同时给）返回 200——解析只查首个 TE/CL 头，前后端解析差异可致**请求走私**；代理原样转发请求头，无规范化/冲突头拒绝；
- 代理转发未完整消费请求体时可能复用客户端连接，存在请求/响应错位风险；
- 代理路径阻塞 `send` 无超时；REST 部分路径重投 `WSARecv` 未完全重置 IOCP 上下文；上游连接仅部分条件归还池。
- 修复方向：严格拒绝 TE/CL 冲突、规范化代理头、未消费完请求体的连接不复用、代理全链路超时、IOCP 上下文初始化清理。

**P1-5：其他注意点**

- `NETLEAF_LEGACY_WORKER_POOL` 默认关闭——此前部分"legacy 模式"压测实际走 IOCP 回退路径，结论口径需注意；
- 连接槽位默认 `nproc*64`（本机约 768，限 64~4096），高并发上限与拒绝策略待补测；
- 文件缓存阈值约 10MB，小文件可合并单发、大文件仍 `TransmitFile`——P0-1 对大文件影响最明显。

**修复后复测清单**：慢客户端专项、长连接高并发、大文件并发、多线程引擎长尾、代理链路；共享层改动需 Linux/macOS/Windows 三平台回归（ctest + 分平台语法检查）。

**阶段三处置**：双进程迁移实现已读完 `nl_web_start` 启动结构、fork 插入点已明确；P0 底层问题已于第108轮修复完毕，**阶段三恢复实施待用户指示**（Windows 实机复测结果也建议一并等待）。

### Linux 复测报告建议与待办（第109轮，**已全部处置**）

**状态**：4 项需代码处置的建议全部完成（2026-12-17，第109轮，提交 6ef5b26+5c630a9+b9310e6，详情见 CHANGELOG v3.1.1-12/15-1a）；第 5 项为测试进程清理，报告已确认无遗留。来源为 Linux 复测报告（8 逻辑核，基于 c589e60），全文存于 `.uploads/`。

1. **Windows P0-1 收尾：默认单消费线程仍被慢客户端卡 3.3s** —— 已修复：`nl_web_start` 默认（cfg<=0）起 2 个 IOCP 消费线程，显式 `nl_web_set_engine_threads(1)` 仍尊重用户；mingw 语法 0 错误，**实机待 Windows 环境复测**。
2. **auto 偶发 ~1.0s 长尾（与 epoll_wait 1000ms 吻合）** —— 已修复（Linux+macOS）：DIAG 实证根因为扩容时目标线程 wake_pipe 未建，源抢先导出入队后无人通知目标，睡满超时才自检。双防线：目标线程进事件循环前自检 `mig_head`；scaler 等 dst pipe 就绪（≤200ms）后写 src 且直达写 dst。本机 4/4 组 worst 9.9~12.6ms（修复前 2/3 扩容轮复现 ~1.01s）。
3. **超长 URI >8KB 的 400 响应被 RST 冲掉（两平台）** —— 已修复：公共层新增 `nl_filesrv_close_graceful`（半关→非阻塞排空→有在途才等 10ms→close），Linux/macOS 全部 6 处 400/403+close 路径接线；长 URI 5 档（8200/9000/10000 字节）全部稳定收到 400。
4. **INFO 访问日志开销仍显著（Linux -26%、Windows -45%）** —— 已优化：格式化改手工分段拼接快路径，配套内联槽去 malloc、唤醒 1ms 节流、16KB 批写、原子快速路径；A/B 归一化后开销 **-14%/-18%**，行格式逐段一致。再往下压有丢行风险，按场景关闭访问日志（`nl_log_set_level`）或降档即可，通道本身不再动。
5. **测试进程清理** —— 报告已确认清理完毕，无动作。

### 外部代码审计发现的内存安全问题（第110轮，**已全部修复**）

**状态**：高危 1（ASan 已复现）+ 中危 1 + 低危 6 共八项全部修复（2026-12-18，第110轮，提交 3656442，详见 CHANGELOG v3.1.1-12/15-1a）；PoC 用例已纳入 `HttpFramesTest` 回归（94/94）。来源为外部代码审计与压力测试报告，全文存于 `.uploads/`。

- **高危**：chunked 解块十六进制整数溢出 → 堆越界写（`nl_h2_dechunk`/`pl_dechunk` 两份重复实现）——抽公共安全实现 `nl_px_dechunk` 并加固，ASan 复验零报告。
- **中危**：`h2_send_headers` 容量 `H2_MAX_FRAME_SIZE - offset` 无符号下溢——头块改独立缓冲编码 + 按 16384 拆 HEADERS/CONTINUATION。
- **低危 6 项**：文件缓存 rc 竞态（死亡标记 CAS 协议）、HPACK 懒构建状态机、WINDOW_UPDATE clamp、PUSH_PROMISE PRIORITY 偏移、HPACK 错误上抛、`hpack_set_max_size` clamp。
- **未尽事项**：~~审计仅覆盖约 2 万行~~ **已补完**——第111轮 5 路并行审计剩余约 5 万行（三平台引擎/MQTT/QUIC/TLS/common+http 剩余），20 余个高价值区域逐行核实，未发现新缺陷，无代码变更（详见 CHANGELOG 第111轮小节与 Project-Record）。至此全量约 7 万行审计完成。

### auto 模式扩容：阶段一信号 + 阶段二线程迁移 + 阶段三进程迁移 + 模式选择 API

**状态**：**阶段一/阶段二已完成**（2026-12-15，c514b6c+76e0bda+2666c3d 等，已推送）；**阶段三已开工后暂停**（2026-12-16，第107轮，因上方 P0 问题让路）；阶段四待实现。**已决策：全部实施（都做）**——线程与进程两套迁移都实现，并提供一套 API 让二次开发的开发者自行选择多线程还是多进程模式。

**症状**（用户压测，load-start 0.22 极干净背景，21 轮全 err=0，steal/iowait=0）：

```
legacy ka 226,361    nlh ka 209,764    fixed1 ka 104,624    auto ka 89,006
（auto 线程 4 = 2 引擎 + scaler + main；fixed1 线程 2；auto RSS 2884k vs fixed1 1884k）
```

**根因**（本机复现三组证据闭环）：

1. `SO_REUSEPORT` 只对**新建连接** hash 分发，扩容**无法迁移已 accept 的 keep-alive 长连接**；scaler 扩容信号却是 `total >= live * NL_ENGINE_SCALE_UP_PER_CONN`（**活跃连接数**）——ka 场景连接一建立即触发扩容，全部长连接早已落在老实例，**新实例永远接不到活**。
2. 实测：128 连接 ka 压测扩到 2 实例后 **365,481 条请求全部旧实例、新实例 0 条**（fixed2 同场景 205,940/201,084 均匀）；auto qps 45.7k ≈ engine1 45.7k < fixed2 50.9k——扩容零收益。
3. 反证：扩容后新建 8 个短连接 **3 个分到新实例**——REUSEPORT 绑定与分发正常，问题在"连接不迁移 × 信号用活跃连接数"。
4. 连带：scaler 按活跃数持续判高负载 → 上限内反复扩（`engine_max=min(核数,32)`）→ 每轮吃扩容动作（开 listen socket + pthread_create + 新实例大数组 calloc）与空转线程 RSS/调度开销；轮间缩容下一轮再扩，抖动重复。

---

#### 阶段一：改扩容信号（✅ 已完成，2026-12-15，提交 c514b6c + 76e0bda）

**实现与验证**（2核 Linux，构建 0 警告、ctest **14/14**）：
- `nl_web_engine_t` 加 `unsigned long accept_total`（`__atomic_add_fetch/load_n` RELAXED——scaler 跨线程读，原子为 TSan 红线要求）；scaler 每 100ms 采样差分 → `new_rate`（负差钳0 防退役槽复用回退）；扩容判定 `over > 0 || new_rate > 0`（ring 满背压保留、缩容按活跃数不动）。
- 行为：ka 压测首波建连 `scale-up → 2 instances` **1 次**后稳态 0 扩（rate=0）、空闲 `scale-down`、**无缩容后回弹**；40 路混合回归 **80/80**（legacy CONTENT + engine api + proxy 200/404）；性能 ka th=32 **auto 2.04µs/req ~300k qps = fixed1 = engine1**（legacy 3.08µs/254k），全 err=0。
- **本机边界**：2 核 `engine_max=2`，两信号都停在 2 实例，**多核环境的信号差异本机测不出**——用户复测点：多核机 auto qps ≥ fixed1、实例数按新连接场景匹配、短连接仍触发扩容。
- 过程教训：环境重置回滚过未推送的源码改动（沙箱每次从远端领最新仓库）——**先本地提交再验证、最后推送**。

1. **加 accept 计数**——`src/linux/netleaf_linux.c`：`nl_web_engine_t`（struct 止于 L2270）加 `int64_t accept_total;`；`pr_engine_accept_all`（L3685）内 `accept4` 成功返回处（L3705 后）`__atomic_add_fetch(&eng->accept_total, 1, __ATOMIC_RELAXED);`（scaler 跨线程读，原子）。
2. **换扩容信号**——`nl_web_engine_scaler`（L6090）每 100ms 采样各实例 `accept_total` 与上轮差值 → 换算"新连接数/秒"；扩容条件 `over > 0 || total >= live * NL_ENGINE_SCALE_UP_PER_CONN` 改为 `over > 0 || new_conn_rate >= 阈值`：
   - `overload`（ring 满背压）**保留**——单实例容量的真实信号，扩容后新 listen 能吸收之后的新连接；
   - **删除活跃连接数扩容信号**（对 ka 负载无效且正是空转根源）；阶段二迁移落地后再评估是否恢复该信号（届时扩容+迁移能吃下活跃连接）。
3. **阈值参数**——新宏 `NL_ENGINE_SCALE_UP_NEWCONN_PER_S`（建议初值 16/s × live，与旧 PER_CONN 同量级；**具体值压测校准**）。
4. **缩容信号不动**——`total <= live * 2` 连续 10s 判空闲用活跃数是合理的，保持。
5. **镜像**——macOS/Windows 各自 scaler 与 accept 处同构改动。
6. **验证**：ka 稳态 auto 不再扩（线程 2、RSS ≈ fixed1、qps ≈ fixed1 即 +18%）；短连接高翻转仍触发扩容；ring 满 overload 仍触发；ctest 14/14。

#### 阶段二：fd 转移连接迁移（✅ 已完成并验收 2026-12-15，Linux 提交 2666c3d+TSan修复，macOS 镜像同批）

**实现**（Linux + macOS 同构）：`pr_mig_item_t` 交接项 + 引擎字段 `mig_to/mig_lock/mig_head`（自旋锁队列）；`pr_mig_export`（空闲 LOCAL 槽导出，hbuf 所有权转移；TLS/WS/上游/body/在途/proxy 残留不迁；macOS 按其内联状态位判定、`pr_seen` 随项迁移、EV_DELETE 只摘读事件）→ 源安全点摘事件 + `pr_free_slot`（不 close fd）→ 目标安全点 `pr_alloc_slot + import + 挂 epoll`；scaler 扩容后通知连接最多的实例；限量 `min(空闲, count差/2)`；日志词条 23/24/25；退出清队列；`wake_pipe` 跨线程读写全原子（TSan 修复）。

**验收结果**（红线逐项，2 核 Linux）：
- **A 账目**：单轮 + 10 轮反复迁移（扩→迁→缩）每轮 `pending==moved+skipped+failed` 闭合、failed=0；
- **B-6/B-10**：body 逐字节 + WS echo；CONTENT/FILE/DIR/PROXY/WS 业务混合基线轮与迁移轮状态码逐项一致、宿主回调计数一致（cb_bad=0）、WS 迁移窗口 85 轮零中断；
- **D-14**：10 轮反复迁移 10=10=10、缩容 10 次循环成立、err=0；
- **D-15**：TSan 全套插桩修复 3 处竞争后**零报告**（服务端+客户端）；
- **D-16**：30min 长稳 45 轮 err=0、fd=11/th=4 恒定、RSS 平台化 3444-3456kB；
- **D-17**：三轮中位数 auto 265,052 ≥ fixed2 264,869、ctest **14/14**；
- **tid 切换**：DEBUG 档同连接请求 tid 源线程→目标线程。

**遗留**：Windows IOCP 首版不做（既定）；多核环境信号差异与迁移分摊收益待用户 wrk2 复测；done 耗时在目标线程未就绪时 ~1s（安全点自检兜底，pipe 就绪时 0-23ms）。

> 内核无"已 established socket 在线迁移"API（REUSEPORT/BPF 只管新连接、TCP_REPAIR 是 CRIU 冻结用），只能用户态做：A 引擎摘 epoll → 状态导出 → 交接 → B 引擎挂 epoll 导入。

1. **槽位状态导出/导入**——`src/linux/netleaf_linux.c`（引擎 struct 平台私有，首版平台内实现）：新增 `pr_slot_export(eng, idx, blob)` / `pr_slot_import(eng, idx, blob)`。字段清单与 `pr_engine_accept_all` 初始化段（L3715-3740）**逐字段同源对照**，并补 dispatch 侧持有的状态：`pr_outbuf/pr_out_len/pr_out_off`、`pr_acc/pr_acc_st`、`pr_up`（upstream framing）、`pr_req_drain`、`pr_last_active_ms`、`pr_peer_ip`、`pr_route_idx/pr_route_ptr`。**漏字段 = 状态错乱，是首版主风险**。
2. **路由指针复核**——`pr_route_ptr[idx]` 缓存 `nl_web_route_t*`（L3783 使用）：实现前确认路由表为 server 级共享（`nl_web_add_route` 写 server），跨实例可直用该指针；若为实例私有，导出时改为新实例重查。
3. **fd 摘挂与交接队列**——A 线程 `EPOLL_CTL_DEL(eng->epfd, fd)` → 状态 blob 入目标引擎的 **MPSC 交接队列**（每引擎一条 + `eventfd` 唤醒；B 的 epoll 已有 wake_pipe 监听模式可套用，L4630）→ B 线程 `pr_alloc_slot`（L2677）分配槽、`EPOLL_CTL_ADD`、`pr_slot_import`；随后 A 侧 `pr_free_slot`（L2722）释放原槽，`count` 原子从 A 减、B 加。**迁移后 A 不得再持有该 fd 任何状态**（防 double-free/串槽）。
4. **迁移时机**——scaler 扩容成功后通知源实例；源实例在**事件循环安全点**（本轮 events 处理完）扫描**空闲槽位**批量导出。空闲判定：`pr_phase == PR_PHASE_READ_REQ` 且 `pr_out_len == pr_out_off`（无 in-flight 响应）且无上游在途。
5. **首版边界**——只迁空闲 **LOCAL** 连接；proxy 在途不迁，空闲 proxy 连接迁移时**丢弃 `up_pool` 条目**（上游池单线程私有，L4620；B 首次转发重新建连，空闲连接无损）；WS 升级中 / TLS 隧道（绑 wake_pipe 与隧道线程）**不迁**。
6. **每轮迁移量**——建议 `min(空闲数, 两实例 count 差 / 2)`，**初值压测校准**。
7. **缩容对称（可选，首版不做）**——retire 排空维持现状（等连接自然关闭）；后续可先迁走空闲连接加速退役。
8. **平台范围**——Linux 先行、macOS 镜像（同 epoll 结构）；**Windows 引擎为 IOCP，迁移模型不同，首版不做，单独评估**。
9. **验证**：
   - 功能：ka 压测中同一连接迁移后**后续请求由新实例 tid 处理**（日志 tid 切换）、客户端不断线、err=0、响应无错乱；
   - 回归：proxy 混合 40 路并发（第97轮错配用例）、ctest 14/14；
   - 性能：auto（阶段一+二）对 fixed1/fixed2——**auto 应 ≥ fixed2**（本机 fixed2 比 engine1 +11%、fixed4 +20%）；用户环境 wrk2 复测 auto 应回到并超过 fixed1（阶段一 +18%、阶段二按多实例分摊再涨）。

#### 阶段三：双进程 + SCM_RIGHTS fd 复制（已转正，与阶段二并列实施；崩溃隔离收益）

> **已决策都做**：线程与进程两套迁移并存，由阶段四的模式 API 选择。两套机制等价（fd 都无状态、状态 blob 都要序列化），差异在部署形态与收益：线程模式迁移开销略低、部署形态不变；**进程模式额外获得崩溃隔离**（一个引擎实例崩溃不带走整个进程——线程方案同生共死），代价是 fork/进程监督与库形态部署约束。

**原型**（机制验证，已通过；代码在 `prototype/scm-migration/`，不改产品源码）：

- `scm_mig.c`：父进程 A echo 服务 → 处理 45 条后 `sendmsg(SCM_RIGHTS)` 把 2 个连接 fd 与状态 blob（`conn[0] seq=42 slot=0`）同包发给子进程 B → A `close`（引用计数减一，不发 FIN）→ B `recvmsg` 取 fd 挂自己的 epoll 完全接管；
- `client.py`：验证结果 **ok=272 fail=0**——连接全程无中断、无超时、无错配，B 接管 227 条。
- 结论：**SCM_RIGHTS 复制 fd 可行且干净**（同 file description 引用计数、TCP 序号窗口自然延续）；**fd 是无状态的壳**——30+ 槽位字段仍需序列化随包传递（与阶段二 export/import 工作量相同）。

**若实施，硬约束与步骤**：

1. **必须启动时 fork，不能运行中 fork**——运行中的 server 已有引擎/scaler 多线程，多线程进程 `fork()` 只复制调用线程，其他线程持有的锁永久悬空（死锁坑）；启动期单线程 fork 无此问题（`pthread_atfork` 亦可作辅助）。
2. **必须同程序 fork，不能两进程独立启动**——路由表可同步注册，但**回调函数指针与 user_data 跨进程无效**；fork 模型下地址空间 COW 复制，回调天然可用。
3. **库形态部署变更**：NetLeaf 是链接进用户程序的库，双进程意味着父子职责划分、用户接受 fork、日志文件句柄 fork 后共享（两进程写同一 log 文件需 O_APPEND 或独立 fd 处理）。
4. 状态序列化、空闲时机、边界限制（只迁空闲 LOCAL、丢上游池条目、WS/隧道不迁）**与阶段二完全相同**，直接复用其 export/import 设计。
5. 增量收益：**崩溃隔离**（引擎实例崩溃重启即恢复，不带走整个服务）；代价：IPC 序列化比线程内 memcpy 略贵（低频迁移可接受）、进程监督/恢复逻辑。

#### 迁移公共要求（阶段二/三共用，两模式都必须做）

1. **时间同步**：
   - `pr_last_active_ms` / `pr_pool_now_ms()` 走 `CLOCK_MONOTONIC`（系统全局同源）——迁移状态携带的单调时间字段跨线程/跨进程无需换算，**实现时验证此前提**（若状态 blob 含 monotonic 时间戳，导入直接可用）；
   - **日志墙钟基准必须对齐**：第97轮日志时间戳 = `启动墙钟基准 + (单调钟 now − 启动单调基准)`——线程模式同进程天然一致；**进程模式必须 fork 模型**（阶段三约束），子进程继承 A 的基准，迁移前后同一连接的日志时间连续；若将来支持进程独立启动，须 IPC 交换两进程基准做对齐，否则日志时间错位；
   - 迁移导入时若目标实例有独立的超时扫描（`pr_last_active_ms` 与目标 `idle_ms` 比较），确认两实例 idle 配置一致，避免迁移瞬间误判超时踢连接。
2. **迁移日志**（INFO 级，经 `NL_LOGMSG_*` 本地化词条机制，与 `SCALE_UP/SCALE_DOWN` 同风格）：
   - **开始**：`Web: migration started (slot A -> slot B, pending N)`——含源/目标实例标识与待迁连接数；
   - **结束**：`Web: migration done (moved X, skipped Y, Zms)`——含成功迁移数、跳过数（非空闲/有上游/隧道等边界跳过）与耗时；
   - 分批迁移时每批一条开始+结束；线程/进程两模式输出同一格式（进程模式附加进程 pid 便于区分日志来源）。
3. **失败路径报错（每类失败必须有对应 ERROR 级日志，禁止静默；同样经 `NL_LOGMSG_*` 词条，与验收红线 A-2 的原因归类对应）**：
   - 导出失败（槽状态不完整 / 内存不足）→ ERROR：源实例标识 + fd/槽位 + 原因码；
   - 交接通道断开 / sendmsg-recvmsg 失败 → ERROR + **源连接回滚继续服务**（记录回滚结果）；
   - 目标导入失败（槽位满 / 挂 epoll 失败）→ ERROR + fd 回传或 close（防泄漏），源侧账目回滚；
   - fd 回传失败 → ERROR：该连接按设计结局处理，**不许悬挂**；
   - 进程模式：目标进程不存在 / 崩溃（通道 EOF、监督侧发现）→ ERROR + 触发恢复路径；
   - 时间基准检测不一致（进程模式导入前校验）→ ERROR：**拒绝迁移**（宁可不迁，不许带错乱时间导入）；
   - 每条 ERROR 必含：源/目标标识、fd 或槽位、原因码——验收断言按原因码归类计数。

#### 阶段四：模式选择 API（二次开发者在多线程/多进程间选择）

**目标**：一套公共函数（netleaf.h），二次开发的开发者按部署需求选择引擎模式；阶段一信号、scaler 伸缩时机、状态 export/import 设计在两模式间**共用**，仅"fd 交接方式"按模式分派。

1. **新增 API**（与现有 `nl_web_set_engine_threads(n)` 并存、互不冲突）：
   - `nl_web_set_engine_mode(server, mode)`：`NL_WEB_ENGINE_MODE_THREADS`（默认，现行单进程多线程，迁移走阶段二 epoll 摘挂 + 交接队列）/ `NL_WEB_ENGINE_MODE_PROCESSES`（启动期 fork 双进程，迁移走阶段三 SCM_RIGHTS + 状态序列化）；
   - 或与线程数合并的显式形态 `nl_web_set_engine_processes(server, n)`（进程模式实例数）——**接口最终形态实现前定稿**（二选一，倾向前者：一个 mode 枚举 + 现有 threads 配置复用为各模式实例数）。
2. **语义与约束（需写入公共 API 注释/文档）**：
   - 进程模式必须在 `nl_web_start` **之前**设置（启动期单线程 fork，杜绝运行中多线程 fork 死锁坑）；
   - 进程模式下回调/路由依赖 fork 地址空间 COW——**同程序 fork 可用，不支持两进程独立启动**；
   - 进程模式收益 = 崩溃隔离（实例崩溃可重启恢复），日志句柄 fork 后共享需 O_APPEND/独立 fd 处理；
   - 线程模式为默认（部署形态不变，二次开发者无感知升级）。
3. **分派实现**：`nl_web_start` 按 mode 走 fork 分支/线程分支；scaler 扩缩动作调用统一 `pr_engine_migrate(eng_from, eng_to, mode)` 入口，内部按 mode 调阶段二（EPOLL_CTL 交接）或阶段三（SCM_RIGHTS 通道）；阶段一 `accept_total` 信号、空闲判定、边界限制（只迁空闲 LOCAL、丢上游池条目、WS/隧道不迁）两模式共用。
4. **平台范围**：Linux/macOS 双模式；**Windows 线程模式（现行）+ 进程模式单独评估**（IOCP 架构，SCM_RIGHTS 不可用，进程间 fd 传递需 Windows 句柄继承/dup 机制，首版不做）。
5. **验证**：两种 mode 各自过阶段二/三的全部验证项（tid 切换/进程接管、err=0、proxy 40 路错配回归、ctest 14/14、性能 auto ≥ fixed2）；API 层验证默认线程模式行为与现状逐字节一致（兼容性）。

#### 验收红线（阶段二/三/四通用；迁移机制天然"包容出错"——状态丢了、连接漏了、错误被吞都可能表现成"跑通了"，以下任一条不满足即验收失败）

**A. 账目守恒（硬断言，测试代码直接 assert，不靠人眼看日志）**：

1. 每次迁移 `pending == moved + skipped + failed` **严格相等**——出现"消失的连接"（对不上账）直接 FAIL；
2. `failed > 0` 必须伴随 **ERROR 级**日志（含原因码）——禁止只打 INFO 就把失败吞掉；`skipped` 必须逐类给出原因统计，**验收场景中非边界跳过必须为 0**（不许静默跳过）；
3. **fd 守恒**：迁移压测前后 `/proc/<pid>/fd` 数量回基线；连续 N 轮迁移 fd 数不增长（泄漏=FAIL）；
4. **count 守恒**：所有引擎 `count` 之和 == 内核实际 established 连接数（`ss -tn` 对账）；
5. **槽位无悬挂**：迁移后源槽 `free_top` 复原、`hbuf/outbuf/pr_acc` 等配对 free——ASan/UBSan 构建跑迁移测试**零报告**。

**B. 数据完整性（不接受"err=0"作为唯一证据）**：

6. 客户端**逐字节校验**响应内容与顺序（seq 连续、body 完整），迁移窗口内 **0 超时、0 连接重置、0 错配**——err=0 只说明没报错，不说明没丢数据；
7. **非空闲边界必须专项覆盖**：半收请求（请求头发了一半）、`out_len != out_off` 的半发响应（若被空闲判定排除则验证确实不迁且行为不变）、空闲判定临界值、迁移瞬间到达的新请求——每个边界场景迁移后结果与不迁移**完全一致**；
8. **proxy 连接**：迁移或按设计跳过后，当前在途请求必须有明确结局（完整响应 **或** 明确失败），**禁止挂死、半响应、静默丢弃**；丢上游池条目重连的场景要断言重连后数据正确；
9. 长连接跨迁移的**应用层状态连续性**：请求-响应配对不乱序、keep-alive 不被意外关闭（客户端持续读到 FIN 即 FAIL）；
10. **带业务负载验收（硬性）**：验收压测**不得只用 echo / 静态 `/small`**——必须混合真实业务路由一起跑迁移：REST 路由、PROXY 上游转发、FILE/静态目录、宿主响应回调（`nl_web_set_host_response_cb`）、WS 路由等业务路径按比例混合；迁移窗口内断言：各业务路由响应正确（状态码/body/时序与不迁移基线一致）、**宿主响应回调触发次数与参数（endpoint/headers/data/route）与基线逐项一致**、proxy 在途按 B-8 断言；**纯 echo 通过不计入验收**，A/B/C 各组须在业务混合负载下全部成立。

**C. 故障注入（happy path 之外，主动破坏迁移）**：

11. 目标实例不可用 / 交接通道断开 → 迁移**失败回滚**，源连接零感知继续服务（专项断言）；
12. 目标槽位满导致导入失败 → fd 回传或 close + ERROR，**不泄漏**、源侧账目仍守恒（回 A-1/A-3）；
13. 进程模式目标进程崩溃 → 监督侧发现、有恢复路径、无悬挂连接与僵尸槽位。

**D. 强度与工具**：

14. **持续压测中反复迁移**（非一次性：压测窗口内触发多次）与**迁移风暴**（最短节流间隔连续迁移）下 A/B/C 全部成立；
15. **TSan 构建**跑迁移并发测试零报告——交接队列/导出导入是新增竞态面，普通构建抓不到；
16. **长稳**：迁移 + 压测 ≥30min，内存、fd、线程/进程数无增长趋势；
17. **兼容性**：默认线程模式下压测指标（qps、µs/req）与改动前基线在统计带内（**±2% 以内**，同机同法多轮取中位数），日志格式无变化（第97轮三档语义不回归）。

**依赖与顺序**：阶段一独立先上（立即消除劣化）；阶段二线程迁移、阶段三进程迁移并列实施（复用阶段一 accept 计数观测）；阶段四 API 在二/三各自可跑通后收口（契约可先行定接口）。改动集中在 `src/linux/netleaf_linux.c`（scaler L6090、pr_engine_accept_all L3685、nl_web_engine_t 止 L2270、新增 export/import/交接队列与 fork 分支）+ `include/netleaf.h`（模式 API），macOS/Windows 镜像，共享层不动（状态 export/import 若两模式共用可下沉 `src/common/`，实现时定）。

## 已关闭

### Linux 热路径系统调用收敛与 glibc/musl 双兼容

**状态**：已完成并关闭（2026-12-21，第114轮），详情见 CHANGELOG v3.1.1-12/21-1b。

**内容**：Linux accept 路径统一 `accept4` 去除冗余 `fcntl`、正常关闭路径移除 `close` 前多余的 `epoll_ctl(DEL)`、legacy 客户端水平触发单次读；补齐 MQTT 的 musl 头文件依赖；CMake 自动处理 Ubuntu ARM64 `musl-gcc` 的 `libgcc`/`__getauxval` 链接差异；修复 MQTT 服务端启动失败未解锁导致销毁时未定义行为。glibc 与 musl 构建及 `ctest 14/14` 均通过。

### legacy keep-alive 吞吐异常与 4 线程死挂

**状态**：已修复并关闭（2026-12-09），根因与修复记录见 CHANGELOG 6b「小响应吞吐断崖修复（40ms Nagle 延迟）」。

**根因**（与最初两个嫌疑点均无关）：

1. **qps=97/397 断崖**：`web_worker_accept`（web 引擎 worker 池 accept）漏关 Nagle，响应分段发送的第二段被扣住等对端 delayed-ACK（约 40ms/请求）——4 线程 97≈4×25/s，64 线程 397≈16 worker×25/s
2. **"死挂"**：40ms×4000=160s 超过 40s 压测时限的慢速假象，插桩证实无死锁（全部请求走完 P1-P6 响应发送路径）

**修复**：`web_worker_accept` 补 `set_tcp_nodelay`（Linux + macOS 同步；Windows worker 池已废弃、AcceptEx 处已关）。

**复测**：4 线程 16000/16000 err=0（qps=20090）、64 线程 64000/64000 err=0（qps=19149）、ctest 14/14、bench legacy 14694 / engine1 13983 带内。
