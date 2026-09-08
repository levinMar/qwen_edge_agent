/**
 * ============================================================================
 * MiRIHI Smart Rover 01 — Autonomous Field Actuator Firmware
 * Platform: ESP32-S3 DevKit-C (Dual-Core Xtensa LX7 @ 240MHz)
 * 
 * Capabilities:
 *  1. Autonomous RTK GNSS Waypoint Navigation (cm-accurate waypoint targeting)
 *  2. Dual-channel DRV8833 Skid-Steer Motor Control (ESP32 LEDC PWM)
 *  3. 4-Directional Ultrasonic Obstacle Detection (FreeRTOS Core 0 safety task)
 *  4. Precision Chemical Sprayer & Fertigation Solenoid Actuator
 *  5. Serial / MQTT JSON EdgeCommand Dispatch & Telemetry Protocol
 * ============================================================================
 */

#include <Arduino.h>
#include <HardwareSerial.h>
#include <math.h>
#include "pb_decode.h"
#include "diagnostics.pb.h"

// ----------------------------------------------------------------------------
// PIN CONFIGURATION & HARDWARE MAPPING
// ----------------------------------------------------------------------------

// DRV8833 Motor Driver Pins (Skid-Steer 2-Wheel Differential Drive)
#define PIN_MOTOR_L_IN1   4
#define PIN_MOTOR_L_IN2   5
#define PIN_MOTOR_R_IN3   6
#define PIN_MOTOR_R_IN4   7

// LEDC PWM Setup for DRV8833
#define PWM_FREQ          20000 // 20 kHz (ultrasonic, zero audible motor whine)
#define PWM_RES_BITS      8     // 8-bit resolution (0 - 255)
#define CH_L_IN1          0
#define CH_L_IN2          1
#define CH_R_IN3          2
#define CH_R_IN4          3

// 4× Ultrasonic Obstacle Sensors (HC-SR04 / RCWL-1601)
// Shared trigger pin saves 3 GPIOs; individual echo pins on high-speed inputs
#define PIN_US_TRIG       8
#define PIN_US_ECHO_FRONT 9
#define PIN_US_ECHO_REAR  10
#define PIN_US_ECHO_LEFT  11
#define PIN_US_ECHO_RIGHT 12

#define OBSTACLE_THRESHOLD_CM 25.0f // Trigger safety halt if obstacle within 25 cm
#define PROTO_MAX_PAYLOAD mirihi_diagnostics_EdgeCommand_size

// RTK GNSS Module (u-blox ZED-F9P over UART2)
#define PIN_GNSS_RX       17 // ESP32 RX2 <- GNSS TX1
#define PIN_GNSS_TX       18 // ESP32 TX2 -> GNSS RX1
#define GNSS_BAUD_RATE    38400

// Actuator Drivers (Logic-Level N-Channel MOSFETs with Flyback Diodes)
#define PIN_PUMP_MOSFET     13 // Diaphragm pump main relay/MOSFET
#define PIN_SOLENOID_VALVE  14 // Precision spray nozzle solenoid valve
#define PIN_STATUS_LED      2  // Onboard diagnostics LED

// ----------------------------------------------------------------------------
// SYSTEM STATE & CONSTANTS
// ----------------------------------------------------------------------------

enum RoverState {
    STATE_IDLE,
    STATE_NAVIGATING,
    STATE_ALIGNING,
    STATE_ACTUATING,
    STATE_OBSTACLE_HALT,
    STATE_ERROR
};

volatile RoverState current_state = STATE_IDLE;
volatile bool emergency_stop = false;

// Navigation Waypoint Target (Received from Edge Agent Protobuf/JSON)
struct WaypointTarget {
    double target_lat;
    double target_lon;
    char   zone_id[16];
    int    row_id;
    char   treatment_chemical[48];
    float  dosage_ml_per_sqm;
    bool   isolation_required;
    int    nozzle_setting; // 0: OFF, 1: MIST, 2: MEDIUM, 3: HIGH
    bool   has_active_mission;
} active_mission = {0.0, 0.0, "", 0, "", 0.0f, false, 0, false};

// Current GNSS & Rover Pose
struct RoverPose {
    double current_lat;
    double current_lon;
    float  current_heading_deg; // 0.0 - 359.9° from true north
    bool   rtk_fixed;           // True if Carrier Phase RTK Fix achieved
    unsigned long last_fix_ms;
} current_pose = {0.0, 0.0, 0.0f, false, 0};

// Ultrasonic Distance Readings (cm)
struct ObstacleDistances {
    float front_cm;
    float rear_cm;
    float left_cm;
    float right_cm;
} obstacles = {999.0f, 999.0f, 999.0f, 999.0f};

// Calibrated Actuator Flow Rate: 15.0 ml/sec for precision nozzle @ 3.0 bar
const float NOZZLE_FLOW_RATE_ML_PER_SEC = 15.0f;
const float TARGET_SPOT_AREA_SQM = 0.5f; // Precision spot spray target area (0.5 m²)

// Hardware Serial instance for RTK GNSS
HardwareSerial gnssSerial(2);

// RTOS Task Handles
TaskHandle_t TaskSafetyHandle = NULL;
SemaphoreHandle_t poseMutex = NULL;

// ----------------------------------------------------------------------------
// MOTOR CONTROL PRIMITIVES (DRV8833 Skid-Steer H-Bridge)
// ----------------------------------------------------------------------------

void init_motors() {
    ledcSetup(CH_L_IN1, PWM_FREQ, PWM_RES_BITS);
    ledcSetup(CH_L_IN2, PWM_FREQ, PWM_RES_BITS);
    ledcSetup(CH_R_IN3, PWM_FREQ, PWM_RES_BITS);
    ledcSetup(CH_R_IN4, PWM_FREQ, PWM_RES_BITS);

    ledcAttachPin(PIN_MOTOR_L_IN1, CH_L_IN1);
    ledcAttachPin(PIN_MOTOR_L_IN2, CH_L_IN2);
    ledcAttachPin(PIN_MOTOR_R_IN3, CH_R_IN3);
    ledcAttachPin(PIN_MOTOR_R_IN4, CH_R_IN4);

    ledcWrite(CH_L_IN1, 0);
    ledcWrite(CH_L_IN2, 0);
    ledcWrite(CH_R_IN3, 0);
    ledcWrite(CH_R_IN4, 0);
}

void set_motors(int speed_left, int speed_right) {
    if (emergency_stop) {
        speed_left = 0;
        speed_right = 0;
    }

    // Constrain to [-255, 255]
    speed_left = constrain(speed_left, -255, 255);
    speed_right = constrain(speed_right, -255, 255);

    // Left Motor
    if (speed_left >= 0) {
        ledcWrite(CH_L_IN1, speed_left);
        ledcWrite(CH_L_IN2, 0);
    } else {
        ledcWrite(CH_L_IN1, 0);
        ledcWrite(CH_L_IN2, abs(speed_left));
    }

    // Right Motor
    if (speed_right >= 0) {
        ledcWrite(CH_R_IN3, speed_right);
        ledcWrite(CH_R_IN4, 0);
    } else {
        ledcWrite(CH_R_IN3, 0);
        ledcWrite(CH_R_IN4, abs(speed_right));
    }
}

void halt_motors() {
    ledcWrite(CH_L_IN1, 0);
    ledcWrite(CH_L_IN2, 0);
    ledcWrite(CH_R_IN3, 0);
    ledcWrite(CH_R_IN4, 0);
}

// ----------------------------------------------------------------------------
// GEODESIC NAVIGATION MATH (Haversine & Forward Bearing)
// ----------------------------------------------------------------------------

#define DEG_TO_RAD (PI / 180.0)
#define RAD_TO_DEG (180.0 / PI)
#define EARTH_RADIUS_METERS 6371000.0

double compute_distance_meters(double lat1, double lon1, double lat2, double lon2) {
    double dLat = (lat2 - lat1) * DEG_TO_RAD;
    double dLon = (lon2 - lon1) * DEG_TO_RAD;
    double a = sin(dLat / 2.0) * sin(dLat / 2.0) +
               cos(lat1 * DEG_TO_RAD) * cos(lat2 * DEG_TO_RAD) *
               sin(dLon / 2.0) * sin(dLon / 2.0);
    double c = 2.0 * atan2(sqrt(a), sqrt(1.0 - a));
    return EARTH_RADIUS_METERS * c;
}

float compute_bearing_degrees(double lat1, double lon1, double lat2, double lon2) {
    double phi1 = lat1 * DEG_TO_RAD;
    double phi2 = lat2 * DEG_TO_RAD;
    double delta_lambda = (lon2 - lon1) * DEG_TO_RAD;

    double y = sin(delta_lambda) * cos(phi2);
    double x = cos(phi1) * sin(phi2) - sin(phi1) * cos(phi2) * cos(delta_lambda);
    double theta = atan2(y, x);

    float bearing = fmod((theta * RAD_TO_DEG + 360.0), 360.0);
    return bearing;
}

// ----------------------------------------------------------------------------
// PRECISION ACTUATION (Fertigation & Spraying)
// ----------------------------------------------------------------------------

void execute_precision_spray(float dosage_ml_per_sqm, int nozzle_mode) {
    if (dosage_ml_per_sqm <= 0.0f || nozzle_mode == 0) {
        Serial.println(F("[ACTUATOR] Zero dosage or nozzle OFF. Standby mode."));
        return;
    }

    // Calculate fluid volume required for target zone
    float total_volume_ml = dosage_ml_per_sqm * TARGET_SPOT_AREA_SQM;
    unsigned long pulse_duration_ms = (unsigned long)((total_volume_ml / NOZZLE_FLOW_RATE_ML_PER_SEC) * 1000.0f);

    Serial.printf("[ACTUATOR] Target Chemical: %s | Dosage: %.1f ml/m²\n", active_mission.treatment_chemical, dosage_ml_per_sqm);
    Serial.printf("[ACTUATOR] Pulse Duration: %lu ms (Delivering %.2f ml)\n", pulse_duration_ms, total_volume_ml);

    // 1. Prime / Energize High-Pressure Diaphragm Pump
    digitalWrite(PIN_PUMP_MOSFET, HIGH);
    delay(150); // Pressure accumulator ramp-up

    // 2. Open Solenoid Valve for calibrated pulse
    digitalWrite(PIN_SOLENOID_VALVE, HIGH); // BUG FIX: missing semicolon
    delay(pulse_duration_ms);
    digitalWrite(PIN_SOLENOID_VALVE, LOW);

    // 3. Depressurize & shut off pump
    digitalWrite(PIN_PUMP_MOSFET, LOW);

    Serial.println(F("[ACTUATOR] Actuation Sequence Completed Successfully."));
}

// ----------------------------------------------------------------------------
// ULTRASONIC SENSOR DRIVER & FREERTOS SAFETY TASK (CORE 0)
// ----------------------------------------------------------------------------

float measure_ultrasonic_distance_cm(uint8_t echo_pin) {
    // Send 10µs trigger pulse
    digitalWrite(PIN_US_TRIG, LOW);
    delayMicroseconds(2);
    digitalWrite(PIN_US_TRIG, HIGH);
    delayMicroseconds(10);
    digitalWrite(PIN_US_TRIG, LOW);

    // Measure echo pulse width (timeout 18000µs ~ 3 meters max)
    unsigned long duration = pulseIn(echo_pin, HIGH, 18000);
    if (duration == 0) return 999.0f; // No obstacle within range
    return (float)duration * 0.0343f / 2.0f;
}

void TaskUltrasonicSafety(void *pvParameters) {
    for (;;) {
        float front = measure_ultrasonic_distance_cm(PIN_US_ECHO_FRONT);
        vTaskDelay(pdMS_TO_TICKS(15));
        float rear  = measure_ultrasonic_distance_cm(PIN_US_ECHO_REAR);
        vTaskDelay(pdMS_TO_TICKS(15));
        float left  = measure_ultrasonic_distance_cm(PIN_US_ECHO_LEFT);
        vTaskDelay(pdMS_TO_TICKS(15));
        float right = measure_ultrasonic_distance_cm(PIN_US_ECHO_RIGHT);

        obstacles.front_cm = front;
        obstacles.rear_cm  = rear;
        obstacles.left_cm  = left;
        obstacles.right_cm = right;

        // Safety override check: Front obstacle detected while moving
        if (current_state == STATE_NAVIGATING && front < OBSTACLE_THRESHOLD_CM) {
            emergency_stop = true;
            halt_motors();
            current_state = STATE_OBSTACLE_HALT;
            Serial.printf("[SAFETY ALERT] Front obstacle detected at %.1f cm! Motors halted.\n", front);
        } else if (current_state == STATE_OBSTACLE_HALT && front >= (OBSTACLE_THRESHOLD_CM + 15.0f)) {
            // Hysteresis release
            emergency_stop = false;
            current_state = STATE_NAVIGATING;
            Serial.println(F("[SAFETY RELEASE] Obstacle cleared. Resuming waypoint navigation."));
        }

        vTaskDelay(pdMS_TO_TICKS(40)); // Loop rate ~15 Hz
    }
}

// ----------------------------------------------------------------------------
// COMMAND PARSER: Receives Nanopb frames with legacy JSON fallback
// ----------------------------------------------------------------------------

uint16_t crc16_ccitt(const uint8_t *payload, size_t length) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < length; ++i) {
        crc ^= (uint16_t)payload[i] << 8;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021)
                                  : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

bool apply_nanopb_command(const uint8_t *payload, size_t length) {
    mirihi_diagnostics_EdgeCommand command = mirihi_diagnostics_EdgeCommand_init_zero;
    pb_istream_t stream = pb_istream_from_buffer(payload, length);
    if (!pb_decode(&stream, &mirihi_diagnostics_EdgeCommand_msg, &command)) {
        Serial.printf("[CMD] Nanopb decode failed: %s\n", PB_GET_ERROR(&stream));
        return false;
    }

    if (!command.has_location || !command.has_field_action ||
        !command.field_action.trigger_actuator ||
        !isfinite(command.location.latitude) || !isfinite(command.location.longitude) ||
        command.location.latitude < -90.0 || command.location.latitude > 90.0 ||
        command.location.longitude < -180.0 || command.location.longitude > 180.0) {
        Serial.println(F("[CMD] Nanopb command failed validation."));
        return false;
    }

    active_mission.target_lat = command.location.latitude;
    active_mission.target_lon = command.location.longitude;
    active_mission.row_id = command.location.row_id;
    memcpy(active_mission.zone_id, command.location.zone_id, sizeof(active_mission.zone_id));
    active_mission.zone_id[sizeof(active_mission.zone_id) - 1] = '\0';
    memcpy(active_mission.treatment_chemical,
           command.field_action.treatment_chemical,
           sizeof(active_mission.treatment_chemical));
    active_mission.treatment_chemical[sizeof(active_mission.treatment_chemical) - 1] = '\0';
    active_mission.dosage_ml_per_sqm = command.field_action.dosage_ml_per_sqm;
    active_mission.isolation_required = command.field_action.isolation_required;
    active_mission.nozzle_setting = (int)command.field_action.nozzle_setting;
    active_mission.has_active_mission = true;
    current_state = STATE_NAVIGATING;
    emergency_stop = false;

    Serial.printf("[COMMAND/PROTO] Waypoint Target: (%.6f, %.6f) | Chem: %s | Dose: %.1f ml/m²\n",
                  active_mission.target_lat, active_mission.target_lon,
                  active_mission.treatment_chemical, active_mission.dosage_ml_per_sqm);
    return true;
}

int hex_value(uint8_t value) {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

bool parse_hex_frame(const String& frame) {
    if (!frame.startsWith("HEX:")) return false;
    size_t hex_length = frame.length() - 4;
    if ((hex_length & 1U) != 0 || hex_length / 2 > PROTO_MAX_PAYLOAD) return false;

    uint8_t payload[PROTO_MAX_PAYLOAD];
    for (size_t i = 0; i < hex_length / 2; ++i) {
        int high = hex_value((uint8_t)frame[4 + i * 2]);
        int low = hex_value((uint8_t)frame[5 + i * 2]);
        if (high < 0 || low < 0) return false;
        payload[i] = (uint8_t)((high << 4) | low);
    }
    return apply_nanopb_command(payload, hex_length / 2);
}

bool parse_binary_frame() {
    uint8_t header[4];
    if (Serial.readBytes(header, sizeof(header)) != sizeof(header) ||
        header[0] != 0xA5 || header[1] != 0x5A) return false;

    uint16_t payload_length = (uint16_t)header[2] | ((uint16_t)header[3] << 8);
    if (payload_length == 0 || payload_length > PROTO_MAX_PAYLOAD) return false;

    uint8_t payload[PROTO_MAX_PAYLOAD];
    uint8_t checksum[2];
    if (Serial.readBytes(payload, payload_length) != payload_length ||
        Serial.readBytes(checksum, sizeof(checksum)) != sizeof(checksum)) return false;

    uint16_t received = (uint16_t)checksum[0] | ((uint16_t)checksum[1] << 8);
    if (received != crc16_ccitt(payload, payload_length)) {
        Serial.println(F("[CMD] Binary CRC mismatch."));
        return false;
    }
    return apply_nanopb_command(payload, payload_length);
}

void parse_incoming_command(const String& json_str) {
    // Example format sent by Raspberry Pi bridge:
    // {"action":"DISPATCH","lat":-1.286389,"lon":36.817223,"zone":"ZONE-B4","chemical":"BioFungicide_Sulfur","dosage":22.5,"nozzle":3}
    
    int lat_idx = json_str.indexOf("\"lat\":");
    int lon_idx = json_str.indexOf("\"lon\":");
    int chem_idx = json_str.indexOf("\"chemical\":\"");
    int dose_idx = json_str.indexOf("\"dosage\":");
    int noz_idx = json_str.indexOf("\"nozzle\":");

    if (lat_idx != -1 && lon_idx != -1) {
        active_mission.target_lat = json_str.substring(lat_idx + 6, json_str.indexOf(',', lat_idx)).toDouble();
        active_mission.target_lon = json_str.substring(lon_idx + 6, json_str.indexOf(',', lon_idx)).toDouble();
        
        if (dose_idx != -1) {
            active_mission.dosage_ml_per_sqm = json_str.substring(dose_idx + 9, json_str.indexOf(',', dose_idx)).toFloat();
        }
        if (noz_idx != -1) {
            active_mission.nozzle_setting = json_str.substring(noz_idx + 9, json_str.indexOf('}', noz_idx)).toInt();
        }

        if (chem_idx != -1) {
            int chem_end = json_str.indexOf('"', chem_idx + 12);
            String chem_name = json_str.substring(chem_idx + 12, chem_end);
            strncpy(active_mission.treatment_chemical, chem_name.c_str(), sizeof(active_mission.treatment_chemical) - 1);
        }

        active_mission.has_active_mission = true;
        current_state = STATE_NAVIGATING;
        emergency_stop = false;

        Serial.printf("[COMMAND RECEIVED] Waypoint Target: (%.6f, %.6f) | Chem: %s | Dose: %.1f ml/m²\n",
                      active_mission.target_lat, active_mission.target_lon, active_mission.treatment_chemical, active_mission.dosage_ml_per_sqm);
    }
}

// ----------------------------------------------------------------------------
// ARDUINO SETUP & MAIN RTK NAVIGATION LOOP (CORE 1)
// ----------------------------------------------------------------------------

void setup() {
    Serial.begin(115200);
    Serial.setTimeout(100);
    gnssSerial.begin(GNSS_BAUD_RATE, SERIAL_8N1, PIN_GNSS_RX, PIN_GNSS_TX);

    pinMode(PIN_US_TRIG, OUTPUT);
    pinMode(PIN_US_ECHO_FRONT, INPUT);
    pinMode(PIN_US_ECHO_REAR, INPUT);
    pinMode(PIN_US_ECHO_LEFT, INPUT);
    pinMode(PIN_US_ECHO_RIGHT, INPUT);

    pinMode(PIN_PUMP_MOSFET, OUTPUT);
    pinMode(PIN_SOLENOID_VALVE, OUTPUT);
    pinMode(PIN_STATUS_LED, OUTPUT);
    digitalWrite(PIN_PUMP_MOSFET, LOW);
    digitalWrite(PIN_SOLENOID_VALVE, LOW);

    init_motors();
    halt_motors();

    poseMutex = xSemaphoreCreateMutex();

    // Spawn Ultrasonic Safety Task pinned to Core 0
    xTaskCreatePinnedToCore(
        TaskUltrasonicSafety,
        "SafetyTask",
        4096,
        NULL,
        2,              // High priority
        &TaskSafetyHandle,
        0               // Pin to Core 0 (leaving Core 1 for Nav and Comm)
    );

    Serial.println(F("=================================================="));
    Serial.println(F("MiRIHI Smart Rover 01 — RTK Autonomous Node Online"));
    Serial.println(F("DRV8833 Skid-Steer Ready | Safety Task Initialized"));
    Serial.println(F("=================================================="));
}

void loop() {
    // 1. Process incoming commands from Edge Agent / Pi Bridge
    if (Serial.available()) {
        if (Serial.peek() == 0xA5) {
            parse_binary_frame();
        } else {
            String line = Serial.readStringUntil('\n');
            line.trim();
            if (line.length() > 0) {
                if (!parse_hex_frame(line)) {
                    parse_incoming_command(line);
                }
            }
        }
    }

    // 2. Read and parse RTK GNSS NMEA sentences (mocked / real bridge)
    while (gnssSerial.available()) {
        char c = gnssSerial.read();
        // In full deployment, TinyGPS++ or UBX binary parser parses $GNGGA for RTK Fix
        // GGA field 6: 4 = RTK Fixed (sub-cm), 5 = RTK Float (decimeter)
    }

    // 3. Waypoint Navigation State Machine
    switch (current_state) {
        case STATE_IDLE:
            halt_motors();
            break;

        case STATE_NAVIGATING: {
            if (!active_mission.has_active_mission) {
                current_state = STATE_IDLE;
                break;
            }

            // In simulation/field, fetch latest RTK GNSS pose
            double dist_meters = compute_distance_meters(
                current_pose.current_lat, current_pose.current_lon,
                active_mission.target_lat, active_mission.target_lon
            );

            // Arrival threshold: 0.05 meters (5 cm) with RTK
            if (dist_meters <= 0.05) {
                Serial.println(F("[NAV] Target waypoint reached within RTK threshold! Halting for actuation."));
                halt_motors();
                current_state = STATE_ACTUATING;
                break;
            }

            // Compute target heading and heading error
            float target_bearing = compute_bearing_degrees(
                current_pose.current_lat, current_pose.current_lon,
                active_mission.target_lat, active_mission.target_lon
            );

            float heading_error = target_bearing - current_pose.current_heading_deg;
            while (heading_error > 180.0f)  heading_error -= 360.0f;
            while (heading_error < -180.0f) heading_error += 360.0f;

            // Skid-steer proportional steering controller
            float Kp = 3.5f;
            int base_speed = 180;
            int steering_correction = (int)(Kp * heading_error);

            int left_speed  = constrain(base_speed - steering_correction, -255, 255);
            int right_speed = constrain(base_speed + steering_correction, -255, 255);

            set_motors(left_speed, right_speed);
            break;
        }

        case STATE_ACTUATING:
            halt_motors();
            execute_precision_spray(active_mission.dosage_ml_per_sqm, active_mission.nozzle_setting);
            
            // Mark mission complete and return to idle
            active_mission.has_active_mission = false;
            current_state = STATE_IDLE;
            Serial.println(F("[STATUS] Mission complete. Rover in STATE_IDLE awaiting next dispatch."));
            break;

        case STATE_OBSTACLE_HALT:
            halt_motors();
            // Rover safely halted by FreeRTOS TaskUltrasonicSafety
            break;

        case STATE_ERROR:
        default:
            halt_motors();
            break;
    }

    delay(20); // 50 Hz control loop tick
}
