#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Decompose successive Vulkan window submissions within a recorded Android gesture."""

import argparse
from bisect import bisect_right
from collections import Counter, defaultdict, namedtuple
import csv
import io
import json
from pathlib import Path
import re
import statistics
import subprocess


STAGES = ("before_acquire", "acquire_call", "acquire_return_to_present", "present_call")
State = namedtuple("State", "id ts end state waker run irq waker_name waker_upid")


def gesture(path):
    source = path.read_text(encoding="utf-8-sig")
    if source.lstrip().startswith("{"):
        data = json.loads(source)
        return int(data["start_ns"]), int(data["end_ns"])
    fields = dict(re.findall(r"INSTRUMENTATION_RESULT: (startNs|endNs)=(\d+)", source))
    return int(fields["startNs"]), int(fields["endNs"])


def measure(rows, start, end):
    windows = set()
    frames = []
    pending = previous = None
    unpaired = 0
    for row in rows:
        begin, length = int(row["ts"]), int(row["dur"])
        finish = begin + length
        windows.add(int(row["utid"]))
        if length < 0:
            pending = previous = None
            unpaired += 1
        elif row["name"] == "AcquireNextImageKHR":
            if pending is not None:
                previous = None
                unpaired += 1
            pending = (begin, finish)
        elif pending is None or begin < pending[1]:
            unpaired += 1
            pending = previous = None
        else:
            if previous is not None and start <= previous <= pending[0] and finish <= end:
                frames.append((finish, finish - previous, pending[0] - previous,
                               pending[1] - pending[0], begin - pending[1], finish - begin))
            previous, pending = finish, None
    if len(windows) != 1 or not frames:
        raise ValueError(f"expected paired calls on one window thread, found {len(windows)} threads and {len(frames)} intervals")
    return frames, unpaired + int(pending is not None)


def interval_states(windows, rows):
    # thread_state is a disjoint timeline for one thread. Leave gaps in its
    # schedule explicitly unaccounted, including time before or after the trace.
    spans = [(int(r["ts"]), int(r["ts"]) + int(r["dur"]), r["state"]) for r in rows]
    ends = [finish for _, finish, _ in spans]
    times = Counter()
    for begin, end in windows:
        covered = 0
        i = bisect_right(ends, begin)
        while i < len(spans) and spans[i][0] < end:
            a, b, state = spans[i]
            duration = min(b, end) - max(a, begin)
            times[state] += duration
            covered += duration
            i += 1
        if end - begin > covered:
            times["unaccounted"] += end - begin - covered
    return {state: round(duration / 1e6, 3) for state, duration in times.most_common()}


def display_stall_states(path, offset, rows):
    source = path.read_text(encoding="utf-8-sig")
    if not source.lstrip().startswith("{"):
        raise ValueError("--main-thread requires a sustained.py JSON capture with actual present timestamps")
    record = json.loads(source)
    if record.get("capture_gaps"):
        raise ValueError("display history lost overlap within this gesture")
    times = [t + offset for t in record["timestamps_ns"]]
    if (len(times) < 2 or any(b <= a for a, b in zip(times, times[1:]))
            or times[0] < record["start_ns"] + offset or times[-1] > record["end_ns"] + offset):
        raise ValueError("invalid actual present timestamps")
    result = {}
    for threshold in (45, 100):
        windows = [(a, b) for a, b in zip(times, times[1:]) if b - a > threshold * 1_000_000]
        result[f"over_{threshold}ms"] = dict(intervals=len(windows),
                                             total_ms=round(sum(b - a for a, b in windows) / 1e6, 3),
                                             thread_state_ms=interval_states(windows, rows))
    return result


def waking_edge(timeline, at, begin, expected_run):
    """Follow one contiguous runnable burst back to the wake that started it."""
    starts, states = timeline
    i = bisect_right(starts, at) - 1
    if i < 0 or states[i].state != "Running" or at >= states[i].end:
        return None, "missing_running_state"
    if expected_run is not None and states[i].id != expected_run:
        return None, "running_state_mismatch"
    while i > 0:
        current, previous = states[i], states[i-1]
        if current.ts < begin:
            return None, "earlier_than_interval"
        if previous.end != current.ts:
            return None, "scheduling_gap"
        if current.state == "R" and previous.state not in ("Running", "R", "R+"):
            if current.irq != 0:
                return None, "interrupt_or_unknown_context"
            if current.waker is None or current.run is None:
                return None, "unknown_waker"
            return current, None
        if previous.state not in ("Running", "R", "R+"):
            return None, "unknown_waker"
        i -= 1
    return None, "start_of_history"


def window_wakes(frames, window, owner, load):
    """For each long interval, walk recorded scheduler edges back within the GPU host."""
    active = []
    for finish, interval, before, *_ in frames:
        if interval > 12_500_000:
            begin = finish - interval
            active.append((begin, begin + before, begin + before, window, None, ()))
    count = len(active)
    histories = {}
    paths = defaultdict(list)
    first_delays = []
    for _ in range(12):
        if not active:
            break
        missing = {item[3] for item in active} - histories.keys()
        if missing:
            histories.update(load(missing))
        following = []
        for begin, acquire, at, utid, run, path in active:
            edge, stop = waking_edge(histories.get(utid, ([], [])), at, begin, run)
            if edge is None:
                paths[path, stop].append(acquire - at)
                continue
            path += (edge.waker_name,)
            if len(path) == 1:
                first_delays.append(acquire - edge.ts)
            if edge.waker_upid != owner:
                paths[path, "outside_gpu_host"].append(acquire - edge.ts)
                continue
            following.append((begin, acquire, edge.ts, edge.waker, edge.run, path))
        active = following
    for _, acquire, at, _, _, path in active:
        paths[path, "depth_limit"].append(acquire - at)

    def timings(samples):
        if not samples:
            return None
        ordered = sorted(samples)
        return dict(median_ms=round(statistics.median(ordered)/1e6, 3),
                    p99_ms=round(ordered[(99*len(ordered)+99)//100-1]/1e6, 3),
                    max_ms=round(ordered[-1]/1e6, 3))

    return dict(intervals=count, window_wakes=len(first_delays), window_wake_to_acquire=timings(first_delays),
                paths=[dict(wakers=list(path), stopped=stop, intervals=len(times),
                            oldest_matched_wake_to_acquire=timings(times) if path else None)
                       for (path, stop), times in sorted(paths.items(), key=lambda item: -len(item[1]))])


def trace_wakes(query, frames, window, start, end):
    owner = int(query(f"SELECT upid FROM thread WHERE utid={window}")[0]["upid"])

    def optional(value):
        return None if value in (None, "", "[NULL]") else int(value)

    def load(ids):
        timelines = {utid: ([], []) for utid in ids}
        numbers = ",".join(map(str, sorted(ids)))
        rows = query("SELECT s.id,s.utid,s.ts,s.dur,s.state,s.waker_utid,s.waker_id,s.irq_context,"
                     "w.name AS waker_name,w.upid AS waker_upid FROM thread_state s "
                     "LEFT JOIN thread w ON w.utid=s.waker_utid "
                     f"WHERE s.utid IN ({numbers}) AND s.dur>0 AND s.ts<={end} AND s.ts+s.dur>={start} "
                     "ORDER BY s.utid,s.ts,s.id")
        for r in rows:
            ts = int(r["ts"])
            starts, states = timelines[int(r["utid"])]
            starts.append(ts)
            states.append(State(int(r["id"]), ts, ts+int(r["dur"]), r["state"], optional(r["waker_utid"]),
                                optional(r["waker_id"]), optional(r["irq_context"]), r["waker_name"],
                                optional(r["waker_upid"])))
        return timelines

    return window_wakes(frames, window, owner, load)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("gesture", type=Path, help="instrumentation output or sustained.py capture from this trace")
    parser.add_argument("--trace-processor", default="trace_processor_shell")
    parser.add_argument("--wake-chain", action="store_true",
                        help="follow scheduler wakeups leading to window acquire in intervals over 12.5 ms")
    parser.add_argument("--main-thread", metavar="NAME",
                        help="attribute slow displayed intervals in a sustained.py JSON to a guest main thread")
    parser.add_argument("--csv", type=Path, help="write the end timestamp and stage durations of each interval in nanoseconds")
    args = parser.parse_args()

    def query(sql):
        result = subprocess.run([args.trace_processor, "-Q", sql, str(args.trace)],
                                text=True, capture_output=True, check=True)
        return list(csv.DictReader(io.StringIO(result.stdout)))

    start, end = gesture(args.gesture)
    if end <= start:
        raise ValueError("invalid gesture duration")
    clocks = query("SELECT clock_value, ts-clock_value AS offset FROM clock_snapshot "
                   "WHERE clock_name='MONOTONIC' ORDER BY clock_value")
    if not clocks:
        raise ValueError("trace lacks the Android monotonic clock snapshot")
    # A suspend changes BOOTTIME relative to MONOTONIC. Avoid attributing it to a frame.
    offsets = [int(row["offset"]) for row in clocks]
    if max(offsets) - min(offsets) > 100_000:
        raise ValueError("monotonic-to-trace offset changed; use an uninterrupted capture")
    offset = int(statistics.median_low(offsets))
    start, end = start + offset, end + offset
    rows = query("SELECT tr.utid, s.name, s.ts, s.dur FROM slice s "
                 "JOIN thread_track tr ON tr.id=s.track_id JOIN thread t ON t.utid=tr.utid "
                 "LEFT JOIN process p ON p.upid=t.upid WHERE t.name GLOB 'reims-vgpu.wind*' "
                 "AND (p.name IS NULL OR p.name GLOB '*/libgpuhost.so' OR p.name GLOB '*/gpu-host') "
                 "AND s.name IN ('QueuePresentKHR','AcquireNextImageKHR') "
                 f"AND s.ts BETWEEN {start} AND {end} ORDER BY s.ts")
    frames, unpaired = measure(rows, start, end)
    if args.csv:
        with args.csv.open("w", newline="") as stream:
            writer = csv.writer(stream)
            writer.writerow(["present_end_trace_ns", "interval_ns", *(s + "_ns" for s in STAGES)])
            writer.writerows(frames)
    result = dict(paired_intervals=len(frames), unpaired_calls=unpaired,
                  gesture_ms=round((end - start) / 1e6, 2),
                  paired_interval_total_ms=round(sum(f[1] for f in frames) / 1e6, 2))
    # SurfaceFlinger can apply several buffers to one layer in the same commit.
    # Count the outer setBuffer calls once, ignoring their nested buffer-ID slices.
    commits = query(
        "WITH batches AS (SELECT s.name AS layer_event, parent.id, COUNT(*) AS buffers "
        "FROM slice s JOIN slice parent ON parent.id=s.parent_id "
        "JOIN thread_track tr ON tr.id=s.track_id JOIN thread t ON t.utid=tr.utid "
        "WHERE t.name='surfaceflinger' AND parent.name GLOB 'commit *' "
        "AND s.name GLOB 'setBuffer iDroid panel#[0-9]* - hasBuffer=true' "
        f"AND s.ts BETWEEN {start} AND {end} GROUP BY s.name, parent.id) "
        "SELECT layer_event, buffers, COUNT(*) AS commits FROM batches "
        "GROUP BY layer_event, buffers ORDER BY layer_event, buffers")
    if commits:
        by_layer = {}
        for row in commits:
            layer = row["layer_event"].removeprefix("setBuffer ").removesuffix(" - hasBuffer=true")
            by_layer.setdefault(layer, {})[row["buffers"]] = int(row["commits"])
        result["panel_commit_counts_by_buffer_count"] = by_layer
    loss = query("SELECT name, SUM(value) AS n FROM stats WHERE value>0 AND "
                 "(severity='data_loss' OR name GLOB '*skipped*' OR name GLOB '*overwrit*' "
                 "OR name GLOB '*discard*' OR name GLOB '*overrun*' OR name GLOB '*dropped*') GROUP BY name")
    result["trace_loss_counters"] = {r["name"]: int(r["n"]) for r in loss}
    utid = int(rows[0]["utid"])
    states = query(f"SELECT ts, dur, state FROM thread_state WHERE utid={utid} AND dur>0 "
                   f"AND ts<{end} AND ts+dur>{start} ORDER BY ts")
    pre_acquire = [(finish - interval, finish - interval + before)
                   for finish, interval, before, *_ in frames if interval > 12_500_000]
    result["pre_acquire_thread_state_over_12.5ms_ms"] = interval_states(pre_acquire, states)
    if args.main_thread:
        name = args.main_thread.replace("'", "''")
        main = query("SELECT s.utid, s.ts, s.dur, s.state FROM thread_state s "
                     "JOIN thread t ON t.utid=s.utid WHERE t.is_main_thread AND "
                     f"t.name='{name}' AND s.dur>0 AND s.ts<{end} AND s.ts+s.dur>{start} "
                     "ORDER BY s.ts")
        if len({r["utid"] for r in main}) != 1:
            raise ValueError(f"expected one live main thread named {args.main_thread}")
        result["display_stalls"] = {args.main_thread: display_stall_states(args.gesture, offset, main)}
    if args.wake_chain:
        result["pre_acquire_wake_chains"] = trace_wakes(query, frames, utid, start, end)
    for col, name in enumerate(("interval", *STAGES), start=1):
        ns = [f[col] for f in frames]
        p99 = statistics.quantiles(ns, n=100, method="inclusive")[98] if len(ns) > 1 else ns[0]
        result[name + "_ms"] = dict(median=round(statistics.median(ns) / 1e6, 3),
                                    p99=round(p99 / 1e6, 3), maximum=round(max(ns) / 1e6, 3))
    for threshold in (12.5, 25, 40):
        counts = dict.fromkeys(STAGES, 0)
        for frame in frames:
            if frame[1] > threshold * 1e6:
                parts = frame[2:]
                counts[STAGES[parts.index(max(parts))]] += 1
        result[f"largest_stage_over_{threshold:g}ms"] = counts
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
