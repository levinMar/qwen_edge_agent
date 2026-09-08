"""
agent_tools.py — Autonomous AI Agent Tool Calling Interface for MiRIHI Edge Agents.

Enables LLM agents (e.g. Qwen3.8-Max, GPT-4o, Claude) to use structured tool calling
to translate high-level farm decisions into mm-accurate RTK navigation and physical
actuator execution on the ESP32-S3 rover.
"""

import json
import time
import base64
import struct
from typing import Dict, Any, Optional
from google.protobuf.json_format import MessageToDict

import diagnostics_pb2
from diagnostics_pb2 import (
    EdgeCommand,
    DiagnosticData,
    IssueType,
    Severity,
    Status,
)
from actuator_rules import determine_field_action
from main import build_edge_command, bot_simulator


def _crc16_ccitt(payload: bytes) -> int:
    """Return CRC-16/CCITT-FALSE for the framed UART payload."""
    crc = 0xFFFF
    for byte in payload:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def build_esp32_binary_frame(payload: bytes) -> bytes:
    """Build a resynchronisable binary UART frame for the firmware reader."""
    if len(payload) > 0xFFFF:
        raise ValueError("Protobuf payload exceeds the 16-bit frame length")
    return b"\xA5\x5A" + struct.pack("<H", len(payload)) + payload + struct.pack(
        "<H", _crc16_ccitt(payload)
    )


def validate_esp32_command_strings(edge_cmd: EdgeCommand) -> None:
    """Reject UTF-8 strings that cannot fit Nanopb's static firmware buffers."""
    limits = (
        ("source_node_id", edge_cmd.source_node_id, 32),
        ("location.zone_id", edge_cmd.location.zone_id, 16),
        ("diagnostic.raw_description", edge_cmd.diagnostic.raw_description, 128),
        ("field_action.actuator_id", edge_cmd.field_action.actuator_id, 32),
        ("field_action.treatment_chemical", edge_cmd.field_action.treatment_chemical, 48),
    )
    for field_name, value, max_size in limits:
        byte_length = len(value.encode("utf-8"))
        if byte_length >= max_size:
            raise ValueError(
                f"{field_name} is too large for Nanopb: "
                f"{byte_length} UTF-8 bytes, maximum is {max_size - 1}"
            )


# ---------------------------------------------------------------------------
# LLM FUNCTION CALLING / TOOL DEFINITIONS (OpenAI / Qwen / Anthropic Schema)
# ---------------------------------------------------------------------------

AGENT_TOOL_DEFINITIONS = [
    {
        "type": "function",
        "function": {
            "name": "dispatch_precision_farm_action",
            "description": (
                "Dispatches an autonomous field action to the Smart Rover 01. "
                "Translates high-level agronomic instructions (such as precision spot spraying, "
                "fertigation, or biological quarantine) into RTK cm/mm-accurate navigation "
                "coordinates and hardware actuator pulses."
            ),
            "parameters": {
                "type": "object",
                "properties": {
                    "target_lat": {
                        "type": "number",
                        "description": "RTK GNSS target latitude (e.g. -1.286389)",
                    },
                    "target_lon": {
                        "type": "number",
                        "description": "RTK GNSS target longitude (e.g. 36.817223)",
                    },
                    "zone_id": {
                        "type": "string",
                        "description": "Farm zone identifier (e.g. 'ZONE-B4')",
                    },
                    "row_id": {
                        "type": "integer",
                        "description": "Crop row number (e.g. 12)",
                    },
                    "issue_type": {
                        "type": "string",
                        "enum": [
                            "BLIGHT",
                            "PEST_INFESTATION",
                            "NUTRIENT_DEFICIENCY",
                            "FUNGAL_INFECTION",
                            "VIRAL_INFECTION",
                            "WATER_STRESS",
                            "ISSUE_UNKNOWN",
                        ],
                        "description": "Diagnosed crop anomaly or target need",
                    },
                    "severity": {
                        "type": "string",
                        "enum": ["NONE", "LOW", "MEDIUM", "HIGH"],
                        "description": "Severity level dictating dosage multiplier",
                    },
                    "custom_dosage_override": {
                        "type": "number",
                        "description": "Optional manual dosage override in ml/m² (set null for rule engine calculation)",
                    },
                },
                "required": ["target_lat", "target_lon", "zone_id", "row_id", "issue_type", "severity"],
            },
        },
    },
    {
        "type": "function",
        "function": {
            "name": "get_rover_telemetry",
            "description": "Queries real-time hardware status, RTK fix accuracy, and battery metrics of the rover.",
            "parameters": {
                "type": "object",
                "properties": {
                    "rover_id": {
                        "type": "string",
                        "description": "ID of rover (default: 'smart-rover-01')",
                    }
                },
                "required": ["rover_id"],
            },
        },
    },
]


# ---------------------------------------------------------------------------
# TOOL EXECUTION HANDLERS
# ---------------------------------------------------------------------------

def execute_dispatch_tool(
    target_lat: float,
    target_lon: float,
    zone_id: str,
    row_id: int,
    issue_type: str,
    severity: str,
    custom_dosage_override: Optional[float] = None,
) -> Dict[str, Any]:
    """
    Executes the dispatch_precision_farm_action tool call:
    1. Maps string enums to protobuf types.
    2. Runs deterministic actuator rules for chemical, dosage, and nozzle pressure.
    3. Assembles location-aware EdgeCommand protobuf.
    4. Serializes formatted instruction frame for the ESP32-S3 rover.
    """
    issue_enum = getattr(IssueType, issue_type, IssueType.ISSUE_UNKNOWN)
    severity_enum = getattr(Severity, severity, Severity.NONE)

    diag = DiagnosticData(
        issue_type=issue_enum,
        severity=severity_enum,
        confidence=0.95,
        raw_description=f"Agent tool dispatch: {issue_type} ({severity})",
    )

    edge_cmd = build_edge_command(
        diagnostic=diag,
        source_node_id="qwen-agent-planner",
        latitude=target_lat,
        longitude=target_lon,
        zone_id=zone_id,
        row_id=row_id,
    )

    # Optional manual override if agent explicitly requests specific dosage
    if custom_dosage_override is not None:
        edge_cmd.field_action.dosage_ml_per_sqm = float(custom_dosage_override)

    validate_esp32_command_strings(edge_cmd)

    # Execute simulation / real dispatch
    hardware_result = bot_simulator.execute_command(edge_cmd)

    # Nanopb consumes the complete EdgeCommand wire payload.  Keep the raw
    # bytes for serial/MQTT adapters and provide text-safe representations for
    # JSON-based tool callers.
    edge_command_proto_bytes = edge_cmd.SerializeToString()
    esp32_proto_hex_frame = f"HEX:{edge_command_proto_bytes.hex()}\n"
    esp32_binary_frame = build_esp32_binary_frame(edge_command_proto_bytes)

    # Generate the exact JSON line frame ready for transmission to ESP32-S3 over Serial/MQTT
    esp32_serial_frame = {
        "action": "DISPATCH",
        "lat": round(target_lat, 6),
        "lon": round(target_lon, 6),
        "zone": zone_id,
        "row": row_id,
        "chemical": edge_cmd.field_action.treatment_chemical,
        "dosage": round(edge_cmd.field_action.dosage_ml_per_sqm, 2),
        "nozzle": int(edge_cmd.field_action.nozzle_setting),
    }

    return {
        "status": "DISPATCHED_TO_ROVER",
        "target_location": {
            "latitude": target_lat,
            "longitude": target_lon,
            "zone_id": zone_id,
            "row_id": row_id,
        },
        "actuation_parameters": {
            "chemical": edge_cmd.field_action.treatment_chemical,
            "dosage_ml_per_sqm": edge_cmd.field_action.dosage_ml_per_sqm,
            "nozzle_setting": edge_cmd.field_action.nozzle_setting,
            "isolation_required": edge_cmd.field_action.isolation_required,
        },
        "esp32_serial_frame": json.dumps(esp32_serial_frame),
        "esp32_proto_hex_frame": esp32_proto_hex_frame,
        "esp32_binary_frame": esp32_binary_frame,
        "edge_command_proto_bytes": edge_command_proto_bytes,
        "edge_command_proto_base64": base64.b64encode(edge_command_proto_bytes).decode("ascii"),
        "hardware_execution": hardware_result,
        "edge_command_proto": MessageToDict(edge_cmd, preserving_proto_field_name=True),
    }


def execute_telemetry_tool(rover_id: str = "smart-rover-01") -> Dict[str, Any]:
    """
    Returns simulated real-time telemetry from the rover hardware.
    """
    return {
        "rover_id": rover_id,
        "timestamp_unix_ms": int(time.time() * 1000),
        "rtk_status": "FIXED_CARRIER_PHASE",
        "horizontal_accuracy_mm": 12.4,
        "current_position": {
            "latitude": -1.286350,
            "longitude": 36.817200,
        },
        "battery": {
            "voltage_v": 12.4,
            "current_a": 1.15,
            "percentage": 88,
        },
        "ultrasonic_distances_cm": {
            "front": 185.0,
            "rear": 210.0,
            "left": 95.0,
            "right": 102.0,
        },
        "actuator_status": "STANDBY",
    }


def handle_agent_tool_call(tool_name: str, arguments: Dict[str, Any]) -> Dict[str, Any]:
    """Router for executing incoming tool calls by name."""
    if tool_name == "dispatch_precision_farm_action":
        return execute_dispatch_tool(**arguments)
    elif tool_name == "get_rover_telemetry":
        return execute_telemetry_tool(**arguments)
    else:
        raise ValueError(f"Unknown agent tool: {tool_name}")
