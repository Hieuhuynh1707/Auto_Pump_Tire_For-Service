// ============================================================
// ACTUATOR ESP32
// - Cảm biến áp suất 4-20mA + Relay solenoid
// - Web server (WiFi AP) để điều khiển qua máy tính
// - Nhận lệnh từ Controller qua ESP-NOW
// - Gửi feedback áp suất về Controller
// ============================================================
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <esp_now.h>
#include <SPIFFS.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <RtcDS3231.h>

// ===== WiFi AP =====
const char* ssid     = "ESP32_PUMP";
const char* password = "12345678";
WebServer server(80);

// ===== MAC Address của Controller (thay bằng MAC thật) =====
uint8_t controllerMAC[] = {0x1C, 0xC3, 0xAB, 0xC1, 0x5C, 0xE8};

// ===== DS3231 RTC =====
RtcDS3231<TwoWire> Rtc(Wire);

// ===== Hardware =====
#define PUMP_RELAY_PIN  5
#define PRESSURE_PIN    35
#define ADC_SAMPLES     10

// ===== ESP-NOW Packets (phải giống Controller) =====
typedef struct {
    uint8_t cmd;           // 1=START, 2=STOP
    float   targetPressure;
} CmdPacket;

typedef struct {
    float currentPressure;
    bool  pumpRunning;
} FeedbackPacket;

// ===== State =====
float currentPressure = 0.0;
float targetPressure  = 0.0;
bool  pumpRunning     = false;

unsigned long lastPressureRead  = 0;
unsigned long lastFeedbackSent  = 0;

// ============================================================
String getRtcTimestamp() {
    if (!Rtc.IsDateTimeValid()) return "N/A";
    RtcDateTime now = Rtc.GetDateTime();
    char buf[20];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d",
        now.Year(), now.Month(), now.Day(), now.Hour(), now.Minute());
    return String(buf);
}

void saveHistory(const String& plate, float psi) {
    DynamicJsonDocument doc(65536);
    File f = SPIFFS.open("/history.json", FILE_READ);
    if (f && f.size() > 0) { deserializeJson(doc, f); f.close(); }
    else { if (f) f.close(); doc.set(JsonObject()); }
    if (!doc.containsKey(plate)) doc.createNestedArray(plate);
    JsonArray arr = doc[plate].as<JsonArray>();
    JsonObject entry = arr.createNestedObject();
    entry["time"] = getRtcTimestamp();
    entry["psi"]  = (int)psi;
    while ((int)arr.size() > 3) arr.remove(0);
    File fw = SPIFFS.open("/history.json", FILE_WRITE);
    if (fw) { serializeJson(doc, fw); fw.close(); }
}

// ============================================================
float readPressurePSI() {
    long sum = 0;
    for (int i = 0; i < ADC_SAMPLES; i++) { sum += analogRead(PRESSURE_PIN); delay(2); }
    float adcAvg  = sum / (float)ADC_SAMPLES;
    float adcZero = 620.0;
    float adcMax  = 3020.0;
    float psi = ((adcAvg - adcZero) / (adcMax - adcZero)) * 50.0;
    if (psi < 0) psi = 0;
    return psi;
}

void stopPump() {
    pumpRunning    = false;
    targetPressure = 0.0;
    digitalWrite(PUMP_RELAY_PIN, LOW);
}

void startPump(float target) {
    targetPressure = target;
    pumpRunning    = true;
    digitalWrite(PUMP_RELAY_PIN, HIGH);
}

// ============================================================
// ESP-NOW
// ============================================================
void sendFeedback() {
    FeedbackPacket fb = {currentPressure, pumpRunning};
    esp_now_send(controllerMAC, (uint8_t*)&fb, sizeof(fb));
}

void onCmdReceived(const uint8_t* mac, const uint8_t* data, int len) {
    if (len != sizeof(CmdPacket)) return;
    CmdPacket pkt;
    memcpy(&pkt, data, sizeof(pkt));
    if (pkt.cmd == 1) startPump(pkt.targetPressure);
    else if (pkt.cmd == 2) stopPump();
    sendFeedback(); // phản hồi ngay
}

// ============================================================
// Web Server Handlers
// ============================================================
void setupWebServer() {
    server.on("/", HTTP_GET, []() {
        File f = SPIFFS.open("/index.html", FILE_READ);
        if (!f) { server.send(404, "text/plain", "Not found"); return; }
        server.streamFile(f, "text/html"); f.close();
    });

    server.on("/cars.json", HTTP_GET, []() {
        File f = SPIFFS.open("/cars.json", FILE_READ);
        if (!f) { server.send(404, "text/plain", "Not found"); return; }
        server.sendHeader("Access-Control-Allow-Origin", "*");
        server.streamFile(f, "application/json"); f.close();
    });

    server.on("/logo.png", HTTP_GET, []() {
        File f = SPIFFS.open("/logo.png", FILE_READ);
        if (!f) { server.send(404, "text/plain", "Not found"); return; }
        server.streamFile(f, "image/png"); f.close();
    });

    server.on("/building.jpg", HTTP_GET, []() {
        File f = SPIFFS.open("/building.jpg", FILE_READ);
        if (!f) { server.send(404, "text/plain", "Not found"); return; }
        server.streamFile(f, "image/jpeg"); f.close();
    });

    server.on("/current", HTTP_GET, []() {
        String json = "{\"pressure\":" + String(currentPressure, 1) +
                      ",\"pump\":"     + String(pumpRunning ? "true" : "false") +
                      ",\"auto\":"     + String(targetPressure > 0 ? "true" : "false") + "}";
        server.sendHeader("Access-Control-Allow-Origin", "*");
        server.send(200, "application/json", json);
    });

    server.on("/pump", HTTP_GET, []() {
        String cmd    = server.arg("cmd");
        String target = server.arg("target");
        if (cmd == "on") {
            pumpRunning = true; digitalWrite(PUMP_RELAY_PIN, HIGH);
        } else if (cmd == "off") {
            stopPump();
        } else if (cmd == "auto" && target.length() > 0) {
            startPump(target.toFloat());
        }
        sendFeedback();
        server.sendHeader("Access-Control-Allow-Origin", "*");
        server.send(200, "text/plain", "OK");
    });

    server.on("/pressure", HTTP_GET, []() {
        String brand = server.arg("brand");
        String model = server.arg("model");
        File f = SPIFFS.open("/cars.json", FILE_READ);
        if (!f) { server.send(500, "text/plain", "-1"); return; }
        DynamicJsonDocument doc(32768);
        deserializeJson(doc, f); f.close();
        for (JsonObject car : doc.as<JsonArray>()) {
            String b = car["brand"].as<String>(); b.trim();
            String m = car["model"].as<String>(); m.trim();
            if (b == brand && m == model) {
                server.sendHeader("Access-Control-Allow-Origin", "*");
                server.send(200, "text/plain", String((int)car["pressure"]));
                return;
            }
        }
        server.send(200, "text/plain", "-1");
    });

    server.on("/history/save", HTTP_GET, []() {
        String plate  = server.arg("plate");
        String psiStr = server.arg("psi");
        plate.trim();
        if (plate.length() == 0 || psiStr.length() == 0) {
            server.send(400, "text/plain", "missing params"); return;
        }
        saveHistory(plate, psiStr.toFloat());
        server.sendHeader("Access-Control-Allow-Origin", "*");
        server.send(200, "text/plain", "OK");
    });

    server.on("/history/get", HTTP_GET, []() {
        String plate = server.arg("plate"); plate.trim();
        DynamicJsonDocument doc(65536);
        File f = SPIFFS.open("/history.json", FILE_READ);
        if (f && f.size() > 0) { deserializeJson(doc, f); f.close(); }
        else { if (f) f.close(); }
        String result = "[]";
        if (doc.containsKey(plate)) serializeJson(doc[plate], result);
        server.sendHeader("Access-Control-Allow-Origin", "*");
        server.send(200, "application/json", result);
    });

    server.begin();
}

// ============================================================
void setup() {
    Serial.begin(115200);

    pinMode(PUMP_RELAY_PIN, OUTPUT);
    digitalWrite(PUMP_RELAY_PIN, LOW);

    analogReadResolution(12);
    analogSetAttenuation(ADC_11db);

    Wire.begin(21, 22);
    Rtc.Begin();
    if (!Rtc.IsDateTimeValid()) Rtc.SetDateTime(RtcDateTime(__DATE__, __TIME__));
    if (!Rtc.GetIsRunning()) Rtc.SetIsRunning(true);

    // WiFi AP trước
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP(ssid, password, 1);
    Serial.printf("AP IP: %s\n", WiFi.softAPIP().toString().c_str());

    if (!SPIFFS.begin(true)) { Serial.println("SPIFFS LOI! tiep tuc..."); }

    if (esp_now_init() != ESP_OK) { Serial.println("ESP-NOW init failed"); return; }

    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, controllerMAC, 6);
    peer.channel = 1; peer.encrypt = false;
    esp_now_add_peer(&peer);
    esp_now_register_recv_cb(onCmdReceived);

    setupWebServer();

    currentPressure = readPressurePSI();
}

void loop() {
    server.handleClient();

    // Đọc áp suất mỗi 300ms
    if (millis() - lastPressureRead >= 300) {
        lastPressureRead = millis();
        currentPressure  = readPressurePSI();

        // Kiểm tra đạt mục tiêu
        if (pumpRunning && targetPressure > 0 && currentPressure >= targetPressure) {
            stopPump();
            sendFeedback(); // báo Controller xong
        }
    }

    // Gửi feedback về Controller mỗi 1s (chỉ khi đang bơm, không spam khi idle)
    if (millis() - lastFeedbackSent >= 1000) {
        lastFeedbackSent = millis();
        if (pumpRunning) sendFeedback();
    }

    Serial.printf("PSI: %.1f | Pump: %s | Target: %.0f\n",
        currentPressure, pumpRunning?"ON":"OFF", targetPressure);
    delay(200);
}
