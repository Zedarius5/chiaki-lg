#!/bin/bash
# Find the LG TV on the local network and point the ares device at it.
#
# The TV is recognised by its SSH host key (Developer Mode, port 9922), not
# just by an open port, so another device can't take its place.  The key is
# remembered in tv-backup/tv_hostkey (local only) the first time.
#
# Usage: tools/find-tv.sh [ares-device-name]     (default: lgtv)
set -u
DEVICE="${1:-lgtv}"
PORT=9922
REPO="$(cd "$(dirname "$0")/.." && pwd)"
KEYFILE="$REPO/tv-backup/tv_hostkey"

current_ip() {
    ares-setup-device --list 2>/dev/null |
        awk -v d="$DEVICE" '$1 == d { split($2, a, "@"); split(a[2], b, ":"); print b[1] }'
}
host_key() {   # "<type> <base64>" of the RSA key a host offers on $PORT
    ssh-keyscan -T 2 -p "$PORT" -t rsa "$1" 2>/dev/null | awk '!/^#/ { print $2, $3; exit }'
}

OLD_IP="$(current_ip)"
mkdir -p "$REPO/tv-backup"

# Reference key: saved file, else the known_hosts entry for the current IP.
REF=""
[ -s "$KEYFILE" ] && REF="$(cat "$KEYFILE")"
if [ -z "$REF" ] && [ -n "$OLD_IP" ]; then
    REF="$(ssh-keygen -F "[$OLD_IP]:$PORT" 2>/dev/null | awk '!/^#/ { print $2, $3; exit }')"
    [ -n "$REF" ] && { echo "$REF" > "$KEYFILE"; chmod 600 "$KEYFILE"; }
fi

# Quick path: still at the same address?
if [ -n "$OLD_IP" ] && [ -n "$REF" ] && [ "$(host_key "$OLD_IP")" = "$REF" ]; then
    echo "TV is still at $OLD_IP"
    exit 0
fi

# Scan the Mac's own /24 for port 9922.
IFACE="$(route -n get default 2>/dev/null | awk '/interface:/ { print $2 }')"
MY_IP="$(ipconfig getifaddr "${IFACE:-en0}" 2>/dev/null)"
if [ -z "$MY_IP" ]; then echo "Can't tell this Mac's network address" >&2; exit 1; fi
NET="${MY_IP%.*}"
echo "Scanning $NET.0/24 for the TV (port $PORT)..."
CANDIDATES="$(for i in $(seq 1 254); do
    ( nc -z -G 1 "$NET.$i" "$PORT" >/dev/null 2>&1 && echo "$NET.$i" ) &
done; wait)"

FOUND=""
for ip in $CANDIDATES; do
    key="$(host_key "$ip")"
    if [ -n "$REF" ]; then
        [ "$key" = "$REF" ] && { FOUND="$ip"; break; }
        echo "  $ip has port $PORT open but a different host key - skipped"
    else
        [ -n "$FOUND" ] && { echo "Several devices answer on port $PORT and no TV key is saved yet:" $CANDIDATES >&2; exit 1; }
        FOUND="$ip"
    fi
done

if [ -z "$FOUND" ]; then
    echo "TV not found. Is it on, with Developer Mode's Key Server / SSH running?" >&2
    exit 1
fi
if [ -z "$REF" ]; then
    echo "No saved TV key - trusting the only device on port $PORT: $FOUND"
    host_key "$FOUND" > "$KEYFILE"; chmod 600 "$KEYFILE"
fi

echo "TV found at $FOUND${OLD_IP:+ (was $OLD_IP)}"
if [ "$FOUND" != "$OLD_IP" ]; then
    ares-setup-device --modify "$DEVICE" --info "host=$FOUND" >/dev/null && echo "ares device '$DEVICE' updated"
    # Let ssh accept the same, verified key at the new address.
    if ! ssh-keygen -F "[$FOUND]:$PORT" >/dev/null 2>&1; then
        echo "[$FOUND]:$PORT $(cat "$KEYFILE")" >> "$HOME/.ssh/known_hosts"
    fi
fi
