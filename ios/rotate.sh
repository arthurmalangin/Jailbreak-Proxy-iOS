#!/bin/sh
# IP rotation via airplane mode on rootless jailbroken iOS.
# Uses the AirplaneToggle tweak (airplane-ctl) injected into SpringBoard.
#
# FAST BY DESIGN: we only cycle airplane mode. We do NOT poll for the new IP
# here (that would delay tearing the tunnel down). The agent drops the tunnel as
# soon as this script returns, then its reconnect loop (every 2s) waits for the
# cellular link to come back. Minimal downtime.
export PATH="/var/jb/usr/bin:/var/jb/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin"

airplane-ctl on
sleep 4
airplane-ctl off

echo "rotated"
