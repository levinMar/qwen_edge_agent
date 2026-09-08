## ESP Firmware

### ✅ 1. Fix missing CMakeLists.txt so firmware can be flashed to ESP32-S3

**Status: DONE**

The project now ships a proper **ESP-IDF v5.x CMake build system** alongside the
original Arduino `.ino` file. Either toolchain can be used to flash the board.

---

#### Files added / changed

| File | Purpose |
|---|---|
| `CMakeLists.txt` | Top-level ESP-IDF project file; sets `IDF_TARGET = esp32s3` |
| `main/CMakeLists.txt` | `idf_component_register()` for the `main` component |
| `main/main.cpp` | Full ESP-IDF C++ port of the firmware (replaces Arduino-specific APIs with IDF drivers) |
| `sdkconfig.defaults` | ESP32-S3 defaults: 240 MHz, FreeRTOS SMP, BT disabled, WDT=15 s |
| `esp32_smart_rover_01.ino` | **Bug fixed**: missing semicolon after `digitalWrite(PIN_SOLENOID_VALVE, HIGH)` on line 224 |

---

#### Original error (resolved)

```
CMake Error: The source directory "C:/Users/Administrator/Desktop/qwen_edge_agents"
does not appear to contain CMakeLists.txt.
```

The CMake build was being invoked from the **repo root** instead of the firmware
subdirectory. A `CMakeLists.txt` was added at
`firmware/esp32_smart_rover_01/CMakeLists.txt` so the build target is now correct.

---

#### How to build & flash (ESP-IDF path — recommended)

**Prerequisites**: Espressif ESP-IDF v5.x installed and activated
(`C:\Espressif\frameworks\esp-idf-v5.x\export.ps1` or equivalent).

```powershell
# 1. Navigate to the firmware project
cd firmware\esp32_smart_rover_01

# 2. Set the target (only needed once; writes sdkconfig)
idf.py set-target esp32s3

# 3. Build, flash, and open serial monitor
idf.py -p COM<N> build flash monitor
```

Replace `COM<N>` with the actual COM port of your ESP32-S3 DevKit-C
(Device Manager → Ports).

#### How to build & flash (Arduino IDE path — still valid)

1. Open `esp32_smart_rover_01.ino` in Arduino IDE 2.x.
2. Install **ESP32 Arduino Core** (`esp32` by Espressif) via Boards Manager.
3. Select **ESP32S3 Dev Module** as the board.
4. Set **Partition Scheme** → *Default 4MB* (or your flash size).
5. Upload.
