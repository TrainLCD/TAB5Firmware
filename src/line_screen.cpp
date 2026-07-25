// 停車駅一覧画面と、LED画面へ入る前の進行方向選択画面
#include "app.h"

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

// スクロール状態
static int lineScrollRow = 0;        // 先頭に表示する駅の index
static int32_t lineScrollAccum = 0;  // ドラッグ量の累積 (行単位に変換)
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
void drawLineScreen() {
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

void openLineStations(int lineId) {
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

void lineHandleTouch(m5::touch_detail_t t) {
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
  if (t.wasClicked()) {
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
}

void directionHandleTouch(m5::touch_detail_t t) {
  if (!t.wasClicked()) return;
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
}
