# 待办事项

> 记录已确认但尚未着手处理的问题。修复完成后移入对应版本的 CHANGELOG，并从本表删除或标记已关闭。

## 待办

### auto 模式扩容信号失效：长连接负载下新实例空转（压测 auto 比 fixed1 慢 15%）

**状态**：已定位根因、已确认收益方案，待实现（2026-12-14，第102轮）。

**症状**（用户压测，load-start 0.22 极干净背景，21 轮全 err=0，steal/iowait=0）：

```
legacy ka 226,361    nlh ka 209,764    fixed1 ka 104,624    auto ka 89,006
（auto 线程数 4 = 2 引擎 + scaler + main；fixed1 线程数 2；auto RSS 2884k vs fixed1 1884k）
```

**根因**（本机复现三组证据闭环）：

1. `SO_REUSEPORT` 只对**新建立的连接**做 hash 分发，扩容**无法迁移已 accept 的 keep-alive 长连接**。scaler 的扩容信号却是 `total >= live * NL_ENGINE_SCALE_UP_PER_CONN`（**活跃连接数**）——ka 场景连接一建立即触发扩容，而全部长连接早已落在老实例上，**新实例永远接不到活**。
2. 实测：128 连接 keep-alive 压测，扩容到 2 实例后 **365,481 条请求全部由旧实例处理，新实例 0 条**（fixed2 同场景均匀 205,940/201,084）；auto qps 45.7k ≈ engine1 45.7k，低于 fixed2 的 50.9k——扩容没换来任何分摊收益。
3. 反证：扩容后新建 8 个短连接，**3 个分到新实例**——REUSEPORT 绑定与分发正常，问题不在 socket 层，在"连接不迁移 × 扩容信号用活跃连接数"的组合上。
4. 连带影响：scaler 按活跃连接数持续判定高负载 → 在上限内反复扩（engine_max=min(核数,32)），压测/生产每轮都在吃扩容动作（开 listen socket + pthread_create + 新实例大数组 calloc）与空转线程的 RSS、调度开销；轮间缩容后下一轮再扩，抖动重复发生。

**方案**（确认有较大收益后实现）：把扩容信号从"活跃连接数"改为**新连接到达速率**（引擎 accept 累计计数，scaler 每 100ms 采样 diff）：

- ka 长连接稳态：新连接速率 ≈ 0 → **不扩容** → auto 行为收敛到 fixed1（用户口径 89k → ≈104.6k，**+18%**），消除空转实例（RSS 2884k → 1884k、线程 4 → 2）与每轮扩缩动作；
- 短连接高翻转场景：accept 速率高 → 正常扩容，且新实例确实能分到新连接（短连接 3/8 实测可分到）→ 保留 auto 对该场景的收益；
- `overload`（ring 满背压）信号保留——背压是单实例容量的真实信号，扩容后新 listen 能吸收**之后**的新连接。

**验证口径**：复用本机压测（`/tmp/autobench_server` + `/tmp/cclient`，fixed1/fixed2/auto 三档对照 + 按 tid 统计各实例处理量）；用户环境 wrk2 复测 auto 应回到 fixed1 水平。

**范围**：`src/linux/netleaf_linux.c`（scaler 信号、引擎 accept 计数）；macOS/Windows 镜像同步。

## 已关闭

### legacy keep-alive 吞吐异常与 4 线程死挂

**状态**：已修复并关闭（2026-12-09），根因与修复记录见 CHANGELOG 6b「小响应吞吐断崖修复（40ms Nagle 延迟）」。

**根因**（与最初两个嫌疑点均无关）：

1. **qps=97/397 断崖**：`web_worker_accept`（web 引擎 worker 池 accept）漏关 Nagle，响应分段发送的第二段被扣住等对端 delayed-ACK（约 40ms/请求）——4 线程 97≈4×25/s，64 线程 397≈16 worker×25/s
2. **"死挂"**：40ms×4000=160s 超过 40s 压测时限的慢速假象，插桩证实无死锁（全部请求走完 P1-P6 响应发送路径）

**修复**：`web_worker_accept` 补 `set_tcp_nodelay`（Linux + macOS 同步；Windows worker 池已废弃、AcceptEx 处已关）。

**复测**：4 线程 16000/16000 err=0（qps=20090）、64 线程 64000/64000 err=0（qps=19149）、ctest 14/14、bench legacy 14694 / engine1 13983 带内。
