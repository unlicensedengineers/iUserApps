// netcfg: show or change the network interface configuration.
//
//   netcfg                                  show it
//   netcfg dhcp                             drop the address, get a new lease
//   netcfg renew                            renew the current lease
//   netcfg static ADDR/PREFIX [GW [DNS...]] set an address by hand (DHCP off)
//   netcfg down                             no address
//   netcfg dns ADDR... | auto               use these name servers, also after a
//                                           restart (/network.cfg), or DHCP's
// Changing it needs root. dhcp, renew and static wait (up to -w seconds,
// default 10) until the kernel reports the new configuration.
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "instantos_net.h"

static int get_config(struct net_config* c, uint64_t known, long timeout_ms) {
    memset(c, 0, sizeof(*c));
    long r = instantos_syscall(INSTANTOS_SYS_NET_GET_CONFIG, (long)c, (long)known, timeout_ms);
    if (r < 0) {
        fprintf(stderr, "netcfg: NetGetConfig: %s\n", strerror((int)-r));
        return -1;
    }
    return 0;
}

static const char* ip(uint32_t a, char* buf) {
    inet_ntop(AF_INET, &a, buf, INET_ADDRSTRLEN);
    return buf;
}

static int prefix_length(uint32_t mask_net) {
    uint32_t m = ntohl(mask_net);
    int n = 0;
    while (m & 0x80000000u) {
        n++;
        m <<= 1;
    }
    return n;
}

static const char kConfigFile[] = "/network.cfg";

// The name servers programs use now: those of /etc/resolv.conf.
static int resolver_servers(char out[][INET_ADDRSTRLEN], int max) {
    FILE* f = fopen("/etc/resolv.conf", "r");
    char line[128];
    int n = 0;
    while (f && n < max && fgets(line, sizeof(line), f)) {
        if (sscanf(line, "nameserver %15s", out[n]) == 1) n++;
    }
    if (f) fclose(f);
    return n;
}

// /etc/resolv.conf with these name servers, keeping its other lines.
static int write_resolver(char* const* servers, int count) {
    char rest[512] = "", line[128];
    FILE* f = fopen("/etc/resolv.conf", "r");
    while (f && fgets(line, sizeof(line), f)) {
        if (strncmp(line, "nameserver", 10) != 0 && strlen(rest) + strlen(line) < sizeof(rest)) strcat(rest, line);
    }
    if (f) fclose(f);
    f = fopen("/etc/resolv.conf", "w");
    if (!f) {
        perror("netcfg: /etc/resolv.conf");
        return -1;
    }
    fputs(rest, f);
    for (int i = 0; i < count; i++) fprintf(f, "nameserver %s\n", servers[i]);
    return fclose(f) == 0 ? 0 : -1;
}

static int set_dns(int count, char** servers) {
    struct net_config c;
    char names[NET_CONFIG_MAX_DNS][INET_ADDRSTRLEN];
    char* list[NET_CONFIG_MAX_DNS];
    if (count == 1 && strcmp(servers[0], "auto") == 0) {
        if (remove(kConfigFile) != 0 && errno != ENOENT) perror("netcfg: /network.cfg");
        if (get_config(&c, 0, 0) != 0) return -1;
        int n = 0;
        for (uint32_t i = 0; i < c.dns_count && i < NET_CONFIG_MAX_DNS; i++, n++) {
            inet_ntop(AF_INET, &c.dns[i], names[n], INET_ADDRSTRLEN);
            list[n] = names[n];
        }
        return write_resolver(list, n);
    }
    if (count > NET_CONFIG_MAX_DNS) {
        fprintf(stderr, "netcfg: at most %d name servers\n", (int)NET_CONFIG_MAX_DNS);
        return -1;
    }
    for (int i = 0; i < count; i++) {
        struct in_addr a;
        if (inet_pton(AF_INET, servers[i], &a) != 1) {
            fprintf(stderr, "netcfg: %s is not an IPv4 address\n", servers[i]);
            return -1;
        }
    }
    FILE* f = fopen(kConfigFile, "w");
    if (f) {
        fputs("dns", f);
        for (int i = 0; i < count; i++) fprintf(f, " %s", servers[i]);
        fputs("\n", f);
        if (fclose(f) != 0) f = NULL;
    }
    if (!f) fprintf(stderr, "netcfg: cannot keep it in %s (%s): set until the restart only\n", kConfigFile, strerror(errno));
    return write_resolver(servers, count);
}

/* SIOCETHTOOL, as Linux's ethtool asks it (uapi <linux/ethtool.h> layouts). */
#define SIOCETHTOOL_REQ 0x8946
struct et_drvinfo {
    unsigned int cmd;
    char driver[32], version[32], fw_version[32], bus_info[32], erom_version[32];
    char reserved2[12];
    unsigned int n_priv_flags, n_stats, testinfo_len, eedump_len, regdump_len;
};
struct et_link_settings {
    unsigned int cmd, speed;
    unsigned char duplex, port, phy_address, autoneg, mdio_support, eth_tp_mdix, eth_tp_mdix_ctrl;
    signed char link_mode_masks_nwords;
    unsigned char rest[32];
    unsigned int masks[3 * 127];
};

static int ethtool(int s, const char* ifname, void* cmd) {
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);
    ifr.ifr_data = (char*)cmd;
    return ioctl(s, SIOCETHTOOL_REQ, &ifr);
}

/* The driver's name and the link's speed and duplex, where it says them. */
static void show_link(const char* ifname, int link_up) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return;
    struct et_drvinfo d;
    memset(&d, 0, sizeof(d));
    d.cmd = 0x03;   /* ETHTOOL_GDRVINFO */
    if (ethtool(s, ifname, &d) == 0) {
        printf("  driver   %s", d.driver);
        if (d.version[0]) printf(" %s", d.version);
        if (d.bus_info[0]) printf(" (%s)", d.bus_info);
        if (d.fw_version[0]) printf(", firmware %s", d.fw_version);
        printf("\n");
    }
    static struct et_link_settings l;
    memset(&l, 0, sizeof(l));
    l.cmd = 0x4c;   /* ETHTOOL_GLINKSETTINGS: first asks how long the masks are */
    if (ethtool(s, ifname, &l) == 0 && l.link_mode_masks_nwords < 0) {
        signed char n = (signed char)-l.link_mode_masks_nwords;
        memset(&l, 0, sizeof(l));
        l.cmd = 0x4c;
        l.link_mode_masks_nwords = n;
        if (ethtool(s, ifname, &l) == 0 && l.link_mode_masks_nwords == n) {
            if (link_up && l.speed != 0xffffffffu && l.speed != 0)
                printf("  speed    %u Mb/s, %s duplex%s\n", l.speed,
                       l.duplex == 1 ? "full" : l.duplex == 0 ? "half" : "unknown",
                       l.autoneg ? ", negotiated" : "");
            else
                printf("  speed    none (no link)\n");
            close(s);
            return;
        }
    }
    printf("  speed    unknown (the driver does not say)\n");
    close(s);
}

static void show(void) {
    struct net_config c;
    if (get_config(&c, 0, 0) != 0) exit(1);
    unsigned char mac[6] = { 0 };
    long have_nic = instantos_syscall(INSTANTOS_SYS_NET_GET_MAC, (long)mac, 0, 0);
    long link = instantos_syscall(INSTANTOS_SYS_NET_LINK_STATUS, 0, 0, 0);
    char a[INET_ADDRSTRLEN];
    c.device[sizeof(c.device) - 1] = '\0';
    printf("eth0: %s, link %s\n", have_nic != 0 ? "no NIC" : c.device[0] ? c.device : "present",
           link == 1 ? "up" : "down");
    if (have_nic == 0) {
        printf("  ether    %02x:%02x:%02x:%02x:%02x:%02x\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        show_link("eth0", link == 1);
    }
    if (!(c.flags & NET_CONFIG_UP)) {
        printf("  inet     none (%s)\n", "no address: waiting for DHCP or down");
        return;
    }
    printf("  inet     %s/%d (%s)\n", ip(c.address, a), prefix_length(c.netmask),
           (c.flags & NET_CONFIG_DHCP) ? "dhcp" : "static");
    printf("  netmask  %s\n", ip(c.netmask, a));
    printf("  gateway  %s\n", c.gateway ? ip(c.gateway, a) : "none");
    char servers[NET_CONFIG_MAX_DNS][INET_ADDRSTRLEN];
    int count = resolver_servers(servers, NET_CONFIG_MAX_DNS);
    for (int i = 0; i < count; i++) {
        printf("  dns      %s\n", servers[i]);
    }
    if (count == 0) {
        for (uint32_t i = 0; i < c.dns_count && i < NET_CONFIG_MAX_DNS; i++) {
            printf("  dns      %s\n", ip(c.dns[i], a));
        }
    }
    if (c.ntp_server) {
        printf("  ntp      %s\n", ip(c.ntp_server, a));
    }
    if (c.domain[0]) {
        printf("  domain   %.*s\n", NET_CONFIG_DOMAIN_SIZE, c.domain);
    }
    if (c.flags & NET_CONFIG_DHCP) {
        printf("  server   %s\n", ip(c.dhcp_server, a));
        if (c.lease_seconds == 0xFFFFFFFFu) {
            printf("  lease    infinite\n");
        } else {
            printf("  lease    %u s, %u s left\n", c.lease_seconds, c.lease_remaining);
        }
    }
}

static int set_config(struct net_config* c, int mode) {
    long r = instantos_syscall(INSTANTOS_SYS_NET_SET_CONFIG, (long)c, mode, 0);
    if (r < 0) {
        fprintf(stderr, "netcfg: %s\n", r == -EACCES ? "permission denied (root only)" : strerror((int)-r));
        return -1;
    }
    return 0;
}

// Wait until the configuration moves past `generation` and matches `want`
// (flags), up to `seconds`.
static int wait_for(uint64_t generation, uint32_t want, double seconds) {
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    struct net_config c;
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &t);
        long left = (long)(seconds * 1000) - ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000);
        if (left <= 0) {
            fprintf(stderr, "netcfg: no answer within %.0f s\n", seconds);
            return -1;
        }
        if (get_config(&c, generation, left) != 0) return -1;
        if (c.generation != generation) {
            generation = c.generation;
            if (c.flags == want) return 0;
        }
    }
}

static void usage(void) {
    fprintf(stderr,
            "usage: netcfg [-w seconds] [dhcp | renew | down | static ADDR/PREFIX [GATEWAY [DNS...]]]\n"
            "       netcfg dns ADDR... | auto\n");
    exit(2);
}

int main(int argc, char** argv) {
    double wait = 10;
    int i = 1;
    if (i + 1 < argc && strcmp(argv[i], "-w") == 0) {
        wait = strtod(argv[i + 1], NULL);
        i += 2;
    }
    if (i >= argc) {
        show();
        return 0;
    }
    const char* cmd = argv[i++];
    struct net_config before;
    if (get_config(&before, 0, 0) != 0) return 1;

    if (strcmp(cmd, "dhcp") == 0 && i == argc) {
        if (set_config(NULL, NET_CONFIG_DHCP_START) != 0) return 1;
        if (wait_for(before.generation, NET_CONFIG_UP | NET_CONFIG_DHCP, wait) != 0) return 1;
    } else if (strcmp(cmd, "renew") == 0 && i == argc) {
        if (!(before.flags & NET_CONFIG_DHCP)) {
            fprintf(stderr, "netcfg: no DHCP lease to renew\n");
            return 1;
        }
        if (set_config(NULL, NET_CONFIG_DHCP_RENEW) != 0) return 1;
        if (wait_for(before.generation, NET_CONFIG_UP | NET_CONFIG_DHCP, wait) != 0) return 1;
    } else if (strcmp(cmd, "down") == 0 && i == argc) {
        if (set_config(NULL, NET_CONFIG_DOWN) != 0) return 1;
    } else if (strcmp(cmd, "dns") == 0 && i < argc) {
        if (set_dns(argc - i, argv + i) != 0) return 1;
    } else if (strcmp(cmd, "static") == 0 && i < argc) {
        struct net_config c;
        memset(&c, 0, sizeof(c));
        char addr[32];
        snprintf(addr, sizeof(addr), "%s", argv[i++]);
        int prefix = 24;
        char* slash = strchr(addr, '/');
        if (slash) {
            *slash = 0;
            prefix = atoi(slash + 1);
        }
        if (inet_pton(AF_INET, addr, &c.address) != 1 || prefix < 1 || prefix > 32) usage();
        c.netmask = htonl(prefix == 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> prefix));
        if (i < argc && inet_pton(AF_INET, argv[i++], &c.gateway) != 1) usage();
        while (i < argc) {
            if (c.dns_count == NET_CONFIG_MAX_DNS || inet_pton(AF_INET, argv[i++], &c.dns[c.dns_count]) != 1) usage();
            c.dns_count++;
        }
        if (set_config(&c, NET_CONFIG_STATIC) != 0) return 1;
    } else {
        usage();
    }
    show();
    return 0;
}
