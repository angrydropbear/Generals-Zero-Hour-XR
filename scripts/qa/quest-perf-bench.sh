#!/usr/bin/env bash
# GeneralsX @feature Hands 03/12/2026 Unattended frame-time benchmark on the
# Quest. Nobody wears the headset: the app plays a recorded match by itself
# (bench mode, GeneralsMD/Code/Main/XrBench.h) and this script starts it, waits
# for its "B1 done" log line and writes a results table.
#
#   scripts/qa/quest-perf-bench.sh <series> [options]
#
#   --conf FILE     scenes to run (default scripts/qa/quest-perf-bench.conf)
#   --runs N        runs per scene (default 2); scenes are run in turn, so slow
#                   drift (heat) spreads over all of them
#   --only A,B      only these scenes
#   --set K=V       extra setting for every scene; repeatable. "perf.x=0" sets
#                   debug.gxperf.x, "vk.x=..." sets debug.gxvk.x (the Vulkan
#                   branch's own: vk.backend=vulkan picks the renderer; every
#                   debug.gxvk.* property is emptied before and after a run,
#                   so a run's renderer is always the one its settings say),
#                   anything else sets debug.gxbench.<K>
#   --label TEXT    stored with the series (what this build or switch set is)
#   --report-only   rebuild the tables from the logs already on disk
#
# A scene line in the conf file:  <name> key=value ...   (# starts a comment)
# Results: $GX_PERF_OUT/<series>/ (default E:/zh-xr-apk/perf): one log per run,
# results.csv (one row per run) and results.md (one row per scene).
#
# Headset etiquette (the headset is shared): a run starts only when the headset
# is asleep, on USB power and above 30 % battery; when the room is too dark
# for the headset to track (its own tracking-lost screen then covers every app)
# the series waits and tries again later; no app other than the test
# app is ever stopped or sent input; a run is thrown away when another app
# takes the screen; the headset is always put back the way it was found.
set -u

ADB="${ADB:-/c/Program Files (x86)/Touch Portal/plugins/adb/platform-tools/adb.exe}"
# GeneralsX @feature Vulkan 04/12/2026 On this branch CI builds the Vulkan app
# only, and that is the only app this script may start or stop here.
PKG="${GX_PERF_PKG:-com.generalsx.zerohour.xr.vulkan}"
OUT_ROOT="${GX_PERF_OUT:-/e/zh-xr-apk/perf}"
HERE="$(cd "$(dirname "$0")" && pwd)"
CONF="$HERE/quest-perf-bench.conf"
RUNS=2; ONLY=""; LABEL=""; REPORT_ONLY=0; EXTRA=()
COOLDOWN="${GX_PERF_COOLDOWN:-60}"      # seconds between runs
TIMEOUT="${GX_PERF_TIMEOUT:-1500}"      # seconds for one run
IDLE_WAIT="${GX_PERF_IDLE_WAIT:-1800}"  # how long to wait for a free headset
DARK_WAIT="${GX_PERF_DARK_WAIT:-43200}" # how long to wait for a room light enough to track in
DARK_RETRY="${GX_PERF_DARK_RETRY:-900}" # seconds between tries while it is too dark
ATTEMPTS="${GX_PERF_ATTEMPTS:-3}"    # tries per run before giving up on it
GUARD_LOOKS="${GX_PERF_GUARD_LOOKS:-12}" # looks, 4 s apart, for the tracking-lost dialog to go by itself
# GeneralsX @feature Vulkan 04/12/2026 GX_PERF_KEEP_AWAKE=1: the headset stays
# awake from one run of the series to the next and is put back to sleep at
# the end (or at once when anything else wants it). Where it lies it does not
# find its tracking again on every wake, but it keeps it through one.
KEEP_AWAKE="${GX_PERF_KEEP_AWAKE:-0}"
WOKE=0                               # 1 while this script holds the headset awake
STOP_ON_FAIL="${GX_PERF_STOP_ON_FAIL:-0}" # 1: the series ends at the first run that cannot be completed
export MSYS_NO_PATHCONV=1

[ $# -ge 1 ] || { sed -n '2,24p' "$0"; exit 2; }
SERIES="$1"; shift
while [ $# -gt 0 ]; do
	case "$1" in
	--conf) CONF="$2"; shift 2;;
	--runs) RUNS="$2"; shift 2;;
	--only) ONLY=",$2,"; shift 2;;
	--set) EXTRA+=("$2"); shift 2;;
	--label) LABEL="$2"; shift 2;;
	--report-only) REPORT_ONLY=1; shift;;
	*) echo "unknown option $1" >&2; exit 2;;
	esac
done
OUT="$OUT_ROOT/$SERIES"
mkdir -p "$OUT" || exit 1

adb() { "$ADB" "$@"; }
sh_() { "$ADB" shell "$@" 2>/dev/null | tr -d '\r'; }
say() { echo "[$(date +%H:%M:%S)] $*" | tee -a "$OUT/series.log"; }

wakefulness() { sh_ 'dumpsys power' | sed -n 's/.*mWakefulness=\([A-Za-z]*\).*/\1/p' | head -1; }
battery() { sh_ 'dumpsys battery' | sed -n "s/^ *$1: *//p" | head -1; }
# Packages with a resumed activity (the headset has several task stacks).
resumed() { sh_ 'dumpsys activity activities' | sed -n 's/.*ResumedActivity[:=] *ActivityRecord{[^ ]* [^ ]* \([^/ ]*\)\/.*/\1/p' | sort -u; }
foreground() { resumed | tr '\n' ' '; }
# Another app in front: anything resumed that is neither ours nor the system's.
foreign() { resumed | grep -v -e "^$PKG\$" -e '^com\.oculus\.' -e '^com\.meta\.' -e '^com\.android\.' -e '^com\.facebook\.' -e '^android$' | head -1; }
temperature() { local t; t="$(battery temperature)"; [ -n "$t" ] && echo "$((t/10)).$((t%10))" || echo "?"; }

# Every property this script may have set, back to empty.
clear_props() {
	local names
	names="$(sh_ 'getprop' | sed -n 's/^\[\(debug\.gx\(perf\|bench\|vk\)\.[^]]*\)\]: \[..*\]$/\1/p')"
	for n in $names; do adb shell "setprop $n ''" >/dev/null 2>&1; done
}
release() {
	adb shell 'am broadcast -a com.oculus.vrpowermanager.automation_disable' >/dev/null 2>&1
	WOKE=0
}
# restore between: after one run of a series, with more to come.
restore() {
	adb shell "am force-stop $PKG" >/dev/null 2>&1
	[ "${1:-}" = between ] && [ "$KEEP_AWAKE" = 1 ] || release
	clear_props
	[ -n "${LOGCAT_PID:-}" ] && kill "$LOGCAT_PID" 2>/dev/null
	LOGCAT_PID=""
}
finish() {
	restore
	local state=""
	for _ in 1 2 3 4 5 6 7 8 9 10 11 12; do state="$(wakefulness)"; [ "$state" = Asleep ] && break; sleep 5; done
	say "headset restored: $PKG stopped, properties cleared, wakefulness=$state"
}

# The headset is free when it sleeps on USB power with enough battery.
headset_free() {
	[ "$(adb get-state 2>/dev/null | tr -d '\r')" = device ] || { WHY="no headset on adb"; return 1; }
	if [ "$(wakefulness)" != Asleep ]; then
		# Awake because this series left it so: free unless something else came to the front.
		if [ "$WOKE" = 1 ] && [ -z "$(foreign)" ]; then :
		else
			[ "$WOKE" = 1 ] && release
			WHY="headset is in use (awake, $(foreground))"; return 1
		fi
	fi
	[ "$(battery 'USB powered')" = true ] || [ "$(battery 'AC powered')" = true ] || { WHY="not on power"; return 1; }
	local level; level="$(battery level)"
	[ "${level:-0}" -gt 30 ] || { WHY="battery at ${level:-?} %"; return 1; }
	return 0
}
wait_free() {
	local waited=0
	until headset_free; do
		[ "$waited" -ge "$IDLE_WAIT" ] && { say "gave up waiting: $WHY"; return 1; }
		[ $((waited%300)) -eq 0 ] && say "waiting for the headset: $WHY"
		sleep 30; waited=$((waited+30))
	done
}

# run_one <scene> <run number> <settings...>
#   -> 0 valid, 1 thrown away, 2 headset not available, 3 room too dark to track
run_one() {
	local name="$1" run="$2"; shift 2
	local log="$OUT/$name-r$run.log" meta="$OUT/$name-r$run.meta" verdict="" reason="" started=$SECONDS
	wait_free || return 2
	clear_props
	local settings="" kv key
	for kv in replay=bench-01.rep pose=1 "$@" "${EXTRA[@]+"${EXTRA[@]}"}"; do
		key="${kv%%=*}"
		case "$key" in perf.*) key="debug.gxperf.${key#perf.}";; vk.*) key="debug.gxvk.${key#vk.}";; *) key="debug.gxbench.$key";; esac
		adb shell "setprop $key '${kv#*=}'" || { say "could not set $key"; return 2; }
		settings="$settings $kv"
	done
	local before; before="$(temperature)"
	rm -f "$log"
	adb shell 'am broadcast -a com.oculus.vrpowermanager.prox_close' >/dev/null
	WOKE=1
	sleep 3
	# GeneralsX @feature Vulkan 04/12/2026 The headset's tracking-lost dialog on
	# waking: it gets up to 45 s to go away by itself, and nothing is launched
	# under it (it is never sent input either).
	# The dialog comes up about five seconds after the wake (17:02 on
	# 04/12/2026: a look after three seconds saw nothing and the launch went
	# out a tenth of a second behind the dialog), so the first look waits for
	# it, and "clear" has to be seen twice.
	sleep 5
	local top="" looks=0 clear=0
	while :; do
		top="$(sh_ 'dumpsys activity activities' | grep -m1 topResumedActivity)"
		case "$top" in *guardian*) clear=0;; *) clear=$((clear+1)); [ "$clear" -ge 2 ] && break;; esac
		looks=$((looks+1)); [ "$looks" -ge "$GUARD_LOOKS" ] && break
		sleep 4
	done
	case "$top" in *guardian*)
		release
		clear_props
		say "$name run $run not started: the headset's tracking-lost dialog is up"
		return 1;;
	esac
	adb logcat -c
	# GeneralsX @bugfix Vulkan 04/12/2026 The program itself, not the adb
	# function: in the background a function runs in a shell of its own, and
	# ending that shell leaves the reader under it running and writing the
	# next runs' lines into this run's log.
	"$ADB" logcat -v time -s gx-xr:I gx-xr-boot:I gx-perf-draws:I gx-xr-hello:I VrApi:I IStateMachineRecordKeeper:I >"$log" 2>&1 &
	LOGCAT_PID=$!
	adb shell "monkey -p $PKG -c android.intent.category.LAUNCHER 1" >/dev/null 2>&1
	say "$name run $run started:$settings (battery $before C)"
	local front lines=0 last_lines=0 quiet=0 dark=0
	while :; do
		sleep 5
		if grep -q "B1 done" "$log"; then
			# The picture check follows a few frames later.
			for _ in 1 2 3 4 5 6; do grep -q "B1 picture" "$log" && break; sleep 2; done
			verdict=ok; break
		fi
		if grep -q "B1 failed" "$log"; then verdict=bad; reason="$(sed -n 's/.*B1 failed.*reason=//p' "$log" | head -1)"; break; fi
		if grep -q "P20.2 head tracking lost" "$log"; then verdict=bad; reason="head tracking lost"; break; fi
		front="$(foreign)"
		[ -n "$front" ] && { verdict=bad; reason="$front took the screen"; break; }
		# The headset's own tracking-lost screen covers the app when the room is
		# too dark: either the app is paused before it draws anything, or it
		# draws but never gets the input focus (session state 4, not 5).
		if grep -q "TrackingLost: .*-> TooDark" "$log" && [ $((SECONDS-started)) -ge 40 ] &&
			{ ! grep -q "I/gx-xr *(" "$log" || { [ $((SECONDS-started)) -ge 60 ] &&
			[ "$(sed -n 's/.*session state: *//p' "$log" | tail -1)" != 5 ]; }; }; then
			verdict=bad; dark=1; reason="the room is too dark for the headset to track"; break
		fi
		if ! grep -q "I/gx-xr *(" "$log" && [ $((SECONDS-started)) -ge 120 ]; then
			verdict=bad; reason="the app never started drawing (covered by a system screen?)"; break
		fi
		# Once measuring, the app must keep the screen to itself (session state 5).
		if awk '/ B1 phase=measure /{m=1} m && /session state: /{ if($NF!=5) bad=1 } END{exit !bad}' "$log"; then
			verdict=bad; reason="the app lost the screen during the window"; break
		fi
		lines="$(wc -l <"$log")"
		if [ "$lines" = "$last_lines" ]; then quiet=$((quiet+5)); else quiet=0; last_lines="$lines"; fi
		[ "$quiet" -ge 180 ] && { verdict=bad; reason="the app went silent for three minutes"; break; }
		[ $((SECONDS-started)) -ge "$TIMEOUT" ] && { verdict=bad; reason="no result after $TIMEOUT s"; break; }
	done
	# Leave another app alone if it took over; only our own app is stopped.
	local after; after="$(temperature)"
	if [ "$verdict" = ok ] && grep -q "B1 picture written" "$log"; then
		local remote="/sdcard/Android/data/$PKG/files" eye
		for eye in 0 1; do
			MSYS_NO_PATHCONV=1 adb pull "$remote/gx-bench-eye$eye.ppm" "$(cygpath -w "$OUT/$name-r$run-eye$eye.ppm")" >/dev/null 2>&1
			if [ -s "$OUT/$name-r$run-eye$eye.ppm" ] && command -v magick >/dev/null 2>&1; then
				magick "$(cygpath -w "$OUT/$name-r$run-eye$eye.ppm")" "$(cygpath -w "$OUT/$name-r$run-eye$eye.png")" 2>/dev/null &&
					rm -f "$OUT/$name-r$run-eye$eye.ppm"
			fi
		done
		adb shell "rm -f $remote/gx-bench-eye0.ppm $remote/gx-bench-eye1.ppm" >/dev/null 2>&1
	fi
	# GeneralsX @feature Vulkan 04/12/2026 The app's own log of this run, with
	# the renderer's statistics lines.
	MSYS_NO_PATHCONV=1 adb pull "/sdcard/Android/data/$PKG/files/generals-xr-stderr.log" "$(cygpath -w "$OUT/$name-r$run.stderr.log")" >/dev/null 2>&1
	restore between
	{
		echo "scene=$name"; echo "run=$run"; echo "settings=${settings# }"; echo "verdict=$verdict"; echo "reason=$reason"
		echo "tempBefore=$before"; echo "tempAfter=$after"; echo "seconds=$((SECONDS-started))"; echo "label=$LABEL"
	} >"$meta"
	if [ "$verdict" = ok ]; then say "$name run $run: $(sed -n 's/.*B1 done //p' "$log" | head -1)"; return 0; fi
	say "$name run $run THROWN AWAY: $reason"
	mv -f "$log" "$log.discarded" 2>/dev/null; mv -f "$meta" "$meta.discarded" 2>/dev/null
	[ "$dark" = 1 ] && return 3
	return 1
}

# ---- Tables from the logs on disk. ----------------------------------------
report() {
	local csv="$OUT/results.csv" md="$OUT/results.md" log meta
	local keys="frames secs fps frame p50 p95 p99 max stale game eyes wait gpu cpu gpuPct cpuPct tick draws flat saved made"
	echo "scene,run,window,$(echo $keys | tr ' ' ','),dropped,cpuLevel,gpuLevel,eye,tier,zoom,coverage,stereo,multiview,tempBefore,tempAfter,switches,build,settings" >"$csv"
	for log in "$OUT"/*-r[0-9]*.log; do
		[ -f "$log" ] || continue
		# GeneralsX @bugfix Vulkan 04/12/2026 Not the app's own log of a run, and
		# nothing after a run's result line: a log that kept growing must not
		# report a later run's numbers as its own.
		case "$log" in *.stderr.log) continue;; esac
		meta="${log%.log}.meta"
		awk -v keys="$keys" -v metafile="$meta" '
			BEGIN { while((getline line < metafile)>0) { i=index(line,"="); m[substr(line,1,i-1)]=substr(line,i+1) } }
			done { next }
			function fields(text,into,   n,i,parts,eq) { n=split(text,parts," "); for(i=1;i<=n;++i) { eq=index(parts[i],"="); if(eq) into[substr(parts[i],1,eq-1)]=substr(parts[i],eq+1) } }
			/ D0 build / { build=$0; sub(/.* D0 build /,"",build); sub(/:.*/,"",build); sw=$0; if(sw ~ /perf=/) { sub(/.*perf=/,"",sw); sub(/[ )].*/,"",sw) } else sw=""; gsub(/,/,";",build); gsub(/,/,";",sw) }
			/ B1 scene / { text=$0; sub(/.* B1 scene /,"",text); fields(text,s) }
			/ B1 phase=measure / { measuring=1 }
			/ D1 / && measuring && !done { text=$0; sub(/.* D1 /,"",text); split("",d); fields(text,d); split(d["drop"],dr,"/"); dropped+=dr[1] }
			# The compositor log line: "...,CPU4/GPU=3/2,..." = the levels granted.
			/VrApi/ && measuring && !done && match($0,/CPU[0-9]*\/GPU=[0-9]+\/[0-9]+/) { text=substr($0,RSTART,RLENGTH); sub(/.*=/,"",text); split(text,lv,"/"); if(lv[1]+0>cpuLevel) cpuLevel=lv[1]+0; if(lv[2]+0>gpuLevel) gpuLevel=lv[2]+0 }
			/ B1 done / { text=$0; sub(/.* B1 done /,"",text); fields(text,b); done=1 }
			END {
				if(!done) exit
				n=split(keys,k," "); row=m["scene"] "," m["run"] "," b["lf"]
				for(i=1;i<=n;++i) row=row "," b[k[i]]
				gsub(/,/,";",m["settings"])
				print row "," dropped+0 "," cpuLevel+0 "," gpuLevel+0 "," s["eye"] "," s["tier"] "," s["zoom"] "," s["coverage"] "," s["stereo"] "," s["multiview"] "," m["tempBefore"] "," m["tempAfter"] "," sw "," build "," m["settings"]
			}' "$log" >>"$csv"
	done
	awk -F, -v series="$SERIES" -v label="$LABEL" '
		NR==1 { for(i=1;i<=NF;++i) col[$i]=i; next }
		{
			name=$col["scene"]; if(!(name in runs)) order[++count]=name
			++runs[name]; info[name]=$col["eye"] " zoom " $col["zoom"] " cover " $col["coverage"]
			build=$col["build"]; if($col["switches"]!="") switches=$col["switches"]
			n=split("frame fps p95 p99 max game eyes gpu cpu tick draws stale dropped flat gpuPct cpuPct tempAfter cpuLevel gpuLevel",want," ")
			for(i=1;i<=n;++i) { v=$col[want[i]]+0; key=name SUBSEP want[i]; sum[key]+=v
				if(runs[name]==1 || v<lo[key]) lo[key]=v; if(runs[name]==1 || v>hi[key]) hi[key]=v }
		}
		function mean(name,what) { return sum[name,what]/runs[name] }
		function spread(name,what,digits,   text) { text=sprintf("%." digits "f",mean(name,what))
			if(runs[name]>1) text=text sprintf(" (%." digits "f–%." digits "f)",lo[name,what],hi[name,what]); return text }
		END {
			print "# Frame-time benchmark: " series; print ""
			if(label!="") print label "\n"
			print "Build: " build (switches!="" ? "; switches " switches:"") ". Mean over the runs of each scene, lowest–highest run in brackets. Times in ms.\n"
			print "| Scene | View | Runs | Frame | fps | 95 % | 99 % | Worst | Game | Eyes | GPU | CPU | Ticks/s | Draws | Late frames | Dropped | GPU % | CPU % | CPU/GPU level | Battery °C |"
			print "|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|"
			for(i=1;i<=count;++i) { n=order[i]
				printf "| %s | %s | %d | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %.0f | %.0f | %.0f | %.0f | %.0f/%.0f | %.1f |\n",n,info[n],runs[n],
					spread(n,"frame",2),spread(n,"fps",1),spread(n,"p95",1),spread(n,"p99",1),spread(n,"max",0),spread(n,"game",2),spread(n,"eyes",2),
					spread(n,"gpu",2),spread(n,"cpu",2),spread(n,"tick",1),spread(n,"draws",0),mean(n,"stale"),mean(n,"dropped"),mean(n,"gpuPct"),mean(n,"cpuPct"),hi[n,"cpuLevel"],hi[n,"gpuLevel"],mean(n,"tempAfter")
			}
			if(!count) print "| (no valid runs) |"
		}' "$csv" >"$md"
	echo; cat "$md"; echo; echo "tables: $csv  $md"
}

if [ "$REPORT_ONLY" = 1 ]; then report; exit 0; fi

[ -f "$CONF" ] || { echo "no scene file $CONF" >&2; exit 2; }
NAMES=(); LINES=()
while IFS= read -r line || [ -n "$line" ]; do
	line="${line%%#*}"; line="$(echo "$line" | tr -d '\r' | xargs)"
	[ -n "$line" ] || continue
	name="${line%% *}"
	[ -z "$ONLY" ] || case "$ONLY" in *",$name,"*) ;; *) continue;; esac
	NAMES+=("$name"); LINES+=("${line#"$name"}")
done <"$CONF"
[ ${#NAMES[@]} -gt 0 ] || { echo "no scenes selected" >&2; exit 2; }

LOGCAT_PID=""
trap finish EXIT
trap 'exit 130' INT TERM
say "series $SERIES: ${#NAMES[@]} scene(s) x $RUNS run(s); $LABEL"
adb shell "pm path $PKG" >/dev/null 2>&1 || { say "$PKG is not installed"; exit 1; }
failures=0
for run in $(seq 1 "$RUNS"); do
	for i in "${!NAMES[@]}"; do
		done_ok=0; attempt=0; dark_waited=0
		while [ "$attempt" -lt "$ATTEMPTS" ]; do
			[ -f "$OUT/${NAMES[$i]}-r$run.log" ] && { done_ok=1; break; }   # resumed series
			# shellcheck disable=SC2086
			run_one "${NAMES[$i]}" "$run" ${LINES[$i]}; rc=$?
			[ "$rc" = 0 ] && { done_ok=1; sleep "$COOLDOWN"; break; }
			[ "$rc" = 2 ] && break
			if [ "$rc" = 3 ]; then
				# Too dark is nobody's fault: wait for light, do not count the try.
				[ "$dark_waited" -ge "$DARK_WAIT" ] && { say "gave up waiting for light"; break; }
				say "too dark to track; next try in $((DARK_RETRY/60)) min"
				sleep "$DARK_RETRY"; dark_waited=$((dark_waited+DARK_RETRY)); continue
			fi
			attempt=$((attempt+1)); sleep "$COOLDOWN"
		done
		[ "$done_ok" = 1 ] || failures=$((failures+1))
		[ "$done_ok" = 1 ] || [ "$STOP_ON_FAIL" != 1 ] || { say "series ended early: ${NAMES[$i]} could not be completed"; break 2; }
	done
done
report
[ "$failures" = 0 ] || { say "$failures run(s) could not be completed"; exit 1; }
