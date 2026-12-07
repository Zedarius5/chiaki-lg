#include "discover.h"
#include "app_log.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <chiaki/discoveryservice.h>

#define MAX_BROADCASTS 8

struct PsDiscovery {
    ChiakiDiscoveryService service;
    pthread_mutex_t mutex;
    char    want[16];          // MAC as 12 lowercase hex digits, or ""
    PsFound found;
    char    logged_ip[64];     // last address written to the log
};

// Keep only hex digits, lower-cased: "AA:bb-CC.." → "aabbcc..".
static void mac_hex(const char *in, char *out, size_t out_size)
{
    size_t n = 0;
    for (; in && *in && n + 1 < out_size; in++)
        if (isxdigit((unsigned char)*in))
            out[n++] = (char)tolower((unsigned char)*in);
    out[n] = '\0';
}

static void copy_str(char *dst, size_t size, const char *src)
{
    snprintf(dst, size, "%s", src ? src : "");
}

static void hosts_cb(ChiakiDiscoveryHost *hosts, size_t count, void *user)
{
    PsDiscovery *d = user;
    PsFound f;
    memset(&f, 0, sizeof(f));

    for (size_t i = 0; i < count; i++) {
        ChiakiDiscoveryHost *h = &hosts[i];
        char id[32];
        mac_hex(h->host_id, id, sizeof(id));
        bool ours = d->want[0] ? strcmp(id, d->want) == 0
                               : chiaki_discovery_host_is_ps5(h);
        if (ours && !f.found) {
            f.found   = true;
            f.by_mac  = d->want[0] != '\0';
            f.ready   = h->state == CHIAKI_DISCOVERY_HOST_STATE_READY;
            f.standby = h->state == CHIAKI_DISCOVERY_HOST_STATE_STANDBY;
            copy_str(f.ip, sizeof(f.ip), h->host_addr);
            copy_str(f.name, sizeof(f.name), h->host_name);
        } else {
            f.others++;
        }
    }

    pthread_mutex_lock(&d->mutex);
    d->found = f;
    bool changed = f.found && strcmp(d->logged_ip, f.ip) != 0;
    if (changed)
        copy_str(d->logged_ip, sizeof(d->logged_ip), f.ip);
    pthread_mutex_unlock(&d->mutex);

    if (changed)
        app_log_always("[DISCOVER] Found \"%s\" at %s (%s)%s\n", f.name, f.ip,
                       f.ready ? "awake" : f.standby ? "rest mode" : "state unknown",
                       f.others ? " - other consoles also answered" : "");
}

PsDiscovery *ps_discovery_start(ChiakiLog *log, const char *mac)
{
    PsDiscovery *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    pthread_mutex_init(&d->mutex, NULL);
    mac_hex(mac, d->want, sizeof(d->want));
    if (strlen(d->want) != 12)
        d->want[0] = '\0';   // not a usable MAC: take the first PS5

    // Broadcast to 255.255.255.255 and to each interface's own broadcast
    // address (some routers drop the former).
    struct sockaddr_storage bcast[MAX_BROADCASTS];
    size_t nb = 0;
    struct ifaddrs *ifs = NULL;
    if (getifaddrs(&ifs) == 0) {
        for (struct ifaddrs *i = ifs; i && nb < MAX_BROADCASTS; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
            if (!(i->ifa_flags & IFF_BROADCAST) || (i->ifa_flags & IFF_LOOPBACK)) continue;
            if (!(i->ifa_flags & IFF_UP) || !i->ifa_broadaddr) continue;
            memset(&bcast[nb], 0, sizeof(bcast[nb]));
            memcpy(&bcast[nb], i->ifa_broadaddr, sizeof(struct sockaddr_in));
            char a[INET_ADDRSTRLEN] = "?";
            inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_broadaddr)->sin_addr, a, sizeof(a));
            app_log_always("[DISCOVER] Broadcasting on %s (%s)\n", i->ifa_name, a);
            nb++;
        }
        freeifaddrs(ifs);
    }

    struct sockaddr_in all;
    memset(&all, 0, sizeof(all));
    all.sin_family = AF_INET;
    all.sin_addr.s_addr = 0xffffffff;
    struct sockaddr_storage send_addr;
    memset(&send_addr, 0, sizeof(send_addr));
    memcpy(&send_addr, &all, sizeof(all));

    ChiakiDiscoveryServiceOptions opt;
    memset(&opt, 0, sizeof(opt));
    opt.hosts_max        = 16;
    opt.host_drop_pings  = 6;      // forget a console after ~3 s of silence
    opt.ping_ms          = 500;
    opt.ping_initial_ms  = 0;
    opt.send_addr        = &send_addr;
    opt.send_addr_size   = sizeof(struct sockaddr_in);
    opt.broadcast_addrs  = nb ? bcast : NULL;
    opt.broadcast_num    = nb;
    opt.cb               = hosts_cb;
    opt.cb_user          = d;

    ChiakiErrorCode err = chiaki_discovery_service_init(&d->service, &opt, log);
    if (err != CHIAKI_ERR_SUCCESS) {
        app_log_always("[DISCOVER] Could not start discovery: %s\n", chiaki_error_string(err));
        pthread_mutex_destroy(&d->mutex);
        free(d);
        return NULL;
    }
    app_log_always("[DISCOVER] Looking for %s\n",
                   d->want[0] ? "the registered console (by MAC)" : "any PS5 (no MAC saved)");
    return d;
}

void ps_discovery_get(PsDiscovery *d, PsFound *out)
{
    if (!d) { memset(out, 0, sizeof(*out)); return; }
    pthread_mutex_lock(&d->mutex);
    *out = d->found;
    pthread_mutex_unlock(&d->mutex);
}

void ps_discovery_stop(PsDiscovery *d)
{
    if (!d) return;
    chiaki_discovery_service_fini(&d->service);
    pthread_mutex_destroy(&d->mutex);
    free(d);
}
