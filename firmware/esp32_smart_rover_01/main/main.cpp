/**
 * ============================================================================
 * MiRIHI Smart Rover 01 — Autonomous Field Actuator Firmware
 * Platform : ESP32-S3 DevKit-C (Dual-Core Xtensa LX7 @ 240 MHz)
 * Toolchain: ESP-IDF v5.x  (native CMake / idf.py)
 *
 * Capabilities:
 *  1. Autonomous RTK GNSS Waypoint Navigation (cm-accurate)
 *  2. Dual-channel DRV8833 Skid-Steer Motor Control (LEDC PWM)
 *  3. 4-Directional Ultrasonic Obstacle Detection (FreeRTOS Core 0)
 *  4. Precision Chemical Sprayer & Fertigation Solenoid Actuator
 *  5. Serial / MQTT JSON EdgeCommand Dispatch & Telemetry Protocol
 *
 * Build:
 *   cd firmware/esp32_smart_rover_01
 *   idf.py set-target esp32s3
 *   idf.py -p <PORT> build flash monitor
 * ============================================================================
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "pb_decode.h"
#include "diagnostics.pb.h"

// ----------------------------------------------------------------------------
// LOGGING TAG
// ----------------------------------------------------------------------------
static const char *TAG = "SmartRover01";

// ----------------------------------------------------------------------------
// PIN CONFIGURATION & HARDWARE MAPPING
// ----------------------------------------------------------------------------

// DRV8833 Motor Driver Pins (Skid-Steer 2-Wheel Differential Drive)
#define PIN_MOTOR_L_IN1    GPIO_NUM_4
#define PIN_MOTOR_L_IN2    GPIO_NUM_5
#define PIN_MOTOR_R_IN3    GPIO_NUM_6
#define PIN_MOTOR_R_IN4    GPIO_NUM_7

// LEDC PWM — 20 kHz ultrasonic (zero audible motor whine), 8-bit resolution
#define PWM_FREQ           20000U
#define PWM_RES            LEDC_TIMER_8_BIT   // 0–255
#define CH_L_IN1           LEDC_CHANNEL_0
#define CH_L_IN2           LEDC_CHANNEL_1
#define CH_R_IN3           LEDC_CHANNEL_2
#define CH_R_IN4           LEDC_CHANNEL_3
#define LEDC_TIMER_IDX     LEDC_TIMER_0
#define LEDC_SPEED         LEDC_LOW_SPEED_MODE

// 4× Ultrasonic Obstacle Sensors (HC-SR04 / RCWL-1601)
// Shared trigger pin saves 3 GPIOs; individual echo pins on high-speed inputs
#define PIN_US_TRIG        GPIO_NUM_8
#define PIN_US_ECHO_FRONT  GPIO_NUM_9
#define PIN_US_ECHO_REAR   GPIO_NUM_10
#define PIN_US_ECHO_LEFT   GPIO_NUM_11
#define PIN_US_ECHO_RIGHT  GPIO_NUM_12

#define OBSTACLE_THRESHOLD_CM 25.0f   // Trigger safety halt if obstacle < 25 cm

// RTK GNSS Module (u-blox ZED-F9P over UART2)
#define PIN_GNSS_RX        GPIO_NUM_17   // ESP32 RX <- GNSS TX
#define PIN_GNSS_TX        GPIO_NUM_18   // ESP32 TX -> GNSS RX
#define GNSS_BAUD_RATE     38400
#define GNSS_UART_NUM      UART_NUM_2
#define GNSS_RX_BUF_SIZE   512

// Debug / Command UART (UART0 — USB CDC or TX0/RX0 header)
#define CMD_UART_NUM       UART_NUM_0
#define CMD_BAUD_RATE      115200
#define CMD_RX_BUF_SIZE    512
#define PROTO_MAX_PAYLOAD  mirihi_diagnostics_EdgeCommand_size
#define HEX_FRAME_MAX      (5 + (PROTO_MAX_PAYLOAD * 2) + 1)

// Actuator Drivers (Logic-Level N-Channel MOSFETs with Flyback Diodes)
#define PIN_PUMP_MOSFET    GPIO_NUM_13   // Diaphragm pump main relay/MOSFET
#define PIN_SOLENOID_VALVE GPIO_NUM_14   // Precision spray nozzle solenoid valve
#define PIN_STATUS_LED     GPIO_NUM_2    // Onboard diagnostics LED

// ----------------------------------------------------------------------------
// SYSTEM STATE & CONSTANTS
// ----------------------------------------------------------------------------

typedef enum {
    STATE_IDLE,
    STATE_NAVIGATING,
    STATE_ALIGNING,
    STATE_ACTUATING,
    STATE_OBSTACLE_HALT,
    STATE_ERROR
} RoverState;

static volatile RoverState current_state = STATE_IDLE;
static volatile bool emergency_stop = false;

// Navigation Waypoint Target (Received from Edge Agent Protobuf/JSON)
typedef struct {
    double target_lat;
    double target_lon;
    char   zone_id[16];
    int    row_id;
    char   treatment_chemical[48];
    float  dosage_ml_per_sqm;
    bool   isolation_required;
    int    nozzle_setting;      // 0: OFF, 1: MIST, 2: MEDIUM, 3: HIGH
    bool   has_active_mission;
} WaypointTarget;

static WaypointTarget active_mission = {
    .target_lat = 0.0,
    .target_lon = 0.0,
    .zone_id = "",
    .row_id = 0,
    .treatment_chemical = "",
    .dosage_ml_per_sqm = 0.0f,
    .isolation_required = false,
    .nozzle_setting = 0,
    .has_active_mission = false
};

// Current GNSS & Rover Pose
typedef struct {
    double current_lat;
    double current_lon;
    float  current_heading_deg;  // 0.0 - 359.9° from true north
    bool   rtk_fixed;            // True if Carrier Phase RTK Fix achieved
    int64_t last_fix_us;         // esp_timer_get_time()
} RoverPose;

static RoverPose current_pose = {0.0, 0.0, 0.0f, false, 0};

// Ultrasonic Distance Readings (cm)
typedef struct {
    float front_cm;
    float rear_cm;
    float left_cm;
    float right_cm;
} ObstacleDistances;

static ObstacleDistances obstacles = {999.0f, 999.0f, 999.0f, 999.0f};

// Calibrated Actuator Flow Rate: 15.0 ml/s for precision nozzle @ 3.0 bar
static const float NOZZLE_FLOW_RATE_ML_PER_SEC = 15.0f;
static const float TARGET_SPOT_AREA_SQM = 0.5f; // Precision spot area (0.5 m²)

static SemaphoreHandle_t poseMutex = NULL;

// ----------------------------------------------------------------------------
// MOTOR CONTROL PRIMITIVES (DRV8833 Skid-Steer H-Bridge via LEDC)
// ----------------------------------------------------------------------------

static void init_motors(void)
{
    // Configure LEDC timer
    ledc_timer_config_t timer_cfg = {
        .speed_mode      = LEDC_SPEED,
        .duty_resolution = PWM_RES,
        .timer_num       = LEDC_TIMER_IDX,
        .freq_hz         = PWM_FREQ,
        .clk_cfg         = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer_cfg));

    // Helper lambda-style struct for channel init
    struct { ledc_channel_t ch; gpio_num_t pin; } channels[] = {
        { CH_L_IN1, PIN_MOTOR_L_IN1 },
        { CH_L_IN2, PIN_MOTOR_L_IN2 },
        { CH_R_IN3, PIN_MOTOR_R_IN3 },
        { CH_R_IN4, PIN_MOTOR_R_IN4 },
    };

    for (int i = 0; i < 4; i++) {
        ledc_channel_config_t ch_cfg = {
            .gpio_num   = channels[i].pin,
            .speed_mode = LEDC_SPEED,
            .channel    = channels[i].ch,
            .intr_type  = LEDC_INTR_DISABLE,
            .timer_sel  = LEDC_TIMER_IDX,
            .duty       = 0,
            .hpoint     = 0,
        };
        ESP_ERROR_CHECK(ledc_channel_config(&ch_cfg));
    }
    ESP_LOGI(TAG, "DRV8833 LEDC PWM initialised @ %u Hz, 8-bit", PWM_FREQ);
}

static inline void ledc_set(ledc_channel_t ch, uint32_t duty)
{
    ledc_set_duty(LEDC_SPEED, ch, duty);
    ledc_update_duty(LEDC_SPEED, ch);
}

static void halt_motors(void)
{
    ledc_set(CH_L_IN1, 0);
    ledc_set(CH_L_IN2, 0);
    ledc_set(CH_R_IN3, 0);
    ledc_set(CH_R_IN4, 0);
}

static void set_motors(int speed_left, int speed_right)
{
    if (emergency_stop) {
        speed_left  = 0;
        speed_right = 0;
    }

    // Constrain to [-255, 255]
    if (speed_left  >  255) speed_left  =  255;
    if (speed_left  < -255) speed_left  = -255;
    if (speed_right >  255) speed_right =  255;
    if (speed_right < -255) speed_right = -255;

    // Left motor
    if (speed_left >= 0) {
        ledc_set(CH_L_IN1, (uint32_t)speed_left);
        ledc_set(CH_L_IN2, 0);
    } else {
        ledc_set(CH_L_IN1, 0);
        ledc_set(CH_L_IN2, (uint32_t)(-speed_left));
    }

    // Right motor
    if (speed_right >= 0) {
        ledc_set(CH_R_IN3, (uint32_t)speed_right);
        ledc_set(CH_R_IN4, 0);
    } else {
        ledc_set(CH_R_IN3, 0);
        ledc_set(CH_R_IN4, (uint32_t)(-speed_right));
    }
}

// ----------------------------------------------------------------------------
// GEODESIC NAVIGATION MATH (Haversine & Forward Bearing)
// ----------------------------------------------------------------------------

#define DEG_TO_RAD        (M_PI / 180.0)
#define RAD_TO_DEG        (180.0 / M_PI)
#define EARTH_RADIUS_M    6371000.0

static double compute_distance_meters(double lat1, double lon1,
                                      double lat2, double lon2)
{
    double dLat = (lat2 - lat1) * DEG_TO_RAD;
    double dLon = (lon2 - lon1) * DEG_TO_RAD;
    double a = sin(dLat / 2.0) * sin(dLat / 2.0) +
               cos(lat1 * DEG_TO_RAD) * cos(lat2 * DEG_TO_RAD) *
               sin(dLon / 2.0) * sin(dLon / 2.0);
    double c = 2.0 * atan2(sqrt(a), sqrt(1.0 - a));
    return EARTH_RADIUS_M * c;
}

static float compute_bearing_degrees(double lat1, double lon1,
                                     double lat2, double lon2)
{
    double phi1         = lat1 * DEG_TO_RAD;
    double phi2         = lat2 * DEG_TO_RAD;
    double delta_lambda = (lon2 - lon1) * DEG_TO_RAD;

    double y = sin(delta_lambda) * cos(phi2);
    double x = cos(phi1) * sin(phi2) - sin(phi1) * cos(phi2) * cos(delta_lambda);
    double theta = atan2(y, x);

    return (float)fmod((theta * RAD_TO_DEG + 360.0), 360.0);
}

// ----------------------------------------------------------------------------
// PRECISION ACTUATION (Fertigation & Spraying)
//
// BUG FIX (vs. original .ino):
//   Line 224 of esp32_smart_rover_01.ino was missing a semicolon after
//   `digitalWrite(PIN_SOLENOID_VALVE, HIGH)` — corrected here.
// ----------------------------------------------------------------------------

static void execute_precision_spray(float dosage_ml_per_sqm, int nozzle_mode)
{
    if (dosage_ml_per_sqm <= 0.0f || nozzle_mode == 0) {
        ESP_LOGI(TAG, "[ACTUATOR] Zero dosage or nozzle OFF. Standby mode.");
        return;
    }

    float total_volume_ml     = dosage_ml_per_sqm * TARGET_SPOT_AREA_SQM;
    uint32_t pulse_ms         = (uint32_t)((total_volume_ml / NOZZLE_FLOW_RATE_ML_PER_SEC) * 1000.0f);

    ESP_LOGI(TAG, "[ACTUATOR] Chemical: %s | Dosage: %.1f ml/m²",
             active_mission.treatment_chemical, dosage_ml_per_sqm);
    ESP_LOGI(TAG, "[ACTUATOR] Pulse: %lu ms (Delivering %.2f ml)",
             (unsigned long)pulse_ms, total_volume_ml);

    // 1. Prime / Energise high-pressure diaphragm pump
    gpio_set_level(PIN_PUMP_MOSFET, 1);
    vTaskDelay(pdMS_TO_TICKS(150));    // Pressure accumulator ramp-up

    // 2. Open solenoid valve for calibrated pulse  ← semicolon was missing in .ino
    gpio_set_level(PIN_SOLENOID_VALVE, 1);
    vTaskDelay(pdMS_TO_TICKS(pulse_ms));
    gpio_set_level(PIN_SOLENOID_VALVE, 0);

    // 3. Depressurise & shut off pump
    gpio_set_level(PIN_PUMP_MOSFET, 0);

    ESP_LOGI(TAG, "[ACTUATOR] Actuation sequence completed.");
}

// ----------------------------------------------------------------------------
// ULTRASONIC SENSOR DRIVER
// Uses esp_timer for microsecond-accurate pulse measurement (no delayMicros).
// ----------------------------------------------------------------------------

static float measure_ultrasonic_cm(gpio_num_t echo_pin)
{
    // Send 10 µs trigger pulse
    gpio_set_level(PIN_US_TRIG, 0);
    esp_rom_delay_us(2);
    gpio_set_level(PIN_US_TRIG, 1);
    esp_rom_delay_us(10);
    gpio_set_level(PIN_US_TRIG, 0);

    // Wait for echo HIGH (timeout 500 µs)
    int64_t t0 = esp_timer_get_time();
    while (gpio_get_level(echo_pin) == 0) {
        if ((esp_timer_get_time() - t0) > 500) return 999.0f;
    }

    // Measure echo pulse width (timeout 18 000 µs ~ 3 m max range)
    int64_t rise = esp_timer_get_time();
    while (gpio_get_level(echo_pin) == 1) {
        if ((esp_timer_get_time() - rise) > 18000) return 999.0f;
    }
    int64_t fall = esp_timer_get_time();

    float duration_us = (float)(fall - rise);
    return duration_us * 0.0343f / 2.0f;
}

// ----------------------------------------------------------------------------
// FREERTOS SAFETY TASK — Core 0
// Sweeps all 4 ultrasonic sensors ~15 Hz; applies emergency halt.
// ----------------------------------------------------------------------------

static void task_ultrasonic_safety(void *pvParameters)
{
    for (;;) {
        float front = measure_ultrasonic_cm(PIN_US_ECHO_FRONT);
        vTaskDelay(pdMS_TO_TICKS(15));
        float rear  = measure_ultrasonic_cm(PIN_US_ECHO_REAR);
        vTaskDelay(pdMS_TO_TICKS(15));
        float left  = measure_ultrasonic_cm(PIN_US_ECHO_LEFT);
        vTaskDelay(pdMS_TO_TICKS(15));
        float right = measure_ultrasonic_cm(PIN_US_ECHO_RIGHT);

        obstacles.front_cm = front;
        obstacles.rear_cm  = rear;
        obstacles.left_cm  = left;
        obstacles.right_cm = right;

        // Safety override: front obstacle while navigating
        if (current_state == STATE_NAVIGATING && front < OBSTACLE_THRESHOLD_CM) {
            emergency_stop = true;
            halt_motors();
            current_state = STATE_OBSTACLE_HALT;
            ESP_LOGW(TAG, "[SAFETY ALERT] Front obstacle at %.1f cm! Motors halted.", front);
        } else if (current_state == STATE_OBSTACLE_HALT &&
                   front >= (OBSTACLE_THRESHOLD_CM + 15.0f)) {
            // Hysteresis release
            emergency_stop = false;
            current_state  = STATE_NAVIGATING;
            ESP_LOGI(TAG, "[SAFETY RELEASE] Obstacle cleared. Resuming navigation.");
        }

        vTaskDelay(pdMS_TO_TICKS(40)); // ~15 Hz loop rate
    }
}

// ----------------------------------------------------------------------------
// COMMAND PARSER — Nanopb frames with legacy JSON fallback
//
// Example:
//   {"action":"DISPATCH","lat":-1.286389,"lon":36.817223,
//    "zone":"ZONE-B4","chemical":"BioFungicide_Sulfur","dosage":22.5,"nozzle":3}
// ----------------------------------------------------------------------------

static uint16_t crc16_ccitt(const uint8_t *payload, size_t length)
{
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

static bool apply_nanopb_command(const uint8_t *payload, size_t length)
{
    mirihi_diagnostics_EdgeCommand command = mirihi_diagnostics_EdgeCommand_init_zero;
    pb_istream_t stream = pb_istream_from_buffer(payload, length);
    if (!pb_decode(&stream, &mirihi_diagnostics_EdgeCommand_msg, &command)) {
        ESP_LOGW(TAG, "[CMD] Nanopb decode failed: %s", PB_GET_ERROR(&stream));
        return false;
    }

    if (!command.has_location || !command.has_field_action ||
        !command.field_action.trigger_actuator ||
        !isfinite(command.location.latitude) || !isfinite(command.location.longitude) ||
        command.location.latitude < -90.0 || command.location.latitude > 90.0 ||
        command.location.longitude < -180.0 || command.location.longitude > 180.0) {
        ESP_LOGW(TAG, "[CMD] Nanopb command failed location/action validation.");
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

    ESP_LOGI(TAG, "[CMD/PROTO] Waypoint: (%.6f, %.6f) | Chem: %s | Dose: %.1f ml/m²",
             active_mission.target_lat, active_mission.target_lon,
             active_mission.treatment_chemical, active_mission.dosage_ml_per_sqm);
    return true;
}

static int hex_value(uint8_t value)
{
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

static bool parse_hex_frame(const char *frame, size_t length)
{
    if (length < 5 || strncmp(frame, "HEX:", 4) != 0) return false;
    size_t hex_length = length - 4;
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

static void parse_incoming_command(const char *json_str)
{
    const char *lat_key  = strstr(json_str, "\"lat\":");
    const char *lon_key  = strstr(json_str, "\"lon\":");
    const char *chem_key = strstr(json_str, "\"chemical\":\"");
    const char *dose_key = strstr(json_str, "\"dosage\":");
    const char *noz_key  = strstr(json_str, "\"nozzle\":");

    if (lat_key && lon_key) {
        active_mission.target_lat = strtod(lat_key  + 6, NULL);
        active_mission.target_lon = strtod(lon_key  + 6, NULL);

        if (dose_key) {
            active_mission.dosage_ml_per_sqm = strtof(dose_key + 9, NULL);
        }
        if (noz_key) {
            active_mission.nozzle_setting = (int)strtol(noz_key + 9, NULL, 10);
        }
        if (chem_key) {
            const char *chem_start = chem_key + 12;
            const char *chem_end   = strchr(chem_start, '"');
            if (chem_end) {
                size_t len = (size_t)(chem_end - chem_start);
                if (len >= sizeof(active_mission.treatment_chemical)) {
                    len = sizeof(active_mission.treatment_chemical) - 1;
                }
                memcpy(active_mission.treatment_chemical, chem_start, len);
                active_mission.treatment_chemical[len] = '\0';
            }
        }

        active_mission.has_active_mission = true;
        current_state  = STATE_NAVIGATING;
        emergency_stop = false;

        ESP_LOGI(TAG, "[CMD] Waypoint: (%.6f, %.6f) | Chem: %s | Dose: %.1f ml/m²",
                 active_mission.target_lat, active_mission.target_lon,
                 active_mission.treatment_chemical, active_mission.dosage_ml_per_sqm);
    } else {
        ESP_LOGW(TAG, "[CMD] Unrecognised or malformed command — ignored.");
    }
}

// ----------------------------------------------------------------------------
// COMMAND UART TASK — reads binary, HEX, or legacy JSON on UART0 (Core 1)
// ----------------------------------------------------------------------------

static void task_command_reader(void *pvParameters)
{
    enum InputMode { INPUT_WAIT, INPUT_HEX, INPUT_JSON, INPUT_BINARY };
    InputMode mode = INPUT_WAIT;
    uint8_t frame[4 + PROTO_MAX_PAYLOAD + 2];
    size_t frame_length = 0;
    uint16_t binary_payload_length = 0;
    char text[HEX_FRAME_MAX];
    size_t text_length = 0;

    for (;;) {
        uint8_t byte = 0;
        if (uart_read_bytes(CMD_UART_NUM, &byte, 1, pdMS_TO_TICKS(10)) == 1) {
            if (mode == INPUT_WAIT) {
                if (byte == 'H') {
                    mode = INPUT_HEX;
                    text_length = 1;
                    text[0] = 'H';
                } else if (byte == '{') {
                    mode = INPUT_JSON;
                    text_length = 1;
                    text[0] = '{';
                } else if (byte == 0xA5) {
                    mode = INPUT_BINARY;
                    frame_length = 1;
                    frame[0] = byte;
                }
            } else if (mode == INPUT_HEX || mode == INPUT_JSON) {
                if (byte == '\n' || byte == '\r') {
                    text[text_length] = '\0';
                    if (mode == INPUT_HEX) {
                        parse_hex_frame(text, text_length);
                    } else {
                        parse_incoming_command(text);
                    }
                    mode = INPUT_WAIT;
                    text_length = 0;
                } else if (text_length + 1 < sizeof(text)) {
                    text[text_length++] = (char)byte;
                } else {
                    ESP_LOGW(TAG, "[CMD] Text frame exceeded buffer limit.");
                    mode = INPUT_WAIT;
                    text_length = 0;
                }
            } else {
                if (frame_length < sizeof(frame)) {
                    frame[frame_length++] = byte;
                } else {
                    ESP_LOGW(TAG, "[CMD] Binary frame exceeded buffer limit.");
                    mode = INPUT_WAIT;
                    frame_length = 0;
                    continue;
                }

                if (frame_length == 4) {
                    if (frame[1] != 0x5A) {
                        ESP_LOGW(TAG, "[CMD] Invalid binary frame marker.");
                        mode = INPUT_WAIT;
                        frame_length = 0;
                        continue;
                    }
                    binary_payload_length = (uint16_t)frame[2] |
                                            ((uint16_t)frame[3] << 8);
                    if (binary_payload_length == 0 || binary_payload_length > PROTO_MAX_PAYLOAD) {
                        ESP_LOGW(TAG, "[CMD] Invalid binary payload length: %u",
                                 binary_payload_length);
                        mode = INPUT_WAIT;
                        frame_length = 0;
                    }
                } else if (frame_length >= 6 &&
                           binary_payload_length > 0 &&
                           frame_length == (size_t)(6 + binary_payload_length)) {
                    uint16_t received_crc = (uint16_t)frame[4 + binary_payload_length] |
                                             ((uint16_t)frame[5 + binary_payload_length] << 8);
                    uint16_t calculated_crc = crc16_ccitt(frame + 4, binary_payload_length);
                    if (received_crc == calculated_crc) {
                        apply_nanopb_command(frame + 4, binary_payload_length);
                    } else {
                        ESP_LOGW(TAG, "[CMD] Binary CRC mismatch.");
                    }
                    mode = INPUT_WAIT;
                    frame_length = 0;
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

// ----------------------------------------------------------------------------
// MAIN NAVIGATION LOOP TASK (Core 1 — Arduino-equivalent "loop()")
// ----------------------------------------------------------------------------

static void task_nav_loop(void *pvParameters)
{
    for (;;) {
        switch (current_state) {
            case STATE_IDLE:
                halt_motors();
                break;

            case STATE_NAVIGATING: {
                if (!active_mission.has_active_mission) {
                    current_state = STATE_IDLE;
                    break;
                }

                // In field deployment, update current_pose from TinyGPS++ / UBX parser
                double dist_m = compute_distance_meters(
                    current_pose.current_lat, current_pose.current_lon,
                    active_mission.target_lat, active_mission.target_lon
                );

                // Arrival threshold: 0.05 m (5 cm) with RTK Fixed
                if (dist_m <= 0.05) {
                    ESP_LOGI(TAG, "[NAV] Waypoint reached within RTK threshold. Actuating.");
                    halt_motors();
                    current_state = STATE_ACTUATING;
                    break;
                }

                // Compute target bearing and heading error
                float target_bearing = compute_bearing_degrees(
                    current_pose.current_lat, current_pose.current_lon,
                    active_mission.target_lat, active_mission.target_lon
                );

                float heading_error = target_bearing - current_pose.current_heading_deg;
                while (heading_error >  180.0f) heading_error -= 360.0f;
                while (heading_error < -180.0f) heading_error += 360.0f;

                // Skid-steer proportional steering controller
                float Kp = 3.5f;
                int base_speed = 180;
                int correction = (int)(Kp * heading_error);

                int left_speed  = base_speed - correction;
                int right_speed = base_speed + correction;
                if (left_speed  >  255) left_speed  =  255;
                if (left_speed  < -255) left_speed  = -255;
                if (right_speed >  255) right_speed =  255;
                if (right_speed < -255) right_speed = -255;

                set_motors(left_speed, right_speed);
                break;
            }

            case STATE_ACTUATING:
                halt_motors();
                execute_precision_spray(active_mission.dosage_ml_per_sqm,
                                        active_mission.nozzle_setting);
                active_mission.has_active_mission = false;
                current_state = STATE_IDLE;
                ESP_LOGI(TAG, "[STATUS] Mission complete. STATE_IDLE.");
                break;

            case STATE_OBSTACLE_HALT:
                halt_motors();
                // Rover safely halted by FreeRTOS task_ultrasonic_safety
                break;

            case STATE_ERROR:
            default:
                halt_motors();
                break;
        }

        vTaskDelay(pdMS_TO_TICKS(20)); // 50 Hz control tick
    }
}

// ----------------------------------------------------------------------------
// GPIO INITIALISATION HELPER
// ----------------------------------------------------------------------------

static void init_gpio(void)
{
    // Ultrasonic trigger
    gpio_config_t trig_cfg = {
        .pin_bit_mask = (1ULL << PIN_US_TRIG),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&trig_cfg));

    // Ultrasonic echo pins
    gpio_config_t echo_cfg = {
        .pin_bit_mask = ((1ULL << PIN_US_ECHO_FRONT) |
                         (1ULL << PIN_US_ECHO_REAR)  |
                         (1ULL << PIN_US_ECHO_LEFT)  |
                         (1ULL << PIN_US_ECHO_RIGHT)),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&echo_cfg));

    // Actuator output pins
    gpio_config_t act_cfg = {
        .pin_bit_mask = ((1ULL << PIN_PUMP_MOSFET)    |
                         (1ULL << PIN_SOLENOID_VALVE)  |
                         (1ULL << PIN_STATUS_LED)),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&act_cfg));

    gpio_set_level(PIN_PUMP_MOSFET,    0);
    gpio_set_level(PIN_SOLENOID_VALVE, 0);
    gpio_set_level(PIN_STATUS_LED,     0);
}

// ----------------------------------------------------------------------------
// UART INITIALISATION HELPER
// ----------------------------------------------------------------------------

static void init_uarts(void)
{
    // --- Command UART (UART0, 115 200 baud) ---
    uart_config_t cmd_cfg = {
        .baud_rate  = CMD_BAUD_RATE,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_param_config(CMD_UART_NUM, &cmd_cfg));
    ESP_ERROR_CHECK(uart_driver_install(CMD_UART_NUM, CMD_RX_BUF_SIZE * 2, 0, 0, NULL, 0));

    // --- GNSS UART (UART2, 38 400 baud, custom RX/TX pins) ---
    uart_config_t gnss_cfg = {
        .baud_rate  = GNSS_BAUD_RATE,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_param_config(GNSS_UART_NUM, &gnss_cfg));
    ESP_ERROR_CHECK(uart_set_pin(GNSS_UART_NUM, PIN_GNSS_TX, PIN_GNSS_RX,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    ESP_ERROR_CHECK(uart_driver_install(GNSS_UART_NUM, GNSS_RX_BUF_SIZE * 2, 0, 0, NULL, 0));
}

// ----------------------------------------------------------------------------
// APP_MAIN — ESP-IDF entry point (replaces Arduino setup())
// ----------------------------------------------------------------------------

extern "C" void app_main(void)
{
    ESP_LOGI(TAG, "==================================================");
    ESP_LOGI(TAG, "MiRIHI Smart Rover 01 — RTK Autonomous Node Boot");
    ESP_LOGI(TAG, "ESP-IDF build | Target: ESP32-S3");
    ESP_LOGI(TAG, "==================================================");

    poseMutex = xSemaphoreCreateMutex();

    init_gpio();
    init_uarts();
    init_motors();
    halt_motors();

    ESP_LOGI(TAG, "Hardware initialised. Spawning FreeRTOS tasks...");

    // Safety task — Core 0, priority 5 (high, pre-empts nav loop)
    xTaskCreatePinnedToCore(
        task_ultrasonic_safety, "SafetyTask",
        4096, NULL, 5, NULL, 0
    );

    // Command reader task — Core 1, priority 3
    xTaskCreatePinnedToCore(
        task_command_reader, "CmdReader",
        4096, NULL, 3, NULL, 1
    );

    // Navigation loop task — Core 1, priority 2
    xTaskCreatePinnedToCore(
        task_nav_loop, "NavLoop",
        8192, NULL, 2, NULL, 1
    );

    ESP_LOGI(TAG, "DRV8833 Skid-Steer Ready | Safety Task @ Core 0");
    ESP_LOGI(TAG, "Awaiting EdgeCommand dispatch via UART0 (JSON)...");

    // app_main() returns — scheduler owns all tasks from here
}
