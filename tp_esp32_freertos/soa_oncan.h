#ifndef _SOA_ONCAN_H_
#define _SOA_ONCAN_H_

#include "soa_types.h"

#ifdef __cplusplus
extern "C" {
#endif

extern const Soa_TransportDriver soa_can_driver;
int8_t soa_can_unsubscribe(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                           uint16_t port_id, soa_receive_callback callback);

/* Maximum number of local SOA nodes sharing the CAN bus. */
#ifndef SOA_CAN_MAX_INSTANCES
#define SOA_CAN_MAX_INSTANCES   2U  /* Central and UDS share the MIO CAN bus. */
#endif

/**
 * @brief Initialize ALL CAN transport instances.
 *        Must be called once at startup before any other soa_can_* API.
 */
void soa_can_init(void);

/**
 * @brief Create a local SOA node on CAN.
 * @param node_id  The SOA node ID to assign.
 * @return SOA_OK on success.
 */
int8_t soa_can_create(uint8_t node_id);

/** Release the local node, its subscriptions, and its queued transfers. */
int8_t soa_can_remove(uint8_t node_id);

#if 1
/**
 * @brief Publish a broadcast message on CAN.
 */
int8_t soa_can_publish(uint8_t src_node, uint16_t object_id,
                       uint8_t* serialed_data, size_t data_len,
                       uint64_t tx_deadline_usec);
#endif
/**
 * @brief Subscribe to a message/service on CAN. Sources on the same local port share max_size.
 *        An identical registration is idempotent. An explicit sender takes precedence over a wildcard.
 */
int8_t soa_can_subscribe(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                            uint16_t expect_id, uint16_t max_size, message_service_callback callback);

int8_t soa_can_subscribe_broadcast(uint8_t own_node, uint16_t object_id, uint16_t max_size,
                                   message_service_callback callback);

int8_t soa_can_subscribe_with_info(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                                   uint16_t port_id, uint16_t max_size, soa_receive_callback callback);
int8_t soa_can_subscribe_broadcast_with_info(uint8_t own_node, uint16_t object_id, uint16_t max_size,
                                             soa_receive_callback callback);

/** Receive the source node and timestamp of a reassembled transfer. */
typedef void (*soa_can_receive_callback)(uint8_t source, const uint8_t* data, size_t length,
                                        uint64_t received_at);
int8_t soa_can_subscribe_with_source(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                                     uint16_t expect_id, uint16_t max_size, soa_can_receive_callback callback);
int8_t soa_can_subscribe_broadcast_with_source(uint8_t own_node, uint16_t object_id, uint16_t max_size,
                                               soa_can_receive_callback callback);

/**
 * @brief Send a service request on CAN.
 */
int8_t soa_can_request_send(uint8_t src_node, uint8_t des_node,
                            uint16_t service_id, uint8_t* serialed_data,
                            size_t data_len, uint64_t tx_deadline_usec);

/** Runs in the SOA task after TX completion of the final frame, or with -1 on failure. */
typedef void (*soa_can_sent_callback)(uint32_t token, int64_t sent_at);
/** MIO's legacy TWAI driver has no per-frame TX completion callback. Returns SOA_NOT_OK. */
int8_t soa_can_publish_tracked(uint8_t src_node, uint16_t object_id, const uint8_t* data,
                               size_t length, uint64_t tx_deadline_usec,
                               soa_can_sent_callback callback, uint32_t token);
/** MIO's legacy TWAI driver has no per-frame TX completion callback. Returns SOA_NOT_OK. */
int8_t soa_can_request_send_tracked(uint8_t src_node, uint8_t des_node, uint16_t service_id,
                                   const uint8_t* data, size_t length, uint64_t tx_deadline_usec,
                                   soa_can_sent_callback callback, uint32_t token);

/**
 * @brief Send a service response on CAN.
 */
int8_t soa_can_response_send(uint8_t src_node, uint8_t des_node,
                             uint16_t service_id, uint8_t* serialed_data,
                             size_t data_len, uint64_t tx_deadline_usec);

/**
 * @brief Get the number of active CAN instances.
 */
uint8_t soa_can_get_instance_count(void);

#ifdef __cplusplus
}
#endif

#endif /* _SOA_ONCAN_H_ */
