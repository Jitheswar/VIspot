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

vispot_run_lock() {
	local fd=$1 lock=$2 wait=$3
	if vispot_lock_held_by_ancestor "$lock"; then
		export VISPOT_RUN_LOCK_INHERITED=1
		return 0
	fi
	eval "exec $fd>\"\$lock\""
	flock -w "$wait" "$fd" || return 75
}
