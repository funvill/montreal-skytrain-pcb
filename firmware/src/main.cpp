// Montréal métro LED map firmware (ported from the Vancouver SkyTrain v3 board)
// One WS2812B (XL-1615RGBC) per station, 73 LEDs total.
// Index tables are GENERATED from input/montreal-schematic-square.json by
// tools/export_placement.py -> include/firmware_tables.h. Regenerate after
// any layout/chain change; never edit the tables by hand.
//
// Board: any XIAO module on the back (U1, DNP footprint). Pin assignments
// read off the PCB itself, not assumed - XIAO pad -> net:
//   pad 8  = D7 -> LED_IN, straight into LED1 DI (no level shifter on v3)
//   pad 1  = D0 -> BUTTON_01 (SW1)      pad 3 = D2 -> BUTTON_03 (SW3)
//   pad 2  = D1 -> BUTTON_02 (SW2)      pad 4 = D3 -> BUTTON_04 (SW4)
//   pad 13 = GND, pad 14 = 5V (VBUS) -> the LED +5V rail
// The switches are DNP; their pins idle high on the internal pull-ups.
// D7 is GPIO20 on the ESP32-C3 (GPIO1 on the RP2040) - the name is what
// matters, the core maps it to the right GPIO per board.

#include <Arduino.h>
#include "FastLED.h"
#include "firmware_tables.h"

constexpr uint8_t PIN_LED_DATA = D7;
constexpr uint8_t PIN_BTN_MODE = D0;    // SW1
constexpr uint8_t PIN_BTN_BRIGHT = D1;  // SW2
constexpr uint8_t PIN_BTN_SPEED = D2;   // SW3
constexpr uint8_t PIN_BTN_LINE = D3;    // SW4
// The XIAO's own BOOT button. Only a boot-mode strap while RESET is
// released; once the sketch is running it is an ordinary input with an
// on-module pull-up, so it doubles as the settings button. (The RP2040
// XIAO's BOOT button is on the flash chip-select and can't be read.)
#if defined(CONFIG_IDF_TARGET_ESP32C3)
#define HAS_BOOT_BUTTON 1
constexpr uint8_t PIN_BTN_BOOT = 9;     // GPIO9
#endif
const uint32_t BAUD_RATE = 115200;
const uint8_t BUILD_NUMBER = 8;

// Bring-up staging. The LED driver is brought up from loop() rather than
// setup() so the heartbeat below starts printing before the RMT driver is
// touched: on a USB-CDC board the boot banner is gone before a monitor can
// attach, so "which stage did it reach" is the only thing you can actually
// read back. 0 = booted, 1 = FastLED up, 2 = chain tested, 3 = animating.
volatile uint8_t stage = 0;
const uint32_t LED_INIT_DELAY_MS = 4000;   // let USB CDC enumerate first

CRGB leds[NUM_LEDS];     // what is shown (keeps the fading tail)
CRGB frame[NUM_LEDS];    // this frame's trains, drawn fresh each time

uint8_t brightness = 32;

// 73 LEDs at full white would pull ~4.4 A; the board is fed from the XIAO's
// USB connector, so cap well under what a PC port and the module's VBUS
// trace will carry. Raise it when running from a dedicated 5 V supply on
// the +5V test point.
const uint32_t MAX_MILLIAMPS = 900;

// ---- Train motion -------------------------------------------------------
// Real trains are compressed in time (a ~2 min hop becomes ~1 s) but keep
// their shape: stop at a station, pull away slowly, run, brake into the
// next station. Between stations the light is shared by the two LEDs in
// proportion to where the train is, so it glides instead of jumping.
// Every dwell and run gets a little random variation so trains drift in
// and out of step the way a real line does, and a train will not leave
// for a station another train (same line, same direction) is still at.
const uint16_t RUN_MS = 1100;          // station-to-station run, average
const uint16_t DWELL_MS = 1400;        // stop at a station, average
const uint16_t TERMINUS_MS = 3500;     // layover before turning back
const uint8_t JITTER_PCT = 25;         // +/- random spread on the above
const uint8_t TAIL_FADE = 14;          // per frame; bigger = shorter tail
const uint8_t BASE_GLOW = 0;           // 0 = off; ~40 shows the lines faintly
const uint16_t FRAME_MS = 16;          // ~60 fps

// The BOOT button (and SW3) cycle these: percent of the times above,
// lower = faster. Starts at the first.
const uint8_t SPEED_STEPS[] = {100, 70, 50, 140};
uint8_t speedStep = 0;

// STM line colours
const CRGB COLOR_GREEN = CRGB(0x00, 0x8E, 0x4F);
const CRGB COLOR_ORANGE = CRGB(0xEF, 0x81, 0x22);
const CRGB COLOR_YELLOW = CRGB(0xFF, 0xE3, 0x00);
const CRGB COLOR_BLUE = CRGB(0x00, 0x83, 0xCA);

const int MAX_TRAINS = 4;

struct Train {
  int at;              // station cursor the train is at / leaving from
  int dir;             // +1 / -1 along the route
  bool moving;         // false = dwelling at 'at'
  uint32_t since;      // ms the current dwell/run started
  uint32_t length;     // ms the current dwell/run lasts
};

struct Route {
  const int *idx;      // LED index per station along the route
  int count;
  CRGB color;
  int trains;          // simultaneous trains on this route
  Train t[MAX_TRAINS];
};

Route routes[] = {
  {LINE_GREEN, LINE_GREEN_COUNT, COLOR_GREEN, 4, {}},
  {LINE_ORANGE, LINE_ORANGE_COUNT, COLOR_ORANGE, 4, {}},
  {LINE_YELLOW, LINE_YELLOW_COUNT, COLOR_YELLOW, 1, {}},
  {LINE_BLUE, LINE_BLUE_COUNT, COLOR_BLUE, 2, {}},
};
const int ROUTE_COUNT = sizeof(routes) / sizeof(routes[0]);

// Power-on chain check: walk one lit LED from the first to the last, then
// flash every LED once. On a new board this shows at a glance that all 73
// are alive and in chain order - if the walk stops part way, the break is
// at the LED it stopped on.
void chainSelfTest() {
  for (int i = 0; i < NUM_LEDS; i++) {
    fill_solid(leds, NUM_LEDS, CRGB::Black);
    leds[i] = CRGB::White;
    FastLED.show();
    delay(18);
  }
  for (int f = 0; f < 2; f++) {
    fill_solid(leds, NUM_LEDS, CRGB::White);
    FastLED.show();
    delay(120);
    fill_solid(leds, NUM_LEDS, CRGB::Black);
    FastLED.show();
    delay(120);
  }
}

void setup() {
  Serial.begin(BAUD_RATE);
#if defined(ARDUINO_ARCH_ESP32)
  Serial.setTxTimeoutMs(0);   // never block waiting for a USB host to attach
#endif
  Serial.println("Montreal metro map build " + String(BUILD_NUMBER));

  pinMode(PIN_BTN_MODE, INPUT_PULLUP);
  pinMode(PIN_BTN_BRIGHT, INPUT_PULLUP);
  pinMode(PIN_BTN_SPEED, INPUT_PULLUP);
  pinMode(PIN_BTN_LINE, INPUT_PULLUP);
#ifdef HAS_BOOT_BUTTON
  pinMode(PIN_BTN_BOOT, INPUT_PULLUP);
#endif
}

// base time scaled by the speed setting, with +/- JITTER_PCT randomness
uint32_t vary(uint32_t base) {
  uint32_t ms = base * SPEED_STEPS[speedStep] / 100;
  long spread = (long)ms * JITTER_PCT / 100;
  return ms + random(-spread, spread + 1);
}

void startLeds() {
  FastLED.addLeds<WS2812B, PIN_LED_DATA, GRB>(leds, NUM_LEDS);
  FastLED.setBrightness(brightness);
  // USB powered: hard cap regardless of brightness/animation choices
  FastLED.setMaxPowerInVoltsAndMilliamps(5, MAX_MILLIAMPS);
  // No temporal dithering: at low global brightness a fading tail sits
  // below one output step, and dithering then blinks the LED on and off
  // to fake the in-between level - a visible flash at the station a
  // train has just left.
  FastLED.setDither(DISABLE_DITHER);

  uint32_t now = millis();
  for (int r = 0; r < ROUTE_COUNT; r++) {
    Route &rt = routes[r];
    for (int i = 0; i < rt.trains; i++) {
      Train &tr = rt.t[i];
      tr.at = (rt.count * i) / rt.trains;   // spread out along the line
      tr.dir = (i % 2 == 0) ? 1 : -1;       // alternate directions
      tr.moving = false;
      tr.since = now;
      tr.length = random(DWELL_MS);         // stagger the first departures
    }
  }
}

// Is another same-direction train at, or heading into, station 'pos'?
bool stationTaken(const Route &rt, int self, int pos, int dir) {
  for (int i = 0; i < rt.trains; i++) {
    if (i == self) continue;
    const Train &o = rt.t[i];
    if (o.dir != dir) continue;
    if (o.at == pos || (o.moving && o.at + o.dir == pos)) return true;
  }
  return false;
}

void updateTrains(uint32_t now) {
  for (int r = 0; r < ROUTE_COUNT; r++) {
    Route &rt = routes[r];
    for (int i = 0; i < rt.trains; i++) {
      Train &tr = rt.t[i];
      if (now - tr.since < tr.length) continue;
      if (tr.moving) {                       // arrived
        tr.at += tr.dir;
        tr.moving = false;
        tr.since = now;
        bool terminus = (tr.at + tr.dir < 0) || (tr.at + tr.dir >= rt.count);
        tr.length = vary(terminus ? TERMINUS_MS : DWELL_MS);
      } else {                               // dwell over: depart
        if (tr.at + tr.dir < 0 || tr.at + tr.dir >= rt.count) tr.dir = -tr.dir;
        if (stationTaken(rt, i, tr.at + tr.dir, tr.dir)) {
          tr.since = now;                    // held at the platform
          tr.length = 250;
          continue;
        }
        tr.moving = true;
        tr.since = now;
        tr.length = vary(RUN_MS);
      }
    }
  }
}

// add a share of a colour onto a frame LED (interchanges mix)
void addLight(int led, CRGB color, uint8_t level) {
  CRGB c = color;
  c.nscale8_video(level);
  frame[led] += c;
}

void drawTrains(uint32_t now) {
  fill_solid(frame, NUM_LEDS, CRGB::Black);
  if (BASE_GLOW) {
    for (int r = 0; r < ROUTE_COUNT; r++)
      for (int s = 0; s < routes[r].count; s++)
        addLight(routes[r].idx[s], routes[r].color, BASE_GLOW);
  }
  // Trains on the same line combine by max, not sum: two trains passing
  // each other (one LED, but really two tracks) must not double the
  // station's brightness - that read as a flash. Different lines still
  // add, so interchanges mix colours.
  static uint8_t level[NUM_LEDS];
  for (int r = 0; r < ROUTE_COUNT; r++) {
    Route &rt = routes[r];
    memset(level, 0, sizeof(level));
    for (int i = 0; i < rt.trains; i++) {
      Train &tr = rt.t[i];
      if (!tr.moving) {
        level[rt.idx[tr.at]] = 255;
        continue;
      }
      // progress along the run, eased: slow pull-away, cruise, braking
      uint32_t el = now - tr.since;
      uint8_t p = el >= tr.length ? 255 : (el * 255) / tr.length;
      p = ease8InOutCubic(p);
      int from = rt.idx[tr.at], to = rt.idx[tr.at + tr.dir];
      level[from] = max(level[from], (uint8_t)(255 - p));
      level[to] = max(level[to], p);
    }
    for (int s = 0; s < rt.count; s++) {
      int led = rt.idx[s];
      if (level[led]) { addLight(led, rt.color, level[led]); level[led] = 0; }
    }
  }
  // the shown frame keeps a short fading tail behind each train
  fadeToBlackBy(leds, NUM_LEDS, TAIL_FADE);
  for (int n = 0; n < NUM_LEDS; n++) {
    leds[n].r = max(leds[n].r, frame[n].r);
    leds[n].g = max(leds[n].g, frame[n].g);
    leds[n].b = max(leds[n].b, frame[n].b);
  }
}

// The board's one setting for now: train speed. Runs that are already
// under way finish at the old speed; every dwell and run after uses the
// new one.
void nextSetting() {
  speedStep = (speedStep + 1) % sizeof(SPEED_STEPS);
  Serial.printf("speed %u%% of base times\n", SPEED_STEPS[speedStep]);
}

void handleButtons() {
#ifdef HAS_BOOT_BUTTON
  // One step per press: act on the press edge, ignore holding it down.
  static bool bootWasDown = false;
  static uint32_t bootChanged = 0;
  bool bootDown = digitalRead(PIN_BTN_BOOT) == LOW;
  if (bootDown != bootWasDown && millis() - bootChanged > 40) {   // debounce
    bootWasDown = bootDown;
    bootChanged = millis();
    if (bootDown) nextSetting();
  }
#endif

  static uint32_t lastPress = 0;
  if (millis() - lastPress < 250) return;   // debounce
  if (digitalRead(PIN_BTN_BRIGHT) == LOW) {
    brightness = (brightness >= 224) ? 16 : brightness + 32;
    FastLED.setBrightness(brightness);
    lastPress = millis();
  }
  if (digitalRead(PIN_BTN_SPEED) == LOW) {
    nextSetting();
    lastPress = millis();
  }
  // PIN_BTN_MODE / PIN_BTN_LINE reserved for future animation modes
}

void loop() {
  // Heartbeat first, so it reports even if a later stage wedges.
  EVERY_N_MILLISECONDS(2000) {
    Serial.printf("build %u alive %lus stage %u\n",
                  BUILD_NUMBER, millis() / 1000, stage);
  }

  if (stage == 0) {
    if (millis() < LED_INIT_DELAY_MS) return;
    startLeds();
    stage = 1;
    return;
  }
  if (stage == 1) {
    chainSelfTest();
    stage = 2;
    return;
  }
  if (stage == 2) {
    stage = 3;
  }

  handleButtons();

  static uint32_t lastFrame = 0;
  uint32_t now = millis();
  if (now - lastFrame < FRAME_MS) return;
  lastFrame = now;

  updateTrains(now);
  drawTrains(now);
#ifdef DIAG_LEDS
  {
    const Train &y = routes[2].t[0];
    Serial.printf("D %lu %d %d %u | %u,%u,%u %u,%u,%u %u,%u,%u\n", now, y.at, y.dir, y.moving,
                  leds[2].r, leds[2].g, leds[2].b, leds[1].r, leds[1].g, leds[1].b,
                  leds[0].r, leds[0].g, leds[0].b);
  }
#endif
  FastLED.show();
}
