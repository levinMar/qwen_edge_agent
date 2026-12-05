"""Offline coverage for Qwen inference retries and transport settings."""

import json
import unittest
from types import SimpleNamespace
from unittest.mock import patch

from requests import Response
from requests.exceptions import Timeout

from inference import REQUEST_TIMEOUT_SECONDS, _call_qwen


class TestCallQwen(unittest.TestCase):
    @patch("inference.time.sleep")
    @patch("inference.MultiModalConversation.call")
    def test_permanent_failure_returns_after_first_call(self, sdk_call, sleep):
        sdk_call.return_value = SimpleNamespace(status_code=401, code="InvalidApiKey")

        with self.assertRaisesRegex(RuntimeError, "HTTP 401"):
            _call_qwen("leaf.jpg", "Diagnose the leaf")

        sdk_call.assert_called_once()
        sleep.assert_not_called()

    @patch("inference.time.sleep")
    @patch("inference.MultiModalConversation.call")
    def test_transient_response_can_recover(self, sdk_call, sleep):
        message = SimpleNamespace(content=[{"text": "diagnosis"}])
        output = SimpleNamespace(choices=[SimpleNamespace(message=message)])
        sdk_call.side_effect = [
            SimpleNamespace(status_code=429, code="Throttling"),
            SimpleNamespace(status_code=200, output=output),
        ]

        with self.assertLogs("inference", level="WARNING"):
            result = _call_qwen("leaf.jpg", "Diagnose the leaf")

        self.assertEqual(result, "diagnosis")
        self.assertEqual(sdk_call.call_count, 2)
        sleep.assert_called_once()

    @patch("inference.time.sleep")
    @patch("inference.MultiModalConversation.call")
    def test_transport_exhaustion_delays_only_between_attempts(self, sdk_call, sleep):
        sdk_call.side_effect = Timeout("Read timed out")

        with self.assertLogs("inference", level="WARNING"):
            with self.assertRaisesRegex(RuntimeError, "after 3 attempt"):
                _call_qwen("leaf.jpg", "Diagnose the leaf")

        self.assertEqual(sdk_call.call_count, 3)
        self.assertEqual(sleep.call_count, 2)

    @patch("inference.dashscope.api_key", "test-key")
    @patch("requests.Session.post")
    def test_timeout_reaches_sdk_http_transport(self, post):
        response = Response()
        response.status_code = 200
        message = {"role": "assistant", "content": [{"text": "diagnosis"}]}
        response._content = json.dumps(
            {"output": {"choices": [{"message": message}]}}
        ).encode("utf-8")
        post.return_value = response

        result = _call_qwen("https://example.invalid/leaf.jpg", "Diagnose the leaf")

        self.assertEqual(result, "diagnosis")
        self.assertEqual(post.call_args.kwargs["timeout"], REQUEST_TIMEOUT_SECONDS)
