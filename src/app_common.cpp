// 共有グローバルの定義と、ステータス表示・文字/色ユーティリティ・通信
#include "app.h"

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>

Screen currentScreen = SCREEN_SEARCH;
SpiRamAllocator psramAlloc;
String lastStatus;

JsonDocument groupedDoc(&psramAlloc);

JsonDocument detailDoc(&psramAlloc);
bool detailFetched = false;
int currentDetailIndex = -1;

JsonDocument lineDoc(&psramAlloc);
String curLineName;
String curLineRoman;
String curLineColor;
int curLineId = 0;

void showStatus(const String &msg) {
  Serial.println(msg);
  lastStatus = msg;
  M5.Display.setFont(FONT_L);
  M5.Display.setTextSize(1);
  M5.Display.fillRect(0, 0, M5.Display.width(), STATUS_H, TFT_NAVY);
  M5.Display.setTextColor(TFT_WHITE, TFT_NAVY);
  M5.Display.setCursor(8, 6);
  M5.Display.print(msg);
}

// マクロン付きローマ字 (Ō, ū など) はフォント未収録で豆腐になるため、
// 表示前にただのアルファベットへ置き換える
String stripMacrons(const char *s) {
  static const struct {
    const char *from;  // UTF-8 2バイト
    char to;
  } kMap[] = {
      {"\xC4\x80", 'A'}, {"\xC4\x81", 'a'},  // Ā ā
      {"\xC4\x92", 'E'}, {"\xC4\x93", 'e'},  // Ē ē
      {"\xC4\xAA", 'I'}, {"\xC4\xAB", 'i'},  // Ī ī
      {"\xC5\x8C", 'O'}, {"\xC5\x8D", 'o'},  // Ō ō
      {"\xC5\xAA", 'U'}, {"\xC5\xAB", 'u'},  // Ū ū
  };
  String out;
  if (s == nullptr) return out;
  size_t len = strlen(s);
  out.reserve(len);
  for (size_t i = 0; i < len;) {
    bool replaced = false;
    if (i + 1 < len) {
      for (auto &m : kMap) {
        if (s[i] == m.from[0] && s[i + 1] == m.from[1]) {
          out += m.to;
          i += 2;
          replaced = true;
          break;
        }
      }
    }
    if (!replaced) {
      out += s[i];
      i++;
    }
  }
  return out;
}

// "#RRGGBB" 形式の文字列を RGB888 の色値へ変換する
uint32_t parseLineColor(const char *hex) {
  if (hex == nullptr || hex[0] != '#') return 0x888888;
  return (uint32_t)strtoul(hex + 1, nullptr, 16);
}

// 背景色の明度からテキスト色 (黒/白) を選ぶ。
// 注意: uint32_t で渡す色は RGB888 として解釈されるため、
// RGB565 の TFT_WHITE (0xFFFF) を返すとシアンになってしまう
uint32_t textColorFor(uint32_t bg) {
  uint8_t r = bg >> 16, g = bg >> 8, b = bg;
  return (r * 299u + g * 587u + b * 114u) > 128000u ? 0x000000u : 0xFFFFFFu;
}

void connectWiFi() {
  setKeyboardEnabled(false);  // 接続完了までは入力不可 (呼び出し元が再有効化)
  showStatus(String("WiFi接続中: ") + WIFI_SSID);
  // Tab5 の WiFi は ESP32-C6 に SDIO2 経由で接続されている。
  // 公式ボード定義 (m5stack-tab5-p4) なら省略可能だが、明示しておく
  WiFi.setPins(/*clk=*/12, /*cmd=*/13, /*d0=*/11, /*d1=*/10, /*d2=*/9,
               /*d3=*/8, /*rst=*/15);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print('.');
  }
  Serial.println();
  showStatus(String("WiFi接続完了: ") + WiFi.localIP().toString());
}

// GraphQL リクエストを送り、成功なら resDoc に応答を格納する。
// 失敗時はステータス表示して false を返す
bool postGraphQL(JsonDocument &reqDoc, JsonDocument &resDoc) {
  if (WiFi.status() != WL_CONNECTED) {
    connectWiFi();
  }
  String body;
  serializeJson(reqDoc, body);

  WiFiClientSecure client;
  client.setInsecure();  // ステージングAPIのため証明書検証は省略
  HTTPClient http;
  http.setTimeout(15000);
  if (!http.begin(client, TRAINLCD_ENDPOINT)) {
    showStatus("接続の初期化に失敗しました");
    return false;
  }
  http.addHeader("Content-Type", "application/json");
  int status = http.POST(body);
  if (status < 0) {
    // 負値は接続レベルの失敗 (-1: 接続失敗 など)。一度だけリトライする
    Serial.printf("接続失敗 (%d)、リトライします\n", status);
    delay(500);
    status = http.POST(body);
  }
  if (status != HTTP_CODE_OK) {
    http.end();
    showStatus(String("HTTPエラー: ") + status);
    return false;
  }

  DeserializationError err = deserializeJson(resDoc, http.getString());
  http.end();
  if (err) {
    showStatus(String("JSON解析エラー: ") + err.c_str());
    return false;
  }
  if (resDoc["errors"].is<JsonArray>()) {
    showStatus(String("APIエラー: ") +
               (resDoc["errors"][0]["message"] | "unknown"));
    return false;
  }
  return true;
}
