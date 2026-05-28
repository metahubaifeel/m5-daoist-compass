#include <Arduino.h>
#include <M5Unified.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebSocketsClient.h>
#include <ArduinoJson.h>

// ─── Config ────────────────────────────────────────────────────────────────
// Copy `src/secrets.h.example` to `src/secrets.h` and fill your own values.
#if __has_include("secrets.h")
#include "secrets.h"
#else
static const char* WIFI_SSID = "YOUR_WIFI_SSID";
static const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";
static const char* SONIOX_API_KEY = "YOUR_SONIOX_API_KEY";
static const char* DEEPSEEK_API_KEY = "YOUR_DEEPSEEK_API_KEY";
#endif

static const char* SONIOX_WS_HOST = "stt-rt.soniox.com";
static const uint16_t SONIOX_WS_PORT = 443;
static const char* SONIOX_WS_PATH = "/transcribe-websocket";
static const char* DEEPSEEK_MODEL   = "deepseek-v4-pro";

// ─── Bagua ─────────────────────────────────────────────────────────────────
namespace {

struct BaguaSector {
  float centerDeg;
  const char* trigram;
  const char* hanzi;
  const char* direction;
  const char* meaning;
};

constexpr BaguaSector kBagua[8] = {
    {0.0f, "Kan", "坎", "N", "Water"},      {45.0f, "Gen", "艮", "NE", "Mountain"},
    {90.0f, "Zhen", "震", "E", "Thunder"},   {135.0f, "Xun", "巽", "SE", "Wind"},
    {180.0f, "Li", "离", "S", "Fire"},       {225.0f, "Kun", "坤", "SW", "Earth"},
    {270.0f, "Dui", "兑", "W", "Lake"},      {315.0f, "Qian", "乾", "NW", "Heaven"},
};

constexpr int kCenterX = 160, kCenterY = 78, kOuterR = 62, kNeedleR = 48;

float g_headingDeg = 0.0f;
float g_prevNeedleHeading = NAN;
float g_gyroBiasZ = 0.0f;
uint32_t g_lastMs = 0;
bool g_layoutReady = false;

char* g_sttText = nullptr;
char* g_llmAnswer = nullptr;
constexpr size_t kSttBufSize = 1024;
constexpr size_t kLlmBufSize = 2048;

enum AppState { STATE_IDLE, STATE_LISTENING, STATE_STT, STATE_THINKING, STATE_ANSWER };
AppState g_appState = STATE_IDLE;

// Audio buffer in PSRAM
static int16_t* g_audioBuf = nullptr;
constexpr size_t kMaxAudioSamples = 16000 * 6;

// ─── Helpers ───────────────────────────────────────────────────────────────
float wrap360(float d) { while (d < 0) d += 360; while (d >= 360) d -= 360; return d; }

float angleDiff(float a, float b) {
  float d = fabsf(a - b);
  return d > 180 ? 360 - d : d;
}

const BaguaSector& baguaFromHeading(float h) {
  float best = 1e9; int bi = 0;
  for (int i = 0; i < 8; ++i) { float d = angleDiff(h, kBagua[i].centerDeg); if (d < best) { best = d; bi = i; } }
  return kBagua[bi];
}

float headingToRad(float h) { return (h - 90.0f) * PI / 180.0f; }

bool isListenTriggered() {
  if (M5.BtnA.wasPressed()) { Serial.println("[btn] A"); return true; }
  if (M5.BtnC.wasPressed()) { Serial.println("[btn] C"); return true; }
  if (M5.BtnPWR.wasPressed()) { Serial.println("[btn] PWR"); return true; }
  // CoreS3 touch: any touch on screen triggers listen
  auto tc = M5.Touch.getCount();
  if (tc > 0) {
    auto t = M5.Touch.getDetail(0);
    if (t.wasPressed()) { Serial.printf("[touch] x=%d y=%d\n", t.x, t.y); return true; }
  }
  // Fallback: GPIO0 button (boot button on many ESP32-S3 boards)
  static bool lastGpio0 = true;
  bool gpio0 = digitalRead(0);
  if (lastGpio0 && !gpio0) { lastGpio0 = gpio0; Serial.println("[btn] GPIO0"); return true; }
  lastGpio0 = gpio0;
  return false;
}

// ─── Drawing ───────────────────────────────────────────────────────────────
void drawYaoLine(int cx, int cy, int w, bool yang, uint16_t c) {
  if (yang) { M5.Display.fillRect(cx - w/2, cy-1, w, 3, c); }
  else { int s = (w-6)/2; M5.Display.fillRect(cx-w/2, cy-1, s, 3, c); M5.Display.fillRect(cx+w/2-s, cy-1, s, 3, c); }
}

void drawTrigramSymbol(int cx, int cy, const bool l[3], uint16_t c) {
  drawYaoLine(cx, cy-5, 14, l[0], c); drawYaoLine(cx, cy, 14, l[1], c); drawYaoLine(cx, cy+5, 14, l[2], c);
}

void drawNeedle(float h, uint16_t c) {
  float r = headingToRad(h);
  M5.Display.drawLine(kCenterX, kCenterY, kCenterX+(int)(cosf(r)*kNeedleR), kCenterY+(int)(sinf(r)*kNeedleR), c);
  M5.Display.fillCircle(kCenterX, kCenterY, 3, TFT_WHITE);
}

void setFontLarge() { M5.Display.setFont(&fonts::efontCN_16); }
void setFontMedium() { M5.Display.setFont(&fonts::efontCN_14); }
void setFontSmall() { M5.Display.setFont(&fonts::efontCN_12); }

void drawStaticLayout() {
  M5.Display.clear(TFT_BLACK);
  M5.Display.setTextColor(TFT_CYAN, TFT_BLACK);
  setFontLarge();
  M5.Display.setCursor(8, 4);
  M5.Display.print("玄衡子 · 道家罗盘");
  M5.Display.drawCircle(kCenterX, kCenterY, kOuterR, TFT_DARKGREY);
  M5.Display.drawCircle(kCenterX, kCenterY, kOuterR-1, TFT_DARKGREY);
  for (int i = 0; i < 8; ++i) {
    float a = headingToRad(kBagua[i].centerDeg);
    M5.Display.drawLine(kCenterX+(int)(cosf(a)*(kOuterR-6)), kCenterY+(int)(sinf(a)*(kOuterR-6)),
                        kCenterX+(int)(cosf(a)*kOuterR), kCenterY+(int)(sinf(a)*kOuterR), TFT_LIGHTGREY);
  }
  constexpr bool kTL[8][3] = {{0,1,0},{0,0,1},{1,0,0},{0,1,1},{1,0,1},{0,0,0},{1,1,0},{1,1,1}};
  for (int i = 0; i < 8; ++i) {
    float a = headingToRad(kBagua[i].centerDeg);
    drawTrigramSymbol(kCenterX+(int)(cosf(a)*(kOuterR+14)), kCenterY+(int)(sinf(a)*(kOuterR+14)), kTL[i], TFT_CYAN);
  }
  setFontSmall(); M5.Display.setTextColor(TFT_RED, TFT_BLACK);
  M5.Display.setCursor(kCenterX-6, kCenterY-kOuterR-14); M5.Display.print("北");
  M5.Display.drawRect(8, 148, 304, 84, TFT_DARKGREY);
  g_layoutReady = true;
}

void showStatusPanel(const char* l1, const char* l2, uint16_t color) {
  M5.Display.fillRect(12, 152, 296, 76, TFT_BLACK);
  M5.Display.setTextColor(color, TFT_BLACK);
  setFontLarge();
  M5.Display.setCursor(14, 154); M5.Display.print(l1);
  if (l2) { setFontSmall(); M5.Display.setCursor(14, 178); M5.Display.print(l2); }
}

void drawIdlePanel(float heading, const BaguaSector& s) {
  M5.Display.fillRect(12, 152, 296, 76, TFT_BLACK);
  M5.Display.setTextColor(TFT_YELLOW, TFT_BLACK);
  setFontLarge();
  M5.Display.setCursor(14, 152);
  M5.Display.printf("%5.1f° %s %s", heading, s.hanzi, s.direction);
  setFontSmall(); M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setCursor(14, 176);
  if (g_llmAnswer && g_llmAnswer[0]) {
    char buf[120]; strncpy(buf, g_llmAnswer, 119); buf[119] = 0;
    M5.Display.print(buf);
  } else {
    M5.Display.print("触摸屏幕 问道于玄衡子");
  }
  M5.Display.setTextColor(TFT_DARKGREY, TFT_BLACK);
  M5.Display.setCursor(14, 218);
  M5.Display.printf("WiFi:%s", WiFi.isConnected() ? "已连接" : "未连接");
}

// ─── Calibration ───────────────────────────────────────────────────────────
void calibrateNorthAndBias() {
  constexpr uint32_t kCalMs = 4000;
  uint32_t st = millis(); float sumGz = 0; uint32_t n = 0;
  while (millis() - st < kCalMs) {
    M5.update();
    M5.Display.clear(TFT_BLACK);
    M5.Display.setTextColor(TFT_WHITE, TFT_BLACK); setFontLarge();
    M5.Display.setCursor(10, 30); M5.Display.println("正在校准北方...");
    setFontMedium(); M5.Display.setCursor(10, 62);
    M5.Display.println("请将设备顶部指向北方");
    M5.Display.setCursor(10, 86);
    M5.Display.printf("剩余: %.1f 秒", (float)(kCalMs-(millis()-st))/1000.0f);
    float gx, gy, gz;
    if (M5.Imu.getGyroData(&gx, &gy, &gz)) { sumGz += gz; ++n; }
    delay(20);
  }
  g_gyroBiasZ = n > 0 ? sumGz / (float)n : 0;
  g_headingDeg = 0; g_prevNeedleHeading = NAN; g_lastMs = millis(); g_layoutReady = false;
}

// ─── Mic Recording (fixed init) ────────────────────────────────────────────
size_t recordAudio(uint32_t durationMs) {
  if (!g_audioBuf) {
    g_audioBuf = (int16_t*)ps_malloc(kMaxAudioSamples * sizeof(int16_t));
    if (!g_audioBuf) g_audioBuf = (int16_t*)malloc(kMaxAudioSamples * sizeof(int16_t));
  }
  if (!g_audioBuf) { Serial.println("[mic] alloc failed"); return 0; }

  // Explicit mic init for CoreS3
  auto mic_cfg = M5.Mic.config();
  mic_cfg.sample_rate = 16000;
  mic_cfg.dma_buf_count = 8;
  mic_cfg.dma_buf_len = 256;
  M5.Mic.config(mic_cfg);
  M5.Mic.begin();
  delay(100);

  size_t total = 0;
  constexpr size_t kChunk = 256;
  int16_t chunk[kChunk];
  uint32_t start = millis();
  int peakLevel = 0;

  while (millis() - start < durationMs && total + kChunk <= kMaxAudioSamples) {
    bool ok = M5.Mic.record(chunk, kChunk, 16000);
    if (!ok) { delay(5); continue; }

    memcpy(g_audioBuf + total, chunk, kChunk * sizeof(int16_t));
    total += kChunk;

    int64_t sumAbs = 0;
    for (size_t i = 0; i < kChunk; ++i) sumAbs += abs(chunk[i]);
    int curLevel = (int)(sumAbs / kChunk);
    if (curLevel > peakLevel) peakLevel = curLevel;

    uint32_t elapsed = millis() - start;
    M5.Display.fillRect(12, 152, 296, 76, TFT_BLACK);
    M5.Display.setTextColor(TFT_GREEN, TFT_BLACK); setFontLarge();
    M5.Display.setCursor(14, 152);
    M5.Display.printf("聆听中 %lu.%lu秒", (unsigned long)(elapsed/1000), (unsigned long)((elapsed%1000)/100));
    int barW = 230;
    M5.Display.drawRect(14, 178, barW, 10, TFT_DARKGREY);
    M5.Display.fillRect(15, 179, (int)((float)elapsed/durationMs*(barW-2)), 8, TFT_CYAN);
    int volW = min(230, curLevel / 10);
    M5.Display.fillRect(14, 194, volW, 6, TFT_GREEN);
    M5.Display.drawRect(14, 194, 230, 6, TFT_DARKGREY);
    int pulse = 5 + (int)((elapsed/120) % 6);
    M5.Display.drawCircle(274, 192, pulse, TFT_GREEN);
    M5.Display.fillCircle(274, 192, 3, TFT_GREEN);
    setFontSmall(); M5.Display.setCursor(256, 210); M5.Display.print("录音");
  }

  M5.Mic.end();
  showStatusPanel("录音完毕！", nullptr, TFT_GREEN);
  delay(300);
  Serial.printf("[mic] recorded %u samples (%.1fs) peak=%d\n", (unsigned)total, total/16000.0f, peakLevel);
  return total;
}

// ─── Soniox STT via WebSocket ──────────────────────────────────────────────
// Blocking: connect → send config → send audio chunks → receive until finished
bool transcribeAudio(int16_t* pcm, size_t numSamples) {
  if (!pcm || numSamples == 0) return false;

  showStatusPanel("语音识别中...", "连接语音服务", TFT_CYAN);
  Serial.println("[stt] connecting WebSocket...");

  WiFiClientSecure sslClient;
  sslClient.setInsecure();

  if (!sslClient.connect(SONIOX_WS_HOST, SONIOX_WS_PORT, 8000)) {
    Serial.println("[stt] SSL connect failed");
    showStatusPanel("识别失败", "SSL连接错误", TFT_RED); delay(1500);
    return false;
  }

  // WebSocket handshake
  String wsKey = "dGhlIHNhbXBsZSBub25jZQ==";
  String req = String("GET ") + SONIOX_WS_PATH + " HTTP/1.1\r\n"
    "Host: " + SONIOX_WS_HOST + "\r\n"
    "Upgrade: websocket\r\n"
    "Connection: Upgrade\r\n"
    "Sec-WebSocket-Key: " + wsKey + "\r\n"
    "Sec-WebSocket-Version: 13\r\n\r\n";
  sslClient.print(req);

  uint32_t t0 = millis();
  String response;
  while (millis() - t0 < 5000) {
    if (sslClient.available()) {
      char c = sslClient.read();
      response += c;
      if (response.endsWith("\r\n\r\n")) break;
    }
    delay(1);
  }
  Serial.printf("[stt] handshake response: %s\n", response.substring(0, 60).c_str());

  if (response.indexOf("101") < 0) {
    Serial.println("[stt] WebSocket handshake failed");
    showStatusPanel("识别失败", "握手错误", TFT_RED); delay(1500);
    sslClient.stop();
    return false;
  }

  // Helper: send WebSocket frame (buffered write to avoid per-byte SSL overhead)
  auto sendFrame = [&](uint8_t opcode, const uint8_t* data, size_t len) {
    uint8_t header[14]; // max 10 header + 4 mask
    size_t hLen = 0;
    header[0] = 0x80 | opcode;
    if (len < 126) {
      header[1] = 0x80 | (uint8_t)len;
      hLen = 2;
    } else if (len < 65536) {
      header[1] = 0x80 | 126;
      header[2] = (len >> 8) & 0xFF;
      header[3] = len & 0xFF;
      hLen = 4;
    } else {
      header[1] = 0x80 | 127;
      memset(header + 2, 0, 4);
      header[6] = (len >> 24) & 0xFF;
      header[7] = (len >> 16) & 0xFF;
      header[8] = (len >> 8) & 0xFF;
      header[9] = len & 0xFF;
      hLen = 10;
    }
    uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    memcpy(header + hLen, mask, 4);
    sslClient.write(header, hLen + 4);
    // Mask data in-place in a temp buffer, send in 512-byte bursts
    uint8_t buf[512];
    for (size_t off = 0; off < len; off += sizeof(buf)) {
      size_t n = min(sizeof(buf), len - off);
      for (size_t i = 0; i < n; i++) buf[i] = data[off + i] ^ mask[(off + i) % 4];
      sslClient.write(buf, n);
    }
  };

  // 1) Send config JSON (text frame, opcode 0x01)
  JsonDocument configDoc;
  configDoc["api_key"] = SONIOX_API_KEY;
  configDoc["model"] = "stt-rt-v4";
  configDoc["audio_format"] = "pcm_s16le";
  configDoc["sample_rate"] = 16000;
  configDoc["num_channels"] = 1;
  configDoc["language_hints"][0] = "zh";
  String configStr;
  serializeJson(configDoc, configStr);
  Serial.printf("[stt] sending config: %s\n", configStr.c_str());
  sendFrame(0x01, (const uint8_t*)configStr.c_str(), configStr.length());

  showStatusPanel("识别中...", "传输音频", TFT_CYAN);

  // 2) Send audio in ~2KB chunks (binary frame, opcode 0x02)
  constexpr size_t kSendChunk = 2000;
  size_t byteLen = numSamples * sizeof(int16_t);
  const uint8_t* audioBytes = (const uint8_t*)pcm;
  size_t sentBytes = 0;
  for (size_t off = 0; off < byteLen; off += kSendChunk) {
    size_t chunk = min(kSendChunk, byteLen - off);
    sendFrame(0x02, audioBytes + off, chunk);
    sentBytes += chunk;
    delay(5);
  }
  Serial.printf("[stt] sent %u bytes audio\n", (unsigned)sentBytes);

  // 3) Send empty binary frame to signal end
  sendFrame(0x02, nullptr, 0);
  Serial.println("[stt] sent end-of-stream");

  // 4) Read responses until "finished" or timeout
  showStatusPanel("识别中...", "等待结果", TFT_CYAN);

  g_sttText[0] = '\0';
  String accumulated;
  t0 = millis();

  while (millis() - t0 < 30000) {
    if (!sslClient.connected()) break;
    if (!sslClient.available()) { delay(10); continue; }

    // Read WebSocket frame header
    uint8_t b0 = sslClient.read();
    uint8_t b1 = sslClient.read();
    uint8_t opc = b0 & 0x0F;
    bool masked = b1 & 0x80;
    size_t payloadLen = b1 & 0x7F;

    if (payloadLen == 126) {
      uint8_t ext[2];
      sslClient.readBytes(ext, 2);
      payloadLen = ((size_t)ext[0] << 8) | ext[1];
    } else if (payloadLen == 127) {
      uint8_t ext[8];
      sslClient.readBytes(ext, 8);
      payloadLen = ((size_t)ext[4] << 24) | ((size_t)ext[5] << 16) | ((size_t)ext[6] << 8) | ext[7];
    }

    uint8_t maskKey[4] = {0};
    if (masked) sslClient.readBytes(maskKey, 4);

    if (payloadLen > 32000) { Serial.printf("[stt] frame too large: %u\n", (unsigned)payloadLen); break; }

    char* buf = (char*)malloc(payloadLen + 1);
    if (!buf) break;
    size_t rd = 0;
    while (rd < payloadLen && millis() - t0 < 15000) {
      if (sslClient.available()) { buf[rd] = sslClient.read(); if (masked) buf[rd] ^= maskKey[rd%4]; rd++; }
      else delay(1);
    }
    buf[payloadLen] = '\0';

    if (opc == 0x08) { free(buf); break; } // Close frame
    if (opc == 0x01) { // Text frame
      Serial.printf("[stt] recv: %.200s\n", buf);
      JsonDocument resp;
      if (!deserializeJson(resp, buf, payloadLen)) {
        if (resp.containsKey("error_code")) {
          Serial.printf("[stt] error: %s\n", resp["error_message"].as<const char*>());
          free(buf); break;
        }
        JsonArray tokens = resp["tokens"].as<JsonArray>();
        if (tokens && tokens.size() > 0) {
          // Always take the latest full text (Soniox sends progressive results)
          String latest;
          for (JsonObject tok : tokens) {
            if (tok["text"].is<const char*>()) latest += tok["text"].as<const char*>();
          }
          if (latest.length() > 0) accumulated = latest;
        }
        if (resp["finished"].as<bool>()) {
          Serial.println("[stt] finished");
          free(buf); break;
        }
      }
    }
    free(buf);
  }

  sslClient.stop();

  if (accumulated.length() > 0) {
    strncpy(g_sttText, accumulated.c_str(), kSttBufSize - 1);
    g_sttText[kSttBufSize - 1] = '\0';
    Serial.printf("[stt] result: %s\n", g_sttText);
    return true;
  }

  Serial.println("[stt] no transcription result");
  showStatusPanel("未识别到语音", "请大声说话再试", TFT_ORANGE); delay(1500);
  return false;
}

// ─── DeepSeek LLM ──────────────────────────────────────────────────────────
bool queryDeepSeek(const char* question, const BaguaSector& s, float heading, float pitch, float roll) {
  showStatusPanel("道士思考中...", "卜算天机", TFT_MAGENTA);
  Serial.printf("[llm] question: %s\n", question);

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.useHTTP10(true); // avoid chunked transfer encoding
  http.begin(client, "https://api.deepseek.com/chat/completions");
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", String("Bearer ") + DEEPSEEK_API_KEY);
  http.setTimeout(30000);

  const char* sysPrompt =
      "你是\"玄衡子\"，理性温和的中国道士顾问。"
      "回答简短(3-5句)，结合罗盘方位与八卦解释。"
      "格式：【观】一句共情 【解】2句八卦解释 【行】1-2条建议。"
      "涉及医疗/法律/投资时提醒咨询专业人士。";

  char userMsg[512];
  snprintf(userMsg, sizeof(userMsg),
           "罗盘: heading=%.1f, 卦位=%s(%s/%s), pitch=%.1f, roll=%.1f\n问题: %s",
           heading, s.trigram, s.hanzi, s.direction, pitch, roll, question);

  JsonDocument doc;
  doc["model"] = DEEPSEEK_MODEL;
  doc["temperature"] = 0.7;
  JsonArray messages = doc["messages"].to<JsonArray>();
  JsonObject sys = messages.add<JsonObject>(); sys["role"] = "system"; sys["content"] = sysPrompt;
  JsonObject usr = messages.add<JsonObject>(); usr["role"] = "user"; usr["content"] = userMsg;

  String payload; serializeJson(doc, payload);
  int httpCode = http.POST(payload);
  Serial.printf("[llm] HTTP %d\n", httpCode);

  if (httpCode == 200) {
    String body = http.getString();
    Serial.printf("[llm] body len=%d\n", body.length());
    JsonDocument resp;
    DeserializationError err = deserializeJson(resp, body);
    if (err) {
      Serial.printf("[llm] JSON err: %s first100=%.100s\n", err.c_str(), body.c_str());
    } else {
      const char* content = resp["choices"][0]["message"]["content"];
      if (content) {
        strncpy(g_llmAnswer, content, kLlmBufSize - 1);
        g_llmAnswer[kLlmBufSize - 1] = '\0';
        Serial.printf("[llm] answer: %s\n", g_llmAnswer);
        http.end(); return true;
      } else {
        Serial.printf("[llm] no content, first200=%.200s\n", body.c_str());
      }
    }
  } else {
    Serial.printf("[llm] error code=%d\n", httpCode);
  }
  showStatusPanel("问道失败", "请查看串口日志", TFT_RED); delay(1500);
  http.end(); return false;
}

// ─── Answer Display ────────────────────────────────────────────────────────
void showAnswer() {
  if (!g_llmAnswer || !g_llmAnswer[0]) return;
  M5.Display.clear(TFT_BLACK);
  M5.Display.setTextColor(TFT_CYAN, TFT_BLACK); setFontLarge();
  M5.Display.setCursor(8, 2); M5.Display.print("玄衡子曰：");
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK); setFontSmall();
  M5.Display.setCursor(8, 24); M5.Display.setTextWrap(true);
  M5.Display.print(g_llmAnswer);
  M5.Display.setTextColor(TFT_DARKGREY, TFT_BLACK);
  M5.Display.setCursor(8, 224); M5.Display.print("触摸返回");
}

}  // namespace

// ─── Setup ─────────────────────────────────────────────────────────────────
void setup() {
  auto cfg = M5.config();
  M5.begin(cfg);
  Serial.begin(115200);
  Serial.println("\n[boot] Daoist Compass with STT+LLM");

  g_sttText = (char*)ps_calloc(kSttBufSize, 1);
  g_llmAnswer = (char*)ps_calloc(kLlmBufSize, 1);
  if (!g_sttText) g_sttText = (char*)calloc(kSttBufSize, 1);
  if (!g_llmAnswer) g_llmAnswer = (char*)calloc(kLlmBufSize, 1);

  M5.Display.clear(TFT_BLACK);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK); setFontLarge();
  M5.Display.setCursor(10, 30); M5.Display.printf("WiFi: %s", WIFI_SSID);
  setFontMedium(); M5.Display.setCursor(10, 60); M5.Display.print("正在连接...");

  WiFi.begin(WIFI_SSID, WIFI_PASS);
  uint32_t ws = millis();
  while (!WiFi.isConnected() && millis() - ws < 15000) { delay(300); M5.Display.print("."); }
  if (WiFi.isConnected()) {
    M5.Display.setCursor(10, 80);
    M5.Display.printf("IP: %s", WiFi.localIP().toString().c_str());
    Serial.printf("[wifi] connected: %s\n", WiFi.localIP().toString().c_str());
  } else {
    M5.Display.setCursor(10, 80); M5.Display.print("WiFi 连接失败");
    Serial.println("[wifi] failed");
  }
  delay(800);
  calibrateNorthAndBias();
}

// ─── Loop ──────────────────────────────────────────────────────────────────
void loop() {
  M5.update();

  if (g_appState == STATE_ANSWER) {
    bool goBack = M5.BtnA.wasPressed() || M5.BtnC.wasPressed() || M5.BtnPWR.wasPressed();
    if (!goBack && M5.Touch.getCount() > 0) { auto t = M5.Touch.getDetail(0); if (t.wasPressed()) goBack = true; }
    if (goBack) { g_appState = STATE_IDLE; g_layoutReady = false; }
    delay(30); return;
  }

  float ax, ay, az, gx, gy, gz;
  if (!M5.Imu.getAccelData(&ax, &ay, &az) || !M5.Imu.getGyroData(&gx, &gy, &gz)) { delay(10); return; }

  uint32_t nowMs = millis();
  float dt = (g_lastMs == 0) ? 0.0f : (nowMs - g_lastMs) / 1000.0f;
  g_lastMs = nowMs;
  g_headingDeg = wrap360(g_headingDeg + (gz - g_gyroBiasZ) * dt);

  float pitch = atan2f(-ax, sqrtf(ay*ay+az*az)) * 180.0f / PI;
  float roll = atan2f(ay, az) * 180.0f / PI;
  const BaguaSector& s = baguaFromHeading(g_headingDeg);

  if (M5.BtnB.wasPressed()) { calibrateNorthAndBias(); return; }

  if (g_appState == STATE_IDLE && isListenTriggered()) {
    Serial.println("[flow] listen triggered");
    g_appState = STATE_LISTENING;

    size_t numSamples = recordAudio(5000);
    if (numSamples == 0) {
      showStatusPanel("麦克风错误", "未录到音频", TFT_RED); delay(1500);
      g_appState = STATE_IDLE; g_layoutReady = false; return;
    }

    if (!WiFi.isConnected()) {
      showStatusPanel("无WiFi", "重新连接中...", TFT_ORANGE);
      WiFi.reconnect();
      uint32_t t0 = millis();
      while (!WiFi.isConnected() && millis()-t0 < 8000) delay(200);
      if (!WiFi.isConnected()) {
        showStatusPanel("WiFi连接失败", nullptr, TFT_RED); delay(1500);
        g_appState = STATE_IDLE; g_layoutReady = false; return;
      }
    }

    g_appState = STATE_STT;
    bool sttOk = transcribeAudio(g_audioBuf, numSamples);
    if (!sttOk || !g_sttText[0]) {
      g_appState = STATE_IDLE; g_layoutReady = false; return;
    }
    showStatusPanel("你说的是：", g_sttText, TFT_GREEN); delay(1200);

    g_appState = STATE_THINKING;
    if (queryDeepSeek(g_sttText, s, g_headingDeg, pitch, roll)) {
      g_appState = STATE_ANSWER; showAnswer(); return;
    }
    g_appState = STATE_IDLE; g_layoutReady = false; return;
  }

  if (!g_layoutReady) drawStaticLayout();
  if (!isnan(g_prevNeedleHeading)) drawNeedle(g_prevNeedleHeading, TFT_BLACK);
  drawNeedle(g_headingDeg, TFT_GREEN);
  g_prevNeedleHeading = g_headingDeg;
  drawIdlePanel(g_headingDeg, s);

  static uint32_t lastSerial = 0;
  if (millis() - lastSerial > 1000) {
    lastSerial = millis();
    auto tc = M5.Touch.getCount();
    Serial.printf("Heading:%6.1f Bagua:%s(%s) P:%5.1f R:%5.1f st=%d tc=%d\n",
                  g_headingDeg, s.trigram, s.direction, pitch, roll, (int)g_appState, tc);
  }
  delay(15);
}
