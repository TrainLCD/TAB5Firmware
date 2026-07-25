// 駅詳細画面: 駅情報と路線一覧の表示
#include "app.h"

// 駅詳細用: グループ内の全駅レコード (路線ごと) を取得する
static const char kGroupQuery[] =
    "query GroupStations($gid: Int!) {"
    "  stationGroupStations(groupId: $gid, transportType: RailAndBus) {"
    "    stationNumbers { lineSymbol lineSymbolColor stationNumber }"
    "    line { id nameShort nameRoman color transportType }"
    "  }"
    "}";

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

void drawPlayButton() {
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

void drawBackButton() {
  auto &d = M5.Display;
  d.fillRoundRect(8, 8, 150, 48, 8, d.color888(100, 70, 40));
  d.setFont(FONT_L);
  d.setTextSize(1);
  d.setTextColor(TFT_WHITE);
  d.setCursor(30, 16);
  d.print("← 戻る");
}

void drawDetailScreen() {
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

void openStationDetail(int index) {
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

void detailHandleTouch(m5::touch_detail_t t) {
  if (!t.wasClicked()) return;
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
}
