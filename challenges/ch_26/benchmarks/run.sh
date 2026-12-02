#!/bin/sh
# usage: ./run.sh <clox binary> [runs]
# best time of each benchmark; build clox with -O2 and no DEBUG_ flags
CLOX=${1:?clox binary}
RUNS=${2:-5}
cd "$(dirname "$0")"
for bench in calls garbage live_heap; do
  best=
  i=0
  while [ $i -lt $RUNS ]; do
    t=$("$CLOX" $bench.lox | tail -1)
    if [ -z "$best" ] || [ "$(echo "$t < $best" | bc)" = 1 ]; then best=$t; fi
    i=$((i + 1))
  done
  printf "%-10s %s\n" $bench "$best"
done
