#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include "arduino_secrets.h" // Wifi Credentials
#include <Wire.h>
#include "time.h" 

// --- WiFi Configuration ---
const char* ssid = SECRET_SSID;
const char* password = SECRET_PASS;

// --- Splunk Configuration ---
const char* splunkServer = "http://192.168.128.224:8088/services/collector/event";
const char* splunkToken = SPLUNK_KEY;

// --- GPIO Pins for Xiao ESP32-C3 ---
#define RS485_EN_PIN D1  // DE/RE tied together
#define RS485_TX_PIN D6  // DI
#define RS485_RX_PIN D7  // RO (via voltage divider)
#define BATTERY_PIN A0   // D0
#define SLEEP_TIME_MIN 15 

// --- Modbus Variables ---
// Inquiry: Read 4 registers starting at 0x0000 (Hum, Temp, EC, pH)
byte soilRequest[] = {0x01, 0x03, 0x00, 0x00, 0x00, 0x04, 0x44, 0x09};
byte soilRes[13]; // Array to hold the clean, parsed response

// --- Time Configuration ---
const char* ntpServer = "jp.pool.ntp.org";
const long  gmtOffset_sec = 32400; 
const int   daylightOffset_sec = 0; 

void setup() {
  Serial.begin(115200);
  delay(2000);

  // 1. TURN ON THE RELAY FIRST
  pinMode(D2, OUTPUT);
  digitalWrite(D2, HIGH); // *CLICK* Power flows to the Boost Converter
  // 2. WAIT FOR SENSOR TO BOOT
  Serial.println("Relay ON. Waiting 2 seconds for NPK sensor to boot...");
  delay(2000); 
  
  // Initialize RS485
  Serial1.begin(9600, SERIAL_8N1, RS485_RX_PIN, RS485_TX_PIN);
  pinMode(RS485_EN_PIN, OUTPUT);
  digitalWrite(RS485_EN_PIN, LOW);
  Serial.println("RS485 Serial Initialized.");

  // --- MAINTENANCE MODE BLOCK ---
  pinMode(D3, INPUT_PULLUP); 
  if (digitalRead(D3) == LOW) {
    Serial.println("\n*** MAINTENANCE MODE ACTIVE ***");
    Serial.println("Jumper detected on D3. Staying awake for USB Upload...");
    while (true) { delay(1000); }
  }

  // Connect to WiFi
  Serial.print("Connecting to WiFi...");
  WiFi.begin(ssid, password);
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nWiFi Connected!");

  // --- Sync Time from Internet (WITH RETRY LOOP) ---
  configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);
  struct tm timeinfo;
  Serial.print("Syncing NTP Time...");
  int retry = 0;
  while (!getLocalTime(&timeinfo) && retry < 10) {
    Serial.print(".");
    delay(500);
    retry++;
  }
  Serial.println();
  
  char timeString[25];
  if (retry < 10) {
    strftime(timeString, sizeof(timeString), "%Y-%m-%d %H:%M:%S", &timeinfo);
    Serial.print("Current Time: "); Serial.println(timeString);
  } else {
    strcpy(timeString, "Time Sync Failed");
  }

  // Prepare JSON for Splunk
  StaticJsonDocument<256> doc;
  JsonObject event = doc.createNestedObject("event");
  event["timestamp"] = timeString;

  // Read Sensor Data
  Serial.print("Checking Soil Sensor... ");
  if (readSoilSensor()) {
    // Data is valid, parse the 13-byte soilRes array
    event["soil_hum"]  = ((soilRes[3] << 8) | soilRes[4]) / 10.0;
    event["soil_temp"] = ((soilRes[5] << 8) | soilRes[6]) / 10.0;
    event["soil_ec"]   = (soilRes[7] << 8) | soilRes[8];
    event["soil_ph"]   = ((soilRes[9] << 8) | soilRes[10]) / 10.0;
    Serial.println("OK! Data parsed.");
  } else {
    event["soil_error"] = "Timeout or Bad Data";
    Serial.println("FAILED! No valid Modbus frame found.");
  }

  // Check Battery Level
  float bV = getBatteryVoltage();
  event["battery_voltage"] = bV;
  event["battery_percent"] = getBatteryPercentage(bV);

  // Send to Splunk
  String jsonPayload;
  serializeJson(doc, jsonPayload);
  Serial.println("Payload: " + jsonPayload);
  sendToSplunk(jsonPayload);

  // Enter Deep Sleep
  Serial.println("Going to sleep for 15 minutes...");
  esp_sleep_enable_timer_wakeup(SLEEP_TIME_MIN * 60 * 1000000ULL);
  esp_deep_sleep_start();
}

void loop() {
  // Empty, deep sleep prevents loop from running
}

// --- IMPROVED ROBUST SENSOR READ FUNCTION ---
bool readSoilSensor() {
  // 1. Clear buffer of old noise
  while(Serial1.available()) Serial1.read();

  // 2. Transmit Request
  digitalWrite(RS485_EN_PIN, HIGH);
  delay(10);
  Serial1.write(soilRequest, sizeof(soilRequest));
  Serial1.flush();
  delayMicroseconds(500); // Wait for last bit to leave wire
  digitalWrite(RS485_EN_PIN, LOW);

  // 3. Wait for response
  delay(100); 

  // 4. Read everything into a temporary buffer
  byte tempBuffer[25];
  int bytesRead = 0;
  while (Serial1.available() && bytesRead < sizeof(tempBuffer)) {
    tempBuffer[bytesRead] = Serial1.read();
    bytesRead++;
  }

  // 5. Hunt for the Header (0x01, 0x03, 0x08 -> ID 1, Func 3, 8 Bytes Data)
  // We need at least 13 bytes total (3 header + 8 data + 2 CRC)
  for (int i = 0; i <= bytesRead - 13; i++) {
    if (tempBuffer[i] == 0x01 && tempBuffer[i+1] == 0x03 && tempBuffer[i+2] == 0x08) {
      // Header found! Copy the exact 13 valid bytes into our global soilRes array
      memcpy(soilRes, &tempBuffer[i], 13);
      return true; 
    }
  }
  
  return false; // Header not found or incomplete frame
}

float getBatteryVoltage() {
  float measured_mv = analogReadMilliVolts(BATTERY_PIN);
  return (measured_mv * 2.0) / 1000.0;
}

int getBatteryPercentage(float voltage) {
  int percentage = map(voltage * 100, 320, 420, 0, 100);
  if (percentage > 100) percentage = 100;
  if (percentage < 0) percentage = 0;
  return percentage;
}

void sendToSplunk(String jsonPayload) {
  if (WiFi.status() == WL_CONNECTED) {
    HTTPClient http;
    http.begin(splunkServer);
    http.addHeader("User-Agent", "ESP32-C3 Soil Sensor");
    http.addHeader("Content-Type", "application/json");
    
    String authHeader = "Splunk " + String(splunkToken);
    http.addHeader("Authorization", authHeader);
    
    Serial.print("Sending to Splunk... ");
    int httpResponseCode = http.POST(jsonPayload);
    
    if (httpResponseCode > 0) {
      Serial.print("HTTP Response: ");
      Serial.println(httpResponseCode);
    } else {
      Serial.print("Error Code: ");
      Serial.println(httpResponseCode);
    }
    http.end(); 
  }
}