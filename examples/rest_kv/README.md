# rest_kv — REST 内存 KV 示例

演示 NetLeaf REST 路由能力（web 引擎路径）：

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/items` | 列表 |
| POST | `/items` | 创建（body 原文入库） |
| GET | `/items/:id` | 单条（`:id` 路径参数） |
| PUT | `/items/:id` | 更新 |
| DELETE | `/items/:id` | 删除（204） |
| GET | `/` | 说明页 |

同一 pattern `/items/:id` 按 GET/PUT/DELETE 分发到不同 handler，即 REST
方法分发；path 命中但方法不符时服务端自动回 `405` 并带 `Allow` 头。

## 构建（手动）

```bash
gcc -std=c99 -I../../include rest_kv.c -o rest_kv \
    -L../../build/lib -lnetleaf -Wl,-rpath,../../build/lib
```

## 运行

```bash
./rest_kv 18090
```

## 体验

```bash
curl -s localhost:18090/items                      # {"items":[]}
curl -s -X POST localhost:18090/items -d '{"a":1}' # {"id":1}
curl -s localhost:18090/items/1                    # {"id":1,"value":{"a":1}}
curl -s -X PUT localhost:18090/items/1 -d '{"b":2}'
curl -s -i -X DELETE localhost:18090/items/1       # 204 No Content
curl -s -i -X PATCH localhost:18090/items/1        # 405 + Allow: GET, POST, ...
```

## 相关 API

- `nl_web_add_route_handler(server, method, pattern, handler, userdata)` — 注册 REST 路由
- `nl_rest_param / nl_rest_query / nl_rest_header` — 请求上下文
- `nl_rest_resp_status / nl_rest_resp_header / nl_rest_resp_json / nl_rest_resp_text / nl_rest_resp_html` — 响应辅助
- `nl_server_set_rest` — 同一套 router 挂到 nl_server（TCP/HTTP handler 路径）
