[esp32_c6_solar_charge_telemetry_node_readme.md](https://github.com/user-attachments/files/36517500/esp32_c6_solar_charge_telemetry_node_readme.md)
# ESP32-C6 Solar Charge & Environmental Telemetry Node

A low-power remote telemetry and camera charger relay controller running on an **ESP32-C6** (`ESP32-C6-DevKitC-1`) using the Arduino framework in PlatformIO. On each wake cycle, the node reads environmental and electrical sensors, synchronizes the charger relay command from ThingSpeak (`field6`), enforces a 3-hour maximum charge timer across deep sleep using NTP and RTC memory, drives visual status on the onboard RGB LED (`GPIO8`), latches `GPIO3` across deep sleep when energised, and uploads telemetry plus live relay state (`field7`) to ThingSpeak before sleeping for 15 minutes.

## Hardware & Pinout

| Signal / Peripheral | ESP32-C6 Pin | Notes / Configuration |
| :--- | :--- | :--- |
| Battery voltage divider | `GPIO0` | ADC1 (`ADC_11db`), averaged over 16 samples |
| ACS712-20A current sensor divider | `GPIO1` | ADC1 (`ADC_11db`), averaged over 16 samples |
| Camera charger relay control | `GPIO3` | Digital output (`HIGH` = energised); pad hold enabled across deep sleep when active |
| Onboard RGB LED | `GPIO8` | Addressable LED driven with `rgbLedWriteOrdered(..., LED_COLOR_ORDER_RGB, ...)` |
| BMP280 I2C `SDA` | `GPIO6` | I2C address `0x76` |
| BMP280 I2C `SCL` | `GPIO7` | I2C address `0x76` |
| DHT22 temperature/humidity | `GPIO10` | Settled for 1.5 s on wake before reading |
| Deep-sleep timer | Internal RTC | 15 minutes (`900000000ULL` microseconds) |

## ThingSpeak Channel & Field Mapping

* **Channel ID:** `3382159` (`api.thingspeak.com` over HTTP port `80`, plus MQTT on `mqtt3.thingspeak.com:1883`)
* **`field1`:** Temperature (`°C`, DHT22 with `-1.2 °C` calibration offset)
* **`field2`:** Relative humidity (`%`, DHT22)
* **`field3`:** Battery voltage (`V`, scaled via resistive divider and calibration constants)
* **`field4`:** Barometric pressure (`hPa`, BMP280 converted from Pa with `+8.0 hPa` offset)
* **`field5`:** Current (`A`, ACS712-20A via divider and zero-current offset)
* **`field6`:** Incoming relay command (`1` = energise, `0` = de-energise), queried on wake via `/channels/3382159/fields/6/last.txt` and also polled via MQTT (`channels/3382159/subscribe/fields/field6`)
* **`field7`:** Outgoing relay state feedback (`1` or `0`) reported in each `POST /update` payload

## Execution Lifecycle

* **Startup & Wake (`setup()`):**
  * Releases any latched `GPIO3` pad hold (`gpio_hold_dis(GPIO_NUM_3)`), sets `GPIO3` `LOW`, turns the `GPIO8` RGB LED off, and initializes USB CDC serial (`115200` baud).
  * Configures ADC1 attenuation (`ADC_11db`) on `GPIO0` and `GPIO1`, initializes DHT22 and BMP280 (`0x76`), connects to Wi-Fi (`WiFi.setSleep(false)`), and syncs epoch time via NTP (`pool.ntp.org`, `time.nist.gov`).
* **State Sync & 3-Hour Charge Guard (`loop()`):**
  * Fetches the latest `field6` state from ThingSpeak and calls `setCameraRelay(true/false)` to update `relayState`, `GPIO3`, and the green `GPIO8` status LED.
  * Runs `enforceChargeTimer()` using `RTC_DATA_ATTR time_t chargeStartEpoch` and `MAX_CHARGE_SECONDS` (`3UL * 3600UL` = 10,800 seconds): if the relay has been active for 3 hours or longer once NTP time is synced, it forces the relay off (`setCameraRelay(false)`) and clears `chargeStartEpoch`.
* **Sensor Read, Upload & Sleep:**
  * Reads temperature, humidity, battery voltage, current, and pressure, then sends `fields 1–5` and `field7` via HTTP `POST /update` to ThingSpeak.
  * Performs a short MQTT poll on `field6`, disconnects Wi-Fi, latches `GPIO3` `HIGH` with `gpio_hold_en(GPIO_NUM_3)` if `relayState == 1` (or clears the hold if `0`), and enters 15-minute deep sleep (`esp_deep_sleep_start()`).

## Project Configuration & Build

* **IDE / Build System:** VS Code with PlatformIO and the Arduino framework for ESP32-C6.
* **Serial Ports (`platformio.ini`):** `upload_port = COM5` and `monitor_port = COM13` at `115200` baud, with `-DARDUINO_USB_MODE=1` and `-DARDUINO_USB_CDC_ON_BOOT=1` enabled in `build_flags`.
* **Libraries (`lib_deps`):** `adafruit/DHT sensor library`, `adafruit/Adafruit Unified Sensor`, `adafruit/Adafruit BMP280 Library`, and `knolleary/PubSubClient`.

## Calibration & Deployment Notes

* **Zero-Current & Voltage Calibration:** Tune `ACS_ZERO_CURRENT_MV_SENSOR`, `ACS_DIVIDER_RATIO`, `BATTERY_SCALE`, and `BATTERY_OFFSET_V` against multimeter and known-load measurements before unattended solar deployment.
* **Power & Hardware Safety:** Because `GPIO3` is held `HIGH` across deep sleep when charging is active and the `GPIO8` RGB LED is illuminated when energised, verify relay coil draw, wiring insulation, and battery/charge-controller protections for multi-hour unattended operation.
