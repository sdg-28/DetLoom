#!/usr/bin/env python3
"""Convert a DetLoom showcase CLI log into a stable JSON summary."""
import argparse, json, re, sys
from pathlib import Path

def parse(text, system, mode, seed):
    def first(pattern):
        m = re.search(pattern, text, re.MULTILINE)
        return m.group(1) if m else None
    status = first(r"^\s*Status:\s*(PASSED|INCONCLUSIVE)\b")
    if status is None:
        status = "PASSED" if "No violations found" in text else ("FAILED" if "VIOLATION" in text else "UNKNOWN")
    fp = first(r"(?:Fingerprint|TraceHash)\s*:?\s*0x([0-9a-fA-F]+)")
    fires = {}
    for line in text.splitlines():
        if "Failpoints fired:" in line:
            fires.update({n: int(v) for n, v in re.findall(r"([A-Za-z0-9_.-]+)=(\d+)", line)})
    result = {"schema": 1, "system": system, "mode": mode, "seed": seed,
              "status": status.lower(), "replay_match": "[REPLAY MATCH]" in text,
              "trace_fingerprint": ("0x" + fp.lower()) if fp else None, "failpoints": fires}
    violation = first(r"(?:Violation\s*:|VIOLATION[^:]*:)\s*(.+)")
    reason = first(r"INCONCLUSIVE \(([^)]+)\)")
    if violation: result["violation"] = violation.strip()
    if reason: result["inconclusive_reason"] = reason.strip()
    return result

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log", type=Path)
    ap.add_argument("--system")
    ap.add_argument("--mode")
    ap.add_argument("--seed", type=int)
    ap.add_argument("--out", type=Path)
    a = ap.parse_args()
    text = sys.stdin.read() if str(a.log) == "-" else a.log.read_text(encoding="utf-8")
    payload = json.dumps(parse(text, a.system, a.mode, a.seed), sort_keys=True, indent=2) + "\n"
    if a.out: a.out.write_text(payload, encoding="utf-8")
    else: sys.stdout.write(payload)

if __name__ == "__main__": main()
