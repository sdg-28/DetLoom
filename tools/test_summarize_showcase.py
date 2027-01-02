#!/usr/bin/env python3
import unittest
from summarize_showcase import parse

class SummaryParserTests(unittest.TestCase):
    def test_pass_and_failpoint(self):
        out = parse("Status: PASSED\nTraceHash : 0xABC\nReplay check : [REPLAY MATCH]\nFailpoints fired: sqlite.vfs.sync=1\n", "sqlite", "sync-failpoint", 2)
        self.assertEqual(out["status"], "passed")
        self.assertTrue(out["replay_match"])
        self.assertEqual(out["trace_fingerprint"], "0xabc")
        self.assertEqual(out["failpoints"], {"sqlite.vfs.sync": 1})

    def test_inconclusive_reason(self):
        out = parse("Status: INCONCLUSIVE (unknown failpoint)\n", "leveldb", "compaction-failpoint", 1)
        self.assertEqual(out["status"], "inconclusive")
        self.assertEqual(out["inconclusive_reason"], "unknown failpoint")

    def test_unknown_is_not_pass(self):
        out = parse("partial output", "nuraft", "chaos", 10)
        self.assertEqual(out["status"], "unknown")
        self.assertFalse(out["replay_match"])
        self.assertIsNone(out["trace_fingerprint"])

    def test_violation(self):
        out = parse("[INVARIANT VIOLATION]\n  Violation    : CrashConsistencyViolation: torn WAL\n", "leveldb", "fuzz", 3)
        self.assertEqual(out["status"], "failed")
        self.assertIn("CrashConsistencyViolation", out["violation"])

if __name__ == "__main__":
    unittest.main()
