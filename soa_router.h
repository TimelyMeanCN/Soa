#ifndef _SOA_ROUTER_H_
#define _SOA_ROUTER_H_

#include <stdint.h>
#include <stddef.h>
#include "soa_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SOA_MAX_ROUTES  16
#define SOA_MAX_NODES   8

/** Reset the node-pair route table during startup. */
void soa_router_init(void);

int8_t soa_router_register_driver(const Soa_TransportDriver* driver);

int8_t soa_router_create_node(uint8_t node_id, Soa_NodeType node_type);

/** Publish through each registered driver with a publish operation. */
int8_t soa_router_publish(uint8_t source_node, uint16_t object_id,
                          uint8_t* serialed_data, size_t data_len);

/** Subscribe on a node-pair route, or across transports for SOA_NODE_ANY. */
int8_t soa_router_subscribe(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                            uint16_t port_id, uint16_t max_size, soa_receive_callback callback);
int8_t soa_router_unsubscribe(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                              uint16_t port_id, soa_receive_callback callback);
/**
 * @brief Send a request via the transport determined by (src, des) route.
 */
int8_t soa_router_request_send(uint8_t src_node, uint8_t des_node,
                               uint16_t service_id, uint8_t* serialed_data,
                               size_t data_len);

/**
 * @brief Send a response via the transport determined by (src, des) route.
 */
int8_t soa_router_response_send(uint8_t src_node, uint8_t des_node,
                                uint16_t service_id, uint8_t* serialed_data,
                                size_t data_len);

/**
 * @brief Add or update a route between two nodes.
 * @param node_id1  First node.
 * @param node_id2  Second node.
 * @param path      Transport path to use for this pair.
 * @return 0 on success, -1 if table is full.
 */
int8_t soa_router_add_route(uint8_t node_id1, uint8_t node_id2,
                            Soa_PathType path);

#ifdef __cplusplus
}
#endif

#endif /* _SOA_ROUTER_H_ */
