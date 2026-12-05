"""
inference.py — Qwen3.8-Max diagnostic inference module.

Provides constrained-taxonomy classification against the DiagnosticData
protobuf schema. The model is prompted to select directly from the fixed
IssueType enum names and return strict JSON, giving clean, parse-safe output
with no post-hoc mapping needed.

Returns a populated DiagnosticData protobuf message.
"""

import json
import logging
import os
import random
import re
import time
from http import HTTPStatus

import dashscope
from dashscope import MultiModalConversation
from dotenv import load_dotenv
from requests.exceptions import ConnectionError, Timeout

from diagnostics_pb2 import DiagnosticData, IssueType, Severity

load_dotenv()
dashscope.api_key = os.getenv("DASHSCOPE_API_KEY")
dashscope.base_http_api_url = 'https://dashscope-intl.aliyuncs.com/api/v1'

MODEL_NAME = "qwen3.8-max"
REQUEST_TIMEOUT_SECONDS = int(os.getenv("DASHSCOPE_REQUEST_TIMEOUT_SECONDS", "60"))
if REQUEST_TIMEOUT_SECONDS <= 0:
    raise ValueError("DASHSCOPE_REQUEST_TIMEOUT_SECONDS must be a positive integer")

ISSUE_TYPE_NAMES = IssueType.keys()
SEVERITY_NAMES = Severity.keys()
RETRYABLE_STATUSES = {
    HTTPStatus.REQUEST_TIMEOUT,
    HTTPStatus.TOO_MANY_REQUESTS,
    HTTPStatus.INTERNAL_SERVER_ERROR,
    HTTPStatus.BAD_GATEWAY,
    HTTPStatus.SERVICE_UNAVAILABLE,
    HTTPStatus.GATEWAY_TIMEOUT,
}
logger = logging.getLogger(__name__)

DIAGNOSTIC_PROMPT = f"""Examine this crop leaf image for signs of disease, pest damage and infestation,
or stress. Respond with ONLY a JSON object (no markdown, no code fences, no extra keys),
in this exact form:

{{
  "issue_type": "<one of: {', '.join(ISSUE_TYPE_NAMES)}>",
  "severity": "<one of: {', '.join(SEVERITY_NAMES)}>",
  "confidence": <float 0.0-1.0>,
  "description": "<one sentence explaining what you observed>"
}}

If the leaf looks healthy with no visible issue, use:
  issue_type = "ISSUE_UNKNOWN"
  severity   = "NONE"
and set description to a short "healthy leaf" statement.

Use issue_type "OTHER" only when you see a real anomaly that does not match the taxonomy."""


def _call_qwen(image_path: str, prompt: str, max_retries: int = 3) -> str:
    """Send an image and prompt to Qwen, retrying transient failures."""
    if max_retries < 1:
        raise ValueError("max_retries must allow at least one attempt")

    messages = [
        {
            "role": "user",
            "content": [
                {"image": image_path},
                {"text": prompt},
            ],
        }
    ]

    for attempt in range(1, max_retries + 1):
        try:
            response = MultiModalConversation.call(
                model=MODEL_NAME,
                messages=messages,
                request_timeout=REQUEST_TIMEOUT_SECONDS,
            )
        except (ConnectionError, Timeout) as error:
            if attempt == max_retries:
                raise RuntimeError(
                    f"DashScope transport failed after {attempt} attempt(s)"
                ) from error
            reason = type(error).__name__
        else:
            if response.status_code == HTTPStatus.OK:
                return response.output.choices[0].message.content[0]["text"]
            reason = f"HTTP {response.status_code} ({response.code})"
            if response.status_code not in RETRYABLE_STATUSES or attempt == max_retries:
                raise RuntimeError(f"DashScope call failed with {reason}")

        delay = 2 ** (attempt - 1) + random.uniform(0, 0.25)
        logger.warning(
            "DashScope attempt %d/%d failed with %s, retrying in %.2fs",
            attempt,
            max_retries,
            reason,
            delay,
        )
        time.sleep(delay)


def constrained_diagnose(image_path: str) -> DiagnosticData:
    """
    Constrained taxonomy classification.
    Prompts Qwen3.8-Max to select directly from the fixed IssueType enum
    and return strict JSON. Parsing is a straight lookup with no keyword
    mapping, giving clean, deterministic output suitable for hardware actuation.
    """
    raw = _call_qwen(image_path, DIAGNOSTIC_PROMPT)

    # Strip markdown code fences if the model wraps the JSON
    stripped = re.sub(r"^```[a-z]*\n?", "", raw.strip(), flags=re.IGNORECASE)
    stripped = re.sub(r"\n?```$", "", stripped.strip())

    try:
        parsed = json.loads(stripped)
    except json.JSONDecodeError as e:
        raise ValueError(f"Model did not return valid JSON: {raw!r}") from e

    if not isinstance(parsed, dict):
        raise ValueError(f"Model JSON must be an object, got: {type(parsed).__name__}")
    for k in ("issue_type", "severity", "confidence", "description"):
        if k not in parsed:
            raise ValueError(f"Model JSON missing required key: {k!r}. Raw={raw!r}")

    diagnostic = DiagnosticData()
    diagnostic.issue_type = IssueType.Value(parsed["issue_type"])
    diagnostic.severity = Severity.Value(parsed["severity"])
    diagnostic.confidence = float(parsed["confidence"])
    diagnostic.raw_description = parsed["description"]
    return diagnostic
