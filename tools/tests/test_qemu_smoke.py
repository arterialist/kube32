"""A link cut can lose a DELETE response before or after the board commits."""

import importlib.util
from pathlib import Path
import unittest
from unittest.mock import call, patch

spec = importlib.util.spec_from_file_location("qemu_smoke", Path(__file__).resolve().parents[1] / "ci/qemu_smoke.py")
smoke = importlib.util.module_from_spec(spec)
spec.loader.exec_module(smoke)


class PartitionCleanup(unittest.TestCase):
    original = {"metadata": {"name": "distributed", "uid": "first"}}
    options = {"apiVersion": "v1", "kind": "DeleteOptions", "preconditions": {"uid": "first"}}

    def test_lost_ack(self):
        with patch.object(smoke, "request", side_effect=[TimeoutError(), {"items": []}]) as request:
            smoke.delete_after_partition("/sets", self.original)
        self.assertEqual(request.call_args_list, [call("/sets/distributed", "DELETE", self.options), call("/sets")])

    def test_lost_request(self):
        replies = [TimeoutError(), {"items": [self.original]}, None, {"items": []}]
        with patch.object(smoke, "request", side_effect=replies) as request, patch.object(smoke.time, "sleep"):
            smoke.delete_after_partition("/sets", self.original)
        self.assertEqual(request.call_args_list[2], call("/sets/distributed", "DELETE", self.options, expected=(200, 202, 404)))
        self.assertEqual(request.call_args_list[-1], call("/sets"))

    def test_replacement_is_preserved(self):
        fresh = {"metadata": {"name": "distributed", "uid": "new"}}
        with patch.object(smoke, "request", side_effect=[TimeoutError(), {"items": [fresh]}]) as request:
            with self.assertRaisesRegex(RuntimeError, "Unexpected replacement"):
                smoke.delete_after_partition("/sets", self.original)
        self.assertEqual(request.call_count, 2)

    def test_http_errors_fail_immediately(self):
        with patch.object(smoke, "request", side_effect=RuntimeError("HTTP 500")) as request:
            with self.assertRaisesRegex(RuntimeError, "HTTP 500"):
                smoke.delete_after_partition("/sets", self.original)
        self.assertEqual(request.call_count, 1)
