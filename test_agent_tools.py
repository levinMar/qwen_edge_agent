"""
test_agent_tools.py — Unit tests for AI Agent Tool Calling and ESP32-S3 dispatch serialization.
"""

import unittest
import json
from diagnostics_pb2 import EdgeCommand
from agent_tools import build_esp32_binary_frame
from agent_tools import (
    AGENT_TOOL_DEFINITIONS,
    execute_dispatch_tool,
    execute_telemetry_tool,
    handle_agent_tool_call,
)


class TestAgentTools(unittest.TestCase):

    def test_tool_definitions_structure(self):
        """Verify tool calling schema matches standard OpenAI/Qwen function specs."""
        self.assertEqual(len(AGENT_TOOL_DEFINITIONS), 2)
        names = [t["function"]["name"] for t in AGENT_TOOL_DEFINITIONS]
        self.assertIn("dispatch_precision_farm_action", names)
        self.assertIn("get_rover_telemetry", names)

    def test_execute_dispatch_tool(self):
        """Verify agent dispatch tool properly generates RTK command and ESP32 frame."""
        result = execute_dispatch_tool(
            target_lat=-1.286389,
            target_lon=36.817223,
            zone_id="ZONE-B4",
            row_id=12,
            issue_type="BLIGHT",
            severity="HIGH",
        )

        self.assertEqual(result["status"], "DISPATCHED_TO_ROVER")
        self.assertEqual(result["target_location"]["zone_id"], "ZONE-B4")
        self.assertEqual(result["actuation_parameters"]["chemical"], "Fungicide_CopperMax")
        self.assertEqual(result["actuation_parameters"]["dosage_ml_per_sqm"], 30.0)

        # Check ESP32 serial frame
        esp32_frame = json.loads(result["esp32_serial_frame"])
        self.assertEqual(esp32_frame["action"], "DISPATCH")
        self.assertEqual(esp32_frame["lat"], -1.286389)
        self.assertEqual(esp32_frame["chemical"], "Fungicide_CopperMax")
        self.assertEqual(esp32_frame["dosage"], 30.0)

        proto_bytes = result["edge_command_proto_bytes"]
        self.assertIsInstance(proto_bytes, bytes)
        self.assertTrue(result["esp32_proto_hex_frame"].startswith("HEX:"))
        decoded = EdgeCommand.FromString(proto_bytes)
        self.assertEqual(decoded.location.zone_id, "ZONE-B4")
        self.assertEqual(decoded.field_action.treatment_chemical, "Fungicide_CopperMax")
        binary_frame = result["esp32_binary_frame"]
        self.assertEqual(binary_frame[:2], b"\xA5\x5A")
        self.assertEqual(int.from_bytes(binary_frame[2:4], "little"), len(proto_bytes))

    def test_execute_telemetry_tool(self):
        """Verify telemetry tool reports valid battery and RTK status."""
        telemetry = execute_telemetry_tool("smart-rover-01")
        self.assertEqual(telemetry["rover_id"], "smart-rover-01")
        self.assertEqual(telemetry["rtk_status"], "FIXED_CARRIER_PHASE")
        self.assertLessEqual(telemetry["horizontal_accuracy_mm"], 20.0)
        self.assertIn("battery", telemetry)

    def test_handle_agent_tool_call_router(self):
        """Verify tool router routes calls correctly and rejects unknown tools."""
        res = handle_agent_tool_call(
            "dispatch_precision_farm_action",
            {
                "target_lat": -1.290,
                "target_lon": 36.820,
                "zone_id": "ZONE-A2",
                "row_id": 3,
                "issue_type": "WATER_STRESS",
                "severity": "LOW",
            },
        )
        self.assertEqual(res["status"], "DISPATCHED_TO_ROVER")
        self.assertEqual(res["actuation_parameters"]["chemical"], "HydroMist_Wetting_Agent")

        with self.assertRaises(ValueError):
            handle_agent_tool_call("non_existent_tool", {})


if __name__ == "__main__":
    unittest.main()
