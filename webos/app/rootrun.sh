#!/bin/sh
# Runs as root outside the jail (started by portal.sh through the Homebrew Channel service).
# usage: rootrun.sh <pid of the jailed portal.sh>
STUB=$1
APPDIR=$(dirname "$(readlink -f "$0")")
PIDFILE=/tmp/portal-webos.pid
export PATH=/usr/sbin:/usr/bin:/sbin:/bin

# game data: root's home or a folder in it (e.g. a network mount), then the places the launcher searches (launcher_main/main.cpp)
if [ -z "$PORTAL_DATA" ]; then
	for d in /home/root/portal-webos /home/root/*/portal-webos /tmp/usb/*/*/portal-webos /tmp/usb/*/*/Portal /tmp/usb/*/* \
		/media/developer/portal-webos /media/internal/portal-webos "$APPDIR/data"; do
		if [ -f "$d/portal/gameinfo.txt" ]; then PORTAL_DATA=$d; break; fi
	done
fi
export PORTAL_DATA
export APPID=org.sourceengine.portal XDG_RUNTIME_DIR=/tmp/xdg HOME=/home/root
# let SDL register with the app manager: without it a second tap on the app icon (after Home)
# sends a relaunch event nobody answers and the window never returns to the front
export SDL_WEBOS_REGISTER_APP=true
# optional environment overrides (WEBOS_* test switches)
[ -n "$PORTAL_DATA" ] && [ -f "$PORTAL_DATA/webos-env.sh" ] && . "$PORTAL_DATA/webos-env.sh"
[ -n "$WEBOS_ROOTRUN_TRACE" ] && set -x	# debugging: command trace into /tmp/portal-rootrun.log

# free memory: ask the app manager to close other card apps (same as closing them from the TV's app list), so the
# game does not page in mid-frame. WEBOS_KEEP_APPS=1 in webos-env.sh leaves them alone.
close_apps() {
	luna-send -i luna://com.webos.applicationManager/running '{}' > /tmp/portal-running.out 2>&1 &
	LP=$!; sleep 1; kill $LP 2>/dev/null
	for a in $(tr '{' '\n' < /tmp/portal-running.out | grep '"defaultWindowType":"card"' | sed 's/.*"id":"\([^"]*\)".*/\1/'); do
		case "$a" in
			org.sourceengine.portal|com.webos.app.hdmi*|com.webos.app.livetv|airplay) ;;
			*)
				luna-send -i luna://com.webos.applicationManager/closeByAppId '{"id":"'"$a"'"}' > /dev/null 2>&1 &
				LP=$!; sleep 1; kill $LP 2>/dev/null
				echo "closed background app $a" ;;
		esac
	done
}
[ -z "$WEBOS_KEEP_APPS" ] && close_apps

# only one engine at a time
echo "$(date +%T) rootrun $$ (stub $1) start, running engines: $(pidof hl2_launcher)"
for p in $(pidof hl2_launcher); do kill -9 "$p"; done
# wait until it is gone: a new engine started while the old one still holds its single-instance lock exits at once
i=0; while pidof hl2_launcher > /dev/null && [ $i -lt 5 ]; do sleep 1; i=$((i + 1)); done

cd "$APPDIR"
./hl2_launcher </dev/null >/tmp/portal-run.out 2>&1 &
GAME=$!
echo "$GAME" > "$PIDFILE"

# after a cold boot the TV preloads Netflix/YouTube a little later than the first launch: look again twice
if [ -z "$WEBOS_KEEP_APPS" ]; then
	(
		for w in 60 120; do
			n=0; while [ $n -lt $w ] && [ -d "/proc/$GAME" ]; do sleep 5; n=$((n+5)); done
			[ -d "/proc/$GAME" ] && close_apps
		done
	) > /dev/null 2>&1 &
fi

# the engine re-execs itself in place, so the pid stays valid for its whole life.
# Watcher: when the app manager closes the app (kills the current portal.sh), close the engine too.
if [ -n "$STUB" ]; then
	(
		while [ -d "/proc/$GAME" ]; do
			S=$(cat /tmp/portal-webos.stub 2>/dev/null); [ -n "$S" ] || S=$STUB	# a relaunch hands the game to a new stub
			if [ ! -d "/proc/$S" ]; then
				kill "$GAME" 2>/dev/null
				sleep 3
				kill -9 "$GAME" 2>/dev/null
				break
			fi
			sleep 4	# not 1: each "sleep" is a process start that can take a core for milliseconds
		done
	) &
fi
# Core layout while the game runs (4+ cores only). The engine gives its main, render and GL threads a core each
# (cores 1-3); the kernel's unbound workers and LG's compositor, which otherwise interrupt them about a thousand
# times a second each, are kept on core 0 while the game runs and handed back afterwards (lost frames in the
# heaviest scene ~0.3 -> ~0.1 per second). Runtime state only; a reboot restores it too.
# WEBOS_SYS_AFFINITY=0 in webos-env.sh leaves the system untouched.
WQ=/sys/devices/virtual/workqueue/cpumask
NCPU=$(grep -c ^processor /proc/cpuinfo)
ALLCPU=$(printf %x $(( (1 << NCPU) - 1 )))	# mask of every core (f on 4 cores)
sys_affinity() {	# $1 = cpu mask for the compositor's threads, $2 = mask for unbound kernel workers
	for p in $(pidof surface-manager); do
		for t in /proc/$p/task/*; do taskset -p "$1" "${t##*/}" > /dev/null 2>&1; done
	done
	[ -w "$WQ" ] && echo "$2" > "$WQ" 2>/dev/null
}
SYSAFF=0
if [ "${WEBOS_SYS_AFFINITY:-1}" != 0 ] && [ "$NCPU" -ge 4 ]; then
	WQ_OLD=$(cat "$WQ" 2>/dev/null); [ -n "$WQ_OLD" ] || WQ_OLD=$ALLCPU
	sys_affinity 1 1
	SYSAFF=1
	echo "system core layout: compositor and kernel workers on core 0 (was $WQ_OLD)"
fi
# Scheduler while the game runs. With a 100 Hz tick and the default sched_latency, a waking system task gets a head
# start of half of sched_latency and can hold a core (the compositor's or the game's) for up to 10 ms. A short
# sched_latency removes the head start, and nice -10 lets the compositor take its core back the moment it wakes (the
# engine does the same for its own threads, cvar webos_thread_nice). Runtime values only, put back when the game
# exits; a reboot restores them too. Only with the core layout above. WEBOS_SCHED_TUNE=0 leaves them alone.
SK=/proc/sys/kernel
SCHEDTUNE=0
sched_comp_nice() { for p in $(pidof surface-manager); do for t in /proc/$p/task/*; do renice -n "$1" -p "${t##*/}" > /dev/null 2>&1; done; done; }
if [ "${WEBOS_SCHED_TUNE:-1}" != 0 ] && [ "$SYSAFF" = 1 ] && [ -w $SK/sched_latency_ns ]; then
	# the values to put back are kept in a file: when the game is restarted, the previous instance of this script may
	# still be on its way out, and reading the live values then would record our own tuning as "the defaults"
	[ -f /tmp/portal-sched.old ] || echo "$(cat $SK/sched_latency_ns) $(cat $SK/sched_min_granularity_ns) $(cat $SK/sched_wakeup_granularity_ns)" > /tmp/portal-sched.old
	SCHED_OLD=$(cat /tmp/portal-sched.old)
	echo 1000000 > $SK/sched_latency_ns
	echo 500000 > $SK/sched_min_granularity_ns
	echo 1500000 > $SK/sched_wakeup_granularity_ns
	sched_comp_nice -10
	SCHEDTUNE=1
	echo "scheduler: latency 1 ms, wakeup granularity 1.5 ms, compositor nice -10 (was $SCHED_OLD)"
fi
# Graphics plane flip divider: the engine sets it to 1 for webos_panel_hz max (default) or above 60
# (engine/webos_panelrate.cpp) and puts 2 back itself (background, quit), except when it crashes or is killed. It is
# RAM only, but Quick Start+ keeps it over a power-off, so it goes back to the kernel's 2 here. Only 2 is ever
# written, and only over a 1: 0 panics the kernel.
FLIPDIV=/sys/module/lg1k/parameters/fbdev_vsync_cnt_on_flip
restore_flipdiv() {
	if [ "$(cat $FLIPDIV 2>/dev/null)" = 1 ]; then
		echo 2 > $FLIPDIV && echo "graphics plane flip divider: 1 -> 2"
	fi
}
restore_sys() {
	restore_flipdiv
	[ "$SYSAFF" = 1 ] && sys_affinity "$ALLCPU" "$WQ_OLD"; SYSAFF=0
	if [ "$SCHEDTUNE" = 1 ]; then
		set -- $SCHED_OLD
		echo "$1" > $SK/sched_latency_ns; echo "$2" > $SK/sched_min_granularity_ns; echo "$3" > $SK/sched_wakeup_granularity_ns
		sched_comp_nice 0
		rm -f /tmp/portal-sched.old
		SCHEDTUNE=0
	fi
}
trap 'restore_sys' EXIT
trap 'restore_sys; exit 0' TERM INT HUP

wait "$GAME"
restore_sys
rm -f "$PIDFILE"
