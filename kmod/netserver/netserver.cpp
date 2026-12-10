#include "log_policy.h"
#include "tcp_diagnostics.h"

extern "C" {
#include "../../include/dlinker.h"
#include "../../include/errno.h"
#include "../../include/krlibc.h"
#include "../../include/net/netdev_rx.h"
#include "../../include/net/netdev_state.h"
#include "../../include/net/socket.h"
#include "../../include/net/xnet_provider.h"
#include "../../include/netdev.h"
#include "../../include/task/pcb.h"
#include "../../include/task/poll.h"
#include "../../include/task/scheduler.h"
#include "lwip/api.h"
#include "lwip/def.h"
#include "lwip/dhcp.h"
#include "lwip/dns.h"
#include "lwip/etharp.h"
#include "lwip/ethip6.h"
#include "lwip/ip.h"
#include "lwip/ip4_addr.h"
#include "lwip/ip6_addr.h"
#include "lwip/netbuf.h"
#include "lwip/netif.h"
#include "lwip/netifapi.h"
#include "lwip/pbuf.h"
#include "lwip/priv/nd6_priv.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/prot/dhcp.h"
#include "lwip/sockets.h"
#include "lwip/stats.h"
#include "lwip/tcp.h"
#include "lwip/tcpip.h"
#include "netif/ethernet.h"
}
#include "../../include/proto.hpp"

typedef struct xj380_lwip_socket {
    struct netconn *conn;
    struct pbuf    *rx_buf;
    bool            is_listener;
} xj380_lwip_socket_t;

static struct netif g_netif;
static netdev_t    *g_netdev              = NULL;
static uint32_t     g_link_generation     = 0;
static bool         g_stack_initialized   = false;
static bool         g_stack_ready         = false;
static bool         g_worker_started      = false;
static bool         g_provider_registered = false;
static bool         g_dhcp_started        = false;
static bool         g_dhcp_ready_logged   = false;
static uint8_t      g_ipv4_method         = SOCKET_IPV4_METHOD_NONE;
static constexpr uint32_t kDefaultDnsServer = ((uint32_t)5U << 24) |
                                              ((uint32_t)5U << 16) |
                                              ((uint32_t)5U << 8) |
                                              223U; // 223.5.5.5
static bool         g_dns_manual_override = true;
static uint32_t     g_dns_manual_addr     = kDefaultDnsServer;
static ip_addr_t    g_dns_manual_servers[2];
static uint32_t     g_dns_manual_count    = 1;
static uint32_t     g_manual_ipv4_addr    = 0;
static uint32_t     g_manual_ipv4_netmask = 0;
static uint32_t     g_manual_ipv4_gateway = 0;
static uint8_t      g_last_dhcp_state     = 0xff;

static NetserverLogLimiter g_error_log_limit = {};
#if CONFIG_NETSERVER_DEBUG_TRACE
static NetserverLogLimiter g_trace_log_limit = {}, g_retry_log_limit = {};
#endif
static uint64_t g_nonblocking_retries = 0;

struct TcpWireSample
{
    netserver_diag::Sample tcp;
    uint64_t ms;
    int status;
};

struct TcpWireFlow
{
    uint16_t local, remote;
    uint8_t family;
    TcpWireSample rx, payload, tx;
    uint32_t received, with_data, sent, tx_failed;
};

// All accesses are under the lwIP core lock, already held in both data paths.
// Linear probing avoids losing simultaneous flows when ports hash alike.
static TcpWireFlow g_tcp_wire[32];
static uint64_t g_rx_no_buffer, g_rx_input_error, g_rx_oversize;
static uint64_t g_next_tcp_report_ns;

static TcpWireFlow *tcp_wire_flow(unsigned local, unsigned remote, unsigned family, bool create)
{
    const auto start = (local ^ remote) % 32;
    TcpWireFlow *oldest = nullptr;
    uint64_t oldest_time = ~uint64_t(0);
    for (unsigned i = 0; i < 32; ++i)
    {
        auto &flow = g_tcp_wire[(start + i) % 32];
        if (flow.local == local && flow.remote == remote && flow.family == family) return &flow;
        const auto time = flow.rx.ms > flow.tx.ms ? flow.rx.ms : flow.tx.ms;
        if (time < oldest_time) { oldest = &flow; oldest_time = time; }
    }
    if (!create || !oldest) return nullptr;
    *oldest = {};
    oldest->local = local;
    oldest->remote = remote;
    oldest->family = family;
    return oldest;
}

static void note_tcp_wire(const uint8_t *frame, unsigned length, bool transmit, int status)
{
    netserver_diag::Frame meta {};
    if (!netserver_diag::tcp_frame(frame, length, transmit, meta)) return;
    auto *flow = tcp_wire_flow(meta.local, meta.remote, meta.family, true);
    if (!flow) return;
    const TcpWireSample sample {meta.tcp, bootNanoTime() / 1000000ULL, status};
    if (transmit)
    {
        if ((sample.tcp.flags & 0x12) == 0x02)
        {
            // A retransmitted SYN has the same sequence number.
            if (!flow->sent || flow->tx.tcp.seq != sample.tcp.seq)
                *flow = {meta.local, meta.remote, meta.family, {}, {}, {}, 0, 0, 0, 0};
        }
        flow->tx = sample;
        ++flow->sent;
        if (status != int(length)) ++flow->tx_failed;
    }
    else
    {
        flow->rx = sample;
        ++flow->received;
        if (sample.tcp.bytes)
        {
            flow->payload = sample;
            ++flow->with_data;
        }
    }
}

static bool netserver_log(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    bool accepted = try_vprintk(format, args);
    va_end(args);
    return accepted;
}

static bool netserver_trace_allowed()
{
#if CONFIG_NETSERVER_DEBUG_TRACE
    uint64_t suppressed = 0;
    if (!netserver_log_admit(&g_trace_log_limit, nanoTime(), &suppressed)) return false;
    if (suppressed) netserver_log("netserver: suppressed %llu trace events\n", (unsigned long long)suppressed);
    return true;
#else
    return false;
#endif
}

static bool netserver_error_allowed()
{
    uint64_t suppressed = 0;
    if (!netserver_log_admit(&g_error_log_limit, nanoTime(), &suppressed)) return false;
    if (suppressed) netserver_log("netserver: suppressed %llu repeated diagnostics\n", (unsigned long long)suppressed);
    return true;
}

static void netserver_note_wouldblock()
{
    // A temporary lack of data is normal for the nonblocking HTTP/TLS SDK.
    // Count it without serial traffic; opt-in tracing reports interval totals.
    __atomic_add_fetch(&g_nonblocking_retries, 1ULL, __ATOMIC_RELAXED);
#if CONFIG_NETSERVER_DEBUG_TRACE
    uint64_t suppressed = 0;
    if (netserver_log_admit(&g_retry_log_limit, nanoTime(), &suppressed))
    {
        uint64_t retries = __atomic_exchange_n(&g_nonblocking_retries, 0ULL, __ATOMIC_RELAXED);
        netserver_log("netserver: nonblocking retries=%llu\n", (unsigned long long)retries);
    }
#endif
}

extern "C" int netserver_lwip_diag(const char *format, ...)
{
    if (!format) return 0;
    // The vendored port emits unconditional netconn progress diagnostics.
    // Classify them here, leaving its assertions and protocol source intact.
    bool trace = strncmp(format, "netserver: netconn_", sizeof("netserver: netconn_") - 1) == 0 &&
                 strstr(format, "failed") == nullptr;
    if (!(trace ? netserver_trace_allowed() : netserver_error_allowed())) return 0;
    va_list args;
    va_start(args, format);
    bool accepted = try_vprintk(format, args);
    va_end(args);
    return accepted ? 1 : 0;
}

static int native_dns_start(const char *, uint32_t, void **);
static int native_dns_poll(void *, XNetAddress *);
static void native_dns_release(void *);
static bool native_network_ready(void);
static int  native_endpoint_ip(const XNetEndpoint *, ip_addr_t *, u16_t *);

static void xj380_update_net_state(void);

static int xj380_err_to_errno(err_t err)
{
    if (err == ERR_OK) {
        return 0;
    }
    return -err_to_errno(err);
}

static void xj380_apply_dns_server(uint32_t addr)
{
    ip4_addr_t ip4;
    ip4.addr = addr;

    ip_addr_t dns_addr;
    ip_addr_copy_from_ip4(dns_addr, ip4);
    dns_setserver(0, &dns_addr);
    dns_setserver(1, NULL);
    g_dns_manual_servers[0] = dns_addr;
    g_dns_manual_servers[1] = {};
    g_dns_manual_count      = 1;
}

static int xj380_apply_manual_ipv4_config(uint32_t addr, uint32_t netmask, uint32_t gateway)
{
    if (addr == 0 || netmask == 0 || !ip4_addr_netmask_valid(netmask)) {
        return -EINVAL;
    }

    ip4_addr_t ip;
    ip.addr = addr;
    ip4_addr_t mask;
    mask.addr = netmask;
    ip4_addr_t gw;
    gw.addr = gateway;

    err_t err = netifapi_dhcp_stop(&g_netif);
    if (err != ERR_OK) {
        return xj380_err_to_errno(err);
    }

    err = netifapi_netif_set_addr(&g_netif, &ip, &mask, &gw);
    if (err != ERR_OK) {
        return xj380_err_to_errno(err);
    }

    g_dhcp_started        = false;
    g_dhcp_ready_logged   = false;
    g_stack_ready         = netif_is_up(&g_netif) && netif_is_link_up(&g_netif);
    g_ipv4_method         = SOCKET_IPV4_METHOD_MANUAL;
    g_manual_ipv4_addr    = addr;
    g_manual_ipv4_netmask = netmask;
    g_manual_ipv4_gateway = gateway;
    g_last_dhcp_state     = 0xff;

    printk("netserver: manual ipv4 -> %u.%u.%u.%u mask=%u.%u.%u.%u gw=%u.%u.%u.%u\n",
           ip4_addr1(&ip), ip4_addr2(&ip), ip4_addr3(&ip), ip4_addr4(&ip),
           ip4_addr1(&mask), ip4_addr2(&mask), ip4_addr3(&mask), ip4_addr4(&mask),
           ip4_addr1(&gw), ip4_addr2(&gw), ip4_addr3(&gw), ip4_addr4(&gw));
    return 0;
}

static int xj380_apply_dhcp_ipv4_config(void)
{
    err_t err = netifapi_dhcp_stop(&g_netif);
    if (err != ERR_OK) {
        return xj380_err_to_errno(err);
    }

    err = netifapi_netif_set_addr(&g_netif, NULL, NULL, NULL);
    if (err != ERR_OK) {
        return xj380_err_to_errno(err);
    }

    bool link_up = netif_is_up(&g_netif) && netif_is_link_up(&g_netif);
    if (link_up) {
        err = netifapi_dhcp_start(&g_netif);
        if (err != ERR_OK) return xj380_err_to_errno(err);
    }

    g_dhcp_started        = link_up;
    g_dhcp_ready_logged   = false;
    g_stack_ready         = false;
    g_ipv4_method         = SOCKET_IPV4_METHOD_DHCP;
    g_manual_ipv4_addr    = 0;
    g_manual_ipv4_netmask = 0;
    g_manual_ipv4_gateway = 0;
    g_last_dhcp_state     = 0xff;

    printk("netserver: switched ipv4 method -> auto (dhcp)\n");
    return 0;
}

static uint8_t xj380_current_dhcp_state(void)
{
    struct dhcp *dhcp = netif_dhcp_data(&g_netif);
    return dhcp != NULL ? dhcp->state : DHCP_STATE_OFF;
}

static const char *xj380_dhcp_state_name(uint8_t state)
{
    switch (state) {
    case DHCP_STATE_OFF:
        return "off";
    case DHCP_STATE_REQUESTING:
        return "requesting";
    case DHCP_STATE_INIT:
        return "init";
    case DHCP_STATE_REBOOTING:
        return "rebooting";
    case DHCP_STATE_REBINDING:
        return "rebinding";
    case DHCP_STATE_RENEWING:
        return "renewing";
    case DHCP_STATE_SELECTING:
        return "selecting";
    case DHCP_STATE_INFORMING:
        return "informing";
    case DHCP_STATE_CHECKING:
        return "checking";
    case DHCP_STATE_PERMANENT:
        return "permanent";
    case DHCP_STATE_BOUND:
        return "bound";
    case DHCP_STATE_RELEASING:
        return "releasing";
    case DHCP_STATE_BACKING_OFF:
        return "backing-off";
    default:
        return "unknown";
    }
}

static bool xj380_ipv4_ready(void)
{
    if (!g_stack_initialized || !netif_is_up(&g_netif) || !netif_is_link_up(&g_netif) ||
        !netdev_link_up(static_cast<netdev_t *>(g_netif.state))) {
        return false;
    }

    const ip4_addr_t *ip = netif_ip4_addr(&g_netif);
    return ip != NULL && !ip4_addr_isany_val(*ip);
}

static err_t xj380_linkoutput(struct netif *netif, struct pbuf *p)
{
    netdev_t *dev = (netdev_t *)netif->state;
    if (dev == NULL || p == NULL) {
        return ERR_IF;
    }
    if (!netdev_link_up(dev)) return ERR_IF;

    uint8_t linear[2048];
    const uint16_t length = p->tot_len;
    if (length > sizeof(linear)) {
        return ERR_BUF;
    }

    auto *frame = static_cast<uint8_t *>(p->payload);
    if (p->next != NULL)
    {
        if (pbuf_copy_partial(p, linear, length, 0) != length) return ERR_BUF;
        frame = linear;
    }

    if (length >= 14 && netserver_trace_allowed())
    {
        uint16_t eth_type = ((uint16_t)frame[12] << 8) | frame[13];
        netserver_log("netserver: tx frame len=%u type=0x%04x dst=%02x:%02x:%02x:%02x:%02x:%02x "
                      "src=%02x:%02x:%02x:%02x:%02x:%02x\n",
                      (unsigned int)length, (unsigned int)eth_type, frame[0], frame[1], frame[2], frame[3], frame[4],
                      frame[5], frame[6], frame[7], frame[8], frame[9], frame[10], frame[11]);
    }

    int sent = dev->send(dev->desc, frame, length);
    note_tcp_wire(frame, length, true, sent);
    // The driver can be up but temporarily out of TX slots. Keep that
    // distinct from interface failure; lwIP retains unsent TCP segments.
    if (sent == -ENOBUFS || sent == -EAGAIN) return ERR_MEM;
    return sent == length ? ERR_OK : ERR_IF;
}

static err_t xj380_netif_init(struct netif *netif)
{
    auto *device = static_cast<netdev_t *>(netif->state);
    NetdevInfo info = {};
    if (netdev_get_info(device, &info)) return ERR_IF;
    netif->name[0]    = info.name[0];
    netif->name[1]    = info.name[1];
    netif->hwaddr_len = ETH_HWADDR_LEN;
    memcpy(netif->hwaddr, device->mac, ETH_HWADDR_LEN);
    netif->mtu        = 1500;
    netif->flags      = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET;
#if LWIP_IPV6 && LWIP_IPV6_MLD
    netif->flags |= NETIF_FLAG_MLD6;
#endif
    netif->output     = etharp_output;
#if LWIP_IPV6
    netif->output_ip6 = ethip6_output;
#endif
    netif->linkoutput = xj380_linkoutput;
    return ERR_OK;
}

static int xj380_sockaddr_to_ip(const struct sockaddr *addr, socklen_t addrlen, ip_addr_t *ip, u16_t *port)
{
    if (addr == NULL || ip == NULL || port == NULL || addrlen < sizeof(struct sockaddr)) {
        return -EINVAL;
    }

    if (addr->sa_family == AF_INET) {
        if (addrlen < sizeof(struct sockaddr_in)) {
            return -EINVAL;
        }

        const struct sockaddr_in *sin = (const struct sockaddr_in *)addr;
        ip4_addr_t                ip4;
        ip4.addr = sin->sin_addr.s_addr;
        ip_addr_copy_from_ip4(*ip, ip4);
        *port = lwip_ntohs(sin->sin_port);
        return 0;
    }

#if LWIP_IPV6
    if (addr->sa_family == AF_INET6) {
        if (addrlen < sizeof(struct sockaddr_in6)) {
            return -EINVAL;
        }

        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)addr;
        ip6_addr_p_t               packed;
        memcpy(&packed, sin6->sin6_addr.s6_addr, sizeof(packed));
        ip_addr_copy_from_ip6_packed(*ip, packed);
        if (sin6->sin6_scope_id > 1) return -ENODEV;
        if (sin6->sin6_scope_id && !ip6_addr_has_scope(ip_2_ip6(ip), IP6_UNKNOWN)) return -EINVAL;
        ip6_addr_assign_zone(ip_2_ip6(ip), IP6_UNKNOWN, &g_netif);
        *port = lwip_ntohs(sin6->sin6_port);
        return 0;
    }
#endif

    return -EAFNOSUPPORT;
}

#if LWIP_IPV6
static void xj380_copy_ip6_to_bytes(const ip6_addr_t *ip6, uint8_t out[16])
{
    if (ip6 == NULL || out == NULL) {
        return;
    }

    ip6_addr_p_t packed;
    ip6_addr_copy_to_packed(packed, *ip6);
    memcpy(out, &packed, 16);
}
#endif

static void xj380_ip_to_sockaddr(const ip_addr_t *ip, u16_t port, struct sockaddr *addr, socklen_t *addrlen)
{
    if (addrlen == NULL) {
        return;
    }

#if LWIP_IPV6
    if (ip != NULL && IP_IS_V6(ip)) {
        if (*addrlen < sizeof(struct sockaddr_in6) || addr == NULL) {
            *addrlen = sizeof(struct sockaddr_in6);
            return;
        }

        struct sockaddr_in6 out6;
        memset(&out6, 0, sizeof(out6));
        out6.sin6_family = AF_INET6;
        out6.sin6_port   = lwip_htons(port);
        xj380_copy_ip6_to_bytes(ip_2_ip6(ip), out6.sin6_addr.s6_addr);
        out6.sin6_scope_id = ip6_addr_has_scope(ip_2_ip6(ip), IP6_UNKNOWN) ? 1U : 0U;

        memcpy(addr, &out6, sizeof(out6));
        *addrlen = sizeof(out6);
        return;
    }
#endif

    if (*addrlen < sizeof(struct sockaddr_in) || addr == NULL) {
        *addrlen = sizeof(struct sockaddr_in);
        return;
    }

    struct sockaddr_in out;
    memset(&out, 0, sizeof(out));
    out.sin_family = AF_INET;
    out.sin_port   = lwip_htons(port);
    if (ip != NULL && IP_IS_V4(ip)) {
        out.sin_addr.s_addr = ip_2_ip4(ip)->addr;
    }

    memcpy(addr, &out, sizeof(out));
    *addrlen = sizeof(out);
}

static void xj380_log_ip_addr(const char *prefix,
                              const ip_addr_t *ip,
                              u16_t port,
                              uint32_t extra_flags,
                              int state,
                              int pending_err)
{
    char        ipbuf[64];
    const char *ip_text = ip != NULL ? ipaddr_ntoa_r(ip, ipbuf, sizeof(ipbuf)) : "(null)";
    netserver_log("%s%s:%u flags=0x%x state=%d pending_err=%d\n", prefix, ip_text != NULL ? ip_text : "(format-failed)",
                  (unsigned int)port, (unsigned int)extra_flags, state, pending_err);
}

static bool xj380_mbox_has_data(sys_mbox_t *mbox)
{
    bool ready;
    spin_lock(&mbox->lock);
    ready = mbox->ptrRead != mbox->ptrWrite;
    spin_unlock(&mbox->lock);
    return ready;
}

static bool xj380_socket_is_udp(const xj380_lwip_socket_t *socket)
{
    return socket != NULL && socket->conn != NULL &&
           NETCONNTYPE_GROUP(netconn_type(socket->conn)) == NETCONN_UDP;
}

static ssize_t xj380_socket_read_impl(xj380_lwip_socket_t *socket, void *buffer, size_t size, uint64_t flags,
                                      bool drain_available = false)
{
    u8_t    api_flags = NETCONN_NOAUTORCVD;
    ssize_t recvd     = 0;
    size_t  left      = size;

    if (flags & O_NONBLOCK) {
        api_flags |= NETCONN_DONTBLOCK;
    }

    if (netserver_trace_allowed())
    {
        netserver_log("[DEBUG-xbps-net] read begin socket=%p size=%u flags=0x%x api_flags=0x%x state=%d pending_err=%d "
                      "rx_buf=%p recv_ready=%d nonblock=%d\n",
                      socket, (unsigned int)size, (unsigned int)flags, (unsigned int)api_flags,
                      socket != NULL && socket->conn != NULL ? (int)socket->conn->state : -1,
                      socket != NULL && socket->conn != NULL ? (int)socket->conn->pending_err : -1,
                      socket != NULL ? socket->rx_buf : NULL,
                      socket != NULL && socket->conn != NULL ? (int)xj380_mbox_has_data(&socket->conn->recvmbox) : -1,
                      socket != NULL && socket->conn != NULL ? (int)netconn_is_nonblocking(socket->conn) : -1);
    }

    while (left > 0) {
        struct pbuf *p = socket->rx_buf;
        if (p == NULL) {
            err_t err = netconn_recv_tcp_pbuf_flags(socket->conn, &p, api_flags);
            if (err == ERR_WOULDBLOCK) { netserver_note_wouldblock(); }
            else if (err != ERR_OK && err != ERR_CLSD && netserver_error_allowed())
            {
                netserver_log("netserver: read failed err=%d state=%d pending_err=%d\n", (int)err,
                              (int)socket->conn->state, (int)socket->conn->pending_err);
            }
            if (err != ERR_OK) {
                if (recvd > 0) {
                    break;
                }
                if (err == ERR_CLSD) {
                    return 0;
                }
                return xj380_err_to_errno(err);
            }
            socket->rx_buf = p;
        }

        u16_t copy_len = (u16_t)MIN(left, (size_t)p->tot_len);
        pbuf_copy_partial(p, (uint8_t *)buffer + recvd, copy_len, 0);
        recvd += copy_len;
        left  -= copy_len;

        if (p->tot_len > copy_len) {
            socket->rx_buf = pbuf_free_header(p, copy_len);
        } else {
            socket->rx_buf = NULL;
            pbuf_free(p);
        }

        api_flags |= NETCONN_DONTBLOCK | NETCONN_NOFIN;
        if (!drain_available && (flags & O_NONBLOCK) && recvd > 0) {
            break;
        }
    }

    if (recvd > 0) {
        netconn_tcp_recvd(socket->conn, (size_t)recvd);
    }
    if (netserver_trace_allowed())
    {
        netserver_log(
            "[DEBUG-xbps-net] read end ret=%lld state=%d pending_err=%d rx_buf=%p recv_ready=%d nonblock=%d\n",
            (long long)recvd, (int)socket->conn->state, (int)socket->conn->pending_err, socket->rx_buf,
            (int)xj380_mbox_has_data(&socket->conn->recvmbox), (int)netconn_is_nonblocking(socket->conn));
    }
    return recvd;
}

static ssize_t xj380_socket_recvfrom_impl(xj380_lwip_socket_t *socket,
                                          void *buffer,
                                          size_t size,
                                          uint64_t flags,
                                          struct sockaddr *addr,
                                          socklen_t *addrlen)
{
    if (size > 0xffffU) {
        size = 0xffffU;
    }

    u8_t api_flags = 0;
    if (flags & O_NONBLOCK) {
        api_flags |= NETCONN_DONTBLOCK;
    }

    struct netbuf *buf = NULL;
    err_t err = netconn_recv_udp_raw_netbuf_flags(socket->conn, &buf, api_flags);
    if (err != ERR_OK) {
        return xj380_err_to_errno(err);
    }
    if (buf == NULL) {
        return -EIO;
    }

    u16_t copy_len = (u16_t)MIN(size, (size_t)netbuf_len(buf));
    netbuf_copy_partial(buf, buffer, copy_len, 0);
    if (addrlen != NULL) {
        xj380_ip_to_sockaddr(netbuf_fromaddr(buf), netbuf_fromport(buf), addr, addrlen);
    }
    netbuf_delete(buf);
    return copy_len;
}

static ssize_t xj380_socket_sendto_impl(xj380_lwip_socket_t *socket,
                                        const void *buffer,
                                        size_t size,
                                        uint64_t flags,
                                        const struct sockaddr *addr,
                                        socklen_t addrlen)
{
    (void)flags;
    if (size > 0xffffU) {
        return -EMSGSIZE;
    }

    struct netbuf buf;
    memset(&buf, 0, sizeof(buf));

    if (addr != NULL) {
        ip_addr_t ip;
        u16_t     port;
        int ret = xj380_sockaddr_to_ip(addr, addrlen, &ip, &port);
        if (ret < 0) {
            return ret;
        }
        ip_addr_set(&buf.addr, &ip);
        buf.port = port;
    }

    err_t err = netbuf_ref(&buf, buffer, (u16_t)size);
    if (err == ERR_OK) {
        err = netconn_send(socket->conn, &buf);
    }
    netbuf_free(&buf);
    if (err != ERR_OK) {
        return xj380_err_to_errno(err);
    }
    return (ssize_t)size;
}

static bool xj380_wait_network_ready()
{
    // Provider calls run in task context. Sleep outside the TCP/IP lock so
    // DHCP and ordinary tasks can progress on a single CPU. A retry count
    // would multiply scheduling delays; bound the whole wait by elapsed time.
    const uint64_t timeout = 10000000000ULL;
    uint64_t start = nanoTime();
    while (!native_network_ready())
    {
        xj380_update_net_state();
        if (native_network_ready()) return true;
        uint64_t elapsed = nanoTime() - start;
        if (elapsed >= timeout) return false;
        uint64_t remaining = timeout - elapsed;
        scheduler_sleep_ns(remaining < 10000000ULL ? remaining : 10000000ULL);
    }
    return true;
}

static int xj380_provider_create(int domain, int type, int protocol, void **out_socket)
{
    if (netserver_trace_allowed())
        netserver_log("netserver: socket create domain=%d type=%d protocol=%d stack_ready=%d\n", domain, type, protocol,
                      (int)g_stack_ready);

    if (out_socket == NULL) {
        return -EINVAL;
    }
    if (!xj380_wait_network_ready()) return -ENETDOWN;
    if (type != SOCK_STREAM && type != SOCK_DGRAM) {
        return -EAFNOSUPPORT;
    }
    if (type == SOCK_STREAM && protocol != 0 && protocol != 6) {
        return -EPROTONOSUPPORT;
    }
    if (type == SOCK_DGRAM && protocol != 0 && protocol != 17) {
        return -EPROTONOSUPPORT;
    }

    enum netconn_type conn_type;
    if (domain == AF_INET) {
        conn_type = type == SOCK_DGRAM ? NETCONN_UDP : NETCONN_TCP;
    }
#if LWIP_IPV6
    else if (domain == AF_INET6) {
        conn_type = type == SOCK_DGRAM ? NETCONN_UDP_IPV6 : NETCONN_TCP_IPV6;
    }
#endif
    else {
        return -EAFNOSUPPORT;
    }

    if (netserver_trace_allowed()) netserver_log("netserver: netconn_new begin type=%d\n", (int)conn_type);
    struct netconn *conn = netconn_new(conn_type);
    if (conn == NULL) {
        if (netserver_error_allowed()) netserver_log("netserver: netconn_new failed\n");
        return -ENOMEM;
    }

    xj380_lwip_socket_t *socket = (xj380_lwip_socket_t *)calloc(1, sizeof(xj380_lwip_socket_t));
    if (socket == NULL) {
        netconn_delete(conn);
        return -ENOMEM;
    }

    socket->conn = conn;
    *out_socket  = socket;
    if (netserver_trace_allowed()) netserver_log("netserver: socket create ok socket=%p\n", socket);
    return 0;
}

static int xj380_provider_close(void *socket_ptr)
{
    xj380_lwip_socket_t *socket = (xj380_lwip_socket_t *)socket_ptr;
    if (socket == NULL) {
        return -EINVAL;
    }

    if (socket->rx_buf != NULL) {
        pbuf_free(socket->rx_buf);
    }
    if (socket->conn != NULL) {
        netconn_delete(socket->conn);
    }
    free(socket);
    return 0;
}

static ssize_t xj380_provider_read(void *socket_ptr, void *buffer, size_t size, uint64_t flags)
{
    xj380_lwip_socket_t *socket = (xj380_lwip_socket_t *)socket_ptr;
    if (socket == NULL || buffer == NULL) {
        return -EINVAL;
    }
    if (xj380_socket_is_udp(socket)) {
        return xj380_socket_recvfrom_impl(socket, buffer, size, flags, NULL, NULL);
    }
    return xj380_socket_read_impl(socket, buffer, size, flags);
}

static ssize_t xj380_provider_write(void *socket_ptr, const void *buffer, size_t size, uint64_t flags)
{
    xj380_lwip_socket_t *socket = (xj380_lwip_socket_t *)socket_ptr;
    if (socket == NULL || buffer == NULL) {
        return -EINVAL;
    }
    if (xj380_socket_is_udp(socket)) {
        return xj380_socket_sendto_impl(socket, buffer, size, flags, NULL, 0);
    }

    size_t written   = 0;
    u8_t   api_flags = NETCONN_COPY;
    if (flags & O_NONBLOCK) {
        api_flags |= NETCONN_DONTBLOCK;
    }

    if (netserver_trace_allowed())
    {
        netserver_log("netserver: write size=%u flags=0x%x state=%d pending_err=%d\n", (unsigned int)size,
                      (unsigned int)flags, (int)socket->conn->state, (int)socket->conn->pending_err);
    }

    err_t err = netconn_write_partly(socket->conn, buffer, size, api_flags, &written);
    if (err != ERR_OK) {
        if (err == ERR_WOULDBLOCK) { netserver_note_wouldblock(); }
        else if (netserver_error_allowed())
        {
            netserver_log("netserver: write failed err=%d written=%u state=%d pending_err=%d\n", (int)err,
                          (unsigned int)written, (int)socket->conn->state, (int)socket->conn->pending_err);
        }
        if (written > 0) {
            return (ssize_t)written;
        }
        return xj380_err_to_errno(err);
    }
    if (netserver_trace_allowed())
    {
        netserver_log("[DEBUG-xbps-net] write ok requested=%u written=%u state=%d pending_err=%d nonblock=%d\n",
                      (unsigned int)size, (unsigned int)written, (int)socket->conn->state,
                      (int)socket->conn->pending_err, (int)netconn_is_nonblocking(socket->conn));
    }
    return (ssize_t)written;
}

static ssize_t xj380_provider_recvfrom(void *socket_ptr,
                                       void *buffer,
                                       size_t size,
                                       uint64_t flags,
                                       struct sockaddr *addr,
                                       socklen_t *addrlen)
{
    xj380_lwip_socket_t *socket = (xj380_lwip_socket_t *)socket_ptr;
    if (socket == NULL || buffer == NULL) {
        return -EINVAL;
    }
    if (xj380_socket_is_udp(socket)) {
        return xj380_socket_recvfrom_impl(socket, buffer, size, flags, addr, addrlen);
    }
    return xj380_socket_read_impl(socket, buffer, size, flags);
}

static ssize_t xj380_provider_sendto(void *socket_ptr,
                                     const void *buffer,
                                     size_t size,
                                     uint64_t flags,
                                     const struct sockaddr *addr,
                                     socklen_t addrlen)
{
    xj380_lwip_socket_t *socket = (xj380_lwip_socket_t *)socket_ptr;
    if (socket == NULL || buffer == NULL) {
        return -EINVAL;
    }
    if (xj380_socket_is_udp(socket)) {
        return xj380_socket_sendto_impl(socket, buffer, size, flags, addr, addrlen);
    }
    if (addr != NULL) {
        return -EISCONN;
    }
    return xj380_provider_write(socket_ptr, buffer, size, flags);
}

static int xj380_provider_bind(void *socket_ptr, const struct sockaddr *addr, socklen_t addrlen)
{
    xj380_lwip_socket_t *socket = (xj380_lwip_socket_t *)socket_ptr;
    ip_addr_t            ip;
    u16_t                port;

    if (socket == NULL) {
        return -EINVAL;
    }

    int ret = xj380_sockaddr_to_ip(addr, addrlen, &ip, &port);
    if (ret < 0) {
        return ret;
    }

    return xj380_err_to_errno(netconn_bind(socket->conn, &ip, port));
}

static int xj380_provider_connect(void *socket_ptr, const struct sockaddr *addr, socklen_t addrlen)
{
    xj380_lwip_socket_t *socket = (xj380_lwip_socket_t *)socket_ptr;
    ip_addr_t            ip;
    u16_t                port;

    if (socket == NULL) {
        return -EINVAL;
    }

    int ret = xj380_sockaddr_to_ip(addr, addrlen, &ip, &port);
    if (ret < 0) {
        return ret;
    }

    if (netserver_trace_allowed())
    {
        xj380_log_ip_addr("netserver: connect dst=", &ip, port,
                          (uint32_t)netconn_is_nonblocking(socket->conn),
                          (int)socket->conn->state,
                          (int)socket->conn->pending_err);
    }

    err_t err = netconn_connect(socket->conn, &ip, port);

    if (err != ERR_OK && err != ERR_INPROGRESS && err != ERR_ALREADY && netserver_error_allowed())
    {
        netserver_log("netserver: connect failed err=%d state=%d pending_err=%d\n", (int)err, (int)socket->conn->state,
                      (int)socket->conn->pending_err);
    }

    return xj380_err_to_errno(err);
}

static int xj380_provider_sockname_impl(void *socket_ptr, struct sockaddr *addr, socklen_t *addrlen, u8_t local)
{
    xj380_lwip_socket_t *socket = (xj380_lwip_socket_t *)socket_ptr;
    if (socket == NULL || addrlen == NULL) {
        return -EINVAL;
    }

    ip_addr_t ip;
    u16_t     port = 0;
    err_t err = netconn_getaddr(socket->conn, &ip, &port, local);
    if (err != ERR_OK) {
        return xj380_err_to_errno(err);
    }

    xj380_ip_to_sockaddr(&ip, port, addr, addrlen);
    return 0;
}

static int xj380_provider_getsockname(void *socket_ptr, struct sockaddr *addr, socklen_t *addrlen)
{
    return xj380_provider_sockname_impl(socket_ptr, addr, addrlen, 1);
}

static int xj380_provider_getpeername(void *socket_ptr, struct sockaddr *addr, socklen_t *addrlen)
{
    return xj380_provider_sockname_impl(socket_ptr, addr, addrlen, 0);
}

static int xj380_provider_setsockopt(void *socket_ptr, int level, int optname, const void *optval, socklen_t optlen)
{
    auto *socket = static_cast<xj380_lwip_socket_t *>(socket_ptr);
    if (!socket || !socket->conn || !optval) return -EINVAL;
    if (optlen < sizeof(int)) return -EINVAL;
    int value;
    memcpy(&value, optval, sizeof(value));
    int result = 0;
    // PCB options are shared with the TCP/IP worker; its core mutex protects
    // both the PCB lifetime and the read/modify/write of option bits.
    LOCK_TCPIP_CORE();
    if (level == SOL_SOCKET && optname == SO_REUSEADDR && socket->conn->pcb.ip)
    {
        if (value) ip_set_option(socket->conn->pcb.ip, SOF_REUSEADDR);
        else ip_reset_option(socket->conn->pcb.ip, SOF_REUSEADDR);
    }
    else if (level == IPPROTO_TCP && optname == TCP_NODELAY &&
             NETCONNTYPE_GROUP(netconn_type(socket->conn)) == NETCONN_TCP && socket->conn->pcb.tcp)
    {
        // Netty enables this before sending latency-sensitive game updates.
        // Returning success without changing the PCB leaves Nagle enabled.
        // lwIP replaces a listener's PCB with a shorter layout without flags.
        if (socket->conn->pcb.tcp->state == LISTEN) result = -EINVAL;
        else if (value) tcp_nagle_disable(socket->conn->pcb.tcp);
        else tcp_nagle_enable(socket->conn->pcb.tcp);
    }
    else result = -ENOPROTOOPT;
    UNLOCK_TCPIP_CORE();
    return result;
}

static int xj380_provider_getsockopt(void *socket_ptr, int level, int optname, void *optval, socklen_t *optlen)
{
    xj380_lwip_socket_t *socket = (xj380_lwip_socket_t *)socket_ptr;
    if (socket == NULL || socket->conn == NULL || optval == NULL || optlen == NULL) {
        return -EINVAL;
    }
    if (*optlen < sizeof(int)) {
        return -EINVAL;
    }

    int value = 0;
    err_t pending_before = socket->conn->pending_err;
    switch (level) {
    case SOL_SOCKET:
        switch (optname) {
        case SO_SNDBUF:
            if (NETCONNTYPE_GROUP(netconn_type(socket->conn)) != NETCONN_TCP) return -ENOPROTOOPT;
            // This netconn backend has a fixed TCP send capacity. Report that
            // capacity, rather than the currently unused bytes in the PCB.
            value = TCP_SND_BUF;
            break;
        case SO_RCVBUF:
            if (NETCONNTYPE_GROUP(netconn_type(socket->conn)) != NETCONN_TCP) return -ENOPROTOOPT;
            value = TCP_WND;
            break;
        case SO_TYPE:
            switch (NETCONNTYPE_GROUP(netconn_type(socket->conn))) {
            case NETCONN_TCP: value = SOCK_STREAM; break;
            case NETCONN_UDP: value = SOCK_DGRAM; break;
            default: value = SOCK_RAW; break;
            }
            break;
        case SO_ERROR:
            value = err_to_errno(netconn_err(socket->conn));
            break;
        case SO_KEEPALIVE:
            value = socket->conn->pcb.ip != NULL ? ip_get_option(socket->conn->pcb.ip, SOF_KEEPALIVE) != 0 : 0;
            break;
        case SO_BROADCAST:
            value = socket->conn->pcb.ip != NULL ? ip_get_option(socket->conn->pcb.ip, SOF_BROADCAST) != 0 : 0;
            break;
        case SO_REUSEADDR:
            value = socket->conn->pcb.ip != NULL ? ip_get_option(socket->conn->pcb.ip, SOF_REUSEADDR) != 0 : 0;
            break;
        default:
            return -ENOPROTOOPT;
        }
        break;
    case IPPROTO_TCP:
        if (NETCONNTYPE_GROUP(netconn_type(socket->conn)) != NETCONN_TCP || socket->conn->pcb.tcp == NULL) {
            return -ENOPROTOOPT;
        }
        switch (optname) {
        case TCP_NODELAY:
            value = tcp_nagle_disabled(socket->conn->pcb.tcp);
            break;
        case TCP_KEEPALIVE:
            value = (int)socket->conn->pcb.tcp->keep_idle;
            break;
        default:
            return -ENOPROTOOPT;
        }
        break;
    default:
        return -ENOPROTOOPT;
    }

    *(int *)optval = value;
    *optlen = sizeof(int);
    if (netserver_trace_allowed())
    {
        netserver_log("[DEBUG-xbps-net] getsockopt socket=%p level=%d opt=%d value=%d len=%u state=%d "
                      "pending_before=%d pending_after=%d\n",
                      socket, level, optname, value, (unsigned int)*optlen, (int)socket->conn->state,
                      (int)pending_before, (int)socket->conn->pending_err);
    }
    return 0;
}

static int xj380_provider_listen(void *socket_ptr, int backlog)
{
    xj380_lwip_socket_t *socket = (xj380_lwip_socket_t *)socket_ptr;
    if (socket == NULL) {
        return -EINVAL;
    }

    err_t err = netconn_listen_with_backlog(socket->conn, (u8_t)backlog);
    if (err != ERR_OK) {
        return xj380_err_to_errno(err);
    }
    socket->is_listener = true;
    return 0;
}

static int xj380_provider_accept(void *socket_ptr, void **out_socket, struct sockaddr *addr, socklen_t *addrlen)
{
    xj380_lwip_socket_t *listener = (xj380_lwip_socket_t *)socket_ptr;
    if (listener == NULL || out_socket == NULL) {
        return -EINVAL;
    }

    struct netconn *new_conn = NULL;
    err_t           err      = netconn_accept(listener->conn, &new_conn);
    if (err != ERR_OK) {
        return xj380_err_to_errno(err);
    }

    xj380_lwip_socket_t *socket = (xj380_lwip_socket_t *)calloc(1, sizeof(xj380_lwip_socket_t));
    if (socket == NULL) {
        netconn_delete(new_conn);
        return -ENOMEM;
    }

    socket->conn = new_conn;
    if (netconn_is_nonblocking(listener->conn)) {
        netconn_set_nonblocking(socket->conn, 1);
    }

    if (addrlen != NULL) {
        ip_addr_t peer_addr;
        u16_t     peer_port = 0;
        if (netconn_peer(new_conn, &peer_addr, &peer_port) == ERR_OK) {
            xj380_ip_to_sockaddr(&peer_addr, peer_port, addr, addrlen);
        }
    }

    *out_socket = socket;
    return 0;
}

static int xj380_provider_shutdown(void *socket_ptr, int how)
{
    xj380_lwip_socket_t *socket = (xj380_lwip_socket_t *)socket_ptr;
    if (socket == NULL) {
        return -EINVAL;
    }

    int shut_rx = how != SHUT_WR;
    int shut_tx = how != SHUT_RD;
    return xj380_err_to_errno(netconn_shutdown(socket->conn, shut_rx, shut_tx));
}

static int xj380_provider_poll(void *socket_ptr, size_t events)
{
    xj380_lwip_socket_t *socket = (xj380_lwip_socket_t *)socket_ptr;
    if (socket == NULL) {
        return -EINVAL;
    }

    int out = 0;
    bool recv_ready = false;
    bool accept_ready = false;

    if (events & EPOLLIN) {
        if (socket->rx_buf != NULL) {
            out |= EPOLLIN;
        } else if (socket->is_listener) {
            accept_ready = xj380_mbox_has_data(&socket->conn->acceptmbox);
            if (accept_ready) {
                out |= EPOLLIN;
            }
        } else if ((recv_ready = xj380_mbox_has_data(&socket->conn->recvmbox)) ||
                   socket->conn->pending_err == ERR_CLSD) {
            out |= EPOLLIN;
        }
    }

    if (events & EPOLLOUT) {
        if (socket->conn->state != NETCONN_CONNECT && socket->conn->pending_err == ERR_OK) {
            out |= EPOLLOUT;
        }
    }

    if (socket->conn->pending_err == ERR_CLSD) {
        out |= EPOLLHUP;
    } else if (socket->conn->pending_err != ERR_OK) {
        out |= EPOLLERR;
    }

    if (netserver_trace_allowed())
    {
        netserver_log("[DEBUG-xbps-net] poll socket=%p events=0x%x out=0x%x state=%d pending_err=%d rx_buf=%p "
                      "recv_ready=%d accept_ready=%d nonblock=%d\n",
                      socket, (unsigned int)events, (unsigned int)out, (int)socket->conn->state,
                      (int)socket->conn->pending_err, socket->rx_buf, (int)recv_ready, (int)accept_ready,
                      (int)netconn_is_nonblocking(socket->conn));
    }
    return out;
}

static int xj380_provider_set_flags(void *socket_ptr, uint64_t flags)
{
    xj380_lwip_socket_t *socket = (xj380_lwip_socket_t *)socket_ptr;
    if (socket == NULL) {
        return -EINVAL;
    }

    netconn_set_nonblocking(socket->conn, (flags & O_NONBLOCK) != 0);
    return 0;
}

static int xj380_resolve_host(const char *hostname, uint8_t family, ip_addr_t *out_addr)
{
    if (!hostname || !hostname[0] || !out_addr) return -EINVAL;
    if (family != AF_INET && family != AF_INET6) return -EAFNOSUPPORT;
    // Legacy callers share the native resolver's lifetime handling. Readiness
    // must include IPv6 so an IPv6-only LAN does not wait for an IPv4 lease.
    for (unsigned retry = 0; !native_network_ready() && retry < 1000; ++retry)
        delay_ms_hp(10);
    if (!native_network_ready()) return -ENETDOWN;
    void *query = NULL;
    int   result = native_dns_start(hostname, family == AF_INET6 ? XNET_IPV6 : XNET_IPV4, &query);
    if (result) return result;
    XNetAddress address = {};
    uint32_t start = sys_now();
    while ((result = native_dns_poll(query, &address)) == -EINPROGRESS)
    {
        if (uint32_t(sys_now() - start) >= 5000U) { result = -ETIMEDOUT; break; }
        scheduler_sleep_ns(1000000ULL);
    }
    if (!result)
    {
        XNetEndpoint endpoint = {};
        endpoint.address      = address;
        u16_t ignored;
        result = native_endpoint_ip(&endpoint, out_addr, &ignored);
    }
    native_dns_release(query);
    return result;
}

static int xj380_provider_resolve_ipv4(const char *hostname, uint32_t *out_addr)
{
    if (out_addr == NULL) {
        return -EINVAL;
    }

    ip_addr_t resolved_addr;
    int       ret = xj380_resolve_host(hostname, AF_INET, &resolved_addr);
    if (ret < 0) {
        return ret;
    }

    *out_addr = ip_2_ip4(&resolved_addr)->addr;
    return 0;
}

static int xj380_provider_resolve_ipv6(const char *hostname, uint8_t out_addr[16])
{
    if (out_addr == NULL) {
        return -EINVAL;
    }

#if !LWIP_IPV6
    (void)hostname;
    memset(out_addr, 0, 16);
    return -EAFNOSUPPORT;
#else
    ip_addr_t resolved_addr;
    int       ret = xj380_resolve_host(hostname, AF_INET6, &resolved_addr);
    if (ret < 0) {
        return ret;
    }

    xj380_copy_ip6_to_bytes(ip_2_ip6(&resolved_addr), out_addr);
    return 0;
#endif
}

static int xj380_provider_set_dns_server(uint32_t addr)
{
    if (!g_stack_initialized) return -EAGAIN;
    LOCK_TCPIP_CORE();
    if (!addr)
    {
        if (g_ipv4_method != SOCKET_IPV4_METHOD_DHCP)
        {
            UNLOCK_TCPIP_CORE();
            return -EOPNOTSUPP;
        }
        bool previous_override = g_dns_manual_override;
        uint32_t previous_manual = g_dns_manual_addr;
        ip_addr_t previous_server = *dns_getserver(0), previous_second = *dns_getserver(1);
        g_dns_manual_override = false;
        g_dns_manual_addr = 0;
        dns_setserver(0, NULL);
        dns_setserver(1, NULL);
        int result = xj380_apply_dhcp_ipv4_config();
        if (result)
        {
            g_dns_manual_override = previous_override;
            g_dns_manual_addr = previous_manual;
            dns_setserver(0, &previous_server);
            dns_setserver(1, &previous_second);
        }
        if (!result) g_netif.rs_count = LWIP_ND6_MAX_MULTICAST_SOLICIT;
        UNLOCK_TCPIP_CORE();
        return result;
    }
    xj380_apply_dns_server(addr);
    g_dns_manual_override = true;
    g_dns_manual_addr = addr;
    UNLOCK_TCPIP_CORE();
    return 0;
}

static int xj380_provider_get_dns_server(uint32_t *out_addr)
{
    if (out_addr == NULL) {
        return -EINVAL;
    }

    const ip_addr_t *dns_addr = dns_getserver(0);
    if (dns_addr == NULL || !IP_IS_V4(dns_addr)) {
        return -ENODATA;
    }

    *out_addr = ip_2_ip4(dns_addr)->addr;
    return 0;
}

static int xj380_provider_set_ipv4_config(const socket_ipv4_config_t *config)
{
    if (config == NULL) {
        return -EINVAL;
    }
    if (!g_stack_initialized) {
        return -EAGAIN;
    }

    switch (config->method) {
    case SOCKET_IPV4_METHOD_DHCP:
        return xj380_apply_dhcp_ipv4_config();
    case SOCKET_IPV4_METHOD_MANUAL:
        return xj380_apply_manual_ipv4_config(config->ipv4_addr, config->ipv4_netmask,
                                              config->ipv4_gateway);
    default:
        return -EINVAL;
    }
}

static int xj380_provider_get_netinfo(socket_netinfo_t *out_info)
{
    if (out_info == NULL) {
        return -EINVAL;
    }

    memset(out_info, 0, sizeof(*out_info));
    if (!__atomic_load_n(&g_stack_initialized, __ATOMIC_ACQUIRE)) return 0;
    LOCK_TCPIP_CORE();

    auto *device = static_cast<netdev_t *>(g_netif.state);
    if (device != NULL) {
        NetdevInfo device_info = {};
        netdev_get_info(device, &device_info);
        memcpy(out_info->mac, device->mac, sizeof(out_info->mac));
        out_info->mtu = device->mtu;
        size_t name_bytes = sizeof(out_info->ifname) < sizeof(device_info.name)
                                ? sizeof(out_info->ifname) : sizeof(device_info.name);
        memcpy(out_info->ifname, device_info.name, name_bytes);
        out_info->ifname[sizeof(out_info->ifname) - 1] = '\0';
        out_info->link_up = device_info.link_up;
    }

    out_info->ipv4_method = g_ipv4_method;

    out_info->link_up = (netif_is_up(&g_netif) && netif_is_link_up(&g_netif) && netdev_link_up(device)) ? 1 : 0;
    out_info->mtu     = g_netif.mtu;
    out_info->dhcp_state = xj380_current_dhcp_state();
    memcpy(out_info->mac, g_netif.hwaddr, sizeof(out_info->mac));

    const ip4_addr_t *ip = netif_ip4_addr(&g_netif);
    if (out_info->link_up && ip != NULL && !ip4_addr_isany_val(*ip)) {
        out_info->ip_ready     = 1;
        out_info->ipv4_addr    = ip->addr;
        out_info->ipv4_netmask = netif_ip4_netmask(&g_netif)->addr;
        out_info->ipv4_gateway = netif_ip4_gw(&g_netif)->addr;
    }

#if LWIP_IPV6
    for (u8_t i = 0; i < LWIP_IPV6_NUM_ADDRESSES; ++i) {
        if (!out_info->link_up || !ip6_addr_isvalid(netif_ip6_addr_state(&g_netif, i))) {
            continue;
        }

        const ip6_addr_t *ip6 = netif_ip6_addr(&g_netif, i);
        if (ip6 == NULL || ip6_addr_isany(ip6)) {
            continue;
        }

        if (!out_info->ipv6_linklocal_ready && ip6_addr_islinklocal(ip6)) {
            xj380_copy_ip6_to_bytes(ip6, out_info->ipv6_linklocal);
            out_info->ipv6_linklocal_ready = 1;
            out_info->ip_ready = 1;
            continue;
        }

        if (!out_info->ipv6_global_ready && !ip6_addr_islinklocal(ip6) && !ip6_addr_isloopback(ip6)) {
            xj380_copy_ip6_to_bytes(ip6, out_info->ipv6_global);
            out_info->ipv6_global_ready = 1;
            out_info->ip_ready = 1;
        }
    }

    for (u8_t i = 0; i < LWIP_ND6_NUM_ROUTERS; ++i)
    {
        const auto &router = default_router_list[i];
        if (out_info->link_up && router.neighbor_entry != NULL && router.neighbor_entry->netif == &g_netif &&
            router.invalidation_timer != 0)
        {
            xj380_copy_ip6_to_bytes(&router.neighbor_entry->next_hop_address, out_info->ipv6_gateway);
            break;
        }
    }
#endif

    uint32_t dns_addr = 0;
    if (xj380_provider_get_dns_server(&dns_addr) == 0) {
        out_info->dns_server = dns_addr;
    }
    out_info->stack_ready = out_info->link_up && out_info->ip_ready;
    UNLOCK_TCPIP_CORE();
    return 0;
}

#include "xnet_native.inc"

static socket_provider_t g_socket_provider = {
    .create    = xj380_provider_create,
    .close     = xj380_provider_close,
    .read      = xj380_provider_read,
    .write     = xj380_provider_write,
    .recvfrom  = xj380_provider_recvfrom,
    .sendto    = xj380_provider_sendto,
    .bind      = xj380_provider_bind,
    .connect   = xj380_provider_connect,
    .getsockname = xj380_provider_getsockname,
    .getpeername = xj380_provider_getpeername,
    .getsockopt = xj380_provider_getsockopt,
    .listen    = xj380_provider_listen,
    .accept    = xj380_provider_accept,
    .shutdown  = xj380_provider_shutdown,
    .poll      = xj380_provider_poll,
    .set_flags = xj380_provider_set_flags,
    .resolve_ipv4 = xj380_provider_resolve_ipv4,
    .resolve_ipv6 = xj380_provider_resolve_ipv6,
    .set_dns_server = xj380_provider_set_dns_server,
    .get_dns_server = xj380_provider_get_dns_server,
    .set_ipv4_config = xj380_provider_set_ipv4_config,
    .get_netinfo = xj380_provider_get_netinfo,
};

static void xj380_update_net_state(void)
{
    if (!g_stack_initialized) {
        return;
    }

    uint8_t dhcp_state = xj380_current_dhcp_state();
    if (dhcp_state != g_last_dhcp_state) {
        g_last_dhcp_state = dhcp_state;
        printk("netserver: dhcp state -> %s (%u)\n",
               xj380_dhcp_state_name(dhcp_state), (unsigned int)dhcp_state);
        if (dhcp_state != DHCP_STATE_BOUND && dhcp_state != DHCP_STATE_RENEWING &&
            dhcp_state != DHCP_STATE_REBINDING) {
            g_dhcp_ready_logged = false;
        }
    }

    LOCK_TCPIP_CORE();
    if (g_dns_manual_override)
    {
        for (unsigned i = 0; i < 2; ++i)
            if (i < g_dns_manual_count)
                dns_setserver(i, &g_dns_manual_servers[i]);
            else
                dns_setserver(i, NULL);
    }
    UNLOCK_TCPIP_CORE();

    const ip4_addr_t *ip = netif_ip4_addr(&g_netif);
    g_stack_ready = xj380_ipv4_ready();

    if (!g_dhcp_ready_logged && dhcp_supplied_address(&g_netif) && !ip4_addr_isany_val(*ip)) {
        const ip4_addr_t *mask = netif_ip4_netmask(&g_netif);
        const ip4_addr_t *gw   = netif_ip4_gw(&g_netif);
        g_dhcp_ready_logged    = true;

        printk("netserver: dhcp lease %u.%u.%u.%u mask=%u.%u.%u.%u gw=%u.%u.%u.%u\n",
               ip4_addr1(ip), ip4_addr2(ip), ip4_addr3(ip), ip4_addr4(ip),
               ip4_addr1(mask), ip4_addr2(mask), ip4_addr3(mask), ip4_addr4(mask),
               ip4_addr1(gw), ip4_addr2(gw), ip4_addr3(gw), ip4_addr4(gw));
    }
}

struct RxBatch
{
    bool received;
    bool exhausted;
};

static RxBatch xj380_poll_input(struct pbuf *&spare)
{
    static constexpr unsigned MAX_RX_BATCH = 64;
    uint8_t discard[2048];
    bool processed = false;

    for (unsigned frame = 0; frame < MAX_RX_BATCH; ++frame) {
        // The driver can copy straight into a contiguous lwIP frame. Keep
        // the spare on an empty poll and keep draining on allocation failure.
        if (spare == NULL) spare = pbuf_alloc(PBUF_RAW, sizeof(discard), PBUF_RAM);
        auto *rx_buffer = spare != NULL ? static_cast<uint8_t *>(spare->payload) : discard;
        int frame_len = g_netdev->recv(g_netdev->desc, rx_buffer, sizeof(discard));
        if (frame_len <= 0) {
            return {processed, false};
        }
        if (spare == NULL || static_cast<unsigned>(frame_len) > sizeof(discard))
        {
            if (spare == NULL) __atomic_add_fetch(&g_rx_no_buffer, 1ULL, __ATOMIC_RELAXED);
            else __atomic_add_fetch(&g_rx_oversize, 1ULL, __ATOMIC_RELAXED);
            continue;
        }

        if (frame_len >= 14 && netserver_trace_allowed())
        {
            uint16_t eth_type = ((uint16_t)rx_buffer[12] << 8) | rx_buffer[13];
            netserver_log("netserver: rx frame len=%u type=0x%04x dst=%02x:%02x:%02x:%02x:%02x:%02x "
                          "src=%02x:%02x:%02x:%02x:%02x:%02x netif_flags=0x%x hwaddr_len=%u\n",
                          (unsigned int)frame_len, (unsigned int)eth_type, rx_buffer[0], rx_buffer[1], rx_buffer[2],
                          rx_buffer[3], rx_buffer[4], rx_buffer[5], rx_buffer[6], rx_buffer[7], rx_buffer[8],
                          rx_buffer[9], rx_buffer[10], rx_buffer[11], (unsigned int)g_netif.flags,
                          (unsigned int)g_netif.hwaddr_len);
        }

        struct pbuf *packet = spare;
        spare = NULL;
        pbuf_realloc(packet, static_cast<uint16_t>(frame_len));

        // Deliver under the same core mutex as interface changes. Queuing a
        // pbuf with the reused &g_netif would otherwise let an old NIC's frame
        // arrive after the active device and its MAC/address have changed.
        LOCK_TCPIP_CORE();
        note_tcp_wire(rx_buffer, static_cast<unsigned>(frame_len), false, 0);
        err_t input_status = netdev_link_up(g_netdev) ? g_netif.input(packet, &g_netif) : ERR_IF;
        UNLOCK_TCPIP_CORE();
        if (input_status != ERR_OK) {
            __atomic_add_fetch(&g_rx_input_error, 1ULL, __ATOMIC_RELAXED);
            pbuf_free(packet);
        } else {
            processed = true;
        }
    }
    return {processed, true};
}

// Called with the lwIP core mutex. XNet's interface 1 remains the logical
// active interface; physical device IDs belong to the netdev registry.
static int xj380_attach_device(netdev_t *device)
{
    NetdevInfo device_info = {};
    if (netdev_get_info(device, &device_info)) return -ENODEV;
    g_link_generation = device_info.link_generation;
    struct netif *added = netif_add(&g_netif, NULL, NULL, NULL, device, xj380_netif_init, ethernet_input);
    if (added == NULL) {
        return -EIO;
    }

    netif_set_default(&g_netif);
    netif_set_up(&g_netif);

    // Preserve the port's admin/hwaddr workaround, but obtain carrier state
    // from the driver. A registered Wi-Fi NIC may still be scanning/authenticating.
    g_netif.hwaddr_len = ETH_HWADDR_LEN;
    memcpy(g_netif.hwaddr, device->mac, ETH_HWADDR_LEN);
    g_netif.flags |= NETIF_FLAG_UP;
    if (netdev_link_up(device)) netif_set_link_up(&g_netif);
    else netif_set_link_down(&g_netif);
#if LWIP_IPV6_AUTOCONFIG
    g_netif.ip6_autoconfig_enabled = 1;
#endif
#if LWIP_IPV6
    netif_create_ip6_linklocal_address(&g_netif, 1);
#endif

    printk("netserver: netif ready flags=0x%x up=%u link=%u mtu=%u mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
           (unsigned int)g_netif.flags,
           (unsigned int)netif_is_up(&g_netif),
           (unsigned int)netif_is_link_up(&g_netif),
           (unsigned int)g_netif.mtu,
           g_netif.hwaddr[0], g_netif.hwaddr[1], g_netif.hwaddr[2],
           g_netif.hwaddr[3], g_netif.hwaddr[4], g_netif.hwaddr[5]);

#if LWIP_IPV6
    {
        char             ip6buf[64];
        const ip6_addr_t *ll = netif_ip6_addr(&g_netif, 0);
        printk("netserver: ipv6 link-local=%s\n",
               ll != NULL ? ip6addr_ntoa_r(ll, ip6buf, sizeof(ip6buf)) : "(null)");
    }
#endif

    g_dhcp_started = false;
    if (g_ipv4_method == SOCKET_IPV4_METHOD_NONE) g_ipv4_method = SOCKET_IPV4_METHOD_DHCP;
    if (g_ipv4_method == SOCKET_IPV4_METHOD_MANUAL)
    {
        ip4_addr_t ip = {g_manual_ipv4_addr}, mask = {g_manual_ipv4_netmask}, gw = {g_manual_ipv4_gateway};
        netif_set_addr(&g_netif, &ip, &mask, &gw);
    }
    else if (netif_is_link_up(&g_netif))
    {
        err_t error = dhcp_start(&g_netif);
        if (error != ERR_OK)
        {
            printk("netserver: dhcp_start failed: %d\n", (int)error);
            // Keep the interface registered; the worker retries DHCP startup.
        }
        else
            g_dhcp_started = true;
    }

    if (g_dns_manual_override && g_dns_manual_addr != 0 && ip_addr_isany(&g_dns_manual_servers[0])) {
        xj380_apply_dns_server(g_dns_manual_addr);
        ip4_addr_t ip4;
        ip4.addr = g_dns_manual_addr;
        printk("netserver: default dns -> %u.%u.%u.%u\n",
               ip4_addr1(&ip4), ip4_addr2(&ip4), ip4_addr3(&ip4), ip4_addr4(&ip4));
    }
    if (g_dns_manual_override)
        for (unsigned i = 0; i < 2; ++i)
            dns_setserver(i, i < g_dns_manual_count ? &g_dns_manual_servers[i] : NULL);

    if (g_dhcp_started)
        printk("netserver: dhcp client started on %c%c\n", g_netif.name[0], g_netif.name[1]);
    g_dhcp_ready_logged = false;
    g_last_dhcp_state   = 0xff;
    return 0;
}

static int xj380_setup_stack(void)
{
    uint32_t tcpip_ready = 0;
    tcpip_init([](void *arg) { __atomic_store_n(static_cast<uint32_t *>(arg), 1U, __ATOMIC_RELEASE); }, &tcpip_ready);
    while (!__atomic_load_n(&tcpip_ready, __ATOMIC_ACQUIRE)) scheduler_sleep_ns(1000000ULL);
    LOCK_TCPIP_CORE();
    int status = xj380_attach_device(g_netdev);
    if (!status)
    {
        __atomic_store_n(&g_stack_initialized, true, __ATOMIC_RELEASE);
        g_stack_ready = xj380_ipv4_ready();
    }
    UNLOCK_TCPIP_CORE();
    return status;
}

static bool xj380_sync_device(void)
{
    netdev_t *selected = get_default_netdev();
    if (!selected) return false;
    LOCK_TCPIP_CORE();
    bool device_changed = selected != g_netif.state;
    NetdevInfo device_info = {};
    netdev_get_info(selected, &device_info);
    bool link_up = netdev_link_up(selected);
    if (!device_changed && device_info.link_generation == g_link_generation &&
        link_up == bool(netif_is_link_up(&g_netif)))
    {
        if (link_up && g_ipv4_method == SOCKET_IPV4_METHOD_DHCP && !g_dhcp_started)
            g_dhcp_started = dhcp_start(&g_netif) == ERR_OK;
        UNLOCK_TCPIP_CORE();
        return false;
    }

    // Removing addresses tells lwIP to abort connections bound to the old
    // network. The driver callbacks/storage remain pinned in the registry.
    netif_set_link_down(&g_netif);
    dhcp_stop(&g_netif);
    dhcp_cleanup(&g_netif);
    netif_set_addr(&g_netif, NULL, NULL, NULL);
    netif_remove(&g_netif);
    g_stack_ready = false;
    g_dhcp_started = false;
    if (!g_dns_manual_override)
    {
        dns_setserver(0, NULL);
        dns_setserver(1, NULL);
    }
    memset(&g_netif, 0, sizeof(g_netif));
    __atomic_store_n(&g_netdev, selected, __ATOMIC_RELEASE);
    int status = xj380_attach_device(selected);
    if (status) printk("netserver: active interface setup failed: %d\n", status);
    else g_stack_ready = xj380_ipv4_ready();
    UNLOCK_TCPIP_CORE();
    return true;
}

static void netserver_thread(uint64_t arg)
{
    (void)arg;
    printk("netserver: worker started\n");

    while (g_netdev == NULL) {
        __atomic_store_n(&g_netdev, get_default_netdev(), __ATOMIC_RELEASE);
        if (g_netdev == NULL) {
            scheduler_sleep_ns(100000000ULL);
        }
    }

    printk("netserver: netdev ready, mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
           g_netdev->mac[0], g_netdev->mac[1], g_netdev->mac[2],
           g_netdev->mac[3], g_netdev->mac[4], g_netdev->mac[5]);

    int ret = xj380_setup_stack();
    if (ret != 0) {
        printk("netserver: init failed: %d\n", ret);
        return;
    }

    xnet_notify_readiness();
    int irq_status = -EAGAIN;
    struct pbuf *spare = NULL;
    while (true) {
        if (xj380_sync_device())
        {
            irq_status = -EAGAIN;
            xnet_notify_readiness();
        }
        if (irq_status == -EAGAIN)
        {
            irq_status = netdev_start_rx_irq(g_netdev);
            if (irq_status < 0 && irq_status != -EAGAIN)
                printk("netserver: RX interrupt unavailable (%d), using polling\n", irq_status);
        }
        const RxBatch batch = xj380_poll_input(spare);
        xj380_update_net_state();
        // TCP input can publish received bytes and free send space via ACKs.
        // Notify once per batch, after the stack has released its core lock.
        if (batch.received) xnet_notify_readiness();
        if (batch.exhausted)
            scheduler_yield();
        else
            netdev_wait_rx(g_netdev, batch.received);
    }
}

extern "C"
__attribute__((used)) __attribute__((visibility("default"))) int dlstart(void)
{
    return 0;
}

extern "C"
__attribute__((used)) __attribute__((visibility("default"))) int dlmain(void)
{
    if (!g_provider_registered) {
        int ret = socket_provider_register_with_options(&g_socket_provider, xj380_provider_setsockopt);
        if (ret < 0) {
            printk("netserver: provider register failed: %d\n", ret);
            return ret;
        }
        ret = xnet_register_provider(&native_provider);
        if (ret < 0) {
            printk("netserver: native provider register failed: %d\n", ret);
            return ret;
        }
        g_provider_registered = true;
    }

    if (g_worker_started) {
        printk("netserver: dlmain ignored, worker already started\n");
        return 0;
    }

    g_worker_started = true;
    size_t tid = create_kernel_thread((void *)netserver_thread, NULL, (char *)"netserver", NULL);
    return tid == 0 ? -EIO : 0;
}
