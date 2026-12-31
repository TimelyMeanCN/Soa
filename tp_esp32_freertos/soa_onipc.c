#include "soa_onipc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "esp_timer.h"
#include <string.h>
#include <stdbool.h>

const Soa_TransportDriver soa_ipc_driver = {
    .path = SOA_PATH_IPC,
    .node_type = SOA_NODE_IPC,
    .init = soa_ipc_init,
    .create_node = soa_ipc_create,
    .publish = soa_ipc_publish,
    .subscribe = soa_ipc_subscribe_with_info,
    .unsubscribe = soa_ipc_unsubscribe,
    .request_send = soa_ipc_request_send,
    .response_send = soa_ipc_response_send,
};
/* 主机 IPC 实例需要同时持有 BCM/DISPLAY/BMS 的请求、回复与通知订阅。 */
#define MAX_IPC_SERVICES_PER_INST       40U
#define IPC_MSG_MAX_PAYLOAD             32U
#define IPC_QUEUE_DEPTH                 16U
/* ⚠️ 这个栈要跑**所有 IPC 节点的接收回调** —— subscribe 注册的回调是在传输任务里
 *    **同步**执行的, 因此回调里的应用逻辑和 ESP_LOG 全都压在这个栈上。
 *
 *    2048 字节不够: MIO 时代 (2026-09-21) 在回调里加调试日志后爆过栈 ——
 *        ***ERROR*** A stack overflow in task ipc has been detected.
 *    一次 ESP_LOG 的格式化 + UART 写出就要吃掉不少栈。
 *    这里与 soa_oncan 的 CAN_TASK_STACK_SIZE 对齐 (同样要跑回调)。 */
#define IPC_TASK_STACK_SIZE             4096U   /* bytes on ESP-IDF */
#define IPC_TASK_PRIORITY               (tskIDLE_PRIORITY + 2)
#define IPC_BROADCAST_NODE              0xFFU

typedef struct
{
    uint8_t             src_node;
    uint16_t            max_size;
    uint16_t            port_id;
    Soa_MessageType     type;
    message_service_callback callback;
    soa_receive_callback callback_with_info;
} ipc_message_service_t;

typedef struct
{
    uint8_t                 active;
    uint8_t                 node_id;
    ipc_message_service_t   services[MAX_IPC_SERVICES_PER_INST];
} Soa_IpcInstance;

/* Queue item: metadata + data copy */
typedef struct
{
    uint64_t        received_at_us;
    uint8_t         src_node;
    uint8_t         des_node;   /* IPC_BROADCAST_NODE = broadcast */
    uint16_t        port_id;
    Soa_MessageType type;
    uint16_t        data_len;
    uint8_t         data[IPC_MSG_MAX_PAYLOAD];
} IpcQueueItem;

static Soa_IpcInstance ipc_inst[SOA_IPC_MAX_INSTANCES];
static QueueHandle_t   ipc_queue;
static StaticSemaphore_t ipc_lock_buffer;
static SemaphoreHandle_t ipc_lock;
static TaskHandle_t    ipc_task_handle;
static StaticQueue_t   ipc_queue_cb;
static uint8_t         ipc_queue_buf[IPC_QUEUE_DEPTH * sizeof(IpcQueueItem)];
static StackType_t     ipc_task_stack[IPC_TASK_STACK_SIZE / sizeof(StackType_t)];
static StaticTask_t    ipc_task_tcb;

/* ---- node_id → instance lookup ---- */

static Soa_IpcInstance* find_instance_by_node_id(uint8_t node_id)
{
    for (uint8_t i = 0; i < SOA_IPC_MAX_INSTANCES; i++)
    {
        if (ipc_inst[i].active && ipc_inst[i].node_id == node_id)
        {
            return &ipc_inst[i];
        }
    }
    return NULL;
}

static ipc_message_service_t* find_subscription(Soa_IpcInstance* ci, uint8_t source,
                                                 Soa_MessageType type, uint16_t port)
{
    for (size_t i = 0; i < MAX_IPC_SERVICES_PER_INST; ++i)
    {
        ipc_message_service_t* s = &ci->services[i];
        if ((s->callback || s->callback_with_info) && s->src_node == source &&
            s->type == type && s->port_id == port) return s;
    }
    return NULL;
}

/* ---- Enqueue helper (non-blocking from caller context) ---- */

static int8_t enqueue_msg(uint8_t src_node, uint8_t des_node,
                          uint16_t port_id, Soa_MessageType type,
                          const uint8_t* data, size_t data_len)
{
    if (ipc_queue == NULL) return SOA_NOT_OK;
    if (data_len > IPC_MSG_MAX_PAYLOAD) return SOA_NOT_OK;
    if ((des_node == IPC_BROADCAST_NODE) != (type == SoaBroadcast)) return SOA_NOT_OK;

    IpcQueueItem item;
    item.received_at_us = esp_timer_get_time();
    item.src_node = src_node;
    item.des_node = des_node;
    item.port_id  = port_id;
    item.type     = type;
    item.data_len = (uint16_t)data_len;
    memcpy(item.data, data, data_len);

    if (xQueueSend(ipc_queue, &item, 0) != pdTRUE)
    {
        return SOA_NOT_OK; /* queue full, drop */
    }
    return SOA_OK;
}

/* ---- Dispatch: process one dequeued message ---- */

static void deliver(Soa_IpcInstance* ci, const IpcQueueItem* item)
{
    /* Serialize delivery with teardown so no callback can outlive its queue. */
    xSemaphoreTakeRecursive(ipc_lock, portMAX_DELAY);
    const ipc_message_service_t* service = find_subscription(ci, item->src_node, item->type, item->port_id);
    if (!service) service = find_subscription(ci, SOA_NODE_ANY, item->type, item->port_id);
    if (!service || item->data_len > service->max_size)
    {
        xSemaphoreGiveRecursive(ipc_lock);
        return;
    }
    if (service->callback_with_info != NULL)
    {
        const soa_rx_info_t info = {
            .received_at_us = item->received_at_us,
            .path = SOA_PATH_IPC,
            .type = item->type,
            .port_id = item->port_id,
            .source_node = item->src_node,
            .local_node = ci->node_id,
        };
        service->callback_with_info(item->data, item->data_len, &info);
    }
    else
    {
        service->callback(item->data, item->data_len);
    }
    xSemaphoreGiveRecursive(ipc_lock);
}

static void dispatch_broadcast(const IpcQueueItem* item)
{
    for (uint8_t i = 0; i < SOA_IPC_MAX_INSTANCES; i++)
    {
        Soa_IpcInstance* ci = &ipc_inst[i];
        if (!ci->active || ci->node_id == item->src_node) continue;

        deliver(ci, item);
    }
}

static void dispatch_unicast(const IpcQueueItem* item)
{
    Soa_IpcInstance* ci = find_instance_by_node_id(item->des_node);
    if (ci == NULL) return;

    deliver(ci, item);
}

/* ---- IPC background task ---- */

static void soa_ipc_task(void* arg)
{
    (void)arg;
    IpcQueueItem item;

    for (;;)
    {
        if (xQueueReceive(ipc_queue, &item, portMAX_DELAY) == pdTRUE)
        {
            if (item.des_node == IPC_BROADCAST_NODE)
            {
                dispatch_broadcast(&item);
            }
            else
            {
                dispatch_unicast(&item);
            }
        }
    }
}

/* ======== Public API ======== */

void soa_ipc_init(void)
{
    ipc_lock = xSemaphoreCreateRecursiveMutexStatic(&ipc_lock_buffer);
    memset(ipc_inst, 0, sizeof(ipc_inst));

    ipc_queue = xQueueCreateStatic(IPC_QUEUE_DEPTH, sizeof(IpcQueueItem),
                                   ipc_queue_buf, &ipc_queue_cb);

    ipc_task_handle = xTaskCreateStatic(soa_ipc_task, "ipc",
                                        IPC_TASK_STACK_SIZE,
                                        NULL, IPC_TASK_PRIORITY,
                                        ipc_task_stack, &ipc_task_tcb);
}

int8_t soa_ipc_create(uint8_t node_id)
{
    if (find_instance_by_node_id(node_id) != NULL)
    {
        return SOA_OK; /* already exists */
    }
    for (uint8_t i = 0; i < SOA_IPC_MAX_INSTANCES; i++)
    {
        if (!ipc_inst[i].active)
        {
            ipc_inst[i].node_id   = node_id;
            ipc_inst[i].active    = 1;
            return SOA_OK;
        }
    }
    return SOA_NOT_OK;
}
#if 1
int8_t soa_ipc_publish(uint8_t src_node, uint16_t object_id,
                       uint8_t* serialed_data, size_t data_len,
                       uint64_t tx_deadline_usec)
{
    (void)tx_deadline_usec;
    if (find_instance_by_node_id(src_node) == NULL) return SOA_NOT_OK;
    return enqueue_msg(src_node, IPC_BROADCAST_NODE,
                       object_id, SoaBroadcast, serialed_data, data_len);
}
#endif

static int8_t subscribe_ipc(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                            uint16_t port_id, uint16_t max_size, message_service_callback callback,
                            soa_receive_callback callback_with_info)
{
    Soa_IpcInstance* ci = find_instance_by_node_id(own_node);
    if (!ci || (!callback && !callback_with_info)) return SOA_NOT_OK;
    xSemaphoreTakeRecursive(ipc_lock, portMAX_DELAY);
    int8_t result = SOA_NOT_OK;
    ipc_message_service_t* existing = find_subscription(ci, from_node, type, port_id);
    if (existing)
    {
        if (existing->callback == callback && existing->callback_with_info == callback_with_info &&
            existing->max_size == max_size) result = SOA_OK;
    }
    else
    {
        for (size_t i = 0; i < MAX_IPC_SERVICES_PER_INST; ++i)
        {
            ipc_message_service_t* s = &ci->services[i];
            if (s->callback || s->callback_with_info) continue;
            *s = (ipc_message_service_t){
                .src_node = from_node, .port_id = port_id, .type = type, .max_size = max_size,
                .callback = callback, .callback_with_info = callback_with_info,
            };
            result = SOA_OK;
            break;
        }
    }
    xSemaphoreGiveRecursive(ipc_lock);
    return result;
}

int8_t soa_ipc_unsubscribe(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                           uint16_t port_id, soa_receive_callback callback)
{
    Soa_IpcInstance* ci = find_instance_by_node_id(own_node);
    if (!ci || !callback) return SOA_NOT_OK;
    xSemaphoreTakeRecursive(ipc_lock, portMAX_DELAY);
    ipc_message_service_t* s = find_subscription(ci, from_node, type, port_id);
    const bool match = s && s->callback_with_info == callback;
    if (match) *s = (ipc_message_service_t){0};
    xSemaphoreGiveRecursive(ipc_lock);
    return match ? SOA_OK : SOA_NOT_OK;
}

int8_t soa_ipc_subscribe(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                         uint16_t expect_id, uint16_t max_size, message_service_callback callback)
{
    return subscribe_ipc(own_node, from_node, type, expect_id, max_size, callback, NULL);
}

int8_t soa_ipc_subscribe_with_info(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                                   uint16_t port_id, uint16_t max_size, soa_receive_callback callback)
{
    return subscribe_ipc(own_node, from_node, type, port_id, max_size, NULL, callback);
}

int8_t soa_ipc_subscribe_broadcast(uint8_t own_node, uint16_t object_id, uint16_t max_size,
                                   message_service_callback callback)
{
    return soa_ipc_subscribe(own_node, SOA_NODE_ANY, SoaBroadcast, object_id, max_size, callback);
}

int8_t soa_ipc_request_send(uint8_t src_node, uint8_t des_node,
                            uint16_t service_id, uint8_t* serialed_data,
                            size_t data_len, uint64_t tx_deadline_usec)
{
    (void)tx_deadline_usec;
    if (find_instance_by_node_id(src_node) == NULL) return SOA_NOT_OK;
    return enqueue_msg(src_node, des_node,
                       service_id, SoaRequest, serialed_data, data_len);
}

int8_t soa_ipc_response_send(uint8_t src_node, uint8_t des_node,
                             uint16_t service_id, uint8_t* serialed_data,
                             size_t data_len, uint64_t tx_deadline_usec)
{
    (void)tx_deadline_usec;
    if (find_instance_by_node_id(src_node) == NULL) return SOA_NOT_OK;
    return enqueue_msg(src_node, des_node,
                       service_id, SoaResponse, serialed_data, data_len);
}

uint8_t soa_ipc_get_instance_count(void)
{
    uint8_t cnt = 0;
    for (uint8_t i = 0; i < SOA_IPC_MAX_INSTANCES; i++)
    {
        if (ipc_inst[i].active) cnt++;
    }
    return cnt;
}
