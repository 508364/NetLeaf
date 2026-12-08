# 待办事项

> 记录已确认但尚未着手处理的问题。修复完成后移入对应版本的 CHANGELOG，并从本表删除或标记已关闭。

## 已关闭

### legacy keep-alive 吞吐异常与 4 线程死挂

**状态**：已修复并关闭（2026-12-09），根因与修复记录见 CHANGELOG 6b「小响应吞吐断崖修复（40ms Nagle 延迟）」。

**根因**（与最初两个嫌疑点均无关）：

1. **qps=97/397 断崖**：`web_worker_accept`（web 引擎 worker 池 accept）漏关 Nagle，响应分段发送的第二段被扣住等对端 delayed-ACK（约 40ms/请求）——4 线程 97≈4×25/s，64 线程 397≈16 worker×25/s
2. **"死挂"**：40ms×4000=160s 超过 40s 压测时限的慢速假象，插桩证实无死锁（全部请求走完 P1-P6 响应发送路径）

**修复**：`web_worker_accept` 补 `set_tcp_nodelay`（Linux + macOS 同步；Windows worker 池已废弃、AcceptEx 处已关）。

**复测**：4 线程 16000/16000 err=0（qps=20090）、64 线程 64000/64000 err=0（qps=19149）、ctest 14/14、bench legacy 14694 / engine1 13983 带内。
