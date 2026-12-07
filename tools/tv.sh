#!/bin/sh
# Run a command on the TV over ssh (needs: ssh-add ~/.ssh/lgtv_webos).
# The address comes from the ares device (tools/find-tv.sh keeps it current).
DEVICE="${TV_DEVICE:-lgtv}"
IP="$(ares-setup-device --list 2>/dev/null |
      awk -v d="$DEVICE" '$1 == d { split($2, a, "@"); split(a[2], b, ":"); print b[1] }')"
[ -n "$IP" ] || { echo "No ares device '$DEVICE'" >&2; exit 1; }
exec ssh -o BatchMode=yes -o ConnectTimeout=5 -o HostKeyAlgorithms=+ssh-rsa \
    -o PubkeyAcceptedAlgorithms=+ssh-rsa -p 9922 "prisoner@$IP" "$@"
