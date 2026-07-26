// 検索画面: フリックキーボード・駅名検索・結果リスト
#include "app.h"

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

// ---- 画面レイアウト ----
static constexpr int32_t RESULTS_Y = STATUS_H;
static constexpr int32_t KB_ROWS = 4;
static constexpr int32_t KB_COLS = 4;
static constexpr int32_t KB_H = 560;  // フリックキーボード領域
static constexpr int32_t INPUT_H = 64;
// 画面高 1280 から下を積み上げて決める
static constexpr int32_t KB_Y = SCREEN_H - KB_H;
static constexpr int32_t INPUT_Y = KB_Y - INPUT_H;
static constexpr int32_t RESULTS_H = INPUT_Y - RESULTS_Y;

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

static String inputBuffer;
static String lastKeyword;

// 通信中はキーボードを無効化して暗く表示する
static bool kbEnabled = true;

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

void drawInputField() {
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

void drawKeyboard() {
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
void setKeyboardEnabled(bool enabled) {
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
    // 縦画面は幅が狭いので住所は載せない (詳細画面で表示)
    const String nameLine = String(st["name"] | "") + " (" +
                            (st["nameKatakana"] | "") + " / " +
                            stripMacrons(st["nameRoman"] | "") + ")";
    d.setFont(FONT_L);
    // 長い駅名は折り返して2行になるぶん高さを見込む
    const int nameLines =
        d.textWidth(nameLine.c_str()) > d.width() - 16 ? 2 : 1;
    if (y + 104 + (nameLines - 1) * 38 > yMax) {
      resultsAtEnd = false;
      break;
    }
    const int32_t entryTop = y;

    d.setTextColor(TFT_WHITE, TFT_BLACK);
    d.setCursor(8, y);
    d.print(nameLine);
    // 折り返し後の実際のカーソル位置を基準にして、バッジと重ならないようにする
    y = d.getCursorY() + 38;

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

// 検索画面全体を再描画する (詳細画面から戻ったとき用)
void drawSearchScreen() {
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

void searchHandleTouch(m5::touch_detail_t t) {
  bool clicked = t.wasClicked();
  bool flicked = t.wasFlicked() || t.wasDragged();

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
