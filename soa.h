#ifndef _SOA_H_
#define _SOA_H_

#include "soa_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize SOA during startup, before configuring transports and routes.
 */
void soa_init(void);

/**
 * Register a static transport driver in task context. Path and node type must be unique.
 * The descriptor must remain immutable for the lifetime of SOA. Operations may be NULL.
 * Registration makes the driver available after its optional init returns.
 * Registering the same ready driver again returns SOA_OK without reinitializing it.
 */
int8_t soa_register_driver(const Soa_TransportDriver* driver);

void soa_create_node(uint8_t node_id, Soa_NodeType node_type);
/**
 * @brief Configure a route path between two nodes.
 * @param node_id1  First node.
 * @param node_id2  Second node.
 * @param path      Transport type (SOA_PATH_CAN / SOA_PATH_IPC / SOA_PATH_UART /
 *                  SOA_PATH_ESPNOW).
 */
void soa_create_route_path(uint8_t node_id1, uint8_t node_id2,
                           Soa_PathType path);

#if 1
/**
 * @brief Publish a broadcast message from source_node.
 */
int8_t soa_publish(uint8_t source_node, uint16_t object_id,
                   uint8_t* serialed_data, size_t data_len);
#endif

/** Subscribe on the node-pair route, or on the registered transports for SOA_NODE_ANY. */
int8_t soa_subscribe(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                     uint16_t port_id, uint16_t max_size, soa_receive_callback callback);

/** Remove the exact subscription including its callback. SOA_NODE_ANY matches only
 * wildcard registrations. Call from the owner task, outside receive callbacks.
 * Returns SOA_OK when at least one transport removed the registration. */
int8_t soa_unsubscribe(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                       uint16_t port_id, soa_receive_callback callback);

/** Subscribe to a broadcast object, regardless of publisher. */
int8_t soa_subscribe_broadcast(uint8_t own_node, uint16_t object_id, uint16_t max_size,
                               soa_receive_callback callback);

/** Subscribe to unicast replies for a service addressed to own_node, from any peer. */
int8_t soa_subscribe_response_from_any(uint8_t own_node, uint16_t service_id, uint16_t max_size,
                                       soa_receive_callback callback);
/**
 * @brief Send a service request from src_node to des_node.
 */
int8_t soa_request_send(uint8_t src_node, uint8_t des_node,
                        uint16_t service_id, uint8_t* serialed_data,
                        size_t data_len);

/**
 * @brief Send a service response from src_node to des_node.
 */
int8_t soa_response_send(uint8_t src_node, uint8_t des_node,
                         uint16_t service_id, uint8_t* serialed_data,
                         size_t data_len);

#ifdef __cplusplus
}
#endif

#endif /* _SOA_H_ */
