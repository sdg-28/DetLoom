#!/usr/bin/env python3
"""Compare two DetLoom JSONL trace files and locate the first diverging event.

Usage:
    python tools/trace_diff.py trace_a.jsonl trace_b.jsonl [--context 3]
"""
import argparse
import json


def load_events(path: str):
    events = []
    with open(path, "r", encoding="utf-8") as f:
        for line_no, raw in enumerate(f, 1):
            raw = raw.strip()
            if not raw:
                continue
            try:
                events.append(json.loads(raw))
            except json.JSONDecodeError as exc:
                raise SystemExit(f"{path}:{line_no}: invalid JSON: {exc}")
    return events


def format_event(idx: int, ev) -> str:
    if ev is None:
        return f"  [{idx:>5}] <EOF>"
    if not isinstance(ev, dict):
        return f"  [{idx:>5}] {ev!r}"
    return (
        f"  [{idx:>5}] t={ev.get('time_ns', '?')}ns "
        f"kind={ev.get('kind', '?')} "
        f"{ev.get('actor', '')}->{ev.get('target', '')} "
        f"detail={ev.get('detail', '')!r}"
    )


def diff_fields(a, b):
    if a is None or b is None:
        return ["<EOF>"]
    if not isinstance(a, dict) or not isinstance(b, dict):
        return ["<value>"]
    keys = sorted(set(a.keys()) | set(b.keys()))
    return [k for k in keys if a.get(k) != b.get(k)]


def main() -> int:
    parser = argparse.ArgumentParser(description="Find the first divergence between two DetLoom JSONL traces.")
    parser.add_argument("trace_a", help="Path to first JSONL trace file")
    parser.add_argument("trace_b", help="Path to second JSONL trace file")
    parser.add_argument("--context", type=int, default=3, help="Number of surrounding events to print")
    args = parser.parse_args()

    context = max(0, args.context)
    ev_a = load_events(args.trace_a)
    ev_b = load_events(args.trace_b)

    min_len = min(len(ev_a), len(ev_b))
    div_idx = None
    for i in range(min_len):
        if ev_a[i] != ev_b[i]:
            div_idx = i
            break
    if div_idx is None and len(ev_a) != len(ev_b):
        div_idx = min_len

    if div_idx is None:
        print(f"MATCH: both traces are identical ({len(ev_a)} events).")
        return 0

    a_item = ev_a[div_idx] if div_idx < len(ev_a) else None
    b_item = ev_b[div_idx] if div_idx < len(ev_b) else None
    changed = diff_fields(a_item, b_item)

    print(f"DIVERGENCE at event index {div_idx} (len_a={len(ev_a)}, len_b={len(ev_b)})")
    print(f"Differing fields: {', '.join(changed)}")

    start = max(0, div_idx - context)
    end = min(max(len(ev_a), len(ev_b)), div_idx + context + 1)

    print("\n--- Trace A ---")
    for i in range(start, end):
        marker = ">>" if i == div_idx else "  "
        print(marker + format_event(i, ev_a[i] if i < len(ev_a) else None)[2:])

    print("\n--- Trace B ---")
    for i in range(start, end):
        marker = ">>" if i == div_idx else "  "
        print(marker + format_event(i, ev_b[i] if i < len(ev_b) else None)[2:])

    return 1


if __name__ == "__main__":
    raise SystemExit(main())
