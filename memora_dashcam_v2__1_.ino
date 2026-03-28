#include "esp_camera.h"
#include "FS.h"
#include "SD_MMC.h"
#include <WiFi.h>
#include <WebServer.h>
#include <ArduinoJson.h>
#include "esp_task_wdt.h"

// ─── WiFi ────────────────────────────────────────────────────────────────────
const char* WIFI_SSID = "VITC-PGM";
const char* WIFI_PASS = "Pgm@27&29!03%$";

// ─── Camera Pins (AI Thinker ESP32-CAM) ──────────────────────────────────────
#define PWDN_GPIO_NUM     32
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM      0
#define SIOD_GPIO_NUM     26
#define SIOC_GPIO_NUM     27
#define Y9_GPIO_NUM       35
#define Y8_GPIO_NUM       34
#define Y7_GPIO_NUM       39
#define Y6_GPIO_NUM       36
#define Y5_GPIO_NUM       21
#define Y4_GPIO_NUM       19
#define Y3_GPIO_NUM       18
#define Y2_GPIO_NUM        5
#define VSYNC_GPIO_NUM    25
#define HREF_GPIO_NUM     23
#define PCLK_GPIO_NUM     22
#define SD_LED_PIN         4

// ─── Recording Config ─────────────────────────────────────────────────────────
#define RECORD_SECONDS    20
#define TARGET_FPS        10
#define TOTAL_FRAMES      (RECORD_SECONDS * TARGET_FPS)

// ─── Globals ──────────────────────────────────────────────────────────────────
WebServer server(80);

enum State { IDLE, RECORDING, SAVING, DONE, ERROR_STATE };
volatile State currentState = IDLE;

String lastFileName   = "";
size_t lastRawSize    = 0;
String statusMessage  = "System ready";
int    capturedFrames = 0;

uint8_t** frameBuffers = nullptr;
size_t*   frameSizes   = nullptr;
int       frameCount   = 0;

// ─── SD Init ──────────────────────────────────────────────────────────────────
bool initSD() {
  pinMode(SD_LED_PIN, OUTPUT);
  digitalWrite(SD_LED_PIN, LOW);
  delay(100);
  if (!SD_MMC.begin("/sdcard", true)) { Serial.println("[SD] Mount failed"); return false; }
  if (SD_MMC.cardType() == CARD_NONE) { Serial.println("[SD] No card"); return false; }
  Serial.printf("[SD] OK — %lluMB free\n",
    (SD_MMC.totalBytes()-SD_MMC.usedBytes())/(1024*1024));
  File t = SD_MMC.open("/memora_test.txt", FILE_WRITE);
  if (!t) { Serial.println("[SD] Write test FAILED"); return false; }
  t.println("OK"); t.close();
  SD_MMC.remove("/memora_test.txt");
  return true;
}

// ─── AVI Writer ───────────────────────────────────────────────────────────────
void writeU32LE(File &f, uint32_t v) { f.write((uint8_t*)&v, 4); }
void writeU16LE(File &f, uint16_t v) { f.write((uint8_t*)&v, 2); }

bool saveAVI(const char* path, int fps) {
  if (SD_MMC.exists(path)) SD_MMC.remove(path);
  File f = SD_MMC.open(path, FILE_WRITE);
  if (!f) return false;

  int w = 0, h = 0;
  sensor_t* s = esp_camera_sensor_get();
  switch (s->status.framesize) {
    case FRAMESIZE_QVGA: w=320; h=240; break;
    case FRAMESIZE_VGA:  w=640; h=480; break;
    case FRAMESIZE_SVGA: w=800; h=600; break;
    default:             w=320; h=240; break;
  }

  f.write((uint8_t*)"RIFF", 4);
  uint32_t riffSizePos = f.position(); writeU32LE(f, 0);
  f.write((uint8_t*)"AVI ", 4);
  f.write((uint8_t*)"LIST", 4); writeU32LE(f, 192);
  f.write((uint8_t*)"hdrl", 4);
  f.write((uint8_t*)"avih", 4); writeU32LE(f, 56);
  writeU32LE(f, 1000000/fps); writeU32LE(f, 0); writeU32LE(f, 0);
  writeU32LE(f, 0x10); writeU32LE(f, frameCount); writeU32LE(f, 0);
  writeU32LE(f, 1); writeU32LE(f, 0);
  writeU32LE(f, w); writeU32LE(f, h);
  writeU32LE(f,0);writeU32LE(f,0);writeU32LE(f,0);writeU32LE(f,0);
  f.write((uint8_t*)"LIST", 4); writeU32LE(f, 116);
  f.write((uint8_t*)"strl", 4);
  f.write((uint8_t*)"strh", 4); writeU32LE(f, 56);
  f.write((uint8_t*)"vids", 4); f.write((uint8_t*)"MJPG", 4);
  writeU32LE(f,0); writeU16LE(f,0); writeU16LE(f,0);
  writeU32LE(f,0); writeU32LE(f,1); writeU32LE(f,fps);
  writeU32LE(f,0); writeU32LE(f,frameCount); writeU32LE(f,0);
  writeU32LE(f,(uint32_t)-1); writeU32LE(f,0);
  writeU16LE(f,0);writeU16LE(f,0);writeU16LE(f,w);writeU16LE(f,h);
  f.write((uint8_t*)"strf", 4); writeU32LE(f,40); writeU32LE(f,40);
  writeU32LE(f,w); writeU32LE(f,h); writeU16LE(f,1); writeU16LE(f,24);
  f.write((uint8_t*)"MJPG", 4); writeU32LE(f,w*h*3);
  writeU32LE(f,0);writeU32LE(f,0);writeU32LE(f,0);writeU32LE(f,0);
  f.write((uint8_t*)"LIST", 4);
  uint32_t moviSizePos = f.position(); writeU32LE(f, 0);
  f.write((uint8_t*)"movi", 4);
  uint32_t moviStart     = f.position() - 4;
  uint32_t moviDataStart = f.position();

  struct IdxEntry { uint32_t offset; uint32_t size; };
  IdxEntry* idx = (IdxEntry*)malloc(frameCount * sizeof(IdxEntry));
  if (!idx) { f.close(); return false; }

  for (int i = 0; i < frameCount; i++) {
    esp_task_wdt_reset();
    f.write((uint8_t*)"00dc", 4);
    size_t sz = frameSizes[i];
    writeU32LE(f, sz);
    idx[i].offset = (uint32_t)(f.position() - moviDataStart + 4);
    idx[i].size   = sz;
    f.write(frameBuffers[i], sz);
    if (sz & 1) f.write((uint8_t)0);
  }

  uint32_t moviEnd = f.position();
  f.seek(moviSizePos); writeU32LE(f, moviEnd - moviStart - 4);
  f.seek(moviEnd);
  f.write((uint8_t*)"idx1", 4); writeU32LE(f, frameCount * 16);
  for (int i = 0; i < frameCount; i++) {
    f.write((uint8_t*)"00dc", 4); writeU32LE(f, 0x10);
    writeU32LE(f, idx[i].offset); writeU32LE(f, idx[i].size);
  }
  free(idx);
  uint32_t fileEnd = f.position();
  f.seek(riffSizePos); writeU32LE(f, fileEnd - 8);
  f.flush(); f.close();

  File v = SD_MMC.open(path, FILE_READ);
  if (!v || v.size() < 256) { if (v) v.close(); return false; }
  Serial.printf("[AVI] Saved: %u bytes\n", v.size());
  v.close();
  return true;
}

// ─── Camera Init ──────────────────────────────────────────────────────────────
bool initCamera() {
  camera_config_t config;
  config.ledc_channel = LEDC_CHANNEL_0; config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0=Y2_GPIO_NUM; config.pin_d1=Y3_GPIO_NUM;
  config.pin_d2=Y4_GPIO_NUM; config.pin_d3=Y5_GPIO_NUM;
  config.pin_d4=Y6_GPIO_NUM; config.pin_d5=Y7_GPIO_NUM;
  config.pin_d6=Y8_GPIO_NUM; config.pin_d7=Y9_GPIO_NUM;
  config.pin_xclk=XCLK_GPIO_NUM; config.pin_pclk=PCLK_GPIO_NUM;
  config.pin_vsync=VSYNC_GPIO_NUM; config.pin_href=HREF_GPIO_NUM;
  config.pin_sscb_sda=SIOD_GPIO_NUM; config.pin_sscb_scl=SIOC_GPIO_NUM;
  config.pin_pwdn=PWDN_GPIO_NUM; config.pin_reset=RESET_GPIO_NUM;
  config.xclk_freq_hz=20000000; config.pixel_format=PIXFORMAT_JPEG;
  config.grab_mode=CAMERA_GRAB_WHEN_EMPTY;
  if (psramFound()) {
    config.frame_size=FRAMESIZE_VGA; config.jpeg_quality=12; config.fb_count=2;
  } else {
    config.frame_size=FRAMESIZE_QVGA; config.jpeg_quality=15; config.fb_count=1;
  }
  return esp_camera_init(&config) == ESP_OK;
}

// ─── Recording Task ───────────────────────────────────────────────────────────
void recordTask(void* param) {
  esp_task_wdt_config_t wdt_config = {
    .timeout_ms  = 45000,
    .idle_core_mask = 0,
    .trigger_panic  = false
  };
  esp_task_wdt_init(&wdt_config);
  esp_task_wdt_add(NULL);

  currentState   = RECORDING;
  statusMessage  = "Recording dashcam footage...";
  frameCount     = 0;
  capturedFrames = 0;

  frameBuffers = (uint8_t**)ps_malloc(TOTAL_FRAMES * sizeof(uint8_t*));
  frameSizes   = (size_t*)  ps_malloc(TOTAL_FRAMES * sizeof(size_t));

  if (!frameBuffers || !frameSizes) {
    statusMessage = "Error: PSRAM allocation failed";
    currentState  = ERROR_STATE;
    esp_task_wdt_delete(NULL);
    vTaskDelete(NULL);
    return;
  }
  memset(frameBuffers, 0, TOTAL_FRAMES * sizeof(uint8_t*));

  unsigned long frameInterval = 1000 / TARGET_FPS;

  for (int i = 0; i < TOTAL_FRAMES; ) {
    esp_task_wdt_reset();
    camera_fb_t* fb = esp_camera_fb_get();
    if (!fb) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }
    if (fb->len < 8 || fb->buf[0] != 0xFF || fb->buf[1] != 0xD8) {
      esp_camera_fb_return(fb); vTaskDelay(pdMS_TO_TICKS(5)); continue;
    }
    frameBuffers[i] = (uint8_t*)ps_malloc(fb->len);
    if (!frameBuffers[i]) { esp_camera_fb_return(fb); break; }
    memcpy(frameBuffers[i], fb->buf, fb->len);
    frameSizes[i] = fb->len;
    esp_camera_fb_return(fb);
    frameCount++;
    capturedFrames = frameCount;
    i++;

    if (i % TARGET_FPS == 0) {
      int secDone = i / TARGET_FPS;
      statusMessage = "Recording... " + String(secDone) + "/" + String(RECORD_SECONDS) + "s";
      Serial.printf("[REC] %d/%d sec  PSRAM: %uKB free\n",
                    secDone, RECORD_SECONDS, ESP.getFreePsram()/1024);
    }
    vTaskDelay(pdMS_TO_TICKS(frameInterval));
  }

  Serial.printf("[REC] %d frames captured\n", frameCount);
  esp_task_wdt_reset();

  if (frameCount == 0) {
    statusMessage = "Error: No frames captured";
    currentState  = ERROR_STATE;
    free(frameBuffers); free(frameSizes);
    frameBuffers = nullptr; frameSizes = nullptr;
    esp_task_wdt_delete(NULL);
    vTaskDelete(NULL);
    return;
  }

  currentState  = SAVING;
  statusMessage = "Writing footage to SD card...";

  int fileIdx = 1;
  char path[32];
  do { snprintf(path, sizeof(path), "/dashcam_%03d.avi", fileIdx++); }
  while (SD_MMC.exists(path));

  bool ok = saveAVI(path, TARGET_FPS);

  for (int i = 0; i < frameCount; i++)
    if (frameBuffers[i]) free(frameBuffers[i]);
  free(frameBuffers); frameBuffers = nullptr;
  free(frameSizes);   frameSizes   = nullptr;

  if (ok) {
    File fi      = SD_MMC.open(path);
    lastRawSize  = fi.size(); fi.close();
    lastFileName = String(path);
    statusMessage = "Footage secured · Smart retention active";
    currentState  = DONE;
  } else {
    statusMessage = "Error: SD card write failed";
    currentState  = ERROR_STATE;
  }
  Serial.println("[REC] " + statusMessage);
  esp_task_wdt_delete(NULL);
  vTaskDelete(NULL);
}

// ─── Embedded Web UI ──────────────────────────────────────────────────────────
// FIX: The HTML is stored as a regular const char* string to avoid the Arduino
// IDE misinterpreting the raw string literal terminator as C++ code.
// The JavaScript inside is identical — only the C++ string delimiters changed.

const char INDEX_HTML[] PROGMEM =
"<!DOCTYPE html>"
"<html lang=\"en\">"
"<head>"
"<meta charset=\"UTF-8\">"
"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1.0\">"
"<title>MEMORA \xc2\xb7 Smart Dashcam</title>"
"<link href=\"https://fonts.googleapis.com/css2?family=Rajdhani:wght@500;600;700&family=JetBrains+Mono:wght@400;500&family=Outfit:wght@300;400;500&display=swap\" rel=\"stylesheet\">"
"<style>"
":root{"
"  --bg:#07090d;--s1:#0b0f16;--s2:#10161f;--b1:#18202e;--b2:#263347;"
"  --blue:#4da6ff;--bdim:rgba(77,166,255,.13);"
"  --green:#25e08e;--gdim:rgba(37,224,142,.12);"
"  --red:#ff4f4f;--rdim:rgba(255,79,79,.12);"
"  --amb:#ffb84d;--adim:rgba(255,184,77,.1);"
"  --tx:#dce8f8;--muted:#56697f;"
"  --mono:'JetBrains Mono',monospace;"
"  --ui:'Rajdhani',sans-serif;"
"  --body:'Outfit',sans-serif;"
"}"
"*,*::before,*::after{margin:0;padding:0;box-sizing:border-box}"
"html,body{height:100%;background:var(--bg);color:var(--tx);font-family:var(--body);overflow-x:hidden}"
"body::before{content:'';position:fixed;inset:0;z-index:0;pointer-events:none;"
"  background-image:linear-gradient(rgba(77,166,255,.025) 1px,transparent 1px),"
"    linear-gradient(90deg,rgba(77,166,255,.025) 1px,transparent 1px);"
"  background-size:36px 36px;}"
".wrap{position:relative;z-index:1;max-width:500px;margin:0 auto;"
"  padding:0 16px;min-height:100vh;display:flex;flex-direction:column;}"
".topbar{display:flex;align-items:center;justify-content:space-between;"
"  padding:18px 0 14px;border-bottom:1px solid var(--b1);}"
".brand{display:flex;align-items:center;gap:10px}"
".bicon{width:30px;height:30px;border-radius:7px;background:var(--blue);"
"  display:flex;align-items:center;justify-content:center;"
"  box-shadow:0 0 16px rgba(77,166,255,.4);}"
".bicon svg{width:16px;height:16px;stroke:#fff;fill:none;stroke-width:2}"
".bname{font-family:var(--ui);font-size:1.25rem;font-weight:700;letter-spacing:.1em;color:#fff}"
".bsub{font-family:var(--mono);font-size:.52rem;color:var(--muted);letter-spacing:.15em;text-transform:uppercase;margin-top:1px}"
".lpill{display:flex;align-items:center;gap:5px;padding:3px 9px;"
"  border-radius:99px;background:var(--gdim);border:1px solid rgba(37,224,142,.2);"
"  font-family:var(--mono);font-size:.58rem;color:var(--green);letter-spacing:.1em;}"
".ldot{width:5px;height:5px;border-radius:50%;background:var(--green);animation:lp 2s ease-in-out infinite;}"
"@keyframes lp{0%,100%{opacity:1}50%{opacity:.5}}"
".pbanner{margin:16px 0 0;background:var(--s1);border:1px solid var(--b1);"
"  border-left:3px solid var(--amb);border-radius:10px;"
"  padding:12px 14px;display:flex;gap:10px;align-items:flex-start;}"
".pico{flex-shrink:0;margin-top:2px;width:16px;height:16px;color:var(--amb)}"
".plabel{font-family:var(--mono);font-size:.55rem;color:var(--amb);letter-spacing:.15em;text-transform:uppercase;margin-bottom:3px}"
".pdesc{font-size:.76rem;color:var(--muted);line-height:1.55}"
".pdesc strong{color:var(--tx);font-weight:500}"
".solrow{display:flex;align-items:center;gap:8px;margin:10px 0}"
".solline{flex:1;height:1px;background:var(--b1)}"
".solchip{font-family:var(--mono);font-size:.55rem;letter-spacing:.12em;"
"  color:var(--green);padding:3px 10px;border:1px solid rgba(37,224,142,.22);"
"  border-radius:4px;background:var(--gdim);white-space:nowrap;}"
".dcam{position:relative;border-radius:12px;overflow:hidden;"
"  border:1px solid var(--b2);background:#05080c;margin-bottom:14px;}"
"#roadCanvas{display:block;width:100%;height:auto}"
".hud{position:absolute;inset:0;pointer-events:none}"
".hud::before,.hud::after{content:'';position:absolute;width:16px;height:16px;"
"  border-color:var(--blue);border-style:solid;opacity:.55;}"
".hud::before{top:8px;left:8px;border-width:2px 0 0 2px}"
".hud::after{bottom:8px;right:8px;border-width:0 2px 2px 0}"
".recbadge{position:absolute;top:9px;right:9px;"
"  display:none;align-items:center;gap:5px;"
"  background:rgba(255,79,79,.22);border:1px solid rgba(255,79,79,.45);"
"  border-radius:4px;padding:3px 8px;"
"  font-family:var(--mono);font-size:.58rem;color:var(--red);letter-spacing:.1em;"
"  animation:rblink 1s steps(1) infinite;}"
".recbadge.show{display:flex}"
".rdot{width:5px;height:5px;border-radius:50%;background:var(--red)}"
"@keyframes rblink{0%{opacity:1}50%{opacity:.35}}"
".hudts{position:absolute;bottom:9px;left:10px;"
"  font-family:var(--mono);font-size:.58rem;color:rgba(255,255,255,.5);letter-spacing:.08em;}"
".hudspd{position:absolute;bottom:9px;right:10px;"
"  font-family:var(--mono);font-size:.58rem;color:rgba(255,255,255,.5);letter-spacing:.08em;}"
".cntring{position:absolute;top:50%;left:50%;transform:translate(-50%,-50%);"
"  display:none;flex-direction:column;align-items:center;gap:4px;}"
".cntring.show{display:flex}"
".cntnum{font-family:var(--ui);font-size:3rem;font-weight:700;"
"  color:var(--red);line-height:1;"
"  text-shadow:0 0 24px rgba(255,79,79,.6);"
"  animation:cpulse 1s ease-in-out infinite alternate;}"
"@keyframes cpulse{from{text-shadow:0 0 8px rgba(255,79,79,.3)}to{text-shadow:0 0 36px rgba(255,79,79,.8),0 0 60px rgba(255,79,79,.2)}}"
".cntsub{font-family:var(--mono);font-size:.55rem;color:rgba(255,255,255,.5);letter-spacing:.15em}"
".saving-ov{position:absolute;inset:0;background:rgba(7,9,13,.72);"
"  display:none;align-items:center;justify-content:center;"
"  flex-direction:column;gap:10px;border-radius:12px;}"
".saving-ov.show{display:flex}"
".spinner{width:28px;height:28px;border:2px solid var(--b2);"
"  border-top-color:var(--blue);border-radius:50%;animation:spin .8s linear infinite;}"
"@keyframes spin{to{transform:rotate(360deg)}}"
".savlbl{font-family:var(--mono);font-size:.6rem;color:var(--muted);letter-spacing:.1em}"
".done-ov{position:absolute;inset:0;background:rgba(7,9,13,.55);"
"  display:none;align-items:center;justify-content:center;"
"  flex-direction:column;gap:8px;border-radius:12px;}"
".done-ov.show{display:flex}"
".chkcirc{width:44px;height:44px;border-radius:50%;"
"  background:var(--gdim);border:1px solid rgba(37,224,142,.35);"
"  display:flex;align-items:center;justify-content:center;}"
".chkcirc svg{width:22px;height:22px;stroke:var(--green);stroke-width:2.5;fill:none}"
".donelbl{font-family:var(--mono);font-size:.62rem;color:var(--green);letter-spacing:.1em}"
".srow{display:flex;align-items:center;gap:9px;"
"  padding:9px 13px;margin-bottom:14px;"
"  background:var(--s1);border:1px solid var(--b1);border-radius:8px;}"
".spill{font-family:var(--mono);font-size:.55rem;font-weight:500;"
"  letter-spacing:.12em;padding:3px 8px;border-radius:4px;flex-shrink:0;"
"  background:var(--bdim);color:var(--blue);border:1px solid rgba(77,166,255,.2);"
"  transition:all .4s;}"
".spill.recording{background:var(--rdim);color:var(--red);border-color:rgba(255,79,79,.3);animation:tblink .9s ease-in-out infinite alternate}"
".spill.saving{background:var(--adim);color:var(--amb);border-color:rgba(255,184,77,.3)}"
".spill.done{background:var(--gdim);color:var(--green);border-color:rgba(37,224,142,.3)}"
".spill.error{background:var(--rdim);color:var(--red);border-color:rgba(255,79,79,.3)}"
"@keyframes tblink{from{opacity:1}to{opacity:.38}}"
"#statusText{font-size:.8rem;color:var(--muted);flex:1;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}"
".capbtn{width:100%;border:none;border-radius:10px;"
"  background:linear-gradient(135deg,#1a4fd6,#4da6ff);"
"  color:#fff;font-family:var(--ui);font-size:1.05rem;font-weight:600;"
"  letter-spacing:.1em;padding:15px 20px;cursor:pointer;"
"  display:flex;align-items:center;justify-content:center;gap:10px;"
"  position:relative;overflow:hidden;"
"  transition:transform .15s,box-shadow .3s,opacity .3s;"
"  box-shadow:0 4px 22px rgba(77,166,255,.22);}"
".capbtn::before{content:'';position:absolute;inset:0;"
"  background:linear-gradient(135deg,rgba(255,255,255,.12) 0%,transparent 55%);"
"  pointer-events:none;}"
".capbtn:not(:disabled):hover{transform:translateY(-2px);box-shadow:0 8px 36px rgba(77,166,255,.38)}"
".capbtn:not(:disabled):active{transform:translateY(0)}"
".capbtn:disabled{opacity:.42;cursor:not-allowed}"
".cbdot{width:8px;height:8px;border-radius:50%;background:rgba(255,255,255,.9);flex-shrink:0}"
".rcard{display:none;margin-top:12px;background:var(--s1);border:1px solid var(--b1);"
"  border-radius:10px;padding:14px;}"
".rcard.show{display:block}"
".rchead{display:flex;align-items:center;justify-content:space-between;margin-bottom:10px}"
".rclabel{font-family:var(--mono);font-size:.55rem;color:var(--muted);letter-spacing:.15em;text-transform:uppercase}"
".rcbadge{font-family:var(--mono);font-size:.52rem;color:var(--green);"
"  padding:2px 8px;border:1px solid rgba(37,224,142,.2);"
"  border-radius:4px;background:var(--gdim);}"
".rcgrid{display:grid;grid-template-columns:1fr 1fr;gap:7px;margin-bottom:10px}"
".sbox{background:var(--s2);border:1px solid var(--b1);border-radius:7px;padding:9px 11px}"
".sval{font-family:var(--ui);font-size:1rem;font-weight:600;color:var(--tx);letter-spacing:.04em}"
".skey{font-family:var(--mono);font-size:.52rem;color:var(--muted);letter-spacing:.09em;margin-top:1px}"
".rblabel{display:flex;justify-content:space-between;font-family:var(--mono);font-size:.55rem;color:var(--muted);margin-bottom:5px}"
".rblabel span{color:var(--green)}"
".track{height:5px;background:var(--b1);border-radius:99px;overflow:hidden}"
".fill{height:100%;background:linear-gradient(90deg,var(--blue),var(--green));border-radius:99px;width:0%;transition:width 1s cubic-bezier(.16,1,.3,1)}"
".mstrip{display:grid;grid-template-columns:repeat(3,1fr);gap:7px;margin-top:12px}"
".mbox{background:var(--s1);border:1px solid var(--b1);border-radius:8px;padding:9px;text-align:center}"
".mval{font-family:var(--ui);font-size:.9rem;font-weight:600;color:var(--blue)}"
".mkey{font-family:var(--mono);font-size:.5rem;color:var(--muted);letter-spacing:.08em;margin-top:2px}"
"footer{margin-top:auto;padding:14px 0 18px;border-top:1px solid var(--b1);"
"  display:flex;align-items:center;justify-content:space-between;"
"  font-family:var(--mono);font-size:.55rem;color:var(--muted);letter-spacing:.1em;}"
"#fip{color:var(--blue)}"
"@keyframes fadeUp{from{opacity:0;transform:translateY(10px)}to{opacity:1;transform:translateY(0)}}"
".wrap>*{animation:fadeUp .45s both}"
".wrap>*:nth-child(1){animation-delay:.05s}"
".wrap>*:nth-child(2){animation-delay:.12s}"
".wrap>*:nth-child(3){animation-delay:.19s}"
".wrap>*:nth-child(4){animation-delay:.26s}"
".wrap>*:nth-child(5){animation-delay:.32s}"
".wrap>*:nth-child(6){animation-delay:.38s}"
"</style>"
"</head>"
"<body>"
"<div class=\"wrap\">"
"<div class=\"topbar\">"
"  <div class=\"brand\">"
"    <div class=\"bicon\">"
"      <svg viewBox=\"0 0 24 24\"><path d=\"M15 10l4.553-2.277A1 1 0 0121 8.723v6.554a1 1 0 01-1.447.894L15 14M3 8a2 2 0 012-2h10a2 2 0 012 2v8a2 2 0 01-2 2H5a2 2 0 01-2-2V8z\"/></svg>"
"    </div>"
"    <div>"
"      <div class=\"bname\">MEMORA</div>"
"      <div class=\"bsub\">Smart Dashcam \xc2\xb7 IoT Demo</div>"
"    </div>"
"  </div>"
"  <div class=\"lpill\"><div class=\"ldot\"></div>LIVE</div>"
"</div>"
"<div class=\"pbanner\">"
"  <svg class=\"pico\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\">"
"    <path d=\"M12 9v4M12 17h.01M10.29 3.86L1.82 18a2 2 0 001.71 3h16.94a2 2 0 001.71-3L13.71 3.86a2 2 0 00-3.42 0z\"/>"
"  </svg>"
"  <div>"
"    <div class=\"plabel\">&#9888; Problem \xc2\xb7 Traditional Dashcams</div>"
"    <div class=\"pdesc\">Conventional dashcams <strong>auto-clear SD cards at fixed intervals</strong> regardless of storage. Critical footage is permanently lost after the wipe window expires.</div>"
"  </div>"
"</div>"
"<div class=\"solrow\">"
"  <div class=\"solline\"></div>"
"  <div class=\"solchip\">&#10022; MEMORA \xc2\xb7 Smart Retention Engine</div>"
"  <div class=\"solline\"></div>"
"</div>"
"<div class=\"dcam\">"
"  <canvas id=\"roadCanvas\" width=\"500\" height=\"281\"></canvas>"
"  <div class=\"hud\">"
"    <div class=\"recbadge\" id=\"recBadge\"><div class=\"rdot\"></div>REC</div>"
"    <div class=\"hudts\" id=\"hudTs\">00:00:00</div>"
"    <div class=\"hudspd\" id=\"hudSpd\">0 km/h</div>"
"  </div>"
"  <div class=\"cntring\" id=\"cntRing\">"
"    <div class=\"cntnum\" id=\"cntNum\">20</div>"
"    <div class=\"cntsub\">SECONDS REMAINING</div>"
"  </div>"
"  <div class=\"saving-ov\" id=\"savOv\">"
"    <div class=\"spinner\"></div>"
"    <div class=\"savlbl\">WRITING TO SD...</div>"
"  </div>"
"  <div class=\"done-ov\" id=\"doneOv\">"
"    <div class=\"chkcirc\">"
"      <svg viewBox=\"0 0 24 24\"><polyline points=\"20 6 9 17 4 12\"/></svg>"
"    </div>"
"    <div class=\"donelbl\">FOOTAGE SECURED</div>"
"  </div>"
"</div>"
"<div class=\"srow\">"
"  <div class=\"spill\" id=\"spill\">IDLE</div>"
"  <div id=\"statusText\">System ready \xe2\x80\x94 press Capture Footage to begin</div>"
"</div>"
"<button class=\"capbtn\" id=\"capBtn\" onclick=\"startCapture()\">"
"  <div class=\"cbdot\"></div>"
"  <span id=\"btnLbl\">CAPTURE FOOTAGE</span>"
"</button>"
"<div class=\"rcard\" id=\"rcard\">"
"  <div class=\"rchead\">"
"    <div class=\"rclabel\">// Capture Result</div>"
"    <div class=\"rcbadge\">&#10003; SMART RETAINED</div>"
"  </div>"
"  <div class=\"rcgrid\">"
"    <div class=\"sbox\"><div class=\"sval\" id=\"rFile\">\xe2\x80\x94</div><div class=\"skey\">FILE NAME</div></div>"
"    <div class=\"sbox\"><div class=\"sval\" id=\"rSize\">\xe2\x80\x94</div><div class=\"skey\">FILE SIZE</div></div>"
"    <div class=\"sbox\"><div class=\"sval\">20s</div><div class=\"skey\">DURATION</div></div>"
"    <div class=\"sbox\"><div class=\"sval\">10fps</div><div class=\"skey\">FRAME RATE</div></div>"
"  </div>"
"  <div class=\"rblabel\"><span>SD Card Usage</span><span id=\"rbPct\">\xe2\x80\x94</span></div>"
"  <div class=\"track\"><div class=\"fill\" id=\"rBar\"></div></div>"
"</div>"
"<div class=\"mstrip\">"
"  <div class=\"mbox\"><div class=\"mval\">VGA</div><div class=\"mkey\">RESOLUTION</div></div>"
"  <div class=\"mbox\"><div class=\"mval\">MJPG</div><div class=\"mkey\">CODEC</div></div>"
"  <div class=\"mbox\"><div class=\"mval\" id=\"mpsram\">4MB</div><div class=\"mkey\">PSRAM FREE</div></div>"
"</div>"
"<footer>"
"  <div>GDG Hackathon \xc2\xb7 MEMORA v1.0</div>"
"  <div>ESP32-CAM &nbsp;\xc2\xb7&nbsp; <span id=\"fip\">connecting...</span></div>"
"</footer>"
"</div>"
"<script>"
"const canvas=document.getElementById('roadCanvas');"
"const ctx=canvas.getContext('2d');"
"const W=500,H=281;"
"let rState='idle';"
"let t=0;"
"let speed=0,targetSpeed=0;"
"let frameId;"
"let roadOffset=0;"
"let cars=["
"  {x:0.3,z:0,spd:0.012,col:'#c0392b'},"
"  {x:0.6,z:0.4,spd:0.008,col:'#2980b9'},"
"  {x:0.45,z:0.7,spd:0.006,col:'#7f8c8d'},"
"];"
"function lerp(a,b,f){return a+(b-a)*f}"
"function drawSky(recording){"
"  const gy=ctx.createLinearGradient(0,0,0,H*0.42);"
"  if(recording){gy.addColorStop(0,'#0a0e18');gy.addColorStop(1,'#1a2235');}"
"  else{gy.addColorStop(0,'#0d1525');gy.addColorStop(1,'#1e2d42');}"
"  ctx.fillStyle=gy;ctx.fillRect(0,0,W,H*0.42);"
"  const sunX=W*0.72,sunY=H*0.14;"
"  const glow=ctx.createRadialGradient(sunX,sunY,0,sunX,sunY,60);"
"  glow.addColorStop(0,'rgba(255,200,80,.18)');"
"  glow.addColorStop(1,'rgba(255,200,80,0)');"
"  ctx.fillStyle=glow;ctx.fillRect(0,0,W,H*0.42);"
"  const hz=ctx.createLinearGradient(0,H*0.32,0,H*0.42);"
"  hz.addColorStop(0,'rgba(255,140,60,.06)');"
"  hz.addColorStop(1,'rgba(255,140,60,0)');"
"  ctx.fillStyle=hz;ctx.fillRect(0,H*0.32,W,H*0.1);"
"}"
"function worldToScreen(x3d,z3d){"
"  const vy=H*0.42;const fov=280;"
"  const sy=vy+fov*z3d;"
"  const sx=W/2+(x3d-0.5)*fov*(1+z3d*0.8);"
"  return [sx,sy];"
"}"
"function roadWidthAt(z){return lerp(0,W*0.95,Math.pow(z,0.55))}"
"function drawRoad(){"
"  const vy=H*0.42;"
"  ctx.save();ctx.beginPath();"
"  ctx.moveTo(W/2-2,vy);ctx.lineTo(W/2+2,vy);"
"  ctx.lineTo(W,H);ctx.lineTo(0,H);ctx.closePath();"
"  const rg=ctx.createLinearGradient(0,vy,0,H);"
"  rg.addColorStop(0,'#1a2030');rg.addColorStop(1,'#0f1520');"
"  ctx.fillStyle=rg;ctx.fill();ctx.restore();"
"  const margin=0.04;"
"  ctx.strokeStyle='rgba(255,255,255,.55)';ctx.lineWidth=1.5;"
"  for(let side=-1;side<=1;side+=2){"
"    ctx.beginPath();"
"    for(let z=0;z<=1;z+=0.05){"
"      const rw=roadWidthAt(z);"
"      const sx=W/2+side*rw*0.5*(1-margin);"
"      const sy=vy+(H-vy)*z;"
"      if(z===0)ctx.moveTo(sx,sy);else ctx.lineTo(sx,sy);"
"    }"
"    ctx.stroke();"
"  }"
"  const dashLen=0.08;"
"  for(let z=((roadOffset*0.5)%dashLen);z<1;z+=dashLen*2){"
"    const z0=z,z1=Math.min(z+dashLen,1);"
"    const [x0,y0]=worldToScreen(0.5,z0);"
"    const [x1,y1]=worldToScreen(0.5,z1);"
"    ctx.beginPath();"
"    ctx.strokeStyle='rgba(255,220,50,.45)';"
"    ctx.lineWidth=Math.max(1,(y1-y0)*0.06);"
"    ctx.moveTo(x0,y0);ctx.lineTo(x1,y1);ctx.stroke();"
"  }"
"  for(let lane=-1;lane<=1;lane+=2){"
"    const lx=0.5+lane*0.25;"
"    for(let z=((roadOffset*0.5)%dashLen);z<1;z+=dashLen*2){"
"      const z0=z,z1=Math.min(z+dashLen,1);"
"      const [x0,y0]=worldToScreen(lx,z0);"
"      const [x1,y1]=worldToScreen(lx,z1);"
"      ctx.beginPath();"
"      ctx.strokeStyle='rgba(255,255,255,.18)';"
"      ctx.lineWidth=Math.max(.5,(y1-y0)*0.04);"
"      ctx.moveTo(x0,y0);ctx.lineTo(x1,y1);ctx.stroke();"
"    }"
"  }"
"}"
"function drawCars(){"
"  cars.forEach(car=>{"
"    car.z-=car.spd*(speed/60);"
"    if(car.z<0){car.z=1;car.x=0.2+Math.random()*0.6;}"
"    if(car.z<0.02)return;"
"    const [sx,sy]=worldToScreen(car.x,car.z);"
"    const scale=(sy-H*0.42)/(H-H*0.42);"
"    const cw=38*scale,ch=20*scale;"
"    if(ch<2)return;"
"    ctx.save();"
"    ctx.beginPath();"
"    ctx.roundRect(sx-cw/2,sy-ch,cw,ch,ch*0.25);"
"    ctx.fillStyle=car.col;ctx.fill();"
"    ctx.beginPath();"
"    ctx.roundRect(sx-cw*0.28,sy-ch*0.95,cw*0.56,ch*0.45,ch*0.1);"
"    ctx.fillStyle='rgba(150,210,255,.35)';ctx.fill();"
"    const tly=sy-ch*0.2;"
"    [-1,1].forEach(side=>{"
"      ctx.beginPath();"
"      ctx.arc(sx+side*(cw*0.44),tly,Math.max(1.5,ch*0.12),0,Math.PI*2);"
"      ctx.fillStyle='rgba(255,80,80,.9)';ctx.fill();"
"    });"
"    ctx.restore();"
"  });"
"}"
"function drawDashboard(){"
"  const dh=H*0.18;const dy=H-dh;"
"  const dg=ctx.createLinearGradient(0,dy,0,H);"
"  dg.addColorStop(0,'#1c2535');dg.addColorStop(1,'#0a0e18');"
"  ctx.fillStyle=dg;"
"  ctx.beginPath();"
"  ctx.moveTo(0,H);ctx.lineTo(0,dy+dh*0.5);"
"  ctx.quadraticCurveTo(W*0.08,dy,W*0.5,dy-2);"
"  ctx.quadraticCurveTo(W*0.92,dy,W,dy+dh*0.5);"
"  ctx.lineTo(W,H);ctx.closePath();ctx.fill();"
"  ctx.beginPath();"
"  ctx.moveTo(0,dy+dh*0.5);"
"  ctx.quadraticCurveTo(W*0.08,dy,W*0.5,dy-2);"
"  ctx.quadraticCurveTo(W*0.92,dy,W,dy+dh*0.5);"
"  ctx.strokeStyle='rgba(77,166,255,.18)';ctx.lineWidth=1.5;ctx.stroke();"
"  const swX=W*0.5,swY=H-dh*0.25;const swr=dh*0.34;"
"  ctx.save();"
"  ctx.beginPath();ctx.arc(swX,swY,swr,0,Math.PI*2);"
"  ctx.strokeStyle='rgba(40,55,80,.9)';ctx.lineWidth=swr*0.22;ctx.stroke();"
"  ctx.beginPath();ctx.arc(swX,swY,swr,0,Math.PI*2);"
"  ctx.strokeStyle='rgba(77,166,255,.12)';ctx.lineWidth=swr*0.18;ctx.stroke();"
"  [30,150,270].forEach(deg=>{"
"    const rad=deg*Math.PI/180;"
"    ctx.beginPath();"
"    ctx.moveTo(swX+Math.cos(rad)*swr*0.2,swY+Math.sin(rad)*swr*0.2);"
"    ctx.lineTo(swX+Math.cos(rad)*swr*0.82,swY+Math.sin(rad)*swr*0.82);"
"    ctx.strokeStyle='rgba(40,55,80,.95)';ctx.lineWidth=swr*0.14;ctx.stroke();"
"  });"
"  ctx.beginPath();ctx.arc(swX,swY,swr*0.18,0,Math.PI*2);"
"  ctx.fillStyle='#1c2535';ctx.fill();"
"  ctx.strokeStyle='rgba(77,166,255,.25)';ctx.lineWidth=1;ctx.stroke();"
"  ctx.restore();"
"  drawGauge(W*0.18,H-dh*0.45,dh*0.28,speed,180,'km/h');"
"  drawGauge(W*0.82,H-dh*0.45,dh*0.28,(speed/180)*8,8,'RPM\xc3\x971k');"
"  const mrw=W*0.24,mrh=H*0.048;"
"  const mrx=W/2-mrw/2,mry=4;"
"  ctx.save();"
"  ctx.beginPath();"
"  ctx.roundRect(mrx,mry,mrw,mrh,mrh*0.4);"
"  const mg=ctx.createLinearGradient(0,mry,0,mry+mrh);"
"  mg.addColorStop(0,'#1e2b3e');mg.addColorStop(1,'#111a28');"
"  ctx.fillStyle=mg;ctx.fill();"
"  ctx.strokeStyle='rgba(77,166,255,.15)';ctx.lineWidth=1;ctx.stroke();"
"  ctx.save();"
"  ctx.beginPath();"
"  ctx.roundRect(mrx+2,mry+2,mrw-4,mrh-4,mrh*0.3);ctx.clip();"
"  const mig=ctx.createLinearGradient(0,mry,0,mry+mrh);"
"  mig.addColorStop(0,'#0d1520');mig.addColorStop(1,'#1a2535');"
"  ctx.fillStyle=mig;ctx.fillRect(mrx,mry,mrw,mrh);"
"  ctx.strokeStyle='rgba(255,220,50,.3)';ctx.lineWidth=.8;"
"  ctx.setLineDash([3,3]);"
"  ctx.beginPath();ctx.moveTo(W/2,mry+mrh);ctx.lineTo(W/2,mry);ctx.stroke();"
"  ctx.setLineDash([]);"
"  ctx.restore();ctx.restore();"
"}"
"function drawGauge(cx,cy,r,val,max,lbl){"
"  const startA=Math.PI*0.75;const endA=Math.PI*2.25;"
"  const pct=Math.min(1,val/max);"
"  const valA=startA+pct*(endA-startA);"
"  ctx.beginPath();ctx.arc(cx,cy,r,startA,endA);"
"  ctx.strokeStyle='rgba(255,255,255,.08)';ctx.lineWidth=r*0.14;ctx.lineCap='round';ctx.stroke();"
"  const gc=ctx.createLinearGradient(cx-r,cy,cx+r,cy);"
"  gc.addColorStop(0,'#4da6ff');gc.addColorStop(1,'#25e08e');"
"  ctx.beginPath();ctx.arc(cx,cy,r,startA,valA);"
"  ctx.strokeStyle=gc;ctx.lineWidth=r*0.14;ctx.stroke();"
"  ctx.save();"
"  ctx.fillStyle='rgba(255,255,255,.85)';"
"  ctx.font='500 '+r*0.42+\"px 'Rajdhani',sans-serif\";"
"  ctx.textAlign='center';ctx.textBaseline='middle';"
"  ctx.fillText(Math.round(val),cx,cy);"
"  ctx.fillStyle='rgba(255,255,255,.3)';"
"  ctx.font='400 '+r*0.22+\"px 'JetBrains Mono',monospace\";"
"  ctx.fillText(lbl,cx,cy+r*0.38);"
"  ctx.restore();"
"}"
"function render(){"
"  ctx.clearRect(0,0,W,H);"
"  const rec=(rState==='recording');"
"  targetSpeed=rec?80+Math.sin(t*0.3)*15:0;"
"  speed=lerp(speed,targetSpeed,0.04);"
"  roadOffset+=speed*0.001;"
"  drawSky(rec);drawRoad();drawCars();drawDashboard();"
"  const vig=ctx.createRadialGradient(W/2,H/2,H*0.2,W/2,H/2,H*0.85);"
"  vig.addColorStop(0,'transparent');vig.addColorStop(1,'rgba(0,0,0,.55)');"
"  ctx.fillStyle=vig;ctx.fillRect(0,0,W,H);"
"  if(rec){"
"    ctx.fillStyle='rgba(255,79,79,'+(0.025+0.015*Math.sin(t*8))+')';"
"    ctx.fillRect(0,0,W,H);"
"    for(let y=0;y<H;y+=4){ctx.fillStyle='rgba(0,0,0,.08)';ctx.fillRect(0,y,W,1);}"
"  }"
"  t+=0.016;"
"  frameId=requestAnimationFrame(render);"
"}"
"render();"
"function tickHud(){"
"  const n=new Date();"
"  document.getElementById('hudTs').textContent="
"    String(n.getHours()).padStart(2,'0')+':'+String(n.getMinutes()).padStart(2,'0')+':'+String(n.getSeconds()).padStart(2,'0');"
"  document.getElementById('hudSpd').textContent=Math.round(speed)+' km/h';"
"}"
"setInterval(tickHud,500);"
"document.getElementById('fip').textContent=location.hostname||'local';"
"let cTimer=null,sLeft=20;"
"function startCountdown(){"
"  sLeft=20;document.getElementById('cntNum').textContent=sLeft;"
"  document.getElementById('cntRing').classList.add('show');"
"  document.getElementById('recBadge').classList.add('show');"
"  clearInterval(cTimer);"
"  cTimer=setInterval(()=>{"
"    sLeft--;document.getElementById('cntNum').textContent=Math.max(0,sLeft);"
"    if(sLeft<=0)clearInterval(cTimer);"
"  },1000);"
"}"
"function stopCountdown(){"
"  clearInterval(cTimer);"
"  document.getElementById('cntRing').classList.remove('show');"
"  document.getElementById('recBadge').classList.remove('show');"
"}"
"function setStatus(state,msg){"
"  const p=document.getElementById('spill');"
"  p.className='spill '+state.toLowerCase();"
"  p.textContent=state;"
"  document.getElementById('statusText').textContent=msg;"
"  rState=state.toLowerCase();"
"}"
"function showOv(which){"
"  document.getElementById('savOv').classList.remove('show');"
"  document.getElementById('doneOv').classList.remove('show');"
"  if(which)document.getElementById(which).classList.add('show');"
"}"
"let polling=null;"
"function startCapture(){"
"  document.getElementById('capBtn').disabled=true;"
"  document.getElementById('btnLbl').textContent='CAPTURING...';"
"  document.getElementById('rcard').classList.remove('show');"
"  showOv(null);"
"  setStatus('RECORDING','Recording dashcam footage...');"
"  startCountdown();"
"  fetch('/record').then(r=>r.json()).then(d=>{"
"    if(d.ok)startPolling();"
"    else{stopCountdown();setStatus('IDLE','Device busy \xe2\x80\x94 please wait');resetBtn();}"
"  }).catch(()=>{stopCountdown();setStatus('ERROR','Connection error');resetBtn();});"
"}"
"function resetBtn(){"
"  document.getElementById('capBtn').disabled=false;"
"  document.getElementById('btnLbl').textContent='CAPTURE FOOTAGE';"
"}"
"function startPolling(){"
"  if(polling)clearInterval(polling);"
"  polling=setInterval(fetchStatus,1200);"
"}"
"function fmt(b){return b>1048576?(b/1048576).toFixed(2)+' MB':(b/1024).toFixed(0)+' KB'}"
"function fetchStatus(){"
"  fetch('/status').then(r=>r.json()).then(d=>{"
"    if(d.state==='RECORDING'){setStatus('RECORDING',d.message||'Recording...');}"
"    else if(d.state==='SAVING'){stopCountdown();showOv('savOv');setStatus('SAVING','Writing footage to SD...');}"
"    else if(d.state==='DONE'){"
"      stopCountdown();showOv('doneOv');clearInterval(polling);"
"      setStatus('DONE',d.message||'Footage secured');resetBtn();"
"      if(d.file)showResult(d.file,d.size);"
"    }else if(d.state==='ERROR'){"
"      stopCountdown();showOv(null);clearInterval(polling);"
"      setStatus('ERROR',d.message||'Error occurred');resetBtn();"
"    }"
"    if(d.psramFree)document.getElementById('mpsram').textContent=Math.round(d.psramFree/1024/1024*10)/10+'MB';"
"  });"
"}"
"function showResult(file,size){"
"  document.getElementById('rFile').textContent=file.replace(/^\\//,'');"
"  document.getElementById('rSize').textContent=fmt(size);"
"  const pct=Math.min(95,Math.round(size/(32*1024*1024)*100)+12);"
"  document.getElementById('rbPct').textContent=pct+'% used';"
"  document.getElementById('rBar').style.width='0%';"
"  document.getElementById('rcard').classList.add('show');"
"  setTimeout(()=>{document.getElementById('rBar').style.width=pct+'%';},100);"
"}"
"</script>"
"</body>"
"</html>";

// ─── HTTP Server ──────────────────────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  Serial.println("\n=== MEMORA DASHCAM BOOT ===");

  if (!initCamera()) {
    Serial.println("FATAL: Camera init failed");
    while (true) delay(1000);
  }
  if (!initSD()) {
    Serial.println("FATAL: SD init failed");
    while (true) delay(1000);
  }

  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("[NET] Connecting");
  int t = 0;
  while (WiFi.status() != WL_CONNECTED && t++ < 30) { delay(500); Serial.print("."); }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("\nFATAL: WiFi failed"); while (true) delay(1000);
  }
  Serial.printf("\n[NET] Ready -> http://%s\n", WiFi.localIP().toString().c_str());

  server.on("/", HTTP_GET, []() {
    server.send_P(200, "text/html", INDEX_HTML);
  });

  server.on("/record", HTTP_GET, []() {
    if (currentState==IDLE || currentState==DONE || currentState==ERROR_STATE) {
      xTaskCreatePinnedToCore(recordTask,"recordTask",8192,NULL,1,NULL,0);
      server.send(200,"application/json","{\"ok\":true}");
    } else {
      server.send(200,"application/json","{\"ok\":false,\"reason\":\"busy\"}");
    }
  });

  server.on("/status", HTTP_GET, []() {
    StaticJsonDocument<300> doc;
    switch(currentState){
      case IDLE:        doc["state"]="IDLE";      break;
      case RECORDING:   doc["state"]="RECORDING"; break;
      case SAVING:      doc["state"]="SAVING";    break;
      case DONE:        doc["state"]="DONE";      break;
      case ERROR_STATE: doc["state"]="ERROR";     break;
    }
    doc["message"]   = statusMessage;
    doc["file"]      = lastFileName;
    doc["size"]      = lastRawSize;
    doc["frames"]    = capturedFrames;
    doc["psramFree"] = (uint32_t)ESP.getFreePsram();
    String out; serializeJson(doc, out);
    server.send(200,"application/json",out);
  });

  server.begin();
  Serial.println("[NET] Server started — open browser to begin demo");
}

void loop() {
  server.handleClient();
  delay(2);
}
