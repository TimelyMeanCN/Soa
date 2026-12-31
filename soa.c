#include "soa.h"
#include "soa_router.h"

void soa_init(void)
{
    soa_router_init();
}

int8_t soa_register_driver(const Soa_TransportDriver* driver)
{
    return soa_router_register_driver(driver);
}

void soa_create_node(uint8_t node_id, Soa_NodeType node_type)
{
    soa_router_create_node(node_id, node_type);
}

void soa_create_route_path(uint8_t node_id1, uint8_t node_id2,
                           Soa_PathType path)
{
    soa_router_add_route(node_id1, node_id2, path);
}
#if 1
int8_t soa_publish(uint8_t source_node, uint16_t object_id,
                   uint8_t* serialed_data, size_t data_len)
{
    return soa_router_publish(source_node, object_id,
                              serialed_data, data_len);
}
#endif

int8_t soa_subscribe(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                     uint16_t port_id, uint16_t max_size, soa_receive_callback callback)
{
    return soa_router_subscribe(own_node, from_node, type, port_id, max_size, callback);
}

int8_t soa_unsubscribe(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                       uint16_t port_id, soa_receive_callback callback)
{
    return soa_router_unsubscribe(own_node, from_node, type, port_id, callback);
}

int8_t soa_subscribe_broadcast(uint8_t own_node, uint16_t object_id, uint16_t max_size,
                               soa_receive_callback callback)
{
    return soa_subscribe(own_node, SOA_NODE_ANY, SoaBroadcast, object_id, max_size, callback);
}

int8_t soa_subscribe_response_from_any(uint8_t own_node, uint16_t service_id, uint16_t max_size,
                                       soa_receive_callback callback)
{
    return soa_subscribe(own_node, SOA_NODE_ANY, SoaResponse, service_id, max_size, callback);
}

int8_t soa_request_send(uint8_t src_node, uint8_t des_node,
                        uint16_t service_id, uint8_t* serialed_data,
                        size_t data_len)
{
    return soa_router_request_send(src_node, des_node,
                                   service_id, serialed_data, data_len);
}

int8_t soa_response_send(uint8_t src_node, uint8_t des_node,
                         uint16_t service_id, uint8_t* serialed_data,
                         size_t data_len)
{
    return soa_router_response_send(src_node, des_node,
                                    service_id, serialed_data, data_len);
}
