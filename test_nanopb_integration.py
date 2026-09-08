"""Integration checks for the Python EdgeCommand to Nanopb wire contract."""

import json
import unittest

from google.protobuf.json_format import MessageToDict

from agent_tools import (
    _crc16_ccitt,
    build_esp32_binary_frame,
    validate_esp32_command_strings,
)
from diagnostics_pb2 import (
    DiagnosticData,
    EdgeCommand,
    IssueType,
    Severity,
)
from main import build_edge_command


class TestNanopbIntegration(unittest.TestCase):
    def make_command(self) -> EdgeCommand:
        diagnostic = DiagnosticData(
            issue_type=IssueType.OTHER,
            severity=Severity.HIGH,
            confidence=1.0,
            raw_description="叶片病斑检查: " + "é" * 20,
        )
        return build_edge_command(
            diagnostic=diagnostic,
            source_node_id="edge-node-01",
            latitude=-90.0,
            longitude=180.0,
            zone_id="ZONE-BOUNDARY",
            row_id=2147483647,
        )

    def test_binary_round_trip_preserves_unicode_and_boundaries(self):
        command = self.make_command()
        payload = command.SerializeToString()
        decoded = EdgeCommand.FromString(payload)

        self.assertEqual(decoded.location.latitude, -90.0)
        self.assertEqual(decoded.location.longitude, 180.0)
        self.assertEqual(decoded.location.row_id, 2147483647)
        self.assertEqual(decoded.diagnostic.issue_type, IssueType.OTHER)
        self.assertEqual(decoded.diagnostic.severity, Severity.HIGH)
        self.assertIn("叶片病斑检查", decoded.diagnostic.raw_description)

    def test_binary_frame_has_length_and_crc(self):
        payload = self.make_command().SerializeToString()
        frame = build_esp32_binary_frame(payload)

        self.assertEqual(frame[:2], b"\xA5\x5A")
        self.assertEqual(int.from_bytes(frame[2:4], "little"), len(payload))
        self.assertEqual(len(frame), len(payload) + 6)

        corrupted = bytearray(frame)
        corrupted[4] ^= 0x01
        corrupted_crc = int.from_bytes(corrupted[-2:], "little")
        self.assertNotEqual(
            corrupted_crc,
            _crc16_ccitt(bytes(corrupted[4:-2])),
        )

    def test_binary_payload_is_smaller_than_json_frame(self):
        command = self.make_command()
        binary_size = len(command.SerializeToString())
        json_size = len(json.dumps(
            MessageToDict(command, preserving_proto_field_name=True),
            ensure_ascii=False,
        ).encode("utf-8"))

        self.assertLess(binary_size, json_size)

    def test_utf8_limits_are_checked_in_bytes(self):
        command = self.make_command()
        command.location.zone_id = "é" * 8  # 16 UTF-8 bytes exceeds max_size 16.

        with self.assertRaises(ValueError):
            validate_esp32_command_strings(command)


if __name__ == "__main__":
    unittest.main()