# Machine-readable Showcase Summaries

`tools/summarize_showcase.py` converts the stable public CLI output of NuRaft, LevelDB, and SQLite showcases into one JSON schema. It leaves the C++ harness and its correctness oracle unchanged.

```powershell
& .\build-nuraft\showcase\nuraft\nuraft_dst_showcase.exe --mode replay --duration-ms 500 2>&1 |
  python tools/summarize_showcase.py - --system nuraft --mode replay --seed 1 > nuraft-summary.json
```

The schema contains `schema`, `system`, `mode`, `seed`, `status`, `replay_match`, `trace_fingerprint`, and `failpoints`. Violation and inconclusive explanations are included when present. Unknown output is reported as `unknown`, never as a fabricated pass.
