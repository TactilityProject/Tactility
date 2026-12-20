// SPDX-License-Identifier: Apache-2.0
#include <http/client.h>
#include <http/download.h>
#include <http/module.h>
#include <http/server.h>
#include <http/types.h>

#include <tactility/error.h>

#include <stddef.h>
#include <stdint.h>

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#include <lwip/sockets.h>
#include <lwip/ip_addr.h>
#include <lwip/mem.h>
#include <lwip/netdb.h>
#include <lwip/netif.h>
#include <lwip/pbuf.h>
#include <lwip/priv/tcpip_priv.h>
#include <lwip/sys.h>
#include <lwip/tcpip.h>
#include <lwip/timeouts.h>
#include <lwip/udp.h>
#include <esp_sntp.h>
#include <esp_crt_bundle.h>
#include <esp_netif.h>
#endif

#include <sys/select.h>
extern "C" {

static const ModuleSymbol SYMBOLS[] = {
    DEFINE_MODULE_SYMBOL(http_download_subscribe),
    DEFINE_MODULE_SYMBOL(http_download_unsubscribe),
    DEFINE_MODULE_SYMBOL(http_download_poll),
    DEFINE_MODULE_SYMBOL(http_download_start),
    DEFINE_MODULE_SYMBOL(http_download_start_with_config),
    DEFINE_MODULE_SYMBOL(http_download_cancel),
    DEFINE_MODULE_SYMBOL(http_download_get_received),
    DEFINE_MODULE_SYMBOL(http_client_config_init),
    DEFINE_MODULE_SYMBOL(http_client_alloc),
    DEFINE_MODULE_SYMBOL(http_client_alloc_with_config),
    DEFINE_MODULE_SYMBOL(http_client_free),
    DEFINE_MODULE_SYMBOL(http_client_set_header),
    DEFINE_MODULE_SYMBOL(http_client_remove_header),
    DEFINE_MODULE_SYMBOL(http_client_set_read_timeout),
    DEFINE_MODULE_SYMBOL(http_client_set_max_redirects),
    DEFINE_MODULE_SYMBOL(http_client_get_url),
    DEFINE_MODULE_SYMBOL(http_client_resume),
    DEFINE_MODULE_SYMBOL(http_client_set_timeout),
    DEFINE_MODULE_SYMBOL(http_client_set_certificate),
    DEFINE_MODULE_SYMBOL(http_client_open),
    DEFINE_MODULE_SYMBOL(http_client_send),
    DEFINE_MODULE_SYMBOL(http_client_get_status_code),
    DEFINE_MODULE_SYMBOL(http_client_get_content_length),
    DEFINE_MODULE_SYMBOL(http_client_get_header),
    DEFINE_MODULE_SYMBOL(http_client_read),
    DEFINE_MODULE_SYMBOL(http_client_get_failure),
    DEFINE_MODULE_SYMBOL(http_client_cancel),
    DEFINE_MODULE_SYMBOL(http_client_reset),
    DEFINE_MODULE_SYMBOL(http_client_close),
    DEFINE_MODULE_SYMBOL(http_client_disconnect),
    DEFINE_MODULE_SYMBOL(http_server_alloc),
    DEFINE_MODULE_SYMBOL(http_server_free),
    DEFINE_MODULE_SYMBOL(http_server_start),
    DEFINE_MODULE_SYMBOL(http_server_stop),
    DEFINE_MODULE_SYMBOL(http_server_is_started),
    DEFINE_MODULE_SYMBOL(http_server_get_port),
    DEFINE_MODULE_SYMBOL(http_server_request_get_method),
    DEFINE_MODULE_SYMBOL(http_server_request_get_query),
    DEFINE_MODULE_SYMBOL(http_server_request_get_header),
    DEFINE_MODULE_SYMBOL(http_server_request_get_content_length),
    DEFINE_MODULE_SYMBOL(http_server_request_receive),
    DEFINE_MODULE_SYMBOL(http_server_request_set_status),
    DEFINE_MODULE_SYMBOL(http_server_request_set_content_type),
    DEFINE_MODULE_SYMBOL(http_server_request_send),
    DEFINE_MODULE_SYMBOL(http_server_request_send_string),
    DEFINE_MODULE_SYMBOL(http_server_request_send_error),
    DEFINE_MODULE_SYMBOL(http_server_request_get_uri),
    DEFINE_MODULE_SYMBOL(http_server_request_set_header),
    DEFINE_MODULE_SYMBOL(http_server_request_send_chunk_start),
    DEFINE_MODULE_SYMBOL(http_server_request_send_chunk),
    DEFINE_MODULE_SYMBOL(http_server_request_send_chunk_end),
    // types
    DEFINE_MODULE_SYMBOL(http_method_to_string),
    DEFINE_MODULE_SYMBOL(http_method_from_string),
    DEFINE_MODULE_SYMBOL(status_code_to_string),
    // posix
    DEFINE_MODULE_SYMBOL(select),
#ifdef ESP_PLATFORM
    // esp_netif.h
    DEFINE_MODULE_SYMBOL(esp_netif_get_ip_info),
    DEFINE_MODULE_SYMBOL(esp_netif_get_handle_from_ifkey),
    DEFINE_MODULE_SYMBOL(esp_netif_get_default_netif),
    DEFINE_MODULE_SYMBOL(esp_netif_find_if),
    DEFINE_MODULE_SYMBOL(esp_netif_get_flags),
    DEFINE_MODULE_SYMBOL(esp_netif_get_ifkey),
    DEFINE_MODULE_SYMBOL(esp_netif_is_netif_up),
    // esp_crt_bundle.h
    DEFINE_MODULE_SYMBOL(esp_crt_bundle_attach),
    // lwip/sockets.h
    DEFINE_MODULE_SYMBOL(lwip_setsockopt),
    DEFINE_MODULE_SYMBOL(lwip_socket),
    DEFINE_MODULE_SYMBOL(lwip_recv),
    DEFINE_MODULE_SYMBOL(lwip_getpeername),
    DEFINE_MODULE_SYMBOL(lwip_bind),
    DEFINE_MODULE_SYMBOL(lwip_listen),
    DEFINE_MODULE_SYMBOL(lwip_close),
    DEFINE_MODULE_SYMBOL(lwip_accept),
    DEFINE_MODULE_SYMBOL(lwip_getsockname),
    DEFINE_MODULE_SYMBOL(lwip_send),
    DEFINE_MODULE_SYMBOL(lwip_connect),
    DEFINE_MODULE_SYMBOL(lwip_select),
    DEFINE_MODULE_SYMBOL(lwip_gethostbyname),
    DEFINE_MODULE_SYMBOL(lwip_recvfrom),
    DEFINE_MODULE_SYMBOL(lwip_sendto),
    DEFINE_MODULE_SYMBOL(lwip_shutdown),
    DEFINE_MODULE_SYMBOL(lwip_inet_pton),
    DEFINE_MODULE_SYMBOL(lwip_inet_ntop),
    // lwip/netdb.h
    DEFINE_MODULE_SYMBOL(lwip_getaddrinfo),
    DEFINE_MODULE_SYMBOL(lwip_freeaddrinfo),
    // lwip/def.h
    DEFINE_MODULE_SYMBOL(lwip_htonl),
    DEFINE_MODULE_SYMBOL(lwip_htons),
    DEFINE_MODULE_SYMBOL(ipaddr_addr),
    // lwip/ip_addr.h
#if LWIP_IPV4 && LWIP_IPV6
    DEFINE_MODULE_SYMBOL(ipaddr_ntoa),
#endif
#if LWIP_IPV4
    DEFINE_MODULE_SYMBOL(ip_addr_any),
#endif
#if LWIP_IPV6
    DEFINE_MODULE_SYMBOL(ip6addr_aton),
#endif
    // lwip/mem.h
    DEFINE_MODULE_SYMBOL(mem_malloc),
    DEFINE_MODULE_SYMBOL(mem_calloc),
    DEFINE_MODULE_SYMBOL(mem_free),
    // lwip/netif.h
    DEFINE_MODULE_SYMBOL(netif_list),
    DEFINE_MODULE_SYMBOL(netif_remove),
    DEFINE_MODULE_SYMBOL(netif_set_up),
    DEFINE_MODULE_SYMBOL(netif_set_down),
    DEFINE_MODULE_SYMBOL(netif_set_link_up),
    DEFINE_MODULE_SYMBOL(netif_set_link_down),
    // lwip/pbuf.h
    DEFINE_MODULE_SYMBOL(pbuf_alloc),
    DEFINE_MODULE_SYMBOL(pbuf_free),
    DEFINE_MODULE_SYMBOL(pbuf_take),
    DEFINE_MODULE_SYMBOL(pbuf_copy_partial),
    // lwip/sys.h
    DEFINE_MODULE_SYMBOL(sys_now),
    DEFINE_MODULE_SYMBOL(sys_thread_tcpip),
    // lwip/timeouts.h
    DEFINE_MODULE_SYMBOL(sys_timeout),
    DEFINE_MODULE_SYMBOL(sys_untimeout),
    // lwip/tcpip.h
    DEFINE_MODULE_SYMBOL(tcpip_api_call),
    DEFINE_MODULE_SYMBOL(tcpip_callback),
    DEFINE_MODULE_SYMBOL(tcpip_try_callback),
    DEFINE_MODULE_SYMBOL(tcpip_input),
    // lwip/udp.h
    DEFINE_MODULE_SYMBOL(udp_new),
    DEFINE_MODULE_SYMBOL(udp_remove),
    DEFINE_MODULE_SYMBOL(udp_bind),
    DEFINE_MODULE_SYMBOL(udp_bind_netif),
    DEFINE_MODULE_SYMBOL(udp_recv),
    DEFINE_MODULE_SYMBOL(udp_sendto),
    // esp_sntp.h
    DEFINE_MODULE_SYMBOL(sntp_get_sync_status),
#endif
    MODULE_SYMBOL_TERMINATOR,
};

Module http_module = {
    .name = "http",
    .start = nullptr,
    .stop = nullptr,
    .drivers = nullptr,
    .symbols = SYMBOLS,
    .internal = nullptr,
};

}
