/*
  AURORA, ESP32 Bluetooth MP3 Player
  Core: esp32 3.x (built with 3.3.12), Partition Scheme: Huge APP
  Libs: ESP32-A2DP 1.8.12, ESP8266Audio 2.4.3, TFT_eSPI 2.5.43 (LOAD_FONT4 on), TJpg_Decoder
  SD (HSPI): SCK14 MOSI13 MISO27 CS16 | TFT (VSPI): SCK18 MOSI23 MISO19 CS5 DC21 RST17
  Keys: UP32 DWN33 LFT34 RHT35 MID36 SET39 (external pull-ups on 34/35/36/39) RST22
  Menu > Customization: Visual = now-playing animation, Mode = dark or light, Theme = colour, Name, Intro,
        Wipe = screen change animation, Lyric lag = ms the headphones play behind.
  Now playing: hold DOWN = pull the lyrics down over the song, hold UP = push them back up (or SET).
  The sheet follows the key like a finger: let go early and it springs back. Short press = volume.
  The last song and position are kept in flash, MID resumes them. Pause or sleep first to keep the exact spot.
  v5: Bluetooth needs a free 4 KB block for every audio packet and skips the sound without one. So nothing
  takes heap while music plays, the lyrics need no extra RAM, and the position is saved when a song
  starts or pauses instead of every 15 s.
  v4: panel offset fixed (slanted intro and lyrics), SD card mounts before Bluetooth and says why it
  fails, lyrics handle long songs, accents and any text encoding, Lyric lag setting, exact resume.
  Any key skips the intro.
  Cover: song.jpg, cover.jpg or art inside the MP3. Lyrics: song.lrc next to song.mp3.
*/
#include <SPI.h>
#include <SD.h>
#include <Preferences.h>
#include <esp_system.h>
#include <esp_gap_bt_api.h>
#include <esp_a2dp_api.h>
#include <esp_sleep.h>
#include <esp_heap_caps.h>
#include <fcntl.h>
#include <unistd.h>
#include <math.h>
#include <ctype.h>
#include <TFT_eSPI.h>
#include <TJpg_Decoder.h>
#include <driver/gpio.h>
#include "ff.h"
#include "diskio.h"
#include "sd_diskio.h"
#include "BluetoothA2DPSource.h"
#include "AudioFileSource.h"
#include "AudioGeneratorMP3.h"
#include "AudioOutput.h"

#define DEFAULT_BT_NAME "CMF Buds 2 Plus"
#define MAX_BT_SAVED 4
#define MAX_BT_FOUND 8
#define SD_SCK 14
#define SD_MOSI 13
#define SD_MISO 27
#define SD_CS 16
#define MAX_TRACKS 40
#define NAME_LEN 80
#define RB_MAX_FRAMES 4096   // power of two, 93 ms of music; falls back to half if heap is tight
#define FSTEP 64             // fade step per frame in Q16 (about 23 ms full ramp)
#define COVER 56
#define CX 36
#define CY 22
#define BTN_UP 32
#define BTN_DN 33
#define LY_MAX 160
#define LY_POOL 5600
#define LY_TXT 112

#define C565(r,g,b) ((uint16_t)((((r)&0xF8)<<8)|(((g)&0xFC)<<3)|((b)>>3)))
// All set by applyTheme(): background, text, accent, secondary text, faint text, lines and cards, sheet
static uint16_t C_BG, C_FG, C_IPOD, C_GRAY, C_FAINT, C_DARK, C_SHEET;

static const int THEME_N = 6;
static const uint8_t THEME_RGB[THEME_N][3] = {{36,110,214},{22,134,72},{214,40,108},{186,98,12},{124,77,224},{222,36,36}};  // white text stays readable on all
static const char* THEME_NAMES[THEME_N] = {"Blue","Green","Pink","Orange","Violet","Red"};
static const char* BOOT_NAMES[6] = {"AURORA","NOVA","ECHOLUX","SONARA","HALCYON","PULSAR"};
static const char* INTRO_NAMES[3] = {"Rings","Bars","Wave"};
static uint8_t acR, acG, acB, a2R, a2G, a2B;  // a2 = shade of the accent nearer to the background
static bool lightMode = false;
static int theme = 0, bootName = 0, intro = 0;

TFT_eSPI tft;

// This panel is exactly 128 columns wide. A "GREENTAB" library setup moves every picture 2 columns to the
// right, past the edge. The panel then drops 2 pixels per row and each row starts 2 pixels too late, which
// slants everything drawn over the full width. The library keeps the offset private, so it is reached
// through an explicit template instantiation. Set PANEL_X / PANEL_Y only if a screen edge shows noise.
#define PANEL_X 0
#define PANEL_Y 0
template <auto X, auto Y> struct PanelAccess {
  friend void panelOffset(TFT_eSPI& t, int x, int y) { t.*X = x; t.*Y = y; }
};
template struct PanelAccess<&TFT_eSPI::colstart, &TFT_eSPI::rowstart>;
void panelOffset(TFT_eSPI& t, int x, int y);

TFT_eSprite sprT(&tft);   // 128x16 in 16 colours (1 KB, made once): title, artist line and lyrics take turns
enum { P_BG, P_FG, P_GRAY, P_SHEET, P_FAINT, P_DARK, P_IPOD, P_LINE };  // its colours, P_LINE = current lyrics line
#define TITLE_W 98
#define ARTIST_W 112
TFT_eSprite sprV(&tft);   // visualizer canvas, 4 bit colour to save RAM
SPIClass sdSpi(HSPI);
static volatile bool btConn = false;

// Differences to the library: no 10 s pause before the first connect, no endless search (it shares
// the radio with the audio), and samples are passed on untouched. btPump() decides when to connect.
static volatile bool btUp = false;
static void btPump();
class BtSource : public BluetoothA2DPSource {
 public:
  bool busy() { return s_a2d_state == APP_AV_STATE_DISCOVERED || s_a2d_state == APP_AV_STATE_CONNECTING; }
  bool dial(uint8_t* mac) {
    memcpy(last_connection, mac, 6);  // disconnect() uses this address
    if (connect_to(mac)) return true;
    s_a2d_state = APP_AV_STATE_UNCONNECTED;
    return false;
  }
 protected:
  volatile bool profUp = false;
  void app_gap_callback(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t* param) override {
    if (event == ESP_BT_GAP_DISC_STATE_CHANGED_EVT && param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED &&
        s_a2d_state != APP_AV_STATE_DISCOVERED) {
      discovery_active = false;
      return;
    }
    BluetoothA2DPSource::app_gap_callback(event, param);
  }
  void app_a2d_callback(esp_a2d_cb_event_t event, esp_a2d_cb_param_t* param) override {
    if (event == ESP_A2D_PROF_STATE_EVT) profUp = true;
    BluetoothA2DPSource::app_a2d_callback(event, param);
  }
  int32_t get_audio_data_volume(uint8_t* data, int32_t len) override { return get_audio_data(data, len); }
  // Same steps as ESP32-A2DP 1.8.12, compare again when the library is updated
  void av_hdl_stack_evt(uint16_t, void*) override {  // called once, when the stack is up
    esp_bredr_tx_power_set(ESP_PWR_LVL_N0, ESP_PWR_LVL_P9);  // more range, fewer dropouts
    esp_bt_gap_set_device_name(dev_name);
    esp_bt_gap_register_callback(ccall_app_gap_callback);
    esp_avrc_ct_init();
    esp_avrc_ct_register_callback(ccall_app_rc_ct_callback);
    esp_avrc_rn_evt_cap_mask_t caps = {0};
    for (auto e : avrc_rn_events) esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &caps, e);
    esp_avrc_tg_set_rn_evt_cap(&caps);
    esp_a2d_register_callback(ccall_app_a2d_callback);
    esp_a2d_source_init();
    esp_a2d_source_register_data_callback(ccall_bt_app_a2d_data_cb);
    for (int i = 0; i < 200 && !profUp; i++) delay(10);
    set_scan_mode_connectable(false);
    s_a2d_state = APP_AV_STATE_UNCONNECTED;
    s_tmr = xTimerCreate("connTmr", pdMS_TO_TICKS(10000), pdTRUE, nullptr, ccall_a2d_app_heart_beat);
    xTimerStart(s_tmr, portMAX_DELAY);
    btUp = true;
    Serial.printf("[BT] ready after %u ms\n", (unsigned)millis());
  }
};
BtSource a2dp;
Preferences prefs;

struct BtDev { char name[32]; uint8_t mac[6]; bool hasMac; };
static BtDev savedDevs[MAX_BT_SAVED];
static int savedDevN = 0, activeDevIdx = -1;
static char activeBtName[32] = DEFAULT_BT_NAME;
static BtDev foundDevs[MAX_BT_FOUND];
static volatile int foundDevN = 0;
static volatile bool btScanning = false;
static bool btScanView = false;
static int selBt = 0, topBt = 0;
static volatile uint32_t btNext = 0;   // earliest next connect try
static int btTries = 0;
static volatile bool pendFlag = false;
static char pendName[32];
static uint8_t pendMac[6];

static char (*names)[NAME_LEN] = nullptr;
static int trackCount = 0, nameCap = 0;
static bool sdReady = false;
static const char *sdWhy = "No SD card", *sdHint = "Insert a card";  // reason while sdReady is false
static uint32_t likedH[64];
static int likedN = 0;
static uint16_t view[MAX_TRACKS];
static int viewN = 0;

// ---- audio state ----
struct Fr { int16_t l, r; };
static Fr* rb = nullptr;
static uint32_t rbN = 0, rbMask = 0;
static volatile uint32_t rbW = 0, rbR = 0;
static volatile bool flushReq = false, skipFade = false, primed = false;
static volatile bool paused = true, decActive = false, trackLoading = false;
static volatile int32_t gainQ15 = 20972;
static volatile int32_t fadeQ16 = 0;
static volatile int btAudioState = -1;
static volatile uint32_t btCbCalls = 0, playedTotal = 0, trackBase = 0, underruns = 0;
static volatile int reqTrack = -1;
static volatile int heldTrack = -1;
static volatile bool heldFlush = true;
static volatile bool reqFlush = true, stopReq = false, trackEnded = false, trackFailed = false;
static volatile uint32_t curPos = 0, curSize = 0, dataStart = 0;
static volatile uint32_t curMs = 0;                // music time that belongs to curPos
static volatile uint32_t reqPos = 0, reqMs = 0;   // start point that goes with reqTrack
static uint32_t heldPos = 0, heldMs = 0;          // same for heldTrack, decoder task only
static uint32_t resPos = 0, resMs = 0;            // where curIdx continues when nothing is loaded
static bool resDirty = false;
static uint32_t toastUntil = 0;
static volatile uint32_t coverVer = 0, metaVer = 0;
static volatile uint8_t coverState = 0;
static char metaTitle[64], metaArtist[48];
static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t* coverBuf = nullptr;  // two pixels per word: instruction RAM allows only 32 bit access
static int covOffX = 0, covOffY = 0, covSide = COVER;
static SemaphoreHandle_t decMux;
static volatile uint32_t connAt = 0;
static uint32_t nudgeAt = 0;

// ---- lyrics ----
// In the RTC memory, which is otherwise unused: room for long songs without taking heap from Bluetooth
RTC_NOINIT_ATTR static uint32_t lyT[LY_MAX];
RTC_NOINIT_ATTR static uint16_t lyOff[LY_MAX];
RTC_NOINIT_ATTR static char lyPool[LY_POOL];
static SemaphoreHandle_t lyMux;                    // the decoder task loads while the screen may be drawing
struct LyLock { LyLock() { xSemaphoreTake(lyMux, portMAX_DELAY); } ~LyLock() { xSemaphoreGive(lyMux); } };
static int lyShift = 0, lyGood = 0, lySkip = 0;    // [offset:] in ms, letters shown and not in the font
static bool lyCut = false, lyBad = false;
static int lyLag = 200;                            // ms the headphones play behind the player
static volatile int lyN = 0;
static int lyPoolUsed = 0;
static volatile bool lyReady = true, lyTimed = false;
static volatile uint32_t lyVer = 0;
static int lySel = 0, lyCur = -2;
static bool lyDirty = true;
static uint32_t lySeen = 0;

static int vol = 80;
static bool shuffleOn = false, settingsDirty = false;
static int repeatMode = 1;
static int visual = 0, wipeStyle = 0;
static volatile int eqSel = 0;
static uint32_t settingsT = 0;

enum Scr { S_NOW, S_MENU, S_LIST, S_BT, S_LYR };
static Scr scr = S_NOW;
static int curIdx = -1;
static bool ctxLiked = false, listLiked = false;
static int selMenu = 0, selList = 0, topList = 0;
static char uiTitle[64] = "Not playing";
static char uiArtist[48] = "";
static uint32_t metaSeen = 0, coverSeen = 0;
static bool dStatic = true, dStatus = false, dCover = false, dTitle = false, dIcons = false;
static bool coverReveal = false;
static int failCount = 0;
struct Marq { int w = 0; int off = 0; uint32_t hold = 0; };
static Marq mT, mA;

// light sources of one power on / power off frame, all 0..1 unless noted
struct Fx {
  float ringR, ring, rot, shockR, shock, core, line, wave, waveY, waveAmp, bars, spark, icon, text, sub, master, t;
  bool power;  // power symbol instead of play triangle
  const char *title, *subtitle;
};

static bool streaming() { return btAudioState == (int)ESP_A2D_AUDIO_STATE_STARTED; }  // its number differs between core versions
static void stopAndWait();
static void saveResume();
static void saveSettings();
static void toast(const char* msg);
static bool cardAlive();
static void cardRemoved();
static uint32_t elapsedSec();
static inline uint32_t rbFill() { return (uint32_t)(rbW - rbR); }

// ===================== COLOUR / THEME =====================
static uint16_t mix565(int r1, int g1, int b1, int r2, int g2, int b2, int t) {
  return C565(r1 + ((r2 - r1) * t) / 255, g1 + ((g2 - g1) * t) / 255, b1 + ((b2 - b1) * t) / 255);
}
static void visPalette();
#define FG_LIGHT 20      // text in light mode
#define SHEET_LIGHT 242  // lyrics sheet
#define SHEET_DARK 14
static void applyTheme(int t) {
  if (t < 0 || t >= THEME_N) t = 0;
  theme = t;
  acR = THEME_RGB[t][0]; acG = THEME_RGB[t][1]; acB = THEME_RGB[t][2];
  int away = lightMode ? 140 : 0;  // 55 % of the way to white or black
  a2R = acR * 45 / 100 + away; a2G = acG * 45 / 100 + away; a2B = acB * 45 / 100 + away;
  C_IPOD = C565(acR, acG, acB);
  auto tint = [](int grey, int t) { return mix565(grey, grey, grey, acR, acG, acB, t); };  // greys lean towards the accent
  if (lightMode) {
    C_BG = TFT_WHITE; C_FG = C565(FG_LIGHT, FG_LIGHT, FG_LIGHT);
    C_GRAY = tint(90, 80); C_FAINT = tint(150, 80); C_DARK = tint(222, 24); C_SHEET = tint(SHEET_LIGHT, 12);
  } else {
    C_BG = TFT_BLACK; C_FG = TFT_WHITE;
    C_GRAY = tint(165, 80); C_FAINT = tint(85, 80); C_DARK = tint(36, 60); C_SHEET = tint(SHEET_DARK, 32);
  }
  visPalette();
}

// ===================== DISPLAY BASICS =====================
static void clearFullGram() {
  tft.startWrite();
  tft.writecommand(0x2A); tft.writedata(0); tft.writedata(0); tft.writedata(0); tft.writedata(0x83);
  tft.writecommand(0x2B); tft.writedata(0); tft.writedata(0); tft.writedata(0); tft.writedata(0xA1);
  tft.writecommand(0x2C);
  tft.pushBlock(C_BG, 132UL * 162UL);
  tft.endWrite();
  tft.fillScreen(C_BG);
}

static bool isPlayingNow() { return !paused && curIdx >= 0 && decActive; }

// animated wipe between screens
static const char* const WIPE_NAMES[] = {"Curtain", "Blinds", "Box", "Drop", "None"};
static const int WIPE_N = 5;
static void wipe() {
  switch (wipeStyle) {
    case 0: for (int x = 0; x < 128; x += 16) { tft.fillRect(x, 0, 16, 160, C_BG); delay(5); } break;
    case 1:
      for (int s = 0; s < 16; s += 2) {
        for (int y = 0; y < 160; y += 16) tft.fillRect(0, y + s, 128, 2, C_BG);
        delay(8);
      }
      break;
    case 2:
      for (int k = 0; k < 64; k += 8) {
        tft.fillRect(k, k, 128 - 2 * k, 8, C_BG);
        tft.fillRect(k, 152 - k, 128 - 2 * k, 8, C_BG);
        tft.fillRect(k, k, 8, 160 - 2 * k, C_BG);
        tft.fillRect(120 - k, k, 8, 160 - 2 * k, C_BG);
        delay(8);
      }
      break;
    case 3:
      for (int y = 0; y < 160; y += 16) {
        tft.fillRect(0, y, 128, 16, C_BG);
        if (y < 144) tft.fillRect(0, y + 16, 128, 2, C_IPOD);
        delay(6);
      }
      break;
    default: break;  // the next screen clears the display itself
  }
}

// highlight grows from the centre of a row before the row is drawn
static void growHL(int y, int h, int x, int w, int r) {
  for (int s = 1; s <= 2; s++) {
    int ww = (w * s) / 3;
    tft.fillRoundRect(x + (w - ww) / 2, y, ww, h, r, C_IPOD);
    delay(6);
  }
}

// ---- light renderer for power on / power off ----
// Every pixel is computed from glow sources and dithered, in 16 line bands, so it needs only 4 KB of RAM.
// The curves are tables made once per frame. A pixel then costs only a few look-ups, which keeps it smooth
TFT_eSprite sprF(&tft);

static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
static float ease(float a, float b, float t) { t = clamp01((t - a) / (b - a)); return t * t * (3 - 2 * t); }

// Light mode turns the brightness around and keeps the hue: glow on black becomes ink on white
static uint16_t fxCol(int r, int g, int b) {
  r = min(r, 255); g = min(g, 255); b = min(b, 255);
  if (lightMode) { int k = 255 - max(r, max(g, b)) - min(r, min(g, b)); r += k; g += k; b += k; }
  return C565(r, g, b);
}

struct FxTab {                        // about 6 KB, only while an animation plays
  uint16_t glow[512], hot[512], inv[512];  // by distance from the centre in 1/4 pixels
  uint8_t crest[256], fall[256];           // ribbon above and below its edge, 1/4 pixels
  int16_t wy[3][128];                      // ribbon edges, 1/4 pixels
  uint8_t barOf[128];                      // bar number of a column, + 16 = soft edge, 255 = gap
  struct { int16_t x, y; uint16_t c; } spark[176];
};
static FxTab* fx = nullptr;

__attribute__((optimize("O2"))) static void fxFrame(const Fx& f) {
  static const uint8_t BAYER[16] = {0, 4, 1, 5, 6, 2, 7, 3, 1, 5, 0, 4, 7, 3, 6, 2};
  FxTab& T = *fx;
  const int c1[3] = {acR, acG, acB}, c2[3] = {acR * 45 / 100, acG * 45 / 100, acB * 45 / 100};
  int rib[3][3], dc[3], lc[3];
  for (int i = 0; i < 3; i++) {
    rib[0][i] = c1[i]; rib[1][i] = (c1[i] + c2[i]) / 2; rib[2][i] = c2[i];
    dc[i] = c2[i] - c1[i]; lc[i] = 60 + c1[i] * 7 / 10;
  }
  for (int i = 0; i < 512; i++) {
    float r = i * 0.25f, d = r - f.ringR, g = f.ring * 7 / (d * d + 7);
    if (f.shock > 0) { d = r - f.shockR; g += f.shock * 14 / (d * d + 14); }
    if (f.core > 0) g += f.core * 26 / (r * r + 26);
    if (g > 4) g = 4;
    T.glow[i] = (uint16_t)(g * 256);
    T.hot[i] = (uint16_t)min(g * g * 110, 1000.0f);  // hot parts turn white
  }
  const bool wave = f.wave > 0, bars = f.bars > 0;
  int waveTop = 160;
  if (wave) {
    for (int i = 0; i < 256; i++) {
      float q = i * 0.25f;
      T.fall[i] = (uint8_t)(f.wave * 0.85f * 255 * 30 / (q * q + 30));
      T.crest[i] = (uint8_t)(f.wave * 0.85f * 255 * 3 / (q * q + 3));  // sharp crest, soft fall
    }
    for (int k = 0; k < 3; k++)
      for (int x = 0; x < 128; x++)
        T.wy[k][x] = (int16_t)(4 * (f.waveY + k * 4 + f.waveAmp * (sinf(x * 0.035f + f.t * (1.1f + k * 0.35f) + k * 2.0f) + 0.45f * sinf(x * 0.08f - f.t * 1.7f + k))));
    waveTop = (int)(f.waveY - 2 * f.waveAmp - 10);
  }
  float bh[16];
  for (int i = 0; bars && i < 16; i++) bh[i] = f.bars * (12 + 24 * (1 + sinf(f.t * 5.1f + i * 0.9f) * sinf(f.t * 3.3f + i * 1.7f)));
  int sparks = 0;
  if (f.spark > 0 && f.spark < 1)  // particles spiral into the centre
    for (int i = 0; i < 44; i++) {
      float q = clamp01(f.spark * 1.5f - (i % 11) * 0.05f);
      if (q <= 0 || q >= 1) continue;
      for (int k = 0; k < 4; k++) {  // short fading trail
        float u = clamp01(q - k * 0.02f), a = i * 2.4f + u * u * 4, rr = (70 + (i * 7) % 40) * (1 - u * u);
        int v = (int)(255 * f.master * clamp01(q * 4) * (1 - k * 0.24f));
        T.spark[sparks++] = {(int16_t)(64 + rr * cosf(a)), (int16_t)(58 + rr * sinf(a)), (i & 1) ? fxCol(v, v, v) : fxCol(v * acR / 255, v * acG / 255, v * acB / 255)};
      }
    }
  const int ca = (int)(cosf(f.rot) * 256), sa = (int)(sinf(f.rot) * 256), master = (int)(f.master * 256);

  for (int by = 0; by < 160; by += 16) {
    uint16_t* p = (uint16_t*)sprF.getPointer();
    for (int y = by; y < by + 16; y++) {
      const int dy = y - 58;
      const int ln = (int)(f.line * 1024 / (dy * dy + 4));  // 256 = full
      uint16_t dist[65];
      for (int x = 0, r = abs(dy) * 4; x <= 64; x++) {  // square root by counting up, no maths library
        const int t = 16 * (x * x + dy * dy);
        while ((r + 1) * (r + 1) <= t) r++;
        dist[x] = r;
      }
      int lit[16], tip[16];
      const bool barRow = bars && y < 104;
      if (barRow)
        for (int b = 0; b < 16; b++) {  // bars of light standing on a mirror
          float up = 76 - y, l = 0;
          if (up >= 0) l = up < bh[b] ? 0.45f + 0.55f * up / (bh[b] + 1) : 0.9f * 5 / ((up - bh[b]) * (up - bh[b]) + 5);
          else if (-up < bh[b]) l = 0.32f * (1 + up / 28);
          lit[b] = l > 0 ? (int)(l * clamp01(f.bars * 3) * 256) : 0;
          tip[b] = (up > bh[b] - 3 && up < bh[b] + 1) ? (int)(110 * f.bars) : 0;
        }
      const uint8_t* bay = BAYER + (y & 3) * 4;
      for (int x = 0; x < 128; x++) {
        const int dx = x - 64, ax = abs(dx), r = dist[ax], g = T.glow[r];
        int R = T.hot[r], G = R, B = R;
        if (g > 1) {
          const int h = 128 + (((dx * ca + dy * sa) * (int)T.inv[r]) >> 16);  // colour runs around the ring
          R += (g * (c1[0] * 256 + dc[0] * h)) >> 16; G += (g * (c1[1] * 256 + dc[1] * h)) >> 16; B += (g * (c1[2] * 256 + dc[2] * h)) >> 16;
        }
        if (ln > 2) { const int l = (ln * (66 - ax) * 993) >> 16; R += (l * lc[0]) >> 8; G += (l * lc[1]) >> 8; B += (l * lc[2]) >> 8; }
        if (wave && y > waveTop)
          for (int k = 0; k < 3; k++) {
            const int q = y * 4 - T.wy[k][x];
            const int a = q > 255 || q < -255 ? 0 : q > 0 ? T.fall[q] : T.crest[-q];
            R += (a * rib[k][0]) >> 8; G += (a * rib[k][1]) >> 8; B += (a * rib[k][2]) >> 8;
          }
        if (barRow && T.barOf[x] != 255) {
          const int b = T.barOf[x] & 15, l = (T.barOf[x] & 16) ? lit[b] >> 2 : lit[b];
          if (l > 0) { R += ((l * (c1[0] * 15 + dc[0] * b)) / 15 >> 8) + tip[b]; G += ((l * (c1[1] * 15 + dc[1] * b)) / 15 >> 8) + tip[b]; B += ((l * (c1[2] * 15 + dc[2] * b)) / 15 >> 8) + tip[b]; }
        }
        if (f.icon > 0 && r < 96) {  // anti-aliased symbol
          float c;
          if (f.power) {
            c = (dy < 0 && ax < 5) ? 0 : 2 - fabsf(r * 0.25f - 12);
            float bar = min(2.0f - ax, 7.5f - abs(dy + 10));
            if (bar > c) c = bar;
          } else c = min(dx + 9.0f, (15 - dx) * 0.5f - abs(dy) * 0.866f);
          const int v = (int)(clamp01(c) * f.icon * 255);
          R += v; G += v; B += v;
        }
        const int dt = bay[x & 3];
        const uint16_t c = fxCol(((R * master) >> 8) + dt, ((G * master) >> 8) + (dt >> 1), ((B * master) >> 8) + dt);
        *p++ = (c >> 8) | (c << 8);
      }
    }
    for (int i = 0; i < sparks; i++) sprF.drawPixel(T.spark[i].x, T.spark[i].y - by, T.spark[i].c);
    if (f.text > 0 && by >= 96) {  // letters rise and light up one after another
      int n = strlen(f.title), x = 64 - sprF.textWidth(f.title, 4) / 2;
      sprF.setTextDatum(TL_DATUM);
      for (int i = 0; i < n; i++) {
        char ch[2] = {f.title[i], 0};
        float a = clamp01(f.text * 2 - (float)i / n);
        float glint = clamp01(1 - fabsf(f.text * 2 - (float)i / n - 0.8f) * 3);
        int v = (int)((a * 215 + 40 * glint) * f.master);
        if (v > 8) { sprF.setTextColor(fxCol(v, v, v)); sprF.drawString(ch, x, 107 + (int)((1 - a) * 9) - by, 4); }
        x += sprF.textWidth(ch, 4);
      }
    }
    if (f.sub > 0 && by >= 128) {
      int v = (int)(190 * f.sub * f.master);
      if (v > 8) { sprF.setTextColor(fxCol(v, v, v)); sprF.setTextDatum(TC_DATUM); sprF.drawString(f.subtitle, 64, 132 - by, 1); }
    }
    sprF.pushSprite(0, by);
  }
}

// Without RAM for the light renderer: a line opens and the title appears
static void fxSimple(void (*scene)(float, Fx&)) {
  Fx f;
  memset(&f, 0, sizeof f);
  scene(1.0f, f);
  tft.fillScreen(C_BG);
  for (int w = 4; w <= 100; w += 4) { tft.fillRect(64 - w / 2, 84, w, 2, C_IPOD); delay(12); }
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(C_FG, C_BG);
  tft.drawString(f.title, 64, 54, 4);
  tft.setTextColor(C_GRAY, C_BG);
  tft.drawString(f.subtitle, 64, 94, 1);
  tft.setTextDatum(TL_DATUM);
  delay(1200);
  tft.fillScreen(C_BG);
}

static bool anyKey();

// Timed by the clock, so it lasts equally long at any frame rate
static void fxPlay(void (*scene)(float, Fx&), float len, bool canSkip) {
  // Nothing plays at power on and off: the empty music buffer then holds the tables, which saves 6 KB of heap
  const bool borrow = paused && !decActive && !trackLoading && fadeQ16 == 0 && rbN * sizeof(Fr) >= sizeof(FxTab);
  fx = borrow ? (FxTab*)rb : (FxTab*)malloc(sizeof(FxTab));
  if (!fx || !sprF.createSprite(128, 16)) {
    Serial.printf("[ANIM] low RAM, maxBlk=%u\n", (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    if (!borrow) free(fx);
    fx = nullptr;
    fxSimple(scene);
    return;
  }
  for (int i = 0; i < 512; i++) fx->inv[i] = (uint16_t)(32768 / (i * 0.25f + 1));
  for (int x = 0; x < 128; x++) fx->barOf[x] = x < 8 || x >= 120 ? 255 : (x - 8) / 7 + ((x - 8) % 7 == 0 || (x - 8) % 7 == 6 ? 16 : 0);
  uint32_t t0 = millis();
  int frames = 0, held = -1;  // -1 = a key is still down from before
  float t;
  while ((t = (millis() - t0) / 1000.0f) < len) {
    Fx f;
    memset(&f, 0, sizeof f);
    f.t = t; f.master = 1; f.waveY = 146; f.waveAmp = 6;
    scene(t, f);
    fxFrame(f);
    frames++;
    delay(1);
    if (!canSkip) continue;
    if (!anyKey()) held = 0;
    else if (held >= 0 && ++held >= 2) break;  // two frames in a row, so a spike does not count
  }
  sprF.deleteSprite();
  if (borrow) flushReq = true;  // the buffer holds no music now
  else free(fx);
  fx = nullptr;
  Serial.printf("[ANIM] %d fps\n", (int)(frames / max(0.1f, (millis() - t0) / 1000.0f)));
  tft.fillScreen(C_BG);
  for (t0 = millis(); held > 0 && anyKey() && millis() - t0 < 1500;) delay(10);  // the skipping key does nothing else
}

// Sparks gather, burst into a ring of light, logo and title appear, ring flies past the viewer
static void introScene(float t, Fx& f) {
  f.spark = t / 1.1f;
  f.core = 1.6f * ease(0.3f, 1.0f, t) * (1 - ease(1.05f, 1.5f, t));
  f.line = 1.2f * ease(0.85f, 1.05f, t) * (1 - ease(1.1f, 2.0f, t));
  if (t > 1.05f) {
    f.shockR = (t - 1.05f) * 130; f.shock = 0.8f * (1 - ease(1.05f, 1.9f, t));
    float o = ease(1.05f, 1.6f, t), out = ease(4.1f, 4.8f, t);
    f.ringR = 34 * o + 5 * sinf(clamp01((t - 1.4f) / 0.6f) * 3.1416f) + 120 * out * out;
    f.ring = o * (0.9f + 0.12f * sinf(t * 5));
  }
  f.rot = t * 2.4f;
  f.icon = ease(1.6f, 2.1f, t) * (1 - ease(4.0f, 4.3f, t));
  if (t > 2.2f && t < 4.1f) {  // calm pulses while the title shows
    float q = fmodf(t - 2.2f, 0.95f) / 0.95f;
    f.shockR = 36 + q * 46; f.shock = 0.35f * (1 - q);
  }
  f.wave = ease(1.5f, 2.7f, t);
  f.text = clamp01((t - 1.9f) / 1.3f);
  f.sub = ease(2.8f, 3.3f, t);
  f.master = 1 - ease(4.3f, 4.9f, t);
  f.title = BOOT_NAMES[bootName]; f.subtitle = "Bluetooth audio";
}

// A line of light opens, a glowing spectrum rises from it and dances over its reflection
static void introBars(float t, Fx& f) {
  f.line = 0;
  f.bars = ease(0.5f, 1.5f, t) * (1 - ease(4.0f, 4.5f, t));
  f.core = 1.3f * ease(0, 0.4f, t) * (1 - ease(0.4f, 0.9f, t));
  f.shockR = t > 0.4f ? (t - 0.4f) * 110 : 0; f.shock = t > 0.4f ? 0.7f * (1 - ease(0.4f, 1.3f, t)) : 0;
  f.wave = 0.7f * ease(1.2f, 2.2f, t);
  f.text = clamp01((t - 1.6f) / 1.3f);
  f.sub = ease(2.5f, 3.0f, t);
  f.master = 1 - ease(4.3f, 4.9f, t);
  f.title = BOOT_NAMES[bootName]; f.subtitle = "Bluetooth audio";
}

// Silk ribbons swell across the screen, then settle under the title
static void introWave(float t, Fx& f) {
  float calm = ease(1.7f, 2.8f, t);
  f.wave = ease(0, 0.8f, t);
  f.waveY = 60 + 6 * calm;
  f.waveAmp = 2 + 26 * ease(0.2f, 1.5f, t) - 12 * calm;
  f.spark = t / 1.6f;
  f.text = clamp01((t - 1.7f) / 1.3f);
  f.sub = ease(2.6f, 3.1f, t);
  f.master = 1 - ease(4.3f, 4.9f, t);
  f.title = BOOT_NAMES[bootName]; f.subtitle = "Bluetooth audio";
}

static void playIntro() {
  if (intro == 1) fxPlay(introBars, 4.9f, true);
  else if (intro == 2) fxPlay(introWave, 4.9f, true);
  else fxPlay(introScene, 4.9f, true);
}

// Ring closes in, then everything falls into one point of light
static void outroScene(float t, Fx& f) {
  float in = ease(0, 0.7f, t), fall = ease(1.7f, 2.2f, t);
  f.ringR = (34 + 90 * (1 - in)) * (1 - fall);
  f.ring = in * (1 - ease(2.1f, 2.3f, t));
  f.rot = -t * 2.4f;
  f.icon = ease(0.4f, 0.8f, t) * (1 - ease(1.6f, 1.9f, t));
  f.text = clamp01(t / 0.9f);
  f.sub = ease(0.6f, 1.0f, t);
  f.wave = in * (1 - fall);
  if (t > 1.5f) { f.text *= 1 - fall; f.sub *= 1 - fall; }
  f.spark = (t - 1.3f) / 0.95f;
  f.core = 1.8f * ease(1.9f, 2.2f, t) * (1 - ease(2.3f, 2.8f, t));
  f.line = 1.5f * ease(2.0f, 2.2f, t) * (1 - ease(2.25f, 2.75f, t));
  f.power = true;
  f.title = "Goodbye"; f.subtitle = "Press SET to wake";
}

static void playShutdownAnim() {
  saveResume();
  paused = true;
  stopAndWait();
  if (btConn) { a2dp.disconnect(); btConn = false; delay(400); }
  saveSettings();
  fxPlay(outroScene, 2.9f, false);
  C_BG = TFT_BLACK;  // the screen sleeps black in both modes
  clearFullGram();
  tft.writecommand(0x10);
  uint32_t t0 = millis();
  while (digitalRead(39) == LOW && millis() - t0 < 3000) delay(10);  // avoid instant re-wake
  delay(100);
  esp_sleep_enable_ext0_wakeup(GPIO_NUM_39, 0);
  esp_deep_sleep_start();
}

// ===================== BLUETOOTH =====================
static void saveBtDevices() {
  prefs.putInt("btN", savedDevN);
  prefs.putInt("btAct", activeDevIdx);
  if (savedDevN > 0) prefs.putBytes("btDevs", savedDevs, savedDevN * sizeof(BtDev));
  else prefs.remove("btDevs");
}

static void loadBtDevices() {
  savedDevN = prefs.getInt("btN", 0);
  if (savedDevN < 0 || savedDevN > MAX_BT_SAVED) savedDevN = 0;
  if (savedDevN > 0) {
    size_t got = prefs.getBytes("btDevs", savedDevs, savedDevN * sizeof(BtDev));
    if (got != (size_t)(savedDevN * sizeof(BtDev))) savedDevN = 0;
  }
  activeDevIdx = prefs.getInt("btAct", 0);
  if (savedDevN == 0) {
    memset(&savedDevs[0], 0, sizeof(BtDev));
    strncpy(savedDevs[0].name, DEFAULT_BT_NAME, sizeof(savedDevs[0].name) - 1);
    savedDevN = 1;
    activeDevIdx = 0;
    saveBtDevices();
  }
  if (activeDevIdx < 0 || activeDevIdx >= savedDevN) activeDevIdx = 0;
  strncpy(activeBtName, savedDevs[activeDevIdx].name, sizeof(activeBtName) - 1);
  activeBtName[sizeof(activeBtName) - 1] = 0;
}

static int addOrUpdateBtDevice(const char* devName, const uint8_t* mac, bool hasMac) {
  for (int i = 0; i < savedDevN; i++) {
    bool macMatch = (hasMac && savedDevs[i].hasMac && memcmp(savedDevs[i].mac, mac, 6) == 0);
    bool nameMatch = (devName[0] != 0 && strcasecmp(savedDevs[i].name, devName) == 0);
    if (macMatch || nameMatch) {
      if (devName[0]) { strncpy(savedDevs[i].name, devName, sizeof(savedDevs[i].name) - 1); savedDevs[i].name[sizeof(savedDevs[i].name) - 1] = 0; }
      if (hasMac) { memcpy(savedDevs[i].mac, mac, 6); savedDevs[i].hasMac = true; }
      saveBtDevices();
      return i;
    }
  }
  int slot = (savedDevN < MAX_BT_SAVED) ? savedDevN++ : (MAX_BT_SAVED - 1);
  memset(&savedDevs[slot], 0, sizeof(BtDev));
  strncpy(savedDevs[slot].name, devName[0] ? devName : "BT Audio", sizeof(savedDevs[slot].name) - 1);
  if (hasMac) { memcpy(savedDevs[slot].mac, mac, 6); savedDevs[slot].hasMac = true; }
  saveBtDevices();
  return slot;
}

static void removeBtDevice(int idx) {
  if (idx < 0 || idx >= savedDevN) return;
  for (int i = idx; i < savedDevN - 1; i++) savedDevs[i] = savedDevs[i + 1];
  savedDevN--;
  if (activeDevIdx == idx) {
    if (btConn) { a2dp.disconnect(); btConn = false; }
    activeDevIdx = (savedDevN > 0) ? 0 : -1;
  } else if (activeDevIdx > idx) activeDevIdx--;
  if (activeDevIdx >= 0 && activeDevIdx < savedDevN) {
    strncpy(activeBtName, savedDevs[activeDevIdx].name, sizeof(activeBtName) - 1);
    activeBtName[sizeof(activeBtName) - 1] = 0;
  } else strcpy(activeBtName, "No BT Device");
  saveBtDevices();
}

static void connectToSavedBt(int idx) {
  if (idx < 0 || idx >= savedDevN) return;
  activeDevIdx = idx;
  strncpy(activeBtName, savedDevs[idx].name, sizeof(activeBtName) - 1);
  activeBtName[sizeof(activeBtName) - 1] = 0;
  saveBtDevices();
  Serial.printf("[BT] Connecting to %s (mac=%d)\n", activeBtName, savedDevs[idx].hasMac);
  if (btConn || a2dp.busy()) { a2dp.disconnect(); btConn = false; }
  btScanView = false;
  btTries = 0;
  btNext = millis() + 300;
}

// Keeps trying until connected. Calling the saved address takes about 1 s when the buds are on,
// a search takes 5 s or more, so the search is only every 4th try (or when there is no address yet).
static void btPump() {
  uint32_t now = millis();
  if (!btUp || btConn || btScanning || btScanView || a2dp.busy() || (int32_t)(now - btNext) < 0) return;
  if (activeDevIdx < 0 || activeDevIdx >= savedDevN) return;
  if (a2dp.is_discovery_active()) { esp_bt_gap_cancel_discovery(); btNext = now + 200; return; }
  BtDev& d = savedDevs[activeDevIdx];
  if (d.hasMac && ++btTries % 4) { a2dp.dial(d.mac); btNext = now + 1000; }
  else { esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 5, 0); btNext = now + 7000; }
}

// Runs in the Bluedroid task: no NVS, no shared edits here, only queue for loop()
static bool btSsidCallback(const char* ssid, esp_bd_addr_t address, int rssi) {
  if (btScanning) {
    if (ssid && ssid[0]) {
      int n = foundDevN;
      for (int i = 0; i < n; i++) if (memcmp(foundDevs[i].mac, address, 6) == 0) return false;
      if (n < MAX_BT_FOUND) {
        strncpy(foundDevs[n].name, ssid, sizeof(foundDevs[n].name) - 1);
        foundDevs[n].name[sizeof(foundDevs[n].name) - 1] = 0;
        memcpy(foundDevs[n].mac, address, 6);
        foundDevs[n].hasMac = true;
        foundDevN = n + 1;
      }
    }
    return false;
  }
  if (activeDevIdx >= 0 && activeDevIdx < savedDevN) {
    const BtDev& d = savedDevs[activeDevIdx];
    bool hit = (d.hasMac && memcmp(d.mac, address, 6) == 0) || (ssid && strcasecmp(ssid, d.name) == 0);
    if (hit) {
      if (ssid && ssid[0] && !pendFlag) {
        portENTER_CRITICAL(&mux);
        strncpy(pendName, ssid, sizeof(pendName) - 1);
        pendName[sizeof(pendName) - 1] = 0;
        memcpy(pendMac, address, 6);
        pendFlag = true;
        portEXIT_CRITICAL(&mux);
      }
      return true;
    }
  }
  return false;
}

static void onBtAudioState(esp_a2d_audio_state_t state, void*) {
  btAudioState = (int)state;
  Serial.printf("[BT] Stream %s\n", streaming() ? "started" : "stopped");
}

static void onBtConnState(esp_a2d_connection_state_t state, void*) {
  Serial.printf("[BT] ConnState -> %d (2=CONNECTED)\n", (int)state);
  bool was = btConn;
  if (state == ESP_A2D_CONNECTION_STATE_CONNECTED) connAt = millis();
  btConn = (state == ESP_A2D_CONNECTION_STATE_CONNECTED);
  if (btConn) {
    a2dp.set_volume(127);
    if (a2dp.is_discovery_active()) esp_bt_gap_cancel_discovery();
  } else {
    btAudioState = -1;
    if (was) { btTries = 0; btNext = millis() + 300; }
  }
  dStatus = dIcons = true;
}

// ===================== HELPERS =====================
static void saveSettings() {
  prefs.putInt("vol", vol);
  prefs.putBool("shuf", shuffleOn);
  prefs.putInt("rep", repeatMode);
  prefs.putBool("light", lightMode);
  prefs.putInt("theme", theme);
  prefs.putInt("bname", bootName);
  prefs.putInt("intro", intro);
  prefs.putInt("eq", eqSel);
  prefs.putInt("lag", lyLag);
  prefs.putInt("vis", visual);
  prefs.putInt("wipe", wipeStyle);
}

static void setGain() { gainQ15 = (vol * vol * 32768) / 10000; }

static uint32_t fnv(const char* s) {
  uint32_t h = 2166136261u;
  while (*s) { char c = *s++; if (c >= 'A' && c <= 'Z') c += 32; h ^= (uint8_t)c; h *= 16777619u; }
  return h;
}

static void stripExt(const char* in, char* out, size_t n) {
  strncpy(out, in, n - 1);
  out[n - 1] = 0;
  size_t l = strlen(out);
  if (l > 4 && !strcasecmp(out + l - 4, ".mp3")) out[l - 4] = 0;
}

static bool isLiked(int i) {
  if (i < 0 || i >= trackCount) return false;
  uint32_t h = fnv(names[i]);
  for (int k = 0; k < likedN; k++) if (likedH[k] == h) return true;
  return false;
}
static void saveLiked() { prefs.putBytes("liked", likedH, likedN * 4); }
static void toggleLike(int i) {
  if (i < 0 || i >= trackCount) return;
  uint32_t h = fnv(names[i]);
  for (int k = 0; k < likedN; k++) if (likedH[k] == h) { likedH[k] = likedH[--likedN]; saveLiked(); return; }
  if (likedN < 64) { likedH[likedN++] = h; saveLiked(); }
}

static int cmpName(const void* a, const void* b) { return strcasecmp((const char*)a, (const char*)b); }

static void scanFolder(const char* dirPath) {
  File dir = SD.open(dirPath);
  if (!dir || !dir.isDirectory()) return;
  while (true) {
    File e = dir.openNextFile();
    if (!e) break;
    if (!e.isDirectory()) {
      const char* n = e.name();
      if (*n == '/') { const char* s = strrchr(n, '/'); n = s + 1; }
      size_t l = strlen(n);
      if (l > 4 && n[0] != '.' && !strcasecmp(n + l - 4, ".mp3") && trackCount < nameCap) {
        int w = !strcmp(dirPath, "/") ? snprintf(names[trackCount], NAME_LEN, "%s", n)
                                      : snprintf(names[trackCount], NAME_LEN, "music/%s", n);
        if (w > 0 && w < NAME_LEN) trackCount++;
      }
    }
    e.close();
  }
  dir.close();
}

// The list is made in full size and then cut to the songs found, the rest goes back to Bluetooth.
// Only called while the decoder is stopped
static void scanLibrary() {
  trackCount = 0;
  free(names);
  nameCap = sdReady ? MAX_TRACKS : 1;
  while (!(names = (char (*)[NAME_LEN])malloc(nameCap * NAME_LEN)) && nameCap > 1) nameCap /= 2;
  if (!names) { nameCap = 0; return; }
  if (sdReady) { scanFolder("/"); scanFolder("/music"); }
  qsort(names, trackCount, NAME_LEN, cmpName);
  const int keep = trackCount > 0 ? trackCount : 1;
  void* cutDown = realloc(names, keep * NAME_LEN);
  if (cutDown) { names = (char (*)[NAME_LEN])cutDown; nameCap = keep; }
}

// Song file straight from the card. The library class keeps a 4 KB buffer per file, RAM the decoder needs
static volatile uint32_t sdSlow = 0;  // slowest read in ms since the last report
class SdSource : public AudioFileSource {
 public:
  bool open(const char* path) override {
    close();
    char full[NAME_LEN + 8];
    snprintf(full, sizeof full, "/sd%s", path);
    fd = ::open(full, O_RDONLY);
    if (fd < 0) return false;
    size = ::lseek(fd, 0, SEEK_END);
    return seek(0, SEEK_SET);
  }
  uint32_t read(void* data, uint32_t len) override {
    uint32_t t0 = millis();
    int n = fd < 0 ? 0 : ::read(fd, data, len);
    t0 = millis() - t0;
    if (t0 > sdSlow) sdSlow = t0;
    if (n <= 0) return 0;
    pos += n;
    return n;
  }
  bool seek(int32_t p, int dir) override {
    int32_t at = fd < 0 ? -1 : (int32_t)::lseek(fd, p, dir);
    if (at < 0) return false;
    pos = at;
    return true;
  }
  bool close() override { if (fd >= 0) ::close(fd); fd = -1; return true; }
  bool isOpen() override { return fd >= 0; }
  uint32_t getSize() override { return size; }
  uint32_t getPos() override { return pos; }
 private:
  int fd = -1;
  uint32_t size = 0, pos = 0;
};
static SdSource srcFile;

static void skipId3Tag() {
  SdSource& f = srcFile;
  uint8_t hdr[10];
  f.seek(0, SEEK_SET);
  if (f.read(hdr, 10) == 10 && hdr[0] == 'I' && hdr[1] == 'D' && hdr[2] == '3') {
    uint32_t sz = ((uint32_t)(hdr[6] & 0x7F) << 21) | ((uint32_t)(hdr[7] & 0x7F) << 14) |
                  ((uint32_t)(hdr[8] & 0x7F) << 7) | (uint32_t)(hdr[9] & 0x7F);
    uint32_t off = 10 + sz;
    if (hdr[5] & 0x10) off += 10;
    if (off < f.getSize()) { f.seek((int32_t)off, SEEK_SET); return; }
  }
  f.seek(0, SEEK_SET);
}

// ===================== COVER ART (decoded in the decoder task) =====================
// Fits the short side of the picture into the frame, the long side is cut evenly
static bool coverCb(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t* bmp) {
  if (!coverBuf) return true;
  auto at = [](int v, int off) { return constrain((v - off) * COVER / covSide, 0, COVER); };
  for (int j = 0; j < h; j++)
    for (int py = at(y + j, covOffY); py < at(y + j + 1, covOffY); py++)
      for (int i = 0; i < w; i++)
        for (int px = at(x + i, covOffX); px < at(x + i + 1, covOffX); px++) {
          int k = py * COVER + px;
          uint32_t c = bmp[j * w + i], o = coverBuf[k >> 1];
          coverBuf[k >> 1] = (k & 1) ? (o & 0xFFFF) | (c << 16) : (o & 0xFFFF0000) | c;
        }
  return true;
}

static File openAt(const char* path, uint32_t off) {
  File f = SD.open(path);
  if (f && off) f.seek(off);
  return f;
}

// The picture can start anywhere in the file, so art inside an MP3 needs no copy on the card
static bool decodeCover(const char* path, uint32_t off = 0) {
  if (!coverBuf) return false;
  uint16_t w = 0, h = 0;
  if (TJpgDec.getFsJpgSize(&w, &h, openAt(path, off)) != JDR_OK || w == 0 || h == 0) return false;
  uint8_t s = 1;
  if (w >= COVER * 8 && h >= COVER * 8) s = 8;
  else if (w >= COVER * 4 && h >= COVER * 4) s = 4;
  else if (w >= COVER * 2 && h >= COVER * 2) s = 2;
  TJpgDec.setJpgScale(s);
  int dw = w / s, dh = h / s;
  covSide = min(dw, dh);
  covOffX = (dw - covSide) / 2;
  covOffY = (dh - covSide) / 2;
  for (int i = 0; i < COVER * COVER / 2; i++) coverBuf[i] = 0;
  return TJpgDec.drawFsJpg(0, 0, openAt(path, off)) == JDR_OK;
}

static uint32_t ss32(const uint8_t* b) {
  return ((uint32_t)(b[0] & 0x7F) << 21) | ((uint32_t)(b[1] & 0x7F) << 14) | ((uint32_t)(b[2] & 0x7F) << 7) | (uint32_t)(b[3] & 0x7F);
}
static uint32_t be32(const uint8_t* b) {
  return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

// Where the JPEG inside the MP3 starts (ID3v2.3/2.4 APIC frame), 0 = none
static uint32_t embeddedCover() {
  SdSource& f = srcFile;
  uint8_t h[10];
  f.seek(0, SEEK_SET);
  if (f.read(h, 10) != 10 || h[0] != 'I' || h[1] != 'D' || h[2] != '3') return 0;
  uint8_t ver = h[3];
  if (ver < 3) return 0;
  uint32_t end = 10 + ss32(h + 6);
  uint32_t p = 10;
  if (h[5] & 0x40) {
    uint8_t eb[4];
    f.seek(10, SEEK_SET);
    if (f.read(eb, 4) != 4) return 0;
    p = 10 + (ver == 4 ? ss32(eb) : be32(eb) + 4);
  }
  for (int guard = 0; guard < 40 && p + 10 <= end; guard++) {
    f.seek((int32_t)p, SEEK_SET);
    if (f.read(h, 10) != 10 || h[0] == 0) return 0;
    uint32_t sz = (ver == 4) ? ss32(h + 4) : be32(h + 4);
    if (sz == 0 || p + 10 + sz > end) return 0;
    if (!memcmp(h, "APIC", 4)) {
      uint8_t c = 0;
      if (f.read(&c, 1) != 1) return 0;
      uint8_t enc = c;
      char mime[24];
      int mi = 0;
      while (f.read(&c, 1) == 1 && c != 0) { if (mi < 22) mime[mi++] = (char)tolower(c); }
      mime[mi] = 0;
      if (!strstr(mime, "jp")) return 0;
      if (f.read(&c, 1) != 1) return 0;              // picture type
      if (enc == 0 || enc == 3) { while (f.read(&c, 1) == 1 && c != 0) {} }
      else { uint8_t a = 1, b2 = 1; while (f.read(&a, 1) == 1 && f.read(&b2, 1) == 1 && !(a == 0 && b2 == 0)) {} }
      uint32_t imgStart = f.getPos(), frameEnd = p + 10 + sz;
      if (imgStart >= frameEnd) return 0;
      return imgStart;
    }
    p += 10 + sz;
  }
  return 0;
}

static bool loadCoverFor(const char* path) {
  if (!coverBuf) return false;
  char jp[NAME_LEN + 12];
  snprintf(jp, sizeof jp, "%s", path);
  size_t l = strlen(jp);
  if (l > 4 && !strcasecmp(jp + l - 4, ".mp3")) {
    strcpy(jp + l - 4, ".jpg");
    if (SD.exists(jp) && decodeCover(jp)) return true;
  }
  snprintf(jp, sizeof jp, "%s", path);
  char* sl = strrchr(jp, '/');
  if (sl) {
    strcpy(sl + 1, "cover.jpg");
    if (SD.exists(jp) && decodeCover(jp)) return true;
  }
  if (!srcFile.open(path)) return false;
  uint32_t at = embeddedCover();
  srcFile.close();
  return at && decodeCover(path, at);
}

// ===================== LYRICS (.lrc next to the mp3) =====================
static void lyClear() {
  LyLock lock;
  lyN = 0; lyPoolUsed = 0; lyTimed = false; lyBad = false; lyReady = true;
  lyVer = lyVer + 1;
}

static void lyAdd(uint32_t t, const char* txt) {
  if (lyN >= LY_MAX) { lyCut = true; return; }
  int n = strlen(txt);
  if (n > LY_TXT) n = LY_TXT;
  if (lyPoolUsed + n + 1 > LY_POOL) { lyCut = true; return; }
  lyT[lyN] = t;
  lyOff[lyN] = (uint16_t)lyPoolUsed;
  memcpy(lyPool + lyPoolUsed, txt, n);
  lyPool[lyPoolUsed + n] = 0;
  lyPoolUsed += n + 1;
  lyN = lyN + 1;
}

// Next character of UTF-8 text. Bytes that are not UTF-8 are taken as the old Windows encoding
static uint32_t nextChar(const char*& p) {
  uint8_t c = (uint8_t)*p++;
  if (c < 0x80) return c;
  int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC2 ? 1 : 0;
  bool ok = more > 0 && c < 0xF5;
  for (int i = 0; ok && i < more; i++) ok = ((uint8_t)p[i] & 0xC0) == 0x80;  // stops at the end of the text
  if (ok) {
    uint32_t u = c & (0x3F >> more);
    while (more--) u = (u << 6) | ((uint8_t)*p++ & 0x3F);
    return u;
  }
  switch (c) {
    case 0x85: return 0x2026;
    case 0x91: case 0x92: return 0x2019;
    case 0x93: case 0x94: return 0x201D;
    case 0x96: case 0x97: return 0x2013;
  }
  return c;
}

// The display font knows only plain ASCII. "" = leave out, nullptr = a letter the font cannot show
static const char* plainChar(uint32_t u) {
  static const char LATIN[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuytyAaAaAaCcCcCcCcDdDdEeEeEeEeEeGgGgGgGgHhHhIiIiIiIiIiIiJjKkkLlLlLlLlLlNnNnNnnNnOoOoOoOoRrRrRrSsSsSsSsTtTtTtUuUuUuUuUuUuWwYyYZzZzZzs";  // U+00C0 .. U+017F
  static const char LATIN2[] = "AaBbBbBbCcDdDdDdDdDdEeEeEeEeEeFfGgHhHhHhHhHhIiIiKkKkKkLlLlLlLlMmMmMmNnNnNnNnOoOoOoOoPpPpRrRrRrRrSsSsSsSsSsTtTtTtTtUuUuUuUuUuVvVvWwWwWwWwWwXxXxYyZzZzZzhtwyasssssAaAaAaAaAaAaAaAaAaAaAaAaEeEeEeEeEeEeEeEeIiIiOoOoOoOoOoOoOoOoOoOoOoOoUuUuUuUuUuUuUuYyYyYyYyssssss";  // U+1E00 .. U+1EFF
  static char one[2];
  one[0] = 0;
  if (u >= 32 && u < 127) one[0] = (char)u;
  else if (u < 0xA0) return "";
  else if (u >= 0xC0 && u < 0x180) one[0] = LATIN[u - 0xC0];
  else if (u >= 0x1E00 && u < 0x1F00) one[0] = LATIN2[u - 0x1E00];
  else if (u == 0xA0 || u == 0x3000 || (u >= 0x2000 && u <= 0x200A)) return " ";
  else if (u == 0xB4 || u == 0x2032 || (u >= 0x2018 && u <= 0x201B) || u == 0x2BC) return "'";
  else if (u == 0xAB || u == 0xBB || (u >= 0x201C && u <= 0x201F)) return "\"";
  else if ((u >= 0x2010 && u <= 0x2015) || u == 0x2212) return "-";
  else if (u == 0x2026) return "...";
  else if (u < 0xC0 || (u >= 0x300 && u < 0x370) || (u >= 0x2000 && u < 0x2C00) || u >= 0xFE00) return "";  // signs, notes, emoji
  else return nullptr;
  return one;
}

static void lyParseLine(char* s) {
  uint32_t times[6];
  int nt = 0;
  bool meta = false;
  char* p = s;
  while (*p == '[') {
    char* e = strchr(p, ']');
    if (!e) break;
    char* q = p + 1;
    if (!strncasecmp(q, "offset:", 7)) lyShift = constrain(atoi(q + 7), -10000, 10000);
    if (!isdigit((uint8_t)*q)) { meta = true; break; }
    int mm = atoi(q);
    char* c = strchr(q, ':');
    if (!c || c > e) { meta = true; break; }
    int ss = atoi(c + 1);
    uint32_t ms = 0;
    char* d = strpbrk(c + 1, ".:");  // 01:23.45 and 01:23:45
    if (d && d < e) {
      int mul = 100;
      d++;
      while (isdigit((uint8_t)*d) && mul > 0) { ms += (*d - '0') * mul; mul /= 10; d++; }
    }
    if (nt < 6) times[nt++] = (uint32_t)(mm * 60 + ss) * 1000u + ms;
    p = e + 1;
    while (*p == ' ') p++;
  }
  if (meta) return;
  while (*p == ' ') p++;
  char txt[LY_TXT + 1];
  int n = 0;
  const char* t = p;
  while (*t && n < LY_TXT) {
    if (*t == '<' && isdigit((uint8_t)t[1])) {  // time of a single word: <00:12.34>
      const char* e = strchr(t, '>');
      if (e) { t = e + 1; continue; }
    }
    uint32_t u = nextChar(t);
    const char* a = plainChar(u);
    if (!a) { lySkip++; continue; }
    if (u > 32) lyGood++;
    if (*a == ' ' && (n == 0 || txt[n - 1] == ' ')) continue;
    while (*a && n < LY_TXT) txt[n++] = *a++;
  }
  if (*t) {  // too long: end at a whole word
    int k = n;
    while (k > LY_TXT / 2 && txt[k - 1] != ' ') k--;
    if (k > LY_TXT / 2) n = k;
    lyCut = true;
  }
  while (n > 0 && txt[n - 1] == ' ') n--;
  txt[n] = 0;
  if (nt == 0) { if (n > 0) lyAdd(0, txt); }
  else { lyTimed = true; for (int i = 0; i < nt; i++) lyAdd(times[i], txt); }
}

static void loadLyrics(const char* mp3Path) {
  {
    LyLock lock;  // waits until the screen has finished drawing the old lines
    lyReady = false;
    lyN = 0; lyPoolUsed = 0; lyTimed = false;
  }
  lyShift = lyGood = lySkip = 0;
  lyCut = lyBad = false;
  char lp[NAME_LEN + 6];
  snprintf(lp, sizeof lp, "%s", mp3Path);
  size_t l = strlen(lp);
  if (l <= 4 || strcasecmp(lp + l - 4, ".mp3")) { lyClear(); return; }
  strcpy(lp + l - 4, ".lrc");
  if (!SD.exists(lp)) { Serial.printf("[LRC] none: %s\n", lp); lyClear(); return; }
  File f = SD.open(lp);
  if (!f) { lyClear(); return; }
  char line[320];
  int ll = 0;
  auto put = [&](uint32_t c) {
    if (c == '\r' || c == 0) return;
    if (c == '\n') { line[ll] = 0; lyParseLine(line); ll = 0; }
    else if (ll < (int)sizeof(line) - 1) line[ll++] = (char)c;
  };
  // The file may start with a mark that tells its encoding
  int b0 = f.read(), b1 = f.read();
  if ((b0 == 0xFF && b1 == 0xFE) || (b0 == 0xFE && b1 == 0xFF)) {  // Notepad "Unicode": 2 bytes per character
    while (f.available() >= 2) {
      int x = f.read(), y = f.read();
      uint32_t u = b0 == 0xFF ? (uint32_t)(x | y << 8) : (uint32_t)(x << 8 | y);
      if (u < 0x80) put(u);
      else if (u < 0x800) { put(0xC0 | u >> 6); put(0x80 | (u & 0x3F)); }
      else if (u < 0xD800 || u > 0xDFFF) { put(0xE0 | u >> 12); put(0x80 | ((u >> 6) & 0x3F)); put(0x80 | (u & 0x3F)); }
    }
  } else {
    int b2 = (b0 == 0xEF && b1 == 0xBB) ? f.read() : -1;
    if (b2 != 0xBF) { if (b0 >= 0) put(b0); if (b1 >= 0) put(b1); if (b2 >= 0) put(b2); }
    while (f.available()) { int c = f.read(); if (c < 0) break; put(c); }
  }
  if (ll) { line[ll] = 0; lyParseLine(line); }
  f.close();
  if (lySkip > lyGood) { lyN = 0; lyTimed = false; lyBad = true; }  // for example Hindi script: say so instead of showing gaps
  Serial.printf("[LRC] %d lines, timed=%d, offset=%d ms, unknown letters=%d%s\n", (int)lyN, (int)lyTimed, lyShift, lySkip, lyCut ? ", CUT (too long)" : "");
  if (lyTimed) {  // sort by time (insertion sort)
    for (int i = 1; i < lyN; i++) {
      uint32_t t = lyT[i];
      uint16_t o = lyOff[i];
      int j = i - 1;
      while (j >= 0 && lyT[j] > t) { lyT[j + 1] = lyT[j]; lyOff[j + 1] = lyOff[j]; j--; }
      lyT[j + 1] = t;
      lyOff[j + 1] = o;
    }
  }
  LyLock lock;
  lyReady = true;
  lyVer = lyVer + 1;
}

// ===================== EQUALIZER =====================
// 5 bands: low shelf 100 Hz, peaks at 300 Hz / 1 kHz / 3.5 kHz, high shelf 10 kHz. Gains in dB.
struct EqPreset { const char* name; int8_t g[5]; };
static const EqPreset EQ_PRESETS[] = {
  {"Flat",      { 0,  0,  0, 0, 0}},
  {"Rock",      { 5,  2, -2, 2, 4}},
  {"Pop",       {-1,  2,  4, 2, 0}},
  {"Hip-Hop",   { 6,  3, -1, 1, 2}},
  {"Electro",   { 5,  0, -2, 2, 5}},
  {"Classical", { 3,  1, -1, 1, 3}},
  {"Jazz",      { 3,  2, -1, 2, 2}},
  {"Acoustic",  { 2,  1,  1, 3, 2}},
  {"Vocal",     {-4, -1,  3, 4, 1}},
  {"Bass+",     { 8,  4,  0, 0, 0}},
  {"Treble+",   { 0,  0,  0, 3, 6}}};
static const int EQ_PRESET_N = sizeof(EQ_PRESETS) / sizeof(EQ_PRESETS[0]);
static const float EQ_HZ[5] = {100, 300, 1000, 3500, 10000};

struct Biquad { float b0, b1, b2, a1, a2, z[2][2]; };
static Biquad eqB[5];
static int eqBands = 0, eqCur = 0;
static float eqPre = 1.0f;

// Decoder task only, so filter coefficients never change in the middle of a sample
static void eqDesign(int p) {
  eqBands = 0;
  int top = 0;
  for (int i = 0; i < 5; i++) {
    int g = EQ_PRESETS[p].g[i];
    if (g > top) top = g;
    if (g == 0) continue;
    float A = powf(10.0f, g / 40.0f), w = 2.0f * (float)M_PI * EQ_HZ[i] / 44100.0f;
    float c = cosf(w), al = sinf(w) / (2.0f * ((i == 0 || i == 4) ? 0.707f : 0.9f));
    float b0, b1, b2, a0, a1, a2;
    if (i == 0 || i == 4) {  // RBJ shelf, the high shelf is the low shelf with cos negated
      float k = (i == 0) ? c : -c, s = (i == 0) ? 1.0f : -1.0f, q = 2.0f * sqrtf(A) * al;
      b0 = A * ((A + 1) - (A - 1) * k + q);
      b1 = s * 2 * A * ((A - 1) - (A + 1) * k);
      b2 = A * ((A + 1) - (A - 1) * k - q);
      a0 = (A + 1) + (A - 1) * k + q;
      a1 = s * -2 * ((A - 1) + (A + 1) * k);
      a2 = (A + 1) + (A - 1) * k - q;
    } else {
      b0 = 1 + al * A; b1 = -2 * c; b2 = 1 - al * A;
      a0 = 1 + al / A; a1 = -2 * c; a2 = 1 - al / A;
    }
    Biquad& q = eqB[eqBands++];
    q.b0 = b0 / a0; q.b1 = b1 / a0; q.b2 = b2 / a0; q.a1 = a1 / a0; q.a2 = a2 / a0;
    memset(q.z, 0, sizeof q.z);
  }
  eqPre = powf(10.0f, -top / 20.0f);  // headroom, so boosted bands do not clip
  eqCur = p;
}

static inline int16_t clip16(float x) {  // rounds, a plain cast would cut towards zero and distort quiet parts
  return x >= 32767.0f ? 32767 : x <= -32768.0f ? -32768 : (int16_t)((int32_t)(x + 32768.5f) - 32768);
}
static inline int16_t eqRun(int16_t in, int ch) {
  float x = in * eqPre;
  for (int i = 0; i < eqBands; i++) {
    Biquad& q = eqB[i];
    float y = q.b0 * x + q.z[ch][0];
    q.z[ch][0] = q.b1 * x - q.a1 * y + q.z[ch][1];
    q.z[ch][1] = q.b2 * x - q.a2 * y;
    x = y;
  }
  return clip16(x);
}

// ===================== RESAMPLER + RING WRITER =====================
class BtOutput : public AudioOutput {
 public:
  bool begin() override { setStep(44100); reset(); return true; }
  bool SetRate(int hz) override { setStep(hz > 0 ? hz : 44100); return true; }
  bool SetChannels(int) override { return true; }
  bool stop() override { return true; }
  void reset() { havePrev = false; frac = 0; }
  bool ConsumeSample(int16_t s[2]) override {
    if (rbN - rbFill() < 8) return false;  // not enough room for worst case; decoder retries
    if (step == 65536) { put(s[0], s[1]); return true; }
    // 4 point cubic (Catmull-Rom) between the two middle samples, much cleaner than a straight line
    if (!havePrev) { for (int i = 0; i < 4; i++) { h[0][i] = s[0]; h[1][i] = s[1]; } havePrev = true; frac = 0; }
    float c[2][4];
    for (int k = 0; k < 2; k++) {
      float* q = h[k];
      q[0] = q[1]; q[1] = q[2]; q[2] = q[3]; q[3] = s[k];
      c[k][0] = q[1];
      c[k][1] = 0.5f * (q[2] - q[0]);
      c[k][2] = q[0] - 2.5f * q[1] + 2.0f * q[2] - 0.5f * q[3];
      c[k][3] = 0.5f * (q[3] - q[0]) + 1.5f * (q[1] - q[2]);
    }
    while (frac < 65536) {
      float t = frac * (1.0f / 65536);
      put(clip16(((c[0][3] * t + c[0][2]) * t + c[0][1]) * t + c[0][0]), clip16(((c[1][3] * t + c[1][2]) * t + c[1][1]) * t + c[1][0]));
      frac += step;
    }
    frac -= 65536;
    return true;
  }
 private:
  uint32_t step = 65536, frac = 0;
  bool havePrev = false;
  float h[2][4];
  void setStep(int hz) { step = (uint32_t)((((uint64_t)hz) << 16) / 44100); }
  inline void put(int16_t l, int16_t r) {
    if (eqBands) { l = eqRun(l, 0); r = eqRun(r, 1); }
    uint32_t w = rbW;
    rb[w & rbMask].l = l;
    rb[w & rbMask].r = r;
    __sync_synchronize();
    rbW = w + 1;
  }
};
static BtOutput btOut;

// Volume with triangular dither: the rounding error becomes faint even noise instead of distortion
static inline int16_t scale16(int32_t s, int32_t g) {
  static uint32_t rnd = 2463534242u;
  if (g >= 32768) return (int16_t)s;  // full volume: bit exact
  rnd ^= rnd << 13; rnd ^= rnd >> 17; rnd ^= rnd << 5;
  int32_t v = (s * g + (int32_t)(rnd & 0x7FFF) - (int32_t)((rnd >> 16) & 0x7FFF) + 16384) >> 15;
  return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}

// A2DP data callback (Bluedroid, core 0): sole owner of rbR, fadeQ16, playedTotal
static int32_t btCb(Frame* d, int32_t len) {
  static int16_t lastL = 0, lastR = 0;
  btCbCalls = btCbCalls + 1;
  if (flushReq) { rbR = rbW; fadeQ16 = 0; primed = false; skipFade = false; lastL = lastR = 0; flushReq = false; }

  uint32_t avail = rbW - rbR;
  if (!primed && avail >= rbN / 2) primed = true;
  bool target = !paused && !skipFade && (primed || !decActive);
  int32_t fd = fadeQ16, g = gainQ15;
  int32_t n = 0;
  if (target || fd > 0) n = (avail < (uint32_t)len) ? (int32_t)avail : len;
  uint32_t rp = rbR;

  for (int32_t i = 0; i < n; i++) {
    if (target) { fd += FSTEP; if (fd > 65536) fd = 65536; }
    else { fd -= FSTEP; if (fd < 0) fd = 0; }
    const Fr& f = rb[(rp + i) & rbMask];
    int32_t sc = (g * (fd >> 1)) >> 15;
    lastL = scale16(f.l, sc); lastR = scale16(f.r, sc);
    d[i].channel1 = lastL; d[i].channel2 = lastR;
  }
  if (n == 0 && !target) fd = 0;
  fadeQ16 = fd;
  rbR = rp + n;
  playedTotal = playedTotal + n;

  if (n < len) {
    if (target && decActive) { primed = false; underruns = underruns + 1; }  // rebuffer before resuming
    for (int32_t i = n; i < len; i++) {  // smooth decay, never a hard cut
      lastL = (int16_t)((lastL * 15) >> 4);
      lastR = (int16_t)((lastR * 15) >> 4);
      d[i].channel1 = lastL; d[i].channel2 = lastR;
    }
  }
  return len;
}

// ===================== DECODER (core 1) =====================
static AudioGeneratorMP3* mp3 = nullptr;

// About 29 KB, one block of 21 KB. Reserved once at power on, later Bluetooth leaves no block that big
static AudioGeneratorMP3* newDecoder() {
  typedef AudioGeneratorMP3 M;
  void *frame = malloc(M::preAllocFrameSize()), *synth = malloc(M::preAllocSynthSize());
  void *stream = malloc(M::preAllocStreamSize()), *buff = malloc(M::preAllocBuffSize());
  if (!frame || !synth || !stream || !buff) return nullptr;
  return new M(buff, M::preAllocBuffSize(), stream, M::preAllocStreamSize(), frame, M::preAllocFrameSize(), synth, M::preAllocSynthSize());
}

static void closeTrack() {
  decActive = false;
  if (mp3 && mp3->isRunning()) mp3->stop();
  if (srcFile.isOpen()) srcFile.close();
}

static void flushRing() {
  uint32_t t0 = millis();
  while (btConn && streaming() && fadeQ16 > 0 && millis() - t0 < 60) vTaskDelay(1);  // let fade-out finish
  flushReq = true;
  t0 = millis();
  while (flushReq && btConn && millis() - t0 < 40) vTaskDelay(1);
  if (flushReq) { rbR = rbW; fadeQ16 = 0; primed = false; flushReq = false; }  // callback not running
  skipFade = false;
}

static void setMeta(const char* t, const char* a) {
  portENTER_CRITICAL(&mux);
  strncpy(metaTitle, t, sizeof(metaTitle) - 1); metaTitle[sizeof(metaTitle) - 1] = 0;
  strncpy(metaArtist, a, sizeof(metaArtist) - 1); metaArtist[sizeof(metaArtist) - 1] = 0;
  metaVer = metaVer + 1;
  portEXIT_CRITICAL(&mux);
}

static void parseFilenameMeta(const char* fname, char* oT, size_t tL, char* oA, size_t aL) {
  char clean[NAME_LEN];
  stripExt(fname, clean, sizeof(clean));
  char* slash = strrchr(clean, '/');
  char* base = slash ? slash + 1 : clean;
  char* dash = strstr(base, " - ");
  if (dash) {
    *dash = 0;
    // files are named "Title - Artist.mp3"
    strncpy(oT, base, tL - 1); oT[tL - 1] = 0;
    strncpy(oA, dash + 3, aL - 1); oA[aL - 1] = 0;
  } else {
    strncpy(oT, base, tL - 1); oT[tL - 1] = 0;
    strncpy(oA, "Unknown Artist", aL - 1); oA[aL - 1] = 0;
  }
}

static void startTrack(int t, bool flush, uint32_t pos, uint32_t ms) {
  closeTrack();
  if (flush) flushRing();
  trackBase = playedTotal + (flush ? 0 : rbFill());  // gapless: new track clock starts after the tail drains
  char path[NAME_LEN + 2];
  snprintf(path, sizeof path, "/%s", names[t]);

  // Cover and lyrics first: the card is mounted for one open file at a time
  coverState = loadCoverFor(path) ? 1 : 2;
  coverVer = coverVer + 1;
  loadLyrics(path);

  if (!srcFile.open(path)) {
    Serial.printf("[MP3] Open failed: %s\n", path);
    trackLoading = false; trackFailed = true; trackEnded = true;
    return;
  }
  skipId3Tag();
  dataStart = srcFile.getPos();
  // Resume: the decoder finds the next MP3 frame by itself after a seek
  if (pos > dataStart && pos < srcFile.getSize() && srcFile.seek(pos, SEEK_SET)) trackBase = trackBase - (uint32_t)((uint64_t)ms * 441 / 10);
  else ms = 0;
  btOut.reset();
  curPos = srcFile.getPos(); curMs = ms;
  curSize = srcFile.getSize();

  if (!mp3->begin(&srcFile, &btOut)) {
    Serial.printf("[MP3] Decode init failed: %s\n", path);
    closeTrack();
    trackLoading = false; trackFailed = true; trackEnded = true;
    return;
  }
  char tt[64], aa[48];
  parseFilenameMeta(names[t], tt, sizeof tt, aa, sizeof aa);
  setMeta(tt, aa);
  trackLoading = false;
  decActive = true;
}

// Music time at the point the decoder has reached, a little ahead of what is heard
static uint32_t decodedMs() {
  int32_t fr = (int32_t)(playedTotal + rbFill() - trackBase);
  return fr > 0 ? (uint32_t)((uint64_t)fr * 10 / 441) : 0;
}
static void notePos(uint32_t pos, uint32_t ms) {  // both together, so a saved position always fits its time
  portENTER_CRITICAL(&mux);
  curPos = pos; curMs = ms;
  portEXIT_CRITICAL(&mux);
}

static uint32_t decWork() {
  if (eqSel != eqCur) eqDesign(eqSel);
  int t = __atomic_exchange_n(&reqTrack, -1, __ATOMIC_SEQ_CST);
  if (t >= 0) { closeTrack(); heldTrack = t; heldFlush = reqFlush; heldPos = reqPos; heldMs = reqMs; }
  if (sdReady && decActive && !btConn) {  // connection lost: continue from here after reconnect
    heldPos = srcFile.getPos(); heldMs = decodedMs();
    closeTrack(); heldTrack = curIdx; heldFlush = true;
  }
  if (heldTrack >= 0) {
    if (sdReady && (!btConn || millis() - connAt < (streaming() ? 600 : 1500))) return 20;  // free heap for Bluedroid first
    int h = heldTrack; heldTrack = -1;
    startTrack(h, heldFlush, heldPos, heldMs);
    return 0;
  }
  if (!mp3 || !decActive || paused) return 10;
  if (rbN - rbFill() < 1200) return 2;  // plenty buffered, let UI and BT breathe
  if (!mp3->loop()) {
    // Over in less than half a second: count it as failed, or a bad card would skip from song to song forever
    if ((int32_t)(playedTotal + rbFill() - trackBase) < 22050) trackFailed = true;
    closeTrack();
    if (reqTrack < 0) trackEnded = true;
    return 0;
  }
  static uint32_t lastPos = 0;
  if (millis() - lastPos > 500 && srcFile.isOpen()) { lastPos = millis(); notePos(srcFile.getPos(), decodedMs()); }
  return 0;
}

static void decoderTask(void*) {
  for (;;) {
    if (stopReq) { vTaskDelay(2); continue; }
    xSemaphoreTake(decMux, portMAX_DELAY);
    uint32_t d = decWork();
    xSemaphoreGive(decMux);
    vTaskDelay(d);
  }
}

static void stopAndWait() {
  stopReq = true;
  if (xSemaphoreTake(decMux, pdMS_TO_TICKS(3000)) == pdTRUE) {
    reqTrack = -1;
    heldTrack = -1;
    closeTrack();
    xSemaphoreGive(decMux);
  }
  stopReq = false;
}

// ===================== PLAYBACK CONTROL =====================
static bool eligible(int i) { return !ctxLiked || isLiked(i); }

static int stepTrack(int cur, int dir, bool autoAdv) {
  if (trackCount == 0) return -1;
  if (autoAdv && repeatMode == 2 && cur >= 0) return cur;
  if (shuffleOn) {
    int cnt = 0, only = -1;
    for (int i = 0; i < trackCount; i++) if (eligible(i)) { cnt++; only = i; }
    if (cnt == 0) return -1;
    if (cnt == 1) return only;
    for (int tries = 0; tries < 300; tries++) { int r = esp_random() % trackCount; if (eligible(r) && r != cur) return r; }
    return only;
  }
  if (cur < 0) { for (int i = 0; i < trackCount; i++) if (eligible(i)) return i; return -1; }
  for (int k = 1; k <= trackCount; k++) {
    int raw = cur + dir * k;
    bool wrapped = (raw < 0 || raw >= trackCount);
    int idx = ((raw % trackCount) + trackCount) % trackCount;
    if (autoAdv && repeatMode == 0 && wrapped && dir > 0) return -1;
    if (eligible(idx)) return idx;
  }
  return -1;
}

static void markNowDirty() { dTitle = true; dCover = true; dIcons = true; dStatus = true; }

static void playIdxF(int i, bool likedCtx, bool flush, uint32_t pos = 0, uint32_t ms = 0) {
  if (i < 0 || i >= trackCount) return;
  ctxLiked = likedCtx;
  curIdx = i;
  parseFilenameMeta(names[i], uiTitle, sizeof uiTitle, uiArtist, sizeof uiArtist);
  strcpy(uiArtist, btConn ? "Loading..." : "Connect BT first");
  coverState = 0;
  lyReady = false;
  notePos(pos, ms);
  resPos = pos; resMs = ms; resDirty = true;
  trackLoading = true;
  paused = false;
  if (flush) skipFade = true;
  reqFlush = flush;
  reqPos = pos; reqMs = ms;
  reqTrack = i;
  markNowDirty();
}
static void playIdx(int i, bool likedCtx) { playIdxF(i, likedCtx, true); }

static uint32_t elapsedMs() {
  if (trackLoading) return resMs;
  int32_t fr = (int32_t)(playedTotal - trackBase);
  return fr > 0 ? (uint32_t)(((uint64_t)fr * 1000ULL) / 44100ULL) : 0;
}
static uint32_t elapsedSec() { return elapsedMs() / 1000; }

// ---- resume ----
struct Resume { uint32_t hash, pos, ms, size, start, liked; };

static void snapResume() {
  if (curIdx >= 0 && decActive && !trackLoading) {
    portENTER_CRITICAL(&mux);
    resPos = curPos; resMs = curMs;
    portEXIT_CRITICAL(&mux);
  }
}

static void saveResume() {
  static Resume last;
  resDirty = false;
  if (curIdx < 0) return;
  snapResume();
  Resume r = {fnv(names[curIdx]), resPos, resMs, curSize, dataStart, ctxLiked};
  if (!memcmp(&r, &last, sizeof r)) return;
  prefs.putBytes("resume2", &r, sizeof r);
  last = r;
}

// Select the song that was playing last, ready for MID
static void restoreLast() {
  curIdx = 0; ctxLiked = false;
  resPos = resMs = 0;
  curPos = curSize = dataStart = 0;
  coverState = 0;
  lyClear();
  if (trackCount == 0) {
    curIdx = -1;
    trackBase = playedTotal;
    strcpy(uiTitle, sdReady ? "No songs" : sdWhy);
    strcpy(uiArtist, sdReady ? "Copy MP3 files to it" : sdHint);
    return;
  }
  Resume r;
  if (prefs.getBytes("resume2", &r, sizeof r) == sizeof r)
    for (int i = 0; i < trackCount; i++) if (fnv(names[i]) == r.hash) {
      curIdx = i; ctxLiked = r.liked;
      curPos = resPos = r.pos; resMs = curMs = r.ms;
      curSize = r.size; dataStart = r.start;
      break;
    }
  trackBase = playedTotal - (uint32_t)((uint64_t)resMs * 441 / 10);
  parseFilenameMeta(names[curIdx], uiTitle, sizeof uiTitle, uiArtist, sizeof uiArtist);
  strcpy(uiArtist, resMs ? "Press MID to resume" : "Press MID to play");
}

static void togglePause() {
  if (trackCount == 0) { toast(sdReady ? "No MP3 files" : sdWhy); return; }
  if (curIdx < 0) { int n = stepTrack(-1, 1, false); if (n >= 0) playIdx(n, ctxLiked); return; }
  if (!decActive && !trackLoading && reqTrack < 0 && heldTrack < 0) { playIdxF(curIdx, ctxLiked, true, resPos, resMs); return; }
  paused = !paused;
  resDirty = true;
  dIcons = true; dStatus = true;
}

static void nextTrack() { int n = stepTrack(curIdx, 1, false); if (n >= 0) playIdx(n, ctxLiked); }
static void prevTrack() {
  if (curIdx >= 0 && elapsedSec() > 3) { playIdx(curIdx, ctxLiked); return; }
  int n = stepTrack(curIdx, -1, false);
  if (n >= 0) playIdx(n, ctxLiked);
}

static void handleTrackEnd() {
  if (!cardAlive()) { cardRemoved(); return; }  // before the position is reset
  resPos = resMs = 0; resDirty = true;
  if (trackFailed) { failCount++; trackFailed = false; } else failCount = 0;
  if (failCount >= trackCount) {
    paused = true;
    metaSeen = metaVer;  // keep the message below
    strcpy(uiArtist, "Cannot play files");
    dTitle = true; dIcons = true; dStatus = true;
    return;
  }
  int n = stepTrack(curIdx, 1, true);
  if (n < 0) { paused = true; dIcons = true; dStatus = true; }
  else playIdxF(n, ctxLiked, false);
}

// ===================== UI DRAWING =====================
static void drawHeart(int x, int y, uint16_t c) {
  tft.fillCircle(x + 3, y + 3, 3, c);
  tft.fillCircle(x + 8, y + 3, 3, c);
  tft.fillTriangle(x, y + 4, x + 11, y + 4, x + 5, y + 10, c);
}
static void drawHeartSmall(int x, int y, uint16_t c) {
  tft.fillCircle(x + 2, y + 2, 2, c);
  tft.fillCircle(x + 5, y + 2, 2, c);
  tft.fillTriangle(x, y + 3, x + 7, y + 3, x + 3, y + 7, c);
}

// blinking "BT.." tag until connected
static bool btBlink = true;
static void drawBtTag() {
  tft.fillRect(94, 1, 34, 11, C_BG);
  tft.setTextDatum(TR_DATUM);
  if (btConn) tft.setTextColor(C_GRAY, C_BG);
  else tft.setTextColor(btBlink ? C_FG : C_DARK, C_BG);
  tft.drawString(btConn ? "BT" : "BT..", 120, 2, 1);
  tft.setTextDatum(TL_DATUM);
}

// Volume: number and a thin line in the status bar for a moment, nothing is covered
static uint32_t volUntil = 0;
static void drawVolume() {
  char b[8];
  snprintf(b, sizeof b, "%d", vol);
  tft.setTextDatum(TR_DATUM);
  tft.setTextColor(C_FG, C_BG);
  tft.fillRect(36, 1, 20, 10, C_BG);
  tft.drawString(b, 56, 2, 1);
  tft.setTextDatum(TL_DATUM);
  int w = (32 * vol) / 100;
  tft.fillRect(60, 5, w, 2, C_IPOD);
  tft.fillRect(60 + w, 5, 32 - w, 2, C_DARK);
}
static void showVolume() { volUntil = millis() + 1300; drawVolume(); }
static void hideVolume() { volUntil = 0; tft.fillRect(36, 1, 58, 10, C_BG); }

static void drawStatusBar(const char* leftLabel) {
  tft.fillRect(0, 0, 128, 12, C_BG);
  tft.drawFastHLine(0, 12, 128, C_DARK);
  tft.setTextDatum(TL_DATUM);
  if (leftLabel) {
    tft.setTextColor(C_FG, C_BG);
    tft.drawString(leftLabel, 8, 2, 1);
  } else {
    if (!paused && curIdx >= 0) tft.fillTriangle(8, 2, 8, 8, 13, 5, C_IPOD);
    else { tft.fillRect(8, 2, 2, 7, C_GRAY); tft.fillRect(12, 2, 2, 7, C_GRAY); }
    if (lyReady && lyN > 0) {  // lines = this song has lyrics
      uint16_t c = scr == S_LYR ? C_IPOD : C_GRAY;
      tft.fillRect(20, 2, 10, 1, c); tft.fillRect(20, 5, 7, 1, c); tft.fillRect(20, 8, 10, 1, c);
    }
    if (volUntil) drawVolume();
  }
  drawBtTag();
}

static void drawNote() {
  tft.fillCircle(CX + 20, CY + 40, 6, C_GRAY);
  tft.fillRect(CX + 24, CY + 14, 3, 27, C_GRAY);
  tft.fillTriangle(CX + 27, CY + 14, CX + 39, CY + 21, CX + 27, CY + 25, C_GRAY);
}


// spectrum bars left and right of the cover, low notes on the left
static const int SB_X[8] = {6, 12, 18, 24, 100, 106, 112, 118};
#define SB_BASE 78
#define SB_MAX 52
static int sideH[8];

// ---- visualizer: replaces the cover, driven by the audio that is about to play ----
enum { V_GLOW, V_BARS, V_MIRROR, V_SCOPE, V_VINYL, V_STARS, V_RIPPLE, V_OFF, VIS_N };
static const char* const VIS_NAMES[VIS_N] = {"Cover", "Bars", "Mirror", "Scope", "Vinyl", "Stars", "Ripple", "Off"};
#define VW 80
#define VH 72
#define VB 8
#define VCOL 4      // palette 4..15 runs from the dark shade to the full accent
static float vLev[VB], vPk[VB];
static int visIdle = 0;

static bool visOn() { return visual != V_GLOW && visual != V_OFF && sprV.created(); }

static void visPalette() {
  if (sprT.created()) {
    const uint16_t c[] = {C_BG, C_FG, C_GRAY, C_SHEET, C_FAINT, C_DARK, C_IPOD, C_FG};
    for (int i = 0; i < 8; i++) sprT.setPaletteColor(i, c[i]);
  }
  if (!sprV.created()) return;
  sprV.setPaletteColor(0, C_BG); sprV.setPaletteColor(1, C_FG);
  sprV.setPaletteColor(2, C_DARK); sprV.setPaletteColor(3, C_GRAY);
  for (int i = 0; i < 12; i++) sprV.setPaletteColor(VCOL + i, mix565(a2R, a2G, a2B, acR, acG, acB, i * 23));
}

static void visInit() {
  sprV.setColorDepth(4);
  if (!sprV.createSprite(VW, VH)) { Serial.println("[VIS] no RAM, using Cover"); return; }
  uint16_t pal[16] = {C_BG, C_FG, C_DARK, C_GRAY};
  sprV.createPalette(pal);
  visPalette();
}

// Goertzel filters on the next 512 frames in the ring, 8 bands, result 0..1
static void readLevels(bool playing) {
  static const float COEF[VB] = {1.99984f, 1.99919f, 1.99625f, 1.98358f, 1.92717f, 1.71397f, 0.96276f, -0.55538f};  // 2cos(2pi f/44100), f = 90 200 430 900 1900 3800 7500 13000
  static const float TILT[VB] = {0, 1, 4, 8, 12, 16, 21, 27};  // dB, music gets quieter towards the treble
  float s1[VB] = {0}, s2[VB] = {0};
  bool live = playing && rbFill() >= 512;
  if (live) {
    uint32_t rp = rbR;
    for (int i = 0; i < 512; i++) {
      const Fr& f = rb[(rp + i) & rbMask];
      float x = ((int)f.l + f.r) * (i < 256 ? i : 512 - i) * (1.0f / 8388608.0f);
      for (int b = 0; b < VB; b++) { float s0 = x + COEF[b] * s1[b] - s2[b]; s2[b] = s1[b]; s1[b] = s0; }
    }
  }
  for (int b = 0; b < VB; b++) {
    float t = 0;
    if (live) {
      float p = s1[b] * s1[b] + s2[b] * s2[b] - COEF[b] * s1[b] * s2[b];
      t = (10.0f * log10f(p + 1e-6f) + TILT[b]) / 42.0f;
    } else if (playing) t = vLev[b];
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    vLev[b] = t > vLev[b] ? t : vLev[b] * 0.8f + t * 0.2f;
    vPk[b] = vLev[b] > vPk[b] ? vLev[b] : vPk[b] - 0.025f;
    if (vPk[b] < 0) vPk[b] = 0;
  }
}

static void drawSideBars(bool playing) {
  readLevels(playing);
  for (int i = 0; i < 8; i++) {
    int nh = 2 + (int)(vLev[i] * (SB_MAX - 2)), x = SB_X[i], oh = sideH[i];
    if (nh > oh) tft.fillRect(x, SB_BASE - nh, 4, nh - oh, C_IPOD);
    else if (nh < oh) tft.fillRect(x, SB_BASE - oh, 4, oh - nh, C_BG);
    sideH[i] = nh;
  }
}

static void drawVisual(bool playing) {
  if (playing) visIdle = 0;
  else if (++visIdle > 30) return;  // settled, stop using SPI
  static float ang = 0;
  static int16_t star[24][3];
  static float ring[5];
  static float slow = 0;
  readLevels(playing);
  float bass = (vLev[0] + vLev[1]) * 0.5f;
  const int cx = VW / 2, cy = VH / 2;
  sprV.fillSprite(0);
  switch (visual) {
    case V_BARS:
      for (int b = 0; b < VB; b++) {
        int h = 2 + (int)(vLev[b] * (VH - 8)), x = b * 10 + 1;
        for (int y = 0; y < h; y += 4) sprV.fillRect(x, VH - 3 - y, 8, 3, VCOL + (y * 11) / VH);
        sprV.fillRect(x, VH - 6 - (int)(vPk[b] * (VH - 8)), 8, 2, 1);
      }
      break;
    case V_MIRROR:
      for (int k = 0; k < VB * 2; k++) {  // bass in the middle
        int b = k < VB ? VB - 1 - k : k - VB, h = 1 + (int)(vLev[b] * (cy - 2));
        sprV.fillRect(k * 5, cy - h, 4, h * 2, VCOL + 11 - b);
      }
      break;
    case V_SCOPE: {
      sprV.drawFastHLine(0, cy, VW, 2);
      if (!playing) break;
      uint32_t rp = rbR;
      auto smp = [&](int i) -> int { const Fr& f = rb[(rp + i) & rbMask]; return ((int)f.l + f.r) / 2; };
      int st = 0;
      while (st < 180 && !(smp(st) < 0 && smp(st + 1) >= 0)) st++;  // start on a rising edge
      int py = cy;
      for (int x = 0; x < VW; x++) {
        int v = smp(st + x * 4);
        int y = cy - (v * (cy - 2)) / 32768;
        if (x) { sprV.drawLine(x - 1, py, x, y, VCOL + 11); sprV.drawLine(x - 1, py + 1, x, y + 1, VCOL + 11); }
        py = y;
      }
      break;
    }
    case V_VINYL: {
      if (playing) ang += 0.16f;
      if (ang > 6.2832f) ang -= 6.2832f;
      sprV.fillCircle(cx, cy, 34, 2);
      for (int r = 18; r <= 32; r += 4) sprV.drawCircle(cx, cy, r, 0);
      for (int s = 0; s < 2; s++)
        for (int k = -2; k <= 2; k++) {  // light reflection turning with the disc
          float a = ang + s * 3.1416f + k * 0.05f;
          sprV.drawLine(cx + (int)(16 * cosf(a)), cy + (int)(16 * sinf(a)), cx + (int)(32 * cosf(a)), cy + (int)(32 * sinf(a)), 3);
        }
      sprV.fillCircle(cx, cy, 11 + (int)(bass * 3), VCOL + (int)(bass * 11));
      sprV.fillCircle(cx + (int)(7 * cosf(ang)), cy + (int)(7 * sinf(ang)), 1, 1);
      sprV.fillCircle(cx, cy, 2, 0);
      sprV.drawLine(76, 3, 70, 30, 1);  // tone arm
      sprV.drawLine(77, 3, 71, 30, 1);
      sprV.drawLine(70, 30, 62, 44, 1);
      sprV.fillCircle(76, 4, 3, 3);
      break;
    }
    case V_STARS:
      for (auto& s : star) {
        if (s[2] <= 8) { s[0] = (int)(esp_random() % 1600) - 800; s[1] = (int)(esp_random() % 1440) - 720; s[2] = 40 + esp_random() % 88; }
        int x = cx + s[0] / s[2], y = cy + s[1] / s[2];
        if (x < 0 || x >= VW || y < 0 || y >= VH) { s[2] = 0; continue; }
        int d = s[2] < 40 ? 2 : 1;
        sprV.fillRect(x, y, d, d, s[2] < 30 ? 1 : VCOL + 11 - (s[2] * 11) / 128);
        if (playing) s[2] -= 1 + (int)(bass * 6);
      }
      break;
    case V_RIPPLE: {
      if (playing && bass > slow + 0.06f) for (float& r : ring) if (r <= 0) { r = 6; slow = bass + 0.1f; break; }  // new ring on a beat
      slow = slow * 0.92f + bass * 0.08f;
      for (float& r : ring) {
        if (r <= 0) continue;
        int c = VCOL + 11 - (int)(r * 11 / 46);
        sprV.drawCircle(cx, cy, (int)r, c);
        sprV.drawCircle(cx, cy, (int)r + 1, c);
        r += 2;
        if (r > 45) r = 0;
      }
      sprV.fillCircle(cx, cy, 3 + (int)(bass * 9), VCOL + (int)(bass * 11));
      break;
    }
  }
  sprV.pushSprite(24, 15);
}

static void coverRow(int r) {
  uint32_t line[COVER / 2];
  for (int i = 0; i < COVER / 2; i++) line[i] = coverBuf[r * (COVER / 2) + i];
  tft.pushImage(CX, CY + r, COVER, 1, (uint16_t*)line);
}

static void drawCover(bool reveal) {
  visIdle = 0;
  if (visOn()) { tft.fillRect(24, 14, 80, 74, C_BG); return; }
  tft.fillRect(31, 14, 66, 74, C_BG);
  if (coverState == 1 && coverBuf) {
    if (reveal) {  // blinds reveal
      for (int pass = 0; pass < 4; pass++) {
        for (int r = pass; r < COVER; r += 4) coverRow(r);
        delay(14);
      }
    } else for (int r = 0; r < COVER; r++) coverRow(r);
  } else {
    tft.fillRoundRect(CX, CY, COVER, COVER, 4, C_SHEET);
    drawNote();
  }
}

static void paintMarq(int y, int w, int h, int font, const char* txt, uint16_t col, Marq& m) {
  int ty = font == 1 ? 2 : 0;
  sprT.fillSprite(P_BG);
  sprT.setTextColor(col);
  sprT.setTextDatum(TL_DATUM);
  sprT.drawString(txt, -m.off, ty, font);
  if (m.w > w) sprT.drawString(txt, -m.off + m.w + 20, ty, font);
  sprT.pushSprite(8, y, 0, 0, w, h);
}
static void paintTitle() { paintMarq(90, TITLE_W, 16, 2, uiTitle, P_FG, mT); }
static void paintArtist() { paintMarq(107, ARTIST_W, 12, 1, uiArtist, P_GRAY, mA); }

static void resetMarq() {
  mT.w = sprT.textWidth(uiTitle, 2); mT.off = 0; mT.hold = millis() + 1200;
  mA.w = sprT.textWidth(uiArtist, 1); mA.off = 0; mA.hold = millis() + 1200;
}

static void drawTitle(bool reset) {
  if (reset) {
    resetMarq();
    for (int k = 3; k >= 1; k--) {  // slide in from the right
      mT.off = -k * 24; mA.off = -k * 24;
      paintTitle();
      paintArtist();
      delay(10);
    }
    mT.off = 0; mA.off = 0;
  }
  paintTitle();
  paintArtist();
}

static bool stepMarq(Marq& m, int sw, uint32_t now) {
  if (m.w <= sw || m.hold > now) return false;
  m.off++;
  if (m.off >= m.w + 20) { m.off = 0; m.hold = now + 1200; }
  return true;
}

static void drawHeartNow() {
  tft.fillRect(110, 91, 16, 16, C_BG);
  if (curIdx >= 0) drawHeart(112, 93, isLiked(curIdx) ? C_IPOD : C_FAINT);
}

static void heartPop() {
  for (int r = 3; r <= 9; r += 3) {
    tft.fillRect(108, 89, 20, 20, C_BG);
    tft.drawCircle(118, 99, r, C_IPOD);
    delay(18);
  }
  tft.fillRect(108, 89, 20, 20, C_BG);
  drawHeartNow();
}

static int lastPx = -1, lastEl = -1, lastRem = -2;
static void fmtT(char* b, int s) { snprintf(b, 8, "%d:%02d", s / 60, s % 60); }

static float progressFrac();
static void drawProgress(bool force) {
  int el = (curIdx >= 0) ? (int)elapsedSec() : 0;
  float p = 0.0f;
  int rem = -1;
  if (curSize > dataStart && curPos >= dataStart && curIdx >= 0) {
    p = progressFrac();  // without the ID3 tag / cover art
    if (p > 0.03f) { int tot = (int)(el / p); rem = max(0, tot - el); }
  }
  if (p > 1.0f) p = 1.0f;
  int px = (int)(112 * p);
  if (force || px != lastPx) {
    if (force || px < lastPx) {
      tft.fillRect(5, 120, 118, 7, C_BG);
      tft.fillRoundRect(8, 121, 112, 4, 2, C_DARK);
    } else if (lastPx > 0) {  // moves on: only the old knob goes
        tft.fillRect(5 + lastPx, 120, 7, 7, C_BG);
        if (lastPx < 112) tft.fillRect(8 + lastPx, 121, min(4, 112 - lastPx), 4, C_DARK);
      }
    if (px > 0) {
      tft.fillRoundRect(8, 121, px, 4, 2, C_IPOD);
      tft.fillCircle(8 + px, 123, 3, C_FG);  // knob
    }
    lastPx = px;
  }
  if (force || el != lastEl || rem != lastRem) {
    char a[8], b[10];
    fmtT(a, el);
    if (rem >= 0) { b[0] = '-'; fmtT(b + 1, rem); } else strcpy(b, "--:--");
    tft.setTextColor(C_GRAY, C_BG);
    tft.setTextPadding(40); tft.setTextDatum(TL_DATUM); tft.drawString(a, 8, 128, 1);
    tft.setTextPadding(44); tft.setTextDatum(TR_DATUM); tft.drawString(b, 120, 128, 1);
    tft.setTextPadding(0);
    tft.setTextDatum(TL_DATUM);
    lastEl = el; lastRem = rem;
  }
}

static void fitText(char* s, int maxW, int font);

static void drawControls() {
  int y = 138;
  tft.fillRect(0, y, 128, 22, C_BG);
  tft.fillTriangle(26, y + 6, 33, y + 1, 33, y + 11, C_GRAY);
  tft.fillTriangle(33, y + 6, 40, y + 1, 40, y + 11, C_GRAY);
  if (!paused && curIdx >= 0) { tft.fillRect(60, y + 1, 3, 10, C_FG); tft.fillRect(66, y + 1, 3, 10, C_FG); }
  else tft.fillTriangle(60, y + 1, 60, y + 11, 70, y + 6, C_FG);
  tft.fillTriangle(88, y + 1, 88, y + 11, 95, y + 6, C_GRAY);
  tft.fillTriangle(95, y + 1, 95, y + 11, 102, y + 6, C_GRAY);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(C_GRAY, C_BG);
  char dev[sizeof(activeBtName) + 2];
  strcpy(dev, btConn ? activeBtName : "Connecting");
  fitText(dev, 92, 1);
  tft.drawString(dev, 64, 156, 1);
  tft.setTextDatum(TL_DATUM);
}

static void drawNowFull() {
  tft.fillScreen(C_BG);
  for (int i = 0; i < 8; i++) sideH[i] = 0;
  coverReveal = false;
  drawStatusBar(nullptr);
  drawCover(false);
  drawTitle(true);
  drawHeartNow();
  drawProgress(true);
  drawControls();
}

static void fitText(char* s, int maxW, int font) {
  if (tft.textWidth(s, font) <= maxW) return;
  char t[NAME_LEN + 8];
  int n = strlen(s);
  while (n > 1) {
    s[--n] = 0;
    snprintf(t, sizeof t, "%s..", s);
    if (tft.textWidth(t, font) <= maxW) { strcpy(s, t); return; }
  }
}

// ---- Lyrics sheet: slides down over the now playing screen ----
#define SHEET_Y 13
#define SHEET_H 147
#define WL_MAX 6
static char wl[WL_MAX][40];
static int wlN = 0, wlFont = 2;

// false = it does not fit into the given number of rows
static bool wrapRows(const char* t, int font, int rows) {
  wlN = 0;
  wlFont = font;
  if (!t || !*t) return true;
  const char* p = t;
  char cur[40];
  cur[0] = 0;
  int cl = 0;
  while (*p && wlN < rows) {
    char word[40];
    int n = 0;
    while (*p == ' ') p++;
    while (*p && *p != ' ' && n < 38) word[n++] = *p++;
    word[n] = 0;
    if (!n) break;
    char trial[80];
    if (cl) snprintf(trial, sizeof trial, "%s %s", cur, word);
    else snprintf(trial, sizeof trial, "%s", word);
    if (strlen(trial) < 39 && tft.textWidth(trial, font) <= 122) { strcpy(cur, trial); cl = strlen(cur); }
    else {
      if (cl) { strcpy(wl[wlN++], cur); }
      if (wlN >= rows) return false;
      strncpy(cur, word, 39); cur[39] = 0;
      cl = strlen(cur);
    }
  }
  if (cl && wlN < rows) { strcpy(wl[wlN++], cur); cl = 0; }
  return !cl && !*p;
}
static void wrapText(const char* t) { if (!wrapRows(t, 2, 4)) wrapRows(t, 1, WL_MAX); }  // long lines in small letters

static const char* lyTx(int i) { return (i >= 0 && i < lyN) ? lyPool + lyOff[i] : ""; }

static int lyIndex() {
  if (!lyReady || lyN == 0) return -1;
  if (!lyTimed) return lySel;
  int32_t ms = (int32_t)elapsedMs() + lyShift - lyLag;
  if (ms < 0) return -1;
  int idx = -1;
  for (int i = 0; i < lyN; i++) { if (lyT[i] <= (uint32_t)ms) idx = i; else break; }
  return idx;
}

// Draws text on the canvas, lines outside of it are skipped. Colours are P_ numbers
static void lyText(TFT_eSprite& g, const char* t, int y, int font, uint16_t col) {
  if (y <= -16 || y >= g.height()) return;
  g.setTextDatum(TC_DATUM);
  g.setTextColor(col);
  g.drawString(t, 64, y, font);
}
static void lyNb(TFT_eSprite& g, int i, int y, uint16_t col) {
  if (i < 0 || i >= lyN) return;
  char b[LY_TXT + 4];
  strncpy(b, lyTx(i), LY_TXT);
  b[LY_TXT] = 0;
  fitText(b, 116, 1);
  lyText(g, b, y, 1, col);
}

static int lastLyPx = -1;
static float progressFrac() {
  if (curIdx < 0) return 0;
  if (curSize > dataStart && curPos >= dataStart) return (float)(curPos - dataStart) / (float)(curSize - dataStart);
  return 0;
}

static void lyBar(TFT_eSPI& g, int y, int px, uint16_t rest, uint16_t done) {
  g.fillRect(8 + px, y, 112 - px, 2, rest);
  g.fillRect(8, y, px, 2, done);
}
static void lyProgress() {
  int px = (int)(112 * min(1.0f, progressFrac()));
  if (px != lastLyPx) { lastLyPx = px; lyBar(tft, SHEET_Y + 134, px, C_DARK, C_IPOD); }
}

// Whole sheet, dy = where its top edge is on the canvas
static void lyDraw(TFT_eSprite& g, int dy) {
  const uint16_t n1 = P_GRAY, n2 = P_FAINT;
  if (!lyReady) lyText(g, "Loading", dy + 60, 2, P_GRAY);
  else if (lyBad) {
    lyText(g, "Can't show", dy + 48, 2, P_FG);
    lyText(g, "Use a .lrc file in", dy + 72, 1, P_GRAY);
    lyText(g, "English letters", dy + 84, 1, P_GRAY);
  } else if (lyN == 0) {
    lyText(g, "No lyrics", dy + 48, 2, P_FG);
    lyText(g, "Add a .lrc file with", dy + 72, 1, P_GRAY);
    lyText(g, "the song's name", dy + 84, 1, P_GRAY);
  } else {
    lyNb(g, lyCur - 2, dy + 8, n2);
    lyNb(g, lyCur - 1, dy + 20, n1);
    lyNb(g, lyCur + 1, dy + 108, n1);
    lyNb(g, lyCur + 2, dy + 120, n2);
    const int lh = wlFont == 2 ? 16 : 11;
    for (int k = 0; k < wlN; k++) lyText(g, wl[k], dy + 36 + (64 - wlN * lh) / 2 + k * lh, wlFont, P_LINE);
  }
  if (dy + 134 < g.height() && dy + 136 > 0) lyBar(g, dy + 134, lastLyPx, P_DARK, P_IPOD);
  if (dy + 141 < g.height() && dy + 143 > 0) g.fillRect(54, dy + 141, 20, 2, n2);  // handle
}

// Shows the lower h lines of the sheet below the status bar, v = brightness of the current line.
// Composed in bands on the canvas, so nothing flickers
static void lyPaint(int h, int v) {
  LyLock lock;
  if (!sprT.created()) return;
  const int s = lightMode ? SHEET_LIGHT : SHEET_DARK, e = lightMode ? FG_LIGHT : 255;
  sprT.setPaletteColor(P_LINE, mix565(s, s, s, e, e, e, v));
  for (int y = 0; y < h; y += 16) {
    sprT.fillSprite(P_SHEET);
    lyDraw(sprT, h - SHEET_H - y);
    sprT.pushSprite(0, SHEET_Y + y, 0, 0, 128, min(16, h - y));
  }
}

static void lyCompose() {  // wrap the current line and note the progress
  LyLock lock;
  lyCur = lyIndex();
  const char* ct = lyCur >= 0 ? lyTx(lyCur) : "";
  wrapText(*ct ? ct : "...");
  lastLyPx = (int)(112 * min(1.0f, progressFrac()));
}

// Song screen, only the lines y .. y + h. The library cuts off everything outside the viewport
static void paintSong(int y, int h) {
  tft.setViewport(0, y, 128, h, false);
  tft.fillRect(0, y, 128, h, C_BG);
  drawCover(false);
  if (visOn()) sprV.pushSprite(24, 15);
  if (visual == V_GLOW) for (int i = 0; i < 8; i++) tft.fillRect(SB_X[i], SB_BASE - sideH[i], 4, sideH[i], C_IPOD);
  drawTitle(false);
  drawHeartNow();
  if (y > 118) drawProgress(true);
  drawControls();
  tft.resetViewport();
  if (y <= 118) drawProgress(y + h > 118);  // in one piece, so the digits never mix two different seconds
}

static int sheetH = 0;  // visible lines of the sheet
static void sheetTo(int h) {
  int was = sheetH;
  if (h == was) return;
  sheetH = h;
  if (h) lyPaint(h, 255);
  if (h < was) paintSong(SHEET_Y + h, was - h);
}

static void slideSheet(int to) {  // from wherever it is: fast start, soft stop
  while (sheetH != to) {
    uint32_t t0 = millis();
    int d = to - sheetH;
    sheetTo(sheetH + d * 2 / 5 + (d > 0 ? 1 : -1));
    while (millis() - t0 < 22) delay(1);
  }
}

// The sheet follows the held key like a finger. Released in the first third it springs back
static bool dragSheet(int to, int pin) {
  const int from = sheetH;
  uint32_t t0 = millis(), t;
  while (digitalRead(pin) == LOW && (t = millis() - t0) < 500) {
    sheetTo(from + (int)((to - from) * ease(0, 500, t)));
    delay(4);
  }
  bool done = abs(sheetH - from) > SHEET_H / 3;
  slideSheet(done ? to : from);
  return done;
}

static void sheetGone() {
  scr = S_NOW;
  coverReveal = false;
  toastUntil = 0;
  dStatus = dIcons = true;
}

static void openLyrics() {
  scr = S_LYR;
  toastUntil = 0;
  lySel = 0;
  lySeen = lyVer;
  lyDirty = false;
  drawStatusBar(nullptr);
  lyCompose();
  sheetH = 0;
  if (!dragSheet(SHEET_H, BTN_DN)) sheetGone();
}

static void closeLyrics(bool drag) {
  resetMarq();  // the song may be another one now
  if (!drag) slideSheet(0);
  else if (!dragSheet(0, BTN_UP)) return;
  sheetGone();
}

// ---- Menu ----
enum { M_NOW, M_LIB, M_LIKED, M_SHUF, M_REP, M_EQ, M_CUST, M_BT, M_SCAN, M_OFF, M_VIS, M_MODE, M_THEME, M_NAME, M_INTRO, M_WIPE, M_LAG };
static const uint8_t PAGE_MAIN[] = {M_NOW, M_LIB, M_LIKED, M_SHUF, M_REP, M_EQ, M_CUST, M_BT, M_SCAN, M_OFF};
static const uint8_t PAGE_CUST[] = {M_VIS, M_MODE, M_THEME, M_NAME, M_INTRO, M_WIPE, M_LAG};
static const int MENU_ROWS = 8;
static int topMenu = 0;
static bool custPage = false;               // the Customization page is open
static int mainSel = 0, mainTop = 0;        // where the main page was left
static int menuN() { return custPage ? sizeof(PAGE_CUST) : sizeof(PAGE_MAIN); }
static int menuItem(int row) { return custPage ? PAGE_CUST[row] : PAGE_MAIN[row]; }
static bool menuOpens(int item) { return item <= M_LIKED || (item >= M_CUST && item <= M_OFF); }  // rows with an arrow, the others change a setting

static void menuLabel(int i, char* b) {
  switch (i) {
    case M_NOW: strcpy(b, "Now Playing"); break;
    case M_LIB: strcpy(b, "Library"); break;
    case M_LIKED: strcpy(b, "Liked Songs"); break;
    case M_CUST: strcpy(b, "Customization"); break;
    case M_SHUF: sprintf(b, "Shuffle: %s", shuffleOn ? "On" : "Off"); break;
    case M_REP: sprintf(b, "Repeat: %s", repeatMode == 0 ? "Off" : repeatMode == 1 ? "All" : "One"); break;
    case M_EQ: sprintf(b, "EQ: %s", EQ_PRESETS[eqSel].name); break;
    case M_LAG: sprintf(b, "Lyric lag: %d", lyLag); break;
    case M_VIS: sprintf(b, "Visual: %s", VIS_NAMES[visual]); break;
    case M_MODE: sprintf(b, "Mode: %s", lightMode ? "Light" : "Dark"); break;
    case M_THEME: sprintf(b, "Theme: %s", THEME_NAMES[theme]); break;
    case M_NAME: sprintf(b, "Name: %s", BOOT_NAMES[bootName]); break;
    case M_INTRO: sprintf(b, "Intro: %s", INTRO_NAMES[intro]); break;
    case M_WIPE: sprintf(b, "Wipe: %s", WIPE_NAMES[wipeStyle]); break;
    case M_BT: strcpy(b, "Bluetooth"); break;
    case M_SCAN: strcpy(b, "Rescan SD"); break;
    default: strcpy(b, "Sleep / Off"); break;
  }
}

static void drawMenuRow(int i, int xoff = 0) {
  if (i < topMenu || i >= topMenu + MENU_ROWS || i >= menuN()) return;
  const int item = menuItem(i);
  int y = 15 + (i - topMenu) * 18;
  bool sel = (i == selMenu);
  tft.fillRect(0, y, 126, 17, C_BG);
  if (sel) tft.fillRoundRect(3 + xoff, y, 122, 17, 4, C_IPOD);
  char b[28];
  menuLabel(item, b);
  tft.setTextColor(sel ? TFT_WHITE : C_FG, sel ? C_IPOD : C_BG);
  tft.setTextDatum(TL_DATUM);
  tft.drawString(b, 8 + xoff, y + 1, 2);
  if (menuOpens(item)) {
    tft.setTextDatum(TR_DATUM);
    tft.drawString(">", 121 + xoff, y + 1, 2);
    tft.setTextDatum(TL_DATUM);
  }
}

static void drawMenu(bool anim) {
  tft.fillScreen(C_BG);
  drawStatusBar(custPage ? "Customization" : BOOT_NAMES[bootName]);
  for (int i = topMenu; i < min(topMenu + MENU_ROWS, menuN()); i++) {
    if (anim) { drawMenuRow(i, 40); delay(6); }  // rows slide in
    drawMenuRow(i);
    if (anim) delay(4);
  }
  tft.fillRect(126, 13, 2, 147, C_BG);  // rows slide in across this column
  if (menuN() > MENU_ROWS) tft.fillRect(126, 15 + (144 * topMenu) / menuN(), 2, (144 * MENU_ROWS) / menuN(), C_GRAY);  // scroll bar
}

static void enterMenu() { scr = S_MENU; wipe(); drawMenu(true); }

static void openCust() { mainSel = selMenu; mainTop = topMenu; custPage = true; selMenu = topMenu = 0; enterMenu(); }
static void closeCust() { custPage = false; selMenu = mainSel; topMenu = mainTop; enterMenu(); }

static void moveMenu(int d) {
  int o = selMenu, oldTop = topMenu;
  selMenu = (selMenu + d + menuN()) % menuN();
  if (selMenu < topMenu) topMenu = selMenu;
  if (selMenu >= topMenu + MENU_ROWS) topMenu = selMenu - MENU_ROWS + 1;
  if (topMenu != oldTop) { drawMenu(false); return; }
  drawMenuRow(o);
  growHL(15 + (selMenu - topMenu) * 18, 17, 3, 122, 4);
  drawMenuRow(selMenu);
}

#define BT_ROWS 7
#define BT_ROW_H 18
#define BT_ROW_Y 16
static int btItemCount() { return btScanView ? foundDevN : (1 + savedDevN); }

static void drawBtRow(int vi) {
  int total = btItemCount();
  if (vi < topBt || vi >= topBt + BT_ROWS || vi >= total) return;
  int y = BT_ROW_Y + (vi - topBt) * BT_ROW_H;
  bool sel = (vi == selBt);
  tft.fillRect(0, y, 128, BT_ROW_H, sel ? C_IPOD : C_BG);
  char disp[40];
  uint16_t txtCol = sel ? TFT_WHITE : C_FG;
  if (!btScanView) {
    if (vi == 0) { strcpy(disp, "+ Add Device"); if (!sel) txtCol = C_IPOD; }
    else {
      int idx = vi - 1;
      strncpy(disp, savedDevs[idx].name, sizeof(disp) - 1);
      disp[sizeof(disp) - 1] = 0;
      if (idx == activeDevIdx) {
        tft.fillCircle(6, y + 9, 2, sel ? TFT_WHITE : (btConn ? C_IPOD : C_GRAY));
        if (!sel && btConn) txtCol = C_IPOD;
      }
    }
  } else {
    strncpy(disp, foundDevs[vi].name, sizeof(disp) - 1);
    disp[sizeof(disp) - 1] = 0;
  }
  fitText(disp, 108, 2);
  tft.setTextColor(txtCol, sel ? C_IPOD : C_BG);
  tft.setTextDatum(TL_DATUM);
  tft.drawString(disp, 12, y + 1, 2);
}

static void drawBtScreen() {
  tft.fillScreen(C_BG);
  drawStatusBar(btScanView ? "Found BT" : "Bluetooth");
  int total = btItemCount();
  if (btScanView && total == 0) {
    tft.setTextColor(C_GRAY, C_BG);
    tft.drawString("No devices found", 10, 55, 2);
    tft.drawString("Put buds in pairing", 10, 76, 1);
    tft.drawString("LFT/SET to go back", 10, 88, 1);
    return;
  }
  for (int i = 0; i < BT_ROWS; i++) drawBtRow(topBt + i);
  tft.fillRect(0, 146, 128, 14, C_BG);
  tft.setTextColor(C_GRAY, C_BG);
  tft.setTextDatum(MC_DATUM);
  tft.drawString(btScanView ? "MID:Pair  LFT:Back" : "MID:Conn  RST:Del", 64, 152, 1);
  tft.setTextDatum(TL_DATUM);
}

static void openBtSaved() {
  btScanView = false; btScanning = false;
  selBt = 0; topBt = 0; scr = S_BT;
  wipe();
  drawBtScreen();
}

static void startBtScan() {
  snapResume();
  paused = true;
  btScanView = true;  // no connect tries from here on
  if (a2dp.is_discovery_active()) { esp_bt_gap_cancel_discovery(); delay(200); }
  stopAndWait();  // free decoder heap so Bluedroid can scan
  if (btConn || a2dp.busy()) { a2dp.disconnect(); btConn = false; delay(300); }
  tft.fillScreen(C_BG);
  drawStatusBar("Scanning");
  tft.setTextColor(C_FG, C_BG);
  tft.setTextDatum(MC_DATUM);
  tft.drawString("Scanning BT...", 64, 65, 2);
  tft.setTextColor(C_GRAY, C_BG);
  tft.drawString("Enable pairing mode", 64, 86, 1);
  foundDevN = 0;
  btScanning = true;
  esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 6, 0);

  // radar rings while the scan runs
  uint32_t ts = millis();
  int fr = 0, edge = lightMode ? 250 : 20;
  while (millis() - ts < 7800) {
    tft.fillRect(32, 92, 64, 64, C_BG);
    for (int k = 0; k < 3; k++) {
      int r = ((fr * 2 + k * 9) % 24) + 3;
      int t = (r * 255) / 26;
      tft.drawCircle(64, 120, r, mix565(acR, acG, acB, edge, edge, edge, t));
    }
    tft.fillCircle(64, 120, 3, C_IPOD);
    char b[20];
    snprintf(b, sizeof b, "%d found", (int)foundDevN);
    tft.setTextColor(C_GRAY, C_BG);
    tft.setTextDatum(MC_DATUM);
    tft.drawString(b, 64, 152, 1);
    fr++;
    delay(60);
  }
  tft.setTextDatum(TL_DATUM);
  esp_bt_gap_cancel_discovery();
  btScanning = false;
  btScanView = true;
  selBt = 0; topBt = 0;
  drawBtScreen();
}

static void moveBt(int d) {
  int total = btItemCount();
  if (total == 0) return;
  int old = selBt, oldTop = topBt;
  selBt = (selBt + d + total) % total;
  if (selBt < topBt) topBt = selBt;
  if (selBt >= topBt + BT_ROWS) topBt = selBt - BT_ROWS + 1;
  if (topBt != oldTop) drawBtScreen();
  else {
    drawBtRow(old);
    growHL(BT_ROW_Y + (selBt - topBt) * BT_ROW_H, BT_ROW_H, 0, 128, 0);
    drawBtRow(selBt);
  }
}

#define ROWS 8
#define ROW_H 18
#define ROW_Y 16
static void buildView() {
  viewN = 0;
  for (int i = 0; i < trackCount; i++) if (!listLiked || isLiked(i)) view[viewN++] = i;
}

static void drawListRow(int vi) {
  if (vi < topList || vi >= topList + ROWS || vi >= viewN) return;
  int y = ROW_Y + (vi - topList) * ROW_H;
  int idx = view[vi];
  bool sel = (vi == selList);
  tft.fillRect(0, y, 128, ROW_H, sel ? C_IPOD : C_BG);
  if (isLiked(idx)) drawHeartSmall(4, y + 5, sel ? TFT_WHITE : C_IPOD);
  char b[NAME_LEN + 8];
  stripExt(names[idx], b, sizeof b);
  char* slash = strrchr(b, '/');
  char* disp = slash ? slash + 1 : b;
  fitText(disp, 102, 2);
  tft.setTextColor(sel ? TFT_WHITE : idx == curIdx ? C_IPOD : C_FG, sel ? C_IPOD : C_BG);
  tft.setTextDatum(TL_DATUM);
  tft.drawString(disp, 14, y + 1, 2);
}

static void drawList() {
  tft.fillScreen(C_BG);
  char hdr[20];
  snprintf(hdr, sizeof(hdr), "%s (%d)", listLiked ? "Liked" : "Library", viewN);
  drawStatusBar(hdr);
  if (viewN == 0) {
    tft.setTextColor(C_GRAY, C_BG);
    tft.drawString(!sdReady ? sdWhy : listLiked ? "No liked songs" : "No MP3 files", 12, 55, 2);
    if (sdReady && listLiked) tft.drawString("Press RST on a song", 10, 78, 1);
    return;
  }
  for (int i = 0; i < ROWS; i++) drawListRow(topList + i);
}

static void openList(bool liked) {
  listLiked = liked;
  buildView();
  selList = 0; topList = 0;
  if (curIdx >= 0) for (int i = 0; i < viewN; i++) if (view[i] == curIdx) { selList = i; break; }
  if (selList >= ROWS) topList = selList - ROWS + 1;
  scr = S_LIST;
  wipe();
  drawList();
}

static void moveList(int d) {
  if (viewN == 0) return;
  int old = selList, oldTop = topList;
  selList = (selList + d + viewN) % viewN;
  if (selList < topList) topList = selList;
  if (selList >= topList + ROWS) topList = selList - ROWS + 1;
  if (topList != oldTop) drawList();
  else {
    drawListRow(old);
    growHL(ROW_Y + (selList - topList) * ROW_H, ROW_H, 0, 128, 0);
    drawListRow(selList);
  }
}

static void showNow() { scr = S_NOW; wipe(); dStatic = true; }

static bool cardAnswers();

// The library only says "failed". Start the card step by step at low speed and name the step that fails
static void sdDiagnose(bool answers) {
  sdWhy = "No SD card"; sdHint = "Insert a card";
  if (!answers) { Serial.println("[SD] No answer: no card, or CS/SCK/MOSI/MISO/3V3 wiring"); return; }
  sdWhy = "SD start error"; sdHint = "Check power, wires";
  uint8_t drv = sdcard_init(SD_CS, &sdSpi, 1000000);
  if (drv == 0xFF) { Serial.println("[SD] Driver has no RAM"); return; }
  uint8_t* b = (uint8_t*)malloc(512);
  if (!b) Serial.println("[SD] No RAM for the check");
  else if (disk_initialize(drv) & STA_NOINIT) Serial.println("[SD] Card answers but does not start: weak 3V3, bad contact or bad card");
  else {
    Serial.printf("[SD] Card starts, type=%d (1=MMC 2=SD 3=SDHC)\n", (int)sdcard_type(drv));
    bool ok = false;
    for (int i = 0; i < 3 && !ok; i++) ok = sd_read_raw(drv, b, 0);
    if (!ok) {
      sdWhy = "SD read error"; sdHint = "Check wires, card";
      Serial.println("[SD] Sector 0 cannot be read: wiring, power or bad card");
    } else {
      const uint8_t part = b[450];
      uint32_t lba = b[454] | (uint32_t)b[455] << 8 | (uint32_t)b[456] << 16 | (uint32_t)b[457] << 24;
      const bool sig = b[510] == 0x55 && b[511] == 0xAA;
      bool boot = sig && (b[0] == 0xEB || b[0] == 0xE9);  // no partition table, the file system starts here
      if (sig && !boot && lba) { ok = sd_read_raw(drv, b, lba); boot = ok && b[510] == 0x55 && b[511] == 0xAA; }
      const bool fat = boot && (!memcmp(b + 82, "FAT32", 5) || !memcmp(b + 54, "FAT1", 4));
      const uint32_t blk = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
      Serial.printf("[SD] partition=0x%02X start=%u system='%.8s' maxBlk=%u\n", part, (unsigned)lba, boot ? (const char*)b + 3 : "?", (unsigned)blk);
      if (!ok) { sdWhy = "SD read error"; sdHint = "Check wires, card"; }
      else if (!fat) { sdWhy = "Not FAT32"; sdHint = "Format it as FAT32"; Serial.println("[SD] Card works but is not FAT32 (exFAT, NTFS or empty)"); }
      else if (blk < 10000) { sdWhy = "Low memory"; sdHint = "Switch off and on"; }
      else { sdWhy = "SD files damaged"; sdHint = "Repair it on a PC"; Serial.println("[SD] FAT found but it cannot be mounted: run a disk check"); }
    }
  }
  free(b);
  sdcard_uninit(drv);
}

static void initSdCard() {
  static const uint32_t SPEEDS[] = {8000000, 4000000, 1000000};  // an MP3 needs 0.3 MHz, slower is safer with loose wires
  SD.end();
  pinMode(SD_CS, OUTPUT);
  digitalWrite(SD_CS, HIGH);
  delay(10);
  sdSpi.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  gpio_pullup_en((gpio_num_t)SD_MISO);  // many modules have no resistor on this line
  sdReady = false;
  bool answers = false;
  for (int i = 0; i < 3 && !answers; i++) { if (i) delay(60); answers = cardAnswers(); }
  Serial.printf("[SD] answer=%d heap=%u maxBlk=%u\n", (int)answers, (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  for (uint32_t hz : SPEEDS) {
    sdReady = SD.begin(SD_CS, sdSpi, hz, "/sd", 1);  // one open file, every further one costs 4 KB
    if (sdReady) { Serial.printf("[SD] Mounted at %u MHz, %u MB\n", (unsigned)(hz / 1000000), (unsigned)(SD.cardSize() >> 20)); return; }
    if (!answers) break;
    delay(20);
  }
  sdDiagnose(answers);
}

static void loadCard() {
  paused = true;
  stopAndWait();
  trackEnded = trackFailed = false;
  failCount = 0;
  initSdCard();
  scanLibrary();
  if (sdReady) Serial.printf("[SD] %d songs (limit %d)\n", trackCount, MAX_TRACKS);
  restoreLast();
}

// ---- small message at the bottom of any screen ----
static char toastMsg[24];
static bool toastNew = false;
static void toast(const char* msg) {
  strncpy(toastMsg, msg, sizeof(toastMsg) - 1);
  toastNew = true;
}

static void drawToast() {
  toastNew = false;
  bool shown = toastUntil != 0;  // already up: change the text without sliding again
  toastUntil = millis() + (scr == S_LYR ? 1300 : 2200);
  for (int y = shown ? 138 : 156; y >= 138; y -= 6) { tft.fillRoundRect(3, y, 122, 21, 6, C_DARK); delay(12); }
  tft.fillRect(10, 142, 9, 12, C_FG);  // card symbol
  tft.fillTriangle(16, 142, 19, 142, 19, 145, C_DARK);
  for (int i = 0; i < 3; i++) tft.drawFastHLine(12, 144 + i * 2, 4, C_DARK);
  char b[sizeof(toastMsg) + 2];
  strcpy(b, toastMsg);
  fitText(b, 98, 2);
  tft.setTextColor(C_FG, C_DARK);
  tft.setTextDatum(TL_DATUM);
  tft.drawString(b, 24, 140, 2);
}

static void redrawScreen() {
  switch (scr) {
    case S_NOW: dStatic = true; break;
    case S_MENU: drawMenu(false); break;
    case S_BT: drawBtScreen(); break;
    case S_LIST: drawList(); break;
    case S_LYR: lyDirty = dStatus = true; break;
  }
}

static void cardMessage() {
  char b[24];
  if (!sdReady) strcpy(b, sdWhy);
  else if (trackCount == 0) strcpy(b, "No MP3 files");
  else snprintf(b, sizeof b, "SD: %d song%s", trackCount, trackCount == 1 ? "" : "s");
  toast(b);
}

static void libraryChanged() {
  buildView();
  selList = topList = 0;
  redrawScreen();
}

// Mounted card still there? One raw sector read, about 1 ms
static bool cardAlive() {
  uint8_t sec[512];
  for (int i = 0; i < 3; i++) { if (SD.readRAW(sec, 0)) return true; delay(3); }
  return false;
}

// Unmounted: a card answers the reset command with 0x01. Much faster than a failing SD.begin()
static bool cardAnswers() {
  static const uint8_t CMD0[6] = {0x40, 0, 0, 0, 0, 0x95};
  uint8_t r = 0xFF;
  sdSpi.beginTransaction(SPISettings(400000, MSBFIRST, SPI_MODE0));
  digitalWrite(SD_CS, HIGH);
  for (int i = 0; i < 10; i++) sdSpi.transfer(0xFF);
  digitalWrite(SD_CS, LOW);
  for (uint8_t c : CMD0) sdSpi.transfer(c);
  for (int i = 0; i < 8 && r == 0xFF; i++) r = sdSpi.transfer(0xFF);
  digitalWrite(SD_CS, HIGH);
  sdSpi.transfer(0xFF);
  sdSpi.endTransaction();
  return r == 0x01;
}

static void cardRemoved() {
  Serial.println("[SD] Removed");
  saveResume();  // the song continues here when the card comes back
  paused = true;
  stopAndWait();
  trackEnded = trackFailed = false;
  SD.end();
  sdReady = false;
  sdWhy = "No SD card"; sdHint = "Insert a card";
  scanLibrary();
  restoreLast();
  libraryChanged();
  toast("SD removed");
}

static void pollCard() {
  static uint32_t wait = 0, last = 0;  // time to the next try after a failed one
  static int misses = 0;
  if (sdReady) {
    if (isPlayingNow()) return;  // the song itself notices a missing card
    if (xSemaphoreTake(decMux, pdMS_TO_TICKS(50)) != pdTRUE) return;
    bool ok = cardAlive();
    xSemaphoreGive(decMux);
    misses = ok ? 0 : misses + 1;
    wait = 0;
    if (misses >= 2) { misses = 0; cardRemoved(); }  // one bad moment is not a removed card
    return;
  }
  if (!cardAnswers()) {
    if (wait && ++misses >= 2) { wait = 0; misses = 0; sdWhy = "No SD card"; sdHint = "Insert a card"; restoreLast(); libraryChanged(); }
    return;
  }
  misses = 0;
  if (wait && millis() - last < wait) return;
  const bool first = wait == 0;
  if (first) { toast("Reading SD"); drawToast(); }
  const char* was = sdWhy;
  loadCard();
  last = millis();
  wait = sdReady ? 0 : first ? 5000 : min<uint32_t>(wait * 2, 60000);  // keeps trying, less and less often
  if (sdReady || first || was != sdWhy) { libraryChanged(); cardMessage(); }
}

static void rescan() {
  saveResume();
  tft.fillScreen(C_BG);
  tft.setTextColor(C_FG, C_BG);
  tft.setTextDatum(MC_DATUM);
  tft.drawString("Scanning SD...", 64, 80, 2);
  tft.setTextDatum(TL_DATUM);
  loadCard();
  drawMenu(false);
  cardMessage();
}

// ===================== INPUT =====================
enum { B_UP, B_DN, B_LT, B_RT, B_MID, B_SET, B_RST, NB };
static const uint8_t BTN_PIN[NB] = {BTN_UP, BTN_DN, 34, 35, 36, 39, 22};
static bool anyKey() {
  for (uint8_t p : BTN_PIN) if (digitalRead(p) == LOW) return true;
  return false;
}
struct Btn { bool stable, lastRaw; uint32_t tChange, tRep, tPress; };
static Btn btn[NB];
static bool ev[NB];
static bool setLongHandled = false;
static int pullKey = -1;       // key that can still become a short press or a pull
static bool pulled = false;    // it was held long enough
static int pullKeyOf(int s) { return s == S_NOW ? B_DN : s == S_LYR ? B_UP : -1; }

static void pollButtons(uint32_t now) {
  pulled = false;
  if (pullKey != pullKeyOf(scr)) pullKey = -1;  // another key changed the screen meanwhile
  for (int i = 0; i < NB; i++) {
    ev[i] = false;
    bool raw = (digitalRead(BTN_PIN[i]) == LOW);
    Btn& b = btn[i];
    if (raw != b.lastRaw) { b.lastRaw = raw; b.tChange = now; }
    if (now - b.tChange >= 35 && raw != b.stable) {
      b.stable = raw;
      if (!raw && i == pullKey) { pullKey = -1; ev[i] = true; }  // short press counts on release
      if (raw) {
        bool pull = i == pullKeyOf(scr);
        if (pull) pullKey = i; else ev[i] = true;
        b.tPress = now;
        b.tRep = pull ? UINT32_MAX : now + 450;  // no repeat for a key that pulls
        if (i == B_SET) setLongHandled = false;
      }
    } else if (b.stable && (i == B_UP || i == B_DN) && now >= b.tRep) {
      ev[i] = true;
      b.tRep = now + 120;
    }
  }
  if (pullKey >= 0 && btn[pullKey].lastRaw && now - btn[pullKey].tPress >= 250) { pullKey = -1; pulled = true; }
  if (btn[B_SET].stable && !setLongHandled && (now - btn[B_SET].tPress >= 1500)) {
    setLongHandled = true;
    playShutdownAnim();
  }
}

static void markSettings() { settingsDirty = true; settingsT = millis(); }

static void changeVol(int d) {
  vol = constrain(vol + d, 0, 100);
  setGain();
  markSettings();
  showVolume();
}

static void handleInput() {
  static uint32_t lastSkipT = 0;
  if (scr == S_NOW) {
    if (ev[B_UP]) changeVol(5);
    if (ev[B_DN]) changeVol(-5);
    if (ev[B_LT] && (millis() - lastSkipT > 220)) { lastSkipT = millis(); failCount = 0; prevTrack(); }
    if (ev[B_RT] && (millis() - lastSkipT > 220)) { lastSkipT = millis(); failCount = 0; nextTrack(); }
    if (ev[B_MID]) { failCount = 0; togglePause(); }
    if (ev[B_RST] && curIdx >= 0) {
      toggleLike(curIdx);
      if (isLiked(curIdx)) heartPop(); else drawHeartNow();
    }
    if (pulled) openLyrics();
    else if (ev[B_SET]) enterMenu();
  } else if (scr == S_LYR) {
    bool scrollMode = (lyN > 0 && !lyTimed);
    if (ev[B_UP]) {
      if (scrollMode) { if (lySel > 0) lySel--; }
      else { changeVol(5); }
    }
    if (ev[B_DN]) {
      if (scrollMode) { if (lySel < lyN - 1) lySel++; }
      else { changeVol(-5); }
    }
    if (ev[B_LT] && (millis() - lastSkipT > 220)) { lastSkipT = millis(); failCount = 0; prevTrack(); }
    if (ev[B_RT] && (millis() - lastSkipT > 220)) { lastSkipT = millis(); failCount = 0; nextTrack(); }
    if (ev[B_MID]) { failCount = 0; togglePause(); }
    if (pulled) closeLyrics(true);
    else if (ev[B_SET]) closeLyrics(false);
  } else if (scr == S_MENU) {
    if (ev[B_UP]) moveMenu(-1);
    if (ev[B_DN]) moveMenu(1);
    if (ev[B_SET] || ev[B_LT]) { if (custPage) closeCust(); else showNow(); }
    else if (ev[B_MID]) {
      switch (menuItem(selMenu)) {
        case M_NOW: showNow(); break;
        case M_LIB: openList(false); break;
        case M_LIKED: openList(true); break;
        case M_CUST: openCust(); break;
        case M_SHUF: shuffleOn = !shuffleOn; markSettings(); drawMenuRow(selMenu); break;
        case M_REP: repeatMode = (repeatMode + 1) % 3; markSettings(); drawMenuRow(selMenu); break;
        case M_EQ: eqSel = (eqSel + 1) % EQ_PRESET_N; markSettings(); drawMenuRow(selMenu); break;
        case M_LAG: lyLag = lyLag >= 600 ? 0 : lyLag + 50; markSettings(); drawMenuRow(selMenu); break;  // higher = lyrics later
        case M_VIS: visual = (visual + 1) % VIS_N; markSettings(); drawMenuRow(selMenu); break;
        case M_MODE: lightMode = !lightMode; applyTheme(theme); markSettings(); drawMenu(false); break;
        case M_THEME: applyTheme((theme + 1) % THEME_N); markSettings(); drawMenu(false); break;
        case M_NAME: bootName = (bootName + 1) % 6; markSettings(); drawMenu(false); break;
        case M_INTRO: intro = (intro + 1) % 3; markSettings();
          if (isPlayingNow()) { drawMenuRow(selMenu); toast("Pause to preview"); }  // the sample needs RAM that Bluetooth uses now
          else { playIntro(); drawMenu(false); }
          break;
        case M_WIPE: wipeStyle = (wipeStyle + 1) % WIPE_N; markSettings(); wipe(); drawMenu(false); break;
        case M_BT: openBtSaved(); break;
        case M_SCAN: rescan(); break;
        case M_OFF: playShutdownAnim(); break;
      }
    }
  } else if (scr == S_BT) {
    if (ev[B_UP]) moveBt(-1);
    if (ev[B_DN]) moveBt(1);
    if (ev[B_SET] || ev[B_LT]) {
      if (btScanView) {
        openBtSaved();
        if (!btConn && activeDevIdx >= 0) connectToSavedBt(activeDevIdx);  // resume after cancelled scan
      } else enterMenu();
    }
    if (ev[B_MID]) {
      if (!btScanView) {
        if (selBt == 0) startBtScan();
        else { connectToSavedBt(selBt - 1); drawBtScreen(); }
      } else if (foundDevN > 0) {
        int slot = addOrUpdateBtDevice(foundDevs[selBt].name, foundDevs[selBt].mac, true);
        connectToSavedBt(slot);
        openBtSaved();
      }
    }
    if (ev[B_RST] && !btScanView && selBt > 0) {
      removeBtDevice(selBt - 1);
      if (selBt >= btItemCount()) selBt = max(0, btItemCount() - 1);
      if (selBt < topBt) topBt = selBt;
      drawBtScreen();
    }
  } else {
    if (ev[B_UP]) moveList(-1);
    if (ev[B_DN]) moveList(1);
    if (ev[B_SET] || ev[B_LT]) enterMenu();
    if (ev[B_MID] && viewN > 0) { failCount = 0; playIdx(view[selList], listLiked); showNow(); }
    if (ev[B_RST] && viewN > 0) {
      toggleLike(view[selList]);
      if (listLiked) {
        buildView();
        if (selList >= viewN) selList = max(0, viewN - 1);
        if (selList < topList) topList = selList;
        drawList();
      } else drawListRow(selList);
    }
  }
}

// Says why the sound broke. The lowest free block below 4200 means that Bluetooth ran out of RAM
static uint32_t lowBlk = UINT32_MAX;
static void watchAudio() {
  static uint32_t seen = 0;
  lowBlk = min<uint32_t>(lowBlk, heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  if (underruns == seen) return;
  seen = underruns;
  Serial.printf("[AUDIO] gap %u: slowest SD read %u ms, lowest free block %u, screen %d\n", (unsigned)seen, (unsigned)sdSlow, (unsigned)lowBlk, (int)scr);
}

static void diag() {
  Serial.printf("[DIAG] conn=%d aud=%d cb=%u dec=%d rb=%u/%u und=%u sdMax=%u lowBlk=%u maxBlk=%u heap=%u min=%u\n",
                (int)btConn, btAudioState, (unsigned)btCbCalls, (int)decActive,
                (unsigned)rbFill(), (unsigned)rbN, (unsigned)underruns, (unsigned)sdSlow, (unsigned)lowBlk,
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT));
  sdSlow = 0; lowBlk = UINT32_MAX;
}

static void btBoot(void*) {
  a2dp.start(activeBtName, btCb);
  while (!btUp) delay(10);
  btPump();  // first call goes out during the intro, loop() is not running yet
  vTaskDelete(nullptr);
}

// ===================== SETUP / LOOP =====================
void setup() {
  Serial.begin(115200);

  // Biggest, longest-lived allocations first, before Bluedroid fragments DRAM
  mp3 = newDecoder();
  if (!mp3) { Serial.println("[FATAL] decoder alloc failed"); delay(2000); ESP.restart(); }
  rbN = RB_MAX_FRAMES;
  while (rbN >= 1024 && !(rb = (Fr*)malloc(rbN * sizeof(Fr)))) rbN /= 2;
  if (!rb) { Serial.println("[FATAL] ring alloc failed"); delay(2000); ESP.restart(); }
  rbMask = rbN - 1;
  memset(rb, 0, rbN * sizeof(Fr));
  decMux = xSemaphoreCreateMutex();
  lyMux = xSemaphoreCreateMutex();
  xTaskCreatePinnedToCore(decoderTask, "dec", 7168, nullptr, 2, nullptr, 1);
  // optional features: they switch off by themselves if RAM is short
  coverBuf = (uint32_t*)heap_caps_malloc(COVER * COVER * 2, MALLOC_CAP_EXEC | MALLOC_CAP_32BIT);
  if (!coverBuf) coverBuf = (uint32_t*)malloc(COVER * COVER * 2);
  Serial.printf("[SYS] cover=%d\n", coverBuf != nullptr);

  for (int i = 0; i < NB; i++) pinMode(BTN_PIN[i], (BTN_PIN[i] >= 34) ? INPUT : INPUT_PULLUP);
  uint32_t t0 = millis();
  while (digitalRead(39) == LOW && millis() - t0 < 3000) delay(10);  // released SET after wake

  prefs.begin("mp3pod", false);
  vol = prefs.getInt("vol", 80);
  shuffleOn = prefs.getBool("shuf", false);
  repeatMode = prefs.getInt("rep", 1);
  eqSel = constrain(prefs.getInt("eq", 0), 0, EQ_PRESET_N - 1);
  lyLag = constrain(prefs.getInt("lag", 200), 0, 600);
  visual = constrain(prefs.getInt("vis", V_GLOW), 0, VIS_N - 1);
  wipeStyle = constrain(prefs.getInt("wipe", 0), 0, WIPE_N - 1);
  likedN = prefs.getBytes("liked", likedH, sizeof(likedH)) / 4;
  if (likedN < 0 || likedN > 64) likedN = 0;
  bootName = constrain(prefs.getInt("bname", 0), 0, 5);
  intro = constrain(prefs.getInt("intro", 0), 0, 2);
  lightMode = prefs.getBool("light", false);
  applyTheme(prefs.getInt("theme", 0));
  setGain();

  tft.init();
  clearFullGram();          // full 132x162 GRAM wipe first, in the default orientation
  tft.setRotation(2);       // 180 degrees from the old orientation
  panelOffset(tft, PANEL_X, PANEL_Y);  // after setRotation(), which sets the offset too
  tft.setSwapBytes(true);
  tft.fillScreen(C_BG);
  TJpgDec.setSwapBytes(false);
  TJpgDec.setCallback(coverCb);
  sprT.setColorDepth(4);
  uint16_t pal[16] = {0};
  if (sprT.createSprite(128, 16)) sprT.createPalette(pal);
  visInit();
  visPalette();

  loadBtDevices();
  loadCard();  // before Bluetooth: the radio takes RAM and pulls hard on the 3.3 V supply

  a2dp.set_ssp_enabled(true);
  a2dp.set_ssid_callback(btSsidCallback);
  a2dp.set_on_connection_state_changed(onBtConnState);
  a2dp.set_on_audio_state_changed(onBtAudioState);
  a2dp.set_auto_reconnect(false);
  a2dp.set_volume(127);
  // Starts next to the intro, so the buds are usually connected when it ends
  if (xTaskCreatePinnedToCore(btBoot, "btboot", 6144, nullptr, 1, nullptr, 0) != pdPASS) a2dp.start(activeBtName, btCb);
  playIntro();

  Serial.printf("[SYS] target=%s ring=%u maxBlk=%u heap=%u\n", activeBtName, (unsigned)rbN,
                (unsigned)ESP.getMaxAllocHeap(), (unsigned)ESP.getFreeHeap());

  cardMessage();
  dStatic = true;
}

void loop() {
  uint32_t now = millis();
  pollButtons(now);
  handleInput();
  now = millis();  // handlers take time and store newer timestamps, an old value would underflow below

  if (trackEnded) { trackEnded = false; if (reqTrack < 0) handleTrackEnd(); }

  if (pendFlag) {
    char n[32]; uint8_t m[6];
    portENTER_CRITICAL(&mux);
    memcpy(n, pendName, sizeof n); memcpy(m, pendMac, 6);
    pendFlag = false;
    portEXIT_CRITICAL(&mux);
    addOrUpdateBtDevice(n, m, true);
    if (scr == S_BT && !btScanView) drawBtScreen();
  }

  btPump();
  // The library asks for the stream only every 10 s, so ask right after connecting. After 3 s force the start.
  int32_t up = (int32_t)(now - connAt);
  if (btConn && !streaming() && up > 300 && now - nudgeAt > (up > 3000 ? 3000UL : 1000UL)) {
    nudgeAt = now;
    esp_a2d_media_ctrl(up > 3000 ? ESP_A2D_MEDIA_CTRL_START : ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
  }

  if (settingsDirty && now - settingsT > 1500) {
    settingsDirty = false;
    saveSettings();
  }

  // Remember the position within 1 s of a pause or song change
  static uint32_t lastSnap = 0, lastSave = 0;
  if (now - lastSnap >= 1000) {
    lastSnap = now;
    snapResume();
    // Writing flash stops both processor cores for a moment, so not while music plays. Song starts and pauses count
    if (resDirty || (!isPlayingNow() && now - lastSave >= 15000)) { lastSave = now; saveResume(); }
  }

  if (metaVer != metaSeen) {
    portENTER_CRITICAL(&mux);
    metaSeen = metaVer;
    strncpy(uiTitle, metaTitle, sizeof(uiTitle) - 1); uiTitle[sizeof(uiTitle) - 1] = 0;
    strncpy(uiArtist, metaArtist, sizeof(uiArtist) - 1); uiArtist[sizeof(uiArtist) - 1] = 0;
    portEXIT_CRITICAL(&mux);
    if (scr == S_NOW) dTitle = true;
    if (scr == S_LYR) lyDirty = true;
  }
  if (coverVer != coverSeen) { coverSeen = coverVer; coverReveal = true; if (scr == S_NOW) dCover = true; }

  static uint32_t lyMark = 0;
  if (lyMark != lyVer) { lyMark = lyVer; dStatus = true; }
  if (volUntil && (int32_t)(now - volUntil) > 0) hideVolume();

  if (scr == S_NOW) {
    if (dStatic) {
      dStatic = dStatus = dCover = dTitle = dIcons = false;
      volUntil = 0;
      drawNowFull();
    } else {
      if (dStatus) { dStatus = false; drawStatusBar(nullptr); }
      if (dCover) { dCover = false; drawCover(coverReveal); coverReveal = false; }
      if (dTitle)  { dTitle = false;  drawTitle(true); drawHeartNow(); }  // the heart belongs to the song too
      if (dIcons && !toastUntil) { dIcons = false;  drawControls(); }
      drawProgress(false);

      static uint32_t lastMarq = 0, lastPulse = 0, lastBlink = 0, lastSide = 0;
      if (now - lastMarq >= 75) {
        lastMarq = now;
        bool uT = stepMarq(mT, TITLE_W, now);
        bool uA = stepMarq(mA, ARTIST_W, now);
        if (uT || uA) drawTitle(false);
      }
      if (now - lastPulse >= 50) {
        lastPulse = now;
        if (visOn()) drawVisual(isPlayingNow());
      }
      if (visual == V_GLOW && now - lastSide >= 60) {
        lastSide = now;
        drawSideBars(isPlayingNow());
      }
      if (!btConn && now - lastBlink >= 500) {
        lastBlink = now;
        btBlink = !btBlink;
        drawBtTag();
      }
    }
  } else if (scr == S_LYR) {
    if (dStatus) { dStatus = false; drawStatusBar(nullptr); }
    if (lySeen != lyVer) { lySeen = lyVer; lyDirty = true; lySel = 0; }
    if (lyDirty) { lyDirty = false; lyCompose(); lyPaint(SHEET_H, 255); }
    else if (!toastUntil) {
      if (lyIndex() != lyCur) {
        lyCompose();
        for (int v = 135; v <= 255; v += 40) lyPaint(SHEET_H, v);
      } else lyProgress();
    }
  }

  static uint32_t lastCard = 0;
  if (now - lastCard >= 1500) { lastCard = now; pollCard(); }

  if (toastNew && !dStatic) drawToast();
  if (toastUntil && (int32_t)(millis() - toastUntil) > 0) {
    toastUntil = 0;
    if (scr == S_NOW) dIcons = true; else redrawScreen();
  }

  if (isPlayingNow()) watchAudio();
  static uint32_t lastDbg = 0;
  if (now - lastDbg >= (now < 12000 ? 1000UL : 2000UL)) { lastDbg = now; diag(); }

  delay(15);
}