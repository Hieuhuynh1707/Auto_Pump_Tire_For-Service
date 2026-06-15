// ============================================================
// CONTROLLER ESP32
// - ST7735 TFT + 4 nút bấm
// - Gửi lệnh qua ESP-NOW đến Actuator
// - Nhận feedback áp suất thực tế từ Actuator
// ============================================================
#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <SPIFFS.h>
#include <ArduinoJson.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <SPI.h>
#include <math.h>

// ===== MAC Address của Actuator (thay bằng MAC thật) =====
// Lấy MAC bằng cách upload sketch: Serial.println(WiFi.macAddress());
uint8_t actuatorMAC[] = {0xB4, 0xBF, 0xE9, 0x32, 0x29, 0xC0};

// ===== TFT =====
#define TFT_CS   15
#define TFT_DC    2
#define TFT_RST   4
Adafruit_ST7735 tft = Adafruit_ST7735(TFT_CS, TFT_DC, TFT_RST);

// ===== Joystick =====
#define JOY_X    34   // VRX - trục ngang (BACK khi kéo trái)
#define JOY_Y    32   // VRY - trục dọc  (UP/DOWN)
#define JOY_SW   27   // SW  - nút nhấn  (SEL)

// Ngưỡng analog (0-4095)
#define JOY_THRESHOLD_HIGH  3000  // UP / RIGHT
#define JOY_THRESHOLD_LOW   1000  // DOWN / LEFT

// ===== Màu Style B Dashboard =====
#define C_BG       0x0001  // #0a0a12 navy dark
#define C_NAVY     0x0803  // #101030 header
#define C_WHITE    0xFFFF
#define C_GRAY     0x4208  // muted
#define C_DARKGRAY 0x2104  // very dark
#define C_PURPLE   0x3C1B  // #7F77DD
#define C_PURPLEDIM 0x180D // dim purple
#define C_GREEN    0x0F75  // #1D9E75 teal green
#define C_GREENDIM 0x07A4  // dim green
#define C_YELLOW   0xEF44  // #EF9F27 amber
#define C_RED      0xF800
#define C_HEADER   0x0803

// ===== ESP-NOW Packets (phải giống Actuator) =====
typedef struct {
    uint8_t cmd;           // 1=START, 2=STOP
    float   targetPressure;
} CmdPacket;

typedef struct {
    float currentPressure;
    bool  pumpRunning;
} FeedbackPacket;

// ===== State =====
float currentPressure       = 0.0;
float lastDisplayedPressure = -1.0;
float targetPressure        = 0.0;
bool  pumpRunning           = false;

// ===== Menu =====
enum Screen { SCR_MAIN, SCR_BRAND, SCR_MODEL, SCR_AXLE, SCR_PUMP, SCR_DONE };
Screen currentScreen = SCR_MAIN;

#define MAX_BRANDS 20
#define MAX_MODELS 30
String brands[MAX_BRANDS];   int brandCount = 0;
String models[MAX_MODELS];   int modelPressure[MAX_MODELS]; int modelCount = 0;
String selectedBrand = "";   String selectedModel = "";
int suggestedPsi = 0;        int customPsi = 0;
int frontPsi = 0;            int rearPsi = 0;
bool axleFront = true;
int menuIndex = 0;           int menuScroll = 0;

unsigned long lastBtnTime = 0;
#define DEBOUNCE_MS 200

bool doneScreenDrawn = false;

// ============================================================
void sendCommand(uint8_t cmd, float target = 0.0) {
    CmdPacket pkt = {cmd, target};
    esp_now_send(actuatorMAC, (uint8_t*)&pkt, sizeof(pkt));
}

void onDataReceived(const uint8_t* mac, const uint8_t* data, int len) {
    if (len != sizeof(FeedbackPacket)) return;
    FeedbackPacket fb;
    memcpy(&fb, data, sizeof(fb));
    currentPressure = fb.currentPressure;

    // Actuator báo xong bơm — chỉ accept nếu đã thực sự đang bơm
    // và áp suất đã đạt mục tiêu (tránh false trigger lúc mới boot)
    if (!fb.pumpRunning && pumpRunning && targetPressure > 0 && currentPressure >= targetPressure * 0.95) {
        pumpRunning    = false;
        targetPressure = 0.0;
        currentScreen  = SCR_DONE;
        doneScreenDrawn = false;
    }
    pumpRunning = fb.pumpRunning;
}

// ============================================================
void loadBrands() {
    brandCount = 0;
    File f = SPIFFS.open("/cars.json", FILE_READ);
    if (!f) return;
    DynamicJsonDocument doc(65536);
    deserializeJson(doc, f); f.close();
    for (JsonObject car : doc.as<JsonArray>()) {
        String b = car["brand"].as<String>(); b.trim();
        bool found = false;
        for (int i = 0; i < brandCount; i++) if (brands[i] == b) { found = true; break; }
        if (!found && brandCount < MAX_BRANDS) brands[brandCount++] = b;
    }
}

void loadModels(String brand) {
    modelCount = 0;
    File f = SPIFFS.open("/cars.json", FILE_READ);
    if (!f) return;
    DynamicJsonDocument doc(65536);
    deserializeJson(doc, f); f.close();
    for (JsonObject car : doc.as<JsonArray>()) {
        String b = car["brand"].as<String>(); b.trim();
        if (b != brand) continue;
        String m = car["model"].as<String>(); m.trim();
        bool found = false;
        for (int i = 0; i < modelCount; i++) if (models[i] == m) { found = true; break; }
        if (!found && modelCount < MAX_MODELS) {
            models[modelCount] = m;
            modelPressure[modelCount] = 0;
            modelCount++;
        }
    }
}

void loadAxlePressure(String brand, String model) {
    frontPsi = 0; rearPsi = 0;
    File f = SPIFFS.open("/cars.json", FILE_READ);
    if (!f) return;
    DynamicJsonDocument doc(65536);
    deserializeJson(doc, f); f.close();
    for (JsonObject car : doc.as<JsonArray>()) {
        String b = car["brand"].as<String>(); b.trim();
        String m = car["model"].as<String>(); m.trim();
        if (b != brand || m != model) continue;
        String pt = car["point"].as<String>();
        int psi = (int)car["pressure"];
        if (pt.indexOf("Front") >= 0 && frontPsi == 0) frontPsi = psi;
        if (pt.indexOf("Rear")  >= 0 && rearPsi  == 0) rearPsi  = psi;
        if (frontPsi > 0 && rearPsi > 0) break;
    }
    if (frontPsi == 0) frontPsi = rearPsi;
    if (rearPsi  == 0) rearPsi  = frontPsi;
}

// ============================================================
// ============================================================
// Helper: vẽ arc tròn (circle progress)
// cx, cy: tâm | r: bán kính | sw: stroke width
// pct: 0-100 | color: màu arc
// ============================================================
void drawArc(int cx, int cy, int r, int sw, int pct, uint16_t color) {
    float start = -90.0 * DEG_TO_RAD;
    float end   = start + (pct / 100.0) * 2 * PI;
    float step  = 0.04;
    for (float a = start; a < end; a += step) {
        for (int s = 0; s < sw; s++) {
            int rr = r - s;
            int x1 = cx + rr * cos(a);
            int y1 = cy + rr * sin(a);
            int x2 = cx + rr * cos(a + step);
            int y2 = cy + rr * sin(a + step);
            tft.drawLine(x1, y1, x2, y2, color);
        }
    }
}

void drawHeader(const char* title) {
    tft.fillRect(0, 0, 128, 18, C_NAVY);
    tft.setTextColor(C_PURPLE); tft.setTextSize(1);
    tft.setCursor(4, 5); tft.print(title);
    tft.setTextColor(C_GRAY);
    tft.setCursor(80, 5); tft.printf("%.1fPSI", currentPressure);
}

void drawFooter() {
    tft.fillRect(0, 150, 128, 10, C_DARKGRAY);
    tft.setTextColor(C_DARKGRAY + 0x1082); tft.setTextSize(1);
    tft.setCursor(2, 152); tft.print("u  d  ok  <");
}

void drawMain() {
    tft.fillScreen(C_BG);
    tft.fillRect(0, 0, 128, 18, C_NAVY);
    tft.setTextColor(C_PURPLE); tft.setTextSize(1);
    tft.setCursor(4, 5); tft.print("TIRE PUMP");

    // Circle track
    int cx = 64, cy = 72, r = 36, sw = 6;
    for (int s = 0; s < sw; s++) tft.drawCircle(cx, cy, r - s, C_DARKGRAY);

    // Arc filled theo áp suất hiện tại (max 50 PSI)
    int pct = constrain((int)(currentPressure / 50.0 * 100), 0, 100);
    uint16_t arcColor = (currentPressure < 25) ? C_RED : C_GREEN;
    if (pct > 0) drawArc(cx, cy, r, sw, pct, arcColor);

    // Số giữa
    tft.setTextColor(C_WHITE); tft.setTextSize(2);
    char buf[8]; dtostrf(currentPressure, 4, 1, buf);
    int tw = strlen(buf) * 12;
    tft.setCursor(cx - tw/2, cy - 10); tft.print(buf);
    tft.setTextColor(C_GRAY); tft.setTextSize(1);
    tft.setCursor(cx - 8, cy + 6); tft.print("PSI");

    // Status
    tft.setCursor(cx - 24, 118);
    if (pumpRunning) {
        tft.setTextColor(C_YELLOW); tft.print("@ BOM...");
    } else {
        tft.setTextColor(C_GREEN); tft.print("* San sang");
    }

    // Button
    tft.fillRoundRect(8, 126, 112, 14, 7, C_PURPLEDIM);
    tft.setTextColor(C_PURPLE); tft.setCursor(28, 130); tft.print("Chon xe  >");

    drawFooter();
}

void drawBrandScreen() {
    tft.fillScreen(C_BG);
    tft.fillRect(0, 0, 128, 18, C_NAVY);
    tft.setTextColor(C_PURPLE); tft.setTextSize(1);
    tft.setCursor(4, 5); tft.print("HANG XE");

    for (int i = 0; i < 6 && (menuScroll+i) < brandCount; i++) {
        int idx = menuScroll + i;
        int y   = 20 + i * 20;
        if (idx == menuIndex) {
            tft.fillRoundRect(4, y, 120, 16, 3, C_PURPLEDIM);
            tft.drawRoundRect(4, y, 120, 16, 3, C_PURPLE);
            tft.setTextColor(C_WHITE);
            tft.setCursor(116, y + 4); tft.print(">");
        } else {
            tft.setTextColor(C_GRAY);
        }
        tft.setCursor(10, y + 4); tft.print(brands[idx]);
    }
    drawFooter();
}

void drawModelScreen() {
    tft.fillScreen(C_BG);
    tft.fillRect(0, 0, 128, 18, C_NAVY);
    tft.setTextColor(C_PURPLE); tft.setTextSize(1);
    tft.setCursor(4, 5); tft.print("MODEL");

    for (int i = 0; i < 6 && (menuScroll+i) < modelCount; i++) {
        int idx = menuScroll + i;
        int y   = 20 + i * 20;
        if (idx == menuIndex) {
            tft.fillRoundRect(4, y, 120, 16, 3, C_PURPLEDIM);
            tft.drawRoundRect(4, y, 120, 16, 3, C_PURPLE);
            tft.setTextColor(C_WHITE);
        } else {
            tft.setTextColor(C_GRAY);
        }
        tft.setCursor(10, y + 4);
        tft.printf("%-10s %dP", models[idx].c_str(), modelPressure[idx]);
    }
    drawFooter();
}

void drawAxleScreen() {
    tft.fillScreen(C_BG);
    tft.fillRect(0, 0, 128, 18, C_NAVY);
    tft.setTextColor(C_PURPLE); tft.setTextSize(1);
    tft.setCursor(4, 5); tft.print("CHON CAU");

    tft.setTextColor(C_GRAY); tft.setCursor(4, 22);
    tft.print(selectedModel.c_str());

    // Option Front
    if (menuIndex == 0) {
        tft.fillRoundRect(4, 36, 120, 36, 4, C_PURPLEDIM);
        tft.drawRoundRect(4, 36, 120, 36, 4, C_PURPLE);
        tft.setTextColor(C_WHITE);
    } else {
        tft.drawRoundRect(4, 36, 120, 36, 4, C_DARKGRAY);
        tft.setTextColor(C_GRAY);
    }
    tft.setCursor(10, 44); tft.print("Cau truoc (Front)");
    tft.setCursor(10, 58); tft.printf("%d PSI", frontPsi);

    // Option Rear
    if (menuIndex == 1) {
        tft.fillRoundRect(4, 78, 120, 36, 4, C_PURPLEDIM);
        tft.drawRoundRect(4, 78, 120, 36, 4, C_PURPLE);
        tft.setTextColor(C_WHITE);
    } else {
        tft.drawRoundRect(4, 78, 120, 36, 4, C_DARKGRAY);
        tft.setTextColor(C_GRAY);
    }
    tft.setCursor(10, 86); tft.print("Cau sau (Rear)");
    tft.setCursor(10, 100); tft.printf("%d PSI", rearPsi);

    drawFooter();
}

void drawPumpScreen() {
    tft.fillScreen(C_BG);
    tft.fillRect(0, 0, 128, 18, C_NAVY);
    tft.setTextColor(C_PURPLE); tft.setTextSize(1);
    tft.setCursor(4, 5); tft.print("BOM LOP");

    tft.setTextColor(C_GRAY); tft.setCursor(4, 22);
    tft.printf("%s", selectedBrand.c_str());
    tft.setTextColor(C_WHITE); tft.setCursor(4, 34);
    tft.printf("%s", selectedModel.c_str());
    tft.setTextColor(C_GRAY); tft.setCursor(4, 46);
    tft.printf("Hien tai: %.1f PSI", currentPressure);

    // Option 1
    if (menuIndex == 0) {
        tft.fillRoundRect(4, 58, 120, 20, 4, C_PURPLEDIM);
        tft.drawRoundRect(4, 58, 120, 20, 4, C_PURPLE);
        tft.setTextColor(C_WHITE);
    } else {
        tft.drawRoundRect(4, 58, 120, 20, 4, C_DARKGRAY);
        tft.setTextColor(C_GRAY);
    }
    tft.setCursor(10, 64); tft.printf("De xuat: %d PSI", suggestedPsi);

    // Option 2
    if (menuIndex == 1) {
        tft.fillRoundRect(4, 82, 120, 20, 4, C_PURPLEDIM);
        tft.drawRoundRect(4, 82, 120, 20, 4, C_PURPLE);
        tft.setTextColor(C_WHITE);
    } else {
        tft.drawRoundRect(4, 82, 120, 20, 4, C_DARKGRAY);
        tft.setTextColor(C_GRAY);
    }
    tft.setCursor(10, 88); tft.printf("Tuy chinh: %d PSI", customPsi);

    tft.setTextColor(C_GRAY); tft.setCursor(4, 110);
    tft.printf("Min:20 Max:%d", (int)(suggestedPsi*1.05));
    tft.setTextColor(C_YELLOW); tft.setCursor(4, 122);
    tft.print(menuIndex == 1 ? "u/d: chinh PSI" : "ok: bat dau bom");

    drawFooter();
}

void drawPumping() {
    // Chỉ update vùng circle và text — không fillScreen
    int cx = 64, cy = 72, r = 36, sw = 6;
    for (int s = 0; s < sw; s++) tft.drawCircle(cx, cy, r - s, C_DARKGRAY);
    int pct = targetPressure > 0 ? constrain((int)(currentPressure / targetPressure * 100), 0, 100) : 0;
    if (pct > 0) drawArc(cx, cy, r, sw, pct, C_YELLOW);

    // Số giữa
    tft.fillRect(cx - 24, cy - 14, 48, 28, C_BG);
    tft.setTextColor(C_WHITE); tft.setTextSize(2);
    char buf[8]; dtostrf(currentPressure, 4, 1, buf);
    int tw = strlen(buf) * 12;
    tft.setCursor(cx - tw/2, cy - 10); tft.print(buf);
    tft.setTextColor(C_GRAY); tft.setTextSize(1);
    tft.setCursor(cx - 12, cy + 6);
    tft.printf("/ %d PSI", (int)targetPressure);

    // Percent
    tft.fillRect(cx - 16, 116, 32, 10, C_BG);
    tft.setTextColor(C_YELLOW); tft.setCursor(cx - 12, 118);
    tft.printf("%d%%", pct);
}

void drawPumpingScreen() {
    tft.fillScreen(C_BG);
    tft.fillRect(0, 0, 128, 18, C_NAVY);
    tft.setTextColor(C_YELLOW); tft.setTextSize(1);
    tft.setCursor(4, 5); tft.print("DANG BOM...");

    // Circle track
    int cx = 64, cy = 72, r = 36, sw = 6;
    for (int s = 0; s < sw; s++) tft.drawCircle(cx, cy, r - s, C_DARKGRAY);

    drawPumping();

    tft.fillRoundRect(8, 126, 112, 14, 7, 0x3800);
    tft.setTextColor(C_YELLOW); tft.setCursor(20, 130);
    tft.print("BCK: Huy bom");
    drawFooter();
}

void drawDoneScreen() {
    tft.fillScreen(C_BG);
    tft.fillRect(0, 0, 128, 18, C_NAVY);
    tft.setTextColor(C_GREEN); tft.setTextSize(1);
    tft.setCursor(4, 5); tft.print("HOAN THANH");

    // Full circle xanh
    int cx = 64, cy = 72, r = 36, sw = 6;
    for (int s = 0; s < sw; s++) tft.drawCircle(cx, cy, r - s, C_GREEN);

    tft.setTextColor(C_GREEN); tft.setTextSize(2);
    tft.setCursor(cx - 18, cy - 10); tft.print("OK");
    tft.setTextSize(1); tft.setTextColor(C_WHITE);
    tft.setCursor(cx - 20, cy + 8);
    tft.printf("%.1f PSI", currentPressure);

    tft.setTextColor(C_GRAY); tft.setCursor(4, 118);
    tft.print(selectedBrand.c_str());
    tft.setCursor(4, 130); tft.print(selectedModel.c_str());

    tft.fillRoundRect(8, 140, 112, 10, 4, C_GREENDIM);
    tft.setTextColor(C_GREEN); tft.setCursor(16, 143);
    tft.print("OK: Ve man chinh");
    drawFooter();
}

// ============================================================
void handleButtons() {
    if (millis() - lastBtnTime < DEBOUNCE_MS) return;
    int jx = analogRead(JOY_X);
    int jy = analogRead(JOY_Y);
    bool up  = (jy > JOY_THRESHOLD_HIGH);
    bool dn  = (jy < JOY_THRESHOLD_LOW);
    bool bck = (jx < JOY_THRESHOLD_LOW);   // kéo trái = BACK
    bool sel = (digitalRead(JOY_SW) == LOW);
    if (!up && !dn && !sel && !bck) return;
    lastBtnTime = millis();

    if (bck && pumpRunning) {
        sendCommand(2);
        pumpRunning = false; targetPressure = 0.0;
        currentScreen = SCR_MAIN; lastDisplayedPressure = -1.0;
        drawMain(); return;
    }

    if (currentScreen == SCR_DONE) {
        if (sel || bck) { currentScreen = SCR_MAIN; lastDisplayedPressure = -1.0; drawMain(); }
        return;
    }

    if (currentScreen == SCR_MAIN) {
        if (sel) { loadBrands(); menuIndex=0; menuScroll=0; currentScreen=SCR_BRAND; drawBrandScreen(); }

    } else if (currentScreen == SCR_BRAND) {
        if (bck) { currentScreen=SCR_MAIN; drawMain(); }
        else if (up && menuIndex>0) { menuIndex--; if(menuIndex<menuScroll) menuScroll--; drawBrandScreen(); }
        else if (dn && menuIndex<brandCount-1) { menuIndex++; if(menuIndex>=menuScroll+6) menuScroll++; drawBrandScreen(); }
        else if (sel) { selectedBrand=brands[menuIndex]; loadModels(selectedBrand); menuIndex=0; menuScroll=0; currentScreen=SCR_MODEL; drawModelScreen(); }

    } else if (currentScreen == SCR_MODEL) {
        if (bck) { menuIndex=0; menuScroll=0; currentScreen=SCR_BRAND; drawBrandScreen(); }
        else if (up && menuIndex>0) { menuIndex--; if(menuIndex<menuScroll) menuScroll--; drawModelScreen(); }
        else if (dn && menuIndex<modelCount-1) { menuIndex++; if(menuIndex>=menuScroll+6) menuScroll++; drawModelScreen(); }
        else if (sel) { selectedModel=models[menuIndex]; loadAxlePressure(selectedBrand, selectedModel); menuIndex=0; currentScreen=SCR_AXLE; drawAxleScreen(); }

    } else if (currentScreen == SCR_AXLE) {
        if (bck) { menuIndex=0; menuScroll=0; currentScreen=SCR_MODEL; drawModelScreen(); }
        else if (up && menuIndex > 0) { menuIndex=0; drawAxleScreen(); }
        else if (dn && menuIndex < 1) { menuIndex=1; drawAxleScreen(); }
        else if (sel) {
            axleFront = (menuIndex == 0);
            suggestedPsi = axleFront ? frontPsi : rearPsi;
            customPsi = suggestedPsi;
            menuIndex = 0;
            currentScreen = SCR_PUMP;
            drawPumpScreen();
        }

    } else if (currentScreen == SCR_PUMP) {
        int maxPsi = (int)(suggestedPsi * 1.05);
        if (bck) { menuIndex=0; menuScroll=0; currentScreen=SCR_MODEL; drawModelScreen(); return; }
        if (menuIndex==0) {
            if (dn) { menuIndex=1; drawPumpScreen(); }
            else if (sel) { targetPressure=suggestedPsi; pumpRunning=true; sendCommand(1,targetPressure); drawPumpingScreen(); }
        } else {
            if (up && customPsi<maxPsi) { customPsi++; drawPumpScreen(); }
            else if (dn && customPsi>20) { customPsi--; drawPumpScreen(); }
            else if (dn && customPsi<=20) { menuIndex=0; drawPumpScreen(); }
            else if (sel) { targetPressure=customPsi; pumpRunning=true; sendCommand(1,targetPressure); drawPumpingScreen(); }
        }
    }
}

// ============================================================
void setup() {
    Serial.begin(115200);

    pinMode(JOY_SW, INPUT_PULLUP);
    analogReadResolution(12);
    analogSetAttenuation(ADC_11db);

    tft.initR(INITR_BLACKTAB);
    tft.setRotation(0);
    tft.fillScreen(C_BG);
    tft.setTextWrap(false);

    if (!SPIFFS.begin(true)) {
        tft.setTextColor(C_RED); tft.setCursor(4,4); tft.print("SPIFFS LOI!"); return;
    }

    WiFi.mode(WIFI_STA);
    WiFi.disconnect();
    if (esp_now_init() != ESP_OK) { Serial.println("ESP-NOW init failed"); return; }

    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, actuatorMAC, 6);
    peer.channel = 1; peer.encrypt = false;
    esp_now_add_peer(&peer);
    esp_now_register_recv_cb(onDataReceived);

    drawMain();
}

void loop() {
    handleButtons();

    static unsigned long lastTftUpdate = 0;
    if (millis() - lastTftUpdate >= 500) {
        lastTftUpdate = millis();
        if (pumpRunning) drawPumping();
        else if (currentScreen == SCR_MAIN && abs(currentPressure - lastDisplayedPressure) >= 0.5) {
            lastDisplayedPressure = currentPressure;
            drawMain();
        }
    }

    if (currentScreen == SCR_DONE && !doneScreenDrawn) {
        drawDoneScreen();
        doneScreenDrawn = true;
    }
}
