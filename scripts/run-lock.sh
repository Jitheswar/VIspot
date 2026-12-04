# shellcheck shell=bash
# Sourced by scripts/run.sh, shims/build.sh and scripts/wait-idle.sh.
# Takes the shared run lock (.cache/run/run.lock) on file descriptor FD,
# waiting at most WAIT seconds. The lock is reentrant across processes: when
# this process or one of its ancestors already has the lock file open (e.g. a
# caller wrapped the script in `flock run.lock ...`, or run.sh is started from
# a script that holds the lock), waiting for it would deadlock against our own
# parent, so we proceed under the ancestor's lock instead.
# Usage: vispot_run_lock FD LOCKFILE WAIT   (returns 75 on timeout)

vispot_lock_held_by_ancestor() {
	local lock pid fd stat
	lock=$(readlink -f "$1")
	pid=$$
	while [ "${pid:-0}" -gt 1 ]; do
		for fd in /proc/"$pid"/fd/*; do
			[ "$(readlink "$fd" 2>/dev/null)" = "$lock" ] && return 0
		done
		stat=$(cat /proc/"$pid"/stat 2>/dev/null) || return 1
		stat=${stat##*) }
		set -- $stat
		pid=$2
	done
	return 1
}

# Waiters are served by priority, then arrival: VISPOT_RUN_PRIO 0 = short
# tests and builds, 1 = title runs (default), 2 = long background work such
# as precompiles. Each waiter leaves a ticket <prio>-<ns>-<pid> next to the
# lock; only the best live ticket may take the lock. Waiters from an older
# copy of this script still block on plain flock and can jump the queue.
vispot_run_lock() {
	local fd=$1 lock=$2 wait=$3
	if vispot_lock_held_by_ancestor "$lock"; then
		export VISPOT_RUN_LOCK_INHERITED=1
		return 0
	fi
	eval "exec $fd>\"\$lock\""
	local q me best t deadline
	q="$(dirname "$(readlink -f "$lock")")/queue"
	mkdir -p "$q"
	me="$q/${VISPOT_RUN_PRIO:-1}-$(date +%s%N)-$$"
	: > "$me"
	deadline=$(( $(date +%s) + wait ))
	while :; do
		best=""
		for t in "$q"/*; do
			[ -e "$t" ] || continue
			kill -0 "${t##*-}" 2>/dev/null || { rm -f "$t"; continue; }
			best=$t
			break
		done
		if [ "$best" = "$me" ] && flock -n "$fd"; then
			rm -f "$me"
			return 0
		fi
		if [ "$(date +%s)" -ge "$deadline" ]; then
			rm -f "$me"
			return 75
		fi
		sleep 2
	done
}

# The launcher shell keeps the lock while waiting. Its Wine subprocesses
# must not inherit it, including when an outer flock or script took it.
vispot_run_without_lock_fds() (
	local lock path fd
	lock=$(readlink -f "$1") || exit
	shift
	for path in /proc/"$BASHPID"/fd/*; do
		[ "$(readlink "$path" 2>/dev/null)" = "$lock" ] || continue
		fd=${path##*/}
		exec {fd}>&-
	done
	exec "$@"
)
