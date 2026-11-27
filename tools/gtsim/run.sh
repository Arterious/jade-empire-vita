#!/bin/sh
# Replays the traces given with the GL thread off, then on (8 MB and 64 KB
# queues, with and without random pauses), and compares what the model of
# vitaGL received and what the game got back.
# usage: ./run.sh gltrace.txt... (in tools/gtsim, after make)
set -u
out=${TMPDIR:-/tmp}/gtsim.$$
mkdir -p "$out"
fail=0
if ! ./gtsim 0 "$out/ev0" "$out/an0" "$@" 2> "$out/err0"; then
	echo "direct run failed"
	tail -3 "$out/err0"
	fail=1
fi
for variant in "gtsim" "gtsim -j" "gtsim-small" "gtsim-small -j"; do
	bin=${variant%% *}
	jitter=$(echo "$variant" | cut -s -d' ' -f2)
	tag=$(echo "$variant" | tr ' -' '__')
	./$bin 1 "$out/ev$tag" "$out/an$tag" $jitter "$@" 2> "$out/err$tag"
	rc=$?
	if [ $rc -eq 0 ] && cmp -s "$out/ev0" "$out/ev$tag" && cmp -s "$out/an0" "$out/an$tag"; then
		echo "$variant: same calls, same answers"
	else
		echo "$variant: DIFFERENT (exit $rc)"
		diff "$out/ev0" "$out/ev$tag" | head -5
		diff "$out/an0" "$out/an$tag" | head -5
		fail=1
	fi
	grep "^gtsim mode" -A1 "$out/err$tag" | tail -1 | cut -c1-400
done
rm -rf "$out"
exit $fail
