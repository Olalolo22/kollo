#!/bin/bash
# Races kollo against a Redis that makes the same promise (flush, then answer),
# and against itself with tidying off and with tidying that never stops.
# Every number is the average of three runs. Takes about ten minutes.
#
#	test/race.sh [seconds per run]
set -e
cd "$(dirname "$0")/.."
make -s kollo build/load build/fakedisk.so
seconds=${1:-10}
work=$(mktemp -d build/race-XXXX)
trap 'kill -9 $server 2>/dev/null || true; rm -rf "$work"' EXIT

# A disk that takes 3 ms to flush, like an ordinary laptop's.
mkdir "$work/slow" && echo 3000 >"$work/slow/slow"
slow="env LD_PRELOAD=$PWD/build/fakedisk.so FAKEDISK=$PWD/$work/slow"

# Two kollos that only differ in when they tidy.
variant() {
	cp -r src "$work/$1"
	sed -i "$2" "$work/$1/journal.c"
	! cmp -s src/journal.c "$work/$1/journal.c" || { echo "nothing to change for $1" >&2; exit 1; }
	${CC:-cc} -std=c11 -D_GNU_SOURCE -O2 -pthread -o "$work/kollo-$1" "$work/$1"/*.c
}
variant never 's/if (shared.last_log == snap || clock_now() < retry_fold)/if (1)/'
variant nonstop 's/	return shared.bytes >= enough || .*/	return shared.bytes > 0;/'

port=23000
race() { # name, "readers writers keys size", command
	local name=$1 readers writers keys size
	read -r readers writers keys size <<<"$2"
	shift 2
	for run in 1 2 3; do
		port=$((port + 1))
		mkdir "$work/data"
		"$@" --port $port --dir "$work/data" >"$work/said" 2>&1 &
		server=$!
		sleep 1
		build/load $port "$readers" "$writers" "$seconds" "$keys" "$size"
		kill -9 $server
		wait $server 2>/dev/null || true
		rm -rf "$work/data"
	done | awk -v name="$name" '
		{ n[$1]++; for (i = 2; i <= 5; i++) sum[$1, i] += $i }
		END { for (w in n) printf "%-24s %-6s %7.0f/s   half under %.2f ms   99%% under %.2f ms   worst %.1f ms\n",
			name, w, sum[w,2]/n[w], sum[w,3]/n[w], sum[w,4]/n[w], sum[w,5]/n[w] }' | sort
}

redis=(redis-server --save "" --appendonly yes --appendfsync always)

for disk in "" "$slow"; do
	for load in "56 8 100000 26" "8 8 100000 26" "0 64 100000 26" "0 1 100000 26"; do
		echo "== ${disk:+3 ms disk, }$load (readers, writers, keys, value size)"
		race kollo "$load" $disk ./kollo
		race "redis, always" "$load" $disk "${redis[@]}"
	done
done
echo "== tidying, 32 32 1000000 200, small logs"
for when in never nonstop; do
	race "tidying $when" "32 32 1000000 200" "$work/kollo-$when" --log-size 8388608
done
echo "== tidying, 32 32 1000000 200, normal logs"
race "tidying never" "32 32 1000000 200" "$work/kollo-never"
race "tidying as it comes" "32 32 1000000 200" ./kollo
