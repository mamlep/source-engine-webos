#!/bin/sh
# App entry point (appinfo "main"). The app manager starts this inside the devmode jail (unprivileged uid, chroot).
# If the game data is reachable from here (USB drive, internal storage) or we are root, run the engine directly.
# Otherwise, on a rooted TV, ask the Homebrew Channel root service to start it outside the jail (rootrun.sh), and stay
# alive while it runs so the app manager keeps the app open; rootrun.sh closes the game when this process is killed.
# Without that service the engine runs here anyway and reports missing data (log + toast).
APPDIR=$(dirname "$(readlink -f "$0")")
cd "$APPDIR"
exec 2>"/tmp/portal-stub-$(id -u).log"
# the app manager passes a literal '$LD_PRELOAD' that makes every command complain
unset LD_PRELOAD

have_local_data() {
	# same places as the launcher (launcher_main/main.cpp)
	for d in /tmp/usb/*/*/portal-webos /tmp/usb/*/*/Portal /tmp/usb/*/* /media/developer/portal-webos /media/internal/portal-webos \
		"${HOME:-/nonexistent}/portal-webos" "$APPDIR/data"; do
		[ -f "$d/portal/gameinfo.txt" ] && return 0
	done
	return 1
}

# hl2_launcher hands off to this script when it is jailed without data; don't bounce back
export PORTAL_STUB=1

if [ "$(id -u)" = 0 ] || have_local_data; then
	exec ./hl2_launcher "$@"
fi

PIDFILE=/tmp/portal-webos.pid
# the newest stub owns the game: rootrun.sh's watcher closes the game when the stub named here is gone
echo $$ > /tmp/portal-webos.stub
# launched again while the game runs (back from Home, or the icon again): keep that game and follow it. A restart
# would race the app manager, which ends the old stub, and with it the old watcher's game, and then this stub too.
PID=$(cat "$PIDFILE" 2>/dev/null)
if [ -n "$PID" ] && grep -q hl2_launcher "/proc/$PID/comm" 2>/dev/null; then
	while [ -d "/proc/$PID" ]; do sleep 4; done
	exit 0
fi
rm -f "$PIDFILE" 2>/dev/null
CMD="setsid $APPDIR/rootrun.sh $$ </dev/null >>/tmp/portal-rootrun.log 2>&1 &"
# "luna-send -n 1" exits silently without a reply on some boots; "-i" (interactive) always
# works, so run it in the background and stop it once the reply is in.
OUT=/tmp/portal-hb-$$.out
luna-send-pub -i luna://org.webosbrew.hbchannel.service/exec "{\"command\":\"$CMD\"}" >"$OUT" 2>&1 &
LS=$!
i=0
while ! grep -q returnValue "$OUT" 2>/dev/null && [ $i -lt 10 ]; do sleep 1; i=$((i + 1)); done
kill $LS 2>/dev/null
REPLY=$(cat "$OUT" 2>/dev/null)
rm -f "$OUT"
echo "hbchannel exec: $REPLY" >&2
if ! echo "$REPLY" | grep -q '"returnValue": *true'; then
	# no root service: try in the jail anyway (the launcher logs to /tmp/portal-webos.log)
	exec ./hl2_launcher "$@"
fi

# wait for the engine to start, then for it to exit
i=0
while [ ! -s "$PIDFILE" ] && [ $i -lt 30 ]; do sleep 1; i=$((i + 1)); done
PID=$(cat "$PIDFILE" 2>/dev/null)
[ -n "$PID" ] || exit 1
# every "sleep" is a process start, which can hold a core for a few milliseconds: poll slowly (the only cost is
# noticing the engine's exit up to 4 s later)
while [ -d "/proc/$PID" ]; do sleep 4; done
