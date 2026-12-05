# SOP / SOA — Service Oriented Protocol（面向服务的协议）

SOP 本目录 (`main/soa/Sop/`) 是一个**通信中间件**：它把"谁和谁通信（node）"、
"走哪条物理链路（path / transport）"、"通什么信（service / port）"三个概念解耦，
上层业务只用统一的 C API 收发消息，底层可以在 CAN、IPC、UART、ESP-NOW 之间切换
而不用改业务代码。

## 三个概念

```mermaid
flowchart LR
    N["Node 节点<br/>7-bit node_id (1～127)<br/>通信的逻辑主体"] -- "走哪条链路?" --> P
    P["Path 路径<br/>SOA_PATH_CAN / IPC / UART / ESP-NOW<br/>物理传输通道"]
    S["Service 服务<br/>16-bit port_id + Soa_MessageType<br/>一对 收/发 端点"]
    N & P -. "被 Service 使用" .- S
```


- **Node（节点）**：一个逻辑通信主体，用 7-bit `node_id`（1～127）标识，例如
  `MASTER_NODE_ID=2`（中央控制器）、`HUI_NODE_ID=6`（本板 AI 音箱）、
  `BCM_NODE_ID=4`、`MCU_NODE_ID=5`、`BMS_NODE_ID=7`。每个 node 通过
  `soa_create_node(node_id, Soa_NodeType)` 登记到**某一种**传输上。
  号段规则：1～63 功能节点，64～127 预留给诊断节点（诊断不复用功能节点号）。
- **Path（路径）**：一种物理传输通道，即 `Soa_PathType`：
  `SOA_PATH_CAN=0`、`SOA_PATH_IPC=1`、`SOA_PATH_UART=2`、`SOA_PATH_ESPNOW=3`。
  路由表按 **(node 对)** 记录用哪条 path —— 两个节点之间走 CAN 还是走 ESP-NOW，
  是配置出来的，不是硬编码的。
- **Service（服务）**：一次通信的"端点"，由 16-bit `port_id` + `Soa_MessageType`
  标识（`SoaBroadcast=0 / SoaResponse=1 / SoaRequest=2`）。三种交互模式都使用
  `soa_receive_callback` 交付报文和接收元数据。

## 通信模式与路由表

指定节点时按节点对查路由。广播和任意来源订阅尝试本地节点已登记的传输。

```mermaid
flowchart TB
    subgraph APIROUTE["API 与路由表"]
        A1["soa_request_send(src,des)"]
        A2["soa_response_send(src,des)"]
        A3["soa_subscribe(own,from)"]
        A4["soa_publish(source,object_id)"]
        A5["soa_subscribe_broadcast(own)"]
        A6["soa_subscribe_response_from_any(own)"]
    end
    subgraph RT["soa_router_get_route_path"]
        LUT["查 (src,des) 节点对<br/>SOA_PATH_* 之一<br/>查不到 = SOA_PATH_UNKNOWN"]
    end
    subgraph TX["实际去向"]
        ONE["只发/收在查询到的那一种传输上<br/>UNKNOWN → SOA_NOT_OK(直接失败)"]
        ALL["尝试本地节点已登记的传输<br/>任一成功即 SOA_OK"]
    end

    A1 --> LUT
    A2 --> LUT
    A3 -->|指定来源| LUT
    A3 -->|SOA_NODE_ANY| ALL
    LUT --> ONE
    A4 --> ALL
    A5 --> ALL
    A6 --> ALL
```

| API | 用路由表？ | 含义 |
|---|---|---|
| `soa_request_send(src, des, service_id, ...)` | ✅ 走 `(src,des)` 查到的 path | 客户端发起一次服务调用 |
| `soa_response_send(src, des, service_id, ...)` | ✅ 同上 | 服务端回一次响应 |
| `soa_subscribe(own, from, type, port_id, ...)` | 指定来源时查 `(own, from)` 路由，`SOA_NODE_ANY` 时尝试已注册的传输 | 按来源和报文类型订阅 |
| `soa_publish(source, object_id, ...)` | ❌ 广撒到全部传输 | 广播发布（canard port = `object_id`） |
| `soa_subscribe_broadcast(own, object_id, ...)` | 尝试在该本地节点已注册的传输上挂回调 | 接收任意发布者的 `SoaBroadcast` 对象 |
| `soa_subscribe_response_from_any(own, service_id, ...)` | 尝试在该本地节点已注册的传输上挂回调 | 接收任意来源发给该本地节点的 `SoaResponse` |

请求和应答的发送，以及指定来源的订阅，都要先用 `soa_create_route_path(a, b, path)` 建路由。
任意来源的 `SoaRequest` 可以用 `soa_subscribe(own, SOA_NODE_ANY, SoaRequest, service_id, ...)` 订阅。

### 接收元数据

`soa_subscribe()`、`soa_subscribe_broadcast()` 和 `soa_subscribe_response_from_any()`
通过 `callback(data, length, info)` 交付报文。`soa_rx_info_t` 包含发送节点、本地接收节点、报文类型、端口、传输路径和本机单调时钟的接收时间（微秒）。广播的 `local_node` 是当前订阅节点。
CAN 使用最后一帧进入接收队列的时间，ESP-NOW 使用收到帧的时间，IPC 使用消息入队的时间。`data` 和 `info` 在回调期间有效，跨任务使用时须复制所需内容。

## 本仓库中的典型接线

```c
soa_init();
soa_create_node(HUI_NODE_ID, SOA_NODE_CAN);
soa_create_route_path(HUI_NODE_ID, MASTER_NODE_ID, SOA_PATH_CAN);
soa_subscribe_broadcast(HUI_NODE_ID, dsdl_Host_HostHeartbeat_1_0_FIXED_PORT_ID_,
                        dsdl_Host_HostHeartbeat_1_0_EXTENT_BYTES_, on_host_heartbeat);
/* HuiRpc uses service IDs 301, 302 and 303. */
```
