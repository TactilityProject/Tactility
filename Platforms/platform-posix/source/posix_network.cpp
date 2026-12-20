// SPDX-License-Identifier: Apache-2.0
#include <tactility/network.h>

#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>

namespace {

/** IPv6 link-local addresses (fe80::/10) exist on every interface that is up, also without a network */
bool is_routable_address(const sockaddr* address) {
    if (address->sa_family == AF_INET) {
        return true;
    }
    if (address->sa_family == AF_INET6) {
        const auto* ipv6 = &reinterpret_cast<const sockaddr_in6*>(address)->sin6_addr;
        return !IN6_IS_ADDR_LINKLOCAL(ipv6);
    }
    return false;
}

/** The host has a network interface other than loopback that is up and has an address */
bool is_host_connected() {
    ifaddrs* interfaces = nullptr;
    if (getifaddrs(&interfaces) != 0) {
        return false;
    }
    bool connected = false;
    for (const ifaddrs* interface = interfaces; interface != nullptr && !connected; interface = interface->ifa_next) {
        const unsigned int flags = interface->ifa_flags;
        connected = interface->ifa_addr != nullptr &&
            (flags & IFF_UP) != 0 &&
            (flags & IFF_RUNNING) != 0 &&
            (flags & IFF_LOOPBACK) == 0 &&
            is_routable_address(interface->ifa_addr);
    }
    freeifaddrs(interfaces);
    return connected;
}

} // namespace

void platform_posix_start_network() {
    network_set_host_check(is_host_connected);
}

void platform_posix_stop_network() {
    network_set_host_check(nullptr);
}
