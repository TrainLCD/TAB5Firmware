// アプリ全体で共有する型・定数・グローバル状態・各画面のAPI宣言
#pragma once

#include <Arduino.h>
#include <M5Unified.h>
#include <ArduinoJson.h>

#include "app_config.h"

// 全体のフォント。L=主要テキスト (32px)、S=バッジや補足 (24px)
static constexpr const lgfx::IFont *FONT_L = &fonts::lgfxJapanGothicP_32;
static constexpr const lgfx::IFont *FONT_S = &fonts::lgfxJapanGothicP_24;

// ---- 画面レイアウト (720x1280 縦向き) ----
static constexpr int32_t SCREEN_W = 720;
static constexpr int32_t SCREEN_H = 1280;
static constexpr int32_t STATUS_H = 44;  // 上部ステータスバー

// 詳細/停車駅一覧の右下に置く Play ボタン (LED表示画面を開く)
static constexpr int32_t PLAY_BTN_W = 180;
static constexpr int32_t PLAY_BTN_H = 56;
static constexpr int32_t PLAY_BTN_X = SCREEN_W - PLAY_BTN_W - 16;
static constexpr int32_t PLAY_BTN_Y = SCREEN_H - PLAY_BTN_H - 12;

enum Screen : uint8_t {
  SCREEN_SEARCH,
  SCREEN_DETAIL,
  SCREEN_LINE,
  SCREEN_DIRECTION,  // LED画面へ入る前の進行方向選択
  SCREEN_LED,
};
extern Screen currentScreen;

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
extern SpiRamAllocator psramAlloc;

// ---- 画面間で共有する状態 ----
extern String lastStatus;  // ステータスバーの現在表示 (再描画用)

// グループ化した検索結果 (詳細画面や再描画から参照するため保持する)
extern JsonDocument groupedDoc;

// 詳細表示中の駅の index と、グループ応答のキャッシュ
// (停車駅画面から戻るときに再取得しないため保持する)
extern JsonDocument detailDoc;
extern bool detailFetched;
extern int currentDetailIndex;

// 停車駅応答のキャッシュと表示中の路線情報
extern JsonDocument lineDoc;
extern String curLineName;
extern String curLineRoman;  // 路線の英語名 (検索結果由来のときは空)
extern String curLineColor;
extern int curLineId;  // 表示中の路線ID (LED画面の自動運転で使う)

// ---- 共通ユーティリティ / 通信 (app_common.cpp) ----
void showStatus(const String &msg);
String stripMacrons(const char *s);
uint32_t parseLineColor(const char *hex);
uint32_t textColorFor(uint32_t bg);
void connectWiFi();
bool postGraphQL(JsonDocument &reqDoc, JsonDocument &resDoc);

// ---- 検索画面 (search_screen.cpp) ----
void drawInputField();
void drawKeyboard();
void setKeyboardEnabled(bool enabled);
void drawSearchScreen();
void searchHandleTouch(m5::touch_detail_t t);

// ---- 駅詳細画面 (detail_screen.cpp) ----
void drawBackButton();
void drawPlayButton();
void drawDetailScreen();
void openStationDetail(int index);
void detailHandleTouch(m5::touch_detail_t t);

// ---- 停車駅一覧 / 進行方向選択画面 (line_screen.cpp) ----
void openLineStations(int lineId);
void drawLineScreen();
void lineHandleTouch(m5::touch_detail_t t);
void directionHandleTouch(m5::touch_detail_t t);

// ---- E531系風LED電光掲示板画面 (led_screen.cpp) ----
void openLedDisplay(const char *lineName, const char *lineRoman, int destEnd);
void ledLoop();
void ledHandleTouch(m5::touch_detail_t t);
