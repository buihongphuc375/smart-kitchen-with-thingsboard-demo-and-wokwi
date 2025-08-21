/*
  ESP32 -> ThingsBoard (MQTT)
  - Telemetry: temperature, humidity, gas_value, gas_status, fire_status, gas_fire_status
  - Events: gas_event, flame_event
  - RPC methods: setLed1, setLed2, setBuzzer, setRelay, setServo, checkFireStatus, setRelay2
*/

#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <ESP32Servo.h>
#include "DHT.h"

// ===== Config mạng & ThingsBoard =====
const char* WIFI_SSID = "Phuc";
const char* WIFI_PASS = "12345678";
const char* THINGSBOARD_SERVER = "demo.thingsboard.io";
const int THINGSBOARD_PORT = 1883;
const char* ACCESS_TOKEN = "TPniKPdPDkZz30sBNLNo";

// ===== Chân kết nối =====
#define FLAME_SENSOR 34  // digital input (LOW = flame)
#define MQ2_SENSOR 33    // analog input (0..4095)
#define DHTPIN 32
#define LED1 23
#define LED2 21
#define BUZZER 22
#define SERVO_PIN 4
#define RELAY 15
#define RELAY2 2  // NEW: relay điều khiển quạt (IN2 module relay)

// ===== Servo =====
Servo servo;
int servoDefaultPos = 0;
int servoActivePos = 90;

// ===== DHT =====
#define DHTTYPE DHT11
DHT dht(DHTPIN, DHTTYPE);

// ===== MQTT client =====
WiFiClient espClient;
PubSubClient client(espClient);

unsigned long lastTelemetry = 0;
const unsigned long TELEMETRY_INTERVAL = 1000;  // ms

// manual flags từ RPC
bool manualLed1 = false;
bool manualLed2 = true;  // default ON
bool manualBuzzer = false;
bool manualRelay = false;
bool manualServo = false;
bool manualRelay2 = false;  // NEW: manual control cho relay2 (quạt)

// blink helper
unsigned long lastBlink = 0;
bool blinkState = false;

// detection states & timers
unsigned long lastInactiveFlame = 0;
unsigned long lastInactiveGas = 0;
bool flameActive = false;
bool gasActive = false;

// lưu giá trị temp/hum gần nhất để syncSwitchAttributes có thể dùng
float lastTemp = 0.0;
float lastHum = 0.0;

// ===== helper: publish 1 attribute bool =====
void publishAttrBool(const char* key, bool value) {
  StaticJsonDocument<64> doc;
  doc[key] = value;
  char buf[64];
  size_t n = serializeJson(doc, buf);
  client.publish("v1/devices/me/attributes", buf, n);
}

// ===== đồng bộ trạng thái cho Switch Control (UI-friendly, không nhấp nháy) =====
// - led1 & buzzer: coi là ON khi có manual ON hoặc có GAS/FIRE
// - led2: OFF nếu FIRE, ON nếu chỉ GAS, còn lại theo manualLed2
// - relay: ON khi FIRE hoặc manualRelay
// - servo: OPEN khi GAS/FIRE hoặc manualServo
// - relay2: ON khi manualRelay2 OR (temperature>35 OR humidity>70)
void syncSwitchAttributes(bool gas_status, bool fire_status, float temperature, float humidity) {
  bool ui_led1 = manualLed1 || gas_status || fire_status;
  bool ui_buzzer = manualBuzzer || gas_status || fire_status;

  bool ui_led2;
  if (fire_status) ui_led2 = false;
  else if (gas_status) ui_led2 = true;
  else ui_led2 = manualLed2;

  bool ui_relay = fire_status || manualRelay;
  bool ui_servo = gas_status || fire_status || manualServo;

  bool ui_relay2 = manualRelay2 || ((temperature > 35.0) || (humidity > 70.0));  // NEW

  static bool last_led1 = false, last_led2 = true, last_buzzer = false, last_relay = false, last_servo = false, last_relay2 = false;

  if (ui_led1 != last_led1) {
    publishAttrBool("led1", ui_led1);
    last_led1 = ui_led1;
  }
  if (ui_led2 != last_led2) {
    publishAttrBool("led2", ui_led2);
    last_led2 = ui_led2;
  }
  if (ui_buzzer != last_buzzer) {
    publishAttrBool("buzzer", ui_buzzer);
    last_buzzer = ui_buzzer;
  }
  if (ui_relay != last_relay) {
    publishAttrBool("relay", ui_relay);
    last_relay = ui_relay;
  }
  if (ui_servo != last_servo) {
    publishAttrBool("servo", ui_servo);
    last_servo = ui_servo;
  }
  if (ui_relay2 != last_relay2) {
    publishAttrBool("relay2", ui_relay2);
    last_relay2 = ui_relay2;
  }  // NEW
}

void blinkLEDandBuzzer() {
  if (millis() - lastBlink >= 1000) {
    blinkState = !blinkState;
    if (!manualLed1) digitalWrite(LED1, blinkState);
    if (!manualBuzzer) digitalWrite(BUZZER, blinkState);
    lastBlink = millis();
  }
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String sTopic = String(topic);
  String msg;
  for (unsigned int i = 0; i < length; i++) msg += (char)payload[i];

  String responseTopic = sTopic;
  responseTopic.replace("/request/", "/response/");

  StaticJsonDocument<256> doc;
  DeserializationError err = deserializeJson(doc, msg);
  if (err) {
    String resp = "{\"error\":\"bad_json\"}";
    client.publish(responseTopic.c_str(), resp.c_str());
    return;
  }

  const char* method = doc["method"];
  JsonVariant params = doc["params"];

  StaticJsonDocument<128> respDoc;

  if (method == nullptr) {
    respDoc["error"] = "no_method";
  } else if (strcmp(method, "setLed1") == 0) {
    bool v = params.as<bool>();
    manualLed1 = v;
    digitalWrite(LED1, manualLed1 ? HIGH : LOW);
    respDoc["result"] = true;

  } else if (strcmp(method, "setLed2") == 0) {
    bool v = params.as<bool>();
    manualLed2 = v;
    digitalWrite(LED2, manualLed2 ? HIGH : LOW);
    respDoc["result"] = true;

  } else if (strcmp(method, "setBuzzer") == 0) {
    bool v = params.as<bool>();
    manualBuzzer = v;
    digitalWrite(BUZZER, manualBuzzer ? HIGH : LOW);
    respDoc["result"] = true;

  } else if (strcmp(method, "setRelay") == 0) {
    bool v = params.as<bool>();
    manualRelay = v;
    digitalWrite(RELAY, manualRelay ? HIGH : LOW);
    respDoc["result"] = true;

  } else if (strcmp(method, "setServo") == 0) {
    bool v = params.as<bool>();
    manualServo = v;
    servo.write(manualServo ? servoActivePos : servoDefaultPos);
    respDoc["result"] = true;

  } else if (strcmp(method, "checkFireStatus") == 0) {
    int fire_status = (digitalRead(FLAME_SENSOR) == LOW) ? 1 : 0;
    respDoc["result"] = fire_status;
  } else if (strcmp(method, "checkStatus") == 0) {
    int gas_status = (analogRead(MQ2_SENSOR) > 500) ? 1 : 0;
    respDoc["gas_status"] = gas_status;
  } else if (strcmp(method, "setRelay2") == 0) {  // NEW RPC for fan
    bool v = params.as<bool>();
    manualRelay2 = v;
    digitalWrite(RELAY2, manualRelay2 ? HIGH : LOW);
    respDoc["result"] = true;

  } else {
    respDoc["error"] = "unknown_method";
  }

  char respBuf[128];
  size_t rn = serializeJson(respDoc, respBuf);
  client.publish(responseTopic.c_str(), respBuf, rn);

  // đồng bộ ngay sau khi có RPC (dùng trạng thái gasActive/flameActive và lastTemp/lastHum)
  syncSwitchAttributes(gasActive, flameActive, lastTemp, lastHum);
}

void connectMQTT() {
  while (!client.connected()) {
    Serial.print("Connecting MQTT...");
    if (client.connect("ESP32Client", ACCESS_TOKEN, NULL)) {
      Serial.println("connected");
      client.subscribe("v1/devices/me/rpc/request/+");

      // Gửi attributes mặc định (để Switch có trạng thái ban đầu)
      StaticJsonDocument<128> attrDoc;
      attrDoc["led1"] = false;
      attrDoc["led2"] = true;
      attrDoc["buzzer"] = false;
      attrDoc["relay"] = false;
      attrDoc["servo"] = false;
      attrDoc["relay2"] = false;  // NEW
      char attrBuf[128];
      size_t attrLen = serializeJson(attrDoc, attrBuf);
      client.publish("v1/devices/me/attributes", attrBuf, attrLen);
      Serial.println("Default attributes sent!");
    } else {
      Serial.print("failed, rc=");
      Serial.print(client.state());
      Serial.println(" try again in 2s");
      delay(2000);
    }
  }
}

void setupPinsAndDefaults() {
  pinMode(FLAME_SENSOR, INPUT);
  pinMode(MQ2_SENSOR, INPUT);
  pinMode(LED1, OUTPUT);
  pinMode(LED2, OUTPUT);
  pinMode(BUZZER, OUTPUT);
  pinMode(RELAY, OUTPUT);
  pinMode(RELAY2, OUTPUT);  // NEW

  digitalWrite(LED1, LOW);
  digitalWrite(LED2, HIGH);  // default ON
  digitalWrite(BUZZER, LOW);
  digitalWrite(RELAY, LOW);
  digitalWrite(RELAY2, LOW);  // NEW default OFF
}

void setup() {
  Serial.begin(115200);
  delay(100);

  setupPinsAndDefaults();

  servo.attach(SERVO_PIN);
  servo.write(servoDefaultPos);

  dht.begin();

  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("Connecting WiFi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(300);
    Serial.print(".");
  }
  Serial.println("\nWiFi connected");

  client.setServer(THINGSBOARD_SERVER, THINGSBOARD_PORT);
  client.setCallback(mqttCallback);
  connectMQTT();
}

void publishTelemetry(float temperature, float humidity, int gasValue, bool fireDetected, String alertType) {
  StaticJsonDocument<256> doc;
  doc["temperature"] = temperature;
  doc["humidity"] = humidity;
  doc["gas_value"] = gasValue;
  doc["gas_status"] = (gasValue > 500) ? 1 : 0;
  doc["fire_status"] = fireDetected ? 1 : 0;
  doc["gas_fire_status"] = alertType;  // "gas","fire","gas+fire","none"

  char buffer[256];
  size_t n = serializeJson(doc, buffer);
  client.publish("v1/devices/me/telemetry", buffer, n);
}

void publishEvent(const char* key, int value) {
  StaticJsonDocument<128> ev;
  ev[key] = value;
  char eb[128];
  size_t en = serializeJson(ev, eb);
  client.publish("v1/devices/me/telemetry", eb, en);
}

void loop() {
  if (!client.connected()) connectMQTT();
  client.loop();

  unsigned long now = millis();
  if (now - lastTelemetry >= TELEMETRY_INTERVAL) {
    lastTelemetry = now;

    // Read sensors
    float h = dht.readHumidity();
    float t = dht.readTemperature();
    bool dhtOk = !(isnan(h) || isnan(t));
    if (!dhtOk) Serial.println("DHT read failed");
    else Serial.printf("T: %.1f C  H: %.1f %%\n", t, h);

    int gasValue = analogRead(MQ2_SENSOR);  // 0..4095
    Serial.print("Gas Value: ");
    Serial.println(gasValue);
    bool flameDetected = (digitalRead(FLAME_SENSOR) == LOW);

    // decide alert type
    bool gas_status = (gasValue > 500);
    bool fire_status = flameDetected;
    String alertType = "none";
    if (gas_status && fire_status) alertType = "gas+fire";
    else if (fire_status) alertType = "fire";
    else if (gas_status) alertType = "gas";

    // telemetry: gửi khi có sự kiện để tiết kiệm
    float tempToSend = dhtOk ? t : 0.0;
    float humToSend = dhtOk ? h : 0.0;
    publishTelemetry(tempToSend, humToSend, gasValue, flameDetected, alertType);

    Serial.printf("Telemetry sent: gas=%d flame=%d type=%s\n",
                  gasValue, flameDetected ? 1 : 0, alertType.c_str());

    // events
    if (gas_status) publishEvent("gas_event", gasValue);
    if (fire_status) publishEvent("flame_event", 1);

    // ===== Logic actuators & indicators =====
    if (fire_status || gas_status) {
      // LED2 tắt nếu có lửa, bật nếu chỉ gas
      digitalWrite(LED2, fire_status ? LOW : (manualLed2 ? HIGH : LOW));

      // Còi & LED1 nhấp nháy khi có gas hoặc lửa
      blinkLEDandBuzzer();

      // Servo mở
      servo.write(servoActivePos);

      // Relay (main) bật khi có lửa
      if (fire_status) digitalWrite(RELAY, HIGH);

      // Cập nhật trạng thái
      flameActive = fire_status;
      gasActive = gas_status;
      if (fire_status) lastInactiveFlame = 0;
      if (gas_status) lastInactiveGas = 0;

    } else {
      // Không có gas & lửa
      digitalWrite(LED2, manualLed2 ? HIGH : LOW);

      if (!manualLed1 && !manualBuzzer) {
        digitalWrite(LED1, LOW);
        digitalWrite(BUZZER, LOW);
      }

      // Reset servo & relay sau 10s nếu không còn lửa
      if (flameActive) {
        flameActive = false;
        lastInactiveFlame = millis();
      }
      if (lastInactiveFlame != 0 && millis() - lastInactiveFlame >= 10000) {
        if (!manualServo) servo.write(servoDefaultPos);
        if (!manualRelay) digitalWrite(RELAY, LOW);
        lastInactiveFlame = 0;
      }

      // Reset servo sau 10s nếu không còn gas
      if (gasActive) {
        gasActive = false;
        lastInactiveGas = millis();
      }
      if (lastInactiveGas != 0 && millis() - lastInactiveGas >= 10000) {
        if (!flameActive && !manualServo) servo.write(servoDefaultPos);
        lastInactiveGas = 0;
      }
    }

    // Tôn trọng manual overrides (duy trì mức ON ổn định)
    if (manualLed1) digitalWrite(LED1, HIGH);
    if (manualBuzzer) digitalWrite(BUZZER, HIGH);
    if (manualRelay && !fire_status) digitalWrite(RELAY, HIGH);

    // === Điều khiển relay2 (quạt) ===
    // Nếu user override (manualRelay2) thì giữ theo manual.
    // Ngược lại bật khi temp>35 hoặc hum>70
    if (manualRelay2) {
      digitalWrite(RELAY2, HIGH);
    } else {
      if (dhtOk && (t > 35.0 || h < 70.0)) digitalWrite(RELAY2, HIGH);
      else digitalWrite(RELAY2, LOW);
    }

    // Cập nhật lastTemp/lastHum để dùng khi RPC yêu cầu sync
    lastTemp = dhtOk ? t : lastTemp;
    lastHum = dhtOk ? h : lastHum;

    // === Đồng bộ trạng thái cho Switch Control ===
    syncSwitchAttributes(gas_status, fire_status, lastTemp, lastHum);
  }
}
