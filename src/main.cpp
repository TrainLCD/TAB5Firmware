// エントリポイント: 初期化と、画面ごとのタッチ処理への振り分け
#include "app.h"

// LED画面の描画はGFX+JSONの呼び出しが深くなるため、既定の8KBでは足りない
SET_LOOP_TASK_STACK_SIZE(16 * 1024);

static void handleTouch() {
  auto t = M5.Touch.getDetail();
  switch (currentScreen) {
    case SCREEN_LED:
      ledHandleTouch(t);
      break;
    case SCREEN_DIRECTION:
      directionHandleTouch(t);
      break;
    case SCREEN_LINE:
      lineHandleTouch(t);
      break;
    case SCREEN_DETAIL:
      detailHandleTouch(t);
      break;
    default:
      searchHandleTouch(t);
      break;
  }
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
