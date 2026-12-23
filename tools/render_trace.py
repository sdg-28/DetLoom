#!/usr/bin/env python3
"""
DetLoom Trace Renderer: embeds any TraceLog JSONL file into a standalone
offline HTML/SVG timeline report using tools/trace_viewer.html.

Usage:
    python3 tools/render_trace.py kv_failure_trace.jsonl -o kv_failure_report.html
"""

import argparse
import json
from pathlib import Path


def main() -> None:
    parser = argparse.ArgumentParser(description="Render a DetLoom JSONL trace into a standalone offline HTML timeline.")
    parser.add_argument("jsonl", type=Path, help="Input .jsonl trace file produced by TraceLog::write_jsonl()")
    parser.add_argument("-o", "--output", type=Path, default=None, help="Output .html file path")
    parser.add_argument("--title", type=str, default=None, help="Report title shown in header")
    args = parser.parse_args()

    template_path = Path(__file__).resolve().parent / "trace_viewer.html"
    if not template_path.exists():
        raise FileNotFoundError(f"Template not found: {template_path}")

    events = []
    with args.jsonl.open("r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line:
                events.append(json.loads(line))

    title = args.title or args.jsonl.name
    out_path = args.output or args.jsonl.with_suffix(".html")

    html = template_path.read_text(encoding="utf-8")
    payload = json.dumps(events, ensure_ascii=False).replace("</", "<\\/")
    title_js = json.dumps(title, ensure_ascii=False).replace("</", "<\\/")
    inject = (
        f"window.__DETLOOM_TRACE__ = {payload};\n"
        f"window.__DETLOOM_TITLE__ = {title_js};"
    )
    marker = "window.__DETLOOM_TRACE__ = window.__DETLOOM_TRACE__ || null;"
    if marker not in html:
        raise RuntimeError("Injection marker missing in trace_viewer.html")
    html = html.replace(marker, inject, 1)

    out_path.write_text(html, encoding="utf-8")
    print(f"Rendered {len(events)} trace events -> {out_path}")


if __name__ == "__main__":
    main()
