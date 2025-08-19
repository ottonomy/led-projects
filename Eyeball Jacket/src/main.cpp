// ESP32 + FastLED animation for rings + singles with vertical gradients, pulsing,
// periodic ring "eyelid" wipe, and rotating two-color scenes.
// Library: FastLED (install via Library Manager)

#include <Arduino.h>
#include <FastLED.h>

///////////////////////
// Hardware settings //
///////////////////////
#define DATA_PIN D10 // Chosen ESP32 pin
#define LED_TYPE WS2812B
#define COLOR_ORDER GRB
#define NUM_LEDS 16        // <-- set total count in your chain!
#define MAX_BRIGHTNESS 100 // out of 255
#define FPS_LIMIT 120

CRGB leds[NUM_LEDS];

///////////////////////
// Layout & segments //
///////////////////////

// Segment types
enum SegType : uint8_t
{
  SEG_RING = 0,
  SEG_SINGLE = 1
};

struct Segment
{
  SegType type;
  uint16_t start;   // first LED index in the global chain
  uint16_t count;   // for ring: number of LEDs in ring; for single: always 1
  int16_t topIndex; // for ring: which LED (0..count-1) is physically "top"; for single: -1
  float pulsePhase; // 0..1 different phase per segment for subtle desync
  bool blinking;
  uint8_t blinkPhase; // 0=idle, 1=closing, 2=opening
  uint32_t blinkStartMs;
  uint16_t blinkDurMs; // randomized 400..700 at start of blink
  uint32_t nextBlinkAtMs;

  Segment(SegType t, uint16_t s, uint16_t c, int16_t top, float phase,
          bool blink = false, uint8_t blinkPh = 0, uint32_t blinkStart = 0,
          uint16_t blinkDur = 500, uint32_t nextBlink = 0)
      : type(t), start(s), count(c), topIndex(top), pulsePhase(phase),
        blinking(blink), blinkPhase(blinkPh), blinkStartMs(blinkStart),
        blinkDurMs(blinkDur), nextBlinkAtMs(nextBlink) {}
};

// ----- EDIT THIS: describe your actual wired order as segments -----
// Example: three rings (7, 16, 16) and a few singles sprinkled in.
Segment segments[] = {
    // type, start, count, topIndex, pulsePhase
    {SEG_RING, 0, 16, 0, 0.00f},
    {SEG_RING, 16, 16, 0, 0.25f},
};
const uint8_t NUM_SEGMENTS = sizeof(segments) / sizeof(segments[0]);

// Per-LED normalized vertical position (0.0=bottom, 1.0=top)
float yNorm[NUM_LEDS]; // computed from segment definitions
// For rings, store a normalized 0..1 "ring Y" based on angle; singles can reuse yNorm
float ringY[NUM_LEDS]; // only meaningful for LEDs that belong to a ring (safe otherwise)

////////////////////////
// Color scene config //
////////////////////////

// 10 scenes, each a pair of colors (A,B). Customize freely.
const CRGB SCENES[10][2] = {
    {CRGB(255, 80, 40), CRGB(10, 10, 60)},  // warm sunset → deep indigo
    {CRGB(0, 180, 255), CRGB(0, 0, 40)},    // aqua → navy
    {CRGB(255, 40, 160), CRGB(40, 0, 80)},  // magenta → purple
    {CRGB(120, 255, 80), CRGB(10, 40, 10)}, // spring green → dark moss
    {CRGB(255, 200, 0), CRGB(40, 10, 0)},   // gold → brownish
    {CRGB(255, 120, 0), CRGB(0, 0, 0)},     // amber → black
    {CRGB(0, 255, 200), CRGB(0, 20, 20)},   // mint → deep teal
    {CRGB(160, 0, 255), CRGB(5, 0, 15)},    // violet → near black
    {CRGB(255, 0, 80), CRGB(30, 0, 10)},    // hot pink → maroon
    {CRGB(0, 140, 255), CRGB(0, 0, 0)},     // sky blue → black
};

const uint16_t SCENE_HOLD_MS = 14000; // hold per scene
const uint16_t SCENE_XFADE_MS = 2500; // crossfade duration
uint8_t currentScene = 0;
uint8_t nextScene = 1;
uint32_t sceneStartMs = 0;

/////////////////////////////
// Animation timing config //
/////////////////////////////

// Global pulse (segments get a phase offset)
const float PULSE_PERIOD_MS = 7000.0f; // slow, ~7s

// Ring blink scheduling
const uint16_t BLINK_MIN_MS = 5000; // every 5–10s pick a ring
const uint16_t BLINK_MAX_MS = 10000;
const uint16_t BLINK_DUR_MIN = 200;
const uint16_t BLINK_DUR_MAX = 500;

// Utility
uint32_t lastFrameMs = 0;

/////////////////////////
// Helper: random range
/////////////////////////
uint32_t randRange(uint32_t a, uint32_t b)
{
  if (a >= b)
    return a;
  return a + (esp_random() % (b - a + 1));
}

//////////////////////////////////
// Easing (smooth cubic in/out) //
//////////////////////////////////
float easeInOut(float t)
{
  // clamp
  if (t <= 0)
    return 0;
  if (t >= 1)
    return 1;
  return t < 0.5f ? 4.0f * t * t * t : 1.0f - powf(-2.0f * t + 2.0f, 3.0f) / 2.0f;
}

/////////////////////////////////////////
// Blend two CRGB as floats 0..1 weight //
/////////////////////////////////////////
CRGB mixColor(const CRGB &a, const CRGB &b, float w)
{
  w = constrain(w, 0.0f, 1.0f);
  uint8_t r = a.r + (int)((b.r - a.r) * w);
  uint8_t g = a.g + (int)((b.g - a.g) * w);
  uint8_t bch = a.b + (int)((b.b - a.b) * w);
  return CRGB(r, g, bch);
}

/////////////////////////////////////////////////////////
// Compute ringY and yNorm mapping based on segments    //
/////////////////////////////////////////////////////////
void computeLayoutY()
{
  // default
  for (int i = 0; i < NUM_LEDS; ++i)
  {
    yNorm[i] = 0.5f;
    ringY[i] = 0.5f;
  }

  // You can set a global “fabric orientation” here if you want the whole
  // piece to tilt the gradient; for now 0 means straight up.
  const float globalRotation = 0.0f;

  for (uint8_t s = 0; s < NUM_SEGMENTS; ++s)
  {
    Segment &seg = segments[s];
    if (seg.type == SEG_RING)
    {
      const uint16_t n = seg.count;
      // “Top” LED index in this ring
      const int16_t top = (seg.topIndex % n + n) % n;

      for (uint16_t k = 0; k < n; ++k)
      {
        const uint16_t globalIdx = seg.start + k;
        // Angle around ring: 0 at top, increasing clockwise along wiring order
        // Map ring index to angle with offset so k==top => angle=0
        int16_t rel = (int16_t)k - top;
        // ensure positive modulo
        rel = (rel % (int16_t)n + n) % (int16_t)n;
        float theta = (float)rel / (float)n; // 0..1
        theta = theta * TWO_PI + globalRotation;

        // y along ring: 1 at top, 0 at bottom → use -cos(theta) mapped 0..1
        float y = (-cosf(theta) + 1.0f) * 0.5f;
        ringY[globalIdx] = y;

        // For the installation-wide vertical gradient, we can either:
        //  (A) use this ring y directly (simple and consistent), or
        //  (B) compress/stretch per ring. We'll do (A) for now.
        yNorm[globalIdx] = y;
      }
    }
    else
    { // SEG_SINGLE
      const uint16_t idx = seg.start;
      // Default singles to middle; you can customize below per index:
      yNorm[idx] = 0.5f;
      ringY[idx] = yNorm[idx];
    }
  }

  // ---- OPTIONAL: refine yNorm for singles if you know their fabric height ----
  // e.g., yNorm[7] = 0.85f; // near the top
  //       yNorm[24] = 0.2f; // lower on the fabric
}

///////////////////////////////////
// Schedule the next ring to blink
///////////////////////////////////
void scheduleNextBlink(uint32_t nowMs)
{
  // Pick any ring segment at random
  // (You can bias which ring blinks more often if you wish.)
  // Also assign each ring its own 'nextBlinkAtMs' initially.
  for (uint8_t s = 0; s < NUM_SEGMENTS; ++s)
  {
    Segment &seg = segments[s];
    if (seg.type == SEG_RING && seg.nextBlinkAtMs == 0)
    {
      seg.nextBlinkAtMs = nowMs + randRange(BLINK_MIN_MS, BLINK_MAX_MS);
    }
  }
}

/////////////////////////////////////////
// Start a blink for the chosen segment
/////////////////////////////////////////
void startBlink(Segment &seg, uint32_t nowMs)
{
  seg.blinking = true;
  seg.blinkPhase = 1; // closing first
  seg.blinkStartMs = nowMs;
  seg.blinkDurMs = randRange(BLINK_DUR_MIN, BLINK_DUR_MAX);
}

/////////////////////
// Setup & startup //
/////////////////////
void setup()
{
  Serial.begin(115200);
  Serial.println("Eyeball LED setup...");
  delay(100);
  FastLED.addLeds<LED_TYPE, DATA_PIN, COLOR_ORDER>(leds, NUM_LEDS);
  FastLED.setCorrection(TypicalLEDStrip); // mild color correction
  FastLED.setDither(true);

  computeLayoutY();

  // Seed RNG
  esp_fill_random(&currentScene, 1); // just to stir entropy
  delay(1);
  // schedule first scene
  sceneStartMs = millis();

  // Initialize blink schedules
  scheduleNextBlink(millis());

  FastLED.setBrightness(MAX_BRIGHTNESS);
  FastLED.clear(true);
  Serial.println("Setup complete.");
}

//////////////////
// Scene timing //
//////////////////
void updateScene(uint32_t nowMs)
{
  uint32_t elapsed = nowMs - sceneStartMs;
  uint32_t totalPhase = SCENE_HOLD_MS + SCENE_XFADE_MS;

  if (elapsed >= totalPhase)
  {
    // Roll scenes
    currentScene = nextScene;
    nextScene = (currentScene + 1) % 10;
    sceneStartMs = nowMs;
  }
}

/////////////////////////////
// Get scene mix parameters
/////////////////////////////
void getSceneColors(uint32_t nowMs, CRGB &A, CRGB &B)
{
  uint32_t elapsed = nowMs - sceneStartMs;
  if (elapsed <= SCENE_HOLD_MS)
  {
    A = SCENES[currentScene][0];
    B = SCENES[currentScene][1];
  }
  else
  {
    float t = (float)(elapsed - SCENE_HOLD_MS) / (float)SCENE_XFADE_MS; // 0..1
    t = easeInOut(t);
    CRGB Acur = SCENES[currentScene][0];
    CRGB Bcur = SCENES[currentScene][1];
    CRGB Anxt = SCENES[nextScene][0];
    CRGB Bnxt = SCENES[nextScene][1];
    A = mixColor(Acur, Anxt, t);
    B = mixColor(Bcur, Bnxt, t);
  }
}

//////////////////////////////////////////
// Per-segment pulse brightness (0..1.2)
//////////////////////////////////////////
float segmentPulse(uint32_t nowMs, float phaseOffset)
{
  float t = (float)(nowMs % (uint32_t)PULSE_PERIOD_MS) / PULSE_PERIOD_MS; // 0..1
  t = fmodf(t + phaseOffset, 1.0f);
  // gentle sine, centered ~0.9 with small swing
  float v = 0.85f + 0.15f * sinf(2.0f * PI * t);
  return v; // 0.70..1.00-ish depending on tuning
}

//////////////////////////////////////////////
// Apply eyelid mask to a ring LED brightness
//////////////////////////////////////////////
float eyelidMaskForLED(const Segment &seg, uint32_t nowMs, uint16_t globalIdx)
{
  if (!seg.blinking || seg.type != SEG_RING)
    return 1.0f;

  uint32_t dt = nowMs - seg.blinkStartMs;
  float p = (float)dt / (float)seg.blinkDurMs; // 0..1 (or beyond)
  p = constrain(p, 0.0f, 1.0f);

  float y = ringY[globalIdx]; // 0 (bottom) .. 1 (top)

  if (seg.blinkPhase == 1)
  {
    // Closing: top → bottom goes to black.
    // When progress=0, mask=1 (no black). When progress=1, all black.
    float progress = p;
    // LEDs with y >= 1-progress stay lit; y < 1-progress go black
    // Make it soft at the edge with a small feather
    float edge = 1.0f - progress;
    float feather = 0.08f;
    if (y < edge - feather)
      return 0.0f;
    if (y > edge + feather)
      return 1.0f;
    // in feather zone: smoothstep
    float u = (y - (edge - feather)) / (2 * feather);
    return u; // 0..1
  }
  else if (seg.blinkPhase == 2)
  {
    // Opening: bottom → top turns back on.
    float progress = p;
    // LEDs with y <= progress light up first.
    float edge = progress;
    float feather = 0.08f;
    if (y > edge + feather)
      return 0.0f;
    if (y < edge - feather)
      return 1.0f;
    float u = 1.0f - (y - (edge - feather)) / (2 * feather);
    return constrain(u, 0.0f, 1.0f);
  }
  return 1.0f;
}

//////////////////////
// Main render pass //
//////////////////////
void render(uint32_t nowMs)
{
  CRGB colA, colB;
  getSceneColors(nowMs, colA, colB);

  // Check blink schedules & advance blink phases
  for (uint8_t s = 0; s < NUM_SEGMENTS; ++s)
  {
    Segment &seg = segments[s];
    if (seg.type != SEG_RING)
      continue;

    if (!seg.blinking && seg.nextBlinkAtMs != 0 && nowMs >= seg.nextBlinkAtMs)
    {
      startBlink(seg, nowMs);
    }

    if (seg.blinking)
    {
      uint32_t dt = nowMs - seg.blinkStartMs;
      if (dt >= seg.blinkDurMs)
      {
        if (seg.blinkPhase == 1)
        {
          // switch to opening
          seg.blinkPhase = 2;
          seg.blinkStartMs = nowMs;
          // opening can be a hair faster for snappiness
          seg.blinkDurMs = (uint16_t)((seg.blinkDurMs * 90) / 100);
        }
        else
        {
          // done
          seg.blinking = false;
          seg.blinkPhase = 0;
          seg.nextBlinkAtMs = nowMs + randRange(BLINK_MIN_MS, BLINK_MAX_MS);
        }
      }
    }
  }

  // Draw all LEDs
  for (uint8_t s = 0; s < NUM_SEGMENTS; ++s)
  {
    Segment &seg = segments[s];
    float pulse = segmentPulse(nowMs, seg.pulsePhase);

    if (seg.type == SEG_RING)
    {
      for (uint16_t k = 0; k < seg.count; ++k)
      {
        uint16_t i = seg.start + k;
        // Vertical gradient between A and B
        CRGB base = mixColor(colA, colB, yNorm[i]);
        // Eyelid mask (0..1)
        float mask = eyelidMaskForLED(seg, nowMs, i);
        // Combine
        CRGB c = base;
        c.nscale8_video(uint8_t(255.0f * pulse * mask));
        leds[i] = c;
      }
    }
    else
    { // single
      uint16_t i = seg.start;
      CRGB base = mixColor(colA, colB, yNorm[i]);
      CRGB c = base;
      c.nscale8_video(uint8_t(255.0f * pulse));
      leds[i] = c;
    }
  }

  // Global brightness clamp (already set by setBrightness), plus optional gamma
  // FastLED does internal 8-bit scaling, so we just show:
  FastLED.show();
}

void loop()
{
  uint32_t nowMs = millis();

  // Scene management
  updateScene(nowMs);

  // Frame cap
  if (nowMs - lastFrameMs < (1000 / FPS_LIMIT))
    return;
  lastFrameMs = nowMs;

  render(nowMs);
}