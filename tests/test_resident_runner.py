"""Exercise the runner protocol without needing native compiler failures."""
from pathlib import Path
import os
import sys
import tempfile
import unittest
from unittest.mock import patch

from process_runner import Process
from resident_runner import Residents, ResidentWorker

FAKE = r'''
import json, os, sys, time
print(json.dumps({"version": 1, "ready": True}), flush=True)
for line in sys.stdin:
    request = json.loads(line)
    target = request['target']
    if target == 'crash': os._exit(17)
    if target == 'timeout': time.sleep(10)
    token = 'stale' if target == 'stale' else request['token']
    print(json.dumps({"version": 1, "token": token, "code": 1 if target == 'reject' else 0,
        "stdout": str(os.getpid()).encode().hex(), "stderr": '0080ff'}), flush=True)
'''


class ProtocolTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.script = self.root / "fake.py"
        self.script.write_text(FAKE, encoding="utf-8")
        self.creation_count = 0

        def create(command, **kwargs):
            self.creation_count += 1
            return Process([sys.executable, "-u", str(self.script)], **kwargs)

        mock = patch("resident_runner.Process", side_effect=create)
        mock.start()
        self.addCleanup(mock.stop)

    def command(self, target="program"):
        return ["compiler", "--batch", "check", str(self.root / "cinnabar.yaml"), target]

    def test_reuse_distinct_diagnostics_and_bounded_recycle(self):
        with patch.object(ResidentWorker, "MAX_REQUESTS", 2), Residents("compiler", self.root) as workers:
            first = workers.execute(self.command(), 3)
            negative = workers.execute(self.command("reject"), 3)
            self.assertEqual((first.returncode, negative.returncode), (0, 1))
            self.assertEqual(first.stdout, negative.stdout)
            self.assertEqual(negative.stderr, b"\x00\x80\xff")
            third = workers.execute(self.command(), 3)
            self.assertNotEqual(first.stdout, third.stdout)
            self.assertEqual(self.creation_count, 2)

    def test_timeout_crash_or_stale_token_retires_without_retry(self):
        with Residents("compiler", self.root) as workers:
            for target in ("crash", "timeout", "stale"):
                with self.subTest(target=target):
                    before = workers.execute(self.command(), 3)
                    creation_count = self.creation_count
                    with self.assertRaises(RuntimeError):
                        workers.execute(self.command(target), .2 if target == "timeout" else 3)
                    self.assertEqual(self.creation_count, creation_count)
                    after = workers.execute(self.command(), 3)
                    self.assertNotEqual(before.stdout, after.stdout)
                    self.assertEqual(self.creation_count, creation_count + 1)

    def test_reject_incompatible_handshake(self):
        self.script.write_text(FAKE.replace('"version": 1, "ready"', '"version": 9, "ready"'), encoding="utf-8")
        with Residents("compiler", self.root) as workers, self.assertRaisesRegex(RuntimeError, "handshake"):
            workers.execute(self.command(), 3)


if __name__ == "__main__":
    unittest.main()
