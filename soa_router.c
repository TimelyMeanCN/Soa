#include "soa_router.h"

#include <stdbool.h>

#include <freertos/FreeRTOS.h>

#define SOA_MAX_DRIVERS 8U
#define SOA_DEFAULT_TX_DEADLINE_USEC 0U

typedef struct {
    const Soa_TransportDriver* driver;
    bool ready;
} Soa_DriverSlot;

typedef struct {
    uint8_t node_id1;
    uint8_t node_id2;
    Soa_PathType path;
} Soa_RouteEntry;

static Soa_DriverSlot drivers[SOA_MAX_DRIVERS];
static size_t driver_count;
static Soa_RouteEntry routes[SOA_MAX_ROUTES];
static size_t route_count;
static portMUX_TYPE router_lock = portMUX_INITIALIZER_UNLOCKED;

void soa_router_init(void)
{
    portENTER_CRITICAL(&router_lock);
    route_count = 0;
    portEXIT_CRITICAL(&router_lock);
}

int8_t soa_router_register_driver(const Soa_TransportDriver* driver)
{
    if (driver == NULL || (unsigned)driver->path >= SOA_PATH_UNKNOWN ||
        (unsigned)driver->node_type >= SOA_NODE_UNKNOWN)
    {
        return SOA_NOT_OK;
    }

    portENTER_CRITICAL(&router_lock);
    for (size_t i = 0; i < driver_count; ++i)
    {
        const Soa_DriverSlot* slot = &drivers[i];
        if (slot->driver->path == driver->path || slot->driver->node_type == driver->node_type)
        {
            const bool registered = slot->driver == driver && slot->ready;
            portEXIT_CRITICAL(&router_lock);
            return registered ? SOA_OK : SOA_NOT_OK;
        }
    }
    if (driver_count == SOA_MAX_DRIVERS)
    {
        portEXIT_CRITICAL(&router_lock);
        return SOA_NOT_OK;
    }

    Soa_DriverSlot* slot = &drivers[driver_count++];
    slot->driver = driver;
    portEXIT_CRITICAL(&router_lock);

    if (driver->init != NULL)
    {
        driver->init();
    }

    portENTER_CRITICAL(&router_lock);
    slot->ready = true;
    portEXIT_CRITICAL(&router_lock);
    return SOA_OK;
}

int8_t soa_router_create_node(uint8_t node_id, Soa_NodeType node_type)
{
    const Soa_TransportDriver* driver = NULL;
    portENTER_CRITICAL(&router_lock);
    for (size_t i = 0; i < driver_count; ++i)
    {
        if (drivers[i].ready && drivers[i].driver->node_type == node_type)
        {
            driver = drivers[i].driver;
            break;
        }
    }
    portEXIT_CRITICAL(&router_lock);

    if (driver == NULL || driver->create_node == NULL)
    {
        return SOA_NOT_OK;
    }
    return driver->create_node(node_id);
}

/* Caller holds router_lock. */
static Soa_RouteEntry* find_route(uint8_t node_id1, uint8_t node_id2)
{
    for (size_t i = 0; i < route_count; ++i)
    {
        Soa_RouteEntry* route = &routes[i];
        if ((route->node_id1 == node_id1 && route->node_id2 == node_id2) ||
            (route->node_id1 == node_id2 && route->node_id2 == node_id1))
        {
            return route;
        }
    }
    return NULL;
}

int8_t soa_router_add_route(uint8_t node_id1, uint8_t node_id2, Soa_PathType path)
{
    portENTER_CRITICAL(&router_lock);
    Soa_RouteEntry* route = find_route(node_id1, node_id2);
    if (route == NULL)
    {
        if (route_count == SOA_MAX_ROUTES)
        {
            portEXIT_CRITICAL(&router_lock);
            return -1;
        }
        route = &routes[route_count++];
    }
    *route = (Soa_RouteEntry){.node_id1 = node_id1, .node_id2 = node_id2, .path = path};
    portEXIT_CRITICAL(&router_lock);
    return SOA_OK;
}

static const Soa_TransportDriver* find_route_driver(uint8_t src_node, uint8_t des_node)
{
    const Soa_TransportDriver* driver = NULL;
    portENTER_CRITICAL(&router_lock);
    const Soa_RouteEntry* route = find_route(src_node, des_node);
    if (route != NULL)
    {
        for (size_t i = 0; i < driver_count; ++i)
        {
            if (drivers[i].ready && drivers[i].driver->path == route->path)
            {
                driver = drivers[i].driver;
                break;
            }
        }
    }
    portEXIT_CRITICAL(&router_lock);
    return driver;
}

/* Copy ready drivers so no transport operation runs with router_lock held. */
static size_t snapshot_drivers(const Soa_TransportDriver* ready[SOA_MAX_DRIVERS])
{
    size_t count = 0;
    portENTER_CRITICAL(&router_lock);
    for (size_t i = 0; i < driver_count; ++i)
    {
        if (drivers[i].ready)
        {
            ready[count++] = drivers[i].driver;
        }
    }
    portEXIT_CRITICAL(&router_lock);
    return count;
}

int8_t soa_router_publish(uint8_t source_node, uint16_t object_id, uint8_t* data, size_t length)
{
    const Soa_TransportDriver* ready[SOA_MAX_DRIVERS];
    const size_t count = snapshot_drivers(ready);
    int8_t result = SOA_NOT_OK;
    for (size_t i = 0; i < count; ++i)
    {
        const Soa_TransportDriver* driver = ready[i];
        if (driver->publish != NULL &&
            driver->publish(source_node, object_id, data, length, SOA_DEFAULT_TX_DEADLINE_USEC) == SOA_OK)
        {
            result = SOA_OK;
        }
    }
    return result;
}

int8_t soa_router_subscribe(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                            uint16_t port_id, uint16_t max_size, soa_receive_callback callback)
{
    if (from_node != SOA_NODE_ANY)
    {
        const Soa_TransportDriver* driver = find_route_driver(own_node, from_node);
        if (driver == NULL || driver->subscribe == NULL)
        {
            return SOA_NOT_OK;
        }
        return driver->subscribe(own_node, from_node, type, port_id, max_size, callback);
    }

    const Soa_TransportDriver* ready[SOA_MAX_DRIVERS];
    const size_t count = snapshot_drivers(ready);
    int8_t result = SOA_NOT_OK;
    for (size_t i = 0; i < count; ++i)
    {
        const Soa_TransportDriver* driver = ready[i];
        if (driver->subscribe != NULL &&
            driver->subscribe(own_node, from_node, type, port_id, max_size, callback) == SOA_OK)
        {
            result = SOA_OK;
        }
    }
    return result;
}

int8_t soa_router_unsubscribe(uint8_t own_node, uint8_t from_node, Soa_MessageType type,
                              uint16_t port_id, soa_receive_callback callback)
{
    if (!callback) return SOA_NOT_OK;
    const Soa_TransportDriver* ready[SOA_MAX_DRIVERS];
    size_t count = 1;
    if (from_node == SOA_NODE_ANY) count = snapshot_drivers(ready);
    else ready[0] = find_route_driver(own_node, from_node);

    int8_t result = SOA_NOT_OK;
    for (size_t i = 0; i < count; ++i)
    {
        const Soa_TransportDriver* driver = ready[i];
        if (driver && driver->unsubscribe &&
            driver->unsubscribe(own_node, from_node, type, port_id, callback) == SOA_OK)
            result = SOA_OK;
    }
    return result;
}

int8_t soa_router_request_send(uint8_t src_node, uint8_t des_node, uint16_t service_id,
                               uint8_t* data, size_t length)
{
    const Soa_TransportDriver* driver = find_route_driver(src_node, des_node);
    if (driver == NULL || driver->request_send == NULL)
    {
        return SOA_NOT_OK;
    }
    return driver->request_send(src_node, des_node, service_id, data, length, SOA_DEFAULT_TX_DEADLINE_USEC);
}

int8_t soa_router_response_send(uint8_t src_node, uint8_t des_node, uint16_t service_id,
                                uint8_t* data, size_t length)
{
    const Soa_TransportDriver* driver = find_route_driver(src_node, des_node);
    if (driver == NULL || driver->response_send == NULL)
    {
        return SOA_NOT_OK;
    }
    return driver->response_send(src_node, des_node, service_id, data, length, SOA_DEFAULT_TX_DEADLINE_USEC);
}
