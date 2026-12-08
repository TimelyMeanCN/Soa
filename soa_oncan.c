/**
 * soa_oncan.c - SOA CAN transport layer
 *
 * Ported from the STM32 FDCAN version, then from the MIO ESP32-C6 TWAI version.
 * Key differences from the original:
 *   - HAL FDCAN TX FIFO  -> can_bus.c send queue (IDF 6.x new TWAI driver)
 *   - RX ISR ring buffer  -> can_bus.c RX task pushes into this file's ring buffer
 *   - HAL_FDCAN_* API    -> can_send()/can_set_extra_rx_handler() via can_bus wrapper
 *
 * 报文体用 can_frame_t (can_bus.h 里的中立类型), 因此本文件不依赖任何 TWAI 头文件。
 */
#include "soa_oncan.h"
#include "canard.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "can_bus.h"

#include <esp_log.h>
#include <esp_timer.h>

const Soa_TransportDriver soa_can_driver = {
    .path = SOA_PATH_CAN,
    .node_type = SOA_NODE_CAN,
    .init = soa_can_init,
    .create_node = soa_can_create,
    .publish = soa_can_publish,
    .subscribe = soa_can_subscribe_with_info,
    .request_send = soa_can_request_send,
    .response_send = soa_can_response_send,
};

#define TAG "SoaCan"

/*
 * 订阅的 transfer-ID 超时。
 *
 * canard 只接受"期望的下一个 transfer-ID"(严格的 +1), 不匹配的帧会被**静默丢弃**
 * (canard.c 的 rxSessionUpdate: correct_tid)。唯一的绕行是超时路径:
 * rxSessionSynchronize 认为"距上一次成功接收超过 transfer_id_timeout_usec"时,
 * 允许用同一个 transfer-ID 重启接收会话。
 *
 * ⇒ 如果对端的应答 transfer-ID 不递增, 第一帧之后的所有应答都会被丢掉, 只有间隔
 *   超过这个超时的那些才收得下。现场表现就是"CAN 卡上明明有应答, 固件却次次报
 *   超时"。调小它可以让"重复 TID 的"对端也能被立刻接受。
 *
 * 默认 2000 ms = CANARD_DEFAULT_TRANSFER_ID_TIMEOUT_USEC, 即保持库的原始行为。
 */
#ifndef CONFIG_SOA_CAN_TRANSFER_ID_TIMEOUT_MS
#define CONFIG_SOA_CAN_TRANSFER_ID_TIMEOUT_MS 2000
#endif

#define SOA_CAN_TID_TIMEOUT_USEC_ \
    ((CanardMicrosecond)(CONFIG_SOA_CAN_TRANSFER_ID_TIMEOUT_MS) * 1000ULL)

/* SOA reserves nodes 64–127 for diagnostic traffic (soa_types.h). */
#define SOA_DIAGNOSTIC_NODE_ID_MIN  64U

/* ---- Per-instance constants ---- */
#define TX_RETRY_EVENT              0x01U
#define TX_CONFIRM_EVENT            0x02U
#define RX_NOTIFICATION             0x04U
#define TX_QUEUED_EVENT             0x08U

#define MAX_MSG_SERVICES_PER_INST   20U
#define MAX_SUBSCRIPTIONS_PER_INST  16U
#define CAN_TASK_STACK_SIZE         4096U   /* bytes (ESP-IDF counts stack in bytes) */
#define TX_STREAM_CACHE_SIZE        64U

typedef struct
{
    uint8_t             src_node;
    uint16_t            port_id;
    Soa_MessageType     type;
    message_service_callback callback;
    soa_can_receive_callback callback_with_source;
    soa_receive_callback callback_with_info;
} can_message_service_t;

typedef struct
{
    struct CanardRxSubscription subscription;
    enum CanardTransferKind kind;
} SoaCanRxPort;

typedef struct
{
    soa_can_sent_callback callback;
    uint64_t deadline;
    uint32_t token;
    uint16_t service_id;
    uint8_t destination;
    bool broadcast;
} SoaTxTracking;

typedef struct
{
    int64_t sent_at;
    uint32_t token;
} SoaTxCompletion;

typedef struct
{
    uint64_t last_used;
    uint16_t service_id;
    uint8_t source;
    uint8_t destination;
    uint8_t next_id;
} SoaTxStream;

typedef struct
{
    uint8_t                     active;
    struct CanardInstance        canard;
    struct CanardTxQueue         tx_queue;
    uint64_t                    msg_expire;
    uint64_t                    req_expire;
    uint64_t                    rsp_expire;
    uint8_t                     msg_transfer_id;
    uint8_t                     req_transfer_id;
    uint8_t                     rsp_transfer_id;
    SoaTxTracking               tracking;
    SoaTxCompletion             completion;

    uint8_t                     rx_port_count;
    uint8_t                     service_count;
    SoaCanRxPort                 rx_ports[MAX_SUBSCRIPTIONS_PER_INST];
    can_message_service_t        services[MAX_MSG_SERVICES_PER_INST];
} Soa_CanInstance;

static Soa_CanInstance can_inst[SOA_CAN_MAX_INSTANCES];
static SoaTxStream tx_streams[TX_STREAM_CACHE_SIZE];

/* ---- CAN RX ring buffer (task context: can_bus RX task -> ring -> process) ---- */
/* A 256-byte diagnostic transfer with CRC can arrive in 37 Classic CAN frames. */
#define CAN_RX_RING_SIZE    64U

typedef struct
{
    uint32_t ext_id;
    uint8_t  dlc;
    uint8_t  data[8];
    uint64_t received_at;
} CanRxFrame;

static struct
{
    CanRxFrame       frames[CAN_RX_RING_SIZE];
    volatile uint8_t head;   /* written by producer */
    volatile uint8_t tail;   /* read by consumer    */
} can_rx_ring;

/* ---- Single shared CAN task & timer ---- */
static TaskHandle_t  soa_can_task_handle;
static StackType_t   soa_can_task_stack[CAN_TASK_STACK_SIZE / sizeof(StackType_t)];
static StaticTask_t  soa_can_task_tcb;
static TimerHandle_t soa_can_timer_handle;
static StaticTimer_t soa_can_timer_buf;

/* The SOA mutex covers node lifetimes and libcanard. Only the completion mailbox is shared with the ISR. */
static SemaphoreHandle_t soa_can_lock;
static StaticSemaphore_t soa_can_lock_buffer;
static portMUX_TYPE soa_can_completion_lock = portMUX_INITIALIZER_UNLOCKED;

/* ---- node_id -> instance lookup ---- */

static Soa_CanInstance* find_instance_by_node_id(uint8_t node_id)
{
    for (uint8_t i = 0; i < SOA_CAN_MAX_INSTANCES; i++)
    {
        if (can_inst[i].active && can_inst[i].canard.node_id == node_id)
        {
            return &can_inst[i];
        }
    }
    return NULL;
}

/* ---- Shared helpers ---- */

static uint64_t get_system_tick_usec(void)
{
    return (uint64_t)esp_timer_get_time();
}

static void* memory_allocate(void* const user_reference, const size_t size)
{
    (void)user_reference;
    return pvPortMalloc(size);
}

static void memory_deallocate(void* const user_reference,
                              const size_t size,
                              void* const pointer)
{
    (void)user_reference;
    (void)size;
    vPortFree(pointer);
}

/* ---- Per-instance internal functions ---- */

static const can_message_service_t* find_subscription(const Soa_CanInstance* ci, uint8_t node_id,
                                                       uint16_t port_id, Soa_MessageType type)
{
    const can_message_service_t* wildcard = NULL;
    for (size_t i = 0; i < ci->service_count; ++i)
    {
        const can_message_service_t* service = &ci->services[i];
        if (service->port_id != port_id || service->type != type) continue;
        if (service->src_node == node_id) return service;
        if (service->src_node == SOA_NODE_ANY) wildcard = service;
    }
    return wildcard;
}

/* ---- Ring buffer helpers ---- */

static inline uint8_t ring_next(uint8_t idx)
{
    return (uint8_t)((idx + 1U) % CAN_RX_RING_SIZE);
}

static void ring_push(uint32_t ext_id, uint8_t dlc, const uint8_t* data)
{
    const uint8_t head = __atomic_load_n(&can_rx_ring.head, __ATOMIC_RELAXED);
    const uint8_t next = ring_next(head);
    if (next != __atomic_load_n(&can_rx_ring.tail, __ATOMIC_ACQUIRE))
    {
        CanRxFrame* f = &can_rx_ring.frames[head];
        f->ext_id = ext_id;
        f->dlc    = dlc;
        f->received_at = get_system_tick_usec();
        for (uint8_t i = 0; i < dlc && i < 8U; i++)
        {
            f->data[i] = data[i];
        }
        __atomic_store_n(&can_rx_ring.head, next, __ATOMIC_RELEASE);
    }
}

/* ---- TX completion handoff: TWAI ISR -> SOA task ---- */

static bool on_tracked_tx_done(void* context, uint32_t token, bool success)
{
    Soa_CanInstance* ci = context;
    const int64_t completed_at = success ? esp_timer_get_time() : -1;
    portENTER_CRITICAL_ISR(&soa_can_completion_lock);
    const bool current = ci->completion.token == token;
    if (current)
        ci->completion.sent_at = completed_at;
    portEXIT_CRITICAL_ISR(&soa_can_completion_lock);

    BaseType_t woken = pdFALSE;
    if (current)
        xTaskNotifyFromISR(soa_can_task_handle, TX_CONFIRM_EVENT, eSetBits, &woken);
    return woken == pdTRUE;
}

static void start_tx_tracking(Soa_CanInstance* ci, SoaTxTracking tracking)
{
    ci->tracking = tracking;
    portENTER_CRITICAL(&soa_can_completion_lock);
    ci->completion = (SoaTxCompletion){.token = tracking.token};
    portEXIT_CRITICAL(&soa_can_completion_lock);
}

/* Runs under soa_can_lock. A canceled node can be reused while its old frame is still in the driver. */
static void dispatch_tx_completion(Soa_CanInstance* ci)
{
    const SoaTxTracking tracking = ci->tracking;
    if (tracking.callback == NULL) return;
    const bool expired = get_system_tick_usec() >= tracking.deadline;

    portENTER_CRITICAL(&soa_can_completion_lock);
    const int64_t sent_at = ci->completion.sent_at;
    if (sent_at != 0 || expired)
        ci->completion = (SoaTxCompletion){0};
    portEXIT_CRITICAL(&soa_can_completion_lock);
    if (sent_at == 0 && !expired) return;

    ci->tracking = (SoaTxTracking){0};
    tracking.callback(tracking.token, sent_at > 0 && (uint64_t)sent_at <= tracking.deadline ? sent_at : -1);
}

/* ---- RX processing: one frame -> all active instances ---- */
#define CAN_ID_FLAG_SERVICE    (UINT32_C(1) << 25U)
#define CAN_ID_FLAG_REQUEST    (UINT32_C(1) << 24U)
#define CAN_ID_OFF_DST_NODE    7U
#define CAN_ID_OFF_SERVICE_ID  14U
#define CAN_ID_NODE_ID_MAX     0x7FU
#define CAN_ID_SERVICE_ID_MAX  0x1FFU
#define CAN_ID_OFF_OBJECT_ID   8U
#define CAN_ID_OBJECT_ID_MAX   0x1FFFU
#define CAN_TAIL_END           0x40U
#define CAN_TAIL_TID_MAX       0x1FU

static void process_rx_frame(const CanRxFrame* f)
{
    struct CanardFrame frame;
    frame.extended_can_id = f->ext_id;
    frame.payload.size    = f->dlc;
    frame.payload.data    = (const void*)f->data;

    const uint8_t tail = f->dlc > 0U ? f->data[f->dlc - 1U] : 0U;
    const uint8_t source = (uint8_t)(f->ext_id & CAN_ID_NODE_ID_MAX);
    const uint16_t port = (uint16_t)((f->ext_id >> CAN_ID_OFF_SERVICE_ID) & CAN_ID_SERVICE_ID_MAX);
    const bool is_request = (f->ext_id & CAN_ID_FLAG_REQUEST) != 0;

    for (uint8_t i = 0; i < SOA_CAN_MAX_INSTANCES; i++)
    {
        Soa_CanInstance* ci = &can_inst[i];
        if (!ci->active) continue;

        const bool     is_service_frame  = (f->ext_id & CAN_ID_FLAG_SERVICE) != 0;
        const bool     addressed_to_self = is_service_frame &&
                                           (((f->ext_id >> CAN_ID_OFF_DST_NODE) & CAN_ID_NODE_ID_MAX) ==
                                            ci->canard.node_id);
        if (ci->tracking.callback != NULL && ((!is_service_frame && ci->tracking.broadcast) ||
            (addressed_to_self && !is_request && !ci->tracking.broadcast &&
             ci->tracking.destination == source && ci->tracking.service_id == port)))
        {
            /* An immediate response can be queued while TX_CONFIRM_EVENT is pending. */
            dispatch_tx_completion(ci);
        }

        struct CanardRxSubscription* subscription;
        struct CanardRxTransfer rx_transfer;
        const int8_t result = canardRxAccept(&ci->canard, f->received_at,
                                             &frame, 0,
                                             &rx_transfer, &subscription);

        const can_message_service_t* delivery = NULL;
        if (result == 1)
        {
            delivery = find_subscription(
                ci,
                rx_transfer.metadata.remote_node_id,
                rx_transfer.metadata.port_id,
                (Soa_MessageType)rx_transfer.metadata.transfer_kind);
            if (delivery != NULL)
            {
                if (delivery->callback_with_info != NULL)
                {
                    const soa_rx_info_t info = {
                        .received_at_us = f->received_at,
                        .path = SOA_PATH_CAN,
                        .type = (Soa_MessageType)rx_transfer.metadata.transfer_kind,
                        .port_id = rx_transfer.metadata.port_id,
                        .source_node = rx_transfer.metadata.remote_node_id,
                        .local_node = ci->canard.node_id,
                    };
                    delivery->callback_with_info(rx_transfer.payload.data, rx_transfer.payload.size, &info);
                }
                else if (delivery->callback_with_source != NULL)
                    delivery->callback_with_source(rx_transfer.metadata.remote_node_id, rx_transfer.payload.data,
                                                   rx_transfer.payload.size, f->received_at);
                else
                    delivery->callback(rx_transfer.payload.data, rx_transfer.payload.size);
            }
            ci->canard.memory.deallocate(NULL, 0,
                rx_transfer.payload.data);
        }

        /* Intermediate frames normally return zero while libcanard is assembling the transfer. */
        if (addressed_to_self && (tail & CAN_TAIL_END))
        {
            const uint8_t  transfer_id = (uint8_t)(tail & CAN_TAIL_TID_MAX);
            const char*    kind        = is_request ? "req" : "resp";

            if ((result == 1) && (delivery != NULL))
            {
                ESP_LOGI(TAG, "RX svc=%u %s src=%u ext_id=0x%08X tid=%u → 已交付应用",
                         (unsigned)port, kind, (unsigned)source,
                         (unsigned)f->ext_id, (unsigned)transfer_id);
            }
            else
            {
                ESP_LOGW(TAG,
                         "RX svc=%u %s src=%u ext_id=0x%08X tid=%u → **没被收货** "
                         "(canard=%d, 回调=%s)",
                         (unsigned)port, kind, (unsigned)source,
                         (unsigned)f->ext_id, (unsigned)transfer_id, (int)result,
                         (delivery != NULL) ? "有" : "无");
            }
        }
    }
}

static void inst_tx_flush(Soa_CanInstance* ci)
{
    for (struct CanardTxQueueItem* ti = NULL;
         (ti = canardTxPeek(&ci->tx_queue)) != NULL;)
    {
        if (ti->tx_deadline_usec && ti->tx_deadline_usec <= get_system_tick_usec())
        {
            canardTxFree(&ci->tx_queue, &ci->canard, canardTxPop(&ci->tx_queue, ti));
            continue;
        }
        /* Cyphal/CAN 全部用 29 位扩展帧。can_send() 会把数据拷进它自己的
           持久发送槽位, 所以这里返回后可以放心让 canardTxFree() 释放报文缓冲。 */
        can_frame_t frame = {0};
        frame.extended = true;
        frame.id       = ti->frame.extended_can_id;
        frame.dlc      = (uint8_t)ti->frame.payload.size;
        if (frame.dlc > sizeof(frame.data))
        {
            frame.dlc = sizeof(frame.data);
        }
        for (uint8_t i = 0; i < frame.dlc; i++)
        {
            frame.data[i] = ((const uint8_t*)ti->frame.payload.data)[i];
        }
        const SoaTxTracking* tracking = &ci->tracking;
        const bool tracked_address = tracking->broadcast
            ? (frame.id & CAN_ID_FLAG_SERVICE) == 0 &&
              ((frame.id >> CAN_ID_OFF_OBJECT_ID) & CAN_ID_OBJECT_ID_MAX) == tracking->service_id
            : (frame.id & (CAN_ID_FLAG_SERVICE | CAN_ID_FLAG_REQUEST)) ==
                (CAN_ID_FLAG_SERVICE | CAN_ID_FLAG_REQUEST) &&
              ((frame.id >> CAN_ID_OFF_SERVICE_ID) & CAN_ID_SERVICE_ID_MAX) == tracking->service_id &&
              ((frame.id >> CAN_ID_OFF_DST_NODE) & CAN_ID_NODE_ID_MAX) == tracking->destination;
        const bool final_tracked_frame = tracking->callback != NULL && tracked_address &&
            ti->next_in_transfer == NULL && ti->tx_deadline_usec == tracking->deadline;
        const esp_err_t err = final_tracked_frame
            ? can_send_with_callback(&frame, on_tracked_tx_done, ci, tracking->token)
            : can_send(&frame);
        if (err != ESP_OK)
        {
            break;  /* 发送槽位/队列暂时用满，等待下次发送唤醒。 */
        }
        canardTxFree(&ci->tx_queue, &ci->canard,
                     canardTxPop(&ci->tx_queue, ti));
    }
}

static void flush_all_tx(bool tx_completed)
{
    for (uint8_t i = 0; i < SOA_CAN_MAX_INSTANCES; i++)
    {
        xSemaphoreTakeRecursive(soa_can_lock, portMAX_DELAY);
        Soa_CanInstance* ci = &can_inst[i];
        if (ci->active)
        {
            if (tx_completed || (ci->tracking.callback != NULL &&
                                 get_system_tick_usec() >= ci->tracking.deadline))
                dispatch_tx_completion(ci);
            inst_tx_flush(ci);
        }
        xSemaphoreGiveRecursive(soa_can_lock);
    }
}

/* ---- CAN RX entry: called by can_bus.c RX task (single consumer, task context) ---- */
static void soa_can_on_frame(const can_frame_t* frame)
{
    if (frame == NULL || !frame->extended)
    {
        return;     /* SOA/Cyphal 只用 29 位扩展帧, 标准帧一律忽略 */
    }
    ring_push(frame->id, frame->dlc, frame->data);
    if (soa_can_task_handle)
    {
        xTaskNotify(soa_can_task_handle, RX_NOTIFICATION, eSetBits);
    }
}

/* ---- Single shared CAN task ---- */
static void soa_can_task_function(void* p)
{
    (void)p;

    xTimerStart(soa_can_timer_handle, 100);

    for (;;)
    {
        uint32_t events = 0;
        xTaskNotifyWait(0, 0xFFFFFFFF, &events, portMAX_DELAY);

        if (events & (TX_QUEUED_EVENT | TX_CONFIRM_EVENT | TX_RETRY_EVENT))
        {
            flush_all_tx((events & TX_CONFIRM_EVENT) != 0);
        }

        if (events & RX_NOTIFICATION)
        {
            uint8_t tail = __atomic_load_n(&can_rx_ring.tail, __ATOMIC_RELAXED);
            while (tail != __atomic_load_n(&can_rx_ring.head, __ATOMIC_ACQUIRE))
            {
                xSemaphoreTakeRecursive(soa_can_lock, portMAX_DELAY);
                process_rx_frame(&can_rx_ring.frames[tail]);
                xSemaphoreGiveRecursive(soa_can_lock);
                tail = ring_next(tail);
                __atomic_store_n(&can_rx_ring.tail, tail, __ATOMIC_RELEASE);
            }
            flush_all_tx(false);
        }
    }
}

static void soa_can_cyclic_timer_cb(TimerHandle_t xTimer)
{
    (void)xTimer;
    if (soa_can_task_handle)
    {
        xTaskNotify(soa_can_task_handle, TX_RETRY_EVENT, eSetBits);
    }
}

/* ======== Public API ======== */

void soa_can_init(void)
{
    soa_can_lock = xSemaphoreCreateRecursiveMutexStatic(&soa_can_lock_buffer);
    struct CanardMemoryResource memory = {
        .user_reference = NULL,
        .allocate       = memory_allocate,
        .deallocate     = memory_deallocate,
    };

    can_rx_ring.head = 0;
    can_rx_ring.tail = 0;

    for (uint8_t i = 0; i < SOA_CAN_MAX_INSTANCES; i++)
    {
        Soa_CanInstance* ci = &can_inst[i];
        ci->active          = 0;
        ci->rx_port_count   = 0;
        ci->service_count   = 0;
        ci->msg_transfer_id = 0;
        ci->req_transfer_id = 0;
        ci->rsp_transfer_id = 0;
        ci->tracking        = (SoaTxTracking){0};
        ci->completion      = (SoaTxCompletion){0};

        ci->canard   = canardInit(memory);
        ci->canard.node_id = CANARD_NODE_ID_UNSET;
        ci->tx_queue = canardTxInit(100, CANARD_MTU_CAN_CLASSIC, memory);

    }

    soa_can_timer_handle = xTimerCreateStatic("soa_can_t", pdMS_TO_TICKS(10), pdTRUE, NULL,
                                              soa_can_cyclic_timer_cb,
                                              &soa_can_timer_buf);

    soa_can_task_handle = xTaskCreateStatic(soa_can_task_function, "soa_can",
                                            CAN_TASK_STACK_SIZE, NULL, 8,
                                            soa_can_task_stack,
                                            &soa_can_task_tcb);

    /* Route CAN frames from can_bus.c's RX task into the SOA CAN transport. */
    can_set_extra_rx_handler(soa_can_on_frame);
}

int8_t soa_can_create(uint8_t node_id)
{
    if (soa_can_lock == NULL || node_id > SOA_NODE_ID_MAX) return SOA_NOT_OK;
    xSemaphoreTakeRecursive(soa_can_lock, portMAX_DELAY);
    if (find_instance_by_node_id(node_id) != NULL)
    {
        xSemaphoreGiveRecursive(soa_can_lock);
        return SOA_NOT_OK;
    }
    for (uint8_t i = 0; i < SOA_CAN_MAX_INSTANCES; i++)
    {
        if (!can_inst[i].active)
        {
            can_inst[i].canard.node_id = node_id;
            can_inst[i].active = 1;
            xSemaphoreGiveRecursive(soa_can_lock);
            return SOA_OK;
        }
    }
    xSemaphoreGiveRecursive(soa_can_lock);
    return SOA_NOT_OK;
}

int8_t soa_can_remove(uint8_t node_id)
{
    if (soa_can_lock == NULL) return SOA_NOT_OK;
    xSemaphoreTakeRecursive(soa_can_lock, portMAX_DELAY);
    Soa_CanInstance* ci = find_instance_by_node_id(node_id);
    if (ci == NULL)
    {
        xSemaphoreGiveRecursive(soa_can_lock);
        return SOA_NOT_OK;
    }

    portENTER_CRITICAL(&soa_can_completion_lock);
    ci->completion = (SoaTxCompletion){0};
    portEXIT_CRITICAL(&soa_can_completion_lock);
    ci->tracking = (SoaTxTracking){0};

    for (size_t i = 0; i < ci->rx_port_count; ++i)
    {
        const SoaCanRxPort* port = &ci->rx_ports[i];
        canardRxUnsubscribe(&ci->canard, port->kind, port->subscription.port_id);
    }
    struct CanardTxQueueItem* item;
    while ((item = canardTxPeek(&ci->tx_queue)) != NULL)
        canardTxFree(&ci->tx_queue, &ci->canard, canardTxPop(&ci->tx_queue, item));
    ci->rx_port_count = 0;
    ci->service_count = 0;
    ci->canard.node_id = CANARD_NODE_ID_UNSET;
    ci->msg_transfer_id = ci->req_transfer_id = ci->rsp_transfer_id = 0;
    ci->msg_expire = ci->req_expire = ci->rsp_expire = 0;
    ci->active = 0;
    xSemaphoreGiveRecursive(soa_can_lock);
    return SOA_OK;
}

static SoaTxStream* find_tx_stream(uint8_t source, uint8_t destination, uint16_t port_id);

static int8_t notify_if_tx_queued(int32_t frames)
{
    if (frames <= 0) return SOA_NOT_OK;
    if (soa_can_task_handle != NULL)
        xTaskNotify(soa_can_task_handle, TX_QUEUED_EVENT, eSetBits);
    return SOA_OK;
}

static int8_t publish(uint8_t src_node, uint16_t object_id, const uint8_t* data, size_t length,
                      uint64_t deadline, soa_can_sent_callback callback, uint32_t token)
{
    if (soa_can_lock == NULL) return SOA_NOT_OK;
    xSemaphoreTakeRecursive(soa_can_lock, portMAX_DELAY);
    Soa_CanInstance* ci = find_instance_by_node_id(src_node);
    if (ci == NULL || (callback != NULL && ci->tracking.callback != NULL))
    {
        xSemaphoreGiveRecursive(soa_can_lock);
        return SOA_NOT_OK;
    }

    SoaTxStream* stream = callback != NULL ? find_tx_stream(src_node, SOA_NODE_ANY, object_id) : NULL;
    const struct CanardTransferMetadata meta = {
        .priority       = CanardPriorityNominal,
        .transfer_kind  = CanardTransferKindMessage,
        .port_id        = object_id,
        .remote_node_id = CANARD_NODE_ID_UNSET,
        .transfer_id    = stream != NULL ? stream->next_id : ci->msg_transfer_id++,
    };
    const struct CanardPayload payload = { .size = length, .data = data };

    int32_t result = canardTxPush(&ci->tx_queue, &ci->canard,
                                  deadline, &meta, payload,
                                  0, &ci->msg_expire);
    if (result > 0 && stream != NULL)
    {
        ++stream->next_id;
        stream->last_used = get_system_tick_usec();
        start_tx_tracking(ci, (SoaTxTracking){
            .callback = callback, .deadline = deadline, .token = token,
            .service_id = object_id, .broadcast = true,
        });
    }
    xSemaphoreGiveRecursive(soa_can_lock);
    return notify_if_tx_queued(result);
}

int8_t soa_can_publish(uint8_t src_node, uint16_t object_id, uint8_t* serialed_data,
                       size_t data_len, uint64_t tx_deadline_usec)
{
    return publish(src_node, object_id, serialed_data, data_len, tx_deadline_usec, NULL, 0);
}

int8_t soa_can_publish_tracked(uint8_t src_node, uint16_t object_id, const uint8_t* data,
                               size_t length, uint64_t tx_deadline_usec,
                               soa_can_sent_callback callback, uint32_t token)
{
    if (callback == NULL || token == 0 || tx_deadline_usec == 0) return SOA_NOT_OK;
    return publish(src_node, object_id, data, length, tx_deadline_usec, callback, token);
}

static int8_t register_subscription(Soa_CanInstance* ci, can_message_service_t service, uint16_t max_size)
{
    const can_message_service_t* existing = find_subscription(ci, service.src_node, service.port_id, service.type);
    const bool duplicate = existing != NULL && existing->src_node == service.src_node;
    if (duplicate && (existing->callback != service.callback ||
                      existing->callback_with_source != service.callback_with_source ||
                      existing->callback_with_info != service.callback_with_info))
        return SOA_NOT_OK;
    if (!duplicate && ci->service_count >= MAX_MSG_SERVICES_PER_INST)
        return SOA_NOT_OK;

    const enum CanardTransferKind kind = (enum CanardTransferKind)service.type;
    struct CanardRxSubscription* subscription = NULL;
    const int8_t found = canardRxGetSubscription(&ci->canard, kind, service.port_id, &subscription);
    if (found < 0) return SOA_NOT_OK;
    if (found > 0)
    {
        /* Sources on the same local port share the reassembly extent. */
        if (subscription->extent != max_size) return SOA_NOT_OK;
    }
    else
    {
        if (ci->rx_port_count >= MAX_SUBSCRIPTIONS_PER_INST) return SOA_NOT_OK;
        /* A diagnostic exchange may deliver separate responses under the same transfer-ID. */
        const uint64_t tid_timeout_us = service.type == SoaResponse &&
            ci->canard.node_id >= SOA_DIAGNOSTIC_NODE_ID_MIN ? 0 : SOA_CAN_TID_TIMEOUT_USEC_;
        SoaCanRxPort* port = &ci->rx_ports[ci->rx_port_count];
        if (canardRxSubscribe(&ci->canard, kind, service.port_id, max_size, tid_timeout_us,
                              &port->subscription) < 0)
            return SOA_NOT_OK;
        port->kind = kind;
        ++ci->rx_port_count;
    }
    if (!duplicate) ci->services[ci->service_count++] = service;
    return SOA_OK;
}

static int8_t subscribe(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                        uint16_t expect_id, uint16_t max_size, message_service_callback callback,
                        soa_can_receive_callback callback_with_source, soa_receive_callback callback_with_info)
{
    if (soa_can_lock == NULL || (callback == NULL && callback_with_source == NULL && callback_with_info == NULL))
        return SOA_NOT_OK;
    const can_message_service_t service = {
        .src_node = from_node,
        .port_id = expect_id,
        .type = type,
        .callback = callback,
        .callback_with_source = callback_with_source,
        .callback_with_info = callback_with_info,
    };
    xSemaphoreTakeRecursive(soa_can_lock, portMAX_DELAY);
    Soa_CanInstance* ci = find_instance_by_node_id(own_node);
    const int8_t result = ci != NULL ? register_subscription(ci, service, max_size) : SOA_NOT_OK;
    xSemaphoreGiveRecursive(soa_can_lock);
    return result;
}

int8_t soa_can_subscribe(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                         uint16_t expect_id, uint16_t max_size, message_service_callback callback)
{
    return subscribe(own_node, from_node, type, expect_id, max_size, callback, NULL, NULL);
}

int8_t soa_can_subscribe_with_source(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                                     uint16_t expect_id, uint16_t max_size, soa_can_receive_callback callback)
{
    return subscribe(own_node, from_node, type, expect_id, max_size, NULL, callback, NULL);
}

int8_t soa_can_subscribe_with_info(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                                   uint16_t port_id, uint16_t max_size, soa_receive_callback callback)
{
    return subscribe(own_node, from_node, type, port_id, max_size, NULL, NULL, callback);
}

int8_t soa_can_subscribe_broadcast_with_info(uint8_t own_node, uint16_t object_id, uint16_t max_size,
                                             soa_receive_callback callback)
{
    return soa_can_subscribe_with_info(own_node, SOA_NODE_ANY, SoaBroadcast, object_id, max_size, callback);
}

int8_t soa_can_subscribe_broadcast(uint8_t own_node, uint16_t object_id, uint16_t max_size,
                                   message_service_callback callback)
{
    return soa_can_subscribe(own_node, SOA_NODE_ANY, SoaBroadcast, object_id, max_size, callback);
}

int8_t soa_can_subscribe_broadcast_with_source(uint8_t own_node, uint16_t object_id, uint16_t max_size,
                                               soa_can_receive_callback callback)
{
    return soa_can_subscribe_with_source(own_node, SOA_NODE_ANY, SoaBroadcast, object_id, max_size, callback);
}

/* Transport counters are keyed by stream and survive local rebinding. */
static SoaTxStream* find_tx_stream(uint8_t source, uint8_t destination, uint16_t port_id)
{
    SoaTxStream* oldest = &tx_streams[0];
    for (size_t i = 0; i < TX_STREAM_CACHE_SIZE; ++i)
    {
        SoaTxStream* stream = &tx_streams[i];
        if (stream->last_used && stream->source == source && stream->destination == destination &&
            stream->service_id == port_id)
            return stream;
        if (stream->last_used < oldest->last_used) oldest = stream;
    }
    *oldest = (SoaTxStream){.source = source, .destination = destination, .service_id = port_id};
    return oldest;
}

static int8_t request_send(uint8_t src_node, uint8_t des_node, uint16_t service_id,
                           const uint8_t* data, size_t length, uint64_t deadline,
                           soa_can_sent_callback callback, uint32_t token)
{
    if (soa_can_lock == NULL) return SOA_NOT_OK;
    xSemaphoreTakeRecursive(soa_can_lock, portMAX_DELAY);
    Soa_CanInstance* ci = find_instance_by_node_id(src_node);
    if (ci == NULL || (callback != NULL && ci->tracking.callback != NULL))
    {
        xSemaphoreGiveRecursive(soa_can_lock);
        return SOA_NOT_OK;
    }

    SoaTxStream* stream = callback != NULL ? find_tx_stream(src_node, des_node, service_id) : NULL;
    const struct CanardTransferMetadata meta = {
        .priority       = CanardPriorityNominal,
        .transfer_kind  = CanardTransferKindRequest,
        .port_id        = service_id,
        .remote_node_id = des_node,
        .transfer_id    = stream != NULL ? stream->next_id : ci->req_transfer_id++,
    };
    const struct CanardPayload payload = {.size = length, .data = data};
    const int32_t result = canardTxPush(&ci->tx_queue, &ci->canard, deadline, &meta, payload,
                                       0, &ci->req_expire);
    if (result > 0 && stream != NULL)
    {
        ++stream->next_id;
        stream->last_used = get_system_tick_usec();
        start_tx_tracking(ci, (SoaTxTracking){
            .callback = callback, .deadline = deadline, .token = token,
            .service_id = service_id, .destination = des_node,
        });
    }
    xSemaphoreGiveRecursive(soa_can_lock);
    return notify_if_tx_queued(result);
}

int8_t soa_can_request_send(uint8_t src_node, uint8_t des_node, uint16_t service_id,
                             uint8_t* serialed_data, size_t data_len, uint64_t tx_deadline_usec)
{
    return request_send(src_node, des_node, service_id, serialed_data, data_len, tx_deadline_usec, NULL, 0);
}

int8_t soa_can_request_send_tracked(uint8_t src_node, uint8_t des_node, uint16_t service_id,
                                   const uint8_t* data, size_t length, uint64_t tx_deadline_usec,
                                   soa_can_sent_callback callback, uint32_t token)
{
    if (callback == NULL || token == 0 || tx_deadline_usec == 0) return SOA_NOT_OK;
    return request_send(src_node, des_node, service_id, data, length, tx_deadline_usec, callback, token);
}

int8_t soa_can_response_send(uint8_t src_node, uint8_t des_node,
                             uint16_t service_id, uint8_t* serialed_data,
                             size_t data_len, uint64_t tx_deadline_usec)
{
    if (soa_can_lock == NULL) return SOA_NOT_OK;
    xSemaphoreTakeRecursive(soa_can_lock, portMAX_DELAY);
    Soa_CanInstance* ci = find_instance_by_node_id(src_node);
    if (ci == NULL)
    {
        xSemaphoreGiveRecursive(soa_can_lock);
        return SOA_NOT_OK;
    }

    const struct CanardTransferMetadata meta = {
        .priority       = CanardPriorityNominal,
        .transfer_kind  = CanardTransferKindResponse,
        .port_id        = service_id,
        .remote_node_id = des_node,
        .transfer_id    = ci->rsp_transfer_id,
    };
    const struct CanardPayload payload = { .size = data_len, .data = serialed_data };
    ++ci->rsp_transfer_id;

    int32_t result = canardTxPush(&ci->tx_queue, &ci->canard,
                                  tx_deadline_usec, &meta, payload,
                                  0, &ci->rsp_expire);
    xSemaphoreGiveRecursive(soa_can_lock);
    return notify_if_tx_queued(result);
}

uint8_t soa_can_get_instance_count(void)
{
    if (soa_can_lock == NULL) return 0;
    xSemaphoreTakeRecursive(soa_can_lock, portMAX_DELAY);
    uint8_t cnt = 0;
    for (uint8_t i = 0; i < SOA_CAN_MAX_INSTANCES; i++)
    {
        if (can_inst[i].active) cnt++;
    }
    xSemaphoreGiveRecursive(soa_can_lock);
    return cnt;
}
