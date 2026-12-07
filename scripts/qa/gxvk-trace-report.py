#!/usr/bin/env python3
# GeneralsX @feature Vulkan 07/12/2026 Report on a display-mode trace
# (debug.gxvk.trace, gxvk_host.h): the gxvk_trace.csv the XR host writes to
# the app's files folder when the bench's measured window closes.
#
#   python3 scripts/qa/gxvk-trace-report.py gxvk_trace.csv
#
# For the measured window (BENCH 1 to BENCH 2; all records if the ring has
# lost its start): the refreshes, the ones the headset missed (two wake-ups
# whose predicted display times are more than 1.5 periods apart), what
# happened around each, and totals. Standard library only.
import statistics
import sys

NAMES = {1: "WAKE", 2: "BEGUN", 3: "EYES_SENT", 4: "END", 5: "EYES_DONE", 6: "PRESENT_IN", 7: "PRESENT_ON", 8: "GAME_DONE",
         9: "PUBLISH", 10: "ORDER", 11: "WIDE", 12: "BOUNDARY", 13: "DROPS", 14: "BENCH", 15: "WARM", 16: "CLOCK"}
(WAKE, BEGUN, EYES_SENT, END, EYES_DONE, PRESENT_IN, PRESENT_ON, GAME_DONE, PUBLISH, ORDER, WIDE, BOUNDARY, DROPS, BENCH, WARM,
 CLOCK) = range(1, 17)
THREADS = {0: "game", 1: "display", 2: "other"}
WHY = {0: "behind the eyes", 1: "watch after the frame's end", 2: "forced after waiting in vain", 3: "refresh without eyes / at rest"}
MS = 1e6


def read(path):
    records = []
    with open(path, encoding="ascii", errors="replace") as file:
        for line in file:
            line = line.strip()
            if not line:
                continue
            if line.startswith("#"):
                # "# 1=WAKE 2=BEGUN ...; thread 0=game ...": the file's own
                # names of the kinds win (only those: the threads' names after
                # the semicolon are not kinds).
                for word in line[1:].split(";")[0].split():
                    key, _, name = word.partition("=")
                    if key.isdigit() and name:
                        NAMES[int(key)] = name
                continue
            parts = line.split(",")
            if len(parts) != 6:
                continue
            try:
                ns, kind, thread, a, b, c = (int(p) for p in parts)
            except ValueError:
                continue
            records.append((ns, kind, thread, a, b, c))
    records.sort(key=lambda r: r[0])
    return records


def describe(r, origin):
    """One event, its fields by name; times in ms relative to `origin`."""
    ns, kind, thread, a, b, c = r
    name = NAMES.get(kind, "KIND%d" % kind)
    if kind == WAKE:
        fields = "display_time=%d period=%.3fms should_render=%d" % (a, b / MS, c)
    elif kind == BEGUN:
        fields = "result=%d" % a
    elif kind == EYES_SENT:
        fields = "rule=%d game_unfinished=%d publication=%d" % (a, b, c)
    elif kind == END:
        fields = "eyes=%d new_picture=%d" % (a, b)
    elif kind == EYES_DONE:
        waited = "not used" if c == -1 else "in vain" if c == -2 else "%dus" % c
        fields = "off_gpu=%d sent_at=%+.2fms waited=%s" % (a, (b - origin) / MS, waited)
    elif kind == PRESENT_IN:
        fields = "serial=%d parked=%s since_eyes=%.2fms" % (a, "2 (warm work on the GPU)" if b == 2 else str(b), c / MS)
    elif kind == PRESENT_ON:
        fields = "serial=%d why=%d (%s)" % (a, b, WHY.get(b, "?"))
    elif kind == GAME_DONE:
        fields = "learnt_by=%s" % ("look (upper bound)" if a == 0 else "game's wait")
    elif kind == PUBLISH:
        fields = "serial=%d unseen_dropped=%d" % (a, b)
    elif kind == ORDER:
        fields = "rule=%d eyes=%d presents=%d" % (a, b, c)
    elif kind == WIDE:
        fields = "wide=%d waited=%.1fms elapsed=%.1fms" % (a, b / MS, c / MS)
    elif kind == BOUNDARY:
        fields = "waited=%.2fms" % (a / MS)
    elif kind == DROPS:
        fields = "dropped=%d total=%d" % (a, b)
    elif kind == BENCH:
        fields = "window=%s" % ("opens" if a == 1 else "closes" if a == 2 else str(a))
    elif kind == WARM:
        fields = "blits=%d last_took=%s eyes_since_present=%d" % (a, "none yet" if b < 0 else "%dus" % b, c)
    elif kind == CLOCK:
        fields = "gpu_clock=%dMHz" % a
    else:
        fields = "a=%d b=%d c=%d" % (a, b, c)
    return "%+9.2f %-7s %-10s %s" % ((ns - origin) / MS, THREADS.get(thread, str(thread)), name, fields)


def last_before(records, kind, t, pred=None):
    found = None
    for r in records:
        if r[0] > t:
            break
        if r[1] == kind and (pred is None or pred(r)):
            found = r
    return found


def main():
    if len(sys.argv) != 2:
        print("usage: gxvk-trace-report.py <gxvk_trace.csv>")
        return 2
    every = read(sys.argv[1])
    print("%s: %d records" % (sys.argv[1], len(every)))
    if not every:
        print("no records")
        return 1

    # The window: the last BENCH 1, to the first BENCH 2 after it.
    opens = [r for r in every if r[1] == BENCH and r[3] == 1]
    start = opens[-1][0] if opens else None
    if start is None:
        print("no BENCH 1 (the window's start is not in the ring, or there was no bench): all records are used")
        records = every
    else:
        closes = [r for r in every if r[1] == BENCH and r[3] == 2 and r[0] >= start]
        end = closes[0][0] if closes else every[-1][0]
        if not closes:
            print("no BENCH 2 after BENCH 1: the window runs to the last record")
        records = [r for r in every if start <= r[0] <= end]
    t0, t1 = records[0][0], records[-1][0]
    print("window: %.3f s, %d records" % ((t1 - t0) / 1e9, len(records)))

    wakes = [r for r in records if r[1] == WAKE]
    print()
    if not wakes:
        print("refreshes: no WAKE events (the host's display loop did not run here, as on the rig): nothing to say about refreshes")
    else:
        # Wake-up to the frame's end.
        ends = [r for r in records if r[1] == END]
        works, j = [], 0
        for i, w in enumerate(wakes):
            limit = wakes[i + 1][0] if i + 1 < len(wakes) else float("inf")
            while j < len(ends) and ends[j][0] < w[0]:
                j += 1
            if j < len(ends) and ends[j][0] < limit:
                works.append((ends[j][0] - w[0]) / MS)
        print("refreshes: %d wake-ups" % len(wakes))
        if works:
            print("wake-up to END: mean %.2f ms, worst %.2f ms (%d frames)" % (statistics.mean(works), max(works), len(works)))
        # The two clocks: XrTime (the runtime's) and the trace's steady clock.
        # The code does not show how they relate; the difference at each
        # wake-up is the offset between them plus how far ahead the display
        # time is predicted.
        lead = [(w[3] - w[0]) / MS for w in wakes]
        print("predictedDisplayTime minus wake-up time (offset of the clocks + prediction lead): median %.3f ms, min %.3f, max %.3f" %
              (statistics.median(lead), min(lead), max(lead)))

        misses = []
        for before, after in zip(wakes, wakes[1:]):
            period = before[4] if before[4] > 0 else after[4]
            if period > 0 and after[3] - before[3] > 1.5 * period:
                misses.append((before, after, round((after[3] - before[3]) / period) - 1))
        print("missed refreshes: %d gaps, %d refreshes missed" % (len(misses), sum(m[2] for m in misses)))
        for before, after, missed in misses:
            origin = before[0]
            print()
            # In the 300 ms before: the game's longest gap between Presents
            # handed over (to the wake-up, if none came since the last).
            ins = [r[0] for r in records if r[1] == PRESENT_IN and origin - 300 * MS <= r[0] <= origin]
            prior = last_before(records, PRESENT_IN, origin - 300 * MS)
            times = ([prior[0]] if prior else []) + ins + [origin]
            gap = max((b - a for a, b in zip(times, times[1:])), default=0) / MS if len(times) > 1 else float("nan")
            order = last_before(records, ORDER, origin)
            sent = last_before(records, EYES_SENT, origin)
            rule = order[3] if order else (sent[3] if sent else -1)
            wide = last_before(records, WIDE, origin)
            eyes = last_before(records, EYES_SENT, after[0])
            present_on = last_before(records, PRESENT_ON, after[0])
            # The GPU's clock at the wake-ups around it, a change at a time.
            clocks = []
            for r in records:
                if r[1] == CLOCK and origin - 60 * MS <= r[0] <= after[0] + 30 * MS and (not clocks or clocks[-1] != r[3]):
                    clocks.append(r[3])
            print("miss of %d refresh%s at %+.3f s: game's longest Present gap in 300 ms before %.1f ms; rule %d (%s); wide %s; "
                  "eyes before it found the game's commands unfinished: %s; last PRESENT_ON %s" %
                  (missed, "" if missed == 1 else "es", (origin - t0) / 1e9, gap, rule, "ORDER seen" if order else "from EYES_SENT",
                   ("%d" % wide[3]) if wide else "0 (no change seen)",
                   ("yes" if eyes[4] == 1 else "no" if eyes[4] == 0 else "?") + (" (at %+.2f ms)" % ((eyes[0] - origin) / MS)) if eyes else "no eyes",
                   ("%.2f ms before the earlier wake-up" % ((origin - present_on[0]) / MS)) if present_on and present_on[0] <= origin else
                   ("%+.2f ms after the earlier wake-up" % ((present_on[0] - origin) / MS)) if present_on else "none"))
            print("  (times in ms from the earlier wake-up; the later one is at %+.2f ms, display times %.2f ms apart; GPU clock %s)" %
                  ((after[0] - origin) / MS, (after[3] - before[3]) / MS,
                   " -> ".join("%d" % c for c in clocks) + " MHz" if clocks else "not traced"))
            for r in every:
                if origin - 60 * MS <= r[0] <= after[0] + 30 * MS:
                    print("  " + describe(r, origin))

    print()
    ins = [r for r in records if r[1] == PRESENT_IN]
    print("Presents handed over: %d, parked %d, straight on %d" % (len(ins), sum(r[4] >= 1 for r in ins), sum(r[4] == 0 for r in ins)))
    print("Presents that waited for warm work: %d" % sum(r[4] == 2 for r in ins))
    ons = [r for r in records if r[1] == PRESENT_ON]
    print("parked Presents put on: %d (%s)" % (len(ons), ", ".join("%s %d" % (WHY[w], sum(r[4] == w for r in ons)) for w in WHY)))
    sent = [r for r in records if r[1] == EYES_SENT]
    print("eyes on the queue: %d, finding the game's commands unfinished: %d" % (len(sent), sum(r[4] == 1 for r in sent)))
    done = [r for r in records if r[1] == EYES_DONE]
    if done:
        print("eyes off the GPU by the next wake-up: %d of %d" % (sum(r[3] == 1 for r in done), len(done)))
    print("publications: %d, %d of them with one sent back unseen" % (sum(r[1] == PUBLISH for r in records),
                                                                        sum(r[1] == PUBLISH and r[4] == 1 for r in records)))
    bounds = [r[3] / MS for r in records if r[1] == BOUNDARY]
    if bounds:
        print("frame boundaries waiting over 1 ms: %d, %.1f ms in all, worst %.1f ms" % (len(bounds), sum(bounds), max(bounds)))
    drops = [r for r in records if r[1] == DROPS]
    print("runtime's dropped frames (DROPS): %d in %d readouts" % (sum(max(r[3], 0) for r in drops), len(drops)))
    warm = [r for r in records if r[1] == WARM]
    print("warm: %d submissions" % len(warm))
    clocks = [r[3] for r in records if r[1] == CLOCK]
    if clocks:
        shares = sorted(((c, clocks.count(c)) for c in set(clocks)), key=lambda x: -x[0])
        print("clock: " + ", ".join("%d MHz %.1f%%" % (c, 100.0 * n / len(clocks)) for c, n in shares) +
              " (%d wake-ups of %d with the clock read)" % (len(clocks), len(wakes)))
    for kind in (ORDER, WIDE):
        changes = [r for r in records if r[1] == kind]
        print("%s changes: %d%s" % (NAMES[kind], len(changes), "".join(
            "\n  %+.3f s %s" % ((r[0] - t0) / 1e9, ("rule %d" % r[3]) if kind == ORDER else ("wide %d" % r[3])) for r in changes)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
