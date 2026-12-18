# SOA 详细设计与 API 使用指南

此目录的 SOA 源码来自 [TimelyMeanCN/Soa 的 `sop_esp32` 分支](https://github.com/TimelyMeanCN/Soa/tree/3cf2bc88c10af6d8aaf0358d19370184d1f9176e)。

MIO 使用 ESP-IDF 5.3.2，由 [板级 `can_bus.c`](../hw/can_bus.c) 管理 TWAI 和收发器。CAN 使用 TX GPIO21、RX GPIO20、STB GPIO4（高电平待机）和 500 kbit/s。Central 与 UDS 共享总线，各有一个 SOA 节点。旧版 TWAI 接口仅能确认帧已入发送队列，两个 `*_tracked` 接口在 MIO 上返回 `SOA_NOT_OK`。

板内 IPC 保留 4 个节点。UART 驱动仍为占位。MIO 启动时只注册 CAN、IPC 和 UART。`CONFIG_SOA_ESPNOW_ENABLED` 默认关闭，仅控制 ESP-NOW 源码的编译。`SleepMgr` 由 MIO 维护。

下文的 AIBox 和 TBOX 部分描述上游接入方式。MIO 的驱动注册在 [main.c](../../main/main.c)，本地 UDS 接入在 [diag_soa_can.c](../app/Diag/diag_soa_can.c)。

SOA 为板上的逻辑节点提供发布、订阅和单播服务。业务传入序列化字节，SOA 根据节点、报文类型和端口选择传输。应用负责业务协议、请求与应答的匹配策略以及超时处理。

## 1. 模块结构

```mermaid
flowchart TB
    Board["板级启动<br/>初始化硬件并注册驱动"] --> API["SOA 公共 API<br/>soa.h"]
    HUI["HUI<br/>心跳和 Central 服务"] --> API
    API --> Router["soa_router<br/>驱动注册表和节点对路由表"]
    Router --> CAN["soa_oncan<br/>分片、重组与收发任务"]
    Router --> IPC["soa_onipc<br/>板内队列"]
    Router --> NOW["soa_onespnow<br/>ESP-NOW 收发"]
    Router --> UART["soa_onuart<br/>UART 占位驱动"]
    Diag["RemoteDiagnostics<br/>诊断会话和 P2 / P2*"] --> CAN
    CAN --> TWAI["can_bus<br/>TWAI 队列和 TX 完成通知"]
```

| 模块 | 职责 |
| --- | --- |
| [soa.h](soa.h)、[soa_types.h](soa_types.h) | 公开发送、订阅、注册接口，定义驱动操作表和接收元数据 |
| [soa.c](soa.c) | 公共 API 入口，将调用转给路由器 |
| [soa_router.c](soa_router.c) | 注册驱动、按节点对选路、向多个驱动分发广播和任意来源订阅 |
| [soa_oncan.c](soa_oncan.c)、[can_bus.c](../hw/can_bus.c) | SOA 报文与 CAN 帧转换、队列调度、TWAI 交互 |
| [HUI](../hui.cc)、[RemoteDiagnostics](../../remote_diagnostics.cc) | HUI 使用公共接口，远程诊断使用 CAN 专用接口获取发完时间并管理动态诊断节点 |

## 2. 节点、路径和端口

| 概念 | 定义 |
| --- | --- |
| `node_id` | SOA 逻辑节点号，项目规划为 `1–127`。`1–63` 用于功能节点，`64–127` 为诊断节点预留。Central 为 `2`，HUI 为 `6`。 |
| `SOA_NODE_ANY` | 值为 `0xFF`。订阅时作为 `from_node` 通配符。接收元数据中可表示匿名来源。 |
| `Soa_NodeType` | 创建本地节点时选择驱动，例如 `SOA_NODE_CAN`。 |
| `Soa_PathType` | 路由表中的传输路径，例如 `SOA_PATH_CAN`。 |
| `Soa_MessageType` | `SoaBroadcast`、`SoaRequest` 或 `SoaResponse`。同一个服务的请求和应答可以用相同的 Service ID。 |
| `port_id` | 标识报文用途。广播时称为 `object_id`，单播服务时称为 `service_id`。公共 API 使用 `uint16_t`，CAN 上广播对象为 `0–8191`，服务为 `0–511`。 |

本地节点由驱动持有。发起请求时创建本机的源节点，对端在自己的固件上创建它的节点。IPC 两端都在本机，同样分别创建两个节点。

## 3. 驱动注册与路由

### 启动顺序

1. 板级代码初始化物理硬件。CAN 板先用 `can_init()` 设置 TWAI 引脚、收发器和波特率，当前 AIBox 台架为 500 kbit/s。使用 ESP-NOW 时由板级启动 Wi-Fi，并配置同一信道。
2. 调用 `soa_init()` 初始化路由表，然后用 `soa_register_driver()` 注册本板需要的传输。当前 AIBox 板级依次注册 CAN、IPC、UART 和 ESP-NOW。
3. 调用 `soa_create_node()` 创建本地节点。指定来源订阅和单播发送还需要用 `soa_create_route_path()` 添加节点对。
4. 先完成接收订阅，再开始发请求或发布业务数据。HUI 在上述步骤后订阅 Central 心跳和三个服务的应答。

板级接入代码见 [AIBox 启动实现](../../boards/es8311-ml307-4g-voice/es8311_ml307_4g_voice_board.cc)。

### 注册表和路由表

- 驱动表最多容纳 **8** 个静态 `Soa_TransportDriver`。`path` 和 `node_type` 分别唯一。同一份已就绪的操作表可以重复注册，初始化只执行一次。空描述符、标识冲突、正在初始化的重复注册或表满会返回 `SOA_NOT_OK`。
- 注册时先占用表项，再执行可选的 `init`，结束后驱动才参与分发。描述符采用 `static const` 或具有同等生命周期的常量存储。`init` 为 `void`，注册结果表达注册表状态，硬件可用性通过驱动状态或操作结果判断。
- 路由表最多容纳 **16** 个双向节点对，每对映射到一个 `path`。反向再次配置同一对节点会更新原记录。更换路由后的新调用使用新路径，之前提交到驱动的发送和订阅仍由原驱动处理。
- 路由器用短临界区读写两张表，离开临界区后才调用驱动。`soa_init()` 用于启动，它清空节点对路由表，驱动表保留已注册的操作表。驱动生命周期覆盖系统运行期。

### 分发规则

| 操作 | 路由选择 | 成功条件 |
| --- | --- | --- |
| 创建节点 | 用 `node_type` 找驱动 | 驱动创建本地实例 |
| 单播请求、应答 | 用源节点和目标节点查双向路由，再按 `path` 找驱动 | 选中的驱动接受发送 |
| 指定来源订阅 | 用 `own_node` 和 `from_node` 查双向路由 | 选中的驱动接受订阅 |
| 广播发布、`SOA_NODE_ANY` 订阅 | 遍历支持该操作的已就绪驱动，由各驱动检查本地节点 | 任一驱动接受即返回 `SOA_OK` |

单播缺少路由、驱动或对应操作时返回 `SOA_NOT_OK`。同一个逻辑节点号若在多种传输上都创建了实例，广播可能走多条路径，任意来源订阅也可能从多条路径收到数据。回调可通过 `info->path` 判断来源。

## 4. 公共 API

业务代码包含 [soa.h](soa.h)。板级注册时再包含所选驱动的头文件，例如 `soa_oncan.h` 或 `soa_onipc.h`。

### 初始配置

| API | 参数与用法 |
| --- | --- |
| `soa_init()` | 启动时初始化路由表。由板级或应用初始化代码调用一次。 |
| `soa_register_driver(driver)` | 传入静态驱动描述符，例如 `&soa_can_driver`。成功返回 `SOA_OK`。 |
| `soa_create_node(node_id, node_type)` | 在选中的驱动里创建本地节点。当前公共接口返回 `void`。 |
| `soa_create_route_path(node1, node2, path)` | 配置一个双向节点对。当前公共接口返回 `void`。 |

### 发送与订阅

| API | 参数与用法 |
| --- | --- |
| `soa_publish(source, object_id, data, len)` | 以本地 `source` 发布指定对象，传入序列化后的字节和实际长度。 |
| `soa_request_send(source, destination, service_id, data, len)` | 以本地 `source` 向 `destination` 发送服务请求。 |
| `soa_response_send(source, destination, service_id, data, len)` | 服务端回发，用本地节点作为 `source`，用请求回调的 `info->source_node` 作为 `destination`。 |
| `soa_subscribe(own, from, type, port_id, max_size, callback)` | 在本地 `own` 订阅指定类型和端口。`from` 可以是固定来源或 `SOA_NODE_ANY`。 |
| `soa_subscribe_broadcast(own, object_id, max_size, callback)` | 等价于 `soa_subscribe(own, SOA_NODE_ANY, SoaBroadcast, object_id, max_size, callback)`。按广播对象订阅所有来源。 |
| `soa_subscribe_response_from_any(own, service_id, max_size, callback)` | 等价于 `soa_subscribe(own, SOA_NODE_ANY, SoaResponse, service_id, max_size, callback)`。接收发给 `own` 的指定服务应答，并从元数据区分应答节点。 |

订阅成功返回 `SOA_OK`。发送成功表示驱动已接受报文，实际发完和对端应用应答是后续事件。`SOA_NOT_OK` 表示发送或订阅未被接受。接收格式由 DSDL 生成代码或业务解析器处理，收发双方须使用相同的端口和载荷定义。

`max_size` 是交给驱动的接收尺寸参数。CAN 用它设置重组 extent，超出部分可能被截断。ESP-NOW 对超过订阅长度的帧做过滤，IPC 在广播分发时检查订阅长度。业务回调应按实际 `length` 验证数据，再访问字段。

### 接收回调和元数据

```c
typedef void (*soa_receive_callback)(const uint8_t* data, size_t length,
                                    const soa_rx_info_t* info);
```

| 字段 | 含义 |
| --- | --- |
| `source_node` | 本次发送者的逻辑节点号 |
| `local_node` | 收到本次回调的本地节点，广播订阅也会填写 |
| `path` | 实际接收路径 |
| `type` | 广播、请求或应答 |
| `port_id` | 对象 ID 或服务 ID |
| `received_at_us` | 本机单调时钟的接收时间，单位为微秒。CAN 取最后一帧进入 SOA 接收队列的时间，IPC 取入队时间，ESP-NOW 取 Wi-Fi 收到帧的时间。 |

`data` 和 `info` 的有效期是本次回调。跨任务处理时，先拷贝要用的字节和元数据，再投递事件。接收回调同步运行在传输任务，CAN 回调期间还持有传输层互斥锁。回调保持简短，业务耗时操作交给应用任务。

### 可运行示例（IPC）

这个例子在同一块板上创建两个节点。节点 `10` 订阅状态广播和固定来源的应答，节点 `11` 收到请求后回显一个字节。单独在测试入口调用 `soa_ipc_example_start()`，所需板级配置为 `CONFIG_SOA_ENABLE=y`。

```c
#include "soa.h"
#include "soa_onipc.h"
#include <stdio.h>

enum { kClient = 10, kServer = 11, kStatus = 1234, kEcho = 400 };

static void on_status(const uint8_t* data, size_t length, const soa_rx_info_t* info)
{
    if (length == 1) {
        printf("status from %u: 0x%02X\n", (unsigned)info->source_node, (unsigned)data[0]);
    }
}

static void on_echo_response(const uint8_t* data, size_t length, const soa_rx_info_t* info)
{
    if (length == 1) {
        printf("echo from %u: 0x%02X\n", (unsigned)info->source_node, (unsigned)data[0]);
    }
}

static void on_echo_request(const uint8_t* data, size_t length, const soa_rx_info_t* info)
{
    if (length == 1) {
        uint8_t response[] = {data[0]};
        if (soa_response_send(info->local_node, info->source_node, info->port_id,
                              response, sizeof(response)) != SOA_OK) {
            puts("echo reply enqueue failed");
        }
    }
}

int8_t soa_ipc_example_start(void)
{
    soa_init();
    if (soa_register_driver(&soa_ipc_driver) != SOA_OK) {
        return SOA_NOT_OK;
    }
    soa_create_node(kClient, SOA_NODE_IPC);
    soa_create_node(kServer, SOA_NODE_IPC);
    soa_create_route_path(kClient, kServer, SOA_PATH_IPC);

    if (soa_subscribe_broadcast(kClient, kStatus, 1, on_status) != SOA_OK ||
        soa_subscribe(kClient, kServer, SoaResponse, kEcho, 1, on_echo_response) != SOA_OK ||
        soa_subscribe(kServer, kClient, SoaRequest, kEcho, 1, on_echo_request) != SOA_OK) {
        return SOA_NOT_OK;
    }

    uint8_t status[] = {0x01};
    if (soa_publish(kServer, kStatus, status, sizeof(status)) != SOA_OK) {
        return SOA_NOT_OK;
    }
    uint8_t request[] = {0x42};
    return soa_request_send(kClient, kServer, kEcho, request, sizeof(request));
}
```

输出为 `status from 11: 0x01` 和 `echo from 11: 0x42`。换成 CAN 接入真实 ECU 时，两端各自创建本地节点，使用同一份 DSDL 定义和相同波特率。HUI 的实际例子在 [hui.cc](../hui.cc)，心跳广播对象为 `6152`，读、写和控制应答分别订阅 `301`、`302` 和 `303`。

## 5. 传输层实现

| 路径 | 驱动 | 处理方式与限制 |
| --- | --- | --- |
| CAN | `soa_can_driver` | 使用 Classic CAN 29 位扩展帧和 canard 分片重组。MIO 支持 2 个本地节点，每个节点最多 16 个底层订阅端口和 20 项来源回调。 |
| IPC | `soa_ipc_driver` | 单机 FreeRTOS 队列，最多 4 个本地节点、16 项订阅/节点。队列深度 16，每条报文最大 32 字节。广播交付给本机匹配的其他节点，单播按目标节点投递。 |
| ESP-NOW | `soa_espnow_driver` | 在 MIO 上依赖 `CONFIG_SOA_ESPNOW_ENABLED` 和运行中的 Wi-Fi。最多 4 个本地节点，接收队列深度 8，单帧载荷最大 240 字节。`soa_espnow_add_peer()` 绑定目标节点的 STA MAC，缺少映射时使用无线广播，接收端按帧头目标过滤。 |
| UART | `soa_uart_driver` | 当前为占位驱动，收发和创建节点返回 `SOA_NOT_OK`。 |

### CAN 的收发路径

```mermaid
sequenceDiagram
    participant App as 应用
    participant SOA as SOA CAN 任务
    participant TWAI as CAN Bus / TWAI
    participant ECU as 对端 ECU
    App->>SOA: canard 分片入队并立即唤醒任务
    SOA->>TWAI: 将待发 CAN 帧交给驱动
    TWAI->>ECU: 发送扩展 CAN 帧
    ECU->>TWAI: 回送扩展 CAN 帧
    TWAI->>SOA: 各帧进入接收队列
    SOA-->>App: 重组后交付完整载荷与接收元数据
```

- CAN 底层订阅以本地节点、报文类型和 `port_id` 为键。同一个底层订阅只登记一次，可挂多个来源回调，这些回调共享 `max_size`。显式来源匹配优先于通配来源。相同来源、同一回调和相同 extent 的重复注册可直接成功。
- TX 入队后立即唤醒共享 CAN 任务。驱动发送槽位暂时用完时，周期事件驱动重试。RX 先将扩展帧放入环形队列，再由 SOA 任务重组。应用接收一次重组后的传输。
- 29 位 CAN-ID 承载优先级、报文类别、端口和节点信息。单播服务还携带目标节点。每帧末尾有一个 tail 字节，位 `7/6/5` 分别为起始、结束和交替位，低 `5` 位为 CAN Transfer-ID。多帧传输在重组时还校验 CRC。
- CAN Transfer-ID 由传输层维护。普通 `soa_can_response_send()` 当前使用本地应答计数。诊断节点的应答订阅允许同一 Transfer-ID 的独立完整应答，以接收 `NRC 78` 和之后的最终应答。应用的诊断超时仍以 P2 / P2* 判断。

例如，Nominal 优先级下 `0x64 → 0x65` 的 `0x01A4` 单播请求 CAN-ID 为 `0x136932E4`，反向应答为 `0x12693265`。Transfer-ID 为 0 时，单帧请求 `10 01` 在 CAN 数据栏显示为 `10 01 E0`。其中 `E0` 是 tail，回调的载荷长度为 2。

ESP-NOW 使用 9 字节帧头，依次为 magic `53 4E`、版本、报文类型、源节点、目标节点、两字节小端 `port_id`、一字节载荷长度。之后紧跟载荷。Wi-Fi 回调校验并入队，ESP-NOW 任务分发给应用。

### CAN 专用 API

| API | 用法 |
| --- | --- |
| `soa_can_create(node_id)`、`soa_can_remove(node_id)` | 创建或释放 CAN 本地节点。释放节点时清理该实例的订阅及 SOA 待发送队列。 |
| `soa_can_subscribe_with_info(own, from, type, port_id, max_size, callback)` | 直接在 CAN 注册接收回调。适用于已明确选择 CAN 的模块。 |
| `soa_can_request_send_tracked(src, dst, service_id, data, len, deadline_us, callback, token)` | 上游通过 TWAI `on_tx_done` 跟踪单播末帧。MIO 返回 `SOA_NOT_OK`。 |
| `soa_can_publish_tracked(src, object_id, data, len, deadline_us, callback, token)` | 上游跟踪广播末帧的发送完成时间。MIO 返回 `SOA_NOT_OK`。 |

跟踪发送的 `deadline_us` 是本机单调时钟上的绝对截止时间，例如 `esp_timer_get_time() + 500000`。`token` 由调用者分配为非零本地标识，同一节点待完成或已取消的操作使用不同值。每个本地 CAN 节点同时只能有一个跟踪发送。`callback(token, sent_at)` 在 SOA 任务交付，`sent_at` 为成功时间戳，`-1` 表示发送失败。`token` 仅用于本地回调匹配。

## 6. 远程诊断的接入

| 操作 | TBOX 行为 |
| --- | --- |
| 连接 | 校验 TSP 提交的源、目标 ID。当前有效诊断节点范围为 `100–127`，保留配置的功能地址。使用有效源 ID 创建本地 CAN 节点，并注册应答订阅。 |
| 物理诊断 | 在固定 Service ID `0x01A4` 向目标 ECU 单播请求。只订阅该 ECU 的同号应答。 |
| 功能诊断 | 广播到 `CONFIG_REMOTE_DIAG_FUNCTIONAL_ID` 指定的对象，当前为 `0x007F`。各 ECU 用 `0x01A4` 单播应答给请求节点，TBOX 从 `info->source_node` 区分应答 ECU。 |
| 断开 | TBOX 释放本地诊断节点与会话。连接和断开属于 TBOX 本地操作。 |

固定服务号和 256 字节载荷上限来自 `dsdl_RemoteDiagnostics.UdsTransfer.1.0` 的生成头。CAN 请求与应答载荷直接使用原始 UDS 字节。TBOX 以末帧实际发完开始计时，用接收元数据判定应答到达时间，并把 `NRC 78` 和最终应答转给 TSP。详细的台架步骤见 [TSP 测试平台说明](../../../docs/tsp-test-server_zh.md)。

## 7. 新增传输驱动

在传输模块中定义一份静态 `Soa_TransportDriver`，选定唯一的 `path` 和 `node_type`，实现适用的 `init`、`create_node`、`publish`、`subscribe`、`request_send` 和 `response_send`。其余操作可留空。几个现有驱动的操作表可作为模板，例如 [IPC 驱动](soa_onipc.c)。

在板级启动代码注册该描述符，再配置需要走该路径的节点对。驱动交付接收数据时填充 `soa_rx_info_t`，把数据和元数据一并传给订阅回调。`soa_router.c` 根据注册表调用操作，驱动代码负责本地节点、队列和链路细节。
