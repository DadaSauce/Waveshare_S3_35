/*
  =============================================================================
   WS35_GeminiLive - experiment: voice chat with Gemini Live ("Hi ESP" or push-to-talk)
   on the Waveshare ESP32-S3-Touch-LCD-3.5 (its own mic + speaker)
  =============================================================================
  A test bench for the Desk Assistant's Gemini code, on a board whose audio
  already works (ClockNest). Serial Monitor only: the screen stays dark (a
  status screen comes later, after a mockup).

  BOARD:  esp32 core 3.3.12 -> "ESP32S3 Dev Module", with
            USB CDC On Boot: Enabled      (Serial over the USB-C port, 115200)
            Flash Size: 16MB              PSRAM: OPI PSRAM
            Partition Scheme: ESP SR 16M (3MB APP/6MB SPIFFS/3.9MB MODEL)
          (the upload also writes the wake word model. Settings live in the
           same place as ClockNest's, so they are still there when you flash
           ClockNest back.)

  TALK:   say "Hi ESP" (beep), then your question - it notices when you stop.
          After the answer it listens a few seconds more for a follow-up (no
          "Hi ESP" needed; "follow" sets how long, 0 = off). A follow-up has to
          be clearly spoken to it: 1.5 x the "vad" level, for at least 0.4 s.
          Or hold BOOT (or keep a finger anywhere on the screen) and talk; let
          go for the answer (a tap under 0.3 s is ignored). A press while it
          talks cuts it off ("Hi ESP" is ignored then - its own voice could
          trigger it).
          The mic never goes to Google until "Hi ESP" or a press; while the
          answer plays it isn't listened to at all (no echo).

  Serial commands (secrets are stored on the board, never in the sketch or git):
    ssid <name> | pass <password> | pass (open network) | wifi
       (no network set? it uses the one ClockNest saved)
    key <Gemini API key>   (Google AI Studio; never echoed)
    model <name>           (default gemini-3.8-live)
    lang <language>        (the language it answers in; default English)
    vol <0-100> | gain <0-10> (mic, 3 dB steps) | boost <0-7> (6 dB steps)
    mic (2 s level test) | tone (speaker test)
    wake on|off            ("Hi ESP" listening; push-to-talk always works)
    vad <level>            (speech detection level, default 500 - "mic" suggests one)
    follow <seconds>       (follow-up window after an answer, 0-10, default 5; 0 = off)
    tz <POSIX time zone>   (default PST8PDT,M3.2.0,M11.1.0 = US Pacific)
    ask <text>             (a typed question, answered out loud)
    nest                   (read the thermostat now - tests the Nest link without Gemini)
    raw                    (show every message from Gemini, audio shortened - for debugging)
    status | bye (close the Gemini session) | help

  AUDIO PATH (same codec set-up as ClockNest):
    ES8311 codec on one I2S port at 48 kHz stereo (BCLK 13, LRCK 15, DOUT 16,
    DIN 14, MCLK 12), speaker amp on I/O-expander pin P7.
    mic:  48 kHz -> 16 kHz (average of 3) -> 4 s ring in PSRAM, read by the
          wake word (ESP-SR WakeNet, on the board) and, after "Hi ESP" or a
          press, sent to Gemini (base64), starting 0.5 s before speech began
    reply: Gemini's 24 kHz -> PSRAM ring -> doubled to 48 kHz -> speaker

  GEMINI: one secure WebSocket (WSS) to the Live API. Mic audio goes between
  activityStart and activityEnd (the board decides when you stopped: 1 s
  below the "vad" level; with the button, when you let go), the 24 kHz
  reply audio is played as it arrives, and both sides' words are printed.
  The session closes after 2 minutes unused; the next press opens a new one.

  NEST (function calling): Gemini is told about three functions -
  get_thermostat, set_thermostat_mode, set_temperature. When a question needs
  one ("is the heat on?", "set it to 70", "turn on eco"), Gemini sends a
  toolCall, the board runs it against Google's Smart Device Management API
  and sends the result back, and Gemini says the answer. The Nest sign-in is
  the one ClockNest saved on the board (nest_auth.py) - nothing to set up here.
  Temperatures are in the thermostat's own unit (F or C).
  TIME: a fourth function, get_local_time, gives the local date and time (time
  zone "tz", clock from the internet), so "what time is it?" isn't answered in
  UTC. ClockNest's weather place, if set, tells Gemini where you are.
  =============================================================================
*/
#define GL_VERSION "0.3.3"

#include <Wire.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <time.h>
#include "ESP_I2S.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "mbedtls/platform.h"     // TLS memory in PSRAM
#include "mbedtls/base64.h"
#include "ESP_SR.h"             // (not used directly: makes the build write the voice model, srmodels.bin)
#include "gl_sr.h"              // "Hi ESP" wake word (ESP-SR)
#include "google_roots.h"         // Google Trust Services roots (public certificates)

// ---- board ----
const int PIN_SDA = 8, PIN_SCL = 7;
const int PIN_TALK = 0;                         // BOOT button, low when pressed
const int PIN_BACKLIGHT = 6;
const uint8_t EXP_ADDR = 0x20;                  // TCA9554 I/O expander (P7 = speaker amp)
const uint8_t TOUCH_ADDR = 0x38;                // FT6336
const uint8_t CODEC_ADDR = 0x18;                // ES8311

// ---- Gemini Live ----
const char* GEM_HOST = "generativelanguage.googleapis.com";
const char* GEM_PATH = "/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key=";
const char* SYSTEM_PROMPT =
  "You are a friendly assistant living in a small gadget on the user's desk. "
  "You speak through a small speaker, so keep answers short and conversational: one to three "
  "sentences unless the user asks for more. Do not use lists or markdown. "
  "You can read and control the home's Nest thermostat with your functions; say temperatures "
  "as whole numbers in the thermostat's unit. When asked to change it, do it, then confirm briefly. "
  "For the current time or date, always call get_local_time and give the user's local time; "
  "do not mention the time zone unless asked.";
const uint32_t SESSION_IDLE_MS = 120000;        // close the session after 2 min unused
const uint32_t MAX_TALK_MS = 30000;             // one question: at most 30 s

// ---- settings (Preferences "gemlive") ----
Preferences prefs;
String wifiSsid, wifiPass, apiKey, modelName, language;
int volPct = 85, micGain = 10, micBoost = 5;
bool wakeOn = true;                             // "Hi ESP" listening
int followS = 5;                                // follow-up window after an answer, s (0 = off)
String tzInfo, place;                           // POSIX time zone; where the user is (ClockNest's weather place)
int vadLevel = 500;                             // mic level (rms) that counts as speech

// ---- audio ----
I2SClass i2s;
const int I2S_RATE = 48000;                     // codec clock as in ClockNest (MCLK 256 x 48 kHz)
const int SPK_RATE = 24000;                     // Gemini's reply audio
const size_t RING_SAMPLES = SPK_RATE * 40;      // 40 s of reply audio (PSRAM)
int16_t* ring = nullptr;
volatile uint32_t ringHead = 0, ringTail = 0;   // head: written by loop, tail: by the audio task
volatile bool replyDone = true;                 // the model finished its turn (play what's left)
volatile bool playing = false;
bool audioOk = false, ampIsOn = false;
uint32_t lastSound = 0;                         // last time anything was playing (amp off 10 s later)
volatile bool flushReq = false;                 // ringFlush() asked: the audio task drops the ring up to flushTo
volatile uint32_t flushTo = 0;

// ---- WebSocket ----
WiFiClientSecure tls;
bool wsOpen = false, setupDone = false;
uint32_t lastUse = 0;
uint8_t* txBuf = nullptr;  size_t txCap = 0;    // outgoing frame (PSRAM)
char* msgBuf = nullptr;    size_t msgCap = 0, msgLen = 0;   // incoming message (PSRAM)
uint8_t* pcmTmp = nullptr; size_t pcmCap = 0;   // decoded reply audio (PSRAM)
String heardText, saidText;                     // transcriptions of the current turn
bool rawLog = false;                            // "raw": print every message from Gemini (audio data shortened)
bool saidOpen = false;                          // the "gemini:" line is being written as words arrive
uint32_t askedAt = 0;                           // end of the question (to time the first answer audio)
bool srRunning = false;                         // the wake word engine started
volatile bool wakeHeard = false;                // set by the wake word task
bool followUp = false;                          // after this answer, listen 8 s for a follow-up
bool micOpen = false;                           // listening to the user: answer audio arriving now is
                                                //   the tail of an old answer - not played

enum State { IDLE, TALKING, WAITING };
// the thermostat as read from Google (types up here: the IDE puts function declarations above)
struct NestNow { float ambC, heatC, coolC; int hum; String mode, eco, hvac; bool unitF; };
State state = IDLE;

// ============================================================ I2C (main task only)
void i2cWrite(uint8_t a, uint8_t reg, uint8_t val) {
  Wire.beginTransmission(a); Wire.write(reg); Wire.write(val); Wire.endTransmission();
}
int i2cRead(uint8_t a, uint8_t reg, uint8_t* buf, int n) {
  Wire.beginTransmission(a); Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return 0;
  int got = Wire.requestFrom((int)a, n);
  for (int i = 0; i < got; i++) buf[i] = Wire.read();
  return got;
}
uint8_t codecRead(uint8_t reg) { uint8_t v = 0; i2cRead(CODEC_ADDR, reg, &v, 1); return v; }

uint8_t expOut = 0x7F;                          // all high except P7 (amp off); P0 high = camera off
void expanderInit() {
  i2cWrite(EXP_ADDR, 1, expOut);
  i2cWrite(EXP_ADDR, 3, 0b01110100);            // P0,P1,P3,P7 outputs
}
void ampOn(bool on) {
  if (on == ampIsOn) return;
  ampIsOn = on;
  if (on) expOut |= (1 << 7); else expOut &= ~(1 << 7);
  i2cWrite(EXP_ADDR, 1, expOut);
}

bool touched() {                                // any finger on the screen
  uint8_t n = 0;
  return i2cRead(TOUCH_ADDR, 0x02, &n, 1) == 1 && (n & 0x0F) >= 1 && (n & 0x0F) <= 2;
}
bool talkHeld() { return digitalRead(PIN_TALK) == LOW || touched(); }

// ============================================================ ES8311 codec
// Same register sequence as ClockNest (ratio-based clocks: MCLK = 256 x rate).
bool codecInit() {
  Wire.beginTransmission(CODEC_ADDR);
  if (Wire.endTransmission() != 0) return false;
  i2cWrite(CODEC_ADDR, 0x00, 0x1F); delay(20);     // reset
  i2cWrite(CODEC_ADDR, 0x00, 0x00);
  i2cWrite(CODEC_ADDR, 0x00, 0x80);                // power on
  i2cWrite(CODEC_ADDR, 0x01, 0x3F);                // all clocks on
  i2cWrite(CODEC_ADDR, 0x06, codecRead(0x06) & ~(1 << 5));
  i2cWrite(CODEC_ADDR, 0x02, codecRead(0x02) & 0x07);
  i2cWrite(CODEC_ADDR, 0x03, 0x10);
  i2cWrite(CODEC_ADDR, 0x04, 0x10);
  i2cWrite(CODEC_ADDR, 0x05, 0x00);
  i2cWrite(CODEC_ADDR, 0x06, (codecRead(0x06) & 0xE0) | (4 - 1));
  i2cWrite(CODEC_ADDR, 0x07, codecRead(0x07) & 0xC0);
  i2cWrite(CODEC_ADDR, 0x08, 0xFF);
  i2cWrite(CODEC_ADDR, 0x09, codecRead(0x09) | (3 << 2));   // 16-bit in
  i2cWrite(CODEC_ADDR, 0x0A, codecRead(0x0A) | (3 << 2));   // 16-bit out
  i2cWrite(CODEC_ADDR, 0x0D, 0x01);                // analog power
  i2cWrite(CODEC_ADDR, 0x0E, 0x02);
  i2cWrite(CODEC_ADDR, 0x12, 0x00);                // DAC on
  i2cWrite(CODEC_ADDR, 0x13, 0x10);                // output driver on
  i2cWrite(CODEC_ADDR, 0x1C, 0x6A);
  i2cWrite(CODEC_ADDR, 0x37, 0x08);
  i2cWrite(CODEC_ADDR, 0x17, 0xBF);                // ADC volume 0 dB
  return true;
}

// volume %: 0 = mute, 10..100 % = -40 dB .. +6 dB (0xBF is 0 dB) - as ClockNest
void setVolume(int pct) {
  int reg = 0;
  if (pct > 0) {
    float db = -40.0f + (max(pct, 10) - 10) * 46.0f / 90.0f;
    reg = constrain((int)lroundf(0xBF + 2 * db), 0, 0xFF);
  }
  i2cWrite(CODEC_ADDR, 0x32, reg);
}

// mic: analogue PGA (reg 0x14, 0-10 = 0-30 dB) + digital boost (reg 0x16, 0-7 = 0-42 dB)
void setMicGain() {
  i2cWrite(CODEC_ADDR, 0x14, 0x10 | (uint8_t)constrain(micGain, 0, 10));
  i2cWrite(CODEC_ADDR, 0x16, (uint8_t)constrain(micBoost, 0, 7));
}

// ============================================================ reply audio
void* tlsCalloc(size_t n, size_t sz) {          // HTTPS memory: PSRAM first
  void* p = heap_caps_calloc(n, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : heap_caps_calloc(n, sz, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

bool ensureBuf(void** buf, size_t* cap, size_t need) {   // grow a PSRAM buffer
  if (need <= *cap) return true;
  size_t n = need + need / 2 + 1024;
  void* p = heap_caps_realloc(*buf, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) return false;
  *buf = p; *cap = n; return true;
}

uint32_t ringCount() { return flushReq ? (ringHead + RING_SAMPLES - flushTo) % RING_SAMPLES : (ringHead + RING_SAMPLES - ringTail) % RING_SAMPLES; }

void ringPush(const int16_t* s, size_t n) {
  for (size_t i = 0; i < n; i++) {
    uint32_t next = (ringHead + 1) % RING_SAMPLES;
    if (next == ringTail) return;               // full: drop the rest
    ring[ringHead] = s[i];
    ringHead = next;
  }
}

// Flushing is done by the audio task itself (it owns ringTail): asking from here and
// writing ringTail directly raced with it, and could replay old audio.
void ringFlush() { flushTo = ringHead; flushReq = true; playing = false; }

// Writes 10 ms blocks to the codec all the time (silence when there is nothing to
// say), so it always waits on the I2S DMA and never spins. 24 kHz mono in, 48 kHz
// stereo out: each sample, then the halfway point to the next one.
void audioTask(void*) {
  const int N = I2S_RATE / 100;                 // 480 output frames = 10 ms
  static int16_t out[N * 2];
  int16_t prev = 0;
  for (;;) {
    if (flushReq) { ringTail = flushTo; flushReq = false; playing = false; }
    uint32_t have = ringCount();
    if (!playing && have > 0 && (have >= SPK_RATE / 4 || replyDone)) playing = true;   // 250 ms buffered
    if (playing && have == 0) playing = false;
    for (int i = 0; i < N; i += 2) {
      int16_t s = 0;
      if (playing && ringTail != ringHead) { s = ring[ringTail]; ringTail = (ringTail + 1) % RING_SAMPLES; }
      int16_t mid = (int16_t)(((int32_t)prev + s) / 2);
      out[2 * i] = out[2 * i + 1] = mid;        // halfway from the last sample
      out[2 * i + 2] = out[2 * i + 3] = s;
      prev = s;
    }
    i2s.write((uint8_t*)out, sizeof(out));
  }
}

// ============================================================ microphone
// One task reads the codec and keeps the last ~4 s at 16 kHz in a ring (PSRAM).
// Everyone else - the wake word, push-to-talk, hands-free listening, the mic
// test - reads that ring with a position of their own, so nobody steals audio.
const uint32_t MIC_RING = 65536;                // samples (power of two: positions can wrap)
int16_t* micRing = nullptr;
volatile uint32_t micHead = 0;                  // samples written so far (counts up forever)
int32_t dcAcc = 0;

void micTask(void*) {
  static int16_t raw[480 * 2];                  // 10 ms of 48 kHz stereo
  for (;;) {
    int frames = i2s.readBytes((char*)raw, sizeof(raw)) / 4;
    uint32_t h = micHead;
    for (int i = 0; i + 3 <= frames; i += 3) {
      int32_t s = ((int32_t)raw[2 * i] + raw[2 * i + 2] + raw[2 * i + 4]) / 3;   // left slot, average 3
      dcAcc += s - (dcAcc >> 10);               // slow DC filter
      s -= dcAcc >> 10;
      micRing[h++ & (MIC_RING - 1)] = (int16_t)constrain(s, -32768, 32767);
    }
    micHead = h;
  }
}

// copies n samples from position 'pos' (waits until they exist) and moves pos on;
// returns the rms, and the peak in *peak
int readMicAt(uint32_t& pos, int16_t* out, int n, int* peak = nullptr) {
  while ((int32_t)(micHead - pos) < n) vTaskDelay(1);
  if (micHead - pos > MIC_RING - 1600) pos = micHead - n;   // fell too far behind: skip ahead
  double sq = 0; int pk = 0;
  for (int i = 0; i < n; i++) {
    int16_t v = micRing[pos++ & (MIC_RING - 1)];
    out[i] = v; sq += (double)v * v;
    if (abs(v) > pk) pk = abs(v);
  }
  if (peak) *peak = pk;
  return (int)sqrt(sq / n);
}

// the wake word engine's input (its own task): the same ring
esp_err_t srFill(void*, void* out, size_t len, size_t* got, uint32_t) {
  static uint32_t pos = micHead;
  readMicAt(pos, (int16_t*)out, len / 2);
  *got = len;
  return ESP_OK;
}
void srWake(void*) { wakeHeard = true; }

// ============================================================ WebSocket (RFC 6455, client side)
bool readExact(uint8_t* b, size_t n, uint32_t toMs = 5000) {
  size_t got = 0; uint32_t t0 = millis();
  while (got < n) {
    int r = tls.read(b + got, n - got);
    if (r > 0) { got += r; t0 = millis(); continue; }
    if (!tls.connected() || millis() - t0 > toMs) return false;
    delay(1);
  }
  return true;
}

void wsClose(const char* why) {
  if (wsOpen) Serial.printf("gemini: session closed (%s)\n", why);
  tls.stop(); wsOpen = false; setupDone = false; msgLen = 0;
  if (state != TALKING) state = IDLE;
}

bool wsSend(const uint8_t* data, size_t len, uint8_t op = 0x1) {
  if (!wsOpen) return false;
  if (!ensureBuf((void**)&txBuf, &txCap, len + 14)) return false;
  size_t h = 0;
  txBuf[h++] = 0x80 | op;
  if (len < 126) txBuf[h++] = 0x80 | len;
  else if (len < 65536) { txBuf[h++] = 0x80 | 126; txBuf[h++] = len >> 8; txBuf[h++] = len & 0xFF; }
  else { txBuf[h++] = 0x80 | 127; for (int i = 7; i >= 0; i--) txBuf[h++] = (uint8_t)((uint64_t)len >> (8 * i)); }
  uint8_t mask[4]; uint32_t m = esp_random(); memcpy(mask, &m, 4);
  memcpy(txBuf + h, mask, 4); h += 4;
  for (size_t i = 0; i < len; i++) txBuf[h + i] = data[i] ^ mask[i & 3];
  size_t total = h + len, sent = 0; uint32_t t0 = millis();
  while (sent < total) {
    size_t w = tls.write(txBuf + sent, total - sent);
    if (w > 0) { sent += w; t0 = millis(); continue; }
    if (!tls.connected() || millis() - t0 > 5000) { wsClose("send failed"); return false; }
    delay(1);
  }
  return true;
}
bool wsSendText(const String& s) { return wsSend((const uint8_t*)s.c_str(), s.length()); }

// ============================================================ NEST (Google SDM API)
// The sign-in ClockNest saved (Preferences "clocknest": nProj, nCli, nSec, nRef).
String nestProject, nestClient, nestSecret, nestRefresh;
String accessToken, deviceName;
uint32_t tokenExpiresAt = 0;

bool nestReady() { return nestProject.length() && nestClient.length() && nestSecret.length() && nestRefresh.length(); }

void nestLoadCreds() {
  Preferences cn;
  if (!cn.begin("clocknest", true)) return;
  nestProject = cn.getString("nProj", ""); nestClient  = cn.getString("nCli", "");
  nestSecret  = cn.getString("nSec", "");  nestRefresh = cn.getString("nRef", "");
  cn.end();
}

const char* NEST_TOOLS =
  "{\"name\":\"get_thermostat\",\"description\":\"Reads the home's Nest thermostat: room temperature, "
    "humidity, mode, eco, whether it is heating or cooling right now, and the target temperature(s). "
    "Temperatures are in the thermostat's unit (given as 'unit').\"},"
  "{\"name\":\"set_thermostat_mode\",\"description\":\"Sets the thermostat mode. HEAT, COOL, HEATCOOL "
    "(keep between two targets), OFF, or ECO (energy-saving eco temperatures; any other mode turns eco off).\","
    "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"mode\":{\"type\":\"STRING\","
    "\"enum\":[\"HEAT\",\"COOL\",\"HEATCOOL\",\"OFF\",\"ECO\"]}},\"required\":[\"mode\"]}},"
  "{\"name\":\"set_temperature\",\"description\":\"Sets the target temperature in the thermostat's unit. "
    "In HEAT mode give heat, in COOL mode give cool, in HEATCOOL give both. Turns eco off if it was on.\","
    "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"heat\":{\"type\":\"NUMBER\"},"
    "\"cool\":{\"type\":\"NUMBER\"}}}}";
const char* TIME_TOOL =
  "{\"name\":\"get_local_time\",\"description\":\"The current local date, time and time zone where "
    "the user is.\"}";

// the functions Gemini may call: the time always, the Nest when it is signed in
String toolsJson() {
  return String("\"tools\":[{\"functionDeclarations\":[") + TIME_TOOL +
         (nestReady() ? String(",") + NEST_TOOLS : String("")) + "]}]";
}


int httpsRequest(const String& url, const char* method, const String& body, const char* type, bool auth, String& reply) {
  WiFiClientSecure client;
  client.setCACert(GOOGLE_ROOT_CAS);
  HTTPClient http;
  http.setTimeout(10000);
  if (!http.begin(client, url)) return -1;
  if (auth) http.addHeader("Authorization", "Bearer " + accessToken);
  if (type) http.addHeader("Content-Type", type);
  int code = !strcmp(method, "GET") ? http.GET() : http.POST(body);
  reply = code > 0 ? http.getString() : String();
  http.end();
  return code;
}

// a 1-hour access token from the long-lived refresh token (kept until 5 min before it ends)
String nestToken() {
  if (accessToken.length() && (int32_t)(tokenExpiresAt - millis()) > 300000) return "";
  String reply;
  int code = httpsRequest("https://www.googleapis.com/oauth2/v4/token", "POST",
    "client_id=" + nestClient + "&client_secret=" + nestSecret + "&refresh_token=" + nestRefresh +
    "&grant_type=refresh_token", "application/x-www-form-urlencoded", false, reply);
  if (code != 200) return String("Nest sign-in failed (") + code + (code == 400 ? ") - rerun nest_auth.py for ClockNest" : ")");
  JsonDocument d;
  if (deserializeJson(d, reply)) return "Nest sign-in: bad reply";
  accessToken = d["access_token"].as<String>();
  tokenExpiresAt = millis() + (uint32_t)(d["expires_in"] | 3599) * 1000UL;
  return "";
}


float toUnit(float c, bool f) { return f ? c * 9 / 5 + 32 : c; }
float toC(float v, bool f) { return f ? (v - 32) * 5 / 9 : v; }

// reads the first thermostat; "" = ok, else the reason it failed
String nestRead(NestNow& n) {
  if (!nestReady()) return "the Nest isn't set up on this board (sign in with ClockNest first)";
  String e = nestToken(); if (e.length()) return e;
  String reply;
  int code = httpsRequest("https://smartdevicemanagement.googleapis.com/v1/enterprises/" + nestProject + "/devices",
                          "GET", "", nullptr, true, reply);
  if (code == 401) { accessToken = ""; return "Nest sign-in expired, try again"; }
  if (code != 200) return String("Nest read failed (") + code + ")";
  JsonDocument d;
  if (deserializeJson(d, reply)) return "bad reply from Google";
  for (JsonObject dev : d["devices"].as<JsonArray>()) {
    if (strcmp(dev["type"] | "", "sdm.devices.types.THERMOSTAT")) continue;
    JsonObject t = dev["traits"];
    n.ambC  = t["sdm.devices.traits.Temperature"]["ambientTemperatureCelsius"] | 0.0f;
    n.hum   = t["sdm.devices.traits.Humidity"]["ambientHumidityPercent"] | -1;
    n.mode  = t["sdm.devices.traits.ThermostatMode"]["mode"] | "";
    n.eco   = t["sdm.devices.traits.ThermostatEco"]["mode"] | "OFF";
    n.hvac  = t["sdm.devices.traits.ThermostatHvac"]["status"] | "OFF";
    n.heatC = t["sdm.devices.traits.ThermostatTemperatureSetpoint"]["heatCelsius"] | 0.0f;
    n.coolC = t["sdm.devices.traits.ThermostatTemperatureSetpoint"]["coolCelsius"] | 0.0f;
    n.unitF = strcmp(t["sdm.devices.traits.Settings"]["temperatureScale"] | "FAHRENHEIT", "CELSIUS") != 0;
    deviceName = dev["name"].as<String>();
    return "";
  }
  return "no thermostat found in the Nest project";
}

String nestCommand(const String& cmd, const String& params) {
  String reply;
  int code = httpsRequest("https://smartdevicemanagement.googleapis.com/v1/" + deviceName + ":executeCommand", "POST",
                          "{\"command\":\"sdm.devices.commands." + cmd + "\",\"params\":" + params + "}",
                          "application/json", true, reply);
  if (code == 200) return "";
  JsonDocument d; const char* msg = "";
  if (!deserializeJson(d, reply)) msg = d["error"]["message"] | "";
  return String("the thermostat refused (") + code + ") " + msg;
}

// the thermostat as JSON for Gemini
void nestToJson(const NestNow& n, JsonObject o) {
  char b[8];
  auto r = [&](float c) { snprintf(b, sizeof(b), "%.0f", toUnit(c, n.unitF)); return atoi(b); };
  o["unit"] = n.unitF ? "F" : "C";
  o["room_temperature"] = r(n.ambC);
  if (n.hum >= 0) o["humidity_percent"] = n.hum;
  o["mode"] = n.mode;
  o["eco"] = n.eco != "OFF";
  o["running_now"] = n.hvac;                       // HEATING, COOLING or OFF
  if (n.eco == "OFF") {
    if (n.mode == "HEAT" || n.mode == "HEATCOOL") o["heat_target"] = r(n.heatC);
    if (n.mode == "COOL" || n.mode == "HEATCOOL") o["cool_target"] = r(n.coolC);
  }
}

// runs one function Gemini asked for; fills 'out' with the result (or "error")
// where the user is, for the instructions ("" if ClockNest has no weather place)
String placeNote() {
  if (place.isEmpty()) return "";
  String p = place; p.replace("\\", " "); p.replace("\"", "'");
  return " The user is in " + p + ".";
}

void localTime(JsonObject out) {
  struct tm t;
  time_t now = time(nullptr);
  if (now < 1700000000) { out["error"] = "the clock isn't set yet (no internet time)"; return; }
  localtime_r(&now, &t);
  char b[48];
  strftime(b, sizeof(b), "%I:%M %p", &t); out["time"] = String(b[0] == '0' ? b + 1 : b);
  strftime(b, sizeof(b), "%A, %B %d, %Y", &t); out["date"] = String(b);
  strftime(b, sizeof(b), "%Z", &t); out["time_zone"] = String(b);
}

void runTool(const String& name, JsonObject args, JsonObject out) {
  if (name == "get_local_time") { localTime(out); return; }
  NestNow n;
  String e = nestRead(n);
  if (e.length()) { out["error"] = e; return; }
  if (name == "get_thermostat") { nestToJson(n, out); return; }
  if (name == "set_thermostat_mode") {
    String m = args["mode"] | ""; m.toUpperCase();
    if (m == "ECO") e = nestCommand("ThermostatEco.SetMode", "{\"mode\":\"MANUAL_ECO\"}");
    else if (m == "HEAT" || m == "COOL" || m == "HEATCOOL" || m == "OFF") {
      if (n.eco != "OFF") e = nestCommand("ThermostatEco.SetMode", "{\"mode\":\"OFF\"}");
      if (!e.length()) e = nestCommand("ThermostatMode.SetMode", "{\"mode\":\"" + m + "\"}");
    } else e = "unknown mode " + m;
  } else if (name == "set_temperature") {
    bool hasH = !args["heat"].isNull(), hasC = !args["cool"].isNull();
    float h = toC(args["heat"] | 0.0f, n.unitF), c = toC(args["cool"] | 0.0f, n.unitF);
    if (n.eco != "OFF") e = nestCommand("ThermostatEco.SetMode", "{\"mode\":\"OFF\"}");
    char p[80];
    if (e.length()) {}
    else if (n.mode == "HEAT" && hasH) { snprintf(p, sizeof(p), "{\"heatCelsius\":%.2f}", h); e = nestCommand("ThermostatTemperatureSetpoint.SetHeat", p); }
    else if (n.mode == "COOL" && hasC) { snprintf(p, sizeof(p), "{\"coolCelsius\":%.2f}", c); e = nestCommand("ThermostatTemperatureSetpoint.SetCool", p); }
    else if (n.mode == "HEATCOOL" && (hasH || hasC)) {
      snprintf(p, sizeof(p), "{\"heatCelsius\":%.2f,\"coolCelsius\":%.2f}", hasH ? h : n.heatC, hasC ? c : n.coolC);
      e = nestCommand("ThermostatTemperatureSetpoint.SetRange", p);
    } else if (n.mode == "OFF") e = "the thermostat is off - set a mode first";
    else e = "give " + String(n.mode == "HEAT" ? "heat" : n.mode == "COOL" ? "cool" : "heat and cool") + " for mode " + n.mode;
  } else e = "unknown function " + name;
  if (e.length()) { out["error"] = e; return; }
  delay(800);                                      // let Google catch up, then report the new state
  if (nestRead(n).length() == 0) nestToJson(n, out);
  out["done"] = true;
}

// a toolCall from Gemini: run each function, send all the answers back in one toolResponse
void handleToolCall(const char* m) {
  JsonDocument in;
  if (deserializeJson(in, m)) { Serial.println("gemini: unreadable toolCall"); return; }
  JsonDocument resp;
  JsonArray rs = resp["toolResponse"]["functionResponses"].to<JsonArray>();
  for (JsonObject fc : in["toolCall"]["functionCalls"].as<JsonArray>()) {
    String name = fc["name"] | "";
    Serial.printf("  (nest: %s", name.c_str());
    if (fc["args"].size()) { String a; serializeJson(fc["args"], a); Serial.printf(" %s", a.c_str()); }
    Serial.println(")");
    JsonObject r = rs.add<JsonObject>();
    if (!fc["id"].isNull()) r["id"] = fc["id"];
    r["name"] = name;
    JsonObject out = r["response"].to<JsonObject>();
    uint32_t t0 = millis();
    runTool(name, fc["args"].as<JsonObject>(), out);
    String o; serializeJson(out, o);
    Serial.printf("  (-> %s, %lu ms)\n", o.c_str(), millis() - t0);
  }
  String s; serializeJson(resp, s);
  wsSendText(s);
}

bool wsConnect() {
  if (apiKey.isEmpty()) { Serial.println("gemini: no API key - \"key <your key>\" first"); return false; }
  if (WiFi.status() != WL_CONNECTED) { Serial.println("gemini: no Wi-Fi"); return false; }
  tls.stop();
  tls.setCACert(GOOGLE_ROOT_CAS);
  tls.setHandshakeTimeout(15);
  uint32_t t0 = millis();
  if (!tls.connect(GEM_HOST, 443)) { Serial.println("gemini: can't connect (TLS)"); return false; }
  uint8_t k[16]; for (int i = 0; i < 16; i += 4) { uint32_t r = esp_random(); memcpy(k + i, &r, 4); }
  unsigned char key64[32]; size_t kl = 0;
  mbedtls_base64_encode(key64, sizeof(key64), &kl, k, 16); key64[kl] = 0;
  String req = String("GET ") + GEM_PATH + apiKey + " HTTP/1.1\r\nHost: " + GEM_HOST +
               "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + (char*)key64 +
               "\r\nSec-WebSocket-Version: 13\r\n\r\n";
  tls.print(req);
  String status; bool first = true; String line;            // read the HTTP answer's headers
  uint32_t t1 = millis();
  while (millis() - t1 < 8000) {
    int c = tls.read();
    if (c < 0) { if (!tls.connected()) break; delay(1); continue; }
    if (c == '\n') {
      line.trim();
      if (first) { status = line; first = false; }
      if (line.isEmpty()) break;
      line = "";
    } else line += (char)c;
  }
  if (status.indexOf(" 101") < 0) {
    Serial.printf("gemini: refused: %s\n", status.length() ? status.c_str() : "(no answer)");
    tls.stop(); return false;
  }
  wsOpen = true; setupDone = false; msgLen = 0;
  String setup = String("{\"setup\":{\"model\":\"models/") + modelName + "\","
    "\"generationConfig\":{\"responseModalities\":[\"AUDIO\"]},"
    "\"systemInstruction\":{\"parts\":[{\"text\":\"" + SYSTEM_PROMPT +
      " RESPOND IN " + language + ". YOU MUST RESPOND UNMISTAKABLY IN " + language +
      ", from the very first word, whatever language the audio seems to be in." + placeNote() + "\"}]},"
    "\"realtimeInputConfig\":{\"automaticActivityDetection\":{\"disabled\":true}},"
    "\"inputAudioTranscription\":{},\"outputAudioTranscription\":{}" + "," + toolsJson() + "}}";
  if (!wsSendText(setup)) return false;
  Serial.printf("gemini: connected in %lu ms, setting up %s\n", millis() - t0, modelName.c_str());
  lastUse = millis();
  return true;
}


// ---- incoming messages (JSON, scanned by hand: no big JSON document in RAM) ----
// copies the JSON string that starts at the quote 'q' into 'out'; returns the end
const char* jsonString(const char* q, String& out) {
  const char* p = q + 1;
  while (*p && *p != '"') {
    if (*p == '\\' && p[1]) {
      p++;
      switch (*p) {
        case 'n': out += ' '; break;
        case 't': out += ' '; break;
        case 'u': {                              // \uXXXX -> UTF-8 (accents, emoji)
          uint32_t c = strtoul(String(p + 1).substring(0, 4).c_str(), nullptr, 16);
          p += 4;
          if (c >= 0xD800 && c < 0xDC00 && p[1] == '\\' && p[2] == 'u') {   // surrogate pair
            uint32_t lo = strtoul(String(p + 3).substring(0, 4).c_str(), nullptr, 16);
            c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
            p += 6;
          }
          char u[5] = {0};
          if (c < 0x80) u[0] = c;
          else if (c < 0x800) { u[0] = 0xC0 | (c >> 6); u[1] = 0x80 | (c & 0x3F); }
          else if (c < 0x10000) { u[0] = 0xE0 | (c >> 12); u[1] = 0x80 | ((c >> 6) & 0x3F); u[2] = 0x80 | (c & 0x3F); }
          else { u[0] = 0xF0 | (c >> 18); u[1] = 0x80 | ((c >> 12) & 0x3F); u[2] = 0x80 | ((c >> 6) & 0x3F); u[3] = 0x80 | (c & 0x3F); }
          out += u;
          break;
        }
        default: out += *p;
      }
    } else out += *p;
    p++;
  }
  return p;
}

void endSaid() { if (saidOpen) { Serial.println(); saidOpen = false; } }   // finish the "gemini:" line

void collectText(const char* m, const char* field, String& into) {
  const char* p = m;
  while ((p = strstr(p, field))) {
    const char* t = strstr(p, "\"text\"");
    if (!t) return;
    const char* q = strchr(t + 6, '"');
    if (!q) return;
    p = jsonString(q, into);
  }
}

// prints a message from Gemini with each "data":"<base64>" shortened to its length
// prints a message from Gemini, with a time stamp and each "data": "<base64>"
// shortened to its length (the server's JSON comes with spaces and new lines)
void printRaw(const char* m) {
  Serial.printf("raw %lu: ", millis());
  const char* p = m;
  for (;;) {
    const char* d = strstr(p, "\"data\"");
    if (!d) break;
    const char* q = strchr(d + 6, '"');            // opening quote of the value
    if (!q) break;
    const char* e = strchr(q + 1, '"');
    if (!e) break;
    Serial.write((const uint8_t*)p, q + 1 - p);
    Serial.printf("<%u chars>", (unsigned)(e - q - 1));
    p = e;
  }
  Serial.println(p);
}

void handleMessage(char* m) {
  if (rawLog) { endSaid(); printRaw(m); }
  if (strstr(m, "\"setupComplete\"")) { setupDone = true; Serial.println("gemini: ready"); }
  if (strstr(m, "\"toolCall\"")) { endSaid(); handleToolCall(m); return; }
  char* p = m;
  while ((p = strstr(p, "\"inlineData\""))) {              // reply audio, base64
    char* d = strstr(p, "\"data\"");
    if (!d) break;
    char* q = strchr(d + 6, '"');
    if (!q) break;
    q++;
    char* e = strchr(q, '"');
    if (!e) break;
    size_t L = 0;
    for (char* s = q; s < e; s++) if (*s != '\\') q[L++] = *s;   // (in case "/" comes escaped)
    if (ensureBuf((void**)&pcmTmp, &pcmCap, L * 3 / 4 + 4)) {
      size_t olen = 0;
      if (mbedtls_base64_decode(pcmTmp, pcmCap, &olen, (const unsigned char*)q, L) == 0) {
        if (!micOpen) {
          if (askedAt) { endSaid(); Serial.printf("  (first answer audio after %lu ms)\n", millis() - askedAt); askedAt = 0; }
          ringPush((const int16_t*)pcmTmp, olen / 2);
          replyDone = false;
        }
      }
    }
    p = e + 1;
  }
  collectText(m, "\"inputTranscription\"", heardText);
  // the answer's words are printed as they arrive (what you heard so far, first)
  size_t had = saidText.length();
  collectText(m, "\"outputTranscription\"", saidText);
  if (saidText.length() > had) {
    if (!saidOpen) {
      heardText.trim();
      if (heardText.length()) { Serial.printf("you:    %s\n", heardText.c_str()); heardText = ""; }
      Serial.print("gemini: ");
      saidOpen = true;
      String first = saidText.substring(had); first.trim();   // (no leading space)
      Serial.print(first);
    } else Serial.print(saidText.substring(had));
  }
  if (strstr(m, "\"interrupted\"")) ringFlush();
  if (strstr(m, "\"turnComplete\"")) {
    replyDone = true;
    endSaid();
    heardText.trim();
    if (heardText.length()) Serial.printf("you:    %s\n", heardText.c_str());
    heardText = ""; saidText = "";
    if (state == WAITING) state = IDLE;
  }
  if (strstr(m, "\"goAway\"")) Serial.println("gemini: the server will end this session soon");
}

void wsPoll() {
  if (!wsOpen) return;
  if (!tls.connected()) { wsClose("connection lost"); return; }
  while (wsOpen && tls.available() >= 2) {
    uint8_t h[2];
    if (!readExact(h, 2)) { wsClose("read failed"); return; }
    bool fin = h[0] & 0x80; uint8_t op = h[0] & 0x0F;
    uint64_t len = h[1] & 0x7F;
    if (len == 126) { uint8_t b[2]; if (!readExact(b, 2)) { wsClose("read failed"); return; } len = (b[0] << 8) | b[1]; }
    else if (len == 127) { uint8_t b[8]; if (!readExact(b, 8)) { wsClose("read failed"); return; }
      len = 0; for (int i = 0; i < 8; i++) len = (len << 8) | b[i]; }
    uint8_t mk[4] = {0}; bool masked = h[1] & 0x80;
    if (masked && !readExact(mk, 4)) { wsClose("read failed"); return; }
    if (op >= 0x8) {                                         // control frame (<= 125 bytes)
      uint8_t c[128]; size_t n = len > 125 ? 125 : len;
      if (!readExact(c, n)) { wsClose("read failed"); return; }
      c[n] = 0;
      if (op == 0x9) wsSend(c, n, 0xA);                      // ping -> pong
      else if (op == 0x8) {                                  // close: code + reason
        int code = n >= 2 ? (c[0] << 8) | c[1] : 0;
        String why = n > 2 ? String((const char*)c + 2) : String("");
        Serial.printf("gemini: closed by the server (%d) %s\n", code, why.c_str());
        wsClose("server");
      }
      continue;
    }
    if (len > 4 * 1024 * 1024 || !ensureBuf((void**)&msgBuf, &msgCap, msgLen + len + 1)) {
      wsClose("message too big"); return;
    }
    if (!readExact((uint8_t*)msgBuf + msgLen, len)) { wsClose("read failed"); return; }
    if (masked) for (size_t i = 0; i < len; i++) msgBuf[msgLen + i] ^= mk[i & 3];
    msgLen += len;
    if (fin) { msgBuf[msgLen] = 0; handleMessage(msgBuf); msgLen = 0; }
  }
}

bool ensureSession() {
  if (wsOpen && setupDone) return true;
  if (!wsOpen && !wsConnect()) return false;
  uint32_t t0 = millis();
  while (wsOpen && !setupDone && millis() - t0 < 8000) { wsPoll(); delay(2); }
  if (!setupDone) { Serial.println("gemini: setup didn't complete"); wsClose("setup"); return false; }
  return true;
}

// ============================================================ talking
void sendAudioChunk(const int16_t* pcm, int n) {
  static String js;
  static unsigned char b64[4400];
  size_t ol = 0;
  mbedtls_base64_encode(b64, sizeof(b64), &ol, (const unsigned char*)pcm, n * 2);
  b64[ol] = 0;
  js = "{\"realtimeInput\":{\"audio\":{\"data\":\"";
  js += (const char*)b64;
  js += "\",\"mimeType\":\"audio/pcm;rate=16000\"}}}";
  wsSendText(js);
}

// speaker amp: on while there is something to play.
// Called from loop() and from every loop that waits (so the answer is never muted).
// The amp stays on 10 s after the last sound: switching it off pops, loud enough for the
// mic to take as speech during the follow-up window.
const uint32_t AMP_HOLD_MS = 10000;
bool speakerBusy() { return playing || ringCount() > 0; }
void ampService() {
  if (speakerBusy()) { lastSound = millis(); ampOn(true); }
  else if (ampIsOn && millis() - lastSound > AMP_HOLD_MS) ampOn(false);
}

void startTurn() {                                 // a question begins
  ringFlush(); replyDone = true;                   // cut off the answer if one was playing
  micOpen = true;
  wsSendText("{\"realtimeInput\":{\"activityStart\":{}}}");
  endSaid();
  heardText = ""; saidText = "";
  state = TALKING;
}

void endTurn(uint32_t t0, int peak) {              // the question is complete
  wsSendText("{\"realtimeInput\":{\"activityEnd\":{}}}");
  micOpen = false;
  ampOn(true); lastSound = millis();               // amp awake before the answer: no clipped start
  askedAt = millis();
  Serial.printf("thinking... (%.1f s of audio, peak %d)\n", (millis() - t0) / 1000.0, peak);
  if (peak < 300) Serial.println("  (very quiet - try \"gain\" / \"boost\", or the \"mic\" test)");
  state = WAITING; lastUse = millis();
  followUp = true;                                 // listen for a follow-up after the answer
  wakeHeard = false;                               // ("Hi ESP" said during the question: ignore)
}

void talk() {                                      // BOOT / screen held: stream the mic until let go
  followUp = false;
  ringFlush(); replyDone = true;
  uint32_t pos = micHead;                          // from the moment of the press
  uint32_t pressed = millis();
  while (talkHeld() && millis() - pressed < 300) delay(10);
  if (millis() - pressed < 300) return;            // a tap or a touch glitch: not a question
  Serial.println("listening... (let go when you're done)");
  if (!ensureSession()) { while (talkHeld()) delay(10); return; }
  startTurn();
  static int16_t pcm[1600];                        // 100 ms at 16 kHz
  uint32_t t0 = millis(); int peak = 0, pk;
  while (talkHeld() && wsOpen && millis() - t0 < MAX_TALK_MS) {
    readMicAt(pos, pcm, 1600, &pk); peak = max(peak, pk);
    sendAudioChunk(pcm, 1600);
    wsPoll();
  }
  endTurn(t0, peak);
  while (talkHeld()) delay(10);
}

// Hands-free: waits up to waitMs (of audio from 'pos') for speech, then sends it -
// from 0.5 s before it began - until 1 s below the "vad" level. Returns true if a
// question went out. A press or "Hi ESP" stops the waiting (they take over); so does
// answer audio arriving during a follow-up wait.
bool listenTurn(uint32_t pos, uint32_t waitMs, bool followUpWait = false) {
  static int16_t pcm[1600];                        // 100 ms
  const uint32_t from = pos;
  int loud = 0;
  for (;;) {                                       // 1. wait for speech
    if (talkHeld() || wakeHeard) return false;
    int rms = readMicAt(pos, pcm, 1600);
    wsPoll();
    ampService();
    // a follow-up wait gives way as soon as Gemini (still) has something to say:
    // listening resumes after that has played
    if (followUpWait && speakerBusy()) { followUp = true; return false; }
    // speech: over the vad level for 0.2 s - for a follow-up, 1.5 x louder for 0.4 s
    // (said to it, not background talk or a TV)
    int level = followUpWait ? vadLevel * 3 / 2 : vadLevel;
    if (rms > level) { if (++loud >= (followUpWait ? 4 : 2)) break; } else loud = 0;
    if ((pos - from) / 16 > waitMs) return false;
  }
  pos -= min<uint32_t>(pos - from, 8000);          // back up 0.5 s: the first syllable too
  if (!ensureSession()) return false;
  startTurn();
  uint32_t t0 = millis(); int peak = 0, quiet = 0, pk;
  while (wsOpen && millis() - t0 < MAX_TALK_MS) {  // 2. send it until 1 s of quiet
    int rms = readMicAt(pos, pcm, 1600, &pk); peak = max(peak, pk);
    sendAudioChunk(pcm, 1600);
    wsPoll();
    if (rms > vadLevel) quiet = 0; else if (++quiet >= 10) break;
  }
  endTurn(t0, peak);
  return true;
}

void beep() {                                      // short "I'm listening" beep
  for (int i = 0; i < SPK_RATE * 12 / 100; i++) {
    float env = min(1.0f, min(i, SPK_RATE * 12 / 100 - i) / 120.0f);   // no clicks
    int16_t s = (int16_t)(7000 * env * sinf(2 * PI * 1200 * i / SPK_RATE));
    ringPush(&s, 1);
  }
  replyDone = true;
}

void onWake() {                                    // "Hi ESP" heard
  wakeHeard = false;
  if (state == TALKING) return;
  if (speakerBusy()) { Serial.println("(\"Hi ESP\" ignored while it talks - press to cut it off)"); return; }
  followUp = false;
  ringFlush();                                     // cut off the answer if one was playing
  Serial.println("\"Hi ESP\" - listening...");
  ampOn(true); lastSound = millis();
  beep();
  uint32_t pos = micHead + 16000 * 3 / 10;         // start listening after the beep
  if (!ensureSession()) return;                    // (connects while you talk: the ring keeps it)
  if (!listenTurn(pos, 6000)) Serial.println("  (no question heard)");
}

void ask(const String& text) {                     // a typed question
  if (!ensureSession()) return;
  ringFlush();
  endSaid(); heardText = ""; saidText = "";
  String t = text; t.replace("\\", "\\\\"); t.replace("\"", "\\\"");
  wsSendText(String("{\"clientContent\":{\"turns\":[{\"role\":\"user\",\"parts\":[{\"text\":\"") + t + "\"}]}],\"turnComplete\":true}}");
  askedAt = millis();
  Serial.println("thinking...");
  state = WAITING; lastUse = millis();
}

// ============================================================ Wi-Fi, commands, setup
void wifiStart() {
  String ssid = wifiSsid, pass = wifiPass;
  if (ssid.isEmpty()) {                            // none of our own: borrow ClockNest's
    Preferences cn;
    if (cn.begin("clocknest", true)) { ssid = cn.getString("ssid", ""); pass = cn.getString("pass", ""); cn.end(); }
    if (ssid.length()) Serial.println("wifi: using the network ClockNest saved");
  }
  if (ssid.isEmpty()) { Serial.println("wifi: no network - \"ssid <name>\" then \"pass <password>\""); return; }
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);                            // power saving adds latency and audio dropouts
  WiFi.begin(ssid.c_str(), pass.c_str());
  Serial.printf("wifi: connecting to \"%s\"", ssid.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) { delay(250); Serial.print('.'); }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf(" ok, %s (%d dBm)\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
    configTzTime(tzInfo.c_str(), "pool.ntp.org", "time.google.com");
  } else Serial.println(" failed (\"wifi\" retries)");
}

void tone440() {
  ringFlush();
  for (int i = 0; i < SPK_RATE; i++) { int16_t s = (int16_t)(8000 * sinf(2 * PI * 440 * i / SPK_RATE)); ringPush(&s, 1); }
  replyDone = true;
}

void micTest() {
  Serial.println("mic: 2 s - stay quiet for a moment, then say something");
  static int16_t pcm[1600];
  uint32_t pos = micHead;
  int peak = 0, lo = 99999, hi = 0, pk;
  for (int k = 0; k < 20; k++) {
    int rms = readMicAt(pos, pcm, 1600, &pk);
    peak = max(peak, pk); lo = min(lo, rms); hi = max(hi, rms);
  }
  Serial.printf("mic: peak %d; level (rms per 0.1 s) quietest %d, loudest %d   (gain %d, boost %d)\n",
                peak, lo, hi, micGain, micBoost);
  Serial.printf("     speech should peak around 3000-20000. Speech detection (vad) is %d:\n", vadLevel);
  Serial.printf("     it should sit well above the quiet level and below your speech - about %d here\n",
                max(lo * 3, (lo + hi) / 4));
}

void printStatus() {
  Serial.printf("WS35_GeminiLive %s\n", GL_VERSION);
  Serial.printf("wifi:   %s", WiFi.status() == WL_CONNECTED ? "connected" : "not connected");
  if (WiFi.status() == WL_CONNECTED) Serial.printf(" to \"%s\", %s, %d dBm", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), WiFi.RSSI());
  Serial.println();
  Serial.printf("gemini: key %s, model %s, language %s, session %s\n", apiKey.isEmpty() ? "not set" : "set",
                modelName.c_str(), language.c_str(), wsOpen ? (setupDone ? "open" : "setting up") : "closed");
  Serial.printf("audio:  %s, vol %d, mic gain %d (%d dB), boost %d (%d dB)\n", audioOk ? "ok" : "NOT RUNNING",
                volPct, micGain, micGain * 3, micBoost, micBoost * 6);
  Serial.printf("wake:   %s\n", !srRunning ? "not running (Partition Scheme \"ESP SR 16M\"?)"
                          : wakeOn ? "listening for \"Hi ESP\"" : "off (\"wake on\")");
  Serial.printf("listen: speech detection level %d, follow-up window %d s\n", vadLevel, followS);
  { time_t n = time(nullptr); struct tm t; localtime_r(&n, &t); char b[40];
    strftime(b, sizeof(b), "%a %b %d %H:%M %Z", &t);
    Serial.printf("time:   %s (%s)%s\n", n > 1700000000 ? b : "not set yet", tzInfo.c_str(),
                  place.length() ? (", place: " + place).c_str() : ""); }
  Serial.printf("nest:   %s\n", nestReady() ? "signed in (ClockNest's sign-in)" : "not set up - sign in with ClockNest first");
  Serial.printf("memory: internal %u free, PSRAM %u free\n",
                heap_caps_get_free_size(MALLOC_CAP_INTERNAL), heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

void printHelp() {
  Serial.println("say \"Hi ESP\", or hold BOOT (or touch the screen) and talk; let go for the answer");
  Serial.println("wifi:   ssid <name> | pass <password> | pass (open network) | wifi");
  Serial.println("gemini: key <API key> | model <name> | lang <language> | ask <text> | bye");
  Serial.println("nest:   nest (read it now; ask Gemini to read or change it)");
  Serial.println("audio:  vol <0-100> | gain <0-10> | boost <0-7> | mic | tone");
  Serial.println("listen: wake on|off | vad <level> | follow <seconds>");
  Serial.println("time:   tz <POSIX time zone>");
  Serial.println("other:  status | raw (show Gemini's messages) | help");
}

void handleCommand(String raw) {
  raw.trim();
  String in = raw; in.toLowerCase();
  if (in.isEmpty()) return;
  if (in.startsWith("ssid ")) {
    wifiSsid = raw.substring(5); wifiSsid.trim(); prefs.putString("ssid", wifiSsid);
    Serial.printf("wifi: network \"%s\" saved - now \"pass <password>\" (just \"pass\" for an open network)\n", wifiSsid.c_str());
  } else if (in == "pass" || in.startsWith("pass ")) {
    wifiPass = in == "pass" ? String("") : raw.substring(5); wifiPass.trim();
    prefs.putString("pass", wifiPass);
    Serial.println(wifiPass.length() ? "wifi: password saved" : "wifi: open network (no password)");
    WiFi.disconnect(true); wifiStart();
  } else if (in == "wifi") {
    WiFi.disconnect(true); wifiStart();
  } else if (in.startsWith("key ")) {
    apiKey = raw.substring(4); apiKey.trim(); prefs.putString("key", apiKey);
    Serial.println("gemini: API key saved (it stays on the board)");
    wsClose("new key");
  } else if (in.startsWith("model ")) {
    modelName = raw.substring(6); modelName.trim(); prefs.putString("model", modelName);
    Serial.printf("gemini: model %s (from the next session)\n", modelName.c_str());
    wsClose("new model");
  } else if (in.startsWith("lang ")) {
    language = raw.substring(5); language.trim(); prefs.putString("lang", language);
    Serial.printf("gemini: answers in %s (from the next session)\n", language.c_str());
    wsClose("new language");
  } else if (in.startsWith("vol ")) {
    volPct = constrain(raw.substring(4).toInt(), 0, 100); prefs.putInt("vol", volPct);
    setVolume(volPct);
    Serial.printf("audio: volume %d\n", volPct);
  } else if (in.startsWith("gain ")) {
    micGain = constrain(raw.substring(5).toInt(), 0, 10); prefs.putInt("gain", micGain);
    setMicGain();
    Serial.printf("audio: mic gain %d (%d dB)\n", micGain, micGain * 3);
  } else if (in.startsWith("boost ")) {
    micBoost = constrain(raw.substring(6).toInt(), 0, 7); prefs.putInt("boost", micBoost);
    setMicGain();
    Serial.printf("audio: mic boost %d (%d dB)\n", micBoost, micBoost * 6);
  } else if (in == "wake on" || in == "wake off") {
    wakeOn = in == "wake on"; prefs.putBool("wake", wakeOn);
    Serial.printf("wake: \"Hi ESP\" %s\n", wakeOn ? (srRunning ? "on" : "on (but the wake word isn't running - see status)") : "off");
  } else if (in.startsWith("follow ")) {
    followS = constrain(raw.substring(7).toInt(), 0, 10); prefs.putInt("follow", followS);
    Serial.printf("listen: follow-up window %d s%s\n", followS, followS ? "" : " (off)");
  } else if (in.startsWith("tz ")) {
    tzInfo = raw.substring(3); tzInfo.trim(); prefs.putString("tz", tzInfo);
    setenv("TZ", tzInfo.c_str(), 1); tzset();
    Serial.printf("time: zone %s\n", tzInfo.c_str());
  } else if (in.startsWith("vad ")) {
    vadLevel = constrain(raw.substring(4).toInt(), 50, 20000); prefs.putInt("vad", vadLevel);
    Serial.printf("listen: speech detection level %d\n", vadLevel);
  } else if (in == "mic") micTest();
  else if (in == "tone") { tone440(); Serial.println("audio: 1 s of 440 Hz"); }
  else if (in.startsWith("ask ")) ask(raw.substring(4));
  else if (in == "nest") {
    NestNow n; String e = nestRead(n);
    if (e.length()) Serial.println("nest: " + e);
    else { JsonDocument d; nestToJson(n, d.to<JsonObject>()); String o; serializeJson(d, o); Serial.println("nest: " + o); }
  }
  else if (in == "bye") wsClose("bye");
  else if (in == "raw" || in == "raw on" || in == "raw off") {
    rawLog = in == "raw" ? !rawLog : in == "raw on";
    Serial.printf("raw: Gemini's messages %s\n", rawLog ? "shown (audio data shortened) - \"raw\" again to stop" : "hidden");
  }
  else if (in == "status") printStatus();
  else printHelp();
}

void setup() {
  Serial.setTxBufferSize(4096);                    // long answers: don't drop text on the USB port
  Serial.begin(115200);
  delay(1500);                                     // (time for the USB serial port to appear)
  Serial.printf("\nWS35_GeminiLive %s\n", GL_VERSION);
  if (!psramFound()) Serial.println("!! no PSRAM - set Tools > PSRAM to \"OPI PSRAM\"");
  mbedtls_platform_set_calloc_free(tlsCalloc, free);
  pinMode(PIN_TALK, INPUT_PULLUP);
  pinMode(PIN_BACKLIGHT, OUTPUT); digitalWrite(PIN_BACKLIGHT, LOW);   // screen stays dark

  prefs.begin("gemlive", false);
  wifiSsid  = prefs.getString("ssid", "");
  wifiPass  = prefs.getString("pass", "");
  apiKey    = prefs.getString("key", "");
  modelName = prefs.getString("model", "gemini-3.8-live");
  language  = prefs.getString("lang", "English");
  volPct    = prefs.getInt("vol", 85);
  micGain   = prefs.getInt("gain", 10);
  micBoost  = prefs.getInt("boost", 5);
  wakeOn    = prefs.getBool("wake", true);
  followS   = constrain(prefs.getInt("follow", 5), 0, 10);
  tzInfo    = prefs.getString("tz", "PST8PDT,M3.2.0,M11.1.0");
  setenv("TZ", tzInfo.c_str(), 1); tzset();
  { Preferences cn; if (cn.begin("clocknest", true)) { place = cn.getString("wxPlace", ""); cn.end(); } }
  vadLevel  = prefs.getInt("vad", 500);

  ring = (int16_t*)heap_caps_malloc(RING_SAMPLES * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  micRing = (int16_t*)heap_caps_calloc(MIC_RING, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!ring || !micRing) { Serial.println("!! no memory for the audio buffer"); for (;;) delay(1000); }

  Wire.begin(PIN_SDA, PIN_SCL, 400000);
  expanderInit();
  if (!codecInit()) Serial.println("!! audio codec (ES8311) not found");
  else {
    i2s.setPins(13 /*BCLK*/, 15 /*LRCK*/, 16 /*DOUT -> codec*/, 14 /*DIN <- codec*/, 12 /*MCLK*/);
    if (!i2s.begin(I2S_MODE_STD, I2S_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO))
      Serial.println("!! I2S start failed");
    else {
      audioOk = true;
      setVolume(volPct);
      setMicGain();
      xTaskCreatePinnedToCore(audioTask, "audio", 4096, nullptr, 5, nullptr, 0);
      xTaskCreatePinnedToCore(micTask, "mic", 4096, nullptr, 6, nullptr, 1);
    }
  }

  nestLoadCreds();
  Serial.println(nestReady() ? "nest: using ClockNest's sign-in" : "nest: no sign-in on this board (ClockNest's nest_auth.py) - Nest functions off");
  wifiStart();
  if (apiKey.isEmpty()) Serial.println("gemini: no API key yet - \"key <your key>\" (Google AI Studio)");
  if (audioOk) {
    esp_err_t e = gl_sr_start(srFill, nullptr, srWake, nullptr);
    srRunning = e == ESP_OK;
    if (srRunning) Serial.printf("wake: listening for \"Hi ESP\" (%s)%s\n", gl_sr_wake_word(), wakeOn ? "" : " - off for now (\"wake on\")");
    else Serial.printf("wake: no wake word (%s) - is the Partition Scheme \"ESP SR 16M\"? Push-to-talk still works\n",
                       e == ESP_ERR_NOT_FOUND ? "no voice model in flash" : esp_err_to_name(e));
  }
  printHelp();
}

void loop() {
  static String line;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') { if (line.length()) handleCommand(line); line = ""; }
    else if (line.length() < 300) line += c;
  }
  if (audioOk && talkHeld()) {
    delay(20);
    if (talkHeld()) talk();
  }
  if (wakeHeard) { if (wakeOn) onWake(); else wakeHeard = false; }
  wsPoll();
  // follow-up: once the answer has finished playing, listen a few seconds for another question
  if (followUp && !followS) followUp = false;
  if (followUp && state == IDLE && !speakerBusy() && millis() - lastSound > 600) {
    followUp = false;
    Serial.println("(listening for a follow-up...)");
    if (!listenTurn(micHead, followS * 1000, true) && !followUp)
      Serial.println(wakeOn && srRunning ? "(waiting for \"Hi ESP\")" : "(done)");
  }
  ampService();
  if (wsOpen && speakerBusy()) lastUse = millis();
  if (wsOpen && state == IDLE && millis() - lastUse > SESSION_IDLE_MS) wsClose("idle");
  delay(2);
}
