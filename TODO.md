# 待办事项

> 记录已确认但尚未着手处理的问题。修复完成后移入对应版本的 CHANGELOG，并从本表删除或标记已关闭。

## 待修复

### legacy keep-alive 吞吐异常与 4 线程死挂

**状态**：已确认复现，暂不修复（2026-12-08 记录）

**现象**（外部 h1load 实测，服务端 legacy worker 池模式）：

| 场景 | 结果 |
|---|---|
| 64 线程 ka | err=0（连接保持目标达成），但 **qps=397**——仅为同参数 close 模式的 1/140，吞吐异常 |
| 4 线程 ka | **死挂**——40s 超时未完成（非提交声明的 30s 收发超时路径，说明有路径没走到超时回收） |

**复现**：

```
web_perf 19884 legacy
h1load 19884 4 4000 /api ka
```

**嫌疑点**（均来自 keep-alive 改动，二选一或叠加）：

1. `worker_maybe_grow` 全忙判定——`active_workers >= worker_count` 才扩容：低并发（4 线程）下是否误判导致连接排队无人处理；全忙判定 + 积压 poll 的组合在某些时序下是否永不触发或触发后反而占死
2. `nl_handle_request_once` 连接级循环——keep-alive 连接在 `recv` 上阻塞等待下一请求，配合 30s `SO_RCVTIMEO`；4 线程死挂说明存在**未受该超时约束的等待点**（如对端半开、响应未发完、或 grow 后新线程的 accept 路径），需逐路径核对

**关联背景**：

- 修复该问题的改动已合入 6b（legacy worker 池连接级 keep-alive + worker 全忙判定扩容）
- 本地专项脚本（64 线程 × 单连接 × 10 请求短压测）曾全过（err=0、640/640），但未覆盖长时吞吐与低并发死锁——验证盲区
- legacy bench（`bench_web legacy` 短连接客户端）实测 14823 QPS 正常带内，与 h1load ka 长连接场景行为不同，两者需分别回归

**验收标准**：

- `h1load <port> 4 4000 /api ka` 在超时内完成且 err=0，qps 与 close 模式同数量级
- `h1load <port> 64 ... /api ka` err=0 且 qps 不低于 close 模式的明显比例（消除 1/140 断崖）
- 回归：ctest、短连接 bench、64 线程短压测不回退
