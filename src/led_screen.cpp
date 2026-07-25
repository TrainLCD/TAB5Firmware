// ---- E531系風 車内LED電光掲示板画面 (2段表示) ----
// 横向き (1280x720) に切り替え、車内案内表示器の2段LEDを模す。
// 上段: 「次は」(緑) + 駅名 (橙)。インターバルで漢字⇔カタカナ⇔英語が替わる。
// 上段はスクロールせず、収まらないときは横方向に圧縮して表示する。
// 下段: 行き先・乗り換えの案内文 (日/英) を常時スクロールで循環する。
// 駅名だけ橙、それ以外の文言は緑。
// 文字を等倍 (1px=1ドット) でオフスクリーンに描き、1ドットを LED_DOT px の
// 丸に拡大してパネルに描画する
#include "app.h"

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
  // 実物は上段がやや小さいので上段だけ小さめにする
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
    // 日本語の案内。路線と行き先が分かれば「〜線 ○○ 行きです。」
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

// lineName/lineRoman: 路線名が分かっている画面から開くときに渡す (不明なら "")。
// destEnd: 進行方向。0 = 停車駅リスト先頭方面、1 = 末尾方面、-1 = 自動
void openLedDisplay(const char *lineName, const char *lineRoman,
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
void ledLoop() {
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

void ledHandleTouch(m5::touch_detail_t t) {
  // どこをタップしても元の画面へ戻る
  if (t.wasClicked()) closeLedDisplay();
}
