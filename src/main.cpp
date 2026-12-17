#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <DHT.h>
#include <Wire.h>
#include <Adafruit_BMP280.h>
#include <time.h>
#include "esp_sleep.h"
#include "driver/gpio.h"
#include "secrets.h"

#define DHTPIN 10
#define DHTTYPE DHT22

#define BMP280_SDA  6
#define BMP280_SCL  7
#define BMP280_ADDR 0x76

// Safe ADC1 pins on ESP32-C6 (avoiding strapping pins GPIO4/5)
const int batteryAdcPin = 0;   // GPIO0 - battery voltage divider
const int currentAdcPin = 1;   // GPIO1 - ACS712-20A via voltage divider

// Relay & onboard RGB LED pins
const int relayPin = 3;      // GPIO3 controls camera charger relay (HIGH = energised)
const int rgbLedPin = 8;     // ESP32-C6-DevKitC-1 onboard addressable RGB LED (GPIO8)
int relayState = 0;          // 1 = energised, 0 = de-energised

// Persisted across deep sleep in RTC slow memory
RTC_DATA_ATTR time_t chargeStartEpoch = 0;
const time_t MAX_CHARGE_SECONDS = 3UL * 3600UL; // 3-hour max charge window

// ThingSpeak channel & MQTT settings
const char* channelId = "3382159";
const char* mqttServer = "mqtt3.thingspeak.com";
const int mqttPort = 1883;
const char* mqttClientId = MQTT_CLIENT_ID;
const char* mqttUsername = MQTT_USERNAME;
const char* mqttPassword = MQTT_PASSWORD;
const char* relayTopic = "channels/3382159/subscribe/fields/field6";

// ThingSpeak HTTP & Wi-Fi settings
const char* server = "api.thingspeak.com";
const char* ssid = WIFI_SSID;
const char* pass = WIFI_PASSWORD;
String apiKey = THINGSPEAK_WRITE_API_KEY;

// 15 minutes in microseconds (use ULL to avoid 32-bit overflow)
const uint64_t SLEEP_TIME_US = 900000000ULL;

// Battery voltage calibration from your ESP8266 sketch:
// ((AD * 3.29 / 1023.0) * 7.50797) + 0.082 + 0.007
const float BATTERY_SCALE = 7.50797f;
const float BATTERY_OFFSET_V = 0.089f; // 0.082 + 0.007

// ACS712-20A calibration:
// 100 mV/A sensitivity; divider = R_bottom / (R_top + R_bottom)
const float ACS_SENSITIVITY_MV_PER_A = 100.0f;
const float ACS_DIVIDER_RATIO = 18.0f / (10.0f + 18.0f);
const float ACS_ZERO_CURRENT_MV_SENSOR = 2500.0f; // Tune after measuring 0 A baseline
const int ADC_SAMPLES = 16;

float Voltage = 0.0f;
float CurrentAmps = 0.0f;
float Pressure = 0.0f;
bool bmpOK = false;

WiFiClient client;
PubSubClient mqttClient(client);
DHT dht(DHTPIN, DHTTYPE);
Adafruit_BMP280 bmp;

void setCameraRelay(bool energise) {
  relayState = energise ? 1 : 0;
  // Change HIGH/LOW below if your relay module is active-LOW
  digitalWrite(relayPin, energise ? HIGH : LOW);

  if (energise) {
    rgbLedWriteOrdered(rgbLedPin, LED_COLOR_ORDER_RGB, 0, 40, 0); // Green ON
    time_t now = time(nullptr);
    if (now >= 1700000000 && chargeStartEpoch == 0) {
      chargeStartEpoch = now;
    }
  } else {
    rgbLedWriteOrdered(rgbLedPin, LED_COLOR_ORDER_RGB, 0, 0, 0);  // OFF
    chargeStartEpoch = 0;
  }

  Serial.print("Camera charger relay: ");
  Serial.print(energise ? "ENERGISED (1)" : "DE-ENERGISED (0)");
  Serial.print(" | RGB LED: ");
  Serial.println(energise ? "GREEN" : "OFF");
  delay(200);
  Serial.flush();
}

void syncNtpTime() {
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  unsigned long start = millis();
  while (time(nullptr) < 1700000000 && (millis() - start) < 5000) {
    delay(200);
  }

  time_t now = time(nullptr);
  if (now >= 1700000000) {
    Serial.print("NTP synced epoch: ");
    Serial.println((long)now);
  } else {
    Serial.println("NTP sync timed out; proceeding without epoch time.");
  }
}

void enforceChargeTimer() {
  if (relayState != 1) {
    chargeStartEpoch = 0;
    return;
  }

  time_t now = time(nullptr);
  if (now < 1700000000) {
    return;
  }

  if (chargeStartEpoch == 0) {
    chargeStartEpoch = now;
    return;
  }

  time_t elapsed = now - chargeStartEpoch;
  Serial.print("Active charge elapsed (s): ");
  Serial.print((long)elapsed);
  Serial.print(" / ");
  Serial.println((long)MAX_CHARGE_SECONDS);

  if (elapsed >= MAX_CHARGE_SECONDS) {
    Serial.println("3-hour max charge timer reached -> forcing relay OFF.");
    setCameraRelay(false);
  }
}

int fetchLatestField6State() {
  if (WiFi.status() != WL_CONNECTED) {
    return -1;
  }

  WiFiClient httpClient;
  if (!httpClient.connect(server, 80)) {
    Serial.println("Failed to connect to ThingSpeak to read field6.");
    return -1;
  }

  httpClient.print("GET /channels/" + String(channelId) + "/fields/6/last.txt HTTP/1.1\r\n");
  httpClient.print("Host: " + String(server) + "\r\n");
  httpClient.print("Connection: close\r\n\r\n");

  unsigned long start = millis();
  while (!httpClient.available() && (millis() - start) < 5000) {
    delay(20);
  }

  String body = "";
  bool headersEnded = false;
  while (httpClient.available()) {
    String line = httpClient.readStringUntil('\n');
    if (!headersEnded) {
      if (line == "\r" || line.length() == 0) {
        headersEnded = true;
      }
    } else {
      body += line;
    }
  }
  httpClient.stop();

  body.trim();
  Serial.print("Latest field6 from ThingSpeak: '");
  Serial.print(body);
  Serial.println("'");

  if (body == "1") return 1;
  if (body == "0") return 0;
  return -1;
}

void onMqttMessage(char* topic, byte* payload, unsigned int length) {
  String msg;
  msg.reserve(length);
  for (unsigned int i = 0; i < length; i++) {
    msg += (char)payload[i];
  }
  msg.trim();

  Serial.print("MQTT [");
  Serial.print(topic);
  Serial.print("] -> ");
  Serial.println(msg);

  if (String(topic) == relayTopic) {
    if (msg == "1") {
      setCameraRelay(true);
    } else if (msg == "0") {
      setCameraRelay(false);
    } else {
      Serial.println("Ignored unexpected field6 payload.");
    }
  }
}

void connectAndPollRelayOnce() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Skipping MQTT poll: Wi-Fi not connected.");
    return;
  }

  mqttClient.setServer(mqttServer, mqttPort);
  mqttClient.setCallback(onMqttMessage);

  unsigned long start = millis();
  while (!mqttClient.connected() && (millis() - start) < 10000) {
    if (mqttClient.connect(mqttClientId, mqttUsername, mqttPassword)) {
      bool subOk = mqttClient.subscribe(relayTopic, 0); // ThingSpeak MQTT uses QoS 0
      Serial.print("MQTT connected! Subscribe field6: ");
      Serial.println(subOk ? "OK" : "FAILED");
    } else {
      delay(500);
    }
  }

  if (!mqttClient.connected()) {
    Serial.print("MQTT connect failed, rc=");
    Serial.println(mqttClient.state());
    return;
  }

  unsigned long listenStart = millis();
  while (mqttClient.connected() && (millis() - listenStart) < 3000) {
    mqttClient.loop();
    delay(20);
  }
  mqttClient.disconnect();
  Serial.println("MQTT poll finished.");
}

float readAveragedMilliVolts(int pin, int samples) {
  long totalMv = 0;
  for (int i = 0; i < samples; i++) {
    totalMv += analogReadMilliVolts(pin);
    delay(5);
  }
  return (float)totalMv / samples;
}

void enterDeepSleep() {
  if (relayState == 1) {
    digitalWrite(relayPin, HIGH);
    gpio_hold_en(GPIO_NUM_3);
  } else {
    gpio_hold_dis(GPIO_NUM_3);
    digitalWrite(relayPin, LOW);
  }

  Serial.println("Going into deep sleep...");
  delay(200);
  Serial.flush();
  esp_sleep_enable_timer_wakeup(SLEEP_TIME_US);
  esp_deep_sleep_start();
}

void setup() {
  // Release any previous GPIO3 hold before reconfiguring on wake
  gpio_hold_dis(GPIO_NUM_3);
  pinMode(relayPin, OUTPUT);
  digitalWrite(relayPin, LOW);
  rgbLedWriteOrdered(rgbLedPin, LED_COLOR_ORDER_RGB, 0, 0, 0);
  relayState = 0;

  Serial.begin(115200);
  Serial.setTimeout(2000);

  unsigned long serialWaitStart = millis();
  while (!Serial && (millis() - serialWaitStart) < 3000) {
    delay(50);
  }
  delay(500);
  Serial.println("\n\nStartup (ESP32-C6)!");

  // Configure ADC1 pins for up to ~3.3V input
  analogSetPinAttenuation(batteryAdcPin, ADC_11db);
  analogSetPinAttenuation(currentAdcPin, ADC_11db);

  dht.begin();

  // Initialize I2C and BMP280
  Wire.begin(BMP280_SDA, BMP280_SCL);
  if (!bmp.begin(BMP280_ADDR)) {
    Serial.print("BMP280 init failed at 0x");
    Serial.print(BMP280_ADDR, HEX);
    Serial.println("! Pressure will read 0.");
    bmpOK = false;
  } else {
    Serial.println("BMP280 initialised OK.");
    bmpOK = true;
  }

  // Connect to Wi-Fi
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  Serial.print("Connecting to ");
  Serial.println(ssid);
  WiFi.begin(ssid, pass);

  int wifiTimeout = 0;
  while (WiFi.status() != WL_CONNECTED && wifiTimeout < 40) {
    delay(500);
    Serial.print(".");
    wifiTimeout++;
  }
  Serial.println("");

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("WiFi connected");
    Serial.println(WiFi.localIP());
    syncNtpTime();
  } else {
    Serial.print("WiFi connection timeout! Status = ");
    Serial.println(WiFi.status());
  }
}

void loop() {
  delay(1500); // Allow DHT22 to settle after wake

  // 1. Sync relay & RGB LED with latest field6 value stored on ThingSpeak
  int desiredRelay = fetchLatestField6State();
  if (desiredRelay == 1) {
    setCameraRelay(true);
  } else if (desiredRelay == 0) {
    setCameraRelay(false);
  } else {
    Serial.println("Keeping current relayState due to missing/unexpected field6 value.");
  }

  // 2. Enforce 3-hour maximum charge timer after syncing state and clock
  enforceChargeTimer();

  // 3. Read sensors
  float h = dht.readHumidity();
  float t = dht.readTemperature();
  t = t - 1.2f; // DHT22 calibration offset

  // Battery voltage using calibrated ADC millivolts mapped to your 1023-step formula
  float battPinMv = readAveragedMilliVolts(batteryAdcPin, ADC_SAMPLES);
  float adEquivalent = (battPinMv / 3290.0f) * 1023.0f;
  Voltage = ((adEquivalent * 3.29f / 1023.0f) * BATTERY_SCALE) + BATTERY_OFFSET_V;

  // ACS712-20A current measurement
  float currentPinMv = readAveragedMilliVolts(currentAdcPin, ADC_SAMPLES);
  float sensorOutMv = currentPinMv / ACS_DIVIDER_RATIO;
  CurrentAmps = (sensorOutMv - ACS_ZERO_CURRENT_MV_SENSOR) / ACS_SENSITIVITY_MV_PER_A;

  // BMP280 pressure measurement
  Pressure = bmp.readPressure() / 100.0F; // Pa -> hPa
  Pressure = Pressure + 8.0F;             // BMP280 calibration offset
  if (!bmpOK || isnan(Pressure)) {
    Pressure = 0.0F;
    Serial.println("BMP280 read failed - pressure set to 0.");
  }

  if (isnan(h) || isnan(t)) {
    Serial.println("Failed to read from DHT sensor!");
    enterDeepSleep();
  }

  // 4. Upload sensor readings + actual relayState (field7) to ThingSpeak
  if (WiFi.status() == WL_CONNECTED && client.connect(server, 80)) {
    String postStr = "api_key=" + apiKey;
    postStr += "&field1=" + String(t, 1);
    postStr += "&field2=" + String(h, 0);
    postStr += "&field3=" + String(Voltage, 3);
    postStr += "&field4=" + String(Pressure, 1);
    postStr += "&field5=" + String(CurrentAmps, 2);
    postStr += "&field7=" + String(relayState);

    client.print("POST /update HTTP/1.1\r\n");
    client.print("Host: " + String(server) + "\r\n");
    client.print("Connection: close\r\n");
    client.print("X-THINGSPEAKAPIKEY: " + apiKey + "\r\n");
    client.print("Content-Type: application/x-www-form-urlencoded\r\n");
    client.print("Content-Length: " + String(postStr.length()) + "\r\n\r\n");
    client.print(postStr);

    unsigned long respStart = millis();
    while (!client.available() && (millis() - respStart) < 5000) {
      delay(20);
    }
    String tsResponse = "";
    while (client.available()) {
      tsResponse += (char)client.read();
    }
    tsResponse.trim();

    Serial.print("ThingSpeak HTTP response: ");
    Serial.println(tsResponse);

    Serial.print("Temperature: ");
    Serial.print(t, 1);
    Serial.print(" C, Humidity: ");
    Serial.print(h, 0);
    Serial.print("%, Voltage: ");
    Serial.print(Voltage, 3);
    Serial.print(" V, Pressure: ");
    Serial.print(Pressure, 1);
    Serial.print(" hPa, Current: ");
    Serial.print(CurrentAmps, 2);
    Serial.print(" A, RelayState (field7): ");
    Serial.print(relayState);
    Serial.println(" -> Sent to Thingspeak.");
  } else {
    Serial.println("ThingSpeak connect failed or Wi-Fi disconnected.");
  }

  client.stop();

  // 5. Optional live MQTT poll before sleeping
  connectAndPollRelayOnce();

  WiFi.disconnect(true);
  enterDeepSleep();
}