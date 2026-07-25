#include <Arduino.h>
#include <M5Unified.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>

#include "app_config.h"

// LED画面の描画はGFX+JSONの呼び出しが深くなるため、既定の8KBでは足りない
SET_LOOP_TASK_STACK_SIZE(16 * 1024);

// 全体のフォント。L=主要テキスト (32px)、S=バッジや補足 (24px)
static constexpr const lgfx::IFont *FONT_L = &fonts::lgfxJapanGothicP_32;
static constexpr const lgfx::IFont *FONT_S = &fonts::lgfxJapanGothicP_24;

// TrainLCD GraphQL API の stationsByName クエリ
// transportType: RailAndBus で鉄道に加えてバス停・バス路線も取得する
static const char kSearchQuery[] =
    "query StationsByName($name: String!, $limit: Int) {"
    "  stationsByName(name: $name, limit: $limit,"
    "                 transportType: RailAndBus) {"
    "    id groupId name nameKatakana nameRoman address latitude longitude"
    "    threeLetterCode"
    "    lines { id nameShort color transportType }"
    "  }"
    "}";

// 駅詳細用: グループ内の全駅レコード (路線ごと) を取得する
static const char kGroupQuery[] =
    "query GroupStations($gid: Int!) {"
    "  stationGroupStations(groupId: $gid, transportType: RailAndBus) {"
    "    stationNumbers { lineSymbol lineSymbolColor stationNumber }"
    "    line { id nameShort nameRoman color transportType }"
    "  }"
    "}";

// 停車駅一覧用: 路線の駅を順番どおり取得する。
// lines は LED画面の自動運転で各駅の乗り換え案内を出すのに使う
static const char kLineQuery[] =
    "query LineStations($lid: Int!) {"
    "  lineStations(lineId: $lid, transportType: RailAndBus) {"
    "    id name nameKatakana nameRoman"
    "    stationNumbers { stationNumber lineSymbolColor }"
    "    lines { nameShort nameRoman transportType }"
    "  }"
    "}";

// LED画面の自動運転用: 各駅への推定到着/発車時刻 (累積分) を取得する
static const char kEstQuery[] =
    "query Est($from: Int!, $to: Int!, $via: [Int!]) {"
    "  estimateArrivalTimes(fromStationId: $from, toStationId: $to,"
    "                       viaLineIds: $via) {"
    "    routes {"
    "      stops { stationId cumulativeMinutes stopsHere"
    "              departureCumulativeMinutes }"
    "    }"
    "  }"
    "}";

// ---- 画面レイアウト (720x1280 縦向き) ----
static constexpr int32_t STATUS_H = 44;
static constexpr int32_t RESULTS_Y = STATUS_H;
static constexpr int32_t KB_ROWS = 4;
static constexpr int32_t KB_COLS = 4;
static constexpr int32_t KB_H = 560;  // フリックキーボード領域
static constexpr int32_t INPUT_H = 64;
// 画面高 1280 から下を積み上げて決める
static constexpr int32_t SCREEN_W = 720;
static constexpr int32_t SCREEN_H = 1280;
static constexpr int32_t KB_Y = SCREEN_H - KB_H;
static constexpr int32_t INPUT_Y = KB_Y - INPUT_H;
static constexpr int32_t RESULTS_H = INPUT_Y - RESULTS_Y;

enum Screen : uint8_t {
  SCREEN_SEARCH,
  SCREEN_DETAIL,
  SCREEN_LINE,
  SCREEN_DIRECTION,  // LED画面へ入る前の進行方向選択
  SCREEN_LED,
};
static Screen currentScreen = SCREEN_SEARCH;

enum KeyAction : uint8_t {
  KEY_NONE,
  KEY_KANA,
  KEY_MODIFY,  // 濁点・半濁点・小書きのサイクル
  KEY_DEL,
  KEY_CLEAR,
  KEY_SEARCH,
};

// フリックキー: center=タップ、left/up/right/down=フリック方向
struct FlickKey {
  const char *center;
  const char *left, *up, *right, *down;
  KeyAction action;
};

static const FlickKey kFlickmap[KB_ROWS][KB_COLS] = {
    {{"あ", "い", "う", "え", "お", KEY_KANA},
     {"か", "き", "く", "け", "こ", KEY_KANA},
     {"さ", "し", "す", "せ", "そ", KEY_KANA},
     {"削除", nullptr, nullptr, nullptr, nullptr, KEY_DEL}},
    {{"た", "ち", "つ", "て", "と", KEY_KANA},
     {"な", "に", "ぬ", "ね", "の", KEY_KANA},
     {"は", "ひ", "ふ", "へ", "ほ", KEY_KANA},
     {"クリア", nullptr, nullptr, nullptr, nullptr, KEY_CLEAR}},
    {{"ま", "み", "む", "め", "も", KEY_KANA},
     {"や", nullptr, "ゆ", nullptr, "よ", KEY_KANA},
     {"ら", "り", "る", "れ", "ろ", KEY_KANA},
     {nullptr, nullptr, nullptr, nullptr, nullptr, KEY_NONE}},
    {{"小゛゜", nullptr, nullptr, nullptr, nullptr, KEY_MODIFY},
     {"わ", "を", "ん", "ー", nullptr, KEY_KANA},
     {"ー", "・", nullptr, nullptr, nullptr, KEY_KANA},
     {"検索", nullptr, nullptr, nullptr, nullptr, KEY_SEARCH}},
};

// 「小゛゜」キーで循環させる文字列 (3バイトかな文字の連結)
static const char *kModifyCycles[] = {
    "あぁ", "いぃ", "うぅゔ", "えぇ", "おぉ",
    "かが", "きぎ", "くぐ", "けげ", "こご",
    "さざ", "しじ", "すず", "せぜ", "そぞ",
    "ただ", "ちぢ", "つっづ", "てで", "とど",
    "はばぱ", "ひびぴ", "ふぶぷ", "へべぺ", "ほぼぽ",
    "やゃ", "ゆゅ", "よょ", "わゎ",
};

// 大きな応答は PSRAM に置く
struct SpiRamAllocator : ArduinoJson::Allocator {
  void *allocate(size_t size) override {
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
  void deallocate(void *ptr) override { heap_caps_free(ptr); }
  void *reallocate(void *ptr, size_t size) override {
    return heap_caps_realloc(ptr, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
};
static SpiRamAllocator psramAlloc;

static String inputBuffer;
static String lastStatus;
static String lastKeyword;

// 通信中はキーボードを無効化して暗く表示する
static bool kbEnabled = true;

// グループ化した検索結果 (詳細画面や再描画から参照するため保持する)
static JsonDocument groupedDoc(&psramAlloc);

// 検索結果の各エントリのタップ領域
struct TapRegion {
  int32_t y0, y1;
  int index;
};
static TapRegion tapRegions[SEARCH_LIMIT];
static int tapRegionCount = 0;

// 検索結果のスクロール状態 (エントリ単位)
static int resultScrollIndex = 0;
static int32_t resultScrollAccum = 0;
static bool resultsAtEnd = true;  // 末尾まで表示できているか

static int32_t keyX(int col) { return col * M5.Display.width() / KB_COLS; }
static int32_t keyW(int col) { return keyX(col + 1) - keyX(col); }
static int32_t keyH() { return KB_H / KB_ROWS; }

static void showStatus(const String &msg) {
  Serial.println(msg);
  lastStatus = msg;
  M5.Display.setFont(FONT_L);
  M5.Display.setTextSize(1);
  M5.Display.fillRect(0, 0, M5.Display.width(), STATUS_H, TFT_NAVY);
  M5.Display.setTextColor(TFT_WHITE, TFT_NAVY);
  M5.Display.setCursor(8, 6);
  M5.Display.print(msg);
}

static void drawInputField() {
  auto &d = M5.Display;
  d.fillRect(0, INPUT_Y, d.width(), INPUT_H, TFT_BLACK);
  d.drawRect(8, INPUT_Y + 4, d.width() - 16, INPUT_H - 8, TFT_WHITE);
  d.setFont(FONT_L);
  d.setTextSize(1);
  if (inputBuffer.length() == 0) {
    d.setTextColor(TFT_DARKGRAY, TFT_BLACK);
    d.setCursor(20, INPUT_Y + 16);
    d.print("駅名を入力 (例: しぶや)");
  } else {
    d.setTextColor(TFT_GREENYELLOW, TFT_BLACK);
    d.setCursor(20, INPUT_Y + 16);
    d.print(inputBuffer);
    d.print("_");
  }
}

static void drawKeyboard() {
  auto &d = M5.Display;
  // 無効時は全体を暗くして「押せない感」を出す
  const uint8_t dim = kbEnabled ? 100 : 35;
  auto dimmed = [&](uint8_t r, uint8_t g, uint8_t b) {
    return d.color888(r * dim / 100, g * dim / 100, b * dim / 100);
  };
  const uint32_t textColor =
      kbEnabled ? 0xFFFFFFu : d.color888(105, 105, 110);
  for (int row = 0; row < KB_ROWS; row++) {
    for (int col = 0; col < KB_COLS; col++) {
      const FlickKey &key = kFlickmap[row][col];
      int32_t x = keyX(col), y = KB_Y + row * keyH();
      int32_t w = keyW(col), h = keyH();
      if (key.center == nullptr) {
        d.fillRect(x, y, w, h, TFT_BLACK);
        continue;
      }
      uint32_t bg = (key.action == KEY_KANA) ? dimmed(60, 60, 70)
                    : (key.action == KEY_SEARCH) ? dimmed(0, 120, 60)
                                                 : dimmed(100, 70, 40);
      d.fillRoundRect(x + 4, y + 4, w - 8, h - 8, 10, bg);

      // 中央の文字 (かなキーは2倍サイズ)
      d.setFont(FONT_L);
      bool big = (key.action == KEY_KANA);
      d.setTextSize(big ? 2 : 1);
      d.setTextColor(textColor);
      int32_t th = big ? 64 : 32;
      d.setCursor(x + (w - d.textWidth(key.center)) / 2, y + (h - th) / 2);
      d.print(key.center);
      d.setTextSize(1);

      // フリック方向のガイド文字 (小さくグレーで表示)
      d.setFont(FONT_S);
      d.setTextColor(kbEnabled ? d.color888(150, 150, 160)
                               : d.color888(80, 80, 85));
      if (key.up) {
        d.setCursor(x + (w - d.textWidth(key.up)) / 2, y + 8);
        d.print(key.up);
      }
      if (key.down) {
        d.setCursor(x + (w - d.textWidth(key.down)) / 2, y + h - 32);
        d.print(key.down);
      }
      if (key.left) {
        d.setCursor(x + 10, y + (h - 24) / 2);
        d.print(key.left);
      }
      if (key.right) {
        d.setCursor(x + w - d.textWidth(key.right) - 10, y + (h - 24) / 2);
        d.print(key.right);
      }
    }
  }
}

// キーボードの有効/無効を切り替える (検索画面表示中なら見た目も更新)
static void setKeyboardEnabled(bool enabled) {
  if (kbEnabled == enabled) return;
  kbEnabled = enabled;
  if (currentScreen == SCREEN_SEARCH) {
    drawKeyboard();
  }
}

static void flashKey(int row, int col) {
  auto &d = M5.Display;
  d.drawRoundRect(keyX(col) + 4, KB_Y + row * keyH() + 4, keyW(col) - 8,
                  keyH() - 8, 10, TFT_YELLOW);
}

static void unflashKey(int row, int col) {
  auto &d = M5.Display;
  d.drawRoundRect(keyX(col) + 4, KB_Y + row * keyH() + 4, keyW(col) - 8,
                  keyH() - 8, 10, TFT_BLACK);
}

// マクロン付きローマ字 (Ō, ū など) はフォント未収録で豆腐になるため、
// 表示前にただのアルファベットへ置き換える
static String stripMacrons(const char *s) {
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
static uint32_t parseLineColor(const char *hex) {
  if (hex == nullptr || hex[0] != '#') return 0x888888;
  return (uint32_t)strtoul(hex + 1, nullptr, 16);
}

// 背景色の明度からテキスト色 (黒/白) を選ぶ。
// 注意: uint32_t で渡す色は RGB888 として解釈されるため、
// RGB565 の TFT_WHITE (0xFFFF) を返すとシアンになってしまう
static uint32_t textColorFor(uint32_t bg) {
  uint8_t r = bg >> 16, g = bg >> 8, b = bg;
  return (r * 299u + g * 587u + b * 114u) > 128000u ? 0x000000u : 0xFFFFFFu;
}

static void connectWiFi() {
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
static bool postGraphQL(JsonDocument &reqDoc, JsonDocument &resDoc) {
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

// 同じ駅 (groupId) が路線ごとに複数レコードで返るため、1件にまとめて
// 路線リストを統合する
static JsonArray groupByStationGroup(JsonArray stations) {
  groupedDoc.clear();
  JsonArray grouped = groupedDoc.to<JsonArray>();
  for (JsonObject st : stations) {
    int gid = st["groupId"] | 0;
    JsonObject target;
    for (JsonObject g : grouped) {
      if ((g["groupId"] | 0) == gid) {
        target = g;
        break;
      }
    }
    if (target.isNull()) {
      target = grouped.add<JsonObject>();
      target["id"] = st["id"];
      target["groupId"] = gid;
      target["name"] = st["name"];
      target["nameKatakana"] = st["nameKatakana"];
      target["nameRoman"] = st["nameRoman"];
      target["address"] = st["address"];
      target["latitude"] = st["latitude"];
      target["longitude"] = st["longitude"];
      target["threeLetterCode"] = st["threeLetterCode"];
      target["lines"].to<JsonArray>();
    }
    JsonArray mergedLines = target["lines"];
    for (JsonObject line : st["lines"].as<JsonArray>()) {
      bool exists = false;
      for (JsonObject el : mergedLines) {
        if ((el["id"] | 0) == (line["id"] | 0)) {
          exists = true;
          break;
        }
      }
      if (!exists) mergedLines.add(line);
    }
  }
  return grouped;
}

static void clearResults() {
  M5.Display.fillRect(0, RESULTS_Y, M5.Display.width(), RESULTS_H, TFT_BLACK);
}

static void drawStations(JsonArray stations) {
  auto &d = M5.Display;
  clearResults();
  tapRegionCount = 0;

  int32_t y = RESULTS_Y + 6;
  const int32_t yMax = RESULTS_Y + RESULTS_H;
  int index = 0;
  int skipped = 0;
  resultsAtEnd = true;
  for (JsonObject st : stations) {
    if (skipped < resultScrollIndex) {
      skipped++;
      index++;
      continue;
    }
    if (y + 104 > yMax) {
      resultsAtEnd = false;
      break;
    }
    const int32_t entryTop = y;

    // 縦画面は幅が狭いので住所は載せない (詳細画面で表示)
    d.setFont(FONT_L);
    d.setTextColor(TFT_WHITE, TFT_BLACK);
    d.setCursor(8, y);
    d.printf("%s (%s / %s)", st["name"] | "", st["nameKatakana"] | "",
             stripMacrons(st["nameRoman"] | "").c_str());
    y += 38;

    // 路線を色付きバッジで並べる (最大2行まで折り返し)
    d.setFont(FONT_S);
    int32_t x = 24;
    int badgeRow = 1;
    for (JsonObject line : st["lines"].as<JsonArray>()) {
      const char *lineName = line["nameShort"] | "";
      int32_t w = d.textWidth(lineName) + 14;
      if (x + w > d.width() - 8) {
        if (badgeRow >= 2) break;
        badgeRow++;
        x = 24;
        y += 34;
      }
      uint32_t color = parseLineColor(line["color"] | (const char *)nullptr);
      d.fillRoundRect(x, y, w, 30, 5, color);
      d.setTextColor(textColorFor(color));
      d.setCursor(x + 7, y + 3);
      d.print(lineName);
      x += w + 6;
    }
    y += 36;
    d.drawFastHLine(8, y - 3, d.width() - 16, TFT_DARKGRAY);

    tapRegions[tapRegionCount++] = {entryTop, y, index};
    index++;
  }

  // スクロールバー (全件収まらないときだけ)
  const int total = stations.size();
  if (resultScrollIndex > 0 || !resultsAtEnd) {
    const int32_t trackX = d.width() - 8;
    const int32_t trackH = RESULTS_H - 8;
    d.fillRect(trackX, RESULTS_Y + 4, 5, trackH, d.color888(40, 40, 45));
    int32_t thumbH = trackH * tapRegionCount / total;
    if (thumbH < 24) thumbH = 24;
    int32_t thumbY =
        RESULTS_Y + 4 + (trackH - thumbH) * resultScrollIndex /
                            (total > tapRegionCount ? total - tapRegionCount : 1);
    d.fillRoundRect(trackX, thumbY, 5, thumbH, 2, d.color888(150, 150, 160));
  }

  if (stations.size() == 0) {
    d.setFont(FONT_L);
    d.setTextColor(TFT_RED, TFT_BLACK);
    d.setCursor(8, RESULTS_Y + 20);
    d.print("駅が見つかりませんでした");
  }
}

// 検索結果をエントリ単位でスクロールする
static void scrollResults(int delta) {
  const int total = groupedDoc.size();
  if (total == 0) return;
  if (delta > 0 && resultsAtEnd) return;  // 末尾まで見えていたら進めない
  const int before = resultScrollIndex;
  resultScrollIndex += delta;
  if (resultScrollIndex < 0) resultScrollIndex = 0;
  if (resultScrollIndex > total - 1) resultScrollIndex = total - 1;
  if (resultScrollIndex != before) {
    drawStations(groupedDoc.as<JsonArray>());
  }
}

static void printStationsToSerial(JsonArray stations) {
  for (JsonObject st : stations) {
    Serial.printf("[group %d] %s (%s / %s)\n", st["groupId"] | 0,
                  st["name"] | "", st["nameKatakana"] | "",
                  st["nameRoman"] | "");
    Serial.printf("    住所: %s\n", st["address"] | "");
    Serial.printf("    緯度経度: %.6f, %.6f\n", st["latitude"] | 0.0,
                  st["longitude"] | 0.0);
    Serial.print("    路線: ");
    bool first = true;
    for (JsonObject line : st["lines"].as<JsonArray>()) {
      if (!first) Serial.print(", ");
      Serial.print(line["nameShort"] | "");
      first = false;
    }
    Serial.println();
  }
}

static void searchStationsImpl(const String &keyword) {
  showStatus(String("検索中: ") + keyword);

  JsonDocument reqDoc;
  reqDoc["query"] = kSearchQuery;
  reqDoc["variables"]["name"] = keyword;
  reqDoc["variables"]["limit"] = SEARCH_LIMIT;

  JsonDocument resDoc(&psramAlloc);
  if (!postGraphQL(reqDoc, resDoc)) return;

  lastKeyword = keyword;
  resultScrollIndex = 0;
  resultScrollAccum = 0;
  JsonArray grouped =
      groupByStationGroup(resDoc["data"]["stationsByName"].as<JsonArray>());
  printStationsToSerial(grouped);
  drawStations(grouped);
  showStatus(String("検索: ") + keyword + " (" + grouped.size() +
             "件)  タップで詳細");
}

static void searchStations(const String &keyword) {
  setKeyboardEnabled(false);
  searchStationsImpl(keyword);
  setKeyboardEnabled(true);
}

// ---- 駅詳細画面 ----

// 詳細表示中の駅の index と、グループ応答のキャッシュ
// (停車駅画面から戻るときに再取得しないため保持する)
static JsonDocument detailDoc(&psramAlloc);
static bool detailFetched = false;
static int currentDetailIndex = -1;

// 詳細画面の路線行のタップ領域
struct LineTapRegion {
  int32_t x0, x1, y0, y1;
  int lineId;
};
static LineTapRegion lineTapRegions[64];
static int lineTapRegionCount = 0;

static void addLineTapRegion(int32_t x0, int32_t x1, int32_t y0, int32_t y1,
                             int lineId) {
  if (lineTapRegionCount <
      (int)(sizeof(lineTapRegions) / sizeof(lineTapRegions[0]))) {
    lineTapRegions[lineTapRegionCount++] = {x0, x1, y0, y1, lineId};
  }
}

// 詳細画面下部の Play ボタン (E531系風LED表示画面を開く)
static constexpr int32_t PLAY_BTN_W = 180;
static constexpr int32_t PLAY_BTN_H = 56;
static constexpr int32_t PLAY_BTN_X = SCREEN_W - PLAY_BTN_W - 16;
static constexpr int32_t PLAY_BTN_Y = SCREEN_H - PLAY_BTN_H - 12;

static void drawPlayButton() {
  auto &d = M5.Display;
  d.fillRoundRect(PLAY_BTN_X, PLAY_BTN_Y, PLAY_BTN_W, PLAY_BTN_H, 10,
                  d.color888(0, 120, 60));
  // 「▶」はフォント未収録のため三角形を直接描く
  d.fillTriangle(PLAY_BTN_X + 24, PLAY_BTN_Y + 14, PLAY_BTN_X + 24,
                 PLAY_BTN_Y + PLAY_BTN_H - 14, PLAY_BTN_X + 46,
                 PLAY_BTN_Y + PLAY_BTN_H / 2, TFT_WHITE);
  d.setFont(FONT_L);
  d.setTextSize(1);
  d.setTextColor(TFT_WHITE);
  d.setCursor(PLAY_BTN_X + 62, PLAY_BTN_Y + (PLAY_BTN_H - 32) / 2);
  d.print("Play");
}

static void drawBackButton() {
  auto &d = M5.Display;
  d.fillRoundRect(8, 8, 150, 48, 8, d.color888(100, 70, 40));
  d.setFont(FONT_L);
  d.setTextSize(1);
  d.setTextColor(TFT_WHITE);
  d.setCursor(30, 16);
  d.print("← 戻る");
}

static void drawDetailScreen() {
  JsonObject st = groupedDoc[currentDetailIndex];
  currentScreen = SCREEN_DETAIL;
  lineTapRegionCount = 0;
  auto &d = M5.Display;
  d.fillScreen(TFT_BLACK);
  drawBackButton();

  // 駅名 (大)
  d.setFont(FONT_L);
  d.setTextColor(TFT_WHITE, TFT_BLACK);
  d.setTextSize(2);
  d.setCursor(180, 8);
  d.print(st["name"] | "");
  d.setTextSize(1);

  // カナ / ローマ字 + スリーレターコード
  d.setCursor(16, 84);
  d.setTextColor(TFT_LIGHTGRAY, TFT_BLACK);
  d.printf("%s / %s", st["nameKatakana"] | "",
           stripMacrons(st["nameRoman"] | "").c_str());
  const char *tlc = st["threeLetterCode"] | "";
  if (tlc[0] != '\0') {
    int32_t x = d.getCursorX() + 16;
    d.setFont(FONT_S);
    int32_t w = d.textWidth(tlc) + 16;
    d.drawRoundRect(x, 82, w, 30, 4, TFT_WHITE);
    d.setCursor(x + 8, 86);
    d.setTextColor(TFT_WHITE, TFT_BLACK);
    d.print(tlc);
  }

  // 住所と座標 (幅が狭いので小さめのフォント)
  d.setFont(FONT_S);
  d.setTextColor(TFT_LIGHTGRAY, TFT_BLACK);
  d.setCursor(16, 128);
  d.printf("住所: %s", st["address"] | "");
  d.setCursor(16, 158);
  d.printf("座標: %.6f, %.6f", st["latitude"] | 0.0, st["longitude"] | 0.0);

  d.setFont(FONT_L);
  d.setTextColor(TFT_YELLOW, TFT_BLACK);
  d.setCursor(16, 196);
  d.print("路線と駅ナンバリング");
  d.setFont(FONT_S);
  d.setTextColor(TFT_DARKGRAY, TFT_BLACK);
  d.setCursor(d.getCursorX() + 12, 204);
  d.print("(タップで停車駅)");
  d.drawFastHLine(16, 232, d.width() - 32, TFT_DARKGRAY);

  drawPlayButton();

  // 縦画面なので1列レイアウト (下部は Play ボタン分を空ける)
  const int32_t rowH = 46;
  const int32_t listY = 240;
  const int32_t colW = d.width();
  const int maxRows = (PLAY_BTN_Y - 12 - listY) / rowH;
  int row = 0;
  int shown = 0, total = 0;

  if (detailFetched) {
    // 重複レコードを路線IDで除去しながら描画
    int seenLineIds[64];
    int seenCount = 0;
    for (JsonObject rec :
         detailDoc["data"]["stationGroupStations"].as<JsonArray>()) {
      JsonObject line = rec["line"];
      int lineId = line["id"] | 0;
      bool seen = false;
      for (int i = 0; i < seenCount; i++) {
        if (seenLineIds[i] == lineId) {
          seen = true;
          break;
        }
      }
      if (seen) continue;
      if (seenCount < (int)(sizeof(seenLineIds) / sizeof(seenLineIds[0]))) {
        seenLineIds[seenCount++] = lineId;
      }
      total++;
      if (row >= maxRows) continue;  // 表示しきれない分は数だけ数える

      int32_t colX = 16;
      int32_t y = listY + row * rowH;
      row++;
      shown++;
      addLineTapRegion(colX, colX + colW - 24, y, y + rowH, lineId);

      // 駅番号チップ (路線色の背景 + 明度で文字色を選択)
      JsonObject num = rec["stationNumbers"][0];
      const char *numText = num["stationNumber"] | "";
      uint32_t chipColor =
          parseLineColor(num["lineSymbolColor"] | (line["color"] | ""));
      d.setFont(FONT_S);
      if (numText[0] != '\0') {
        int32_t w = d.textWidth(numText) + 18;
        d.fillRoundRect(colX, y, w, 34, 6, chipColor);
        d.setTextColor(textColorFor(chipColor));
        d.setCursor(colX + 9, y + 5);
        d.print(numText);
      } else {
        // 駅番号がない路線は色丸だけ
        d.fillCircle(colX + 16, y + 17, 12, chipColor);
      }

      // 路線名 (和名 + 英名)
      d.setFont(FONT_L);
      d.setTextColor(TFT_WHITE, TFT_BLACK);
      d.setCursor(colX + 120, y + 2);
      d.print(line["nameShort"] | "");
      d.setFont(FONT_S);
      d.setTextColor(TFT_DARKGRAY, TFT_BLACK);
      int32_t ex = d.getCursorX() + 10;
      if (ex < colX + colW - 130) {
        d.setCursor(ex, y + 7);
        d.print(stripMacrons(line["nameRoman"] | ""));
      }
    }
    if (total > shown) {
      d.setFont(FONT_S);
      d.setTextColor(TFT_LIGHTGRAY, TFT_BLACK);
      d.setCursor(16, SCREEN_H - 30);
      d.printf("ほか %d 路線", total - shown);
    }
  } else {
    // 取得失敗時は検索結果が持っている路線リストだけ表示
    for (JsonObject line : st["lines"].as<JsonArray>()) {
      if (row >= maxRows) break;
      int32_t colX = 16;
      int32_t y = listY + row * rowH;
      row++;
      addLineTapRegion(colX, colX + colW - 24, y, y + rowH, line["id"] | 0);
      uint32_t color = parseLineColor(line["color"] | (const char *)nullptr);
      d.fillCircle(colX + 16, y + 17, 12, color);
      d.setFont(FONT_L);
      d.setTextColor(TFT_WHITE, TFT_BLACK);
      d.setCursor(colX + 48, y + 2);
      d.print(line["nameShort"] | "");
    }
  }
}

static void openStationDetail(int index) {
  JsonObject st = groupedDoc[index];
  if (st.isNull()) return;
  currentDetailIndex = index;
  showStatus(String("詳細取得中: ") + (st["name"] | ""));

  JsonDocument reqDoc;
  reqDoc["query"] = kGroupQuery;
  reqDoc["variables"]["gid"] = st["groupId"] | 0;
  detailDoc.clear();
  detailFetched = postGraphQL(reqDoc, detailDoc);
  setKeyboardEnabled(true);  // 再接続でフラグが落ちた場合の回復
  drawDetailScreen();
}

// ---- 停車駅一覧画面 ----

// 停車駅応答のキャッシュとスクロール状態
static JsonDocument lineDoc(&psramAlloc);
static String curLineName;
static String curLineRoman;  // 路線の英語名 (検索結果由来のときは空)
static String curLineColor;
static int curLineId = 0;  // 表示中の路線ID (LED画面の自動運転で使う)
static int lineScrollRow = 0;       // 先頭に表示する駅の index
static int32_t lineScrollAccum = 0; // ドラッグ量の累積 (行単位に変換)
static constexpr int32_t LINE_LIST_Y = 76;
static constexpr int32_t LINE_ROW_H = 40;
// 下部は Play ボタン分を空ける
static constexpr int32_t LINE_LIST_BOTTOM = PLAY_BTN_Y - 12;

static int lineMaxRows() {
  return (LINE_LIST_BOTTOM - LINE_LIST_Y) / LINE_ROW_H;
}

static void drawLineList() {
  auto &d = M5.Display;
  JsonArray stations = lineDoc["data"]["lineStations"].as<JsonArray>();
  const int total = stations.size();
  const int maxRows = lineMaxRows();
  const int maxScroll = total > maxRows ? total - maxRows : 0;
  if (lineScrollRow < 0) lineScrollRow = 0;
  if (lineScrollRow > maxScroll) lineScrollRow = maxScroll;

  d.fillRect(0, LINE_LIST_Y, d.width(), LINE_LIST_BOTTOM - LINE_LIST_Y,
             TFT_BLACK);

  int row = 0;
  for (int i = lineScrollRow; i < total && row < maxRows; i++, row++) {
    JsonObject stn = stations[i];
    int32_t colX = 16;
    int32_t y = LINE_LIST_Y + row * LINE_ROW_H;

    // 駅番号チップ (路線色の背景 + 明度で文字色を選択)
    JsonObject num = stn["stationNumbers"][0];
    const char *numText = num["stationNumber"] | "";
    uint32_t chipColor =
        parseLineColor(num["lineSymbolColor"] | curLineColor.c_str());
    d.setFont(FONT_S);
    if (numText[0] != '\0') {
      int32_t w = d.textWidth(numText) + 14;
      d.fillRoundRect(colX, y + 2, w, 30, 5, chipColor);
      d.setTextColor(textColorFor(chipColor));
      d.setCursor(colX + 7, y + 5);
      d.print(numText);
    } else {
      d.fillCircle(colX + 14, y + 18, 10, chipColor);
    }

    d.setFont(FONT_L);
    d.setTextColor(TFT_WHITE, TFT_BLACK);
    d.setCursor(colX + 110, y + 4);
    d.print(stn["name"] | "");
  }

  // スクロールバー (収まらないときだけ)
  if (maxScroll > 0) {
    const int32_t trackX = d.width() - 8;
    const int32_t trackY = LINE_LIST_Y;
    const int32_t trackH = LINE_LIST_BOTTOM - LINE_LIST_Y - 8;
    d.fillRect(trackX, trackY, 5, trackH, M5.Display.color888(40, 40, 45));
    int32_t thumbH = trackH * maxRows / total;
    if (thumbH < 24) thumbH = 24;
    int32_t thumbY = trackY + (trackH - thumbH) * lineScrollRow / maxScroll;
    d.fillRoundRect(trackX, thumbY, 5, thumbH, 2,
                    M5.Display.color888(150, 150, 160));
  }
}

// 停車駅一覧画面全体を描画する (LED画面から戻るときにも使う)
static void drawLineScreen() {
  currentScreen = SCREEN_LINE;
  auto &d = M5.Display;
  d.fillScreen(TFT_BLACK);
  drawBackButton();
  drawPlayButton();

  JsonArray stations = lineDoc["data"]["lineStations"].as<JsonArray>();

  // 路線カラーのバー + 路線名 + 駅数
  d.fillRoundRect(180, 12, 14, 40, 4, parseLineColor(curLineColor.c_str()));
  d.setFont(FONT_L);
  d.setTextColor(TFT_WHITE, TFT_BLACK);
  d.setCursor(206, 14);
  d.printf("%s (%d駅)", curLineName.c_str(), stations.size());

  drawLineList();
}

static void scrollLineList(int deltaRows) {
  int before = lineScrollRow;
  lineScrollRow += deltaRows;
  // clamp は drawLineList 内で行われる
  JsonArray stations = lineDoc["data"]["lineStations"].as<JsonArray>();
  const int total = stations.size();
  const int maxScroll =
      total > lineMaxRows() ? total - lineMaxRows() : 0;
  if (lineScrollRow < 0) lineScrollRow = 0;
  if (lineScrollRow > maxScroll) lineScrollRow = maxScroll;
  if (lineScrollRow != before) drawLineList();
}

static void openLineStations(int lineId) {
  // 路線名と色を詳細キャッシュ (なければ検索結果) から引く
  const char *lineName = "";
  const char *lineRoman = "";
  const char *lineColor = "";
  if (detailFetched) {
    for (JsonObject rec :
         detailDoc["data"]["stationGroupStations"].as<JsonArray>()) {
      if ((rec["line"]["id"] | 0) == lineId) {
        lineName = rec["line"]["nameShort"] | "";
        lineRoman = rec["line"]["nameRoman"] | "";
        lineColor = rec["line"]["color"] | "";
        break;
      }
    }
  } else {
    // 検索結果の路線リストには英語名がない
    JsonObject st = groupedDoc[currentDetailIndex];
    for (JsonObject line : st["lines"].as<JsonArray>()) {
      if ((line["id"] | 0) == lineId) {
        lineName = line["nameShort"] | "";
        lineColor = line["color"] | "";
        break;
      }
    }
  }

  showStatus(String("停車駅取得中: ") + lineName);
  JsonDocument reqDoc;
  reqDoc["query"] = kLineQuery;
  reqDoc["variables"]["lid"] = lineId;
  lineDoc.clear();
  bool ok = postGraphQL(reqDoc, lineDoc);
  setKeyboardEnabled(true);  // 再接続でフラグが落ちた場合の回復
  if (!ok) {
    // 失敗したら詳細画面に戻す
    drawDetailScreen();
    return;
  }

  curLineName = lineName;
  curLineRoman = stripMacrons(lineRoman);
  curLineColor = lineColor;
  curLineId = lineId;
  lineScrollRow = 0;
  lineScrollAccum = 0;
  drawLineScreen();
}

// ---- E531系風 車内LED電光掲示板画面 (2段表示) ----
// 横向き (1280x720) に切り替え、車内案内表示器の2段LEDを模す。
// 上段: 「次は」(緑) + 駅名 (橙)。インターバルで漢字⇔カタカナ表記が替わる。
// 上段はスクロールせず、収まらないときは横方向に圧縮して表示する。
// 下段: 英語・日本語の案内文を常時スクロールで交互に流す。
// 駅名だけ橙、それ以外の文言は緑。
// 文字を等倍 (1px=1ドット) でオフスクリーンに描き、1ドットを LED_DOT px の
// 丸に拡大してパネルに描画する

static constexpr int32_t LED_ROWS = 32;               // 1段あたり縦32ドット
static constexpr int32_t LED_LANDSCAPE_W = SCREEN_H;  // 横向き時の画面幅
static constexpr int32_t LED_LANDSCAPE_H = SCREEN_W;
// 画面全体をLED描画に使う。縦2段×32ドットが画面高いっぱいになるピッチ
static constexpr int32_t LED_DOT = LED_LANDSCAPE_H / (LED_ROWS * 2);
static constexpr int32_t LED_DOT_R = LED_DOT / 2 - 2;  // LED1粒の半径
static constexpr int32_t LED_COLS = LED_LANDSCAPE_W / LED_DOT;
static constexpr int32_t LED_LINE_H = LED_ROWS * LED_DOT;  // 1段分の高さ
// 実物は1枚の連続したマトリクスなので上下段の間に隙間は設けない
static constexpr int32_t LED_PANEL_H = LED_LINE_H * 2;
static constexpr int32_t LED_PANEL_Y = (LED_LANDSCAPE_H - LED_PANEL_H) / 2;

static constexpr uint32_t LED_ORANGE_ON = 0xFF9600u;
static constexpr uint32_t LED_GREEN_ON = 0x30E830u;
// 消灯ドットの地色。実物は点灯色によらず同じ見た目なので共通にする
static constexpr uint32_t LED_OFF_COLOR = 0x26201Au;

// 文字バッファには色のインデックスを書き込み、描画時にパレットで引く。
// 1段の中で「次は」(緑) と駅名 (橙) のような色の混在ができる
static constexpr uint8_t LED_IDX_OFF = 0;
static constexpr uint8_t LED_IDX_ORANGE = 1;
static constexpr uint8_t LED_IDX_GREEN = 2;
static constexpr uint32_t LED_PALETTE[] = {LED_OFF_COLOR, LED_ORANGE_ON,
                                           LED_GREEN_ON};

// 1段分の表示状態。上段と下段で文字列・色・スクロールを独立に管理する
struct LedLine {
  M5Canvas text{&M5.Display};   // 文字の等倍4bitバッファ (値=色インデックス)
  M5Canvas panel{&M5.Display};  // ドット拡大後の1フレーム (静止表示用)
  // スクロール文全体をドット絵へ展開した帯。毎フレームの描画を
  // クリップ付き pushSprite 1回にして処理落ちを防ぐ
  M5Canvas strip{&M5.Display};
  int32_t stripDots = 0;        // 帯の総ドット列数
  int32_t panelY = 0;           // 画面上の描画Y位置
  // 段のフォント。実物の書体は明朝に近いので等幅明朝を使う。
  // 実物は上段がやや小さいので上段だけ 28px にする
  const lgfx::IFont *font = &fonts::lgfxJapanMincho_32;
  int32_t fixedDots = 0;  // 圧縮表示のとき等倍のまま残す先頭部分の幅
  // ナンバリング行 (圧縮しない)。numW == 0 なら無効
  int32_t numRowY0 = 0, numRowY1 = 0;  // 対象の行範囲
  int32_t numSrcX = 0, numW = 0;       // バッファ内の位置と幅
  bool scrolling = false;
  int32_t scrollDot = 0;  // パネル左端に対応する文字バッファのドット位置
  uint32_t phaseStart = 0, lastStep = 0;
  uint8_t phase = 0;
};
static LedLine ledUpper, ledLower;
// 帯構築の作業用 (消灯ドット1行分)。スタックに置くと溢れるのでグローバル
static M5Canvas ledOffRow(&M5.Display);
static String ledName, ledKana, ledRoman;
static String ledLineName;   // 停車駅一覧から開いたときだけ入る路線名
static String ledLineRoman;  // 路線の英語名。不明なら空
static String ledDestName;    // 行き先駅 (路線の終端駅)。不明なら空
static String ledDestRoman;   // 行き先駅の英語名。不明なら空
static String ledNumber;      // 現在駅の駅ナンバリング。不明なら空
static String ledDestNumber;  // 行き先駅の駅ナンバリング。不明なら空
static String ledTransferJa;  // 乗り換え路線 (「○○線、△△線」)。なければ空
static String ledTransferEn;  // 乗り換え路線の英語 ("the ○○ Line, ...")

// ---- 自動運転 (推定到着時刻に従って実時間で駅を進める) ----
static JsonDocument estDoc(&psramAlloc);     // 往路の estimateArrivalTimes
static JsonDocument estDocRev(&psramAlloc);  // 復路 (折返し用)
static bool ledAutoActive = false;
static bool ledAutoHasReverse = false;  // 復路データが取れているか
static bool ledAutoReversed = false;    // いま復路を走行中か
static uint32_t ledAutoStartMs = 0;  // 運転開始 (始発駅の発車) 時刻
static int ledAutoLeg = -1;          // いま向かっている stops のインデックス
// 0 = 走行中 (次は)、1 = 接近 (まもなく)、2 = 停車中 (ただいま)
static uint8_t ledAutoState = 0;
static String ledUpperPrefix = "次は";  // 上段ブロックの文言
// 推定データの停車時間が0でも、最低これだけは駅にとどまる
static constexpr float LED_MIN_DWELL_MIN = 20.0f / 60.0f;
static Screen ledReturnScreen = SCREEN_DETAIL;  // 閉じたときの戻り先

static constexpr uint32_t LED_STATIC_MS = 3000;  // 静止フェーズの表示時間
static constexpr uint32_t LED_STEP_MS = 12;      // スクロール1ドットの周期

// 「次は」と駅名の間に置く間隔 (ドット)
static constexpr int32_t LED_FIXED_GAP = 4;

// startDot: パネル左端に置く文字バッファのドット位置 (負なら左に余白)。
// fixedDots がある静止表示 (上段) は、先頭 (次は) を左詰め等倍で置き、
// 残り幅に駅名を等倍配置する。入り切らないときだけ駅名を圧縮する
// (圧縮は範囲内に点灯ドットが1つでもあれば点灯扱いにして字画を残す)
static void ledRender(LedLine &L, int32_t startDot) {
  const int32_t textW = L.text.width();
  const bool fixedLayout =
      !L.scrolling && L.fixedDots > 0 && L.fixedDots + 8 < LED_COLS;
  for (int32_t cx = 0; cx < LED_COLS; cx++) {
    // このパネル列に対応する文字バッファの範囲 [x0, x1)。x0==x1 なら消灯
    int32_t x0 = 0, x1 = 0;
    int32_t numX0 = 0, numX1 = 0;
    bool numOverride = false;
    if (fixedLayout) {
      const int32_t fixed = L.fixedDots;
      const int32_t nameX = fixed + LED_FIXED_GAP;  // 駅名領域の開始列
      const int32_t nameW = textW - fixed;
      const int32_t avail = LED_COLS - nameX;
      if (cx < fixed) {
        x0 = cx;  // 「次は」は等倍
        x1 = cx + 1;
      } else if (cx >= nameX) {
        if (nameW <= avail) {
          // 駅名は等倍のまま、使える領域の中央に寄せる
          const int32_t sx = fixed + (cx - nameX) - (avail - nameW) / 2;
          if (sx >= fixed && sx < textW) {
            x0 = sx;
            x1 = sx + 1;
          }
        } else {
          x0 = fixed + (cx - nameX) * nameW / avail;  // 駅名だけ圧縮
          x1 = fixed + (cx - nameX + 1) * nameW / avail;
          // ナンバリングの行だけは圧縮せず、等倍のまま中央に置く
          if (L.numW > 0) {
            numOverride = true;
            const int32_t dstStart = nameX + (avail - L.numW) / 2;
            const int32_t sx2 = L.numSrcX + (cx - dstStart);
            if (sx2 >= L.numSrcX && sx2 < L.numSrcX + L.numW) {
              numX0 = sx2;
              numX1 = sx2 + 1;
            }
          }
        }
      }
    } else if (L.scrolling || textW <= LED_COLS) {
      const int32_t sx = startDot + cx;
      if (sx >= 0 && sx < textW) {
        x0 = sx;
        x1 = sx + 1;
      }
    } else {
      x0 = cx * textW / LED_COLS;  // fixedDots がない長文の静止は全体圧縮
      x1 = (cx + 1) * textW / LED_COLS;
    }
    for (int32_t cy = 0; cy < LED_ROWS; cy++) {
      int32_t a0 = x0, a1 = x1;
      if (numOverride && cy >= L.numRowY0 && cy < L.numRowY1) {
        a0 = numX0;
        a1 = numX1;
      }
      uint32_t v = LED_IDX_OFF;
      for (int32_t x = a0; x < a1 && v == LED_IDX_OFF; x++) {
        v = L.text.readPixelValue(x, cy);
      }
      if (v >= sizeof(LED_PALETTE) / sizeof(LED_PALETTE[0])) v = LED_IDX_OFF;
      L.panel.fillCircle(cx * LED_DOT + LED_DOT / 2,
                         cy * LED_DOT + LED_DOT / 2, LED_DOT_R,
                         LED_PALETTE[v]);
    }
  }
  L.panel.pushSprite(0, L.panelY);
}

// スクロール文全体をドット絵の帯に展開する (前後に空白パネル1枚ぶん)。
// メモリ確保に失敗したら false (毎フレーム描画にフォールバック)
static bool ledBuildStrip(LedLine &L) {
  const int32_t textW = L.text.width();
  L.stripDots = textW + LED_COLS * 2;
  const int32_t stripW = L.stripDots * LED_DOT;
  L.strip.deleteSprite();
  L.strip.setPsram(true);
  L.strip.setColorDepth(16);
  if (L.strip.createSprite(stripW, LED_LINE_H) == nullptr) {
    Serial.println("[LED] 帯の確保に失敗、毎フレーム描画へフォールバック");
    return false;
  }

  // 消灯ドットだけの1行を作り、行単位で帯へ敷き詰める。
  // 注意: PSRAMスプライトへの横幅いっぱいの塗りつぶしは、LovyanGFX内部で
  // alloca(幅×2バイト) が走りスタックが溢れるため fillSprite は呼ばない
  // (createSprite がバッファをゼロ=黒で初期化してくれる)
  ledOffRow.setPsram(true);
  ledOffRow.setColorDepth(16);
  if (ledOffRow.createSprite(stripW, LED_DOT) == nullptr) {
    L.strip.deleteSprite();
    return false;
  }
  for (int32_t cx = 0; cx < L.stripDots; cx++) {
    ledOffRow.fillCircle(cx * LED_DOT + LED_DOT / 2, LED_DOT / 2, LED_DOT_R,
                         LED_OFF_COLOR);
  }
  for (int32_t cy = 0; cy < LED_ROWS; cy++) {
    ledOffRow.pushSprite(&L.strip, 0, cy * LED_DOT);
  }
  ledOffRow.deleteSprite();

  // 点灯ドットを上書きする
  for (int32_t cx = 0; cx < L.stripDots; cx++) {
    const int32_t sx = cx - LED_COLS;
    if (sx < 0 || sx >= textW) continue;
    for (int32_t cy = 0; cy < LED_ROWS; cy++) {
      const uint32_t v = L.text.readPixelValue(sx, cy);
      if (v == LED_IDX_OFF ||
          v >= sizeof(LED_PALETTE) / sizeof(LED_PALETTE[0])) {
        continue;
      }
      L.strip.fillCircle(cx * LED_DOT + LED_DOT / 2,
                         cy * LED_DOT + LED_DOT / 2, LED_DOT_R,
                         LED_PALETTE[v]);
    }
  }
  return true;
}

// スクロールの1フレームを表示する
static void ledPushScrollFrame(LedLine &L) {
  if (L.strip.getBuffer() != nullptr) {
    L.strip.pushSprite(-(L.scrollDot + LED_COLS) * LED_DOT, L.panelY);
  } else {
    ledRender(L, L.scrollDot);  // 帯が確保できなかったときのフォールバック
  }
}

// 文字バッファ構築後の共通後処理。タイマーを起こし、初回フレームを描く
static void ledFinishText(LedLine &L, bool forceScroll) {
  L.phaseStart = millis();
  L.lastStep = L.phaseStart;
  // スクロールは呼び出し元の指定のみ。静止で収まらない分は圧縮描画になる
  L.scrolling = forceScroll;
  if (L.scrolling) {
    ledBuildStrip(L);
    L.scrollDot = -LED_COLS;  // 右端から流れ込む
    ledPushScrollFrame(L);
  } else {
    L.strip.deleteSprite();  // 静止表示に帯は不要
    const int32_t w = L.text.width();
    ledRender(L, w > LED_COLS ? 0 : -(LED_COLS - w) / 2);  // 中央寄せ
  }
}

// 色分けした文字列の区間
struct LedSeg {
  String text;
  uint8_t color;
};

// 区間列を順に描き込み、初回フレームを描く。パネルに収まらなければスクロール
static void ledSetText(LedLine &L, std::initializer_list<LedSeg> segs,
                       bool forceScroll) {
  L.text.deleteSprite();
  L.text.setColorDepth(4);  // 画素値=色インデックス
  L.text.setFont(L.font);
  L.text.setTextSize(1);
  int32_t w = 0, lastW = 0;
  for (const LedSeg &s : segs) {
    lastW = L.text.textWidth(s.text.c_str());
    w += lastW;
  }
  // 圧縮表示になったとき、最後の区間 (駅名) 以外は等倍のまま残す
  L.fixedDots = w - lastW;
  L.numW = 0;  // ナンバリング行の特別扱いは上段専用
  if (w < 1) w = 1;
  L.text.createSprite(w, LED_ROWS);
  L.text.fillSprite(LED_IDX_OFF);
  // フォントが段の高さより小さいときは上下センタリング
  L.text.setCursor(0, (LED_ROWS - L.text.fontHeight()) / 2);
  for (const LedSeg &s : segs) {
    L.text.setTextColor(s.color);
    L.text.print(s.text);
  }

  ledFinishText(L, forceScroll);
}

// 上段: 「次は」(緑) + 駅名 (橙)。
// phase 0 = 漢字、1 = カタカナ、2 = 英語 (駅名の下にナンバリング)。
// 「次」「は」は駅名の1/4サイズ (縦横半分) で、左上に「次」・右下に「は」を
// 組んだ正方形ブロックにする (実物の表示器風)。
// 間隔は描画側 (LED_FIXED_GAP) が入れるので全角スペースは挟まない。
// 収まらないときは駅名だけ圧縮され、「次は」ブロックの幅は変わらない
static constexpr uint8_t LED_UPPER_PHASES = 3;
static constexpr int32_t LED_EN_NAME_H = 20;  // 英語駅名の高さ

static void ledUpperStart(uint8_t phase) {
  LedLine &L = ledUpper;
  // 英語名がなければ英語フェーズは飛ばす
  if (phase == 2 && ledRoman.length() == 0) phase = 0;
  L.phase = phase;
  const bool en = (phase == 2);
  const String &name = en                                        ? ledRoman
                       : (phase == 1 && ledKana.length() > 0) ? ledKana
                                                              : ledName;

  L.text.deleteSprite();
  L.text.setColorDepth(4);  // 画素値=色インデックス
  L.text.setTextSize(1);
  // 駅名フォントの半分の高さ = 1/4サイズの文字
  const lgfx::IFont *smallFont = &fonts::lgfxJapanMincho_12;
  L.text.setFont(smallFont);
  const int32_t half = L.text.fontHeight();
  // 停車中 (ただいま) は左のブロックを出さず、駅名を幅全体で表示する
  const bool stopped = (ledUpperPrefix == "ただいま");
  const int32_t prefixW =
      stopped ? 0 : half * 2;  // 「次」「は」を対角に組んだ正方形
  int32_t nameH, nameW, romanW = 0, numW = 0;
  // 英語駅名の下に出すカッコ付きナンバリング (例: (JY-01))
  const String numText =
      ledNumber.length() > 0 ? "(" + ledNumber + ")" : String();
  if (en) {
    // 英語名 (20ドット) の下にナンバリング (12ドット) を重ねて段いっぱい
    L.text.setFont(&fonts::lgfxJapanMincho_20);
    romanW = L.text.textWidth(name.c_str());
    L.text.setFont(smallFont);
    numW = numText.length() > 0 ? L.text.textWidth(numText.c_str()) : 0;
    nameW = romanW > numW ? romanW : numW;
    nameH = LED_EN_NAME_H + half;
  } else {
    L.text.setFont(L.font);
    nameH = L.text.fontHeight();
    nameW = L.text.textWidth(name.c_str());
  }
  int32_t w = prefixW + nameW;
  if (w < 1) w = 1;
  L.fixedDots = prefixW;
  L.numW = 0;  // 英語フェーズでナンバリングがあるときだけ後で設定する
  L.text.createSprite(w, LED_ROWS);
  L.text.fillSprite(LED_IDX_OFF);

  const int32_t top = (LED_ROWS - nameH) / 2;  // 駅名と天地を揃える
  L.text.setFont(smallFont);
  L.text.setTextColor(LED_IDX_GREEN);
  if (stopped) {
    // 接頭語なし (駅名のみ)
  } else if (en) {
    // 英語フェーズは Next / Soon を1行で表示する
    const char *enPrefix =
        (ledUpperPrefix == "まもなく") ? "Soon" : "Next";
    L.text.setCursor(0, top + (nameH - half) / 2);
    L.text.print(enPrefix);
  } else {
    // 「次は」(2文字) は左上/右下の対角、「まもなく」(4文字) は2x2で組む
    const int nPref = ledUpperPrefix.length() / 3;  // かなは3バイト/文字
    for (int k = 0; k < nPref && k < 4; k++) {
      int32_t px, py;
      if (nPref <= 2) {
        px = k * half;
        py = top + k * (nameH - half);
      } else {
        px = (k % 2) * half;
        py = top + (k / 2) * (nameH - half);
      }
      L.text.setCursor(px, py);
      L.text.print(ledUpperPrefix.substring(k * 3, k * 3 + 3));
    }
  }
  L.text.setTextColor(LED_IDX_ORANGE);
  if (en) {
    L.text.setFont(&fonts::lgfxJapanMincho_20);
    L.text.setCursor(prefixW + (nameW - romanW) / 2, top);
    L.text.print(name);
    if (numText.length() > 0) {
      L.text.setFont(smallFont);
      L.text.setCursor(prefixW + (nameW - numW) / 2, top + LED_EN_NAME_H);
      L.text.print(numText);
      // ナンバリング行は圧縮対象から外す (ledRender が等倍で中央に置く)
      L.numRowY0 = top + LED_EN_NAME_H;
      L.numRowY1 = top + nameH;
      L.numSrcX = prefixW + (nameW - numW) / 2;
      L.numW = numW;
    }
  } else {
    L.text.setFont(L.font);
    L.text.setCursor(prefixW, top);
    L.text.print(name);
  }

  ledFinishText(L, false);
}

// 下段: 日本語の行き先案内 → 英語の行き先案内 → 乗り換え案内 (日/英) の順で
// 常時スクロールで循環。駅名だけ橙、それ以外は緑
static constexpr uint8_t LED_LOWER_PHASES = 4;

static void ledLowerStart(uint8_t phase) {
  // 乗り換え情報がないフェーズは飛ばす
  if (phase == 2 && ledTransferJa.length() == 0) phase = 0;
  if (phase == 3 && ledTransferEn.length() == 0) phase = 0;
  ledLower.phase = phase;
  if (phase == 0) {
    // 日本語の案内。路線と行き先が分かれば「〜線、○○行きです。」
    if (ledLineName.length() > 0 && ledDestName.length() > 0) {
      ledSetText(ledLower,
                 {{String("この電車は、") + ledLineName + " ",
                   LED_IDX_GREEN},
                  {ledDestName, LED_IDX_ORANGE},
                  {" 行きです。", LED_IDX_GREEN}},
                 true);
    } else {
      ledSetText(ledLower,
                 {{"まもなく　", LED_IDX_GREEN},
                  {ledName, LED_IDX_ORANGE},
                  {"　です。", LED_IDX_GREEN}},
                 true);
    }
  } else if (phase == 1) {
    // 英語の案内。駅名の後ろにはナンバリングを付ける (例: Tokyo(JY-01))
    String nextRoman = ledRoman;
    if (ledNumber.length() > 0) {
      nextRoman += "(" + ledNumber + ")";
    }
    // 路線と行き先が分かれば行き先案内、なければ Next
    if (ledLineRoman.length() > 0 && ledDestRoman.length() > 0) {
      String destRoman = ledDestRoman;
      if (ledDestNumber.length() > 0) {
        destRoman += "(" + ledDestNumber + ")";
      }
      ledSetText(ledLower,
                 {{String("This is a ") + ledLineRoman + " train for ",
                   LED_IDX_GREEN},
                  {destRoman, LED_IDX_ORANGE},
                  {".", LED_IDX_GREEN}},
                 true);
    } else {
      ledSetText(ledLower,
                 {{"Next  ", LED_IDX_GREEN}, {nextRoman, LED_IDX_ORANGE}},
                 true);
    }
  } else if (phase == 2) {
    // 日本語の乗り換え案内
    ledSetText(ledLower,
               {{ledTransferJa + "は、お乗り換えです。", LED_IDX_GREEN}},
               true);
  } else {
    // 英語の乗り換え案内
    ledSetText(ledLower,
               {{String("Please change here for ") + ledTransferEn + ".",
                 LED_IDX_GREEN}},
               true);
  }
}

// lineName/lineRoman: 路線名が分かっている画面から開くときに渡す (不明なら "")。
// destEnd: 進行方向。0 = 停車駅リスト先頭方面、1 = 末尾方面、-1 = 自動
static void openLedDisplay(const char *lineName, const char *lineRoman,
                           int destEnd) {
  JsonObject st = groupedDoc[currentDetailIndex];
  if (st.isNull()) return;
  ledName = (const char *)(st["name"] | "");
  ledKana = (const char *)(st["nameKatakana"] | "");
  ledRoman = stripMacrons(st["nameRoman"] | "");
  ledLineName = lineName;
  ledLineRoman = lineRoman;
  // 方向選択画面から開いたときの戻り先は停車駅一覧にする
  ledReturnScreen =
      (currentScreen == SCREEN_DIRECTION) ? SCREEN_LINE : currentScreen;

  // 行き先 = 停車駅一覧キャッシュの終端駅 (現在駅と反対側の端を選ぶ)
  ledDestName = "";
  ledDestRoman = "";
  ledNumber = "";
  ledDestNumber = "";
  int autoFromId = 0, autoToId = 0;  // 自動運転用の現在駅/行き先駅ID
  if (ledLineName.length() > 0) {
    JsonArray sts = lineDoc["data"]["lineStations"].as<JsonArray>();
    if (sts.size() > 0) {
      JsonObject first = sts[0];
      JsonObject last = sts[sts.size() - 1];
      // 指定された方向の終端駅を行き先にする (自動なら現在駅と反対側の端)
      JsonObject dest;
      if (destEnd == 0) {
        dest = first;
      } else if (destEnd == 1) {
        dest = last;
      } else {
        dest = (ledName == (const char *)(last["name"] | "")) ? first : last;
      }
      ledDestName = (const char *)(dest["name"] | "");
      ledDestRoman = stripMacrons(dest["nameRoman"] | "");
      ledDestNumber =
          (const char *)(dest["stationNumbers"][0]["stationNumber"] | "");
      autoToId = dest["id"] | 0;
      // 現在駅のナンバリングは停車駅リストの該当駅から引く
      for (JsonObject s : sts) {
        if (ledName == (const char *)(s["name"] | "")) {
          ledNumber =
              (const char *)(s["stationNumbers"][0]["stationNumber"] | "");
          autoFromId = s["id"] | 0;
          break;
        }
      }
    }
  } else if (detailFetched) {
    // 路線コンテキストがないときは代表 (先頭レコード) のナンバリングを使う
    ledNumber = (const char *)(detailDoc["data"]["stationGroupStations"][0]
                                        ["stationNumbers"][0]["stationNumber"] |
                               "");
  }

  // 乗り換え案内: 同じ駅に乗り入れる他の鉄道路線 (バスと表示中の路線は除く)
  ledTransferJa = "";
  ledTransferEn = "";
  if (detailFetched) {
    int seenIds[10];
    String romans[10];  // 英語名は最後の1つだけ "and" で繋ぐため貯めておく
    int transferCount = 0;
    int romanCount = 0;
    for (JsonObject rec :
         detailDoc["data"]["stationGroupStations"].as<JsonArray>()) {
      JsonObject line = rec["line"];
      const char *nm = line["nameShort"] | "";
      if (nm[0] == '\0') continue;
      if (strcmp(line["transportType"] | "", "Bus") == 0) continue;
      if (ledLineName == nm) continue;
      const int id = line["id"] | 0;
      bool seen = false;
      for (int i = 0; i < transferCount; i++) {
        if (seenIds[i] == id) {
          seen = true;
          break;
        }
      }
      if (seen) continue;
      if (transferCount >= (int)(sizeof(seenIds) / sizeof(seenIds[0]))) break;
      seenIds[transferCount++] = id;
      if (ledTransferJa.length() > 0) ledTransferJa += "、";
      ledTransferJa += nm;
      String roman = stripMacrons(line["nameRoman"] | "");
      if (roman.length() > 0) {
        romans[romanCount++] = roman;
      }
    }
    // "the A Line, the B Line and the C Line" の形に組む
    for (int i = 0; i < romanCount; i++) {
      if (i > 0) {
        ledTransferEn += (i == romanCount - 1) ? " and " : ", ";
      }
      ledTransferEn += "the " + romans[i];
    }
  } else {
    // 詳細未取得時は検索結果の路線リストから (英語名がないため日本語のみ)
    int count = 0;
    for (JsonObject line : st["lines"].as<JsonArray>()) {
      const char *nm = line["nameShort"] | "";
      if (nm[0] == '\0') continue;
      if (strcmp(line["transportType"] | "", "Bus") == 0) continue;
      if (ledLineName == nm) continue;
      if (count++ >= 10) break;
      if (ledTransferJa.length() > 0) ledTransferJa += "、";
      ledTransferJa += nm;
    }
  }

  // 推定到着時刻が取れれば、実時間で駅が進む自動運転にする
  ledAutoActive = false;
  ledAutoHasReverse = false;
  ledAutoReversed = false;
  ledUpperPrefix = "次は";
  if (curLineId != 0 && autoFromId != 0 && autoToId != 0 &&
      autoFromId != autoToId && ledLineName.length() > 0) {
    showStatus("走行時刻を取得中...");
    JsonDocument reqDoc;
    reqDoc["query"] = kEstQuery;
    reqDoc["variables"]["from"] = autoFromId;
    reqDoc["variables"]["to"] = autoToId;
    reqDoc["variables"]["via"][0] = curLineId;
    estDoc.clear();
    if (postGraphQL(reqDoc, estDoc)) {
      JsonArray stops =
          estDoc["data"]["estimateArrivalTimes"]["routes"][0]["stops"];
      if (stops.size() >= 2) {
        ledAutoActive = true;
        ledAutoStartMs = millis();
        ledAutoLeg = -1;
        ledAutoState = 0;
      }
    }
    if (ledAutoActive) {
      // 折返し用に逆方向 (行き先 → 元の駅) の時刻も取っておく
      JsonDocument revReq;
      revReq["query"] = kEstQuery;
      revReq["variables"]["from"] = autoToId;
      revReq["variables"]["to"] = autoFromId;
      revReq["variables"]["via"][0] = curLineId;
      estDocRev.clear();
      if (postGraphQL(revReq, estDocRev)) {
        JsonArray rs =
            estDocRev["data"]["estimateArrivalTimes"]["routes"][0]["stops"];
        if (rs.size() >= 2) ledAutoHasReverse = true;
      }
    }
    setKeyboardEnabled(true);  // 再接続でフラグが落ちた場合の回復
  }

  for (LedLine *L : {&ledUpper, &ledLower}) {
    L->panel.setPsram(true);
    L->panel.setColorDepth(16);
    if (L->panel.createSprite(LED_LANDSCAPE_W, LED_LINE_H) == nullptr) {
      ledUpper.panel.deleteSprite();
      ledLower.panel.deleteSprite();
      showStatus("LED画面用のメモリ確保に失敗しました");
      return;
    }
    // createSprite がゼロ=黒で初期化するので fillSprite は不要 (allocaを回避)
  }
  ledUpper.panelY = LED_PANEL_Y;
  ledLower.panelY = LED_PANEL_Y + LED_LINE_H;
  ledUpper.font = &fonts::lgfxJapanMincho_24;  // 実物は上段がやや小さい
  ledLower.font = &fonts::lgfxJapanMincho_28;
  auto &d = M5.Display;
  d.setRotation(1);  // 横向き (上下逆なら 3 に変更)
  d.fillScreen(TFT_BLACK);

  currentScreen = SCREEN_LED;
  ledUpperStart(0);
  ledLowerStart(0);
}

// ---- 進行方向の選択画面 ----
// 停車駅一覧の Play から呼ばれ、路線の両端どちらへ向かうかを選ばせる

static constexpr int32_t DIR_BTN_X = 40;
static constexpr int32_t DIR_BTN_W = SCREEN_W - DIR_BTN_X * 2;
static constexpr int32_t DIR_BTN_H = 180;
static constexpr int32_t DIR_BTN1_Y = 320;
static constexpr int32_t DIR_BTN2_Y = 560;

static void drawDirectionButton(int32_t y, const String &label) {
  auto &d = M5.Display;
  const uint32_t bg = parseLineColor(curLineColor.c_str());
  d.fillRoundRect(DIR_BTN_X, y, DIR_BTN_W, DIR_BTN_H, 16, bg);
  d.setFont(FONT_L);
  d.setTextSize(1);
  d.setTextColor(textColorFor(bg));
  d.setCursor(DIR_BTN_X + (DIR_BTN_W - d.textWidth(label.c_str())) / 2,
              y + (DIR_BTN_H - 32) / 2);
  d.print(label);
}

static void drawDirectionScreen() {
  currentScreen = SCREEN_DIRECTION;
  auto &d = M5.Display;
  d.fillScreen(TFT_BLACK);
  drawBackButton();

  JsonArray sts = lineDoc["data"]["lineStations"].as<JsonArray>();
  const char *firstName = sts[0]["name"] | "";
  const char *lastName = sts[sts.size() - 1]["name"] | "";

  d.setFont(FONT_L);
  d.setTextSize(1);
  d.setTextColor(TFT_WHITE, TFT_BLACK);
  const char *title = "進行方向を選択してください";
  d.setCursor((d.width() - d.textWidth(title)) / 2, 200);
  d.print(title);

  drawDirectionButton(DIR_BTN1_Y, String("▲ ") + firstName + " 方面");
  drawDirectionButton(DIR_BTN2_Y, String("▼ ") + lastName + " 方面");
}

// Play 押下時の入口。終端駅では方向が1つしかないので選択画面を飛ばす
static void openDirectionSelect() {
  JsonArray sts = lineDoc["data"]["lineStations"].as<JsonArray>();
  if (sts.size() < 2) {
    openLedDisplay(curLineName.c_str(), curLineRoman.c_str(), -1);
    return;
  }
  const char *stName = groupedDoc[currentDetailIndex]["name"] | "";
  if (strcmp(stName, sts[0]["name"] | "") == 0) {
    openLedDisplay(curLineName.c_str(), curLineRoman.c_str(), 1);
  } else if (strcmp(stName, sts[sts.size() - 1]["name"] | "") == 0) {
    openLedDisplay(curLineName.c_str(), curLineRoman.c_str(), 0);
  } else {
    drawDirectionScreen();
  }
}

// 駅の lines 配列から乗り換え文字列を組み立てる (バスと乗車中の路線は除く)
static void buildTransferStrings(JsonArray lines) {
  ledTransferJa = "";
  ledTransferEn = "";
  String romans[10];
  int romanCount = 0;
  int count = 0;
  for (JsonObject line : lines) {
    const char *nm = line["nameShort"] | "";
    if (nm[0] == '\0') continue;
    if (strcmp(line["transportType"] | "", "Bus") == 0) continue;
    if (ledLineName == nm) continue;
    if (count++ >= 10) break;
    if (ledTransferJa.length() > 0) ledTransferJa += "、";
    ledTransferJa += nm;
    String roman = stripMacrons(line["nameRoman"] | "");
    if (roman.length() > 0 && romanCount < 10) romans[romanCount++] = roman;
  }
  for (int i = 0; i < romanCount; i++) {
    if (i > 0) ledTransferEn += (i == romanCount - 1) ? " and " : ", ";
    ledTransferEn += "the " + romans[i];
  }
}

// 自動運転: 推定到着時刻と経過時間から「いま向かっている駅」を求め、
// 変化したら表示中の駅情報と上段/下段を差し替える。
// 到着40秒前からは「まもなく」、到着後は発車まで「ただいま」表示になり、
// 終点では折返して逆方向へ向かう。停車時間が短い駅でも最低20秒はとどまる
static void ledAutoUpdate() {
  JsonArray stops = (ledAutoReversed ? estDocRev : estDoc)
      ["data"]["estimateArrivalTimes"]["routes"][0]["stops"];
  int n = stops.size();
  if (n < 2) return;
  float elapsed = (float)(millis() - ledAutoStartMs) / 60000.0f;

  // 終点到着から1.5分たったら折返し発車する
  // (復路データがなければ同じ方向をやり直す)
  const float lastArrive = stops[n - 1]["cumulativeMinutes"] | 0.0f;
  if (elapsed > lastArrive + 1.5f) {
    if (ledAutoHasReverse) {
      ledAutoReversed = !ledAutoReversed;
      stops = (ledAutoReversed ? estDocRev : estDoc)
          ["data"]["estimateArrivalTimes"]["routes"][0]["stops"];
      n = stops.size();
      // 行き先表示を新しいルートの終端駅に差し替える
      const int destId = stops[n - 1]["stationId"] | 0;
      for (JsonObject s : lineDoc["data"]["lineStations"].as<JsonArray>()) {
        if ((s["id"] | 0) == destId) {
          ledDestName = (const char *)(s["name"] | "");
          ledDestRoman = stripMacrons(s["nameRoman"] | "");
          ledDestNumber =
              (const char *)(s["stationNumbers"][0]["stationNumber"] | "");
          break;
        }
      }
    }
    ledAutoStartMs = millis();
    elapsed = 0.0f;
    ledAutoLeg = -1;
  }

  // いま向かっている駅 = 発車時刻 (最低停車時間を保証) を
  // まだ過ぎていない最初の停車駅
  int leg = -1;
  float arrive = 0.0f;
  for (int i = 1; i < n; i++) {
    if (!(stops[i]["stopsHere"] | true)) continue;  // 通過駅は飛ばす
    leg = i;
    arrive = stops[i]["cumulativeMinutes"] | 0.0f;
    const float depart = stops[i]["departureCumulativeMinutes"] | 0.0f;
    const float effDepart =
        depart > arrive + LED_MIN_DWELL_MIN ? depart
                                            : arrive + LED_MIN_DWELL_MIN;
    if (elapsed < effDepart) break;
  }
  if (leg < 0) return;

  const uint8_t state = elapsed >= arrive                      ? 2
                        : elapsed >= arrive - 40.0f / 60.0f ? 1
                                                            : 0;
  if (leg == ledAutoLeg && state == ledAutoState) return;
  const bool legChanged = (leg != ledAutoLeg);
  ledAutoLeg = leg;
  ledAutoState = state;

  if (legChanged) {
    // 対象駅の情報 (駅名・ナンバリング・乗り換え) に差し替える
    const int sid = stops[leg]["stationId"] | 0;
    for (JsonObject s : lineDoc["data"]["lineStations"].as<JsonArray>()) {
      if ((s["id"] | 0) == sid) {
        ledName = (const char *)(s["name"] | "");
        ledKana = (const char *)(s["nameKatakana"] | "");
        ledRoman = stripMacrons(s["nameRoman"] | "");
        ledNumber =
            (const char *)(s["stationNumbers"][0]["stationNumber"] | "");
        buildTransferStrings(s["lines"].as<JsonArray>());
        break;
      }
    }
  }
  ledUpperPrefix = (state == 2) ? "ただいま" : (state == 1) ? "まもなく" : "次は";
  ledUpperStart(ledUpper.phase);  // 漢字/カナのフェーズは維持して描き直す
  if (legChanged) ledLowerStart(0);
}

static void closeLedDisplay() {
  ledAutoActive = false;
  for (LedLine *L : {&ledUpper, &ledLower}) {
    L->panel.deleteSprite();
    L->text.deleteSprite();
    L->strip.deleteSprite();
  }
  M5.Display.setRotation(0);  // 縦向きへ戻す
  if (ledReturnScreen == SCREEN_LINE) {
    drawLineScreen();
  } else {
    drawDetailScreen();
  }
}

// スクロール中の段を進める。描画に時間がかかっても実時間に追いつくよう、
// 経過時間ぶんのドット数をまとめて進める。流し終えたら true を返す
static bool ledScrollAdvance(LedLine &L, uint32_t now) {
  const int32_t steps = (int32_t)((now - L.lastStep) / LED_STEP_MS);
  if (steps <= 0) return false;
  L.lastStep += steps * LED_STEP_MS;
  L.scrollDot += steps;
  if (L.scrollDot > L.text.width()) return true;
  ledPushScrollFrame(L);
  return false;
}

// loop() から毎回呼ばれる。上下段それぞれの時間経過とスクロールを進める
static void ledLoop() {
  const uint32_t now = millis();

  // 自動運転: 推定到着時刻に従って対象駅と「まもなく」表示を進める
  if (ledAutoActive) ledAutoUpdate();

  // 上段: 静止表示のまま、インターバルで漢字→カタカナ→英語を切り替える
  if (now - ledUpper.phaseStart >= LED_STATIC_MS) {
    ledUpperStart((ledUpper.phase + 1) % LED_UPPER_PHASES);
  }

  // 下段: 常時スクロール。流し終えたら次の案内文へ
  if (ledScrollAdvance(ledLower, now)) {
    ledLowerStart((ledLower.phase + 1) % LED_LOWER_PHASES);
  }
}

// 検索画面全体を再描画する (詳細画面から戻ったとき用)
static void drawSearchScreen() {
  M5.Display.fillScreen(TFT_BLACK);
  drawStations(groupedDoc.as<JsonArray>());
  drawInputField();
  drawKeyboard();
  showStatus(lastStatus);
}

// かな1文字は必ず3バイトUTF-8なので、末尾3バイトを1文字として扱う
static String lastKana() {
  size_t len = inputBuffer.length();
  if (len < 3) return "";
  return inputBuffer.substring(len - 3);
}

static void replaceLastKana(const char *replacement, size_t n) {
  inputBuffer = inputBuffer.substring(0, inputBuffer.length() - 3);
  char buf[4] = {0};
  memcpy(buf, replacement, n);
  inputBuffer += buf;
}

// 末尾の文字を 濁点→半濁点→小書き の順で循環させる
static void modifyLastKana() {
  String last = lastKana();
  if (last.isEmpty()) return;
  for (const char *chain : kModifyCycles) {
    size_t len = strlen(chain);
    for (size_t i = 0; i < len; i += 3) {
      if (strncmp(chain + i, last.c_str(), 3) == 0) {
        size_t next = (i + 3 < len) ? i + 3 : 0;
        replaceLastKana(chain + next, 3);
        drawInputField();
        return;
      }
    }
  }
}

static void handleKey(const FlickKey &key, const char *kana) {
  switch (key.action) {
    case KEY_KANA:
      if (kana != nullptr) {
        inputBuffer += kana;
        drawInputField();
      }
      break;
    case KEY_MODIFY:
      modifyLastKana();
      break;
    case KEY_DEL:
      if (inputBuffer.length() >= 3) {
        inputBuffer = inputBuffer.substring(0, inputBuffer.length() - 3);
        drawInputField();
      }
      break;
    case KEY_CLEAR:
      inputBuffer = "";
      drawInputField();
      break;
    case KEY_SEARCH:
      if (inputBuffer.length() > 0) {
        searchStations(inputBuffer);
      }
      break;
    default:
      break;
  }
}

static void handleTouch() {
  auto t = M5.Touch.getDetail();
  bool clicked = t.wasClicked();
  bool flicked = t.wasFlicked() || t.wasDragged();

  if (currentScreen == SCREEN_LED) {
    // どこをタップしても元の画面へ戻る
    if (clicked) closeLedDisplay();
    return;
  }

  if (currentScreen == SCREEN_DIRECTION) {
    if (!clicked) return;
    // 戻るボタン (左上) で停車駅一覧へ
    if (t.x < 170 && t.y < 70) {
      drawLineScreen();
      return;
    }
    if (t.x >= DIR_BTN_X && t.x < DIR_BTN_X + DIR_BTN_W) {
      if (t.y >= DIR_BTN1_Y && t.y < DIR_BTN1_Y + DIR_BTN_H) {
        openLedDisplay(curLineName.c_str(), curLineRoman.c_str(), 0);
      } else if (t.y >= DIR_BTN2_Y && t.y < DIR_BTN2_Y + DIR_BTN_H) {
        openLedDisplay(curLineName.c_str(), curLineRoman.c_str(), 1);
      }
    }
    return;
  }

  if (currentScreen == SCREEN_LINE) {
    // リスト部分のドラッグでスクロール (行単位に変換して再描画)
    if (t.isPressed() && t.base_y >= LINE_LIST_Y) {
      if (t.wasPressed()) lineScrollAccum = 0;
      lineScrollAccum -= t.deltaY();
      int rows = lineScrollAccum / LINE_ROW_H;
      if (rows != 0) {
        lineScrollAccum -= rows * LINE_ROW_H;
        scrollLineList(rows);
      }
      return;
    }
    if (clicked) {
      // 戻るボタン (左上) で駅詳細へ (キャッシュ済みなので再取得なし)
      if (t.x < 170 && t.y < 70) {
        drawDetailScreen();
        return;
      }
      // Play ボタン (右下) で進行方向を選んでから LED表示画面へ
      if (t.x >= PLAY_BTN_X && t.y >= PLAY_BTN_Y) {
        openDirectionSelect();
      }
    }
    return;
  }

  if (currentScreen == SCREEN_DETAIL) {
    if (!clicked) return;
    // 戻るボタン (左上) で検索画面へ
    if (t.x < 170 && t.y < 70) {
      currentScreen = SCREEN_SEARCH;
      drawSearchScreen();
      return;
    }
    // Play ボタン (右下) で E531系風LED表示画面へ (路線は未選択)
    if (t.x >= PLAY_BTN_X && t.y >= PLAY_BTN_Y) {
      openLedDisplay("", "", -1);
      return;
    }
    // 路線行のタップで停車駅一覧へ
    for (int i = 0; i < lineTapRegionCount; i++) {
      const LineTapRegion &r = lineTapRegions[i];
      if (t.x >= r.x0 && t.x < r.x1 && t.y >= r.y0 && t.y < r.y1) {
        openLineStations(r.lineId);
        return;
      }
    }
    return;
  }

  // ---- 検索画面 ----
  // フリック判定はタッチ開始位置 (base) を基準にする
  int32_t sx = t.base_x, sy = t.base_y;

  // 検索結果エリアのドラッグでスクロール
  if (t.isPressed() && sy >= RESULTS_Y && sy < INPUT_Y) {
    if (t.wasPressed()) resultScrollAccum = 0;
    resultScrollAccum -= t.deltaY();
    int steps = resultScrollAccum / 90;  // 指の移動 90px ごとに1エントリ
    if (steps != 0) {
      resultScrollAccum -= steps * 90;
      scrollResults(steps);
    }
    return;
  }

  if (!clicked && !flicked) return;

  // 検索結果エントリのタップで詳細画面へ
  if (clicked && sy >= RESULTS_Y && sy < INPUT_Y) {
    for (int i = 0; i < tapRegionCount; i++) {
      if (sy >= tapRegions[i].y0 && sy < tapRegions[i].y1) {
        openStationDetail(tapRegions[i].index);
        return;
      }
    }
    return;
  }
  if (sy < KB_Y) return;
  if (!kbEnabled) return;  // 通信中はキー入力を受け付けない

  int col = sx * KB_COLS / M5.Display.width();
  int row = (sy - KB_Y) / keyH();
  if (col < 0 || col >= KB_COLS || row < 0 || row >= KB_ROWS) return;
  const FlickKey &key = kFlickmap[row][col];
  if (key.center == nullptr) return;

  // タップは中央、フリックは方向の文字を選ぶ
  const char *kana = key.center;
  if (flicked && key.action == KEY_KANA) {
    int32_t dx = t.distanceX(), dy = t.distanceY();
    const char *sel = nullptr;
    if (abs(dx) > abs(dy)) {
      sel = (dx < 0) ? key.left : key.right;
    } else {
      sel = (dy < 0) ? key.up : key.down;
    }
    if (sel != nullptr) kana = sel;
  }

  flashKey(row, col);
  handleKey(key, kana);
  delay(60);
  unflashKey(row, col);
}

void setup() {
  auto cfg = M5.config();
  M5.begin(cfg);
  Serial.begin(115200);
  M5.Display.setRotation(0);  // 縦向き (上下逆なら 2 に変更)
  M5.Display.fillScreen(TFT_BLACK);

  drawInputField();
  drawKeyboard();
  connectWiFi();
  setKeyboardEnabled(true);
}

void loop() {
  M5.update();
  handleTouch();
  if (currentScreen == SCREEN_LED) ledLoop();
}
