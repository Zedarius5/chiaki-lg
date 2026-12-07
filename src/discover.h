#pragma once

// Finds the PlayStation on the local network (chiaki-ng's discovery service:
// UDP broadcasts on the PS4 and PS5 discovery ports, every 500 ms), so the
// app still connects after the router hands the console a new IP address.

#include <stdbool.h>
#include <chiaki/log.h>

typedef struct {
    bool found;          // our console answered
    bool ready;          // awake ("ready"); false = rest mode / unknown
    bool standby;        // in rest mode
    char ip[64];
    char name[64];       // e.g. "Zedstation 5"
    int  others;         // other PlayStations that answered
    bool by_mac;         // matched the registered console's MAC (otherwise
                         // just the first PS5 that answered)
} PsFound;

typedef struct PsDiscovery PsDiscovery;

// Start looking.  `mac` is the registered console's MAC ("aa:bb:cc:dd:ee:ff",
// any case/separators); when empty, the first PS5 that answers is used.
// Returns NULL if discovery can't start (the caller then uses the saved IP).
PsDiscovery *ps_discovery_start(ChiakiLog *log, const char *mac);

// Latest result (safe to call any time from any thread).
void ps_discovery_get(PsDiscovery *d, PsFound *out);

void ps_discovery_stop(PsDiscovery *d);
