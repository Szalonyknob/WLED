#include "wled.h"

// for information how FX metadata strings work see https://kno.wled.ge/interfaces/json-api/#effect-metadata

// paletteBlend: 0 - wrap when moving, 1 - always wrap, 2 - never wrap, 3 - none (undefined)
#define PALETTE_SOLID_WRAP   (paletteBlend == 1 || paletteBlend == 3)

#define indexToVStrip(index, stripNr) ((index) | (int((stripNr)+1)<<16))

// static effect, used if an effect fails to initialize
static void mode_static(void) {
  SEGMENT.fill(SEGCOLOR(0));
}

#define FX_FALLBACK_STATIC { mode_static(); return; }

// If you define configuration options in your class and need to reference them in your effect function, add them here.
// If you only need to use them in your class you can define them as class members instead.
// bool myConfigValue = false;

/////////////////////////
//  User FX functions  //
/////////////////////////

// Diffusion Fire: fire effect intended for 2D setups smaller than 16x16
static void mode_diffusionfire(void) {
  if (!strip.isMatrix || !SEGMENT.is2D())
    FX_FALLBACK_STATIC;  // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;
  const auto XY = [&](int x, int y) { return x + y * cols; };

  const uint8_t refresh_hz = map(SEGMENT.speed, 0, 255, 20, 80);
  const unsigned refresh_ms = 1000 / refresh_hz;
  const int16_t diffusion = map(SEGMENT.custom1, 0, 255, 0, 100);
  const uint8_t spark_rate = SEGMENT.intensity;
  const uint8_t turbulence = SEGMENT.custom2;

unsigned dataSize = cols * rows;  // SEGLEN (virtual length) is equivalent to vWidth()*vHeight() for 2D
  if (!SEGENV.allocateData(dataSize))
    FX_FALLBACK_STATIC;  // allocation failed

  if (SEGENV.call == 0) {
    SEGMENT.fill(BLACK);
    SEGENV.step = 0;
  }

  if ((strip.now - SEGENV.step) >= refresh_ms) {
    // Keep for ≤~1 KiB; otherwise consider heap or reuse SEGENV.data as scratch.
    uint8_t tmp_row[cols];
    SEGENV.step = strip.now;
    // scroll up
    for (unsigned y = 1; y < rows; y++)
      for (unsigned x = 0; x < cols; x++) {
        unsigned src = XY(x, y);
        unsigned dst = XY(x, y - 1);
        SEGENV.data[dst] = SEGENV.data[src];
      }

    if (hw_random8() > turbulence) {
      // create new sparks at bottom row
      for (unsigned x = 0; x < cols; x++) {
        uint8_t p = hw_random8();
        if (p < spark_rate) {
          unsigned dst = XY(x, rows - 1);
          SEGENV.data[dst] = 255;
        }
      }
    }

    // diffuse
    for (unsigned y = 0; y < rows; y++) {
      for (unsigned x = 0; x < cols; x++) {
        unsigned v = SEGENV.data[XY(x, y)];
        if (x > 0) {
          v += SEGENV.data[XY(x - 1, y)];
        }
        if (x < (cols - 1)) {
          v += SEGENV.data[XY(x + 1, y)];
        }
        tmp_row[x] = min(255, (int)(v * 100 / (300 + diffusion)));
      }

      for (unsigned x = 0; x < cols; x++) {
        SEGENV.data[XY(x, y)] = tmp_row[x];
        if (SEGMENT.check1) {
          uint32_t color = SEGMENT.color_from_palette(tmp_row[x], true, false, 0);
          SEGMENT.setPixelColorXY(x, y, color);
        } else {
          uint32_t base = SEGCOLOR(0);
          SEGMENT.setPixelColorXY(x, y, color_fade(base, tmp_row[x]));
        }
      }
    }
  }
}
static const char _data_FX_MODE_DIFFUSIONFIRE[] PROGMEM = "Diffusion Fire@!,Spark rate,Diffusion Speed,Turbulence,,Use palette;;Color;;2;pal=35";


/*
 * Spinning Wheel effect - LED animates around 1D strip (or each column in a 2D matrix), slows down and stops at random position
 *  Created by Bob Loeffler and claude.ai
 *  First slider (Spin speed) is for the speed of the moving/spinning LED (random number within a narrow speed range).
 *     If value is 0, a random speed will be selected from the full range of values.
 *  Second slider (Spin slowdown start time) is for how long before the slowdown phase starts (random number within a narrow time range).
 *     If value is 0, a random time will be selected from the full range of values.
 *  Third slider (Spinner size) is for the number of pixels that make up the spinner.
 *  Fourth slider (Spin delay) is for how long it takes for the LED to start spinning again after the previous spin.
 *  The first checkbox allows the spinner to spin. If it's enabled, the spinner will do its thing. If it's not enabled, it will wait for the user to enable
 *     it either by clicking the checkbox or by pressing a physical button (e.g. using a playlist to run a couple presets that have JSON API codes).
 *  The second checkbox sets "color per block" mode. Enabled means that each spinner block will be the same color no matter what its LED position is.
 *  The third checkbox enables synchronized restart (all spinners restart together instead of individually).
 *  aux0 stores the settings checksum to detect changes
 *  aux1 stores the color scale for performance
 */

static void mode_spinning_wheel(void) {
  if (SEGLEN < 1) FX_FALLBACK_STATIC;

  unsigned strips = SEGMENT.nrOfVStrips();
  if (strips == 0) FX_FALLBACK_STATIC;

  constexpr unsigned stateVarsPerStrip = 8;
  unsigned dataSize = sizeof(uint32_t) * stateVarsPerStrip;
  if (!SEGENV.allocateData(dataSize * strips)) FX_FALLBACK_STATIC;
  uint32_t* state = reinterpret_cast<uint32_t*>(SEGENV.data);
  // state[0] = current position (fixed point: upper 16 bits = position, lower 16 bits = fraction)
  // state[1] = velocity (fixed point: pixels per frame * 65536)
  // state[2] = phase (0=fast spin, 1=slowing, 2=wobble, 3=stopped)
  // state[3] = stop time (when phase 3 was entered)
  // state[4] = wobble step (0=at stop pos, 1=moved back, 2=returned to stop)
  // state[5] = slowdown start time (when to transition from phase 0 to phase 1)
  // state[6] = wobble timing (for 200ms / 400ms / 300ms delays)
  // state[7] = store the stop position per strip

  // state[] index values for easier readability
  constexpr unsigned CUR_POS_IDX       = 0;  // state[0]
  constexpr unsigned VELOCITY_IDX      = 1;
  constexpr unsigned PHASE_IDX         = 2;
  constexpr unsigned STOP_TIME_IDX     = 3;
  constexpr unsigned WOBBLE_STEP_IDX   = 4;
  constexpr unsigned SLOWDOWN_TIME_IDX = 5;
  constexpr unsigned WOBBLE_TIME_IDX   = 6;
  constexpr unsigned STOP_POS_IDX      = 7;

  SEGMENT.fill(SEGCOLOR(1));

  // Handle random seeding globally (outside the virtual strip)
  if (SEGENV.call == 0) {
    SEGENV.aux1 = (255 << 8) / SEGLEN; // Cache the color scaling
  }

  // Check if settings changed (do this once, not per virtual strip)
  uint32_t settingssum = SEGMENT.speed + SEGMENT.intensity + SEGMENT.custom1 + SEGMENT.custom3 + SEGMENT.check1 + SEGMENT.check3;
  bool settingsChanged = (SEGENV.aux0 != settingssum);
  if (settingsChanged) {
    SEGENV.aux0 = settingssum;
  }

  // Check if all spinners are stopped and ready to restart (for synchronized restart)
  bool allReadyToRestart = true;
  if (SEGMENT.check3) {
    uint8_t spinnerSize = map(SEGMENT.custom1, 0, 255, 1, 10);
    uint16_t spin_delay = map(SEGMENT.custom3, 0, 31, 2000, 15000);
    uint32_t now = strip.now;

    for (unsigned stripNr = 0; stripNr < strips; stripNr += spinnerSize) {
      uint32_t* stripState = &state[stripNr * stateVarsPerStrip];
      // Check if this spinner is stopped AND has waited its delay
      if (stripState[PHASE_IDX] != 3 || stripState[STOP_TIME_IDX] == 0) {
        allReadyToRestart = false;
        break;
      }
      // Check if delay has elapsed
      if ((now - stripState[STOP_TIME_IDX]) < spin_delay) {
        allReadyToRestart = false;
        break;
      }
    }
  }
 
  struct virtualStrip {
    static void runStrip(uint16_t stripNr, uint32_t* state, bool settingsChanged, bool allReadyToRestart, unsigned strips) {
      uint8_t phase = state[PHASE_IDX];
      uint32_t now = strip.now;

      // Check for restart conditions
      bool needsReset = false;
      if (SEGENV.call == 0) {
        needsReset = true;
      } else if (settingsChanged && SEGMENT.check1) {
        needsReset = true;
      } else if (phase == 3 && state[STOP_TIME_IDX] != 0) {
          // If synchronized restart is enabled, only restart when all strips are ready
          if (SEGMENT.check3) {
            if (allReadyToRestart) {
              needsReset = true;
            }
          } else {
            // Normal mode: restart after individual strip delay
            uint16_t spin_delay = map(SEGMENT.custom3, 0, 31, 2000, 15000);
            if ((now - state[STOP_TIME_IDX]) >= spin_delay) {
              needsReset = true;
            }
          }
      }

      // Initialize or restart
      if (needsReset && SEGMENT.check1) {   // spin the spinner(s) only if the "Spin me!" checkbox is enabled
        state[CUR_POS_IDX] = 0;

        // Set velocity
        uint16_t speed = map(SEGMENT.speed, 0, 255, 300, 800);
        if (speed == 300) {  // random speed (user selected 0 on speed slider)
          state[VELOCITY_IDX] = hw_random16(200, 900) * 655;   // fixed-point velocity scaling (approx. 65536/100) 
        } else {
          state[VELOCITY_IDX] = hw_random16(speed - 100, speed + 100) * 655;
        }

        // Set slowdown start time
        uint16_t slowdown = map(SEGMENT.intensity, 0, 255, 3000, 5000);
        if (slowdown == 3000) {  // random slowdown start time (user selected 0 on intensity slider)
          state[SLOWDOWN_TIME_IDX] = now + hw_random16(2000, 6000);
        } else {
          state[SLOWDOWN_TIME_IDX] = now + hw_random16(slowdown - 1000, slowdown + 1000);
        }

        state[PHASE_IDX] = 0;
        state[STOP_TIME_IDX] = 0;
        state[WOBBLE_STEP_IDX] = 0;
        state[WOBBLE_TIME_IDX] = 0;
        state[STOP_POS_IDX] = 0; // Initialize stop position
        phase = 0;
      }

      uint32_t pos_fixed = state[CUR_POS_IDX];
      uint32_t velocity = state[VELOCITY_IDX];
      
      // Phase management
      if (phase == 0) {
        // Fast spinning phase
        if ((int32_t)(now - state[SLOWDOWN_TIME_IDX]) >= 0) {
          phase = 1;
          state[PHASE_IDX] = 1;
        }
      } else if (phase == 1) {
        // Slowing phase - apply deceleration
        uint32_t decel = velocity / 80;
        if (decel < 100) decel = 100;

        velocity = (velocity > decel) ? velocity - decel : 0;
        state[VELOCITY_IDX] = velocity;

        // Check if stopped
        if (velocity < 2000) {
          velocity = 0;
          state[VELOCITY_IDX] = 0;
          phase = 2;
          state[PHASE_IDX] = 2;
          state[WOBBLE_STEP_IDX] = 0;
          uint16_t stop_pos = (pos_fixed >> 16) % SEGLEN;
          state[STOP_POS_IDX] = stop_pos;
          state[WOBBLE_TIME_IDX] = now;
        }
      } else if (phase == 2) {
        // Wobble phase (moves the LED back one and then forward one)
        uint32_t wobble_step = state[WOBBLE_STEP_IDX];
        uint16_t stop_pos = state[STOP_POS_IDX];
        uint32_t elapsed = now - state[WOBBLE_TIME_IDX];

        if (wobble_step == 0 && elapsed >= 200) {
          // Move back one LED from stop position
          uint16_t back_pos = (stop_pos == 0) ? SEGLEN - 1 : stop_pos - 1;
          pos_fixed = ((uint32_t)back_pos) << 16;
          state[CUR_POS_IDX] = pos_fixed;
          state[WOBBLE_STEP_IDX] = 1;
          state[WOBBLE_TIME_IDX] = now;
        } else if (wobble_step == 1 && elapsed >= 400) {
          // Move forward to the stop position
          pos_fixed = ((uint32_t)stop_pos) << 16;
          state[CUR_POS_IDX] = pos_fixed;
          state[WOBBLE_STEP_IDX] = 2;
          state[WOBBLE_TIME_IDX] = now;
        } else if (wobble_step == 2 && elapsed >= 300) {
          // Wobble complete, enter stopped phase
          phase = 3;
          state[PHASE_IDX] = 3;
          state[STOP_TIME_IDX] = now;
        }
      }

      // Update position (phases 0 and 1 only)
      if (phase == 0 || phase == 1) {
        pos_fixed += velocity;
        state[CUR_POS_IDX] = pos_fixed;
      }

      // Draw LED for all phases
      uint16_t pos = (pos_fixed >> 16) % SEGLEN;

      uint8_t spinnerSize = map(SEGMENT.custom1, 0, 255, 1, 10);

      // Calculate color once per spinner block (based on strip number, not position)
      uint8_t hue;
      if (SEGMENT.check2) {
        // Each spinner block gets its own color based on strip number
        uint16_t numSpinners = max(1U, (strips + spinnerSize - 1) / spinnerSize);
        hue = (uint32_t)(255) * (stripNr / spinnerSize) / numSpinners;
      } else {
        // Color changes with position
        hue = (SEGENV.aux1 * pos) >> 8;
      }

      uint32_t color = ColorFromPalette(SEGPALETTE, hue, 255, LINEARBLEND);

      // Draw the spinner with configurable size (1-10 LEDs)
      for (int8_t x = 0; x < spinnerSize; x++) {
        for (uint8_t y = 0; y < spinnerSize; y++) {
          uint16_t drawPos = (pos + y) % SEGLEN;
          int16_t drawStrip = stripNr + x;

          // Wrap horizontally if needed, or skip if out of bounds
          if (drawStrip >= 0 && drawStrip < strips) {
            SEGMENT.setPixelColor(indexToVStrip(drawPos, drawStrip), color);
          }
        }
      }
    }
  };

  for (unsigned stripNr = 0; stripNr < strips; stripNr++) {
    // Only run on strips that are multiples of spinnerSize to avoid overlap
    uint8_t spinnerSize = map(SEGMENT.custom1, 0, 255, 1, 10);
    if (stripNr % spinnerSize == 0) {
      virtualStrip::runStrip(stripNr, &state[stripNr * stateVarsPerStrip], settingsChanged, allReadyToRestart, strips);
    }
  }
}
static const char _data_FX_MODE_SPINNINGWHEEL[] PROGMEM = "Spinning Wheel@Speed (0=random),Slowdown (0=random),Spinner size,,Spin delay,Spin me!,Color per block,Sync restart;!,!;!;;m12=1,c1=1,c3=8,o1=1,o3=1";


/*
/  Lava Lamp 2D effect
*   Uses particles to simulate rising blobs of "lava" or wax
*   Particles slowly rise, merge to create organic flowing shapes, and then fall to the bottom to start again
*   Created by Bob Loeffler using claude.ai
*   The first slider sets the number of active blobs
*   The second slider sets the size range of the blobs
*   The third slider sets the damping value for horizontal blob movement
*   The Attract checkbox sets the attraction of blobs (checked will make the blobs attract other close blobs horizontally)
*   The Keep Color Ratio checkbox sets whether we preserve the color ratio when displaying pixels that are in 2 or more overlapping blobs
*   aux0 keeps track of the blob size value
*   aux1 keeps track of the number of blobs
*/

typedef struct LavaParticle {
  float    x, y;         // Position
  float    vx, vy;       // Velocity
  float    size;         // Blob size
  uint8_t  hue;          // Color
  bool     active;       // will not be displayed if false
  uint16_t delayTop;     // number of frames to wait at top before falling again
  bool     idleTop;      // sitting idle at the top
  uint16_t delayBottom;  // number of frames to wait at bottom before rising again
  bool     idleBottom;   // sitting idle at the bottom
} LavaParticle;

static void mode_2D_lavalamp(void) {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const uint16_t cols = SEG_W;
  const uint16_t rows = SEG_H;
  constexpr float MAX_BLOB_RADIUS = 20.0f;  // cap to prevent frame rate drops on large matrices
  constexpr size_t MAX_LAVA_PARTICLES = 34;  // increasing this value could cause slowness for large matrices
  constexpr size_t MAX_TOP_FPS_DELAY = 900;  // max delay when particles are at the top
  constexpr size_t MAX_BOTTOM_FPS_DELAY = 1200;  // max delay when particles are at the bottom

  // Allocate per-segment storage
  if (!SEGENV.allocateData(sizeof(LavaParticle) * MAX_LAVA_PARTICLES)) FX_FALLBACK_STATIC;
  LavaParticle* lavaParticles = reinterpret_cast<LavaParticle*>(SEGENV.data);

  // Initialize particles on first call
  if (SEGENV.call == 0) {
    for (int i = 0; i < MAX_LAVA_PARTICLES; i++) {
      lavaParticles[i].active = false;
    }
  }

  // Track particle size and particle count slider changes, re-initialize if either changes
  uint8_t currentNumParticles = (SEGMENT.intensity >> 3) + 3;
  uint8_t currentSize = SEGMENT.custom1;
  if (currentNumParticles > MAX_LAVA_PARTICLES) currentNumParticles = MAX_LAVA_PARTICLES;
  bool needsReinit = (currentSize != SEGENV.aux0) || (currentNumParticles != SEGENV.aux1);

  if (needsReinit) {
    for (int i = 0; i < MAX_LAVA_PARTICLES; i++) {
      lavaParticles[i].active = false;
    }
    SEGENV.aux0 = currentSize;
    SEGENV.aux1 = currentNumParticles;
  }

  uint8_t size = currentSize;
  uint8_t numParticles = currentNumParticles;

  // blob size based on matrix width
  const float minSize = cols * 0.15f; // Minimum 15% of width
  const float maxSize = cols * 0.4f;  // Maximum 40% of width
  float sizeRange = (maxSize - minSize) * (size / 255.0f);
  int rangeInt = max(1, (int)(sizeRange));

  // calculate the spawning area for the particles
  const float spawnXStart = cols * 0.20f;
  const float spawnXWidth = cols * 0.60f;
  int spawnX = max(1, (int)(spawnXWidth));

  bool preserveColorRatio = SEGMENT.check3;

  // Spawn new particles at the bottom near the center
  for (int i = 0; i < MAX_LAVA_PARTICLES; i++) {
    if (!lavaParticles[i].active && hw_random8() < 32) { // spawn when slot available
      // Spawn in the middle 60% of the matrix width
      lavaParticles[i].x = spawnXStart + (float)hw_random16(spawnX);
      lavaParticles[i].y = rows - 1;
      lavaParticles[i].vx = (hw_random16(7) - 3) / 250.0f;
      lavaParticles[i].vy = -(hw_random16(20) + 10) / 100.0f * 0.3f;

      lavaParticles[i].size = minSize + (float)hw_random16(rangeInt);
      if (lavaParticles[i].size > MAX_BLOB_RADIUS) lavaParticles[i].size = MAX_BLOB_RADIUS;

      lavaParticles[i].hue = hw_random8();
      lavaParticles[i].active = true;

      // Set random delays when particles are at top and bottom
      lavaParticles[i].delayTop = hw_random16(MAX_TOP_FPS_DELAY);
      lavaParticles[i].delayBottom = hw_random16(MAX_BOTTOM_FPS_DELAY);
      lavaParticles[i].idleBottom = true;
      break;
    }
  }

  // Fade background slightly for trailing effect
  SEGMENT.fadeToBlackBy(40);

  // Update and draw particles
  int activeCount = 0;
  unsigned long currentMillis = strip.now;
  for (int i = 0; i < MAX_LAVA_PARTICLES; i++) {
    if (!lavaParticles[i].active) continue;
    activeCount++;

    // Keep particle count on target by deactivating excess particles
    if (activeCount > numParticles) {
      lavaParticles[i].active = false;
      activeCount--;
      continue;
    }

    LavaParticle *p = &lavaParticles[i];

    // Physics update
    p->x += p->vx;
    p->y += p->vy;

    // Optional particle/blob attraction
    if (SEGMENT.check2) {
      for (int j = 0; j < MAX_LAVA_PARTICLES; j++) {
        if (i == j || !lavaParticles[j].active) continue;

        LavaParticle *other = &lavaParticles[j];

        // Skip attraction if moving in same vertical direction (both up or both down)
        if ((p->vy < 0 && other->vy < 0) || (p->vy > 0 && other->vy > 0)) continue;

        float dx = other->x - p->x;
        float dy = other->y - p->y;

        // Apply weak horizontal attraction only
        float attractRange = p->size + other->size;
        float distSq = dx*dx + dy*dy;
        float attractRangeSq = attractRange * attractRange;
        if (distSq > 0 && distSq < attractRangeSq) {
          float dist = sqrtf(distSq); // Only compute sqrt when needed
          float force = (1.0f - (dist / attractRange)) * 0.0001f;
          p->vx += (dx / dist) * force;
        }
      }
    }

    // Horizontal oscillation (makes it more organic)
    float damping= map(SEGMENT.custom2, 0, 255, 97, 87) / 100.0f;
    p->vx += sin((currentMillis / 1000.0f + i) * 0.5f) * 0.002f; // Reduced oscillation
    p->vx *= damping; // damping for more or less horizontal drift

    // Bounce off sides (don't affect vertical velocity)
    if (p->x < 0) {
      p->x = 0;
      p->vx = abs(p->vx); // reverse horizontal
    }
    if (p->x >= cols) {
      p->x = cols - 1;
      p->vx = -abs(p->vx); // reverse horizontal
    }

    // Adjust rise/fall velocity depending on approx distance from heat source (at bottom)
    // In top 1/4th of rows...
    if (p->y < rows * .25f) {
      if (p->vy >= 0) {  // if going down, delay the particles so they won't go down immediately
        if (p->delayTop > 0 && p->idleTop) {
          p->vy = 0.0f;
          p->delayTop--;
          p->idleTop = true;
        } else {
          p->vy = 0.01f;
          p->delayTop = hw_random16(MAX_TOP_FPS_DELAY);
          p->idleTop = false;
        }
      } else if (p->vy <= 0) {  // if going up, slow down the rise rate
        p->vy = -0.03f;
      }
    }

    // In next 1/4th of rows...
    if (p->y <= rows * .50f && p->y >= rows * .25f) {
      if (p->vy > 0) {  // if going down, speed up the fall rate
        p->vy = 0.03f;
      } else if (p->vy <= 0) {  // if going up, speed up the rise rate a little more
        p->vy = -0.05f;
      }
    }

    // In next 1/4th of rows...
    if (p->y <= rows * .75f && p->y >= rows * .50f) {
      if (p->vy > 0) {  // if going down, speed up the fall rate a little more
        p->vy = 0.04f;
      } else if (p->vy <= 0) {  // if going up, speed up the rise rate
        p->vy = -0.03f;
      }
    }

    // In bottom 1/4th of rows...
    if (p->y > rows * .75f) {
      if (p->vy >= 0) {  // if going down, slow down the fall rate
        p->vy = 0.02f;
      } else if (p->vy <= 0) {  // if going up, delay the particles so they won't go up immediately
        if (p->delayBottom > 0 && p->idleBottom) {
          p->vy = 0.0f;
          p->delayBottom--;
          p->idleBottom = true;
        } else {
          p->vy = -0.01f;
          p->delayBottom = hw_random16(MAX_BOTTOM_FPS_DELAY);
          p->idleBottom = false;
        }
      }
    }

    // Boundary handling with reversal of direction
    // When reaching TOP (y=0 area), reverse to fall back down, but need to delay first
    if (p->y <= 0.5f * p->size) {
      p->y = 0.5f * p->size;
      if (p->vy < 0) {
        p->vy = 0.005f;  // set to a tiny positive value to start falling very slowly
        p->idleTop = true;
      }
    }

    // When reaching BOTTOM (y=rows-1 area), reverse to rise back up, but need to delay first
    if (p->y >= rows - 0.5f * p->size) {
      p->y = rows - 0.5f * p->size;
      if (p->vy > 0) {
        p->vy = -0.005f;  // set to a tiny negative value to start rising very slowly
        p->idleBottom = true;
      }
    }

    // Get color
    uint32_t color;
    color = SEGMENT.color_from_palette(p->hue, true, PALETTE_SOLID_WRAP, 0);

    // Extract RGB and apply life/opacity
    uint8_t w = (W(color) * 255) >> 8;
    uint8_t r = (R(color) * 255) >> 8;
    uint8_t g = (G(color) * 255) >> 8;
    uint8_t b = (B(color) * 255) >> 8;

    // Draw blob with sub-pixel accuracy using bilinear distribution
    float sizeSq = p->size * p->size;

    // Get fractional offsets of particle center
    float fracX = p->x - floorf(p->x);
    float fracY = p->y - floorf(p->y);
    int centerX = (int)floorf(p->x);
    int centerY = (int)floorf(p->y);

    for (int dy = -(int)p->size - 1; dy <= (int)p->size + 1; dy++) {
      for (int dx = -(int)p->size - 1; dx <= (int)p->size + 1; dx++) {
        int px = centerX + dx;
        int py = centerY + dy;

        if (px < 0 || px >= cols || py < 0 || py >= rows) continue;

        // Sub-pixel distance: measure from true float center to pixel center
        float subDx = dx - fracX;  // distance from true center to this pixel's center
        float subDy = dy - fracY;
        float distSq = subDx * subDx + subDy * subDy;

        if (distSq < sizeSq) {
          float intensity = 1.0f - (distSq / sizeSq);
          intensity = intensity * intensity; // smooth falloff

          uint8_t bw = (uint8_t)(w * intensity);
          uint8_t br = (uint8_t)(r * intensity);
          uint8_t bg = (uint8_t)(g * intensity);
          uint8_t bb = (uint8_t)(b * intensity);

          uint32_t existing = SEGMENT.getPixelColorXY(px, py);
          uint32_t newColor = RGBW32(br, bg, bb, bw);
          SEGMENT.setPixelColorXY(px, py, color_add(existing, newColor, preserveColorRatio ? true : false));
        }
      }
    }
  }
}
static const char _data_FX_MODE_2D_LAVALAMP[] PROGMEM = "Lava Lamp@,# of blobs,Blob size,H. Damping,,,Attract,Keep Color Ratio;;!;2;ix=64,c2=192,o2=1,o3=1,pal=47";


/*
/  Magma effect
*   2D magma/lava animation
*   Adapted from FireLamp_JeeUI implementation (https://github.com/DmytroKorniienko/FireLamp_JeeUI/tree/dev)
*   Original idea by SottNick, remastered by kostyamat
*   Adapted to WLED by Bob Loeffler and claude.ai
*   First slider (speed) is for the speed or flow rate of the moving magma.
*   Second slider (intensity) is for the height of the magma.
*   Third slider (lava bombs) is for the number of lava bombs (particles).  The max # is 1/2 the number of columns on the 2D matrix.
*   Fourth slider (gravity) is for how high the lava bombs will go.
*   The checkbox (check2) is for whether the lava bombs can be seen in the magma or behind it.
*/

// Draw the magma
static void drawMagma(const uint16_t width, const uint16_t height, float *ff_y, float *ff_z, uint8_t *shiftHue) {
  // Noise parameters - adjust these for different magma characteristics
  // deltaValue: higher = more detailed/turbulent magma
  // deltaHue: higher = taller magma structures
  constexpr uint8_t magmaDeltaValue = 12U;
  constexpr uint8_t magmaDeltaHue   = 10U;

  uint16_t ff_y_int = (uint16_t)*ff_y;
  uint16_t ff_z_int = (uint16_t)*ff_z;

  for (uint16_t i = 0; i < width; i++) {
    for (uint16_t j = 0; j < height; j++) {
      // Generate Perlin noise value (0-255)
      uint8_t noise = perlin8(i * magmaDeltaValue, (j + ff_y_int + hw_random8(2)) * magmaDeltaHue, ff_z_int);
      uint8_t paletteIndex = qsub8(noise, shiftHue[j]);  // Apply the vertical fade gradient
      CRGB col = SEGMENT.color_from_palette(paletteIndex, false, PALETTE_SOLID_WRAP, 0);  // Get color from palette
      SEGMENT.addPixelColorXY(i, height - 1 - j, col);  // magma rises from bottom of display
    }
  }
}

// Move and draw lava bombs (particles)
static void drawLavaBombs(const uint16_t width, const uint16_t height, float *particleData, float gravity, uint8_t particleCount) {
  for (uint16_t i = 0; i < particleCount; i++) {
    uint16_t idx = i * 4;

    particleData[idx + 3] -= gravity;
    particleData[idx + 0] += particleData[idx + 2];
    particleData[idx + 1] += particleData[idx + 3];

    float posX = particleData[idx + 0];
    float posY = particleData[idx + 1];

    if (posY > height + height / 4) {
      particleData[idx + 3] = -particleData[idx + 3] * 0.8f;
    }

    if (posY < (float)(height / 8) - 1.0f || posX < 0 || posX >= width) {
      particleData[idx + 0] = hw_random(0, width * 100) / 100.0f;
      particleData[idx + 1] = hw_random(0, height * 25) / 100.0f;
      particleData[idx + 2] = hw_random(-75, 75) / 100.0f;

      float baseVelocity = hw_random(60, 120) / 100.0f;
      if (hw_random8() < 50) {
        baseVelocity *= 1.6f;
      }
      particleData[idx + 3] = baseVelocity;
      continue;
    }

    int16_t xi = (int16_t)posX;
    int16_t yi = (int16_t)posY;

    if (xi >= 0 && xi < width && yi >= 0 && yi < height) {
      // Get a random color from the current palette
      uint8_t randomIndex = hw_random8(64, 128);
      CRGB pcolor = ColorFromPalette(SEGPALETTE, randomIndex, 255, LINEARBLEND);

      // Pre-calculate anti-aliasing weights
      float xf = posX - xi;
      float yf = posY - yi;
      float ix = 1.0f - xf;
      float iy = 1.0f - yf;

      uint8_t w0 = 255 * ix * iy;
      uint8_t w1 = 255 * xf * iy;
      uint8_t w2 = 255 * ix * yf;
      uint8_t w3 = 255 * xf * yf;

      int16_t yFlipped = height - 1 - yi;  // Flip Y coordinate

      SEGMENT.addPixelColorXY(xi, yFlipped, pcolor.scale8(w0));
      if (xi + 1 < width) 
        SEGMENT.addPixelColorXY(xi + 1, yFlipped, pcolor.scale8(w1));
      if (yFlipped - 1 >= 0)
        SEGMENT.addPixelColorXY(xi, yFlipped - 1, pcolor.scale8(w2));
      if (xi + 1 < width && yFlipped - 1 >= 0)
        SEGMENT.addPixelColorXY(xi + 1, yFlipped - 1, pcolor.scale8(w3));
    }
  }
}

static void mode_2D_magma(void) {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC;  // not a 2D set-up
  const uint16_t width = SEG_W;
  const uint16_t height = SEG_H;
  const uint8_t MAGMA_MAX_PARTICLES = width / 2;
  if (MAGMA_MAX_PARTICLES < 2) FX_FALLBACK_STATIC;  // matrix too narrow for lava bombs
  constexpr size_t SETTINGS_SUM_BYTES = 4; // 4 bytes for settings sum

  // Allocate memory: particles (4 floats each) + 2 floats for noise counters + shiftHue cache + settingsSum
  const uint16_t dataSize = (MAGMA_MAX_PARTICLES * 4 + 2) * sizeof(float) + height * sizeof(uint8_t) + SETTINGS_SUM_BYTES;
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC;  // allocation failed

  float* particleData = reinterpret_cast<float*>(SEGENV.data);
  float* ff_y = &particleData[MAGMA_MAX_PARTICLES * 4];
  float* ff_z = &particleData[MAGMA_MAX_PARTICLES * 4 + 1];
  uint32_t* settingsSumPtr = reinterpret_cast<uint32_t*>(&particleData[MAGMA_MAX_PARTICLES * 4 + 2]);
  uint8_t* shiftHue = reinterpret_cast<uint8_t*>(reinterpret_cast<uint8_t*>(settingsSumPtr) + SETTINGS_SUM_BYTES);

  // Check if settings changed
  uint32_t settingsKey = (uint32_t)SEGMENT.speed | ((uint32_t)SEGMENT.intensity << 8) |
      ((uint32_t)SEGMENT.custom1 << 16) | ((uint32_t)SEGMENT.custom2 << 24);
  bool settingsChanged = (*settingsSumPtr != settingsKey);

  if (SEGENV.call == 0 || settingsChanged) {
    // Intensity slider controls magma height
    uint16_t intensity = SEGMENT.intensity;
    uint16_t fadeRange = map(intensity, 0, 255, height / 3, height);

    // shiftHue controls the vertical color gradient (magma fades out toward top)
    for (uint16_t j = 0; j < height; j++) {
      if (j < fadeRange) {
        // prevent division issues and ensure smooth gradient
        if (fadeRange > 1) {
          shiftHue[j] = (uint8_t)(j * 255 / (fadeRange - 1));
        } else {
          shiftHue[j] = 0;  // Single row magma = no fade
        }
      } else {
        shiftHue[j] = 255;
      }
    }

    // Initialize all particles
    for (uint16_t i = 0; i < MAGMA_MAX_PARTICLES; i++) {
      uint16_t idx = i * 4;
      particleData[idx + 0] = hw_random(0, width * 100) / 100.0f;
      particleData[idx + 1] = hw_random(0, height * 25) / 100.0f;
      particleData[idx + 2] = hw_random(-75, 75) / 100.0f;

      float baseVelocity = hw_random(60, 120) / 100.0f;
      if (hw_random8() < 50) {
        baseVelocity *= 1.6f;
      }
      particleData[idx + 3] = baseVelocity;
    }
    *ff_y = 0.0f;
    *ff_z = 0.0f;
    *settingsSumPtr = settingsKey;
  }

  if (!shiftHue) FX_FALLBACK_STATIC;   // safety check

  // Speed control
  float speedfactor = SEGMENT.speed / 255.0f;
  speedfactor = speedfactor * speedfactor * 1.5f;
  if (speedfactor < 0.001f) speedfactor = 0.001f;

  // Gravity control
  float gravity = map(SEGMENT.custom2, 0, 255, 5, 20) / 100.0f;

  // Number of particles (lava bombs)
  uint8_t particleCount = map(SEGMENT.custom1, 0, 255, 0, MAGMA_MAX_PARTICLES);
  particleCount = constrain(particleCount, 0, MAGMA_MAX_PARTICLES);

  // Draw lava bombs in front of magma (or behind it)
  if (SEGMENT.check2) {
    drawMagma(width, height, ff_y, ff_z, shiftHue);
    SEGMENT.fadeToBlackBy(70);    // Dim the entire display to create trailing effect
    if (particleCount > 0) drawLavaBombs(width, height, particleData, gravity, particleCount);
  }
  else {
    if (particleCount > 0) drawLavaBombs(width, height, particleData, gravity, particleCount);
    SEGMENT.fadeToBlackBy(70);    // Dim the entire display to create trailing effect
    drawMagma(width, height, ff_y, ff_z, shiftHue);
  }

  // noise counters based on speed slider
  *ff_y += speedfactor * 2.0f;
  *ff_z += speedfactor;

  SEGENV.step++;
}
static const char _data_FX_MODE_2D_MAGMA[] PROGMEM = "Magma@Flow rate,Magma height,Lava bombs,Gravity,,,Bombs in front;;!;2;ix=192,c2=32,o2=1,pal=35";


/*
/  Ants (created by making modifications to the Rolling Balls code) - Bob Loeffler 2025
*   First slider is for the ants' speed.
*   Second slider is for the # of ants.
*   Third slider is for the Ants' size.
*   Fourth slider (custom2) is for blurring the LEDs in the segment.
*   Checkbox1 is for Gathering food (enabled if you want the ants to gather food, disabled if they are just walking).
*     We will switch directions when they get to the beginning or end of the segment when gathering food.
*     When gathering food, the Pass By option will automatically be enabled so they can drop off their food easier (and look for more food).
*   Checkbox2 is for Smear mode (enabled is smear pixel colors, disabled is no smearing)
*   Checkbox3 is for whether the ants will bump into each other (disabled) or just pass by each other (enabled)
*/

// Ant structure representing each ant's state
struct Ant {
  unsigned long lastBumpUpdate;  // the last time the ant bumped into another ant
  bool hasFood;
  float velocity;
  float position;  // (0.0 to 1.0 range)
};

constexpr unsigned MAX_ANTS = 32;
constexpr float MIN_COLLISION_TIME_MS = 2.0f;
constexpr float VELOCITY_MIN = 2.0f;
constexpr float VELOCITY_MAX = 10.0f;
constexpr unsigned ANT_SIZE_MIN = 1;
constexpr unsigned ANT_SIZE_MAX = 20;

// Helper function to get food pixel color based on ant and background colors
static uint32_t getFoodColor(uint32_t antColor, uint32_t backgroundColor) {
  if (antColor == WHITE)
    return (backgroundColor == YELLOW) ? GRAY : YELLOW;
  return (backgroundColor == WHITE) ? YELLOW : WHITE;
}

// Helper function to handle ant boundary wrapping or bouncing
static void handleBoundary(Ant& ant, float& position, bool gatherFood, bool atStart, unsigned long currentTime) {
  if (gatherFood) {
    // Bounce mode: reverse direction and update food status
    position = atStart ? 0.0f : 1.0f;
    ant.velocity = -ant.velocity;
    ant.lastBumpUpdate = currentTime;
    ant.position = position;
    ant.hasFood = atStart;  // Has food when leaving start, drops it at end
  } else {
    // Wrap mode: teleport to opposite end
    position = atStart ? 1.0f : 0.0f;
    ant.lastBumpUpdate = currentTime;
    ant.position = position;
  }
}

// Helper function to calculate ant color
static uint32_t getAntColor(int antIndex, int numAnts, bool usePalette) {
  if (usePalette)
    return SEGMENT.color_from_palette(antIndex * 255 / numAnts, false, (paletteBlend == 1 || paletteBlend == 3), 255);
  // Alternate between two colors for default palette
  return (antIndex % 3 == 1) ? SEGCOLOR(0) : SEGCOLOR(2);
}

// Helper function to render a single ant pixel with food handling
static void renderAntPixel(int pixelIndex, int pixelOffset, int antSize, const Ant& ant, uint32_t antColor, uint32_t backgroundColor, bool gatherFood) {
  bool isMovingBackward = (ant.velocity < 0);
  bool isFoodPixel = gatherFood && ant.hasFood && ((isMovingBackward && pixelOffset == 0) || (!isMovingBackward && pixelOffset == antSize - 1));
  if (isFoodPixel) {
    SEGMENT.setPixelColor(pixelIndex, getFoodColor(antColor, backgroundColor));
  } else {
    SEGMENT.setPixelColor(pixelIndex, antColor);
  }
}

static void mode_ants(void) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;

  // Allocate memory for ant data
  uint32_t backgroundColor = SEGCOLOR(1);
  unsigned dataSize = sizeof(Ant) * MAX_ANTS;
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC;  // Allocation failed

  Ant* ants = reinterpret_cast<Ant*>(SEGENV.data);

  // Extract configuration from segment settings
  unsigned numAnts = min(1 + (SEGLEN * SEGMENT.intensity >> 12), MAX_ANTS);
  bool gatherFood = SEGMENT.check1;
  bool SmearMode = SEGMENT.check2;
  bool passBy = SEGMENT.check3 || gatherFood;  // global no‑collision when gathering food is enabled
  unsigned antSize = map(SEGMENT.custom1, 0, 255, ANT_SIZE_MIN, ANT_SIZE_MAX) + (gatherFood ? 1 : 0);

  // Initialize ants on first call
  if (SEGENV.call == 0) {
    int confusedAntIndex = hw_random(0, numAnts);   // the first random ant to go backwards

    for (int i = 0; i < MAX_ANTS; i++) {
      ants[i].lastBumpUpdate = strip.now;

      // Random velocity
      float velocity = VELOCITY_MIN + (VELOCITY_MAX - VELOCITY_MIN) * hw_random16(1000, 5000) / 5000.0f;
      // One random ant moves in opposite direction
      ants[i].velocity = (i == confusedAntIndex) ? -velocity : velocity;
      // Random starting position (0.0 to 1.0)
      ants[i].position = hw_random16(0, 10000) / 10000.0f;
      // Ants don't have food yet
      ants[i].hasFood = false;
    }
  }

  // Calculate time conversion factor based on speed slider
  float timeConversionFactor = float(scale8(8, 255 - SEGMENT.speed) + 1) * 20000.0f;

  // Clear background if not in Smear mode
  if (!SmearMode) SEGMENT.fill(backgroundColor);

  // Update and render each ant
  for (int i = 0; i < numAnts; i++) {
    float timeSinceLastUpdate = float(int(strip.now - ants[i].lastBumpUpdate)) / timeConversionFactor;
    float newPosition = ants[i].position + ants[i].velocity * timeSinceLastUpdate;

    // Reset ants that wandered too far off-track (e.g., after intensity change)
    if (newPosition < -0.5f || newPosition > 1.5f) {
      newPosition = ants[i].position = hw_random16(0, 10000) / 10000.0f;
      ants[i].lastBumpUpdate = strip.now;
    }

    // Handle boundary conditions (bounce or wrap)
    if (newPosition <= 0.0f && ants[i].velocity < 0.0f) {
      handleBoundary(ants[i], newPosition, gatherFood, true, strip.now);
    } else if (newPosition >= 1.0f && ants[i].velocity > 0.0f) {
      handleBoundary(ants[i], newPosition, gatherFood, false, strip.now);
    }

    // Handle collisions between ants (if not passing by)
    if (!passBy) {
      for (int j = i + 1; j < numAnts; j++) {
        if (fabsf(ants[j].velocity - ants[i].velocity) < 0.001f) continue;  // Moving in same direction at same speed; avoids tiny denominators

        // Calculate collision time using physics -  collisionTime formula adapted from rolling_balls
        float timeOffset = float(int(ants[j].lastBumpUpdate - ants[i].lastBumpUpdate));
        float collisionTime = (timeConversionFactor * (ants[i].position - ants[j].position) + ants[i].velocity * timeOffset) / (ants[j].velocity - ants[i].velocity);

        // Check if collision occurred in valid time window
        float timeSinceJ = float(int(strip.now - ants[j].lastBumpUpdate));
        if (collisionTime > MIN_COLLISION_TIME_MS && collisionTime < timeSinceJ) {
          // Update positions to collision point
          float adjustedTime = (collisionTime + float(int(ants[j].lastBumpUpdate - ants[i].lastBumpUpdate))) / timeConversionFactor;
          ants[i].position += ants[i].velocity * adjustedTime;
          ants[j].position = ants[i].position;

          // Update collision time
          unsigned long collisionMoment = static_cast<unsigned long>(collisionTime + 0.5f) + ants[j].lastBumpUpdate;
          ants[i].lastBumpUpdate = collisionMoment;
          ants[j].lastBumpUpdate = collisionMoment;

          // Reverse the ant with greater speed magnitude
          if (fabsf(ants[i].velocity) > fabsf(ants[j].velocity)) {
            ants[i].velocity = -ants[i].velocity;
          } else {
            ants[j].velocity = -ants[j].velocity;
          }

          // Recalculate position after collision
          newPosition = ants[i].position + ants[i].velocity * float(int(strip.now - ants[i].lastBumpUpdate)) / timeConversionFactor;
        }
      }
    }

    // Clamp position to valid range
    newPosition = constrain(newPosition, 0.0f, 1.0f);
    unsigned pixelPosition = roundf(newPosition * (SEGLEN - 1));

    // Determine ant color
    uint32_t antColor = getAntColor(i, numAnts, SEGMENT.palette != 0);

    // Render ant pixels
    for (int pixelOffset = 0; pixelOffset < antSize; pixelOffset++) {
      unsigned currentPixel = pixelPosition + pixelOffset;
      if (currentPixel >= SEGLEN) break;
      renderAntPixel(currentPixel, pixelOffset, antSize, ants[i], antColor, backgroundColor, gatherFood);
    }

    // Update ant state
    ants[i].lastBumpUpdate = strip.now;
    ants[i].position = newPosition;
  }

  SEGMENT.blur(SEGMENT.custom2>>1);
}
static const char _data_FX_MODE_ANTS[] PROGMEM = "Ants@Ant speed,# of ants,Ant size,Blur,,Gathering food,Smear,Pass by;!,!,!;!;1;sx=192,ix=255,c1=32,c2=0,o1=1,o3=1";

/*
/  Perlinscape effect - a Perlin noise Landscape
*   Created by stepko as part of Stepko Land on soulmatelights.com
*   Adapted to WLED by Bob Loeffler with additional features (and help from Claude)
*   First slider is for speed/movement
*   Second slider is for zooming in/out (Perlin scaling)
*   Third slider is the X multiplier
*   Fourth slider is the Y multiplier
*   Fifth slider is the rotation speed (0 = do not rotate)
*   Check1 will randomize the horizontal and vertical directions (8 possible directions controlled by aux1)
*/
static void mode_2D_perlinscape(void) {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC;
  const uint16_t width = SEG_W;
  const uint16_t height = SEG_H;
  if (!SEGENV.allocateData(5 * sizeof(int32_t) + sizeof(uint32_t))) FX_FALLBACK_STATIC;

  uint32_t speedMult = map(SEGMENT.speed, 0, 255, 1, 30);
  uint32_t t = strip.now / 10;
  uint8_t  Xmult = map(SEGMENT.custom1, 0, 255, 0, 64);
  uint8_t  Ymult = map(SEGMENT.custom2, 0, 255, 0, 64);

  int32_t &offX = *(reinterpret_cast<int32_t*>(SEGENV.data) + 0);
  int32_t &offY = *(reinterpret_cast<int32_t*>(SEGENV.data) + 1);
  int32_t &stepX = *(reinterpret_cast<int32_t*>(SEGENV.data) + 2);
  int32_t &stepY = *(reinterpret_cast<int32_t*>(SEGENV.data) + 3);
  int32_t &angle = *(reinterpret_cast<int32_t*>(SEGENV.data) + 4);
  uint32_t &prevT = *(reinterpret_cast<uint32_t*>(reinterpret_cast<int32_t*>(SEGENV.data) + 5));

  if (SEGENV.call == 0) {
    SEGENV.aux0 = hw_random16(5000, 10000);
    SEGENV.aux1 = 0;
    offX  = 0;
    offY  = 0;
    stepX = 256;   // 1.0 in Q8
    stepY = 256;   // 1.0 in Q8
    angle = 0;
    prevT = t;
  }

  // change direction
  if (SEGMENT.check1 && (strip.now - SEGENV.step > SEGENV.aux0)) {
    SEGENV.aux0 = hw_random16(5000, 10000);
    SEGENV.aux1 = hw_random8(8);  // random direction
    SEGENV.step = strip.now;
  }

  // direction lookup table {targetX, targetY} in Q8 format
  static const int16_t direction[8][2] = {
    {   0, -256}, // down
    { 256, -256}, // down-left
    { 256,    0}, // left
    { 256,  256}, // up-left
    {   0,  256}, // up
    {-256,  256}, // up-right
    {-256,    0}, // right
    {-256, -256}, // down-right
  };

  int16_t targetX = direction[SEGENV.aux1][0];
  int16_t targetY = direction[SEGENV.aux1][1];

  stepX += ((targetX - stepX) * 13) >> 8;
  stepY += ((targetY - stepY) * 13) >> 8;

  // dt in raw milliseconds
  uint32_t udt = strip.now - prevT;
  int32_t dt = (udt > 500) ? 0 : (int32_t)udt;
  offX += (stepX * dt * speedMult) >> 14;
  offY += (stepY * dt * speedMult) >> 14;
  prevT = strip.now;

  int32_t tX = static_cast<int32_t>(static_cast<uint16_t>(offX) << 1U);
  int32_t tY = static_cast<int32_t>(static_cast<uint16_t>(offY) << 1U);

  // Rotation — cos16/sin16 return Q15 (-32768..32767 = -1.0..1.0)
  int32_t cosA = 1024;  // Q10: 1.0 = 1024
  int32_t sinA = 0;

  // rotate if rotation speed slider is not 0
  if (SEGMENT.custom3 > 0) {
    int32_t dirOffset = 0;

    if (!SEGMENT.check1) {
      // rotation in one direction
      angle = ((angle + (int32_t)SEGMENT.custom3 * dt) & 0xFFFF);
    } else {
      // rotation on direction change
      float moveAngle = atan2f((float)stepY, (float)stepX);
      dirOffset = (int32_t)(moveAngle * 32768.0f / (float)M_PI);
      int8_t rotDir = (stepX >= 0) ? 1 : -1;  // clockwise vs counter-clockwise
      angle = ((angle + rotDir * (int32_t)SEGMENT.custom3 * dt) & 0xFFFF);
    }

    cosA = cos16_t((uint16_t)(angle + dirOffset)) >> 5;
    sinA = sin16_t((uint16_t)(angle + dirOffset)) >> 5;
  }

  // Fixed offsets to spread the three Perlin calls into different color regions (300 just looks good)
  constexpr uint16_t colorOffX = 300, colorOffY = 300;

  // Center in Q8 (avoids 0.5 fractions)
  int32_t cx256 = (int32_t)width  * 128;
  int32_t cy256 = (int32_t)height * 128;

  // scale: map intensity 0-255 -> 10-200, then store as Q8 (divide by 100 baked in)
  int32_t scale_q8 = (int32_t)map(SEGMENT.intensity, 0, 255, 10, 200) * 256 / 100;

  for (uint16_t x = 0; x < width; x++) {
    for (uint16_t y = 0; y < height; y++) {
      // (x - cx) and (y - cy) in Q8
      int32_t dx256 = (int32_t)x * 256 - cx256;
      int32_t dy256 = (int32_t)y * 256 - cy256;

      // Rotation in Q8: cosA/sinA are Q10, dx/dy are Q8
      // cosA*dx >> 10 = Q8 result; add cx256 to re-center
      int32_t rx256 = ((cosA * dx256 - sinA * dy256) >> 10) + cx256;
      int32_t ry256 = ((sinA * dx256 + cosA * dy256) >> 10) + cy256;

      // scaled_x = rx * Xmult * scale
      // rx256 is Q8, scale_q8 is Q8 => product is Q16, >> 16 gives integer
      int32_t scaled_x = int32_t((int64_t(rx256) * Xmult * scale_q8) >> 16);
      int32_t scaled_y = int32_t((int64_t(ry256) * Ymult * scale_q8) >> 16);

      if (SEGMENT.palette == 0) {
        SEGMENT.setPixelColorXY(x, y, perlin8(scaled_x + tX, scaled_y + tY, t), perlin8(scaled_x + tX, scaled_y + tY + colorOffY), perlin8(scaled_x + tX + colorOffX, scaled_y + tY));
      } else {
        uint8_t paletteIndex = perlin8(scaled_x + tX, scaled_y + tY, t);
        uint8_t brightness = perlin8(scaled_x + tX + colorOffX, scaled_y + tY + colorOffY);
        SEGMENT.setPixelColorXY(x, y, SEGMENT.color_from_palette(paletteIndex, false, PALETTE_SOLID_WRAP, brightness));
      }
    }
  }
}
static const char _data_FX_MODE_2D_PERLINSCAPE[] PROGMEM = "Perlinscape@!,Zoom (In/Out),X multiplier,Y multiplier,Rotation speed,Random direction;;!;2;c3=0,o1=1,pal=0";


/*
 * Dissolve Plus
 *   Modifications to original Dissolve effect by Bob Loeffler
 *   slider 1 is for the delay interval between dissolving and filling
 *   slider 2 is for the dissolving speed
 *   slider 3 is for the filling speed
 *   slider 4 is for the delay when only one LED is lit and when in lastOne mode (not used if Last One checkbox is not selected)
 *     If set to max value (255), the effect will not redraw any LEDs, so this can be used with a playlist and physical button to,
 *     for example, restart the animation by unchecking checkbox 3 in a preset and then checking it again with another preset.
 *     This was requested in https://github.com/wled/WLED/issues/1044
 *   slider 5 is for the rate at which the LEDs will fade away (if set to 0, they will immediately change to the background color; this is the original Dissolve FX rate)
 *   checkbox 1 is to select random colors
 *   checkbox 2 is to force it to wait until all LEDs have been completely filled or dissolved
 *   checkbox 3 is to select whether one last LED will stay lit (like a "last one standing" or "sole survivor")
 *   aux0: 3 packed values: phase/stage of dissolve/refill process, whether done dissolving/refilling, and previous value of lastOneMode
 *   aux1: random survivor pixel index
 */
#define DISSOLVE_PHASE          (SEGENV.aux0 & 0xFF)
#define DISSOLVE_DONE           ((SEGENV.aux0 >> 8) & 0x01)
#define DISSOLVE_PREV_LAST_ONE  ((SEGENV.aux0 >> 9) & 0x01)
#define SET_PHASE(p)            (SEGENV.aux0 = (SEGENV.aux0 & 0xFF00) | (p))
#define SET_DONE(d)             (SEGENV.aux0 = (SEGENV.aux0 & 0xFEFF) | ((d) << 8))
#define SET_PREV_LAST_ONE(d)    (SEGENV.aux0 = (SEGENV.aux0 & 0xFDFF) | ((d) << 9))

static void mode_dissolveplus(void) {
  unsigned dataSize = sizeof(uint32_t) * (SEGLEN + 1);
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed
  uint32_t* pixels = reinterpret_cast<uint32_t*>(SEGENV.data);
  uint32_t& storedBg = pixels[SEGLEN];

  constexpr unsigned PHASE_FILL = 0;
  constexpr unsigned PHASE_DISSOLVE = 1;
  constexpr unsigned PHASE_FILL_SURVIVOR = 2;
  constexpr unsigned PHASE_DISSOLVE_SURVIVOR = 3;
  constexpr unsigned PHASE_PAUSE_SURVIVOR = 4;

  bool lastOneMode = SEGMENT.check3;

  if (SEGENV.call == 0) {
    for (unsigned i = 0; i < SEGLEN; i++) pixels[i] = SEGCOLOR(1);
    storedBg = SEGCOLOR(1);
    SET_PHASE(PHASE_DISSOLVE);
    SEGENV.aux1 = hw_random16(SEGLEN);
    SET_DONE(0);
    SET_PREV_LAST_ONE(lastOneMode ? 1 : 0);
  } else if (storedBg != SEGCOLOR(1)) {
    for (unsigned i = 0; i < SEGLEN; i++) {
      if (pixels[i] == storedBg) pixels[i] = SEGCOLOR(1);
    }
    storedBg = SEGCOLOR(1);
  }

  // Restart if lastOneMode changed to true
  if ((bool)DISSOLVE_PREV_LAST_ONE != lastOneMode) {
    if (lastOneMode) {
      SET_PHASE(PHASE_DISSOLVE);
      unsigned attempts = 0;
      do {
        SEGENV.aux1 = hw_random16(SEGLEN);
        attempts++;
      } while (pixels[SEGENV.aux1] == SEGCOLOR(1) && attempts < SEGLEN);
    } else {
      if (DISSOLVE_PHASE == PHASE_DISSOLVE_SURVIVOR) {
        SET_PHASE(PHASE_DISSOLVE);
      } else if (DISSOLVE_PHASE == PHASE_FILL_SURVIVOR) {
        SET_PHASE(PHASE_FILL);      
      }
    }
    SET_DONE(0);
    SEGENV.step = 0;
    SET_PREV_LAST_ONE(lastOneMode ? 1 : 0);
  }

  // Phase 4: pause and keep only one pixel lit
  if (DISSOLVE_PHASE == PHASE_PAUSE_SURVIVOR) {
    uint16_t lastOneDelay = SEGMENT.custom2 << 1;
    if (lastOneDelay < 1) lastOneDelay = 1;
    bool freezeForever = lastOneMode && SEGMENT.custom2 == 255;
    if (freezeForever) {
      SEGENV.step++;
      return;
    }
    if (SEGENV.step >= lastOneDelay) {
      SEGENV.step = 0;
      SET_PHASE(PHASE_FILL_SURVIVOR);
      SET_DONE(0);
    } else {
      SEGENV.step++;
    }
    for (unsigned i = 0; i < SEGLEN; i++)
      SEGMENT.setPixelColor(i, pixels[i]);
    return;
  }

  bool filling = (DISSOLVE_PHASE == PHASE_FILL || DISSOLVE_PHASE == PHASE_FILL_SURVIVOR);
  bool forceComplete = lastOneMode && (DISSOLVE_PHASE == PHASE_FILL_SURVIVOR || DISSOLVE_PHASE == PHASE_DISSOLVE_SURVIVOR);

  for (unsigned j = 0; j <= SEGLEN / 15; j++) {
    if (hw_random8() <= (filling ? SEGMENT.custom1 : SEGMENT.intensity)) { // set the fill or dissolve speed
      for (size_t times = 0; times < 10; times++) { //attempt to spawn a new pixel 10 times
        unsigned i = hw_random16(SEGLEN);
        if (lastOneMode && DISSOLVE_PHASE == PHASE_DISSOLVE_SURVIVOR && i == SEGENV.aux1) continue;

        if (filling) { // fill with primary/palette color
          if (pixels[i] == storedBg) {
            uint32_t c;
            if (SEGMENT.check1) {
              uint8_t pId = SEGMENT.palette;
              c = (pId == 0) ? SEGMENT.color_wheel(hw_random8()) : SEGMENT.color_from_palette(hw_random16(SEGLEN), true, PALETTE_SOLID_WRAP, 0);
              if (c == SEGCOLOR(1)) c ^= 0x00000001;  // flip the last bit to make sure it is slightly different than the background color
              pixels[i] = c;
            } else {
              c = SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0);
              if (c == SEGCOLOR(1)) c ^= 0x00000001;
              pixels[i] = c;
            }
            break;
          }
        } else {  //dissolve to secondary/background color
          if (pixels[i] != storedBg) {
            uint8_t fadeRate = SEGENV.custom3;  // (slider values are 0 -> 31)
            if (fadeRate > 0) {  // fade progressively towards the background color by the fadeRate value
              uint32_t c = color_blend(pixels[i], SEGCOLOR(1), fadeRate << 2);
              pixels[i] = c;
            } else {  // quickly fade to the background color if 0 is selected on custom3 slider)
              pixels[i] = storedBg;
            }
            break;
          }
        }
      }
    }
  }

  if (lastOneMode && (DISSOLVE_PHASE == PHASE_FILL_SURVIVOR || DISSOLVE_PHASE == PHASE_DISSOLVE_SURVIVOR)) {
    if (pixels[SEGENV.aux1] == SEGCOLOR(1)) {
      uint32_t c;
      if (SEGMENT.check1) {
        uint8_t pId = SEGMENT.palette;
        c = (pId == 0) ? SEGMENT.color_wheel(hw_random8()) : SEGMENT.color_from_palette(hw_random16(SEGLEN), true, PALETTE_SOLID_WRAP, 0);
      } else {
        c = SEGMENT.color_from_palette(SEGENV.aux1, true, PALETTE_SOLID_WRAP, 0);
      }
      if (c == SEGCOLOR(1)) c ^= 0x00000001;
      pixels[SEGENV.aux1] = c;
    }
  }

  unsigned incompletePixels = 0;
  for (unsigned i = 0; i < SEGLEN; i++) {
    SEGMENT.setPixelColor(i, pixels[i]); // fix for #4401
    if (SEGMENT.check2 || forceComplete) {
      if (lastOneMode && DISSOLVE_PHASE == PHASE_DISSOLVE_SURVIVOR && i == SEGENV.aux1) continue;
      if (filling) {
        if (pixels[i] == storedBg) incompletePixels++;
      } else {
        if (pixels[i] != storedBg) incompletePixels++;
      }
    }
  }

  if ((SEGMENT.check2 || forceComplete) && incompletePixels == 0 && !DISSOLVE_DONE) {
    SET_DONE(1);
    SEGENV.step = 0;
  }

  bool stepReady = (DISSOLVE_DONE || (!SEGMENT.check2 && !forceComplete)) && SEGENV.step > (255 - SEGMENT.speed) + 15U;

  if (stepReady) {
    SEGENV.step = 0;
    SET_DONE(0);
    if (!lastOneMode) {
      SET_PHASE(DISSOLVE_PHASE == PHASE_FILL ? PHASE_DISSOLVE : PHASE_FILL);
    } else {
      switch (DISSOLVE_PHASE) {
        case PHASE_FILL: SET_PHASE(PHASE_DISSOLVE); break;
        case PHASE_DISSOLVE: SET_PHASE(PHASE_FILL_SURVIVOR); break;
        case PHASE_FILL_SURVIVOR: {
          unsigned attempts = 0;
          do {
            SEGENV.aux1 = hw_random16(SEGLEN);
            attempts++;
          } while (pixels[SEGENV.aux1] == SEGCOLOR(1) && attempts < SEGLEN);
          SET_PHASE(PHASE_DISSOLVE_SURVIVOR);
          break;
        }
        case PHASE_DISSOLVE_SURVIVOR: SET_PHASE(PHASE_PAUSE_SURVIVOR); break;
        case PHASE_PAUSE_SURVIVOR: SET_PHASE(PHASE_FILL_SURVIVOR); break;
      }
    }
  } else {
    SEGENV.step++;
  }
}
#undef DISSOLVE_PHASE
#undef DISSOLVE_DONE
#undef DISSOLVE_PREV_LAST_ONE
#undef SET_PHASE
#undef SET_DONE
#undef SET_PREV_LAST_ONE

static const char _data_FX_MODE_DISSOLVEPLUS[] PROGMEM = "Dissolve Plus@Repeat speed,Dissolve speed,Fill speed,Last one delay,Fade rate,Random,Complete,Last one;!,!;!;;o2=1";


// AI: below section was generated by an AI
/*
 * Jack-o-Lantern (2D, optionally audio reactive)
 *   A carved pumpkin with a flickering candle inside and an animated mouth.
 *   The pumpkin is drawn procedurally (no bitmap), so it scales to any matrix size. It is recognizable from about 16x16.
 *   All shapes are defined in normalized coordinates where the pumpkin body is the unit circle
 *   (Q8: 256 = 1.0, v grows downwards).
 *   Pixels are supersampled (up to 4x4 samples) so that edges and the moving mouth look smooth on small matrices.
 *   Audio: only real AudioReactive data is used (no sound simulation). When AudioReactive is not available, or when it
 *   stays silent for a few seconds (e.g. no microphone connected), the mouth runs its own animation.
 *   First slider (speed) sets the speed of the mouth animation when there is no sound
 *   Second slider (intensity) sets the strength of the candle flicker
 *   Third slider (custom1) sets how much candle light shines through the pumpkin skin
 *   Fourth slider (custom2) sets the audio sensitivity
 *   Checkbox 1 selects a steady "chomp" instead of random "talking" when there is no sound
 *   Checkbox 2 keeps the mouth animating in silence. If unchecked, the mouth stays shut until sound is heard
 *   (only when AudioReactive is enabled)
 *   Checkbox 3 uses the segment colors (1: pumpkin, 2: candle light, 3: stem) instead of the built-in colors
 */

// geometry in normalized coordinates (Q8, pumpkin body = unit circle)
constexpr int32_t  JACK_BODY_ASPECT        = 294;      // body width/height ratio (Q8, 1.15 = slightly squat)
constexpr int32_t  JACK_STEM_BASE          = -200;     // stem starts inside the top of the body
constexpr int32_t  JACK_STEM_HALF_W        = 32;
constexpr int32_t  JACK_STEM_LEAN          = 40;       // horizontal lean of the stem per unit of height (Q8)
constexpr int32_t  JACK_EYE_X              = 100;      // horizontal distance of the eye centers from the middle
constexpr int32_t  JACK_EYE_TOP            = -150;     // eyes are triangles pointing up
constexpr int32_t  JACK_EYE_BOTTOM         = -40;
constexpr int32_t  JACK_EYE_HALF_W         = 58;
constexpr int32_t  JACK_NOSE_TOP           = -25;
constexpr int32_t  JACK_NOSE_BOTTOM        = 55;
constexpr int32_t  JACK_NOSE_HALF_W        = 34;
constexpr int32_t  JACK_MOUTH_HALF_W       = 180;
constexpr int32_t  JACK_MOUTH_TOP          = 70;       // upper edge of the mouth at its corners
constexpr int32_t  JACK_MOUTH_SMILE        = 35;       // how much lower the upper edge is in the middle
constexpr int32_t  JACK_MOUTH_SHUT         = 40;       // mouth height in the middle when closed
constexpr int32_t  JACK_MOUTH_OPEN         = 80;       // additional mouth height when fully open
constexpr int32_t  JACK_TOOTH_X            = 75;       // horizontal distance of the two upper teeth from the middle
constexpr int32_t  JACK_TOOTH_HALF_W       = 22;
constexpr int32_t  JACK_TOOTH_LEN          = 115;      // tooth length relative to the local mouth height (Q8)
constexpr int32_t  JACK_FLAME_V            = 110;      // vertical position of the candle flame
// shading and colors
constexpr int32_t  JACK_FLAME_FALLOFF      = 50;       // how fast candle light fades with distance from the flame
constexpr int32_t  JACK_RIM_DARKEN         = 110;      // darkening of the skin towards the outline
constexpr uint8_t  JACK_RIB_DEPTH          = 100;      // darkening of the skin between the lobes
constexpr uint8_t  JACK_SKIN_AMBIENT       = 85;       // skin brightness without any candle light shining through
constexpr uint32_t JACK_SKIN_COLOR         = 0xFF6000;
constexpr uint32_t JACK_STEM_COLOR         = 0x3A7A16;
constexpr uint32_t JACK_FLAME_BRIGHT       = 0xFFD848;
constexpr uint32_t JACK_FLAME_DIM          = 0xFF8410;
// animation timing
constexpr uint32_t JACK_MAX_DT             = 100;      // ms, limits jumps after pauses or time base changes
constexpr uint32_t JACK_MOUTH_RATE_MIN     = 64;       // mouth animation phase increment per ms (Q8) at speed 0
constexpr uint32_t JACK_MOUTH_RATE_STEP    = 3;        // additional phase increment per ms for each speed step
constexpr uint32_t JACK_MOUTH_ATTACK       = 12;       // smoothing of the mouth opening per ms (Q8)
constexpr uint32_t JACK_MOUTH_RELEASE      = 4;        // smoothing of the mouth closing per ms (Q8)
constexpr uint8_t  JACK_CHOMP_REST         = 48;       // part of the chomp cycle where the mouth stays shut
constexpr uint8_t  JACK_TALK_PAUSE         = 100;      // talking pauses while the slow "sentence" noise is below this value
constexpr uint8_t  JACK_TALK_REST          = 100;      // syllable noise below this value keeps the mouth shut
constexpr uint8_t  JACK_FLARE_GAIN         = 160;      // candle flare from sound volume
constexpr uint32_t JACK_FLARE_DECAY        = 128;      // candle flare fade per ms (Q8), a full flare fades out in about 0.5s
// audio
constexpr float    JACK_SILENCE_LEVEL      = 2.0f;     // volume (0-255) below this value is silence
constexpr uint32_t JACK_SILENCE_TIMEOUT_MS = 3000;     // switch to the mouth animation after this much silence

enum JackMaterial : uint8_t { JACK_BACKGROUND, JACK_SKIN, JACK_STEM, JACK_LIGHT };

struct JackState {
  uint32_t lastFrame; // strip.now of the previous frame
  uint32_t lastSound; // strip.now when sound was last heard
  uint32_t phase;     // phase of the mouth animation (Q8)
  uint16_t mouthOpen; // smoothed mouth opening (0-65535)
  uint16_t flare;     // extra candle brightness from loud sounds (Q8, keeps fractional fading for any frame time)
};

/*
 * Returns what is visible at the normalized position (u,v): background, pumpkin skin, stem or candle light (carved face).
 * @param stemTop     upper end of the stem (normalized v)
 * @param mouthHeight current height of the mouth in its middle (normalized)
 */
static uint8_t jackMaterialAt(int32_t u, int32_t v, int32_t stemTop, int32_t mouthHeight) {
  // stem, leaning slightly to the right towards its top
  if (v < JACK_STEM_BASE && v >= stemTop) {
    int32_t lean = (JACK_STEM_BASE - v) * JACK_STEM_LEAN / 256;
    if (abs(u - lean) <= JACK_STEM_HALF_W) return JACK_STEM;
  }
  if (u * u + v * v > 65536) return JACK_BACKGROUND; // outside of the body
  int32_t au = abs(u); // the face is symmetric
  // eyes: triangles pointing up
  if (v >= JACK_EYE_TOP && v <= JACK_EYE_BOTTOM && abs(au - JACK_EYE_X) * (JACK_EYE_BOTTOM - JACK_EYE_TOP) <= JACK_EYE_HALF_W * (v - JACK_EYE_TOP)) return JACK_LIGHT;
  // nose: small triangle pointing up
  if (v >= JACK_NOSE_TOP && v <= JACK_NOSE_BOTTOM && au * (JACK_NOSE_BOTTOM - JACK_NOSE_TOP) <= JACK_NOSE_HALF_W * (v - JACK_NOSE_TOP)) return JACK_LIGHT;
  // mouth: smile-shaped slit that tapers towards the corners, its lower edge drops when the mouth opens
  if (au < JACK_MOUTH_HALF_W) {
    int32_t profile = 256 - au * au * 256 / (JACK_MOUTH_HALF_W * JACK_MOUTH_HALF_W); // 256 in the middle, 0 at the corners
    int32_t top = JACK_MOUTH_TOP + JACK_MOUTH_SMILE * profile / 256;
    int32_t height = mouthHeight * profile / 256;
    int32_t bottom = top + height;
    if (v >= top && v <= bottom) {
      int32_t tooth = height * JACK_TOOTH_LEN / 256;
      if (abs(au - JACK_TOOTH_X) < JACK_TOOTH_HALF_W && v < top + tooth) return JACK_SKIN; // two upper teeth
      if (au < JACK_TOOTH_HALF_W && v > bottom - tooth) return JACK_SKIN;                   // one lower tooth
      return JACK_LIGHT;
    }
  }
  return JACK_SKIN;
}

static void mode_2D_jackolantern(void) {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up
  if (!SEGENV.allocateData(sizeof(JackState))) FX_FALLBACK_STATIC; // allocation failed
  JackState* state = reinterpret_cast<JackState*>(SEGENV.data);

  int cols = SEG_W;
  int rows = SEG_H;
  uint32_t now = strip.now;

  if (SEGENV.call == 0) {
    state->lastFrame = now;
    state->lastSound = now - JACK_SILENCE_TIMEOUT_MS; // start in silence until sound is heard
    state->phase = 0;
    state->mouthOpen = 0;
    state->flare = 0;
  }
  uint32_t dt = min(now - state->lastFrame, JACK_MAX_DT);
  state->lastFrame = now;

  // audio: use real AudioReactive data only, do not use simulated sound
  um_data_t *um_data;
  bool haveAudio = UsermodManager::getUMData(&um_data, USERMOD_ID_AUDIOREACTIVE);
  uint8_t volume = 0;
  bool peak = false;
  if (haveAudio) {
    float volumeSmth = *(float*)um_data->u_data[0];
    peak = *(uint8_t*)um_data->u_data[3];
    if (volumeSmth > JACK_SILENCE_LEVEL) state->lastSound = now;
    volume = constrain(int(volumeSmth * float(SEGMENT.custom2 + 16) / 128.0f), 0, 255); // sensitivity: x0.125 to x2.1
  }
  bool hearing = haveAudio && (now - state->lastSound < JACK_SILENCE_TIMEOUT_MS);

  // mouth: follow the sound, otherwise talk or chomp on its own
  uint8_t target = 0;
  if (hearing) {
    target = volume;
  } else if (!haveAudio || SEGMENT.check2) {
    state->phase += dt * (JACK_MOUTH_RATE_MIN + SEGMENT.speed * JACK_MOUTH_RATE_STEP);
    if (SEGMENT.check1) {
      target = qsub8(sin8_t(uint8_t(state->phase >> 10)), JACK_CHOMP_REST) * 255 / (255 - JACK_CHOMP_REST);
    } else {
      // syllables from fast noise, pauses between "sentences" from slow noise
      // (perlin noise is periodic in 16 bit, so the casts wrap seamlessly)
      uint8_t sentence = perlin8(uint16_t(state->phase >> 11));
      uint8_t syllable = perlin8(uint16_t(state->phase >> 8));
      if (sentence >= JACK_TALK_PAUSE) target = min(qsub8(syllable, JACK_TALK_REST) * 2, 255);
    }
  }
  int32_t diff = (int32_t(target) << 8) - state->mouthOpen;
  int32_t alpha = min(dt * (diff > 0 ? JACK_MOUTH_ATTACK : JACK_MOUTH_RELEASE), uint32_t(256));
  state->mouthOpen += diff * alpha / 256;
  int32_t mouthHeight = JACK_MOUTH_SHUT + (state->mouthOpen >> 8) * JACK_MOUTH_OPEN / 255;

  // candle: two octaves of noise, intensity sets the flicker depth, loud sounds make it flare
  uint8_t fastNoise = perlin8(uint16_t(now << 1));
  uint8_t slowNoise = perlin8(uint16_t((now >> 1) + 0x8000));
  uint8_t level = 255 - scale8(255 - ((fastNoise * 3 + slowNoise) >> 2), SEGMENT.intensity);
  uint32_t flareFade = dt * JACK_FLARE_DECAY;
  state->flare = (state->flare > flareFade) ? state->flare - flareFade : 0;
  if (hearing) {
    state->flare = max(state->flare, uint16_t(scale8(volume, JACK_FLARE_GAIN) << 8));
    if (peak) state->flare = 255 << 8;
  }
  level += scale8(255 - level, state->flare >> 8);
  int32_t flameU = (int32_t(slowNoise) - 128) * SEGMENT.intensity / 512; // the flame sways sideways
  uint8_t skinBri = JACK_SKIN_AMBIENT + scale8(255 - JACK_SKIN_AMBIENT, scale8(level, SEGMENT.custom1));

  bool customColors = SEGMENT.check3;
  uint32_t skinColor = customColors ? SEGCOLOR(0) : JACK_SKIN_COLOR;
  uint32_t lightColor = customColors ? SEGCOLOR(1) : JACK_FLAME_BRIGHT;
  uint32_t dimColor = customColors ? SEGCOLOR(1) : JACK_FLAME_DIM;
  uint32_t stemColor = customColors ? SEGCOLOR(2) : JACK_STEM_COLOR;

  // size and position of the pumpkin (Q8 pixels): leave 1/8 of the height for the stem, keep the body aspect ratio
  int32_t ry = rows * 112;
  int32_t rx = cols * 128;
  if (rx * 256 > ry * JACK_BODY_ASPECT) {
    rx = ry * JACK_BODY_ASPECT / 256; // wide matrix: limit the width
  } else {
    ry = rx * 256 / JACK_BODY_ASPECT; // square or tall matrix: limit the height
  }
  int32_t stemH = ry * 2 / 7;
  int32_t top = (rows * 256 - 2 * ry - stemH) / 2; // center vertically
  int32_t cx = cols * 128;
  int32_t cy = top + stemH + ry;
  int32_t invRx = (1 << 24) / rx; // pixel (Q8) to normalized (Q8) conversion factors (Q16)
  int32_t invRy = (1 << 24) / ry;
  int32_t stemTop = -256 - stemH * 256 / ry;
  unsigned lobes = (rx >= 6 * 256) ? 5 : 3; // fewer lobes on small matrices to keep the ribs visible

  // supersampling: keep the number of samples per frame roughly constant
  unsigned pixelCount = cols * rows;
  unsigned ss = (pixelCount <= 400) ? 4 : (pixelCount <= 1600) ? 2 : 1; // samples per axis
  unsigned samples = ss * ss;
  int32_t subU[4], subV[4];
  for (unsigned i = 0; i < ss; i++) {
    int32_t offset = int32_t((2 * i + 1) * 128 / ss) - 128; // sample position relative to the pixel center (Q8 pixels)
    subU[i] = offset * invRx / 65536;
    subV[i] = offset * invRy / 65536;
  }

  // only the bounding box of the pumpkin needs to be rendered
  int yStart = top / 256;
  int yEnd = min(rows - 1, int((top + 2 * ry + stemH) / 256));
  int xStart = (cx - rx) / 256;
  int xEnd = min(cols - 1, int((cx + rx) / 256));

  SEGMENT.fill(BLACK);
  for (int y = yStart; y <= yEnd; y++) {
    int32_t vc = (y * 256 + 128 - cy) * invRy / 65536;
    // half width of the body in this row, used to bend the ribs around the body
    int32_t rowHalf = max(int32_t(sqrt32_bw(max(int32_t(0), 65536 - vc * vc))), int32_t(16));
    int32_t rowInv = 65536 / rowHalf;
    for (int x = xStart; x <= xEnd; x++) {
      int32_t uc = (x * 256 + 128 - cx) * invRx / 65536;
      unsigned nSkin = 0, nStem = 0, nLight = 0;
      for (unsigned j = 0; j < ss; j++) {
        for (unsigned i = 0; i < ss; i++) {
          switch (jackMaterialAt(uc + subU[i], vc + subV[j], stemTop, mouthHeight)) {
            case JACK_SKIN:  nSkin++;  break;
            case JACK_STEM:  nStem++;  break;
            case JACK_LIGHT: nLight++; break;
            default: break;
          }
        }
      }
      if (nSkin + nStem + nLight == 0) continue; // background

      // average color of the samples that are not carved out (skin, stem and background)
      uint32_t r = 0, g = 0, b = 0, w = 0;
      const auto addColor = [&](uint32_t c, unsigned n) { r += R(c) * n; g += G(c) * n; b += B(c) * n; w += W(c) * n; };
      if (nSkin) {
        int32_t d2 = min(uc * uc + vc * vc, int32_t(65536));
        uint8_t rim = 255 - d2 * JACK_RIM_DARKEN / 65536;
        int32_t lobeU = constrain(uc * rowInv / 256, int32_t(-256), int32_t(256)); // position across the curved surface
        unsigned lobePos = ((lobeU + 256) * lobes) & 511;                          // position within a lobe
        uint8_t bump = (sin8_t(lobePos >> 2) - 128) * 2;                           // half sine wave: 0 at the ribs, 254 in the middle of a lobe
        uint8_t ribs = 255 - scale8(JACK_RIB_DEPTH, 255 - bump);
        addColor(color_fade(skinColor, scale8(scale8(rim, ribs), skinBri)), nSkin);
      }
      if (nStem) addColor(stemColor, nStem);
      unsigned nOther = samples - nLight;
      uint32_t color = nOther ? RGBW32(r / nOther, g / nOther, b / nOther, w / nOther) : BLACK;
      if (nLight) {
        int32_t du = uc - flameU;
        int32_t dv = vc - JACK_FLAME_V;
        uint8_t falloff = min((du * du + dv * dv) * JACK_FLAME_FALLOFF / 65536, int32_t(255));
        uint8_t bri = scale8(level, 255 - falloff);
        uint32_t light = color_fade(color_blend(dimColor, lightColor, bri), bri);
        // the carved face glows: a pixel that is half covered is already fully lit, keeps small faces readable
        color = color_blend(color, light, min(nLight * 510 / samples, 255u));
      }
      SEGMENT.setPixelColorXY(x, y, color);
    }
  }
}
static const char _data_FX_MODE_2D_JACKOLANTERN[] PROGMEM = "Jack-o-Lantern@Mouth speed,Flicker,Glow,Sensitivity,,Chomp,Animate in silence,Custom colors;Pumpkin,Light,Stem;;2v;sx=96,ix=128,c1=96,c2=128,o2=1";
// AI: end



// Infinity30 | 6.3 PL. All twenty effects share one music engine.
// Only the opt-in riser strobe runs a timed sequence after a musical trigger.
// The FFT is read once per frame. Missing sound never generates artificial kicks.
namespace Infinity30 {
constexpr uint8_t mode4D=5, modeWeave=6, modeAurora=7, modeHypno=8, modeStorm=9, modeDisco=10;
constexpr uint8_t modePaint=11, modeLife=12, modeEclipse=13, modeStage=14;
constexpr uint8_t modeAtoms=15, modeSand=16, modeRoom=17;
constexpr uint8_t modeMeter=18, modeNova=19, modeCount=20, mixCount=11;
constexpr float tau = 6.28318530718f;
struct Wave {
  float radius, velocity, level;
};
// Live direction, 10 bytes per playing segment. No event queue or timecode.
enum Look30 : uint8_t { Hush30, Solo30, Pulse30, Drive30, Build30, Open30 };
struct Direction30 {
  uint16_t spaceMs;
  uint16_t risingMs:10, sceneLock:3, leftWing:1, ember:1, latched:1;
  uint16_t openMs:10, focus:6;
  uint8_t drums, edges, movement;
  bool rhythm:1, hard:1, singing:1, used:1, softScene:1, pending:1, rested:1, fullFan:1;
};
static_assert(sizeof(Direction30)==10,"C.K lighting budget");
// Q0.16 for bounded visual envelopes. Keep the low-band measurements,
// timing, positions and phase accumulators in their original precision.
struct Level62 {
  uint16_t q;
  operator float() const {return float(q)*(1.f/65535.f);}
  Level62& operator=(float x) {
    q=x<=0.f?0u:(x>=1.f?65535u:uint16_t(x*65535.f+.5f));
    return *this;
  }
};
// Five short observations of the upper spectrum. All state is per segment.
struct Wash62 {
  uint16_t sum;
  uint8_t span, peak, present, mixed;
  uint8_t history[4], progress:3, texture:5, lock;
};
struct Expression {
  // Five peak references in Q2.14. Even the quiet input boost is <= 2.45.
  uint16_t peak[5];
  Direction30 stage;
  Level62 low, body, note, voice, air, warm, swell, bloom;
  float drift, push, dimensional;
};
struct Riser {
  uint8_t now, bed, span, base, proof, mark, high, mean;
};
// 6.3. All pitch evidence belongs to this segment. Indices 1..12 mean
// major from C to B, 13..24 minor, zero means insufficient evidence.
struct Harmony63 {
  uint8_t nearPC[12], longPC[12];
  uint16_t clock, missing, dwell, holding, elapsed;
  uint16_t keyWait, chordWait, keyAge, chordAge;
  uint8_t trying, note, count, pending, choice, proposal, triad, added;
  int8_t delta;
  float lift, glow, strength;
  uint8_t tones[6];
  uint8_t events[10], eventHead;
};
static_assert(sizeof(Harmony63)<=84,"C.K harmony memory");

struct Env {
  Expression music;
  uint32_t lastAudio, last, lastHit;
  // Realizator renders its own accents and cannot join the automatic mix.
  // Reserve its four colour-cache bytes for the continuous light balance.
  union { uint32_t kickRGB; float rigMix; };
  uint8_t chordAge, snapAge, sparkAge, sparkColumn;
  Riser riser;
  uint16_t intervals[6];
  float period, lowBed, confidence;
  // The preceding FFT already contains the previous weighted bass.
  // Volume-only input has no bins and keeps its independent sample.
  uint16_t memoryMs;
  Level62 previousVolume;
  float floorLevel, valley, bass, mid, treble, presence, energy;
  float hit, chord, spark, snap, flash, fade, phase, speed, travel, tint, hue;
  Level62 weight, returnGlow;
  float lead, sheen, visible, voxPhase;
  uint32_t anchorMs;
  // Transient deltas come from the preceding per-band snapshot.
  float noise, glowLevel;
  // Independent quiet meter.
  uint8_t micQ3, spread;
  uint8_t toneMask, volumeHold;
  uint16_t fullAge;
  uint8_t softProof, phrase;
  Level62 impactMean, clapEdge;
  float zoomPeak, zoom;
  bool awake:1, waitingDrop:1, peak:1, armed:1, seen:1, backwards:1, hasCanvas:1, innerOpen:1;

  uint8_t innerLight, strokePeak, strokeFloor;
  Wave pulse[2];
  Level62 support, depth, emphasis, foundation;
  uint8_t bandPeak[16];
  Wash62 wash;
  bool hasMusic:1, mixReady:1, turnReady:1, quick:1, tandem:1, warmFront:1, repeatHit:1, cutReady:1;
  // The original rhythm and wash state stays self-contained.
  uint8_t active:5, samples:3;
  uint8_t origin:5, inputKind:2, softOpen:1;
  uint8_t binHistory[16];
  uint8_t strobePower; // non-zero only during a white riser highlight
  uint16_t strobeHold:3, preview:2, tentative:1, bridge:4, tipPeak:6; // 0 idle, 1 locked, 2..5 seconds latched. Attack bands 0..63.
  uint16_t strokeAge:10, tipMin:6;   // 0..1000 ms, 0..63 in the same bands
  float bottom; // short trough of the lowest two FFT bands
  Harmony63 harmony;
};
static_assert(sizeof(Env)<=404,"C.K 6.3 per-segment RAM");
static inline __attribute__((always_inline)) float sat(float x) { return x < 0.f ? 0.f : (x>1.f ? 1.f : x); }
static inline __attribute__((always_inline)) float smooth(float x) { x=sat(x); return x*x*(3.f-2.f*x); }
static inline float wrap(float x,float period) {
  return x>=period ? x-period : (x<0.f ? x+period : x);
}
static inline __attribute__((always_inline)) float ridge(float x, float width) {
  float a=x/width;
  float v=sat(1.f-a*a);
  return v*v;
}
static inline float track(float current,float target,float dt,float attack,float release) {
  float rate=target>current?attack:release;
  return current + (target-current)*sat(dt*rate);
}
struct Bands {
  float low, body, air, sub, crack;
  uint8_t kind;
  bool peak;
  float bodyLow, vocal, top, punch;
  uint8_t bins[16];
  float hz; // Optional WLED FFT_MajorPeak in Hz, zero when unavailable.
  float volume; // Independent smoothed level in WLED units, 0..255.
};
// Do not assume auxiliary FFT arrays exist. Only read the standard
// peak slot if a module supplies it. Unknown layouts keep the GEQ path.
template<class U> static inline auto slots63(const U* m,int) -> decltype(unsigned(m->u_size)) {
  return unsigned(m->u_size);
}
template<class U> static inline unsigned slots63(const U*,long) {return 4u;}
static Bands listen() {
  um_data_t *ar=nullptr;
  Bands b{};
  if(!UsermodManager::getUMData(&ar,USERMOD_ID_AUDIOREACTIVE) || !ar || !ar->u_data) return b;
  const unsigned slots=slots63(ar,0);
  if(slots==0u)return b;
  if(ar->u_data[0]) {
    const float v=*reinterpret_cast<const float*>(ar->u_data[0]);
    if(v>0.f && v<=255.f) b.volume=v;
    else if(v>255.f && v<1.e6f) b.volume=255.f;
  }
  if(slots>2u && ar->u_data[2]) {
    const uint8_t *f=reinterpret_cast<const uint8_t*>(ar->u_data[2]);
    // Snapshot the current spectrum once for both the envelopes and attacks.
    for(int n=0;n<16;n++) b.bins[n]=f[n];
    f=b.bins;
    // These are spectral cues. Instruments sharing a band can both move it.
    b.sub=f[0]/255.f;                                     // 0: deep bass, sustained
    b.low=(.53f*f[1]+.47f*f[2])/255.f;                    // 1-2: kick attack
    b.bodyLow=(f[3]+f[4])/510.f;                          // 3-4: line thickness
    b.body=(f[5]+f[6]+f[7])/765.f;                        // 5-7: melody, colour
    b.vocal=(f[8]+f[9])/510.f;                            // 8-9: travelling highlight
    b.crack=(.28f*f[10]+.38f*f[11]+.34f*f[12])/255.f;     // 10-12: clap attack
    b.air=(.35f*f[13]+.65f*f[14])/255.f;                  // 13-14: short glint
    b.top=f[15]/255.f;                                    // 15: sustained soft halo
    // Attack detail for a compressed bass line. No beat without low content.
    b.punch=f[2]/255.f;
    b.kind=2;
  } else if(ar->u_data[0]) {
    b.low=b.volume/255.f;
    b.sub=b.low;
    b.kind=1;
  }
  if(slots>4u && b.kind==2 && ar->u_data[4]) {
    const float h=*reinterpret_cast<const float*>(ar->u_data[4]);
    if(h>=144.f && h<=1780.f)b.hz=h;
  }
  if(slots>3u && ar->u_data[3]) b.peak=*reinterpret_cast<const uint8_t*>(ar->u_data[3])!=0;
  return b;
}
// Keep the 16 raw GEQ histories separate. Positive changes in one bin must
// not be cancelled by a decaying neighbour in the same broad band.
struct Details {
  float kick, lowNote, melody, brilliance, voice, clap, hat, hiss;
};
// 6.2 | Independent peak references for the 16 microphone bands.
// One step per 64 ms, independent of frame rate. A weak band can get
// at most 65% extra weight. A quiet/missing band is never invented.
static inline void tune62(Env& s,const Bands& b,unsigned gap,bool stable,bool live) {
  if(!s.awake || !stable || b.kind!=2) {memset(s.bandPeak,0,sizeof(s.bandPeak));return;}
  unsigned count=((s.last&63u)<gap)?1u:0u;
  if(gap>=64u)count=(gap+((s.last-gap)&63u))>>6;
  for(unsigned n=0;n<16;n++) {
    unsigned v=s.bandPeak[n];
    const unsigned down=count*(1u+(v>>6));
    v=v>down?v-down:0u;
    if(live && v<b.bins[n])v=b.bins[n];
    s.bandPeak[n]=uint8_t(v);
  }
}
static inline float trim62(const Env& s,unsigned n) {
  const float ref=float(s.bandPeak[n]);
  return 1.f+.65f*sat((166.f-ref)*.0085f)*sat((ref-10.f)*.05f);
}
static Details analyseBins(Env& s,const Bands& b,bool fresh) {
  Details m{};
  float up[16];
  for(int n=0;n<16;n++) {
    const int v=b.bins[n];
    const int delta=v-int(s.binHistory[n]);
    s.binHistory[n]=uint8_t(v);
    up[n]=(fresh && b.kind==2 && delta>5) ? (delta-5)/250.f : 0.f;
    // Keep absolute attack, volume, silence and raw meter thresholds.
    if(n>=5 && up[n]>0.f) up[n]=sat(up[n]*trim62(s,n));
  }
  // 0 is the sustained low end. A concurrent rise at 1 and 2 favours a
  // drum, while a narrow peak at 3 or 4 often belongs to a pitched note.
  m.kick=fminf(up[1],up[2])+.23f*fminf(up[0],up[2]);
  m.lowNote=fmaxf(up[3],up[4]);
  const float onset=fmaxf(up[5],fmaxf(up[6],up[7]));
  m.melody=onset;
  m.brilliance=(.46f*up[6]+up[7])/(.026f+up[5]+up[6]+up[7]);
  m.voice=fmaxf(up[8],up[9]);
  // The second highest onset among 10..12 discounts narrow tonal spikes.
  m.clap=fmaxf(fminf(up[10],up[11]),fminf(up[12],fmaxf(up[10],up[11])));
  m.hat=fmaxf(up[13],up[14]);
  m.hiss=sat(up[15]+.54f*up[14]-.50f*up[13]);
  return m;
}
// Millisecond periods avoid integer BPM rounding and keep animation smooth.
// This is just the scale for motion before the first measurement.
static constexpr float neutralMs=468.75f;
static inline float tempoBPM(const Env& s) {
  return s.samples ? 60000.f/s.period : 0.f;
}
static inline void forgetTempo(Env& s) {
  s.period=neutralMs; s.confidence=0.f; s.memoryMs=0; s.tentative=false; s.bridge=0;
  s.samples=0; s.seen=false;
}
// A single long gap can be a missed kick. For a fresh measurement prefer
// a normal dance tempo until three similar slow intervals confirm half time.
static inline float beatSpan(float interval,float ref) {
  if(interval>1.61f*ref && interval<2.39f*ref) return interval*.5f;
  return interval;
}
// Only measured onsets enter the history. No scheduled beat.
static void clockHit(Env& s,uint32_t now) {
  const uint32_t elapsed=now-s.lastHit;
  if(!s.seen || elapsed<270u || elapsed>2200u ||
     (elapsed>1100u && (!s.samples || float(elapsed)>2.35f*s.period))) {
    // A musical breakdown clears the clock, but the last speed can
    // seed a new measurement until the segment actually falls silent.
    s.samples=0; s.confidence=0.f; s.tentative=s.memoryMs!=0;
  } else {
    uint16_t* v=s.intervals;
    if(s.samples<6) ++s.samples;
    for(int j=s.samples-1;j>0;--j) v[j]=v[j-1];
    v[0]=uint16_t(elapsed);
    float target=0.f, factor=0.f;
    // 6.2 | A short breakdown with sound is different from real silence.
    // Keep the period from a stable passage, never its phase. An isolated
    // displaced or missing hit must not turn a 1.5-beat gap into a new BPM.
    // Still keep the actual spacing, so three coherent intervals can
    // confirm a change of tempo (even a genuine switch to half time).
    const bool lost=s.samples<=2 || s.tentative;
    const bool displaced=s.period<640.f && fabsf(beatSpan(v[0],s.period)-s.period)>.203f*s.period;
    if(s.memoryMs && (lost || displaced || (s.bridge && s.period<635.f))) {
      const float ref=s.period;
      const float deviation=fabsf(beatSpan(v[0],ref)-ref);
      bool consistent=false;
      float mean=ref;
      if(s.samples>=3) {
        mean=(v[0]+v[1]+v[2])*(1.f/3.f);
        const float span=fmaxf(fabsf(v[0]-mean),fmaxf(fabsf(v[1]-mean),fabsf(v[2]-mean)));
        consistent=span<.105f*mean && mean>=270.f && mean<=1100.f;
      }
      // Do not accept the common 3:2 ambiguity through a breakdown
      // unless a fourth similar interval independently confirms it.
      const bool harmonic=mean>1.38f*ref && mean<1.62f*ref;
      const bool extra=s.samples>=4 && fabsf(v[3]-mean)<.105f*mean;
      if(consistent && (!harmonic || extra) && fabsf(mean-ref)>.105f*ref) {
        s.period=mean; s.samples=3; s.confidence=.89f;
        s.memoryMs=8000u; s.tentative=false;
      } else if(deviation>.155f*ref) {
        s.tentative=true;
        s.confidence*=.75f;
      } else {
        const bool pair=s.samples>=2 && fabsf(beatSpan(v[1],ref)-ref)<.155f*ref;
        float estimate=beatSpan(v[0],ref);
        if(pair)estimate=.5f*(estimate+beatSpan(v[1],ref));
        const bool bridging=s.bridge && s.period<635.f;
        s.period+=(bridging?(consistent?.18f:(pair?.065f:.026f)):
                   (consistent && pair)?.44f:(pair?.23f:.10f))*(estimate-ref);
        if(pair) {
          s.confidence=consistent?.94f:.78f;
          s.tentative=false;
          if(consistent || (s.samples>=3 && fabsf(beatSpan(v[2],ref)-ref)<.15f*ref)) {
            s.memoryMs=8000u;
            s.samples=3;  // prune irregular intervals before ordinary tracking
          }
        } else {
          s.tentative=true; s.confidence=.53f;
        }
      }
      s.lastHit=now; s.seen=true;
      return;
    }
    if(s.samples<3) {
      // Only a prior for interpreting the first one or two observations.
      const float ref=fmaxf(525.f,s.period);
      target=beatSpan(v[0],ref);
      if(s.samples==2) target=.5f*(target+beatSpan(v[1],ref));
      factor=s.samples==1 ? .375f : .65f;
      s.confidence=s.samples==1 ? .70f : .85f;
    } else {
      const float recent=(v[0]+v[1]+v[2])*(1.f/3.f);
      const float spread=fmaxf(fabsf(v[0]-recent),fmaxf(fabsf(v[1]-recent),fabsf(v[2]-recent)));
      // Confirm a new tempo with three similar intervals, even when it
      // really has doubled or halved. Ignore an isolated missing kick.
      const bool changed=spread<.10f*recent && recent<=1100.f && fabsf(recent-s.period)>.14f*s.period;
      if(changed) {
        s.samples=3; target=recent; factor=.86f; s.confidence=.90f;
      } else {
        const float ref=s.period;
        float sum=0.f,total=0.f,quality=0.f;
        for(int j=0;j<s.samples;++j) {
          const float ms=beatSpan(v[j],ref);
          const float mismatch=fabsf(ms-ref)/ref;
          const float w=1.f-.96f*smooth((mismatch-.27f)*5.f);
          sum+=w*ms; total+=w;
          quality+=1.f-smooth((mismatch-.10f)*4.0f);
        }
        target=sum/total;
        factor=.35f;
        s.confidence=quality/s.samples;
      }
    }
    target=fminf(1100.f,fmaxf(270.f,target));
    s.period+=factor*(target-s.period);
    if(s.samples>=3 && s.confidence>=.72f &&
        fabsf(beatSpan(v[0],s.period)-s.period)<.122f*s.period &&
        fabsf(beatSpan(v[1],s.period)-s.period)<.125f*s.period &&
        fabsf(beatSpan(v[2],s.period)-s.period)<.140f*s.period) {
      s.memoryMs=8000u; s.tentative=false;
    }
  }
  s.lastHit=now; s.seen=true;
}
// Start with 155 ms. Let the glow clear sooner when the music speeds up.
static inline float flashMs(const Env& s) {
  return s.samples<2 ? 155.f : fminf(180.f,fmaxf(110.f,s.period*.28f));
}
static void reset(Env& s,uint8_t id,uint32_t now) {
  s=Env{};
  s.lastAudio=now-1700u; s.fullAge=1700u;
  forgetTempo(s);
  s.last=now-24u; s.lastHit=now-1800u;
  s.sparkAge=s.chordAge=s.snapAge=255u;
  s.strokeAge=1000u;
  s.armed=true; s.active=s.origin=id; s.fade=1.f;
  if(id==modeStage) s.rigMix=0.f;
  else s.kickRGB=0u;
}
// Fixed values reproduce the original 30 x 30 defaults even when an old
// preset supplies hidden slider values. Only the five strobe-capable modes read c3.
static inline float motionScale(uint8_t id) { return id==mode4D ? 87.f : 98.f; }
static inline float colourControl(uint8_t id) {
  return id==mode4D ? 24.f*(255.f/31.f) : 200.f;
}
// Kick timing and the size of the gesture are independent. Compare the leading
// edge with recent kicks, not the sustained bass or a fixed beat counter.
// A simultaneous sharp clap can reinforce an existing hit, never start a second
// pulse. Allow the two FFT bands to arrive one analysis frame apart.
static void sizeAccent(Env& s,const Bands& b,uint32_t now,bool kicked,bool snapRise,
                       float rise,float punchRise,float clapRise) {
  constexpr uint32_t togetherMs=54u;
  const bool paired=s.snapAge<=togetherMs;
  if(snapRise || (paired && kicked && clapRise>.10f)) {
    // Listen for a sharp mid-high edge. A cymbal on its own should only glint.
    // A clap can start quietly and grow during the next FFT frame.
    const float contrast=b.crack-.14f*b.air;
    const float strength=smooth((contrast-.115f)*1.93f)*smooth((clapRise-.06f)*6.8f);
    s.clapEdge=snapRise ? strength : fmaxf(s.clapEdge,strength);
  }
  const float before=kicked ? 0.f : s.zoomPeak;
  if(kicked) {
    const float edge=fmaxf(rise,punchRise);
    const float impact=.46f*b.low+.32f*sat(1.72f*rise)+.22f*sat(1.8f*edge);
    const bool known=s.impactMean>0.f;
    const bool afterBreak=s.waitingDrop || (known && float(now-s.lastHit)>2.55f*s.period);
    const float ref=known ? s.impactMean : impact;
    const float extra=smooth((impact-1.055f*ref)/(.045f+.21f*ref));
    const float clear=smooth((impact-.14f)*2.5f)*smooth((edge-.04f)*5.5f);
    // Regular kick = small push. Stronger-than-usual kick = wider gesture.
    s.zoomPeak=clear*(.065f+.16f*impact+.55f*extra);
    if(paired)
      s.zoomPeak=fmaxf(s.zoomPeak,clear*(.16f+.76f*s.clapEdge));
    if(afterBreak) s.zoomPeak=clear;
    else if(!known) s.zoomPeak=fmaxf(s.zoomPeak,.53f*clear);
    s.impactMean=afterBreak ? impact : ref+.19f*(impact-ref);
  } else if(snapRise && s.seen && now-s.lastHit<=togetherMs) {
    // Do not restart the envelope if the clap arrives a frame later.
    s.zoomPeak=fmaxf(s.zoomPeak,(.16f+.76f*s.clapEdge)*sat(s.zoomPeak*6.4f));
  }
  if(s.zoomPeak>before) {
    // A spread attack is still one colour change. Add only the difference.
    const float prior=smooth((before-.43f)*2.1f);
    s.tint+=1.38f*(smooth((s.zoomPeak-.43f)*2.1f)-prior);
    if(!kicked) s.pulse[0].level+=.23f*(s.zoomPeak-before);
  }
  const uint32_t age=kicked ? 0u : now-s.lastHit;
  const float length=fminf(360.f,fmaxf(130.f,s.period*(.37f+.26f*s.zoomPeak)));
  s.zoom=(kicked || s.seen) ? s.zoomPeak*(1.f-smooth(float(age)/length)) : 0.f;
  if(float(age)>=length) s.zoomPeak=0.f;
}
// Observe the contrast *between* strokes. A light cue cannot feed the
// detector, advance its clock or fire a white pulse. Durations only qualify
// an observed change or release an existing cue.
static inline Look30 look30(const Direction30& a) {
  if(a.openMs) return Open30;
  if(a.risingMs) return Build30;
  if(a.hard) return Drive30;
  if(a.rhythm) return Pulse30;
  return a.singing ? Solo30 : Hush30;
}
static inline float opening30(const Direction30& a) {
  return smooth(a.openMs*(1.f/570.f));
}
static inline float pace30(const Direction30& a) {
  return a.movement*(1.f/255.f);
}
static inline float climb30(const Env& s) {
  const Direction30& a=s.music.stage;
  if(!a.risingMs) return 0.f;
  return smooth(a.risingMs*(1.f/600.f))*(.36f+.64f*smooth((s.riser.now-48.f)*.0063f));
}
static void direct30(Env& s,const Bands& b,float dt,unsigned elapsed,bool stable,
                     bool sounding,bool kicked,bool extra,bool snare,bool shower,bool fromCut,
                     float lowRise,float tipRise) {
  Direction30& a=s.music.stage;
  if(!stable || !s.awake || b.kind!=2) { a=Direction30{}; return; }
  if(!elapsed) return;
  const bool hat=s.sparkAge==0 && s.spark>.20f;
  const bool stroke=kicked || extra;
  const bool hadRhythm=a.rhythm, hadDrive=a.hard;
  const unsigned wait=a.spaceMs;
  a.openMs=elapsed>=a.openMs?0:uint16_t(a.openMs-elapsed);
  a.risingMs=elapsed>=a.risingMs?0:uint16_t(a.risingMs-elapsed);
  if(!s.riser.now && !s.wash.lock) a.used=false;
  // Only consecutive measured rises refresh the build. A constant hiss or
  // a held cymbal loses its influence, including while the level stays high.
  if(shower && !a.used) a.risingMs=820;
  if(!s.riser.now && !s.wash.lock && a.risingMs>570) a.risingMs=570;
  const float scale=fminf(1.40f,fmaxf(.66f,475.f/s.period));
  const float beat=a.drums*(1.f-.71f*dt*scale)+(kicked?84.f:extra?17.f:0.f);
  const float upper=a.edges*(1.f-.72f*dt)+(snare?21.f:hat?16.f:0.f);
  a.drums=uint8_t(fminf(255.f,beat+.37f));
  // Do not let a quantised high-end envelope hang on at high frame rates.
  const unsigned edgeCount=unsigned(fminf(255.f,upper+.32f));
  a.edges=uint8_t(!snare && !hat && a.edges && edgeCount==a.edges ? a.edges-1u : edgeCount);
  if(stroke) a.spaceMs=0;
  else a.spaceMs=uint16_t(wait+elapsed>8000u?8000u:wait+elapsed);
  // One skipped beat should not turn a groove into a new breakdown.
  const unsigned pause=unsigned(fmaxf(1180.f,fminf(2300.f,2.52f*s.period)));
  if(a.spaceMs>=pause) {
    a.rhythm=false; a.drums=0;
    if(sounding && a.spaceMs>=pause+440u) a.rested=true;
  } else if(kicked && a.drums>=121u) a.rhythm=true;
  const float voice=track(a.focus*(1.f/63.f),s.phrase*(1.f/255.f),dt,5.1f,2.4f);
  a.focus=uint16_t(63.f*voice+.5f);
  if(a.focus>=32) a.singing=true;
  if(a.focus<=17) a.singing=false;
  if(kicked && a.sceneLock) --a.sceneLock;
  // Require density *and* distinct high percussion. Tempo by itself does
  // not decide the look. A vocal foreground biases towards softer light.
  const int push=int(a.edges)+(s.period<486.f && s.confidence>.56f?21:0)
                 -(a.singing?23:0);
  a.hard=a.rhythm && a.drums>=(hadDrive?63u:150u) && push>=(hadDrive?45:97);
  if(!a.rhythm) a.pending=false;
  if((a.hard && !hadDrive) || (a.rhythm && !hadRhythm)) a.pending=true;
  // A true low-end entrance is needed to open the rig. The first pair
  // after boot and a lone high transient cannot arm it on their own.
  if(kicked) {
    const bool slam=b.low>.155f && (fmaxf(lowRise,tipRise)>.11f || s.zoomPeak>.55f);
    const bool tail=a.risingMs && !shower && (!s.riser.now || a.risingMs<355u);
    const bool entrance=fromCut || (a.rested && !a.risingMs);
    if(!a.openMs && slam && (entrance || (tail && !a.used))) {
      a.openMs=680; a.fullFan=b.sub+.43f*b.low>b.crack+.58f*b.air;
      a.risingMs=0; a.used=true;
    }
    a.rested=false;
    a.softScene=false;
  }
  if(sounding) s.cutReady=a.rhythm || a.risingMs || (a.rested && s.music.swell>.15f);
  // Slew the physical movement independently of instantaneous brightness.
  // Leave faint music visible even if a singer pauses between syllables.
  static constexpr float speedByLook[]={.16f,.32f,.61f,.93f,.65f,.70f};
  const float target=speedByLook[look30(a)];
  a.movement=uint8_t(255.f*track(pace30(a),target,dt,4.2f,2.7f)+.5f);
}
static inline bool cueNow30(const Env& s) {
  return s.music.stage.openMs==680 && s.lastHit==s.last;
}
// Reserve some intensity for the entrance. The quiet path is unchanged,
// so a very low vocal or a fade into silence never has a second noise gate.
static inline float house30(const Env& s) {
  const Direction30& a=s.music.stage;
  if(s.inputKind!=2) return 1.f;
  const float up=opening30(a), energy=smooth((s.energy-.12f)*2.1f);
  const float pulse=fmaxf(s.hit,s.repeatHit ? 1.f-smooth(s.strokeAge*(1.f/150.f)) : 0.f);
  const float level=.68f+.17f*pace30(a)+.11f*s.music.voice+.18f*pulse+
                    .36f*up-.27f*climb30(s);
  return 1.f-energy*(1.f-sat(level));
}
// Long notes fill the arch. Accumulated percussion opens the laser banks.
// No genre lookup or sequencer. An audible entrance has its own fast path,
// independent of the slower crossfade between instruments.
static void steerRig30(Env& s,float dt,bool directed,bool kicked,bool snare,bool extra) {
  Direction30& a=s.music.stage;
  if(!directed || !s.awake) {
    s.rigMix=0.f; a.leftWing=0; a.ember=0; a.latched=0; return;
  }
  if(dt<=0.f) return;
  const Expression& e=s.music;
  const float attack=smooth((float(a.edges)-25.f)*.0176f);
  const float pulse=smooth((float(a.drums)-76.f)*.0071f);
  const float voice=.50f*e.voice+.50f*(a.focus*(1.f/63.f));
  const float held=smooth((voice+.24f*e.note-.34f)*1.36f);
  // A repeated kick can support either look. A hi-hat on its own cannot
  // open the banks. Nor can a lone snare steal the stage during a rise.
  float aim=a.rhythm ? sat(.09f+.82f*attack+.22f*s.confidence+.14f*pulse
                           -.70f*held-.105f*e.note) : 0.f;
  if(a.hard) aim=fmaxf(aim,.965f);
  if(a.risingMs || a.openMs) aim=s.rigMix;
  s.rigMix=track(s.rigMix,aim,dt,a.hard?2.86f:1.55f,a.rhythm?1.13f:3.60f);
  // Hold a single colour through the passage. The low end relative to
  // the top, at the entry, selects a hot bank or a cool green one.
  if(s.rigMix<.14f && !a.risingMs) a.latched=0;
  if(!a.latched && (a.hard || (kicked && s.rigMix>.12f) || s.rigMix>=.155f) &&
      !a.risingMs && !a.openMs) {
    a.ember=e.low>.32f+.87f*e.air+.18f*e.voice;
    a.latched=1;
  }
  if(snare && !kicked && !extra && !a.risingMs && !a.openMs && a.rhythm)
    a.leftWing=!a.leftWing;
}
static inline float bank30(const Env& s) {
  return smooth((s.rigMix-.155f)*1.44f);
}
// Choose the best matching scene at a musical entrance. No playlist,
// counter or random choice. Keep the current scene until real contrast returns.
static uint8_t selectScene(const Env& s,const Bands& b,const Details& rise) {
  // A wash sustained during the preceding passage should not overpower
  // a new entrance. Weight both level and the positive spectral changes.
  float score[mixCount]={
    .51f*b.top+.14f*b.air+.20f*s.sheen+.18f*rise.hiss,
    .48f*b.air+.17f*s.spark+.12f*s.treble+.25f*rise.hat,
    .64f*b.body+.29f*s.chord+.40f*rise.melody,
    .53f*b.bodyLow+.24f*s.weight+.37f*rise.lowNote,
    .66f*b.sub+.17f*b.low+.16f*s.bass+.39f*rise.kick,
    .51f*b.crack+.34f*s.snap+.13f*b.punch+.46f*rise.clap,
    .71f*b.vocal+.36f*s.lead+.36f*rise.voice,
    // A broad chord with both body and upper harmonics favours the sky.
    1.18f*fminf(b.body,b.vocal)+.59f*fminf(b.body,fmaxf(b.air,b.top)),
    // Syncopated low mids and a bright attack favour the spiral.
    1.26f*fminf(b.bodyLow,b.air)+.44f*fminf(rise.lowNote,rise.hat)+.14f*b.crack,
    // A broad bright snare entering with the kick opens the storm.
    1.38f*fminf(b.crack,b.top)+.44f*fminf(rise.clap,rise.hiss)+.13f*b.low,
    // A bright melody over high percussion picks the mirror ball.
    1.33f*fminf(b.vocal,b.air)*(1.f-.8f*b.body)+.32f*fminf(rise.voice,rise.hat)
  };
  // Entry decisions use accumulated rhythm and articulation too. Preserve
  // a scene which already matches, instead of rotating to the runner-up.
  const Direction30& a=s.music.stage;
  if(a.openMs || a.rhythm) {
    if(a.openMs) {
      score[4]+=.38f+.23f*b.sub; score[modeStorm]+=.23f+.29f*b.crack;
      score[modeHypno]+=.21f*b.air;
    } else if(a.hard) {
      score[modeDisco]+=.31f*b.vocal; score[modeStorm]+=.31f*b.crack;
      score[modeHypno]+=.22f+.21f*b.air; score[mode4D]+=.28f*rise.clap;
    } else {
      score[4]+=.19f*b.sub; score[1]+=.14f*b.air;
      score[modeWeave]+=.30f*s.music.voice; score[2]+=.28f*s.music.note;
    }
  }
  uint8_t best=s.active;
  float high=fmaxf(.10f,score[best]+.076f);
  for(uint8_t i=0;i<mixCount;++i) {
    if(score[i]>high) { high=score[i]; best=i; }
  }
  return best;
}
static void blendInto30(Env& s,uint8_t next) {
  if(s.active==next || next>=mixCount) return;
  s.origin=s.active; s.active=next; s.fade=0.f;
  s.music.stage.sceneLock=7;
}
// Sound-driven attack, sustain and release for all fourteen modes. A steady bass
// bed can hold a shape open. A confirmed quiet section can now dissolve
// to one soft scene. An entrance on a kick can switch back to a hard one.
static void musicalMotion(Env& s,const Bands& b,const Details& rise,uint8_t id,float dt,
                          bool kicked,bool snapRise,bool returning) {
  const bool onset=kicked || (snapRise && s.seen && s.last-s.lastHit<=54u);
  const float bassHold=smooth((s.bass-.12f)*1.60f);
  constexpr float release=90.f/255.f;
  const float strength=onset ? s.zoomPeak : 0.f;
  const float lift=smooth((strength-.54f)*4.7f);
  const float fall=7.6f*(1.f-bassHold)/(.69f+.88f*release);
  s.support=fmaxf(lift,s.support/(1.f+dt*fall));
  const float depthTarget=smooth((s.support-.085f)*1.89f);
  s.depth=track(s.depth,depthTarget,dt,8.5f,7.6f-3.85f*release);
  if(s.depth<.002f && depthTarget==0.f) s.depth=0.f;
  // Hysteresis follows sustained contrast, so a sequence of equally loud
  // kicks never forces a reversal, even with no sustained bass between hits.
  const float bed=fmaxf(s.bass,.74f*s.hit);
  s.foundation=track(s.foundation,bed,dt,10.f,2.5f);
  s.emphasis=fmaxf(lift,s.emphasis/(1.f+dt*(.87f+2.55f*(1.f-s.energy))));
  // Re-arm only after the sound recedes. Long strings of equal accents
  // are a single passage, even if the low end falls briefly between kicks.
  if(s.hasMusic && !onset && s.emphasis<.15f &&
     (s.foundation<.14f || s.support<.12f)) s.mixReady=s.turnReady=true;
  const float mixGate=id==mode4D ? .68f : .56f+.38f*(8.f/31.f);
  if(onset && s.hasMusic) {
    if((s.turnReady || returning) && strength>=.64f) {
      if((id<mixCount || id==modeEclipse || id==modeStage) && SEGMENT.check2) s.backwards=!s.backwards;
      s.turnReady=false;
    }
  }
  Direction30& a=s.music.stage;
  if(id<mixCount && SEGMENT.check1 && s.awake && s.inputKind==2 && (s.fade>=1.f || cueNow30(s))) {
    // A long breakdown is a positive musical cue even without a kick.
    // Hold one soft scene until percussion returns. No switching in silence.
    if(a.rested && !a.softScene && !a.risingMs && !a.openMs && !onset &&
       s.lastAudio==s.last && s.energy>.18f && s.music.swell>.15f) {
      if(a.singing && s.music.voice>.30f) blendInto30(s,modeAurora);
      else if(s.music.note>.35f) blendInto30(s,2);
      else if(s.music.body>.30f) blendInto30(s,3);
      else blendInto30(s,modeWeave);
      a.softScene=true;
    }
    // A drop can interrupt the tail of a soft scene. Sparser grooves
    // have to establish themselves first. Double kicks never switch looks.
    const bool established=a.pending && a.rhythm && a.drums>=137 && !s.repeatHit;
    const bool change=(s.mixReady || returning) && strength>=mixGate && !a.risingMs;
    if(onset && (cueNow30(s) ||
         (!a.sceneLock && !a.risingMs && !a.openMs && (established || (s.hasMusic && change))))) {
      blendInto30(s,selectScene(s,b,rise));
      a.pending=false; s.mixReady=false;
    }
  }
  if(kicked) s.hasMusic=true;
}
// These envelopes follow beat detection. Relative energy lets
// quiet instruments articulate shapes. Only past levels inform the pad test.
static void expression(Env& s,const Bands& b,const Details& rise,float dt,
                       bool stable,bool kicked,float quietGain) {
  Expression& e=s.music;
  if(!s.awake || !stable) {
    s.innerLight=0; s.innerOpen=false;
    // Re-learn the balance of a new source. Keep the sky still in the dark.
    float oldPosition=e.drift;
    e=Expression{};
    e.drift=oldPosition;
    if(!s.awake) return;
  }
  const float centre=fmaxf(b.body,.52f*b.bodyLow);
  const float high=fmaxf(b.air,fmaxf(.65f*b.crack,.80f*b.top));
  const float input[5]={fmaxf(b.sub,.63f*b.low),b.bodyLow,centre,b.vocal,high};
  float q[5];
  for(int n=0;n<5;++n) {
    const float noise=.017f+.4f*s.noise;
    const float x=fmaxf(0.f,input[n]*quietGain-noise);
    // Four-second peak memory with a floor. A hiss cannot normalise to white.
    const float ref=fmaxf(x,e.peak[n]*(1.f/16384.f)*(1.f-.24f*dt));
    e.peak[n]=uint16_t(ref*16384.f+.5f);
    const float norm=x/fmaxf(n>=3?.22f:.265f,ref);
    q[n]=sat(.74f*norm+.45f*x);
  }
  e.low=track(e.low,q[0],dt,8.5f,3.8f);
  e.body=track(e.body,q[1],dt,6.6f,3.2f);
  e.note=track(e.note,q[2],dt,6.2f,2.7f);
  // Formants below the old 8..9 pair now also carry the phrase.
  const float voice=fmaxf(q[3]*.83f,s.phrase*(1.f/255.f));
  e.voice=track(e.voice,voice,dt,8.f,4.6f);
  e.air=track(e.air,q[4],dt,13.f,6.2f);
  // Bands 5..7 overlap many instruments. Track their balance, not a label.
  const float colour=(.43f*b.bins[6]+b.bins[7]+.65f*(b.bins[8]+b.bins[9]))/
                     (24.f+b.bins[5]+b.bins[6]+b.bins[7]+b.bins[8]+b.bins[9]);
  const float warmth=sat(.065f+colour*.93f+.47f*e.note+.30f*e.voice+.17f*e.air-.24f*e.low);
  e.warm=track(e.warm,warmth,dt,1.8f,1.15f);
  const float strength=.29f*e.low+.13f*e.body+.39f*e.note+.19f*e.voice+.15f*e.air+
                       .16f*fmaxf(centre,fmaxf(b.low,b.sub));
  e.swell=track(e.swell,sat(strength),dt,3.f,1.8f);
  const float edge=fmaxf(rise.melody,.75f*fmaxf(rise.voice,rise.lowNote));
  const float movement=sat(.58f*e.swell+.21f*e.voice+.28f*s.chord+.24f*e.air+1.4f*edge);
  const float sign=s.backwards ? -1.f : 1.f;
  e.drift=wrap(e.drift+dt*movement*.74f*sign*(b.kind==2 ? .55f+.76f*pace30(e.stage) : 1.f),tau);
  // Blur attacks only for the sky. A regular beat leaves no sharp flash.
  e.bloom=track(e.bloom,s.flash,dt,4.0f,2.7f);
  // Drive the extruded shape from real attacks. Retain the 3D silhouette
  // between beats, then let it close in a break without inventing beats.
  const float period=fminf(880.f,fmaxf(365.f,s.period));
  const float age=s.seen ? float(s.last-s.lastHit)/period : 4.f;
  if(kicked) e.push=.87f+.09f*q[0]+.04f*s.zoomPeak;
  const float hold=1.17f+.35f*e.low+.24f*e.swell;
  const float keep=1.f-smooth((age-hold)*.99f);
  const float rest=sat(1.f-float(s.last-s.lastAudio)*.00115f);
  const float target=e.push*keep*rest;
  e.dimensional=track(e.dimensional,target,dt,10.4f,5.7f);
  if(e.dimensional<.001f && !target) e.dimensional=0.f;

  // Only the cube uses this envelope. Require bass above the current
  // melodic bed. Separate thresholds keep short gaps between kicks smooth.
  const float bed=.43f*s.foundation+.36f*s.bass+.29f*e.low-.12f*e.voice-.05f*e.note;
  if(!s.awake || bed<.305f || rest<.18f) s.innerOpen=false;
  else if(bed>.487f && e.low>.47f) s.innerOpen=true;
  const float innerGoal=s.innerOpen ? .53f+.47f*smooth((bed-.36f)*3.95f) : 0.f;
  const float innerNext=track(s.innerLight*(1.f/255.f),innerGoal,dt,6.2f,4.4f);
  s.innerLight=innerNext<.035f?0:(innerNext>.965f?255:uint8_t(innerNext*255.f+.5f));

}
// Separate opening and closing thresholds keep the LEDs dark between songs.
// Bright attacks recede first. A dim tail bridges short breaks in the spectrum.
static constexpr uint32_t holdMs=120u, fadeMs=1030u;
static inline bool hasStrobe(uint8_t fx) {
  return fx==4 || fx==modeHypno || fx==modeStorm || fx==modeDisco || fx==modeStage;
}
// 5.9. Only the light gets the short, sensitive path. The full-band gate,
// raw onset history and kick detector keep their original thresholds.
// This meter examines the input before weak bands are removed.
static float hushLevel(Env& s,const Bands& b,float dt,uint32_t gap,bool stable,bool full) {
  const float level=b.volume;
  const float prior=s.micQ3*(1.f/8.f);
  s.micQ3=uint8_t(fminf(255.f,level*8.f+.5f));
  if(!stable || !b.kind) {
    s.softProof=s.spread=s.toneMask=s.volumeHold=0; s.softOpen=false;
    return 0.f;
  }
  if(full) {
    s.softProof=180; s.softOpen=true; s.spread=s.toneMask=s.volumeHold=0;
    return 0.f;
  }
  const unsigned ms=gap<55u?gap:55u;
  unsigned top=0,sum=0,notes=0,treble=0;
  if(b.kind==2) for(unsigned n=0;n<16;n++) {
    const unsigned v=b.bins[n]; sum+=v;
    if(v>top) top=v;
    if(n>=12u) treble+=v;
    if(n && n<=12 && v>notes) notes=v;
  }
  // Measure spectral concentration over approximately 180 ms. Random
  // microphone bins occasionally form a very narrow peak for a frame.
  // A consistent cluster carries real information even at 2 or 3/255.
  float spread=s.spread?s.spread*(1.f/12.f):7.60f;
  if(top) spread=track(spread,float(sum)/top,dt,6.0f,5.7f);
  else spread=track(spread,7.60f,dt,3.f,3.f);
  s.spread=uint8_t(12.f*spread+.5f);
  const bool tonal=top>=2u && sum!=b.bins[0] && sum*3u<=top*20u;
  const bool shaped=spread<=(s.softOpen?6.58f:6.23f);
  // Very faint chords can fill the lower part of the spectrum almost
  // uniformly. Look for an empty treble region and a repeated lower note.
  const bool chord=notes>=2u && notes==top && !treble && sum<=top*10u;
  uint8_t mask=0;
  if(tonal || chord) for(unsigned j=1;j<=12;j++)
    if(b.bins[j]>=2u && b.bins[j]*3u>=top*2u) mask|=uint8_t(1u<<(j/2));
  const bool repeated=(mask&s.toneMask)!=0;
  const uint8_t priorMask=s.toneMask;
  s.toneMask=mask;
  const bool distinctPeak=tonal && top>=5u && (sum<=top*3u || (shaped && sum*3u<=top*16u));
  const bool broad=top>=14u && sum!=b.bins[0] && sum<=top*8u;
  const bool thread=(tonal && notes>=2u && shaped && (repeated || sum<=top*4u)) ||
                    (chord && repeated && (s.softOpen || spread<7.15f));
  // Volume can outlive FFT data. A changing level is useful on its own,
  // but a DC offset or the fast tail of a loud sound is not a note.
  const bool empty=sum==0;
  // With no bands, reuse the 7 mask bits for short-term amplitude
  // roughness. Full-scale jumps at the noise floor are not a phrase.
  const float delta=level-prior;
  const float maximum=fmaxf(prior,level);
  const bool step=fabsf(delta)>.50f && fabsf(delta)>.28f*maximum;
  const float old=(priorMask&128u)?float(priorMask&127u):0.f;
  const float jitter=track(old,step?125.f:0.f,dt,6.7f,4.9f);
  if(empty) s.toneMask=uint8_t(128u|unsigned(jitter+.5f));
  const bool measured=prior>=.6f && level>=1.12f && level<32.f &&
                      delta>fmaxf(.095f,.017f*prior);
  // A slow downward slope can follow a fader. Do not keep refreshing
  // the lamp from the fast natural decay of the smoothed volume meter.
  const bool tail=s.awake && level>=1.1f && delta<-.09f &&
                  -delta<.98f*dt*maximum && level<22.f;
  const bool pulse=prior<.4f && level>=2.7f && (priorMask&128u);
  const bool calm=jitter<(s.softOpen?53.f:(level>8.f?57.f:35.f));
  if(empty && calm && (measured || pulse || tail)) s.volumeHold=230;
  else if(!empty || level<.4f || !calm) s.volumeHold=0;
  else s.volumeHold=uint8_t(gap>=s.volumeHold?0u:s.volumeHold-gap);
  const bool levelOnly=empty && ((s.volumeHold && level>=(s.softOpen?.65f:1.10f)) ||
                                (level>=10.f && level<32.f && prior>=4.f && jitter<64.f && delta>.08f));
  const bool pair=shaped && tonal && notes>=2u && level>=1.f && sum<=top*6u;
  const bool evidence=distinctPeak || broad || thread || levelOnly || pair;
  // Charge quicker than discharge. A few absent FFT frames should never
  // close a quiet passage, or themselves count as new sound.
  const unsigned down=(empty || !shaped) ? ms : (ms+1u)/2u;
  if(evidence) s.softProof=uint8_t(s.softProof+ms>240u?240u:s.softProof+ms);
  else s.softProof=uint8_t(s.softProof>down?s.softProof-down:0u);
  // Two successive clear notes with volume can open the very first
  // phrase. For level-only input wait for an envelope, not one tick.
  const unsigned needed=empty ? (level>=10.f?96u:164u) :
                 (repeated && top>=14u && level>=1.f ? 62u : 100u);
  if(s.softProof>=needed) s.softOpen=true;
  if(!s.softProof) s.softOpen=false;
  if(!s.softOpen || !evidence) return 0.f;
  return fmaxf(float(top),levelOnly?fminf(16.f,level*1.50f):0.f);
}
// Let the main light follow a cut early. Leave a separate soft tail for
// decaying notes. Both curves reach black at the original 1.15 s timeout.
static inline float release59(float gain,uint32_t quietMs) {
  if(quietMs<=holdMs) return 1.f;
  if(quietMs>=holdMs+fadeMs) return 0.f;
  const float elapsed=float(quietMs-holdMs);
  const float first=.11f+.55f*smooth((gain-.80f)*5.f);
  const float time=elapsed*(1.f/float(fadeMs));
  const float tail=time*(.45f+.55f*time);
  return (1.f-first*smooth(elapsed*(1.f/414.f)))*(1.f-smooth(tail));
}

// 5.4. Use short saturated ages for the two debounce windows. No clock
// alias at 65536 ms, and the segment stays within its old RAM allowance.
static inline uint8_t cueAge(uint8_t age,uint32_t gap) {
  return gap>=255u-age ? 255u : uint8_t(age+gap);
}

// Tonal mids in several adjacent bands suggest a sung phrase. A synth or
// piano can also match. Follow the syllables and preserve the original
// high-mid attack (lead) for fine colour changes. No trigger from volume.
static void voiceCue(Env& s,const Bands& b,float dt,bool stable,bool full,bool soft) {
  if(!s.awake || !stable || b.kind!=2) {s.phrase=0; return;}
  float target=0.f;
  if(full || soft) {
    const float low=fmaxf(b.body,.52f*b.bodyLow);
    const float vowel=fmaxf(b.vocal,.56f*b.bins[7]*(1.f/255.f));
    const float formant=fmaxf(b.bins[6],b.bins[7])*(1.f/255.f);
    const float pair=fminf(low+.32f*formant,vowel+.23f*formant);
    const float mid=.36f*low+.42f*vowel+.62f*pair;
    const float mask=.26f*b.sub+.14f*b.crack+.23f*b.air+.16f*b.top;
    const float x=mid-mask;
    target=soft ? .42f*smooth((x-.006f)*18.f) :
                  smooth((x-.034f)*2.12f);
  }
  float q=track(s.phrase*(1.f/255.f),target,dt,10.2f,5.75f);
  s.phrase=(q<.023f && target==0.f) ? 0u : uint8_t(255.f*q+.5f);
}

// A sweep must lift the FLOOR across a broad treble band. A single hat,
// a few loud clicks, an isolated whistle or one jump to a constant hiss
// must not arm the opt-in strobe or the lighting director.
// Compare successive ~130 ms windows. Repeated spikes with deep valleys
// indicate fast percussion even when the treble is continually present.
static bool risingNoise(Riser& r,const Bands& b,uint32_t gap,bool live) {
  if(!live || b.kind!=2 || gap>100u) {r=Riser{};return false;}
  if(!gap) return false;
  unsigned top=0,second=0,third=0,sum=0;
  for(unsigned n=11;n<=15;n++) {
    const unsigned v=b.bins[n]; sum+=v;
    if(v>top) {third=second;second=top;top=v;}
    else if(v>second) {third=second;second=v;}
    else if(v>third) third=v;
  }
  // At least three participating bands, including the high end. Quantiles
  // discount a single prominent spectral line in the middle of the sweep.
  const unsigned air=b.bins[13]+b.bins[14]+b.bins[15];
  if(third<15u || air<65u || third*7u<top) {r=Riser{};return false;}
  const unsigned breadth=(sum+5u*third+5u)/10u;
  if(!r.span) r.bed=r.high=r.mean=uint8_t(breadth);
  else {
    if(breadth<r.bed) r.bed=uint8_t(breadth);
    if(breadth>r.high) r.high=uint8_t(breadth);
    const unsigned span=r.span+gap;
    r.mean=uint8_t((unsigned(r.mean)*r.span+breadth*gap+span/2u)/span);
  }
  r.span=uint8_t(r.span+gap);
  if(r.span<130u) return false;
  r.span=0;
  const uint8_t v=uint8_t((3u*r.mean+r.bed+2u)/4u), prior=r.now;
  r.now=v;
  if(!prior || v+10u<prior || v>prior+61u ||
     (r.high-r.bed)>30+.21f*r.mean) {
    r.proof=0; r.base=v; if(v>r.mark)r.mark=v;
    return false;
  }
  if(v<=prior+1u) {
    if(v+4u<prior && r.proof) --r.proof;
    if(!r.proof) r.base=v;
    return false;
  }
  if(r.proof<5u) ++r.proof;
  // A new cue needs a further measured increase in the sustained floor.
  if(r.proof<3u || v<53u || v<r.base+26u || v<r.mark+16u) return false;
  r.mark=v;
  return true;
}

// 6.2 | Some microphone profiles report a visible top octave but almost
// nothing in the neighbouring bins. Look for an increasing, sustained
// treble floor. Require independent energy below the uppermost octave.
// With only one high bin, require a broad midrange and a longer rise.
// A single whistle, isolated hats and steady noise cannot qualify alone.
static bool sparse62(Env& s,const Bands& b,unsigned gap,bool live) {
  Wash62& w=s.wash;
  if(!live || gap>100u || b.kind!=2) { w=Wash62{}; return false; }
  if(!gap) return false;
  unsigned top=0,second=0,mid=0,layers=0;
  for(unsigned j=8;j<=15;j++) {
    const unsigned raw=b.bins[j];
    if(j<11) {
      if(raw>=14u)++layers;
      if(raw>mid)mid=raw;
    } else {
      // Measure slope before gain. Recovery of a peak tracker after a loud
      // passage must never create a rise in a physically constant sound.
      const unsigned v=raw;
      if(v>top) {second=top;top=v;} else if(v>second)second=v;
    }
  }
  const unsigned gain=unsigned(4.f*fmaxf(trim62(s,13),fmaxf(trim62(s,14),trim62(s,15)))+.5f);
  const unsigned air=b.bins[13]+b.bins[14]+b.bins[15];
  const bool upper=air>=14u && top>=17u;
  const bool broad=second>=8u && (mid>=12u || b.bins[11]+b.bins[12]>=9u);
  const bool thin=(b.bins[15]>=16u && layers>=2u && mid>=29u);
  const unsigned x=upper ? (top*3u+second+2u)/4u : 0u;
  // 2 ms units guarantee that even the final window is shorter than 256
  // units. The sum fits in 16 bits at full level. One observation lasts
  // about 360 ms, long enough to average the uneven microphone FFT frames.
  const unsigned part=gap>60u?30u:(gap+((s.last-gap)&1u))>>1;
  const unsigned span=w.span+part;
  if(upper && (broad || thin))w.present+=part;
  if(upper && broad)w.mixed+=part;
  if(x>w.peak)w.peak=uint8_t(x);
  w.sum=uint16_t(w.sum+part*x);
  if(span<180u) {w.span=uint8_t(span);return false;}
  const unsigned mean=(w.sum+span/2u)/span;
  const bool strong=w.mixed*2u>=span;
  // A slow lone synth tone has no short variations within a window.
  // Leave rising noise room to fluctuate without accepting isolated hats.
  const unsigned history=(w.texture<<1) | unsigned(w.peak*10u>mean*12u+15u);
  w.texture=history&31u;
  const bool valid=w.present*2u>=span && mean>=12u &&
                   w.peak*10u<=mean*21u+56u;
  const int value=valid?int(mean):0;
  w.span=w.peak=w.present=w.mixed=0; w.sum=0;
  const int a=w.history[0],b1=w.history[1],c=w.history[2],d=w.history[3],e=value;
  w.history[0]=uint8_t(b1); w.history[1]=uint8_t(c);
  w.history[2]=uint8_t(d); w.history[3]=uint8_t(e);
  if(!e) {
    w.progress=0;
    if(!d)w=Wash62{};
    return false;
  }
  if(w.lock) {
    if(e*5<3*w.lock && d*5<3*w.lock)w=Wash62{};
    return false;
  }
  // Estimate the trend with all five readings. Require a rise in both
  // halves and reject steps, level fluctuations, and percussion gaps.
  const int steps=(a && b1>=a+3)+(b1 && c>=b1+3)+(c && d>=c+3)+(d && e>=d+3);
  w.progress=uint8_t(steps);
  if(!a || !b1 || !c || !d || e*int(gain)<(strong?175:212)) return false;
  const int spread=e-a, slope=2*spread+d-b1;
  // Repeated sharp hi-hats over a dominant bass line can mimic a
  // sweep. Require a stronger rise or a smoother treble envelope.
  if(w.texture==31u && s.lowBed>.70f && 3*spread<2*a)return false;
  if(w.texture==31u && s.lowBed>.50f && (c+10<b1 || d+10<c))return false;
  const int tolerance=4+a/9;
  const bool sustained=c>=a+4 && e>=c+4 && d>=a+7 && e>=b1+6;
  const bool grain=w.texture && (w.texture&(w.texture-1u));
  if(!strong && !grain && (5*spread<4*a+5 || spread<36 || e<92))return false;
  // A brief dip between two increasing pairs is common with a narrow
  // microphone response. Accept only with clear separation of the pairs.
  const bool uneven=!strong && grain && steps>=2 && slope>55+a/3 && spread>23+a/8 &&
       b1>=a-12 && c>=a-12 && d>=a+10 && e>=d-5 && e>=c+6 &&
       d+e>a+b1+38+a/4 && b1<a+spread*3/4+5 && d>e-spread*3/4-5 &&
       (d-c)*4<3*spread+9;
  if(!uneven && (steps<3 || spread<11+a/9 || slope<33+a/3 || !sustained ||
     b1+tolerance<a || c+tolerance<b1 || d+tolerance<c || e+tolerance<d ||
     4*(b1-a)>3*spread+9 || 4*(c-b1)>3*spread+9 ||
     4*(d-c)>3*spread+9 || 4*(e-d)>3*spread+9))return false;
  w.lock=uint8_t(e); w.progress=0;
  return true;
}

// A broadband trigger that only climbed relative to one recent dip must
// also clear the mean of the earlier windows. A fast sweep from quiet
// may have started before these readings are available.
static bool noiseConfirmed62(const Env& s) {
  const Wash62& w=s.wash;
  const uint8_t* v=w.history;
  if(!v[0] || !v[1])return (!v[2] || !v[3] || v[3]>=v[2]+7u+(v[3]>230u?0u:v[2]/15u));
  if(!v[2] || !v[3])return false;
  const unsigned initial=v[0]+v[1], newest=v[2]+v[3];
  return newest>=initial+18u+initial/11u || (w.span>=70u &&
         2u*w.sum>=(initial+29u+initial/6u)*w.span);
}
// 6.1 | One finite train per rising wash. Extra state lives in the
// segment's step / aux words, unused elsewhere by these five effects.
// When idle, keep four 150 ms readings and a running sum / age / crest.
// When active, step is the start time. Use unsigned differences across
// millis rollover. A locked train cannot be prolonged by a second crest.
static void clearStrobe61(Env& s) {
  s.strobeHold=0; s.preview=0; s.strobePower=0;
  SEGENV.step=0; SEGENV.aux0=SEGENV.aux1=0;
}
static bool wash61(const Bands& b,unsigned gap) {
  // The strict detector can lose its history to a single quiet frame.
  // This second path tolerates uneven treble and rejects isolated hats,
  // flat hiss and a sudden level step by looking for several rising windows.
  unsigned top=0,second=0,third=0;
  for(unsigned k=11;k<=15;k++) {
    unsigned v=b.bins[k];
    if(v>top) {third=second;second=top;top=v;}
    else if(v>second) {third=second;second=v;}
    else if(v>third) third=v;
  }
  const unsigned air=b.bins[13]+b.bins[14]+b.bins[15];
  const unsigned x=(third>=8u && air>=32u && 8u*third>=top)?
                     (3u*third+second+2u)/4u:0u;
  const unsigned span=(SEGENV.aux1&255u)+gap;
  const unsigned oldPeak=SEGENV.aux1>>8;
  const unsigned peak=oldPeak>x?oldPeak:x;
  const unsigned sum=SEGENV.aux0+x*gap;
  if(span<150u) {
    SEGENV.aux0=uint16_t(sum);
    SEGENV.aux1=uint16_t((peak<<8)|span);
    return false;
  }
  SEGENV.aux0=SEGENV.aux1=0;
  const unsigned mean=(sum+span/2u)/span;
  const unsigned last=(peak*5u<=mean*7u+25u && mean>8u)?(4u*mean-peak+1u)/3u:0u;
  const uint32_t seq=SEGENV.step;
  SEGENV.step=(seq<<8)|last;
  const unsigned a=seq>>24,b1=(seq>>16)&255u,c=(seq>>8)&255u,d=seq&255u;
  if(a<10u || b1<10u || c<10u || d<10u || last<41u || last<a+21u+a/4u)return false;
  const unsigned steps=(b1>=a+3u)+(c>=b1+3u)+(d>=c+3u)+(last>=d+3u);
  return steps>=3u && b1+7u>=a && c+7u>=b1 && d+7u>=c && last+7u>=d &&
         c>=a+7u && last>=c+7u && b1<=a+54u && c<=b1+54u && d<=c+54u && last<=d+54u;
}
static inline unsigned duration61(unsigned slider) {
  // Preserve the old off range. Values 19..21 / 22..24 / 25..27 / 28..31.
  return slider<19u?0u:slider<22u?2u:slider<25u?3u:slider<28u?4u:5u;
}
static void train61(Env& s,const Bands& b,uint8_t id,unsigned gap,
                    bool first,bool live,bool shower) {
  const bool monitor=id==modeMeter;
  if(!monitor && !hasStrobe(id))return;
  const unsigned seconds=monitor?2u:duration61(SEGMENT.custom3);
  if(first) clearStrobe61(s);
  s.strobePower=0;
  unsigned state=monitor?s.preview:s.strobeHold;
  if((!monitor && !SEGMENT.check3) || !seconds || b.kind!=2 || gap>300u || !s.awake ||
     (!live && (!state || s.fullAge>=180u))) {
    clearStrobe61(s);return;
  }
  if(!state && gap>100u) {clearStrobe61(s);return;}
  if(!gap && !state)return;
  const uint32_t now=s.last;
  if(state==1u) {
    if(shower)SEGENV.step=now;
    else if(now-SEGENV.step>=1500u && (!s.riser.now || s.riser.now<85u))clearStrobe61(s);
    return;
  }
  if(!state) {
    if(!shower && (!wash61(b,gap) || !noiseConfirmed62(s)))return;
    if(monitor)s.preview=2u;
    else s.strobeHold=seconds;
    state=seconds;
    SEGENV.step=now;SEGENV.aux0=SEGENV.aux1=0;
  }
  const unsigned duration=1000u*state;
  const uint32_t age=now-SEGENV.step;
  if(age>=duration) {
    if(monitor)s.preview=1u;
    else s.strobeHold=1u;
    SEGENV.step=now;return;
  }
  if(monitor)return;
  // 6, 8, 11 or 13 distinct pulses. First starts at the trigger, last
  // ends at the selected boundary. No catch-up flashes after missed frames.
  static constexpr uint8_t spaces[4]={5,7,10,12};
  const unsigned n=spaces[s.strobeHold-2u];
  const unsigned width=110u, span=duration-width;
  // A dropout cannot split a pulse into two. After a lost frame wait
  // for the next dark gap before lighting the battens again.
  if((age*n)%span>=width*n)SEGENV.aux0=0;
  else if(!live)SEGENV.aux0=1;
  else if(!SEGENV.aux0)s.strobePower=uint8_t(176.f*sat(s.visible)+.5f);
}

static inline float level60(const Bands& b) {
  float levelNow=fmaxf(fmaxf(b.low,.88f*b.sub),fmaxf(.85f*b.bodyLow,.85f*b.body));
  levelNow=fmaxf(levelNow,fmaxf(fmaxf(.85f*b.vocal,.76f*b.crack),fmaxf(.67f*b.air,.57f*b.top)));
  return levelNow;
}
// A pitch-class profile from stable peaks rather than the 16 wide GEQ
// bands. The short window estimates arpeggiated triads. The longer one
// also needs independent scale degrees and a clear winner among 24 keys.
// There is only one dominant frequency at a time. Never interpret a bass
// pulse, a static tone or a featureless spectrum as a change of key.
static uint8_t fit63(const uint8_t* v,bool wide) {
  unsigned sum=0,top=0,distinct=0;
  for(unsigned j=0;j<12;j++){sum+=v[j]; if(v[j]>top)top=v[j];}
  if(top<(wide?21u:9u) || sum<(wide?104u:32u))return 0;
  for(unsigned j=0;j<12;j++) if(v[j]>=6 && unsigned(v[j])*6u>=top)++distinct;
  if(distinct<(wide?4u:3u) || distinct>(wide?8u:6u))return 0;
  static const int8_t profile[2][12]={
    {11,-5,2,-6,7,3,-5,8,-5,2,-4,2},
    {11,-5,2,7,-6,3,-5,8,2,-4,2,-2}
  };
  int best=-30000,second=-30000;
  uint8_t win=0;
  for(unsigned i=0;i<24;i++) {
    const unsigned root=i%12, minor=i/12;
    const int r=v[root], t=v[(root+4-minor)%12], f=v[(root+7)%12];
    const int support=r+t+f;
    int score=0;
    if(wide) {
      for(unsigned j=0;j<12;j++)score+=profile[minor][j]*v[(j+root)%12];
    } else score=support*10;
    if(score>best) {
      second=best;best=score;
      const int least=r<t?(r<f?r:f):(t<f?t:f);
      const bool match=least>=5 && unsigned(least*6)>=top &&
          (wide ? (unsigned(r*2)>=top && unsigned(support*100)>=sum*46u)
                : (unsigned(support*100)>=sum*73u));
      win=match?uint8_t(i+1u):0u;
    } else if(score>second)second=score;
  }
  if(best*10 < int(sum)*(wide?39:73))return 0;
  if((best-second)*100<int(sum)*(wide?36:78))return 0;
  return win;
}
static inline uint16_t time63(unsigned a,unsigned b) {
  return uint16_t(a+b<30000u?a+b:30000u);
}
static inline void confirm63(uint8_t hint,unsigned dt,bool wide,
       uint8_t& proposed,uint8_t& locked,uint16_t& pending,uint16_t& age) {
  age=time63(age,dt);
  if(!hint || hint!=proposed)pending=0;
  proposed=hint;
  if(hint) {
    pending=time63(pending,dt);
    if(locked==hint || pending>=(wide?(locked?1180u:760u):205u)) {
      locked=hint; age=0;
    }
  }
  if(age>(wide?3850u:950u))locked=0;
}
static inline unsigned peakNote63(const Bands& b) {
  // Avoid log(0), bad sync packets, kick fundamentals, and high noise.
  if(!(b.hz>=144.f && b.hz<=1780.f))return 0;
  unsigned top=0,sum=0;
  for(unsigned j=2;j<=11;j++){
    const unsigned v=b.bins[j];
    sum+=v;
    if(v>top)top=v;
  }
  if(top<5u || top*9u<=sum || 9u*top<b.bins[13]+b.bins[14]+b.bins[15])return 0;
  if(8u*top<b.bins[0]+b.bins[1])return 0;
  const float pos=69.f+17.31234049f*logf(b.hz*(1.f/440.f));
  const int nearest=int(pos+.5f);
  if(fabsf(pos-nearest)>.466f)return 0;
  return unsigned(nearest);
}
// A pair of independently moving inks. Change the accent first as notes
// outline a chord, then the whole wash when the longer context agrees.
static void tint63(Harmony63& h,float dt) {
  const unsigned form=h.choice?h.choice:h.triad;
  const unsigned tint=h.triad?h.triad:form;
  const float aim=h.choice?1.f:(h.triad?.46f:0.f);
  const bool cold=form>12u;
  // Neighbouring semitones take noticeably
  // different colours even when the new key retains the same mode.
  static const uint8_t colors[2][6][6]={
    {{255,135,10,  18,251,197},{255, 75,18,  70,228,255},
     {  9,201,163,255,190, 24},{247,177,12,  14,196,240},
     { 14,222,215,255,115, 18},{255, 99,47, 105,255,165}},
    {{ 79, 10,221,243, 14, 87},{ 12, 34,199,184, 27,255},
     {133,  7,203,255, 39, 49},{ 30, 11,162,243, 16,142},
     {179, 11,155, 44, 71,255},{ 46, 10,220,218, 26,235}}
  };
  if(form) {
    const unsigned root=(form-1u)%12u, alt=(tint-1u)%12u;
    const unsigned a=(root*5u+root/6u)%6u, b=(alt*5u+alt/6u)%6u;
    for(unsigned j=0;j<6;j++) {
      int goal=colors[cold][a][j];
      if(j>=3 && h.triad)goal=(goal+3*int(colors[tint>12u][b][j]))>>2;
      if(root>=6 && j<3)goal=(3*goal+colors[cold][(a+1)%6][j])>>2;
      if(h.strength<.004f)h.tones[j]=uint8_t(goal);
      else {
        const int change=goal-h.tones[j];
        const float k=sat(dt*(j<3?1.42f:3.45f));
        int step=int(float(change)*k);
        if(!step && change && dt>0.f)step=change>0?1:-1;
        h.tones[j]=uint8_t(h.tones[j]+step);
      }
    }
  }
  h.strength=track(h.strength,aim,dt,2.1f,1.9f);
  if(!form && h.strength<.004f)h.strength=0.f;
}
// Track independent arrivals. A sustained synth or an arbitrary spray
// of pitches must not be enough to repaint a whole room. Allow a
// raised seventh in minor when the tonic and minor third recur.
static bool returns63(const Harmony63& h,uint8_t key) {
  const unsigned form=key-1u, root=form%12u, small=form/12u;
  unsigned seen=0, repeated=0,n=0,consonant=0,tonic=0,home=0,other=0;
  const unsigned allowed=small?0xdadu:0xab5u;
  for(unsigned i=0;i<10;i++)if(h.events[i]){
    const unsigned j=(h.events[i]+11u-root)%12u;
    const unsigned bit=1u<<j;
    repeated|=bit&seen;seen|=bit;
    ++n;
    if(bit&allowed)++consonant;
    if(j==0 || j==4u-small || j==7u)++tonic;
    if(!j)++home;
    if(j==3u+small)++other;
  }
  const unsigned triad=1u|(1u<<(4u-small))|(1u<<7u);
  return n>=8 && home>=2 && (seen&triad)==triad && consonant>=n &&
         tonic*5u>=3u*n && other<2u && (repeated&(triad-1u));
}
static void hear63(Harmony63& h,const Bands& b,unsigned gap,bool stable,bool awake,bool live) {
  if(!stable || !awake || b.kind!=2 || gap>160u) { h=Harmony63{};return; }
  if(!gap)return;
  const float dt=.001f*gap;
  const unsigned got=live ? peakNote63(b):0;
  if(got!=h.trying || !got) { h.trying=uint8_t(got);h.dwell=0;h.count=0; }
  else h.dwell=time63(h.dwell,gap);
  if(got && h.count<255)++h.count;
  const bool clear=got && h.dwell>=56u && h.count>=3u;
  bool entry=false;
  if(clear) {
    if(got!=h.note || h.missing>=320u){
      entry=true;
      const int dx=h.note && h.missing<850u ? int(got)-h.note : 0;
      // Suppress a sudden octave swap between a fundamental and its overtone.
      h.delta=int8_t(dx>=12 || dx<=-12?0:(dx>7?7:(dx< -7?-7:dx)));
      h.note=uint8_t(got);
      if(h.events[(h.eventHead+9u)%10u]!=(got%12u)+1u){
        h.events[h.eventHead]=uint8_t(got%12u+1u);
        h.eventHead=uint8_t((h.eventHead+1u)%10u);
      }
      h.holding=0;
    }
    h.holding=time63(h.holding,gap);
    h.missing=0;
    if(h.holding>=3100u && h.elapsed) {
      memset(h.events,0,sizeof(h.events));
      h.elapsed=0;h.eventHead=0;
    }
    if(h.holding<=920u) {
      const unsigned slice=(h.added+gap)/23u;
      h.added=uint8_t((h.added+gap)%23u);
      const unsigned inc=slice+(entry?9u:0u);
      const unsigned i=got%12u;
      const unsigned a=h.nearPC[i]+inc, d=h.longPC[i]+inc;
      h.nearPC[i]=uint8_t(a<76u?a:76u);
      h.longPC[i]=uint8_t(d<153u?d:153u);
    }
    if(h.holding<=920u)h.elapsed=time63(h.elapsed,gap);
  } else {
    h.missing=time63(h.missing,gap);
    if(h.missing>=320u)h.holding=0;
    if(h.missing>850u) {h.delta=0;h.note=0;}
    if(h.missing>=2300u && h.elapsed) {
      memset(h.events,0,sizeof(h.events));
      h.elapsed=0;h.eventHead=0;
    }
  }
  if(h.missing>=6400u) {
    h=Harmony63{};
    return;
  }
  h.clock+=uint16_t(gap);
  if(h.clock>=104u) {
    if(!clear && h.missing>=1050u){memset(h.nearPC,0,sizeof(h.nearPC));}
    if(h.missing>=3400u){memset(h.longPC,0,sizeof(h.longPC));}
    const unsigned step=h.clock;h.clock=0;
    const bool audible=h.missing<240u && h.holding<=1800u;
    const uint8_t key=audible && h.elapsed>=2030u?fit63(h.longPC,true):0u;
    const uint8_t chord=audible?fit63(h.nearPC,false):0u;
    confirm63(key && (key==h.choice || returns63(h,key)) ? key:0,step,true,h.pending,h.choice,h.keyWait,h.keyAge);
    confirm63(chord,step,false,h.proposal,h.triad,h.chordWait,h.chordAge);
    for(unsigned j=0;j<12;j++){
      unsigned q=h.nearPC[j];
      h.nearPC[j]-=uint8_t((q*step+899u)/1210u);
      q=h.longPC[j];
      h.longPC[j]-=uint8_t((q*step+3189u)/3680u);
    }
  }
  const float sweep=h.missing<=155u ? float(h.delta)*.14285714f*(1.f-smooth((h.holding-180.f)*.0019f)) : 0.f;
  const float soft=h.missing<125u?smooth((h.holding-235.f)*.00145f):0.f;
  h.lift=track(h.lift,sweep,dt,8.2f,8.2f);
  h.glow=track(h.glow,soft,dt,3.8f,3.1f);
  if(fabsf(h.lift)<.003f && sweep==0.f)h.lift=0.f;
  if(h.glow<.003f && soft==0.f)h.glow=0.f;
  tint63(h,dt);
}

static void advance(Env& s,const Bands& input,uint8_t id,uint32_t now,bool first) {
  Bands b=input;
  const uint32_t gap=now-s.last;
  float dt=fminf(.10f,float(gap)*.001f);
  s.last=now;
  const bool autoMix=id<mixCount && SEGMENT.check1;
  const bool autoReverse=(id<mixCount || id==modeEclipse || id==modeStage) && SEGMENT.check2;
  const bool accent=(id<mixCount || id==modeEclipse || id==modeStage) && SEGMENT.check3;
  const float colourGain=colourControl(id)/185.f;
  const float sens=SEGMENT.intensity/255.f;
  const float gate=.122f-.100f*sens;
  float levelNow=level60(b);
  // Preserve the original gate and its history for the attack detector.
  // Keeping an image lit must not lower the kick threshold on the next beat.
  const bool stable=first || (b.kind==s.inputKind && gap<=300u);
  if(levelNow<.070f) s.noise=track(s.noise,levelNow,dt,1.3f,.65f);
  const float openAt=fmaxf(.075f,.036f+s.noise*1.50f);
  const float closeAt=fmaxf(.049f,.019f+s.noise*1.10f);
  const unsigned timeout=holdMs+fadeMs;
  const bool full=b.kind && levelNow>=(s.fullAge<timeout?closeAt:openAt);
  s.fullAge=full ? 0u : (gap>=timeout || s.fullAge+gap>=timeout ? timeout : uint16_t(s.fullAge+gap));
  const float faint=hushLevel(s,b,dt,gap,stable,full);
  const bool soft=!full && faint>0.f;
  const float focus=sat((faint-3.f)*(1.f/24.f));
  // Capture the real gap before lastAudio is refreshed. Preserve one
  // eligibility bit across a short blackout, never the light itself.
  const unsigned gapInMusic=now-s.lastAudio;
  if(!stable || b.kind!=2 || gapInMusic>3500u) s.cutReady=false;
  const bool fromCut=s.cutReady && gapInMusic>=1080u && full;
  if(full || soft) {
    // Scale sparse images separately from the whole-panel fills. Let
    // low notes glow without turning the next drum into a double flash.
    const float scale=s.active==4 ? 1.25f :
        (s.active==modeDisco || s.active==modeStorm ? .57f :
        (s.active==modeEclipse || s.active==modeLife ? .72f :
        (s.active==modeAurora ? .86f : 1.f)));
    const float base=.39f*scale;
    const float trim=s.active==4 || s.active==modeStage ? 1.49f :
        (s.active==modeRoom ? 1.17f :
        (s.active<=modeWeave || s.active==modeHypno ? 1.24f:1.f));
    const float lowLight=scale*trim*(.45f+.071f*sat((faint-1.f)*.095f));
    const float target=soft ? lowLight : fmaxf(scale*trim*.50f,
                         base+(1.f-base)*smooth((levelNow-.014f)*7.6f));
    if(!s.awake || !stable) s.glowLevel=0.f;
    else if(now-s.lastAudio>holdMs) s.glowLevel=s.visible;
    if(full && target>=.999f) s.glowLevel=fminf(1.f,s.glowLevel+dt*20.f);
    else s.glowLevel=track(s.glowLevel,target,dt,soft?8.f:12.f,6.1f);
    s.awake=true;
    s.lastAudio=now;
  }
  if(!full) {
    const uint8_t kind=b.kind;
    b=Bands{}; b.kind=kind; levelNow=0.f;
  }
  const uint32_t quietMs=now-s.lastAudio;
  if(s.awake && quietMs>=holdMs+fadeMs) {
    s.awake=false; s.waitingDrop=true;
    forgetTempo(s);
    s.support=s.depth=s.foundation=s.emphasis=0.f;
    s.turnReady=s.mixReady=s.hasMusic;
    s.pulse[0]=s.pulse[1]=Wave{};
    s.hit=s.snap=s.spark=s.flash=s.tint=s.returnGlow=0.f;
    s.speed=0.f; s.lowBed=0.f;
    s.impactMean=s.zoomPeak=s.zoom=s.clapEdge=0.f;
  }
  const float ceiling=s.awake ? release59(s.glowLevel,quietMs) : 0.f;
  if(!s.awake) s.glowLevel=0.f;
  s.visible=s.glowLevel*ceiling;
  s.returnGlow=track(s.returnGlow,0.f,dt,4.4f,4.4f);
  const bool live=full && stable;
  if(gap>=s.memoryMs) {
    if(s.tentative && s.memoryMs) {s.samples=0; s.confidence=0.f;}
    s.memoryMs=0; s.tentative=false; s.bridge=0;
  }
  else s.memoryMs=uint16_t(s.memoryMs-gap);
  tune62(s,b,gap,stable,live);
  s.chordAge=cueAge(s.chordAge,gap);
  s.sparkAge=cueAge(s.sparkAge,gap);
  s.snapAge=cueAge(s.snapAge,gap);
  const bool wide=risingNoise(s.riser,b,gap,live);
  const bool rise62=sparse62(s,b,gap,live);
  const bool shower=rise62 || (wide && noiseConfirmed62(s));
  voiceCue(s,input,dt,stable,full,soft);
  const auto* oldBin=s.binHistory;
  const float priorPunch=stable ? oldBin[2]/255.f : b.punch;
  const float priorClap=stable ? (.28f*oldBin[10]+.38f*oldBin[11]+.34f*oldBin[12])/255.f : b.crack;
  const float priorAir=stable ? (.35f*oldBin[13]+.65f*oldBin[14])/255.f : b.air;
  const float previousAir=oldBin[15]/255.f;
  const float prevSub=s.binHistory[0]/255.f;
  const float beforeLow=!stable?b.low:b.kind==2 ?
      (.53f*oldBin[1]+.47f*oldBin[2])/255.f : float(s.previousVolume);
  const float prevLowMid=s.binHistory[3]/255.f;
  const Details detail=analyseBins(s,b,live);

  if(!stable || !b.kind) {
    // Switching sources or resuming after a long pause must not create a hit.
    forgetTempo(s);
    s.support=s.depth=s.foundation=s.emphasis=0.f;
    s.impactMean=s.zoomPeak=s.zoom=s.clapEdge=0.f;
    s.hasMusic=s.mixReady=s.turnReady=false;
    s.valley=s.floorLevel=b.low;
    s.armed=false; s.peak=b.peak; s.mid=b.body; s.treble=b.air; s.presence=b.crack;
  }
  s.inputKind=b.kind;
  float level=gate+s.floorLevel*(1.55f-.52f*sens);
  if(b.low<level*.85f) s.armed=true;
  const float rise=b.low-beforeLow;
  // Detect upward motion out of the recent trough even when the audio
  // processor has compressed a kick into a nearly continuous bass line.
  const float swing=b.low-s.valley;
  s.valley=track(s.valley,b.low,dt,4.2f,60.f);
  const bool lift=(rise>gate*.46f && swing>.84f*gate+.065f*s.floorLevel
                   && b.low>1.55f*gate && b.low>.95f*s.floorLevel
                   && (s.samples<2 || float(now-s.lastHit)>.77f*s.period));
  const bool attack=lift || (s.armed && b.low>level && rise>.35f*gate)
      || (rise>gate+.045f && b.low>s.floorLevel+.68f*gate)
      || (b.peak && !s.peak && b.low>gate && rise>gate*.38f);
  // A clear new onset can accelerate out of a slower passage.
  const uint32_t guard=(s.samples>=2 && rise<.26f) ?
      uint32_t(fminf(355.f,fmaxf(270.f,s.period*.60f))) : 270u;
  const float punchRise=b.punch-priorPunch;
  const bool compact=s.floorLevel>.46f && b.low>.60f &&
                       punchRise>gate+(b.low>.995f?.018f:.046f) && rise>.017f && (s.samples<2 || float(now-s.lastHit)>.77f*s.period);
  const bool strong=s.floorLevel<.51f || b.low>.995f || rise>gate+.165f || b.low>s.floorLevel+.14f;
  // A low sine can spill into the kick bins. Require some attack detail
  // when the deepest band dominates and the next octave is nearly empty.
  const bool rumble=b.kind==2 && b.low<.85f*b.sub && b.punch<.52f*b.sub
                      && b.bodyLow<.18f*b.sub;
  // A strong low-mid note may leak into the top of the kick range.
  // Keep the tonal response while suppressing the spurious travelling pulse.
  const bool pitched=b.kind==2 && (
      (b.bodyLow>.92f*b.punch && b.sub<.18f*b.punch && b.low<.56f*b.punch) ||
      (!b.peak && b.low<1.10f*b.bodyLow && b.sub<.54f*b.bodyLow &&
       b.crack<.26f && b.low<.65f && b.bodyLow>.12f &&
       (detail.kick<.26f || detail.lowNote>.75f*detail.kick)));
  // Combine the rise with its height above the bass bed. This rejects
  // notes coming out of a trough but still quieter than the music.
  const float since=float(now-s.lastHit);
  const float subUp=fmaxf(0.f,b.sub-prevSub);
  const float bassUp=fmaxf(0.f,(rise-.47f*punchRise)/.53f);
  const float edgeUp=fmaxf(0.f,punchRise);
  const float edge=.30f*subUp+.34f*bassUp+.17f*edgeUp+.19f*fminf(subUp,bassUp);
  const float bassNow=.39f*b.sub+.43f*((b.low-.47f*b.punch)/.53f)+.18f*b.punch;
  const float height=bassNow-s.lowBed;
  s.lowBed=track(s.lowBed,bassNow,dt,3.f,2.4f);
  // Past intervals only affect confidence. Never fire without new audio.
  const float ratio=s.seen ? since/s.period : 4.f;
  const float error=fminf(fabsf(ratio-1.f),fabsf(ratio-2.f));
  const float nearBeat=(s.seen && s.samples) ? 1.f-smooth((error-.06f)*(ratio>1.f && ratio<1.5f ? 3.6f : 5.1f)) : 0.f;
  const float early=(s.seen && s.samples) ? 1.f-smooth((ratio-.72f)*6.f) : 0.f;
  const float contrast=(.115f+.42f*s.lowBed+.13f*b.bodyLow)*(.63f-.36f*sens);
  const float strength=.36f*edge+.64f*height+.03f*edgeUp+.07f*(b.punch-s.lowBed)
                       +.04f*edge*sat(3.f*fmaxf(detail.voice,detail.clap));
  const bool supported=(b.sub>.435f*b.punch && b.sub>.48f*b.bodyLow && b.sub>.09f && b.low>1.45f*gate);
  const bool transient=(bassUp>.018f || (subUp>.045f && rise>0.f) || (punchRise>.10f && subUp>.005f));
  const bool confident=supported && transient && bassNow>.14f && edge>gate*.55f &&
     strength>contrast*(1.f+(.90f+.10f*s.confidence)*(1.35f*early-.77f*nearBeat));
  const bool direct=strong && (attack || compact);
  const bool isolated=rise>.22f && b.low>.25f && (b.sub==0.f || b.low>1.3f*s.floorLevel);
  const bool clean=b.low>.79f || isolated || (b.peak && rise>.10f && supported);
  // Under a sustained chord all the bass bins can swell together. Suppress
  // weak rises if the melodic bed is as loud and the bass lacks an attack.
  const bool layered=b.kind==2 && b.sub>.38f && b.bodyLow>.34f && b.body>.07f;
  const bool swelling=layered && !b.peak && b.low<.78f &&
      (s.samples<2 || nearBeat<.28f || (s.music.low>.90f && subUp<.04f)) &&
     ((b.bodyLow>.80f*b.low && bassUp<.155f && edgeUp<.135f && subUp<.096f) ||
      (b.bodyLow>1.28f*b.low && bassUp<.24f && edgeUp<.18f));
  // A soft drum may sit below the pad. Look for an independent edge in
  // the kick bands while the lower midrange remains nearly stationary.
  const bool pad=s.music.body>.70f && s.music.note>.48f && s.music.low>.80f;
  const bool softKick=layered && pad && s.floorLevel<.58f && b.body>.22f && b.low>.57f && b.sub>.47f && subUp>.022f &&
      bassUp>.17f && edgeUp>.085f && detail.lowNote<.08f && rise>gate+.052f &&
      (s.samples<2 || nearBeat>.64f || (bassUp>.21f && subUp>.08f && edgeUp>.15f));
  // Distinguish an early bass note from an attack in a steady phrase.
  // Refer to several measured intervals, so a single early accent does
  // not move the next window forward by the same amount.
  bool accept=b.kind==1 ? direct : (!swelling && (confident || (direct && clean) || softKick));
  if(b.kind==2 && live && s.seen && s.samples>=2 && s.confidence>.60f &&
      now-s.lastHit>=guard && ratio<1.32f) {
    float shift=0.f;
    for(unsigned n=0;n<s.samples && n<4;++n) {
      const float deviation=beatSpan(s.intervals[n],s.period)-s.period;
      if(fabsf(deviation)>.27f*s.period) break;
      shift+=deviation*(.72f-.16f*float(n));
    }
    const float phase=ratio+shift/s.period;
    const bool decisive=b.peak || rise>.26f || subUp>.20f || detail.kick>.225f ||
                        (detail.clap>.13f && rise>.08f);
    if(phase<.90f && !decisive && b.sub>.07f && b.bodyLow>.06f) accept=false;
    // Some compressed drums first appear as an edge near the top of
    // the bass band. Require a real change in the current FFT window.
    if(!accept && phase>.92f && phase<1.13f && supported &&
       b.low>.24f && b.low>.77f*s.floorLevel && b.low>.96f*b.bodyLow && !swelling &&
       ((punchRise>1.30f*gate && rise>.5f*gate) ||
        (bassUp>.55f*gate && rise>.18f*gate && subUp>.31f*gate)))
      accept=true;
  }
  // Combine consecutive rises of bins 0 and 1. On a small microphone the
  // kick can peak one analysis frame later than the melodic overtones.
  const float root=.46f*b.sub+.54f*(b.bins[1]/255.f);
  const float delta=.46f*(b.sub-prevSub)+.54f*(rise-.47f*punchRise)/.53f;
  if(!stable || !s.awake) s.bottom=root;
  const float climb=root-s.bottom;
  s.bottom=track(s.bottom,root,dt,6.f,39.f);
  bool drum=false;
  if(b.kind==2 && live && now-s.lastHit>=guard) {
    const bool paired=b.sub>.083f && b.bins[1]>=24 && b.low>1.3f*gate &&
            b.sub>.30f*b.bodyLow && b.sub>.24f*b.punch && b.bins[1]>.40f*b.bins[2];
    const bool steady=s.seen && s.samples>=2 && s.confidence>.63f;
    const bool onTime=steady && error<.094f;
    const bool settled=s.seen && s.samples>=3 && s.period>640.f && s.confidence>.72f;
    const bool slowStart=s.seen && (s.samples==1 || s.samples==2) && s.intervals[0]>=690u && s.intervals[0]<1000u
                    && (s.samples==1 || s.intervals[1]>=648u);
    const bool seek=!s.seen || s.samples<2 || s.confidence<.45f;
    const float room=gate*1.12f+.043f+.12f*s.lowBed;
    const float drive=climb+.23f*delta+.14f*fminf(subUp,bassUp);
    const float snap=fmaxf(b.bins[10],fmaxf(b.bins[11],b.bins[12]))/255.f;
    const bool bright=snap>.27f && snap>.97f*root && b.crack>.25f*root;
    const bool rising=delta>.44f*gate && (subUp>.31f*gate || bassUp>gate) && climb>gate;
    const bool liftBass=paired && rising && drive>room*(onTime?.87f:1.32f)
              && root>s.lowBed*(onTime?.93f:1.04f) && root>.094f;
    // A held bass and a narrow clap often peak together halfway through a
    // beat. Keep the colour accent, but require a new edge for the wave.
    const bool crowded=settled || slowStart || bright || (seek && since<518.f && s.lowBed<.35f);
    if(s.seen && crowded && since<1100.f && s.lowBed>.065f && b.sub>.025f) {
      if(!onTime && bright && (drive<room*1.54f || root<1.26f*s.lowBed) && rise<.36f) accept=false;
      if(!onTime && drive<room*.76f && rise<.25f && b.low<.92f && root<s.lowBed*1.20f) accept=false;
    }
    const bool lowPair=b.sub>.78f*(b.bins[1]/255.f) || (s.lowBed<.31f && (settled || slowStart || b.sub>.57f*b.punch));
    const bool candidate=settled || (slowStart && (s.samples==2 || s.lowBed<.43f)) ||
                         (seek && since>533.f && since<880.f && s.lowBed<.425f &&
                         (b.sub>.78f*(b.bins[1]/255.f) || s.lowBed<.17f)) ||
                         (!s.seen && b.sub>.79f*(b.bins[1]/255.f) && s.lowBed<.12f);
    if(liftBass && lowPair && candidate && (!bright || drive>1.54f*room || onTime || !s.seen) &&
       (!pitched || (subUp>.62f*gate && bassUp>.82f*gate && b.sub>.40f*b.bodyLow)) &&
       (!rumble || (b.bins[2]>10 && subUp>gate && bassUp>gate))) drum=true;
    // With little sub-bass, the first part of a kick may look pitched.
    // Recover it only on a second simultaneous rise in all three low
    // bins after a quiet bed. A single note or a clap is insufficient.
    if(pitched && !rumble && paired && prevSub>.065f && s.lowBed<.23f &&
       b.sub>.44f*b.bodyLow && b.low>.46f && b.low>.82f*b.bodyLow &&
       subUp>.105f+gate && bassUp>.105f+gate && punchRise>.08f+gate &&
       drive>2.25f*room && b.crack<.18f && !bright) drum=true;
    // In a stable, spacious rhythm, require a more decisive attack between
    // pulses. A long pause or genuinely new accents can release the lock.
    if(slowStart && since<.855f*s.intervals[0] && s.lowBed>.12f && rise<.21f && delta<.18f && height<.13f)
      drum=accept=false;
    if(settled && s.lowBed>.065f && b.sub>.03f) {
      const float last=beatSpan(s.intervals[0],s.period);
      // Correct modest timing jitter before judging the next onset.
      const float phase=ratio+(s.samples>3 ? .68f*fmaxf(-.10f,fminf(.10f,(last-s.period)/s.period)):0.f);
      const bool halfTime=(s.samples>=4 && s.confidence>.89f &&
              s.intervals[1]>1.65f*s.period && s.intervals[0]>1.65f*s.period);
      if(phase<.906f && rise<.53f && delta<.58f && (root<s.lowBed*2.f || ratio>.71f)) drum=accept=false;
      if(ratio<1.17f && height<-.026f && drive<.64f*room && rise<.12f) drum=accept=false;
      if(s.confidence>.85f && phase<(halfTime?1.945f:1.885f) && phase>(s.samples>4?1.121f:1.21f)
         && rise<.53f && delta<.58f && root<s.lowBed*2.0f) drum=accept=false;
      // Broadband snare transients often include bass leakage for 1-3 frames.
      const bool noiseBurst=b.air+b.top>.048f || (s.treble+s.sheen>.10f && s.snap>.14f);
      const bool clapTail=(s.presence>.29f && s.snap>.27f) || (b.crack>.28f && b.crack>.50f*b.low);
      if((halfTime && phase>.84f && phase<1.17f &&
          drive<1.01f*room && rise<.23f && delta<.18f) ||
         (noiseBurst && clapTail && height<.23f && punchRise<.35f && delta<.36f) ||
         (bright && drive<room*.79f && punchRise<.15f && s.lowBed>.33f)) drum=accept=false;
    }
  }
  // C.K 4.8. Each cue is a change in the current FFT data, never a timer.
  // 1. Sub-led kick. The lowest pair can hit hard before band 2 opens.
  // A slow swell, a lone sub note, a clap or an already high floor cannot
  // retrigger this path. Let the usual clock guard protect tempo and strobe.
  const float u1=b.bins[1]*(1.f/255.f);
  const float u3=b.bins[3]*(1.f/255.f);
  const float up3=u3-prevLowMid;
  const bool spectrumLive=live && b.kind==2 && SEGMENT.intensity && !rumble;
  // Even if the fundamental dominates, an impact can also reach the
  // next three bins. Require the transient independently in each of them.
  const bool lowImpact=b.punch>.28f*b.sub && u1>.50f*b.sub && b.punch<.52f*b.sub &&
      b.punch>.095f && edgeUp>.06f+.64f*gate && up3>.048f+.50f*gate &&
      b.sub>.48f && u1>.30f && u3>.125f*b.sub && b.crack<.36f*root;
  const bool subDrum=live && b.kind==2 && SEGMENT.intensity && (!rumble || lowImpact) &&
      b.sub>1.17f*u1 && u1>1.32f*b.punch &&
      b.sub>.39f && u1>.22f && b.punch>.072f && b.punch>.23f*u1 &&
      subUp>.20f+gate && bassUp>.105f+gate && edgeUp>.020f &&
      root>s.lowBed+.17f && climb>.21f+gate && b.bodyLow<.74f*root &&
      b.crack<.77f*root && !pitched && !swelling &&
      (!s.seen || s.samples<2 || nearBeat>.36f || (subUp>.38f && bassUp>.26f));

  // 2. Short mid-bass transient with less sub. Require two simultaneous
  // pairs of rising bands. A click at the top or a sustained note is not
  // enough, even with gain turned up. The time guard is applied below.
  const float punchPair=.59f*b.punch+.41f*u3;
  const bool edgePair=spectrumLive && u1>.33f*b.punch && b.sub>.083f &&
      b.sub<.60f*b.punch && u1>.151f && b.punch>.215f && b.low>.57f*b.bodyLow &&
      b.punch>1.30f*u1 && u3>1.17f*u1 && subUp>.035f+.75f*gate &&
      bassUp>.035f+gate && punchRise>.034f+gate && up3>.035f+gate &&
      root>.80f*s.lowBed;
  const bool cleanEdge=edgePair && b.bins[4]<b.bins[3] &&
      b.crack<.50f*b.punch && b.body<.70f*b.punch && b.sub>.23f*u1 &&
      subUp>.70f*b.sub && bassUp>.55f*u1 && climb>1.20f*gate &&
      s.lowBed<.16f && u1<.365f && !swelling;
  const bool frontDrum=cleanEdge && (!s.seen || (s.samples>=2 && nearBeat>.78f &&
                                    s.lowBed<.085f && b.sub<.17f));
  // All modes share one onset history, including both sides of a mix.
  // An extra stroke needs a fresh broadband attack after the low end fell.
  // Only the regular kick detector feeds BPM and scene changes.
  bool newStroke=false, sameStroke=false;
  if(!stable || !s.awake || !s.seen || b.kind!=2 || !SEGMENT.intensity) {
    s.strokeAge=1000u; s.quick=s.tandem=s.warmFront=s.repeatHit=false;
  } else {
    s.strokeAge=gap>=1000u-s.strokeAge ? 1000u : uint16_t(s.strokeAge+gap);
    if(s.strokeAge<=375u) {
      const uint8_t v=uint8_t(root*255.f+.5f);
      if(s.strokeAge>=48u && v<s.strokeFloor) s.strokeFloor=v;
      const bool released=s.strokeFloor+14u<s.strokePeak && 10u*s.strokeFloor<7u*s.strokePeak;
      // Do not count the tail of a recovered stroke as another full beat.
      sameStroke=s.quick && (s.strokeAge<124u || (s.strokeAge<228u && !released));
      if(live && released && s.strokeAge>=124u && !rumble) {
        const float need=.064f+gate+.090f*s.lowBed;
        const bool lowRise=subUp>.59f*gate && bassUp>.50f*gate;
        const bool full=(b.sub>.085f && b.bins[1]>26 && b.low>1.46f*gate &&
                         b.sub>.29f*b.bodyLow && b.sub>.23f*b.punch);
        const bool attackLow=delta>.54f*need && climb>need &&
                             root>fmaxf(.14f,.89f*s.lowBed);
        const bool clear=v>(1.84f-.22f*sens)*s.strokeFloor &&
                         (b.bins[2]>.90f*b.bins[1] || delta>.31f);
        const bool accentRise=edgeUp>.09f || subUp>.75f*need ||
                          (b.punch>.43f && bassUp>need);
        // A microphone that rolls off the sub band can still show a clear
        // attack in both neighbouring bins. Require the previous low end to
        // have drained and a simultaneous change in all three bands.
        const bool thin=(s.strokeFloor<40u && s.strokePeak>40u && b.sub>.09f &&
                         subUp>.75f*need && bassUp>need && punchRise>need &&
                         b.bins[1]>45 && b.bins[2]>57 && b.sub>.19f*b.bodyLow &&
                         root>.84f*s.lowBed && b.low>.61f*b.bodyLow && !pitched);
        newStroke=thin || (full && lowRise && attackLow && clear && accentRise &&
                           (!pitched || (subUp>need && bassUp>need)));
      }
      if(v>s.strokePeak && s.strokeAge<124u) { s.strokePeak=v; s.strokeFloor=v; }
    }
  }
  // 3. Retrigger. Track a second trough, in the punch bands. These bands
  // may fully release while the lowest pair is still held by the bass line.
  // The new edge launches another visual wave only. It never advances BPM.
  if(s.strokeAge<=375u && b.kind==2 && s.seen) {
    const unsigned tip=unsigned(63.f*punchPair+.5f);
    if(s.strokeAge<108u && tip>s.tipPeak) s.tipPeak=s.tipMin=tip;
    if(s.strokeAge>=48u && tip<s.tipMin) s.tipMin=tip;
    if(spectrumLive && s.strokeAge>=124u && !newStroke) {
      const bool clearGap=s.strokeFloor+18u<s.strokePeak && 5u*s.strokeFloor<3u*s.strokePeak;
      const bool edgeReset=s.tipPeak>=16u && 2u*s.tipMin<s.tipPeak &&
                           tip>s.tipMin+10u && tip>=2u*s.tipMin;
      const bool supportedEdge=b.bins[10]>31 || b.bins[11]>31 || b.bins[12]>31;
      const bool secondEdge=clearGap && ((cleanEdge && subUp>.80f*b.sub && b.sub<.19f) ||
          (edgePair && supportedEdge && (u3>1.35f*u1 || punchRise>.21f) &&
           (root<.42f || tip>2u*s.tipMin+4u)));
      const bool heldBass=edgeReset && b.punch>1.16f*u1 && s.strokePeak>47u && root>.25f && b.sub>.21f &&
          root>.92f*s.lowBed && b.low>.80f*b.bodyLow && !pitched && !swelling &&
          b.crack<.65f*b.punch && b.body<.79f*b.punch && b.bins[2]>85 &&
          bassUp>.071f+gate && punchRise>.18f+gate && up3>.10f+.7f*gate &&
          subUp>.045f+.38f*gate && delta>gate+.04f && climb>gate+.045f;
      newStroke=secondEdge || heldBass;
    }
  }
  // 4.9. A quiet kick may arrive in the upper bass first. The next FFT
  // frame opens the first two bands. Require a rise above their trough
  // together with an existing low-mid attack and a quiet treble bed.
  const bool softFront=spectrumLive && s.lowBed<.115f && s.floorLevel<.15f && s.music.swell<.25f &&
    prevSub<gate*.65f && subUp>1.17f*gate && b.sub<.17f &&
    root>1.4f*s.lowBed && climb>gate && u1>2.42f*gate && u1>.46f*b.punch &&
    b.punch>1.14f*u1 && u3>1.05f*b.punch && b.bodyLow<1.46f*b.low &&
    b.sub<.70f*u1 && b.body+.7f*b.vocal<.065f && b.crack+b.air<.10f &&
    priorPunch>.5f*b.punch && prevLowMid>.45f*u3 && up3>1.15f*gate &&
    bassUp>.45f*gate && rise>0.f && b.bins[4]<b.bins[3];
  // From silence the first impact can be mistaken for a pitched note.
  // Wait for simultaneous body and sub evidence, not just bin 2.
  const bool freshAttack=spectrumLive && (!s.seen || since>900.f) && s.music.swell<.22f &&
    s.lowBed<.105f && s.floorLevel<.105f &&
    b.sub>.145f && b.sub>.41f*u1 && b.sub<.78f*u1 && root>.20f &&
    b.punch>1.14f*u1 && b.punch<1.85f*u1 && u3>b.punch &&
    b.low>.72f*b.bodyLow && b.low>1.45f*b.body && b.low>1.6f*b.vocal &&
    b.crack<.85f*b.low && subUp>gate && bassUp>.60f*gate &&
    up3>gate && climb>1.72f*gate && u3>b.bins[4]*(1.f/255.f);
  // A weak recovery during a phrase is a visual accent. It does not
  // change tempo, scene or strobe. An isolated attack can start a phrase.
  const bool restart=freshAttack || (softFront && (!s.seen || since>1850.f));
  if(spectrumLive && s.seen && s.strokeAge>=124u) {
    const bool separated=s.strokeFloor+14u<s.strokePeak && s.strokeFloor*4u<s.strokePeak;
    // With more mic gain, use relative levels. Look for an independent
    // low-end rise through a quieter middle, even under a pitched note.
    // The sub can lag by one FFT frame. This branch is visual only.
    const bool lifted=s.strokeAge>=270u && b.sub>.12f && b.sub<.35f &&
      b.sub>.39f*u1 && b.sub<.62f*u1 && b.punch>1.25f*u1 && b.punch<1.78f*u1 &&
      u3>1.10f*b.punch && b.bins[4]<.83f*b.bins[3] && b.bins[4]>.32f*b.bins[3] &&
      priorPunch>.55f*b.punch && prevLowMid>.51f*u3 && root>1.30f*s.lowBed &&
      b.body+.6f*b.vocal<.84f*b.punch && b.crack<.36f*b.punch && b.air<.10f*b.punch &&
      climb>1.6f*gate && subUp>gate && bassUp>.83f*gate && up3>1.2f*gate &&
      rise>0.f && delta>.9f*gate && !swelling;
    if(lifted) newStroke=true;
    if(softFront && (s.strokeAge>375u || separated)) newStroke=true;
    if(s.strokeAge<=265u && separated && s.tipMin*4u<s.tipPeak && s.tipPeak>=12u &&
       s.lowBed<.14f && s.strokePeak<75u) {
      // The second impact may be brighter and its fundamental may take
      // another frame to appear. Both bass envelopes must have fallen.
      const bool clearEdge=b.sub>.09f && u1>.17f && u1>.35f*b.punch &&
        b.punch>.28f && u3>.28f && b.punch>1.22f*u1 && b.low>.53f*b.bodyLow &&
        punchRise>gate && up3>gate && subUp>gate && bassUp>.45f*gate && delta>.084f &&
        b.crack<.63f*b.punch && b.body<.75f*b.punch && root>1.3f*s.lowBed &&
        u3>b.punch && b.bins[4]>.52f*b.bins[3];
      const bool fromQuiet=prevSub<.025f && priorPunch<.12f && s.strokeFloor<10u &&
        b.sub>gate && bassUp>.17f && edgeUp>.27f && up3>.22f &&
        b.low>.25f && b.punch>u1 && b.low>1.25f*b.bodyLow && b.crack<.5f*b.low;
      if(clearEdge || fromQuiet) newStroke=true;
    }
  }
  // Harmonics from a voice can fill upper bass bins 2..4. Look for an
  // independent lower attack when entering a phrase. Preserve close pairs,
  // rhythmic passages and strong kicks under a voice, without delaying them.
  const float formantNow=fmaxf(fmaxf(b.vocal,b.body),.72f*fmaxf(b.bins[6],b.bins[7])*(1.f/255.f));
  const bool singing=s.phrase>53u || formantNow>.116f;
  const bool upperFundamental=b.punch>.15f && u3>.59f*b.punch && u1<.84f*b.punch;
  const bool bodyWeak=b.sub<.35f*b.punch && b.sub<.54f*u1+.015f;
  const bool clippedVoice=b.punch>.97f && u3>.88f && b.sub<.43f &&
                   s.phrase>94u && b.crack<.08f && edgeUp<.04f && subUp<.17f;
  const bool rooted=(subUp>.12f && bassUp>.17f && b.sub>.25f*b.punch) ||
                    (subUp>.075f && bassUp>.12f && b.sub>.34f*b.punch && u1>.57f*b.punch);
  const bool unmetered=!s.seen || since>fmaxf(1100.f,2.4f*s.period);
  const bool vocalSpill=b.kind==2 && singing && upperFundamental && unmetered &&
      (clippedVoice || (bodyWeak && !rooted &&
      (formantNow>.18f*b.punch || (s.phrase>53u && b.bodyLow>.62f*b.low)) &&
      (b.bins[4]>.49f*b.bins[2] || b.sub<.245f*b.punch || subUp<.086f)));
  // 6.2 | A compressed low end often has little headroom in bins 1/2.
  // Accept an independent new sub attack only over a known groove, with
  // a second rising bin or demonstrable clipping of both neighbours.
  // No prediction emits a cue and no timer can create a wave.
  const bool groove=s.seen && s.memoryMs && s.period>=312.f && s.period<632.f;
  const float fromAnchor=groove?float(now-s.anchorMs)/s.period:0.f;
  const float gridError=fromAnchor>.5f && fromAnchor<3.36f ?
       fabsf(fromAnchor-float(unsigned(fromAnchor+.5f))) : 1.f;
  const bool inBreak=groove && s.bridge && s.lowBed>.37f;
  const bool clippedLead=inBreak && u1>.94f && b.punch>.92f && b.sub>.84f &&
            subUp>.115f && b.top<.49f && root>s.lowBed+.043f;
  const bool slot=groove && ratio>.683f && (inBreak ? gridError<(clippedLead?.302f:.188f) :
          (ratio>.892f && error<.139f)) && s.strokeAge>=142u;
  const bool bed=s.lowBed>.31f && b.low>.25f && b.sub>.17f && u1>.21f &&
          root>.825f*s.lowBed && b.sub>.35f*b.bodyLow && b.sub>.37f*b.punch;
  const bool headroom=u1>.92f && b.punch>.88f;
  const float lowEdge=subUp*trim62(s,0), bodyEdge=bassUp*trim62(s,1);
  const float tipEdge=edgeUp*trim62(s,2);
  const bool impulse=(lowEdge>.048f+.64f*gate && bodyEdge>.018f+.25f*gate &&
                     (tipEdge>.025f || bodyEdge>.054f || b.punch>.85f) && delta>.042f) ||
                      (headroom && subUp>.068f+.49f*gate && delta>.015f && b.sub>.52f);
  const bool saturated=headroom && b.sub>.57f && s.lowBed>.45f &&
                  subUp>.043f+.40f*gate && b.sub>.65f*s.lowBed && delta>.007f;
  const bool simultaneous=inBreak && gridError<.139f && root>.53f && b.low>.57f &&
          (detail.voice>.21f || detail.melody>.26f || detail.clap>.18f) &&
          (delta>.028f || (headroom && subUp>.045f) ||
           (u1>.77f && punchRise>.08f && bodyEdge>.022f));
  const bool rescued=spectrumLive && slot && bed && (impulse || saturated || simultaneous) && !pitched && !swelling &&
          b.crack<1.38f*root && (b.body<1.04f*root || subUp>.12f) &&
          (climb>.038f || subUp>.14f || root>s.lowBed+.035f || saturated || simultaneous);
  // A treble click on a held bass between two beats is not a new kick.
  // Keep the glint. Never suppress a fresh impact after an actual trough.
  const bool offGridHat=groove && spectrumLive && s.lowBed>.42f &&
         ratio>.33f && ratio<1.80f && (inBreak?gridError>.265f:error>.29f) && s.strokeAge>=140u &&
         b.top>.57f && b.top>b.vocal*1.15f && b.top>b.crack*1.10f &&
         (detail.hiss>.13f || s.sheen>.10f) && subUp<.33f &&
         root<s.lowBed*1.42f && s.strokeFloor>54u;

  // Retain genuine doubles with a deep valley, including syncopations.
  // Mask a weak off-beat bass crest immediately following a breakdown
  // only when the high end leads and the low end has stayed full.
  const bool hatTail=(previousAir>.54f || s.sheen>.39f) && subUp<.139f && delta<.145f;
  const bool overtone=(b.top>.43f && b.top>b.crack && b.top>.78f*b.vocal) || hatTail;
  const bool overhang=inBreak && fromAnchor>.30f && fromAnchor<2.8f &&
      gridError>.207f && overtone && !clippedLead &&
      s.strokeFloor>39u && s.strokeAge>=125u && subUp<.375f &&
      (root<1.70f*s.lowBed || hatTail) && (b.low>.29f || delta<.12f);
  const bool kicked=live && SEGMENT.intensity && !vocalSpill && now-s.lastHit>=guard &&
                    (!sameStroke || rescued) && !offGridHat && !overhang &&
                    (rescued || drum || subDrum || frontDrum || restart || (!rumble && !pitched && accept));
  const bool followUp=!kicked && newStroke && !vocalSpill && !offGridHat && !overhang;
  s.peak=b.peak; s.previousVolume=b.kind==1?b.low:0.f;
  s.floorLevel=track(s.floorLevel,b.low,dt,2.4f,2.4f);
  s.hit=track(s.hit,0.f,dt,10.f,9.f);
  s.chord=track(s.chord,0.f,dt,5.f,4.7f);
  s.spark=track(s.spark,0.f,dt,12.f,11.f);
  s.snap=track(s.snap,0.f,dt,10.f,7.5f);
  // Compare rising edges as well as running averages. A held note makes
  // a soft glow, but cannot retrigger the short accents on every frame.
  if(live && (b.body>s.mid+.069f || detail.melody>.20f) &&
     b.body>.33f*fmaxf(b.vocal,b.bodyLow) && s.chordAge>=155u) {
    s.chord=sat(fmaxf(b.body-s.mid,.35f*detail.melody)*4.5f); s.chordAge=0;
    s.tint+=.35f*detail.melody*(.4f+detail.brilliance);
  }
  // Inspect concurrent rises separately from the long-running band levels.
  // Reserve large joint claps for zoom. Thin clicks still get an edge glint.
  float clapRise=fmaxf(b.crack-priorClap,.84f*detail.clap);
  const bool cymbal=detail.hiss>.23f && detail.clap<.08f && b.air>1.45f*b.crack;
  float hatRise=fmaxf(b.air-priorAir,.53f*detail.hat);
  bool snapRise=live && !cymbal && (b.crack>s.presence+.073f || detail.clap>.18f) && clapRise>.083f &&
                  b.crack>.121f && (b.crack>.30f*b.air+.03f ||
                   (clapRise>.17f && b.crack>.18f*b.air+.014f && b.crack>.97f*b.vocal)) &&
                  (b.air<.70f || clapRise>.16f || b.crack>.77f*b.air) &&
                  (b.crack>.83f*b.vocal || clapRise>.27f) && s.snapAge>=170u;
  if(snapRise) {
    s.snap=sat(fmaxf(b.crack-s.presence,.84f*detail.clap)*3.5f);
    s.snapAge=0;
  }
  if(live && (b.air>s.treble+.048f || detail.hat>.15f) && hatRise>.033f &&
     (!snapRise || b.air>b.crack*1.28f) && s.sparkAge>=84u) {
    s.spark=sat(fmaxf(b.air-s.treble,.48f*detail.hat)*4.f); s.sparkAge=0;
    s.sparkColumn=uint8_t(((now*2654435761u)>>17)%26u);
  }
  s.presence=track(s.presence,b.crack,dt,14.f,6.7f);
  s.bass=track(s.bass,b.sub,dt,19.f,6.f);
  s.mid=track(s.mid,b.body,dt,11.f,6.f);
  s.treble=track(s.treble,b.air,dt,20.f,9.f);
  // The two lower mids influence colour only here. Preserve the raw bed
  // for low-end rejection and the diagnostic spectrum.
  const float colourBody=(b.bins[3]*trim62(s,3)+b.bins[4]*trim62(s,4))*(1.f/510.f);
  s.weight=track(s.weight,live ? sat(colourBody) : b.bodyLow,dt,12.f,5.1f);
  s.lead=track(s.lead,sat(b.vocal+.35f*detail.voice),dt,15.f,6.4f);
  s.sheen=track(s.sheen,sat(b.top*(1.f+.35f*detail.hiss)),dt,8.5f,3.8f);
  const float voxSpeed=2.46f*s.lead+3.16f*s.phrase*(1.f/255.f);
  s.voxPhase=wrap(s.voxPhase+dt*voxSpeed,tau);
  const float feel=soft ? .020f+.061f*focus : smooth((levelNow-.028f)*4.7f);
  s.energy=track(s.energy,feel,dt,soft?4.f:14.f,2.6f);
  s.fade=sat(s.fade+dt*(s.music.stage.softScene ? 1.9f : 4.85f));
  if(!autoMix) { s.active=s.origin=id; s.fade=1.f; }
  if(!autoReverse) s.backwards=false;
  for(Wave& w:s.pulse) {
    w.radius+=w.velocity*dt;
    if(w.radius>25.f || gap>500u) w=Wave{};
  }
  const bool returning=kicked && (s.waitingDrop || (s.hasMusic && float(now-s.lastHit)>2.55f*s.period));
  sizeAccent(s,b,now,kicked,snapRise,rise,punchRise,clapRise);
  if(kicked) {
    // The first kick after a break brightens the contours.
    if(s.waitingDrop) { s.returnGlow=s.zoomPeak; s.waitingDrop=false; }
    // Give a measured bass re-entry time to confirm the saved period.
    // Repeated unconfirmed pulses must not keep an old estimate forever.
    const bool entry=s.memoryMs && (returning || now-s.lastHit>1100u || s.music.stage.risingMs);
    if(entry && returning && s.period<635.f && s.memoryMs<5700u &&
       (!s.bridge || s.bridge<15u || !s.tentative)) s.memoryMs=5700u;
    if(entry) s.bridge=15;
    else if(s.bridge)--s.bridge;
    const bool clearEntry=root>.45f && subUp>.17f && bassUp>.29f && rise>.25f &&
          (s.lowBed<.40f || root>1.82f*s.lowBed);
    const bool resetPhase=!s.memoryMs || !s.seen || returning || now-s.lastHit>1100u || clearEntry;
    const float priorRate=s.period;
    clockHit(s,now);
    if(resetPhase || !s.bridge || fabsf(priorRate-s.period)>.1f*priorRate ||
       fromAnchor>3.32f) s.anchorMs=now;
    else if(gridError<.182f) {
      // Correct only part of one frame of jitter. Never extrapolate a hit.
      const unsigned steps=unsigned(fromAnchor+.5f);
      const uint32_t expected=s.anchorMs+unsigned(steps*priorRate+.5f);
      s.anchorMs=expected+int32_t(now-expected)/3;
    }
    s.armed=false; s.hit=1.f;
  }
  if(kicked || followUp) {
    // A close pair keeps both fronts. The previous wave moves away even
    // when the second onset lands before the BPM detector is ready.
    s.tandem=s.strokeAge<=375u && s.pulse[0].level>0.f;
    // A regular beat following a recovered extra stroke can also be close.
    // Avoid exaggerating normal fast tempos (e.g. 330 ms between kicks).
    s.repeatHit=followUp || (s.tandem && s.strokeAge<270u);
    s.warmFront=s.tandem && !s.warmFront;
    s.quick=followUp; s.strokeAge=0;
    s.strokePeak=s.strokeFloor=uint8_t(root*255.f+.5f);
    s.tipPeak=s.tipMin=uint16_t(punchPair*63.f+.5f);
    s.pulse[1]=s.pulse[0];
    float velocity=12050.f/s.period*(.85f+.0017f*motionScale(id));
    float waveGain=.56f+.21f*sat(b.low*2.f)+.23f*s.zoomPeak;
    if(s.tandem) {
      s.pulse[1].velocity=fmaxf(23.f,s.pulse[1].velocity);
      velocity=fminf(s.pulse[1].velocity,fmaxf(23.f,velocity));
      waveGain=fmaxf(waveGain,.74f+.22f*sat(root+.52f*climb));
    }
    s.pulse[0]=Wave{4.23f,velocity,waveGain};
  }
  direct30(s,b,dt,gap,stable,full||soft,kicked,followUp,snapRise,shower,fromCut,rise,punchRise);
  musicalMotion(s,b,detail,id,dt,kicked,snapRise,returning);
  // The selected effect owns the opt-in even when a mix
  // changes scenes. Kicks and double hits remain separate colour cues.
  train61(s,b,id,gap,first,live,shower);
  if(kicked) s.flash=accent ? 1.f : 0.f;
  else if(!accent || !s.seen || !b.kind) s.flash=0.f;
  else if(s.flash>0.f) {
    const float age=sat(float(now-s.lastHit)/flashMs(s));
    s.flash=(1.f-smooth(age))*(1.f-.28f*age);
  }
  // With no new kick the spin coasts to idle, with no free-running beat clock.
  float recent=s.seen ? 1.f-smooth((float(now-s.lastHit)/s.period-1.10f)*.80f) : 0.f;
  if(s.seen && now-s.lastHit>2250u) { s.seen=false; s.samples=0; s.confidence=0.f; }
  const float bpm=tempoBPM(s);
  float tempo=bpm>0.f ? bpm/128.f : 1.f;
  tempo=tempo*(.38f+.62f*tempo);
  float drive=(.17f+motionScale(id)*.0091f)*tempo*(.28f*s.energy+
              recent*(.90f*s.energy+.49f*s.hit));
  const Direction30& rig=s.music.stage;
  const bool directed=b.kind==2 && stable;
  const float pace=directed ? pace30(rig) : .6f;
  const float topLight=opening30(rig);
  const float motion=directed ? .48f+.82f*pace+.35f*topLight : 1.f;
  drive*=motion;
  s.speed=track(s.speed,s.backwards?-drive:drive,dt,6.1f,6.1f);
  s.phase=wrap(s.phase+dt*s.speed,tau*100.f);
  s.travel=wrap(s.travel+dt*(s.mid*3.1f+s.chord*2.7f)*colourGain*motion,tau);
  float hueStep=s.tint*sat(dt*4.5f);
  s.tint-=hueStep;
  float colorRate=.31f*s.bass+.91f*s.mid+.90f*s.chord+.47f*s.spark;
  if(id==mode4D) {
    float amount=colourControl(id)/200.f;
    hueStep*=amount; colorRate*=amount;
  }
  if(s.active==2 || s.active==3) {
    hueStep*=s.active==2 ? .27f : .40f;
    colorRate=.37f*s.mid+.44f*s.lead+.19f*s.weight+.11f*s.spark;
  }
  // A phrase holds its colour. A real bass return changes the palette
  // once and then settles, without a rainbow clock.
  const float palette=directed ? (.16f+.64f*pace+.48f*topLight)*(1.f-.67f*climb30(s)) : 1.f;
  if(cueNow30(s)) s.hue=wrap(s.hue+(rig.fullFan?1.52f:-1.21f),tau);
  s.hue=wrap(s.hue+(hueStep+dt*colorRate)*palette,tau);
  // Use only measured spectral colours here. Volume alone can give a
  // dim silhouette but conveys no pitch, beat or instrument information.
  expression(s,soft && input.kind==2 ? input : b,detail,dt,stable,kicked,soft?2.45f:1.f);
  hear63(s.harmony,input,gap,stable,s.awake,full || soft);
  if(id==modeStage) steerRig30(s,dt,directed,kicked,snapRise,followUp);
}
// Single-shot motion envelope. The timestamp is reset only by the two
// audio onset paths above. This never schedules a second event by itself.
static inline float rollPulse(const Env& s, float ms) {
  if(!s.repeatHit || s.strokeAge>=ms) return 0.f;
  return (.63f+.37f*s.pulse[0].level)*(1.f-smooth(float(s.strokeAge)/ms));
}
// Two-colour stage wash. Preserve the darkest RGB component and hot
// white details. All coefficients are prepared once, never a second
// readback of the matrix. There is no colour cycle or rhythm generator.
struct Grade63 {
  int a[3],b[3],amount,gain;
  explicit Grade63(const Env& s,float scale=1.f) {
    const Harmony63& h=s.harmony;
    amount=int(194.f*scale*h.strength+.5f);
    gain=int(256.5f+43.f*h.glow+32.f*h.lift);
    for(int k=0;k<3;++k){a[k]=h.tones[k];b[k]=h.tones[k+3]-a[k];}
  }
  inline uint32_t mapRGB(uint32_t c) const {
    if(!c || (!amount && gain==256))return c;
    int r=(c>>16)&255u,g=(c>>8)&255u,z=c&255u;
    if(amount) {
      const int high=r>g?(r>z?r:z):(g>z?g:z);
      const int low=r<g?(r<z?r:z):(g<z?g:z);
      const int ink=(high-low)*amount;
      // Highlights are coloured by the more recent, short phrase.
      const int k=high+(g-r)/5;
      const int t=k<0?0:(k>255?255:k);
      r=low+(((r-low)*(256-amount)+((ink*(a[0]+b[0]*t/256)+128)/256)+128)>>8);
      g=low+(((g-low)*(256-amount)+((ink*(a[1]+b[1]*t/256)+128)/256)+128)>>8);
      z=low+(((z-low)*(256-amount)+((ink*(a[2]+b[2]*t/256)+128)/256)+128)>>8);
    }
    r=(r*gain+128)>>8;g=(g*gain+128)>>8;z=(z*gain+128)>>8;
    return (c&0xff000000u)|(uint32_t(r>255?255:r)<<16)|(uint32_t(g>255?255:g)<<8)|uint32_t(z>255?255:z);
  }
};

static inline uint32_t addLight63(uint32_t c,uint32_t d) {
  const unsigned r=((c>>16)&255u)+((d>>16)&255u);
  const unsigned g=((c>>8)&255u)+((d>>8)&255u);
  const unsigned b=(c&255u)+(d&255u);
  return ((r>255u?255u:r)<<16)|((g>255u?255u:g)<<8)|(b>255u?255u:b);
}
struct Ink {
  float r,g,b;
  inline __attribute__((always_inline)) Ink operator*(float f) const { return {r*f,g*f,b*f}; }
  inline __attribute__((always_inline)) Ink operator+(const Ink &k) const {return {r+k.r,g+k.g,b+k.b};}
};
static inline __attribute__((always_inline)) Ink mixInk(Ink a,Ink b,float t) {return a*(1.f-t)+b*t;}
// Rotate RGB around the neutral axis. Compute the three weights once per frame.
struct Colour {
  float a,b,c,gain;
  uint32_t pixel(Ink v) const {
    float rr=a*v.r+b*v.g+c*v.b;
    float gg=c*v.r+a*v.g+b*v.b;
    float bb=b*v.r+c*v.g+a*v.b;
    return (uint32_t(sat(rr*gain)*255.f+.5f)<<16)
         | (uint32_t(sat(gg*gain)*255.f+.5f)<<8) | uint32_t(sat(bb*gain)*255.f+.5f);
  }
};
// A normal fade starts fully transparent. That would hide the first
// lightning strike or pressure wave on the very hit which selected it.
// Keep the original eligibility and holdoff in musicalMotion().
static inline float sceneBlend(const Env& s) {
  if(s.fade<1.f && s.origin!=s.active && (s.active==4 || s.active==modeStorm || s.active==modeDisco))
    return .44f+.56f*smooth(1.63f*s.fade);
  return smooth(s.fade);
}
// Blend the two response profiles along with the actual scene transition.
static inline float accentAmount(const Env& s) {
  static constexpr float weight[modeCount]={1.f,.69f,.28f,.36f,1.f,.86f,.57f,0.f,.67f,.67f,.42f,0.f,0.f,0.f,.85f,0.f,0.f,0.f,0.f,0.f};
  const float before=weight[s.origin];
  return before+(weight[s.active]-before)*sceneBlend(s);
}
static Colour lighting(const Env& s,float colorValue) {
  // The speaker keeps the v3.7 envelope. Fade brightness smoothly in a mix.
  const float blend=sceneBlend(s);
  const float speakerPart=(s.active==4?blend:0.f)+(s.origin==4?1.f-blend:0.f);
  float v=smooth(colorValue/220.f);
  const float punch=accentAmount(s);
  const float shade=1.f-punch;
  float h=s.hue+punch*(.42f*s.chord+.44f*s.mid-.19f*s.bass)+
          shade*(.80f*s.music.warm+.36f*s.music.note-.23f*s.music.low);
  float x=(1.f-cosf(h))*(v/3.f), y=sinf(h)*(.57735027f*v);
  const float level=s.energy+shade*(s.music.swell-s.energy)*.58f;
  float glow=s.visible*(.30f+.50f*level+.095f*s.music.note+.075f*s.bass+
                punch*(.125f*s.hit+.15f*s.zoom+.07f*s.chord+.24f*s.returnGlow));
  glow*=SEGMENT.check3 ? .91f-.19f*punch : (.94f+(.22f*s.hit-.06f)*punch);
  if(speakerPart>0.f) {
    float classic=s.visible*(.31f+.52f*s.energy+.125f*s.hit+.15f*s.zoom+.075f*s.bass+
                            .07f*s.chord+.24f*s.returnGlow);
    classic*=SEGMENT.check3 ? .72f : (.88f+.22f*s.hit);
    glow=speakerPart>=1.f ? classic : glow+(classic-glow)*speakerPart;
  }
  return {1.f-2.f*x,x-y,x+y,glow*house30(s)};
}
// Exact grid radii, angles in turns (Q16) and an interpolated sine.
// All three tables are read-only and shared between segments.
static constexpr float gridRadius[120]={
  0.707106781f,1.581138830f,2.121320344f,2.549509757f,2.915475947f,3.535533906f,
  3.535533906f,3.807886553f,4.301162634f,4.949747468f,4.527692569f,4.743416490f,
  5.147815070f,5.700877125f,6.363961031f,5.522680509f,5.700877125f,6.041522987f,
  6.519202405f,7.106335202f,7.778174593f,6.519202405f,6.670832032f,6.964194139f,
  7.382411530f,7.905694150f,8.514693183f,9.192388155f,7.516648189f,7.648529270f,
  7.905694150f,8.276472679f,8.746427842f,9.300537619f,9.924716621f,10.606601718f,
  8.514693183f,8.631338251f,8.860022573f,9.192388155f,9.617692031f,10.124228366f,
  10.700467280f,11.335784049f,12.020815280f,9.513148795f,9.617692031f,9.823441352f,
  10.124228366f,10.511898021f,10.977249200f,11.510864433f,12.103718437f,12.747548784f,
  13.435028843f,10.511898021f,10.606601718f,10.793516572f,11.067971811f,11.423659659f,
  11.853269591f,12.349089035f,12.903487901f,13.509256086f,14.159802259f,14.849242405f,
  11.510864433f,11.597413505f,11.768602296f,12.020815280f,12.349089035f,12.747548784f,
  13.209844814f,13.729530218f,14.300349646f,14.916433890f,15.572411502f,16.263455967f,
  12.509996003f,12.589678312f,12.747548784f,12.980754986f,13.285330256f,13.656500284f,
  14.089002804f,14.577379737f,15.116216458f,15.700318468f,16.324827717f,16.985287751f,
  17.677669530f,13.509256086f,13.583077707f,13.729530218f,13.946325681f,14.230249471f,
  14.577379737f,14.983324064f,15.443445211f,15.953056134f,16.507574019f,17.102631376f,
  17.734147851f,18.398369493f,19.091883092f,14.508618129f,14.577379737f,14.713938970f,
  14.916433890f,15.182226451f,15.508062419f,15.890248582f,16.324827717f,16.807736314f,
  17.334935823f,17.902513790f,18.506755523f,19.144189719f,19.811612756f,20.506096654f
};
static constexpr uint16_t gridTurn[120]={
  8192,3356,8192,2059,5637,8192,1480,4223,6469,8192,1154,3356,
  5289,6895,8192,946,2777,4450,5911,7152,8192,801,2366,3830,
  5152,6316,7325,8192,694,2059,3356,4554,5637,6600,7448,8192,
  613,1822,2984,4074,5079,5990,6809,7541,8192,548,1633,2684,
  3682,4614,5474,6259,6971,7613,8192,496,1480,2438,3356,4223,
  5033,5782,6469,7098,7671,8192,453,1353,2233,3082,3890,4653,
  5366,6028,6639,7202,7718,8192,417,1246,2059,2848,3604,4323,
  5002,5637,6229,6778,7287,7758,8192,386,1154,1910,2646,3356,
  4035,4680,5289,5861,6396,6895,7359,7791,8192,360,1075,1781,
  2470,3139,3781,4396,4979,5530,6050,6537,6994,7421,7820,8192
};
static constexpr int16_t cycleSin[257]={
  0,804,1608,2410,3212,4011,4808,5602,6393,7179,7962,8739,
  9512,10278,11039,11793,12539,13279,14010,14732,15446,16151,16846,17530,
  18204,18868,19519,20159,20787,21403,22005,22594,23170,23731,24279,24811,
  25329,25832,26319,26790,27245,27683,28105,28510,28898,29268,29621,29956,
  30273,30571,30852,31113,31356,31580,31785,31971,32137,32285,32412,32521,
  32609,32678,32728,32757,32767,32757,32728,32678,32609,32521,32412,32285,
  32137,31971,31785,31580,31356,31113,30852,30571,30273,29956,29621,29268,
  28898,28510,28105,27683,27245,26790,26319,25832,25329,24811,24279,23731,
  23170,22594,22005,21403,20787,20159,19519,18868,18204,17530,16846,16151,
  15446,14732,14010,13279,12539,11793,11039,10278,9512,8739,7962,7179,
  6393,5602,4808,4011,3212,2410,1608,804,0,-804,-1608,-2410,
  -3212,-4011,-4808,-5602,-6393,-7179,-7962,-8739,-9512,-10278,-11039,-11793,
  -12539,-13279,-14010,-14732,-15446,-16151,-16846,-17530,-18204,-18868,-19519,-20159,
  -20787,-21403,-22005,-22594,-23170,-23731,-24279,-24811,-25329,-25832,-26319,-26790,
  -27245,-27683,-28105,-28510,-28898,-29268,-29621,-29956,-30273,-30571,-30852,-31113,
  -31356,-31580,-31785,-31971,-32137,-32285,-32412,-32521,-32609,-32678,-32728,-32757,
  -32767,-32757,-32728,-32678,-32609,-32521,-32412,-32285,-32137,-31971,-31785,-31580,
  -31356,-31113,-30852,-30571,-30273,-29956,-29621,-29268,-28898,-28510,-28105,-27683,
  -27245,-26790,-26319,-25832,-25329,-24811,-24279,-23731,-23170,-22594,-22005,-21403,
  -20787,-20159,-19519,-18868,-18204,-17530,-16846,-16151,-15446,-14732,-14010,-13279,
  -12539,-11793,-11039,-10278,-9512,-8739,-7962,-7179,-6393,-5602,-4808,-4011,
  -3212,-2410,-1608,-804,0
};
static inline __attribute__((always_inline)) float lowOf(float a,float b) { return a<b?a:b; }
static inline __attribute__((always_inline)) float highOf(float a,float b) { return a>b?a:b; }
static inline int gridIndex(int i,int j) {
  const int a=i<15?14-i:i-15, b=j<15?14-j:j-15;
  return a>b ? (a*(a+1))/2+b : (b*(b+1))/2+a;
}
static inline float gridAngle(int i,int j,int k) {
  // 4 * angle in turns, modulo 1. The four quadrants coincide.
  const float a=gridTurn[k]*(1.f/16384.f);
  return i>=j?a:1.f-a;
}
static inline float waveSin(float turns) {
  const float u=turns*256.f;
  int i=int(u);
  if(u<float(i)) --i;
  const unsigned j=unsigned(i)&255u;
  return (cycleSin[j]+(cycleSin[j+1]-cycleSin[j])*(u-i))*(1.f/32767.f);
}
static inline float quickSine(float angle) {return waveSin(angle*(1.f/tau));}
static inline float quickCosine(float angle) {return waveSin(angle*(1.f/tau)+.25f);}
static inline float polar(float x,float y) {
  // Arbitrary aspect ratios and crossfades. The 30x30 path has a LUT.
  const float a=fabsf(x),b=fabsf(y);
  const float hi=fmaxf(a,b);
  if(hi<.01f) return 0.f;
  const float t=fminf(a,b)/hi;
  const float f=t*(.5f+.174f*(1.f-t));
  const float angle=a>=b ? f : 1.f-f;
  return (x<0.f)!=(y<0.f)?-angle:angle;
}
struct WaterFront { float radius,gain,mass,invWidth; };
struct Frame {
  float ca,sa,zoom,colour,glint,phase,flow,breath,beamX,beamY,snap;
  float thick,lead,halo,lx,ly;
  float low,body,note,voice,air,hit,twistX,twistY;
  // Per-scene constants for the inner loop. Rings use centre offset,
  // radius, inverse radius and a squared clipping threshold.
  float pupil,wind,spin,bend,warp;
  WaterFront wake[2];
};
static Frame makeFrame(uint8_t fx,const Env& s,float colorValue,float zoom) {
  float a=s.phase*(fx==1?.36f:(fx==2?-.23f:(fx==4?.93f:.29f)));
  float wave=s.phase*1.2f+s.travel;
  if(fx==modeWeave) {
    a=-.64f+s.phase*.24f+.19f*sinf(.72f*s.phase);
    wave=1.21f*s.phase+s.travel+.12f;
  }
  const Expression& e=s.music;
  const float roll=rollPulse(s,139.f);
  const float twist=.392699f+.36f*(e.note-e.body)+.24f*e.voice+(fx==0?.23f*roll:0.f);
  if(fx==2) a+=.29f*sinf(e.drift)+.17f*(e.note-e.body);
  if(fx==1) wave+=.8f*e.note+1.14f*e.voice+.69f*e.air;
  Frame p={cosf(a),sinf(a),zoom,sat((s.mid*1.7f+s.chord*.65f)*(colorValue/185.f)),
          sat(.58f*s.treble+1.05f*s.spark),wave,s.phase,2.f*s.depth-1.f,
          cosf(wave),sinf(wave),s.snap,sat(s.weight*1.19f+.18f*s.depth),sat(1.8f*s.lead),
          sat(.93f*s.sheen+.40f*s.bass+.22f*s.depth+.65f*s.returnGlow),cosf(s.voxPhase),sinf(s.voxPhase),
          e.low,e.body,e.note,e.voice,e.air,s.hit,cosf(twist),sinf(twist),0.f,0.f,0.f,0.f,0.f,{}};
  if(fx==1) {
    // Separate the two hoops, leaving their crossing legible at 30x30.
    p.pupil=4.52f+1.84f*p.low-.93f*p.note+.42f*p.zoom+1.54f*roll;
    p.wind=6.47f+1.38f*p.zoom+.63f*p.note+.38f*p.voice-.47f*roll;
    p.thick=sat(p.thick+.45f*roll);
    p.spin=1.f/p.wind;
    p.bend=(p.wind+2.92f)*(p.wind+2.92f);
  }
  if(fx==modeHypno) {
    // All phases integrate measured audio. Deep attacks open the iris.
    // The energy of the melodic bands bends the arms through a straight pose.
    // Open the iris and draw the tips towards it on a second kick.
    p.hit=fmaxf(p.hit,roll);
    p.pupil=1.81f+.60f*e.low+1.51f*s.zoom+1.21f*s.hit+1.64f*roll;
    p.wind=.097f+.050f*(e.note-e.body)+.017f*e.voice+.009f*roll;
    p.spin=s.phase*(.41f/tau)+.085f*s.zoom+.035f*s.chord;
    p.bend=SEGMENT.check2 ? sinf(2.f*e.drift+.82f+.36f*e.note) : .90f;
    p.warp=s.voxPhase*.15915494f;
  }
  if(fx==4) {
    // All parts share a single centre and a Euclidean distance in LED units.
    const float vowel=s.phrase*(1.f/255.f);
    p.pupil=7.85f+.98f*e.voice;
    p.wind=smooth((vowel-.055f)*1.46f)*(1.f-.8f*s.hit)*(1.f-.59f*roll);
    p.beamX=1.f/(2.88f+3.02f*vowel);
    p.beamY=1.14f+2.86f*vowel;
    p.spin=sat(.71f*e.low+.52f*s.bass);
    p.bend=.96f+.06f*e.voice+.04f*e.air;
    if(s.tandem) {
      // A quick mechanical stroke. No extra white overlay or brightness pulse.
      const float stroke=1.f-smooth(float(s.strokeAge)*(1.f/129.f));
      p.hit=stroke;
      p.zoom=fmaxf(p.zoom*.35f,.86f*stroke);
      p.warp=s.warmFront ? 1.f : -1.f;
    }
    for(int i=0;i<2;++i) {
      const Wave& w=s.pulse[i];
      if(w.level<=0.f) continue;
      const float reach=w.radius-4.23f;
      // Let the first ring reach the edges before its reflection dissolves.
      const float decay=1.f-smooth((reach-8.6f)*.091f);
      const float mass=sat(.35f*p.spin+1.50f*(w.level-.58f));
      const float echo=i==1 ? (s.tandem ? .79f : .33f*(1.f-.76f*s.hit)) : 1.f;
      const float invWidth=s.tandem ? 1.f/(.87f+.15f*mass) : 1.f/(1.04f+.25f*mass);
      p.wake[i]=WaterFront{7.27f+reach*1.017f,w.level*decay*echo,mass,invWidth};
    }
    return p;
  }

  p.glint=sat(p.glint+.43f*e.air);
  p.lead=sat(p.lead+.58f*e.voice);
  p.halo=sat(p.halo+.26f*e.body);
  if(fx==2 || fx==3) {
    p.zoom*=fx==2?.39f:.46f;
    p.snap*=.60f;
    p.colour=sat(.41f*e.note+.26f*e.voice+.36f*e.warm+.20f*s.chord);
    p.phase=s.travel+.43f*e.body+.38f*e.note;
  }
  if(fx==0) {
    // Fold the inner star in the opposite direction to the expanding rim.
    p.zoom+=.58f*roll;
    p.hit=fmaxf(p.hit,roll);
    p.breath-=.62f*roll;
  } else if(fx==2) {
    // Bloom the outer petals while the heart stays near its original size.
    p.warp=rollPulse(s,161.f);
    p.glint=sat(p.glint+.56f*p.warp);
  } else if(fx==3) {
    p.flow+=1.07f*e.body-.61f*e.low;
    // A travelling pressure front displaces both mirrored colour bands.
    p.pupil=rollPulse(s,198.f);
    p.wind=2.90f+.078f*s.strokeAge;
  } else if(fx==modeWeave) {
    p.warp=roll;
  }
  return p;
}
// A pair of moving highlights. Using opposite points preserves the symmetry
// of the matrix effects without drawing extra shapes on the panel.
static inline __attribute__((always_inline)) float gleam(float u,float v,const Frame& p) {
  return p.lead*ridge(u*p.ly-v*p.lx,2.38f);
}
// Distance to an eight-pointed star, folded into a 45-degree wedge.
static inline float star(float x,float y,float depth) {
  x=fabsf(x); y=fabsf(y);
  float u=highOf(x,y),v=lowOf(x,y);
  return highOf(u-depth*v, .70710678f*((u+v)-depth*(u-v)));
}
static inline Ink mandala(float x,float y,float r,const Frame &p) {
  if(r>20.2f) return Ink{};
  float u=x*p.ca+y*p.sa, v=y*p.ca-x*p.sa;
  float d=star(u,v,.44f+.075f*p.breath);
  float rim=7.92f+1.92f*p.zoom+.49f*p.hit+.38f*p.low;
  float inner=star(p.twistX*u-p.twistY*v,p.twistY*u+p.twistX*v,.44f+.09f*p.note);
  float iris=4.08f+.98f*p.note+.58f*p.voice+1.28f*p.zoom;
  float t=sat(.10f+p.colour*(.55f+.45f*quickSine(.68f*r-p.phase*2.f)));
  Ink teal=mixInk({.02f,.86f,1.f},{.41f,.08f,1.f},t);
  Ink pink=mixInk({.96f,.03f,.52f},{1.f,.40f,.10f},t);
  Ink c=teal*(ridge(d-rim,1.34f+.50f*p.thick)+(.10f+.19f*p.halo)*ridge(d-rim,2.70f));
  c=c+pink*(.92f*ridge(inner-iris,1.48f)+.10f*ridge(d-rim+2.55f,1.8f));
  c=c+Ink{.40f,.23f,1.f}*(ridge(r-2.0f-.45f*p.zoom,1.34f)+.34f*ridge(d-rim-2.5f,1.1f));
  c=c+Ink{1.f,.40f,.045f}*(.77f*p.snap*ridge(inner-7.40f,1.04f));
  c=c+Ink{1.f,.82f,.42f}*(gleam(u,v,p)*.84f*ridge(inner-iris,1.32f));
  return c+Ink{.72f,.96f,1.f}*(ridge(d-rim,.94f)*smooth((r-rim-.10f)*.58f)*(.16f+.84f*p.glint+.43f*p.hit));
}
struct RimPair { float u,v,l,h; };
static inline RimPair rimPair(float x,float y,const Frame& p) {
  const float u=x*p.ca+y*p.sa,v=y*p.ca-x*p.sa;
  const float offset=p.pupil;
  const float a=(u+offset)*(u+offset)+v*v;
  const float b=(u-offset)*(u-offset)+v*v;
  return {u,v,a>p.bend?4.f:sqrtf(a)-p.wind,b>p.bend?4.f:sqrtf(b)-p.wind};
}
static inline Ink ringInk(float u,float v,float l,float h,const Frame& p) {
  if(l>2.92f && h>2.92f) return Ink{};
  const float offset=p.pupil;
  float k=p.beamX,j=p.beamY;
  float beamL=sat(((u+offset)*k+v*j)*p.spin);
  float beamR=sat(((offset-u)*k+v*j)*p.spin);
  Ink ice=mixInk({0.f,.44f,1.f},{.05f,1.f,.74f},sat(.5f+.42f*v*p.spin+.45f*p.colour));
  Ink sun=mixInk({1.f,.09f,.12f},{1.f,.76f,.04f},sat(.5f-.46f*v*p.spin+.43f*p.colour));
  float g=.13f+.28f*p.zoom+.24f*p.halo;
  Ink lc=ice*(ridge(l,1.94f+.68f*p.thick)+g*ridge(l+2.95f+.9f*p.zoom,1.18f));
  Ink rc=sun*(ridge(h,1.94f+.68f*p.thick)+g*ridge(h+2.95f+.9f*p.zoom,1.18f));
  Ink white={.85f,.96f,1.f};
  lc=lc+white*(ridge(l,.96f)*beamL*beamL*(.26f+.70f*p.glint+.39f*p.note));
  rc=rc+white*(ridge(h,.96f)*beamR*beamR*(.26f+.70f*p.glint+.39f*p.note));
  lc=lc+Ink{1.f,.39f,.08f}*(p.snap*ridge(l+2.42f,1.09f)*beamL);
  rc=rc+Ink{.46f,.14f,1.f}*(p.snap*ridge(h+2.42f,1.09f)*beamR);
  lc=lc+Ink{1.f,.86f,.45f}*(.95f*gleam(u+offset,v,p)*ridge(l,1.31f));
  rc=rc+Ink{.49f,.92f,1.f}*(.95f*gleam(offset-u,v,p)*ridge(h,1.31f));
  if(v<0) rc=rc*smooth((fabsf(l)-1.5f)*.71f);
  else lc=lc*smooth((fabsf(h)-1.5f)*.71f);
  return lc+rc;
}
static inline Ink rings(float x,float y,const Frame& p) {
  const RimPair pair=rimPair(x,y,p);
  return ringInk(pair.u,pair.v,pair.l,pair.h,p);
}

// Six pointed petals with a second, staggered corolla.
static inline float petal(float along,float across,float tip,float width) {
  float q=(along-1.0f)/(tip-1.0f);
  float halfWidth=4.f*q*(1.f-q)*width;
  float d=halfWidth-across;
  return smooth((d+1.15f)*.80f)*(.13f+.87f*ridge(d-.35f,1.44f));
}
static inline Ink lotus(float x,float y,float r,const Frame &p) {
  float u=fabsf(x*p.ca+y*p.sa),v=fabsf(y*p.ca-x*p.sa);
  if(r>19.90f) return Ink{};
  float l=highOf(u,.5f*u+.8660254f*v);
  float m=highOf(v,.5f*v+.8660254f*u);
  float width=1.51f+.45f*p.zoom+.64f*p.note+.46f*p.voice+.28f*p.body+.77f*p.warp;
  float len=9.63f+3.04f*p.note+1.42f*p.voice+1.68f*p.zoom+1.73f*p.warp;
  float pet=petal(l,lowOf(v,fabsf(.8660254f*u-.5f*v)),len,width);
  float bud=petal(m,lowOf(u,fabsf(.8660254f*v-.5f*u)),len*(.58f+.14f*p.voice),1.25f+.36f*p.body);
  const float aura=petal(l,lowOf(v,fabsf(.8660254f*u-.5f*v)),len+1.05f,width+.96f);
  const float centre=ridge(r,2.10f+.73f*p.body+.68f*p.snap+.50f*p.note);
  if(pet+bud+aura+centre<=0.f) return Ink{};
  float t=sat((r-5.0f)*.12f+.25f*p.colour*quickSine(.7f*r-p.phase*2.f));
  Ink outer=mixInk({.92f,.014f,.28f},{.40f,.04f,1.f},t);
  Ink inner=mixInk({1.f,.67f,.06f},{1.f,.054f,.30f},sat(r*.108f-.10f+.28f*p.colour));
  Ink c=outer*(pet*(1.f-bud))+inner*bud*smooth((r-1.6f)*.48f);
  c=c+Ink{1.f,.34f,.03f}*(p.snap*ridge(r-5.8f,1.45f)*bud);
  c=c+Ink{1.f,.84f,.38f}*(.93f*gleam(x,y,p)*pet);
  c=c+outer*(.31f*p.halo*aura);
  c=c+Ink{1.f,.78f,.24f}*centre;
  c=c+Ink{.85f,.45f,.86f}*(pet*smooth((r-len+3.0f)*.45f)*(.22f+.93f*p.glint));
  return c;
}
static inline Ink plasma(float x,float y,float r,const Frame &p) {
  float u=fabsf(x),v=fabsf(y);
  float t=p.flow+.47f*p.colour;
  float a=quickSine(.39f*u+.94f*t+1.36f*quickCosine(v*.34f-.69f*t));
  float b=quickCosine(.41f*v-.75f*t+1.48f*quickSine(u*.32f+.87f*t));
  float f=.50f*a+.44f*b+.37f*quickSine(.60f*r-p.phase-(.90f*p.zoom+.13f*p.breath));
  const float crest=p.pupil>0.f ? p.pupil*ridge(r-p.wind,4.4f) : 0.f;
  float d=f-.12f*p.zoom+.19f*(p.voice-p.low)-.53f*crest;
  float mask=1.f-smooth((r-13.2f)*.15f);
  Ink leaf=mixInk({.02f,.89f,.45f},{.56f,.99f,.02f},sat(.39f+.55f*a+.40f*p.colour));
  Ink blue=mixInk({.26f,.04f,.93f},{.03f,.55f,1.f},sat(.45f+.54f*b+.25f*p.colour));
  Ink c=leaf*(.84f*ridge(d-.44f,.37f+.16f*p.thick)+(.14f+.20f*p.halo)*ridge(d-.44f,.84f))+
        blue*(.82f*ridge(d+.50f,.40f+.16f*p.thick)+(.15f+.20f*p.halo)*ridge(d+.50f,.82f));
  c=c+Ink{1.f,.28f,.06f}*((.51f*p.snap+.35f*p.voice+.74f*crest)*ridge(f,.17f+.08f*p.note));
  c=c+Ink{.91f,.72f,.42f}*(.85f*gleam(x,y,p)*ridge(d+.5f,.28f));
  return (c+Ink{.68f,.95f,.89f}*(ridge(d-.38f,.135f)*(.19f+.49f*p.glint)))*mask;
}
// Techno Sub | moving dust cap, dark rubber surround, indexed rim and two
// outward-travelling pressure fronts. Distances are in 30x30 matrix pixels.
// Water is a radial height profile. Only the tint varies with the light.
// A thin bright lip, a dark trough, then successively smaller reflections.
static inline Ink speakerWater(float radius,const Frame &p,Ink cone) {
  const float outside=smooth((radius-6.15f)*.98f);
  const Ink crest=mixInk({.012f,.77f,1.f},{1.f,.036f,.49f},.10f+.73f*p.colour);
  const Ink back=mixInk({.10f,.12f,1.f},{.01f,.85f,.95f},.24f+.51f*p.voice);
  const Ink sky={.62f,.95f,1.f}, deep={.046f,.028f,.82f};
  for(int i=1;i>=0;--i) {
    const WaterFront& w=p.wake[i];
    const float d=radius-w.radius;
    if(w.gain<=0.f || d>3.1f || d< -9.4f) continue;
    const float strength=outside*w.gain*p.bend;
    const float lip=ridge(d*w.invWidth,1.f);
    const float face=ridge(d+.40f,2.14f);
    const float trough=ridge(d+2.10f,1.76f);
    // Reduce reflected ripples that would sit directly on the next front.
    const float second=ridge(d+4.18f,1.26f)*(i && p.warp!=0.f ? .19f : 1.f);
    const float third=ridge(d+7.82f,1.44f);
    const float reflection=ridge(d+4.54f,2.11f);
    cone=cone*(1.f-sat(strength*(.93f*trough+.65f*face+.41f*reflection)));
    Ink c=deep*(.24f*ridge(d-1.10f,2.f)+.17f*reflection);
    const Ink edge=((p.warp>0.f && !i) || (p.warp<0.f && i)) ? Ink{1.f,.43f,.035f} : crest;
    c=c+edge*((.87f+.25f*w.mass)*lip+.33f*face);
    c=c+back*((.52f+.20f*w.mass)*second+.12f*w.mass*third+.16f*reflection);
    c=c+sky*((.30f+.16f*w.mass+.12f*p.glint)*ridge(d-.22f,.84f)
             +.15f*ridge(d+3.98f,.79f)+.042f*third);
    cone=cone+c*strength;
  }
  return cone;
}
static Ink speaker(float x,float y,float radius,const Frame &p) {
  const Ink aqua={.01f,.83f,1.f}, violet={.36f,.045f,1.f}, rose={1.f,.025f,.30f};
  const Ink white={.85f,.97f,1.f};
  // Scale just the housing by 0.84. Keep full travel to the corners.
  const float r=radius*(1.f/.84f);
  x*=1.f/.84f; y*=1.f/.84f;
  Ink c{};
  // The housing ends below 8 units.
  if(r<8.f) {
    const float u=fabsf(x*p.ca+y*p.sa),v=fabsf(y*p.ca-x*p.sa);
    // Preserve the original small diaphragm. Give even a quiet hit a
    // short visible stroke without expanding the whole cabinet.
    const float push=sat(.75f*p.zoom+.31f*p.hit+.11f*p.low);
    float cap=1.38f+.94f*push;
    float cone=3.64f+.66f*push;
    float wall=5.32f+.27f*push;
    float blade=smooth((u-.56f*r)*.64f);
    float split=smooth((lowOf(u,v)-.35f)*1.44f);
    float screw=ridge(u-v,1.3f);
    // The kick light also follows the two travelling waves.
    c=mixInk(rose,{1.f,.44f,.055f},p.colour)*(.86f*ridge(r,cap+.76f));
    c=c+Ink{1.f,.78f,.50f}*(ridge(r,cap+.11f)*(.23f+.82f*push));
    c=c+violet*(.10f*ridge(r-2.85f,2.1f)+(.23f+.38f*push)*ridge(r-cone,1.13f));
    Ink rim=mixInk(aqua,rose,.14f+.53f*p.colour);
    c=c+rim*((.51f+.24f*blade+.11f*push)*ridge(r-wall,1.00f+.39f*p.thick));
    c=c+white*(ridge(r-wall,.84f)*(.18f*screw));
    c=c+violet*((.07f+.13f*push+.11f*p.halo)*ridge(r-wall-.74f,1.98f));
    // Four rotating segments make the speed and direction visible between kicks.
    float sweep=ridge(r-(6.91f+.08f*push),.94f);
    c=c+mixInk(violet,aqua,blade)*(sweep*(.13f+split*(.30f+.16f*blade)));
    c=c+white*((.11f+.55f*p.glint)*sweep*ridge(lowOf(u,v)-1.6f,1.15f));
    c=c+Ink{1.f,.78f,.32f}*(.57f*gleam(x,y,p)*ridge(r-wall,.98f));
    // A snare catches the four inlaid sections of the rim, without
    // firing another wave or changing the silhouette of the speaker.
    c=c+Ink{1.f,.35f,.04f}*(.51f*p.snap*screw*sweep);
    // Keep a dark channel between the bezel and the new lip on the first frame.
    c=c*(1.f-.98f*p.hit*smooth((radius-4.90f)*1.21f));
  }
  // Two opposed arcs trace a syllable inside a bounded annulus. Their
  // length and colour follow the formants. They never travel outwards.
  // x,y already include the housing scale. Radius is still in panel LEDs.
  if(p.wind>.01f && radius>6.05f && radius<11.85f) {
    const float u=.84f*(x*p.lx+y*p.ly);
    const float v=.84f*(y*p.lx-x*p.ly)*(u<0.f?-1.f:1.f);
    const float d=radius-p.pupil;
    const float band=ridge(d,1.08f);
    const float arc=ridge(v*p.beamX,1.f);
    const float tip=ridge(v-p.beamY,1.76f);
    const float haze=ridge(d,2.25f);
    const Ink flame=mixInk({1.f,.06f,.38f},{.16f,.66f,1.f},sat(.5f+.072f*v));
    c=c+(flame*((1.17f*band+.23f*haze)*arc)
         +white*(.97f*tip*band)
         +violet*(.61f*ridge(d-1.82f,.91f)*ridge(v+1.6f,3.8f)))*p.wind;
  }
  if(radius>6.15f && (p.wake[0].gain>0.f || p.wake[1].gain>0.f))
    return speakerWater(radius,p,c);
  return c;
}
// Sześcian 4D. Two square end faces and four persistent joining edges.
// The melody turns the squares in opposite directions around their own
// normals. Their radii never collapse. A sustained bass reveals a second,
// separately projected cube with its own face visibility and palette.
struct CubePoint {
  float x,y,z;
  Ink ink;
};
struct CubeMesh {
  CubePoint points[8];
  float facing[3],unit,depth,inner,twist,attack;
};
static inline float cubeImpact(const Env& s) {
  // A distinct second zoom can start before the regular BPM gate reopens.
  const float kick=s.hit*(.48f+.52f*s.zoomPeak);
  return sat(highOf(highOf(kick,s.zoom),rollPulse(s,167.f)));
}
static void cubePose(CubeMesh& mesh,const Env& s,uint8_t id,int w,int h,bool inside) {
  const float unit=float(w<h?w:h)/30.f;
  const float attack=cubeImpact(s);
  // A small quiet square can open partway to sustained melody before
  // the first drum. When the groove is present, preserve the volume.
  const float phrase=smooth((s.music.note+.65f*s.music.voice-.37f)*2.1f);
  const float body=highOf(s.depth,s.music.dimensional);
  const float depth=inside?1.f:smooth((highOf(body,.56f*phrase)-.015f)*1.08f);
  const float inner=inside?0.f:smooth(s.innerLight*(1.f/255.f))*smooth((depth-.72f)*3.58f);
  const float opening=smooth((s.music.voice*.83f+.64f*s.music.note+.15f*s.chord-.33f)*2.06f);
  const float twist=inside?0.f:depth*opening*(1.f-.86f*inner)*
                 (.305f*quickSine(s.travel)+.055f*quickSine(s.voxPhase));
  mesh.unit=unit; mesh.depth=depth; mesh.twist=twist; mesh.inner=inner; mesh.attack=attack;
  // Pitch and yaw pull away from the screen diagonal when the core is
  // visible. This keeps the near corner clear of the smaller wireframe.
  const float sway=quickSine(1.43f*s.phase+.22f);
  const float nod=quickCosine(.87f*s.phase+.50f);
  const float a=inside ? .61f-.19f*nod :
                depth*((.72f+.29f*sway)*(1.f-.78f*inner)+.136f*inner);
  const float b=inside ? .44f+.09f*sway :
                depth*((.46f+.10f*s.music.note+.14f*nod)*(1.f-.71f*inner)+.069f*inner);
  const float roll=inside ? -.38f*s.phase+.23f*quickSine(s.travel) :
                .56f*s.phase+.12f*quickSine(s.travel)+.16f*(s.music.voice-s.music.body);
  const float ca=quickCosine(a),sa=quickSine(a),cb=quickCosine(b),sb=quickSine(b);
  const float cr=quickCosine(roll),sr=quickSine(roll);
  const float ct=quickCosine(twist),st=quickSine(twist);
  const float chroma=colourControl(id)/255.f;
  const float baseHue=135.f+40.743665f*(s.hue+chroma*(.35f*s.chord+.47f*s.mid-.21f*s.bass));
  const float camera=(inside?8.6f:7.45f-1.10f*attack);
  const float cxView=camera*sa*cb,cyView=camera*sb,czView=camera*ca*cb;
  mesh.facing[0]=smooth((cxView-1.f)*.69f);
  mesh.facing[1]=smooth((cyView-1.f)*.69f);
  mesh.facing[2]=smooth((czView-depth)*.69f);
  const Grade63 grade(s,.79f);
  float limit=1.f;
  for(unsigned i=0;i<8;i++) {
    const float x=i&1u?1.f:-1.f, y=i&2u?1.f:-1.f, sign=i&4u?1.f:-1.f;
    const float xx=ct*x-st*sign*y, yy=ct*y+st*sign*x;
    const float zz=sign*depth;
    const float rx=xx*ca-zz*sa, rz=xx*sa+zz*ca;
    const float ry=yy*cb-rz*sb, tz=yy*sb+rz*cb;
    const float q=camera/(camera-tz);
    const float px=(cr*rx-sr*ry)*q,py=(sr*rx+cr*ry)*q;
    const float hue=inside ? baseHue+101.f+6.f*x-9.f*y-7.f*zz :
                    baseHue+8.f*x+5.f*y-19.f*zz+14.f*s.music.voice*quickSine(s.travel+y);
    Ink color;
    if(id==mode4D) {
      const uint32_t c=SEGMENT.color_from_palette(uint8_t(int(hue)),false,false,0);
      color={((c>>16)&255u)/255.f,((c>>8)&255u)/255.f,(c&255u)/255.f};
    } else {
      color=mixInk({.045f,.84f,1.f},{1.f,.04f,.46f},.5f+.5f*quickSine(hue*(tau/256.f)));
    }
    if(grade.amount || grade.gain!=256) {
      const uint32_t pure=(uint32_t(255.f*sat(color.r)+.5f)<<16)|
                          (uint32_t(255.f*sat(color.g)+.5f)<<8)|uint32_t(255.f*sat(color.b)+.5f);
      const uint32_t c=grade.mapRGB(pure);
      color=Ink{float((c>>16)&255u)/255.f,float((c>>8)&255u)/255.f,float(c&255u)/255.f};
    }
    mesh.points[i]={px,py,tz,color};
    limit=highOf(limit,highOf(fabsf(px),fabsf(py)));
  }
  const float cx=.50f*(w-1),cy=.50f*(h-1)-1.2f*s.harmony.lift*unit;
  const float margin=highOf(.6f,(2.50f-1.00f*attack)*unit);
  const float room=highOf(.18f,unit*15.f-margin);
  const float desired=unit*(5.25f+depth*(1.38f+1.66f*inner)+attack*1.52f);
  const float size=inside ? (2.79f+.28f*s.music.low+.42f*attack)*unit :
                  lowOf(desired,room/limit);
  for(CubePoint& p:mesh.points) {p.x=cx+p.x*size; p.y=cy+p.y*size;}
}
static void projectCube(CubeMesh& mesh,const Env& s,uint8_t id,int w,int h) {
  cubePose(mesh,s,id,w,h,false);
}
// 30 x 30 fast path. Reuse an optional per-segment workspace, never
// a global framebuffer. In a normal scene only the independent pixels
// are written here. During a crossfade the whole surface is available.
// Larger matrices or low-memory segments use the regular XY primitives.
struct Pixel63 {
  uint8_t r,g,b;
  inline operator uint32_t() const { return (uint32_t(r)<<16)|(uint32_t(g)<<8)|b; }
  inline Pixel63& operator=(uint32_t c) {
    r=uint8_t(c>>16); g=uint8_t(c>>8); b=uint8_t(c);return *this;
  }
};
static_assert(sizeof(Pixel63)==3,"RGB canvas");
struct Surface {
  Pixel63* pixels;
  inline uint32_t read(int x,int y) const {
    return pixels ? pixels[30*y+x] : SEGMENT.getPixelColorXY(x,y);
  }
  inline __attribute__((always_inline)) void put(int x,int y,uint32_t c) const {
    if(pixels) pixels[30*y+x]=c;
    else SEGMENT.setPixelColorXY(x,y,c);
  }
  inline void erase() const {
    if(pixels) memset(pixels,0,900*sizeof(Pixel63));
    else SEGMENT.fill(BLACK);
  }
};
static inline void cubePixel(Surface surface,int x,int y,Ink c) {
    const uint32_t old=surface.read(x,y);
    const uint32_t red=uint32_t(sat(c.r)*255.f+.5f);
    const uint32_t green=uint32_t(sat(c.g)*255.f+.5f);
    const uint32_t blue=uint32_t(sat(c.b)*255.f+.5f);
    const uint32_t r0=(old>>16)&255u,g0=(old>>8)&255u,b0=old&255u;
    const uint32_t rgb=((red>r0?red:r0)<<16)|((green>g0?green:g0)<<8)|(blue>b0?blue:b0);
    if(rgb!=old) surface.put(x,y,rgb);
}
// Use the same segment canvas as the other effects. The inner outline
// has a narrow stroke and the outer one keeps a broader, softer glow.
static void cubeLines(const CubeMesh& mesh,const Env& s,float gain,bool inside,Surface surface) {
  const int w=SEG_W,h=SEG_H;
  const float d=mesh.depth,unit=highOf(.75f,mesh.unit);
  const float attack=mesh.attack;
  const float aura=(inside?.21f:.33f+.14f*s.bass+.14f*s.sheen+.13f*attack)+.22f*s.harmony.glow;
  const float shine=sat(.47f*s.treble+.95f*s.spark+.48f*s.music.air+.23f*s.music.note);
  const float core=(inside?1.00f+.11f*attack:1.10f+.095f*s.weight+.145f*attack)*unit;
  const float coreInv=1.f/(core*core), unitInv=1.f/(unit*unit);
  const float radius=unit*(inside?1.99f:3.03f);
  const float reach2=radius*radius;
  const Ink white={.85f,.95f,1.f};
  const Ink gold={1.f,.50f,.15f};
  const float rear=inside?.09f:.103f-.076f*mesh.inner;
  const float trail=(s.strokeAge<235u && s.pulse[0].level>0.f)?float(s.strokeAge)*(1.f/235.f):-1.f;
  const float clang=inside?0.f:sat(.97f*s.snap+.28f*s.spark);
  // The only legal edges differ in one of x,y,z (twelve per cube).
  for(int i=0;i<8;i++) {
    const CubePoint& p=mesh.points[i];
    for(int ax=0;ax<3;ax++) {
      const int bit=1<<ax;
      if((i&bit) || (d<=.002f && (ax==2 || !(i&4)))) continue;
      const CubePoint& q=mesh.points[i|bit];
      float face=0.f;
      if(ax!=0 && (i&1)) face=mesh.facing[0];
      if(ax!=1 && (i&2)) face=highOf(face,mesh.facing[1]);
      if(ax!=2 && (i&4)) face=highOf(face,mesh.facing[2]);
      const float emerge=(ax<2 && (i&4))?1.f:smooth(d*3.4f);
      const float strength=gain*emerge*(rear+(1.f-rear)*face);
      if(strength<.001f) continue;
      const float dx=q.x-p.x,dy=q.y-p.y;
      const float len2=dx*dx+dy*dy;
      if(len2<.0001f) continue;
      const float inv=1.f/len2;
      const bool vertical=fabsf(dy)>fabsf(dx);
      const float u0=vertical?p.y:p.x,v0=vertical?p.x:p.y;
      const float du=vertical?dy:dx,dv=vertical?dx:dy;
      const int us=vertical?h:w,vs=vertical?w:h;
      const int lo=int(highOf(0.f,ceilf(lowOf(u0,u0+du)-radius)));
      const int hi=int(lowOf(float(us-1),floorf(highOf(u0,u0+du)+radius)));
      const float shortRadius=radius*sqrtf(len2)/fabsf(du);
      const float invDu=1.f/du;
      const float sweep=.5f+.5f*quickSine(s.voxPhase+.81f*i+1.15f*ax);
      const float silver=(inside?.10f:.18f)+.12f*attack;
      const float gleam=sat(s.lead+.60f*s.music.voice)*.51f;
      const float slide=ax==2 && !inside ? trail:-1.f;
      const float heat=clang*(ax==2?.61f:.12f);
      for(int u=lo;u<=hi;u++) {
        const float rel=u-u0;
        const float mid=v0+dv*sat(rel*invDu);
        const int from=int(highOf(0.f,ceilf(mid-shortRadius)));
        const int to=int(lowOf(float(vs-1),floorf(mid+shortRadius)));
        for(int v=from;v<=to;v++) {
          const float t=sat((rel*du+(v-v0)*dv)*inv);
          const float a=rel-t*du,b=v-v0-t*dv;
          const float r2=a*a+b*b;
          if(r2>reach2) continue;
          const float r=r2*unitInv;
          const float body=sat(1.f-r2*coreInv);
          const float tail=sat(1.f-r*(inside?.25f:.11f));
          const float glow=aura*.62f*tail*tail;
          const float level=strength*(.94f+.12f*(p.z+(q.z-p.z)*t));
          const float tip=smooth((fabsf(t-.5f)-.36f)*7.15f);
          const float surge=slide<0.f?0.f:ridge(t-slide,.26f);
          const float line=sat(1.f-r*1.41f);
          const Ink color=mixInk(p.ink,q.ink,t)+gold*heat;
          const Ink ink=color*(1.13f*body*body+glow)+
                         white*(line*(silver+gleam*ridge(t-sweep,.195f))+
                                body*(tip*(.08f+.73f*shine)+.81f*surge));
          cubePixel(surface,vertical?v:u,vertical?u:v,ink*level);
        }
      }
    }
  }
}
// A fast second hit sends one illuminated square through the solid.
// These four vertices always sit on the four existing depth edges.
static void echoSquare(const CubeMesh& m,const Env& s,float gain,Surface surface) {
  if(!s.tandem || !s.repeatHit || s.strokeAge>=205u || m.depth<.55f) return;
  const float t=.09f+.89f*float(s.strokeAge)*(1.f/205.f);
  const float level=gain*(1.f-smooth((t-.53f)*2.3f))*(1.f-m.inner)*
                    (.66f+.32f*s.pulse[0].level);
  if(level<.024f) return;
  const float width=highOf(.77f,m.unit*.94f);
  const float inv=1.f/(width*width);
  for(unsigned i=0;i<4;i++) {
    const unsigned j=i^((i==0 || i==3)?1u:2u);
    const auto& a=m.points[i];const auto& b=m.points[i+4];
    const auto& c=m.points[j];const auto& d=m.points[j+4];
    const float x=a.x+(b.x-a.x)*t,y=a.y+(b.y-a.y)*t;
    const float dx=c.x+(d.x-c.x)*t-x,dy=c.y+(d.y-c.y)*t-y;
    const int steps=1+int(highOf(fabsf(dx),fabsf(dy))*1.45f);
    const float step=1.f/steps;
    const Ink color=mixInk(mixInk(a.ink,b.ink,t),{.77f,.97f,1.f},.53f)*level;
    for(int k=0;k<=steps;k++) {
      const float xx=x+dx*(step*k),yy=y+dy*(step*k);
      for(int iy=int(ceilf(yy-width));iy<=int(yy+width);iy++) {
        if(unsigned(iy)>=unsigned(SEG_H)) continue;
        for(int ix=int(ceilf(xx-width));ix<=int(xx+width);ix++) {
          if(unsigned(ix)>=unsigned(SEG_W)) continue;
          const float w=1.f-((xx-ix)*(xx-ix)+(yy-iy)*(yy-iy))*inv;
          if(w>.01f) cubePixel(surface,ix,iy,color*w);
        }
      }
    }
  }
}
static void draw4D(const Env& s,uint8_t id,float opacity,const Colour& light,Surface surface=Surface{nullptr}) {
  CubeMesh mesh; projectCube(mesh,s,id,SEG_W,SEG_H);
  const float gain=opacity*light.gain;
  if(mesh.inner>.045f && SEG_W>=18 && SEG_H>=18) {
    CubeMesh little;cubePose(little,s,id,SEG_W,SEG_H,true);
    cubeLines(little,s,gain*(.85f+.12f*s.music.low)*mesh.inner,true,surface);
  }
  echoSquare(mesh,s,gain,surface);
  cubeLines(mesh,s,gain,false,surface);
}
// Two helices, evaluated on 41 transverse sections of the 30-pixel grid.
// 984 bytes of scratch, local to the current frame. No per-pixel sines,
// cosines, roots or divisions. Interpolate the centre and width of each
// strand so the bend remains smooth at oblique angles.
struct RibbonSection {
  int16_t centre[2];
  uint16_t normal[2];
  uint8_t width[2], body[2], soft[2], face[2], fade[2];
  uint8_t shade, seam, pulse, thread, clap;
};
struct Ribbons {
  RibbonSection table[41];
  int haloQ,crestQ;
  static inline uint8_t byteLevel(float a) { return uint8_t(255.f*sat(a)+.5f); }
  void prepare(const Frame& p,const Wave* waves) {
    // Split the two strands and boost the travelling wave on its way out.
    // Keep this in the 41-row table, outside the integer pixel loop.
    const float amplitude=4.93f+2.48f*p.zoom+1.38f*p.note+.65f*p.low+1.06f*p.warp;
    crestQ=int((amplitude+1.6f)*256.f+.5f);
    haloQ=int((.16f+.24f*p.halo)*256.f+.5f);
    const float k=.247f+.040f*p.breath+.021f*p.colour;
    const float bow=1.11f+.83f*p.note+1.71f*p.voice;
    const float csStep=cosf(k),snStep=sinf(k);
    const float first=p.phase-20.f*k;
    float sn=sinf(first),cs=cosf(first);
    const float angle=-3.14f+.57f*p.beamY;
    float ax=sinf(angle),ay=cosf(angle);
    const float ac=cosf(.157f),as=sinf(.157f);
    for(int j=0;j<=40;++j) {
      RibbonSection& row=table[j];
      const float u=float(j-20);
      float pulse=0.f;
      for(int i=0;i<2;++i) {
        const Wave& w=waves[i];
        if(w.level<=0.f) continue;
        const float delta=fabsf(u)-(w.radius-4.23f)*1.44f;
        pulse+=w.level*(ridge(delta,2.38f)+.36f*ridge(delta+2.25f,3.8f));
      }
      const float thread=p.voice*ridge(u-12.6f*p.ly,3.55f)+.52f*p.note*ridge(u+11.5f*p.ly,3.8f);
      const float halfWidth=1.26f+.41f*p.thick+.20f*pulse+.24f*thread;
      const float glint=sat((.5f+.5f*(cs*p.lx+sn*p.ly))*(.34f+1.4f*p.lead));
      row.shade=byteLevel(.5f+.4f*sn*p.lx+.24f*cs*p.ly+.14f*p.colour);
      row.seam=byteLevel(.26f+.52f*glint);
      row.thread=byteLevel((ridge(sn,.46f)*.95f*p.glint+.91f*thread)/2.5f);
      row.clap=byteLevel(.95f*p.snap*ridge(cs,.59f));
      row.pulse=byteLevel((pulse/2.8f)*(1.f+.70f*p.warp));
      for(unsigned i=0;i<2;++i) {
        const float sign=i ? -1.f : 1.f;
        const float pos=bow*ax+sign*amplitude*sn;
        const float slope=.157f*bow*ay+sign*amplitude*k*cs;
        const float z=.5f+.5f*sign*cs;
        const float width=halfWidth*(.83f+.29f*z);
        row.centre[i]=int16_t(pos*1024.f);
        row.normal[i]=uint16_t(16384.f/sqrtf(1.f+slope*slope)+.5f);
        row.width[i]=byteLevel(width*.32f);
        row.body[i]=byteLevel(1.f/width);
        row.soft[i]=byteLevel(2.6f/(width+1.79f));
        row.face[i]=byteLevel(.50f+.48f*z);
        row.fade[i]=byteLevel(1.f-.96f*smooth((.5f-z)*3.f)*ridge(sn,.62f));
      }
      const float nextSn=sn*csStep+cs*snStep, nextAx=ax*ac+ay*as;
      cs=cs*csStep-sn*snStep; sn=nextSn;
      ay=ay*ac-ax*as; ax=nextAx;
    }
  }
  // Integer interpolation on the 30x30 grid. Positions use Q10. Widths
  // and lighting are Q8, with signed intermediate values for the halo.
  static inline __attribute__((always_inline)) int cross(int x,int y,int t) { return x+(((y-x)*t+128)>>8); }
  static inline __attribute__((always_inline)) int bump(int q) {
    if(q<=-256 || q>=256) return 0;
    const int v=256-((q*q+128)>>8);
    return (v*v+128)>>8;
  }
  inline Ink sampleQ(int u,int v,int r2) const {
    // Radial clipping uses Q6 coordinates. Interpolation uses Q8 fractions.
    if(r2>=1613916 || u < -20070 || u>20070 || v< -14234 || v>14234) return Ink{};
    const int k=(u+20480)>>2;
    const RibbonSection& a=table[k>>8];
    const RibbonSection& b=table[(k>>8)+1];
    const int f=k&255;
    const int da=v-cross(a.centre[0],b.centre[0],f);
    const int db=v-cross(a.centre[1],b.centre[1],f);
    const int d0=(da*cross(a.normal[0],b.normal[0],f))>>16;
    const int d1=(db*cross(a.normal[1],b.normal[1],f))>>16;
    if((d0<-1255 || d0>1255) && (d1<-1255 || d1>1255)) return Ink{};
    const int width0=(cross(a.width[0],b.width[0],f)*803+128)>>8;
    const int width1=(cross(a.width[1],b.width[1],f)*803+128)>>8;
    const bool show0=d0>=-width0-459 && d0<=width0+459;
    const bool show1=d1>=-width1-459 && d1<=width1+459;
    if(!show0 && !show1 && !(a.clap || b.clap)) return Ink{};
    const int shade=cross(a.shade,b.shade,f);
    const int pulse=(cross(a.pulse,b.pulse,f)*720)>>8;
    const int thread=(cross(a.thread,b.thread,f)*643)>>8;
    const int seam=cross(a.seam,b.seam,f);
    int red=0,green=0,blue=0;
    for(int i=0;i<2;++i) {
      if(i ? !show1 : !show0) continue;
      const int d=i?d1:d0;
      const int width=i?width1:width0;
      const int soft=bump((d*cross(a.soft[i],b.soft[i],f)*99)>>16);
      const int body=bump((d*cross(a.body[i],b.body[i],f))>>8);
      const int face=cross(a.face[i],b.face[i],f);
      const int fade=cross(a.fade[i],b.fade[i],f);
      const int edge=bump((d*337+width*357)>>8);
      const int line=bump((d*328-width*128)>>8);
      const int ink=(((body*256+haloQ*soft+54*edge)*face>>8)*fade+32768)>>16;
      const int glow=((((line*face*seam+pulse*(223*body+82*soft))>>8)+body*thread)*fade+32768)>>16;
      if(i) {
        red+=256*(ink+glow);
        green+=(6+((137*shade)>>8))*ink+220*glow;
        blue+=(77-((67*shade)>>8))*ink+146*glow;
      } else {
        red+=(44-((41*shade)>>8))*ink+197*glow;
        green+=(18+((234*shade)>>8))*ink+248*glow;
        blue+=(256-((54*shade)>>8))*ink+256*glow;
      }
    }
    if(a.clap || b.clap) {
      const int distance=da+db;
      const int delta=((distance<0?-distance:distance)>>3)-crestQ;
      const int crest=bump((delta*179)>>8)*cross(a.clap,b.clap,f);
      red+=crest; green+=(crest*220)>>8; blue+=(crest*146)>>8;
    }
    if(!(red|green|blue)) return Ink{};
    float gain=1.f/65536.f;
    if(r2>757596) {
      const float q=(r2-757596)*(1.f/856320.f);
      gain*=1.f-smooth(q*(1.19f-.19f*q));
    }
    return {gain*red,gain*green,gain*blue};
  }
};
// Hipnoza. Two interlocking spiral colours with an opening iris. All
// angular harmonics repeat at 90 degrees, so one quadrant suffices.
static inline Ink hypnosis(float r,float angle,const Frame& p,const Env& s) {
  const float d=r-p.pupil;
  if(d< -1.32f || r>=20.5f) return Ink{};
  const float curl=waveSin(r*.109f-p.warp+.12f*p.note);
  const float sweep=angle-p.spin;
  const float phase=sweep+d*(p.bend*p.wind)+(.058f+.095f*p.voice)*curl;
  const float lock=waveSin(phase);
  const float edge=waveSin(phase+.25f);
  const float trace=waveSin(sweep*2.f+.057f*r-p.warp);
  const float shift=waveSin(.052f*r-.16f*trace+.25f*p.colour+p.warp);
  const float open=smooth((d+.65f)*.61f);
  const float thin=.40f+.16f*p.body+.13f*p.low;
  const float path=lock+.20f*trace*p.note;
  const float dark=sat(1.f-fabsf(path)*(.88f-.16f*p.halo));
  const float band=ridge(path,thin);
  const float glint=ridge(path+.31f,.23f);
  const float strand=sat(.5f+.60f*edge);
  const Ink acid=mixInk({.007f,.93f,.81f},{.43f,.013f,1.f},.5f+.45f*shift);
  const Ink hot=mixInk({1.f,.019f,.42f},{1.f,.59f,.025f},sat(.37f+.54f*curl+.26f*p.note));
  const Ink hue=mixInk(hot,acid,strand);
  const Ink ice={.63f,.99f,1.f},lime={.55f,1.f,.07f};
  Ink ink=hue*(.86f*band+(.24f+.14f*p.halo)*dark*dark);
  ink=ink+mixInk(lime,ice,strand)*(glint*(.16f+.64f*p.glint)*(.56f+.43f*trace));
  const float node=waveSin(.13f*r-.18f*edge-p.warp);
  ink=ink+mixInk(hot,acid,1.f-strand)*(ridge(path-.72f,.24f)*(.23f+.45f*p.lead)*(.56f+.44f*node));
  const Wave& w=s.pulse[0];
  if(w.level>0.f) {
    const float flash=ridge(r-w.radius+.53f*trace,1.43f)*w.level;
    ink=ink+(hue*.56f+ice*.24f)*((.40f+.60f*dark)*flash);
  }
  ink=ink+lime*(p.snap*ridge(trace-.88f,.40f)*ridge(r-11.2f,2.4f));
  const float iris=ridge(d,.86f+.28f*p.low);
  const Ink lip=mixInk(ice,hot,.5f+.43f*trace);
  const float mask=1.f-smooth((r-13.25f)*.138f);
  return (ink*open+lip*(iris*(.56f+.22f*p.air+.56f*p.hit)+.14f*ridge(d,1.75f)))*mask;
}
static inline Ink sampleMode(uint8_t id,float x,float y,float r,const Frame &p,const Env& s) {
  switch(id) {
    case 0: return mandala(x,y,r,p);
    case 1: return rings(x,y,p);
    case 2: return lotus(x,y,r,p);
    case 3: return plasma(x,y,r,p);
    case 4: return speaker(x,y,r,p);
    case modeHypno: return hypnosis(r,polar(x,y),p,s);
    default: return Ink{}; // wireframe drawn after the background
  }
}
// Keep the temporary strip out of the stack frame used by the 3D renderer.
static void __attribute__((noinline)) drawRibbons(const Env& s,const Frame& p,const Frame& other,
                                                 uint8_t second,const Colour& light,float opacity,Surface surface) {
  const Grade63 filter(s);
  Ribbons ribbons;
  ribbons.prepare(p,s.pulse);
  const int w=SEG_W,h=SEG_H;
  const float unit=30.f/float(w<h?w:h);
  const float ca=unit*p.ca, sa=unit*p.sa;
  const float x0=-(w-1)*.5f,y0=-(h-1)*.5f;
  const bool layer=opacity<1.f && second!=mode4D && second!=modeAurora && second!=modeStorm && second!=modeDisco;
  for(int j=0;j<h;++j) {
    const float y=y0+j;
    // Start each scanline in rotated space. No per-pixel trigonometry.
    int u=int((ca*x0+sa*y)*1024.f),v=int((ca*y-sa*x0)*1024.f);
    const int du=int(ca*1024.f+(ca>=0.f?.5f:-.5f));
    const int dv=int(sa*1024.f+(sa>=0.f?.5f:-.5f));
    for(int i=0;i<w;++i,u+=du,v-=dv) {
      const bool far=u < -20480 || u>20480 || v < -15360 || v>15360;
      const int a=far?0:u>>4,b=far?0:v>>4;
      Ink c=far?Ink{}:ribbons.sampleQ(u,v,a*a+b*b);
      if(layer) {
        const float px=(x0+i)*unit,py=y*unit;
        const Ink base=sampleMode(second,px,py,sqrtf(px*px+py*py),other,s);
        c=mixInk(base,c,opacity);
      } else if(opacity<1.f) c=c*opacity;
      surface.put(i,j,(c.r+c.g+c.b)>0.f?filter.mapRGB(light.pixel(c)):0u);
    }
  }
}
// Find the dominant colour of the CURRENT frame. For symmetric images
// repeat each vote by its exact multiplicity, including the neutral case.
static uint32_t dominantColour(int w,int h,const Pixel63* pixels,unsigned copies) {
  struct Bin { uint32_t weight, r, g, b; };
  Bin bins[12]={};
  const int dx=(w+31)/32,dy=(h+31)/32;
  for(int y=0;y<h;y+=dy) for(int x=0;x<w;x+=dx) {
    const uint32_t c=pixels?pixels[y*w+x]:SEGMENT.getPixelColorXY(x,y);
    if(!c) continue;
    const int r=(c>>16)&255u, g=(c>>8)&255u, b=c&255u;
    const int rgHi=r>g?r:g,rgLo=r<g?r:g;
    const int hi=rgHi>b?rgHi:b,lo=rgLo<b?rgLo:b;
    const int range=hi-lo;
    if(hi<10 || range<5 || range*6<hi) continue;
    const int hue=hi==r ? g-b : (hi==g ? 2*range+b-r : 4*range+r-g);
    const int slot=((4*hue+25*range)/(2*range))%12;
    Bin& bin=bins[slot];
    const unsigned weight=unsigned(range)*copies;
    bin.weight+=weight;
    bin.r+=r*weight; bin.g+=g*weight; bin.b+=b*weight;
  }
  unsigned winner=0,best=0;
  for(unsigned i=0;i<12;++i) {
    const unsigned score=3u*bins[i].weight+bins[(i+11)%12].weight+bins[(i+1)%12].weight;
    if(score>best) { best=score; winner=i; }
  }
  const Bin& k=bins[winner];
  const uint32_t peak=k.r>k.g ? (k.r>k.b?k.r:k.b) : (k.g>k.b?k.g:k.b);
  if(!peak) return 0u;
  const float scale=255.f/float(peak);
  return (uint32_t(k.r*scale+.5f)<<16)|(uint32_t(k.g*scale+.5f)<<8)|uint32_t(k.b*scale+.5f);
}
struct KickColour {
  float mix,red,green,blue,gain;
  bool sharp;
  void prepare(Env& s,int w,int h,const Pixel63* pixels,unsigned copies) {
    if(s.last==s.lastHit) s.kickRGB=dominantColour(w,h,pixels,copies);
    sharp=s.strobePower!=0;
    if(sharp) {
      // Light existing contours as well as the separate side battens.
      gain=s.strobePower*(1.f/255.f);
      mix=red=green=blue=0.f;
      return;
    }
    mix=s.kickRGB ? .68f : 0.f;
    red=((s.kickRGB>>16)&255u)*(mix/255.f);
    green=((s.kickRGB>>8)&255u)*(mix/255.f);
    blue=(s.kickRGB&255u)*(mix/255.f);
    const float lift=opening30(s.music.stage);
    gain=accentAmount(s)*s.flash*(.68f+.16f*s.zoomPeak+.16f*lift);
  }
  inline uint32_t apply(uint32_t rgb) const {
    if(!rgb) return 0;
    const int r=(rgb>>16)&255u,g=(rgb>>8)&255u,b=rgb&255u;
    const int peak=r>g ? (r>b?r:b) : (g>b?g:b);
    if(sharp) {
      if(peak<=42) return rgb;
      const float foil=gain*smooth((peak-42)*(1.f/78.f));
      const uint32_t rr=r+uint32_t((255-r)*(.88f*foil)+.5f);
      const uint32_t gg=g+uint32_t((255-g)*(.96f*foil)+.5f);
      const uint32_t bb=b+uint32_t((255-b)*foil+.5f);
      return (rgb&0xff000000u)|(rr<<16)|(gg<<8)|bb;
    }
    if(!peak || peak==255) return rgb;
    const float lift=gain*(255-peak)*sat(float(peak)*(1.f/62.f));
    const float native=1.f+(1.f-mix)*lift/float(peak);
    const uint32_t out=(uint32_t(r*native+red*lift+.5f)<<16)
                      |(uint32_t(g*native+green*lift+.5f)<<8)
                      | uint32_t(b*native+blue*lift+.5f);
    return (rgb&0xff000000u)|out;
  }
};
static void kickLight(Env& s) {
  if(s.flash<=0.f && !s.strobePower) return;
  const int w=SEG_W,h=SEG_H;
  KickColour kick;
  kick.prepare(s,w,h,nullptr,1);
  for(int y=0;y<h;++y) for(int x=0;x<w;++x) {
    const uint32_t c=SEGMENT.getPixelColorXY(x,y);
    const uint32_t out=kick.apply(c);
    if(out!=c) SEGMENT.setPixelColorXY(x,y,out);
  }
}
// On the target panel the pulse and symmetry are applied BEFORE the single
// write to WLED. No repeated XY lookups or readback during the kick.
static void finishGrid(Env& s,Pixel63* pixels,unsigned copies) {
  const int w=copies==4 ? 15 : 30,h=copies==1?30:15;
  if(s.flash>0.f || s.strobePower) {
    KickColour kick;
    kick.prepare(s,w,h,pixels,copies);
    for(int k=0;k<w*h;k++) pixels[k]=kick.apply(pixels[k]);
  }
  for(int y=0;y<h;y++) for(int x=0;x<w;x++) {
    const uint32_t c=pixels[y*w+x];
    SEGMENT.setPixelColorXY(x,y,c);
    if(copies>1) SEGMENT.setPixelColorXY(29-x,29-y,c);
    if(copies==4) {
      SEGMENT.setPixelColorXY(29-y,x,c);
      SEGMENT.setPixelColorXY(y,29-x,c);
    }
  }
}
// Aurora. Two curtains above a dark, broken reflection. All positions are
// derived from sound; there is no timed palette, playlist or flash clock.
static void drawAurora(const Env& s,float opacity) {
  const Grade63 filter(s);
  const Expression& e=s.music;
  const int w=SEG_W,h=SEG_H;
  const float dx=30.f/w,dy=30.f/h;
  const float t=e.drift, warm=e.warm;
  // A soft colour wave spreads from the middle of the curtain and is
  // reflected in the lake. Only one sample per column, no white flash.
  const float roll=rollPulse(s,246.f);
  const float rippleX=1.4f+.077f*s.strokeAge;
  const Ink rippleInk=mixInk({1.f,.085f,.54f},{.025f,.97f,.92f},warm);
  const float dusk=19.73f+.64f*e.swell;
  const float centre=13.0f+5.25f*sinf(t)+3.6f*warm;
  const float lift=1.94f*e.swell+1.24f*warm+3.16f*s.harmony.lift;
  const float glow=SEGMENT.check3 ? e.bloom : 0.f;
  const float gain=opacity*s.visible*(.57f+.43f*house30(s))*(.28f+.40f*e.swell+.075f*warm+.095f*glow);
  const Ink back=mixInk({.22f,.033f,.91f},{.99f,.056f,.55f},warm);
  const Ink front=mixInk({.015f,.37f,1.f},{.015f,1.f,.47f},smooth((warm-.05f)*1.80f));
  const Ink amber=mixInk({.075f,1.f,.81f},{1.f,.38f,.085f},smooth((warm-.205f)*1.95f));
  const Ink silver={.63f,.91f,1.f};
  const Ink starLight={.54f,.79f,1.f};
  const Ink night={.001f,.003f,.019f};
  const Ink skyGlow={.022f,.033f,.19f};
  const float sparkle=.68f+.32f*e.air+.17f*e.voice;
  // Only 30 columns need trigonometry on the target panel.
  for(int ix=0;ix<w;ix++) {
    const float x=(ix+.5f)*dx;
    const float fold=sinf(.26f*x+t+.32f*warm);
    const float ripple=cosf(.48f*x-2.f*t+.63f*fold);
    const float sweep=roll>0.f ? roll*ridge(fabsf(x-15.f)-rippleX,6.65f) : 0.f;
    const float crown=12.52f+2.99f*fold+1.24f*ripple-lift+.61f*sinf(.72f*x-t+fold)-.91f*sweep;
    const float farLine=8.24f+2.36f*cosf(.29f*x-t+.58f*fold)+.84f*fold-.82f*lift;
    const float filament=.5f+.5f*cosf(1.69f*x+1.54f*fold+2.f*t);
    const float stria=.16f+.28f*filament+.56f*filament*filament;
    const float window=ridge(x-centre,7.92f+2.1f*e.swell);
    const float gleam=sat((window*1.04f+.32f*glow)*(.74f+.54f*warm));
    const float height=4.62f+3.45f*e.swell+1.90f*filament+.72f*e.voice+2.35f*s.harmony.glow;
    const float width=1.24f+.37f*e.swell;
    const float edge=.55f+.45f*ridge(x-15.f,17.f);
    const Ink curtain=mixInk(mixInk(front,amber,gleam),rippleInk,.72f*sweep);
    const Ink rim=curtain+silver*(.12f+.21f*gleam+.23f*glow);
    const float wave=sinf(.71f*x+2.f*t);
    const float band=.5f+.5f*wave;
    // A sparse fixed sky. Musical detail varies its light, never its position.
    float stars=0.f,sy=0.f;
    const int column=int(x);
    if(column==3 || column==9 || column==16 || column==22 || column==27) {
      sy=column==3 ? 5.5f : (column==9 ? 2.5f : (column==16 ? 4.5f : (column==22 ? 1.5f:6.5f)));
      stars=sparkle*(.4f+.60f*filament);
    }
    const float glade=ridge(x-centre,5.34f+e.swell);
    const Ink duskLight=amber*(.12f+.64f*glade+.35f*glow*window);
    for(int iy=0;iy<h;iy++) {
      const float y=(iy+.5f)*dy;
      const float water=y-dusk;
      Ink c{};
      if(water<1.10f) {
        const float v=crown-y,u=farLine-y;
        const float trail=ridge(v-height*.32f,height)*smooth((v+1.1f)*.41f);
        const float veil=ridge(u-1.6f,6.f);
        c=night+skyGlow*(.47f*ridge(v,8.f)+.32f*veil);
        c=c+back*((.59f*ridge(u,1.46f)+.34f*veil*stria)*edge);
        c=c+curtain*(edge*(.95f*stria*trail+.22f*ridge(v,3.46f)));
        c=c+rim*(edge*(.86f+.30f*stria)*ridge(v,width));
        c=c+starLight*(stars*ridge(y-sy,.99f));
        c=c+duskLight*(.34f*ridge(water,3.35f)+.71f*ridge(water,.97f));
      }
      if(water>-.36f) {
        const float fall=sat(1.f-water*.083f);
        const float shift=wave*(.46f+.095f*water)+.34f*e.low;
        const float v=crown-dusk+water*1.69f+shift;
        const float u=farLine-dusk+water*1.76f-shift;
        const float streak=(int(y)&1) ? .13f+.27f*band : .80f+.20f*band;
        const Ink reflected=night*.34f+(back*(.43f*ridge(u,2.95f))+
            curtain*(.79f*ridge(v,2.37f)+.21f*ridge(v,5.28f))+
            duskLight*(.64f+1.15f*ridge(water,2.84f)))*(fall*streak);
        c=mixInk(c,reflected,smooth((water+.36f)/1.46f));
      }
      uint32_t other=0;
      if(opacity<1.f) other=SEGMENT.getPixelColorXY(ix,iy);
      const unsigned r=unsigned(c.r*(255.f*gain)+.5f);
      const unsigned g=unsigned(c.g*(255.f*gain)+.5f);
      const unsigned b=unsigned(c.b*(255.f*gain)+.5f);
      uint32_t own=filter.mapRGB(((r<255?r:255)<<16)|((g<255?g:255)<<8)|(b<255?b:255));
      if(other)own=addLight63(own,other);
      SEGMENT.setPixelColorXY(ix,iy,own);
    }
  }
}
// Magnetic storm. A kick cuts the aurora open, exposes a fork of lightning
// and launches a single expanding ellipse across the water. Geometry is
// in panel units. The attack timestamp holds the same path for its full tail.
static void __attribute__((noinline)) drawStorm(const Env& s,float opacity) {
  const Grade63 filter(s);
  const Expression& e=s.music;
  const int w=SEG_W,h=SEG_H;
  const float dx=30.f/w,dy=30.f/h;
  const float t=e.drift, spin=s.phase, song=s.travel;
  const float warmth=smooth((e.warm-.24f)*1.80f);
  const float heat=sat(.28f+.40f*quickSine(s.hue)+.50f*e.voice+.22f*s.chord);
  const float electric=sat(s.spark+.72f*s.snap+.28f*e.air);
  const float flash=s.flash;
  const float roll=rollPulse(s,147.f);
  const float cut=sat(.49f*s.hit+.39f*flash+.43f*s.zoom+.60f*roll);
  const float bolt=s.strobePower ? 1.8f*s.strobePower*(1.f/255.f) : s.quick ? 0.f :
                   (SEGMENT.check3 ? flash*(.87f+.29f*s.zoom)+.17f*s.hit : 0.f);
  const float gain=255.f*opacity*s.visible*house30(s)*(.51f+.38f*e.swell+.09f*s.mid);
  const Ink night={.001f,.002f,.017f};
  const Ink ice={.69f,.95f,1.f}, deep={.055f,.16f,1.f};
  const Ink neon=mixInk({.045f,.51f,1.f},{.01f,1.f,.56f},warmth);
  const Ink plasma=mixInk({.40f,.014f,1.f},{1.f,.018f,.37f},heat);
  const Ink hot=mixInk({1.f,.037f,.39f},{1.f,.54f,.055f},warmth);
  const Ink surge=mixInk(plasma,hot,.38f+.52f*heat);
  // No RNG or changing noise between frames. Each detected hit chooses
  // a landing point and a lean towards the centre of the sky.
  const uint32_t key=(s.lastHit^(s.lastHit>>9))*2654435761u;
  // The return stroke lands on the other side. The first bolt can
  // finish normally. Gate extra lightning with the same master switch.
  const float anchor=9.5f+float((key>>20)%12u);
  const float target=(s.quick && s.warmFront) ? (anchor<15.f?22.5f:7.5f) : anchor;
  const float branch=(SEGMENT.check3 && (s.quick || bolt<=.006f)) ? .96f*roll : 0.f;
  const float lean=(target<15.f?1.f:-1.f)*(.73f+.056f*float((key>>8)&7u));
  const float bend=(key&1u)?.65f:-.65f;
  const float age=s.seen ? float(s.quick?s.strokeAge:s.last-s.lastHit)/s.period : 2.f;
  const float swell=s.pulse[0].level*(1.f-smooth((age-.56f)*2.1f));
  const float radius=1.69f*(s.pulse[0].radius-4.23f);
  const float radiusSq=radius*radius;
  const float inverse=.5f/(1.f+fabsf(radius));
  // A second, finer arc trails exceptional hits. Its delay scales with tempo.
  const float echo=smooth((s.pulse[0].level-.82f)*7.5f)*smooth((radius-4.1f)*.31f);
  const float sparkX=2.5f+float(s.sparkColumn);
  const float sparkLight=s.spark+.44f*s.snap;
  const float invLip=1.f/(1.11f+.27f*s.bass+.17f*s.chord);
  // Backtracking short segments make a continuous, sharply bent stroke
  // even where the bolt travels several columns within one row.
  static constexpr int8_t paths[4][21]={
    {5,4,5,4,3,2,1,-1,3,2,1,1,0,-1,-3,1,1,0,-1,0,0},
    {-3,-2,-1,-2,0,1,2,2,3,4,0,1,2,2,1,2,-1,-2,-1,0,0},
    {7,6,5,3,2,5,4,3,2,3,1,0,-1,3,3,2,1,2,1,0,0},
    {0,1,0,-1,-1,-2,2,1,0,-1,-1,-2,-3,-4,-1,0,1,2,1,0,0}
  };
  const int8_t* path=paths[((key>>12)+(s.quick?1u:0u))&3u];
  struct Stroke { float x,reach,fork,light; };
  Stroke rows[21];
  if(bolt>.006f || branch>.006f) for(int j=0;j<=20;++j) {
    const float a=target+lean*path[j];
    const float b=j==20 ? a : target+lean*path[j+1];
    const int root=j<12?5:12;
    const float k=float(j-root);
    const float sign=path[root+1]>path[root] ? -1.f : 1.f;
    const float fork=target+lean*path[root]+sign*lean*k*1.14f+((j&2)?bend:-bend);
    const float light=(k<0.f ? 0.f : sat(1.f-k*.14f))*(.39f+.49f*s.zoom+.63f*electric+.25f*s.chord);
    rows[j]={(a+b)*.5f,fabsf(b-a)*.5f,fork,light};
  }
  for(int ix=0;ix<w;++ix) {
    const float x=(ix+.5f)*dx;
    const float d=x-target;
    const float field=ridge(d,6.6f+2.7f*cut);
    const float split=field*cut;
    const float wind=quickSine(.26f*x+spin+.60f*e.voice);
    const float fold=quickCosine(.48f*x-2.f*t+wind+.51f*s.mid);
    const float ripple=quickSine(.74f*x+song+fold);
    const float fibre=.5f+.5f*quickSine(1.76f*x+1.3f*fold+song);
    const float fine=fibre*fibre;
    const float crest=11.65f+3.46f*wind+1.72f*fold+.72f*ripple-1.38f*e.note-4.15f*split-2.4f*s.harmony.lift;
    const float high=7.44f+3.27f*quickCosine(.29f*x-spin+.48f*wind)+1.08f*ripple-2.78f*split;
    const float height=4.94f+2.22f*e.swell+2.27f*fibre+1.91f*e.voice;
    const float ray=(.16f+.65f*fine)*(.64f+.31f*e.note+.43f*electric);
    const float invHeight=1.f/height;
    const float seam=ridge(d,2.1f+2.7f*cut);
    const float edge=1.f-.89f*split;
    const float shimmer=.50f+.50f*quickCosine(.50f*x-t+song+.6f*wind);
    const Ink curtain=mixInk(neon,deep,.78f*shimmer*shimmer);
    const Ink rim=curtain+ice*(.08f+.23f*s.chord+.44f*cut*(1.f-field));
    const Ink tint=mixInk(plasma,hot,.56f*shimmer*heat);
    const float pool=1.f+3.7f*flash+1.3f*s.hit;
    const float horizon=(.13f+.17f*shimmer+.22f*e.low+.82f*split);
    const float sparkle=(.30f+electric+.19f*e.voice)*fine;
    const float starY=1.5f+float(((int(x)*71+11)*int(x)+3)%7);
    // Let high frequency attacks light a moving section of the curtain
    // even in the spaces between kicks. No second white flash.
    const float fringe=sparkLight*(ridge(x-sparkX,4.f)+.7f*ridge(x+sparkX-30.f,3.f));
    const float small=1.2f+1.9f*fibre;
    for(int iy=0;iy<h;iy++) {
      const float y=(iy+.5f)*dy;
      const float water=y-20.5f;
      Ink c=night;
      if(water<.5f) {
        const float u=crest-y,v=high-y;
        const float trail=ridge(u*invHeight-.37f,1.f)*smooth((u+1.1f)*.48f);
        const float band=.64f*ridge(v,1.42f)+(.19f+.28f*fine)*ridge(v-1.32f,5.25f);
        c=c+tint*(edge*band*(.68f+.48f*e.note+.47f*s.chord));
        c=c+curtain*(edge*(ray*trail+.21f*ridge(u,3.54f)));
        c=c+rim*(edge*(.78f+.37f*fibre)*ridge(u*invLip,1.f));
        c=c+deep*(.16f*ridge(water+1.4f,6.f)+.07f*ridge(u,6.2f));
        c=c+ice*(sparkle*ridge(y-starY,.96f));
        if(fringe>.01f) c=c+(neon*(.58f*ridge(u,3.8f))+
            ice*(1.17f*ridge(u+small,1.08f)))*fringe;
        c=c+surge*(horizon*(.96f*ridge(water,.94f)+.28f*ridge(water,3.6f)));
        if(bolt>.006f) {
          const Stroke& row=rows[int(y)];
          const float dist=fabsf(x-row.x)-row.reach;
          const float core=ridge(dist>0.f?dist:0.f,1.00f);
          const float fork=row.light*ridge(x-row.fork,1.23f);
          c=c+deep*(bolt*(.78f*ridge(x-row.x,4.46f)+.41f*field));
          c=c+ice*(bolt*(1.53f*core+1.57f*fork+.44f*ridge(x-row.x,2.f)));
          c=c+ice*(bolt*(.97f*seam*ridge(water,3.9f)+field*ridge(water,1.48f)));
        } else if(branch>.006f) {
          // A narrow coloured fork, independent of the white strobe.
          const Stroke& row=rows[int(y)];
          const float dist=fmaxf(0.f,fabsf(x-row.x)-row.reach);
          const float trace=ridge(dist,1.13f)+.53f*row.light*ridge(x-row.fork,1.17f);
          c=c+neon*(1.17f*branch*trace)+deep*(.39f*branch*ridge(x-row.x,2.4f));
        }
      } else {
        const float fall=1.f-.079f*water;
        const float shift=ripple*(.77f+.12f*water)+.62f*fold;
        const float v=crest-20.5f+water*1.73f+shift;
        const float u=high-20.5f+water*1.85f-shift;
        const float glint=(int(y)&1) ? .26f+.25f*fibre : .77f+.23f*fibre;
        const float reflection=ridge(d+shift,1.42f+.38f*water);
        c=c+(curtain*(.83f*ridge(v,2.35f)+.18f*ridge(v,5.7f))+
             tint*(.63f*ridge(u,2.14f))+surge*(horizon*ridge(water,3.16f))+
             ice*(.27f*pool*reflection*(cut+s.hit)))*(fall*glint);
        if(swell>.001f) {
          const float front=(d*d+4.84f*water*water-radiusSq)*inverse;
          const float ring=ridge(front,1.49f);
          const float tail=echo>0.f?echo*ridge(front+3.46f,1.16f):0.f;
          c=c+(surge*(1.08f*ring+.33f*ridge(front,3.74f))+
               ice*(.47f*ring)+neon*(.89f*tail))*((.35f+.65f*fall)*swell);
        }
      }
      const uint32_t base=opacity<1.f ? SEGMENT.getPixelColorXY(ix,iy) : 0u;
      const unsigned r=unsigned(c.r*(gain)+.5f);
      const unsigned g=unsigned(c.g*(gain)+.5f);
      const unsigned b=unsigned(c.b*(gain)+.5f);
      uint32_t own=filter.mapRGB(((r<255?r:255)<<16)|((g<255?g:255)<<8)|(b<255?b:255));
      if(base)own=addLight63(own,base);
      SEGMENT.setPixelColorXY(ix,iy,own);
    }
  }
}
// Orthographic projection of a sphere (R=10.60, centre 14.5/14.5).
// The mirror axis leans 0.136 rad in the image and 0.328 rad towards the eye.
// Each word stores a latitude band (0 for the wall), a bevel and a 16-bit
// longitude or wall angle. Flash data only. No per-frame sqrt/atan2/asin.
static constexpr uint32_t mirrorMap[900]={
  0x0000a000u,0x0000a174u,0x0000a303u,0x0000a4aeu,0x0000a677u,0x0000a85eu,0x0000aa66u,0x0000ac8du,0x0000aed4u,0x0000b13bu,
  0x0000b3bdu,0x0000b65au,0x0000b90bu,0x0000bbcdu,0x0000be98u,0x0000c168u,0x0000c433u,0x0000c6f5u,0x0000c9a6u,0x0000cc43u,
  0x0000cec5u,0x0000d12cu,0x0000d373u,0x0000d59au,0x0000d7a2u,0x0000d989u,0x0000db52u,0x0000dcfdu,0x0000de8cu,0x0000e000u,
  0x00009e8cu,0x0000a000u,0x0000a191u,0x0000a341u,0x0000a511u,0x0000a704u,0x0000a91bu,0x0000ab57u,0x0000adb8u,0x0000b03du,
  0x0000b2e4u,0x0000b5aau,0x0000b88au,0x0000bb7eu,0x0000be7eu,0x0000c182u,0x0000c482u,0x0000c776u,0x0000ca56u,0x0000cd1cu,
  0x0000cfc3u,0x0000d248u,0x0000d4a9u,0x0000d6e5u,0x0000d8fcu,0x0000daefu,0x0000dcbfu,0x0000de6fu,0x0000e000u,0x0000e174u,
  0x00009cfdu,0x00009e6fu,0x0000a000u,0x0000a1b2u,0x0000a389u,0x0000a586u,0x0000a7abu,0x0000a9fbu,0x0000ac76u,0x0000af1du,
  0x0000b1ecu,0x0000b4e0u,0x0000b7f5u,0x0000bb22u,0x0000be5fu,0x0000c1a1u,0x0000c4deu,0x0000c80bu,0x0000cb20u,0x0000ce14u,
  0x0000d0e3u,0x0000d38au,0x0000d605u,0x0000d855u,0x0000da7au,0x0000dc77u,0x0000de4eu,0x0000e000u,0x0000e191u,0x0000e303u,
  0x00009b52u,0x00009cbfu,0x00009e4eu,0x0000a000u,0x0000a1dau,0x0000a3deu,0x0000a611u,0x0000a874u,0x0000ab0au,0x0000add3u,
  0x0000b0ceu,0x0000b3f6u,0x0000b747u,0x0000bab7u,0x0000be3bu,0x0000c1c5u,0x0000c549u,0x0000c8b9u,0x0000cc0au,0x0000cf32u,
  0x0000d22du,0x0000d4f6u,0x0000d78cu,0x0000d9efu,0x0000dc22u,0x0000de26u,0x0000e000u,0x0000e1b2u,0x0000e341u,0x0000e4aeu,
  0x00009989u,0x00009aefu,0x00009c77u,0x00009e26u,0x0000a000u,0x0000a209u,0x0000a446u,0x0000a6bbu,0x0000a96au,0x0000ac57u,
  0x0000af81u,0x0000b2e4u,0x0000b67au,0x0000ba38u,0x02ffeff6u,0x02fff7ffu,0x0000c5c8u,0x0000c986u,0x0000cd1cu,0x0000d07fu,
  0x0000d3a9u,0x0000d696u,0x0000d945u,0x0000dbbau,0x0000ddf7u,0x0000e000u,0x0000e1dau,0x0000e389u,0x0000e511u,0x0000e677u,
  0x000097a2u,0x000098fcu,0x00009a7au,0x00009c22u,0x00009df7u,0x0000a000u,0x0000a243u,0x0000a4c5u,0x0000a78du,0x0000aa9eu,
  0x03ffd960u,0x03ffe432u,0x03ffeb20u,0x03fff0fdu,0x03fff669u,0x03fffbb3u,0x03ff011au,0x03ed06f1u,0x03590dddu,0x02c918ecu,
  0x0000d562u,0x0000d873u,0x0000db3bu,0x0000ddbdu,0x0000e000u,0x0000e209u,0x0000e3deu,0x0000e586u,0x0000e704u,0x0000e85eu,
  0x0000959au,0x000096e5u,0x00009855u,0x000099efu,0x00009bbau,0x00009dbdu,0x0000a000u,0x0000a28bu,0x0000a567u,0x0307dc1au,
  0x044ee3b3u,0x0475e9a4u,0x0482eedcu,0x047cf3b3u,0x0466f859u,0x0442fcefu,0x040e0194u,0x0337066cu,0x03920babu,0x03ff11b1u,
  0x03ff1990u,0x0000da99u,0x0000dd75u,0x0000e000u,0x0000e243u,0x0000e446u,0x0000e611u,0x0000e7abu,0x0000e91bu,0x0000ea66u,
  0x00009373u,0x000094a9u,0x00009605u,0x0000978cu,0x00009945u,0x00009b3bu,0x00009d75u,0x0000a000u,0x04ffda5du,0x04ffe185u,
  0x04ffe73au,0x04ffec3eu,0x04fff0deu,0x04fff543u,0x04fff988u,0x04fffdc3u,0x04ff0208u,0x04ff066cu,0x04f80b0cu,0x049c1016u,
  0x042515dfu,0x03831d46u,0x0000e000u,0x0000e28bu,0x0000e4c5u,0x0000e6bbu,0x0000e874u,0x0000e9fbu,0x0000eb57u,0x0000ec8du,
  0x0000912cu,0x00009248u,0x0000938au,0x000094f6u,0x00009696u,0x00009873u,0x00009a99u,0x04a5d707u,0x0447de76u,0x0414e440u,
  0x0508e948u,0x0513ede0u,0x0512f232u,0x0506f65au,0x0410fa68u,0x0430fe6eu,0x045a027au,0x048e069cu,0x04ce0ae9u,0x04ff0f7cu,
  0x04ff1484u,0x04ff1a5eu,0x046a2208u,0x0000e567u,0x0000e78du,0x0000e96au,0x0000eb0au,0x0000ec76u,0x0000edb8u,0x0000eed4u,
  0x00008ec5u,0x00008fc3u,0x000090e3u,0x0000922du,0x000093a9u,0x00009562u,0x0536d214u,0x05b0da91u,0x05f1e0bbu,0x05ffe5f4u,
  0x05ffeaa6u,0x05ffef04u,0x05fff32bu,0x05fff72eu,0x05fffb1du,0x05edff04u,0x05c502eeu,0x059406e9u,0x05590b04u,0x05120f54u,
  0x044313f9u,0x04ac192au,0x04ff1f5du,0x04ff281cu,0x0000ea9eu,0x0000ec57u,0x0000edd3u,0x0000ef1du,0x0000f03du,0x0000f13bu,
  0x00008c43u,0x00008d1cu,0x00008e14u,0x00008f32u,0x0000907fu,0x05afc93du,0x05ffd591u,0x05ffdc89u,0x05ffe227u,0x05e8e716u,
  0x05d7eb9bu,0x05d3efdau,0x05d8f3eau,0x05e6f7dbu,0x05fdfbb9u,0x05ffff8eu,0x05ff0366u,0x05ff074bu,0x05ff0b4au,0x05ff0f73u,
  0x05d813dfu,0x057a18b5u,0x05051e40u,0x0496253au,0x04ff3207u,0x0000ef81u,0x0000f0ceu,0x0000f1ecu,0x0000f2e4u,0x0000f3bdu,
  0x000089a6u,0x00008a56u,0x00008b20u,0x00008c0au,0x00008d1cu,0x05f8ce80u,0x0574d75bu,0x052cddb3u,0x0600e30cu,0x061be7d6u,
  0x0629ec46u,0x062cf079u,0x0626f481u,0x0617f86bu,0x0600fc44u,0x051e0015u,0x054403e5u,0x057207c0u,0x05a80bb1u,0x05e80fc5u,
  0x05ff1411u,0x05ff18b4u,0x05ff1de5u,0x0594241du,0x04362cfbu,0x0000f2e4u,0x0000f3f6u,0x0000f4e0u,0x0000f5aau,0x0000f65au,
  0x000086f5u,0x00008776u,0x0000880bu,0x000088b9u,0x00008986u,0x0625d068u,0x0692d843u,0x06d3de53u,0x06fbe38fu,0x06ffe84du,
  0x06ffecbau,0x06fff0eeu,0x06fff4f9u,0x06fff8e9u,0x06f4fcc6u,0x06d6009au,0x06b0046eu,0x06830849u,0x064d0c37u,0x060f1043u,
  0x053a1481u,0x058f1909u,0x05f41e0au,0x05ff23deu,0x05f32b8au,0x0000f67au,0x0000f747u,0x0000f7f5u,0x0000f88au,0x0000f90bu,
  0x00008433u,0x00008482u,0x000084deu,0x00008549u,0x000085c8u,0x06ffd112u,0x06ffd88cu,0x06ffde85u,0x06ffe3bfu,0x06ffe885u,
  0x06ffecfeu,0x06fff13fu,0x06fff559u,0x06fff957u,0x06fffd43u,0x06ff0124u,0x06ff0503u,0x06ff08e8u,0x06ff0cdcu,0x06fd10ecu,
  0x06b51527u,0x066119a7u,0x05011e91u,0x057a2435u,0x05ff2b5au,0x0000fa38u,0x0000fab7u,0x0000fb22u,0x0000fb7eu,0x0000fbcdu,
  0x00008168u,0x00008182u,0x000081a1u,0x000081c5u,0x06ffc3d9u,0x06f9d0e3u,0x0698d84eu,0x065cde54u,0x0636e3a4u,0x061fe882u,
  0x0614ed15u,0x0613f170u,0x061bf5a4u,0x062bf9bbu,0x0643fdbeu,0x066301b5u,0x068a05a8u,0x06b809a0u,0x06ee0da4u,0x06ff11c1u,
  0x06ff1607u,0x06ff1a8bu,0x06e71f74u,0x06702509u,0x052b2bfbu,0x05ff388fu,0x0000fe3bu,0x0000fe5fu,0x0000fe7eu,0x0000fe98u,
  0x00007e98u,0x00007e7eu,0x00007e5fu,0x00007e3bu,0x06f9c2a6u,0x0614cfeeu,0x074fd78au,0x078dddbdu,0x07b5e339u,0x07cde842u,
  0x07d8ecfdu,0x07d9f180u,0x07d1f5dau,0x07c0fa15u,0x07a7fe3bu,0x07860252u,0x075e0664u,0x072f0a77u,0x06090e95u,0x064912c9u,
  0x06931724u,0x06e81bbbu,0x06ff20b4u,0x06ff2656u,0x06b22d50u,0x056839dcu,0x000001c5u,0x000001a1u,0x00000182u,0x00000168u,
  0x00007bcdu,0x00007b7eu,0x00007b22u,0x00007ab7u,0x00007a38u,0x07c6ce1eu,0x07ffd62eu,0x07ffdcb3u,0x07ffe273u,0x07ffe7bcu,
  0x07ffecb2u,0x07fff16du,0x07fff5fbu,0x07fffa68u,0x07fffebdu,0x07ff0301u,0x07ff073bu,0x07ff0b75u,0x07db0fb8u,0x0798140fu,
  0x074c188au,0x060c1d42u,0x0673225du,0x06ef2826u,0x06ff2f62u,0x000005c8u,0x00000549u,0x000004deu,0x00000482u,0x00000433u,
  0x0000790bu,0x0000788au,0x000077f5u,0x00007747u,0x0000767au,0x07ffcb31u,0x07ffd413u,0x07b8db17u,0x0788e13du,0x076be6dfu,
  0x075dec27u,0x075bf12fu,0x0763f605u,0x0776fab6u,0x0791ff49u,0x07b503c8u,0x07e1083au,0x07ff0ca8u,0x07ff111cu,0x07ff15a2u,
  0x07ff1a4bu,0x07cc1f33u,0x075f2483u,0x06242a95u,0x06d43261u,0x00000986u,0x000008b9u,0x0000080bu,0x00000776u,0x000006f5u,
  0x0000765au,0x000075aau,0x000074e0u,0x000073f6u,0x000072e4u,0x07cbc683u,0x072dd0f0u,0x082cd8b5u,0x0864df6du,0x0886e58du,
  0x0898eb47u,0x089cf0b8u,0x0893f5f1u,0x0880fafdu,0x0863ffe6u,0x083d04b4u,0x080e0970u,0x072b0e22u,0x076c12d7u,0x07b8179bu,
  0x07ff1c83u,0x07ff21adu,0x07ff274eu,0x079b2dd6u,0x063236ceu,0x00000d1cu,0x00000c0au,0x00000b20u,0x00000a56u,0x000009a6u,
  0x000073bdu,0x000072e4u,0x000071ecu,0x000070ceu,0x00006f81u,0x0765bd69u,0x089acc33u,0x08ffd530u,0x08ffdcbeu,0x08ffe390u,
  0x08ffe9ecu,0x08ffeff1u,0x08fff5b3u,0x08fffb3fu,0x08ff009du,0x08ff05d7u,0x08ff0af6u,0x08c51004u,0x087d150eu,0x082a1a24u,
  0x07351f5fu,0x07a224e4u,0x07ff2afbu,0x07ff3250u,0x07293ee7u,0x0000107fu,0x00000f32u,0x00000e14u,0x00000d1cu,0x00000c43u,
  0x0000713bu,0x0000703du,0x00006f1du,0x00006dd3u,0x00006c57u,0x00006a9eu,0x08ffc479u,0x08ffcfcdu,0x08d0d8a6u,0x0897e081u,
  0x0877e7c9u,0x086beea9u,0x0871f535u,0x0886fb79u,0x08a80180u,0x08d70752u,0x08ff0cf9u,0x08ff1282u,0x08ff17fdu,0x08ff1d7fu,
  0x08a22328u,0x0825292fu,0x07723001u,0x07ff3902u,0x00001562u,0x000013a9u,0x0000122du,0x000010e3u,0x00000fc3u,0x00000ec5u,
  0x00006ed4u,0x00006db8u,0x00006c76u,0x00006b0au,0x0000696au,0x0000678du,0x00006567u,0x087bc6eau,0x0917d20eu,0x096cdb88u,
  0x099de440u,0x09b2ec76u,0x09b0f441u,0x099afba9u,0x097302b3u,0x093d0967u,0x08070fd1u,0x08581602u,0x08b71c13u,0x08ff2224u,
  0x08ff2864u,0x08dd2f2fu,0x081e376bu,0x00001a99u,0x00001873u,0x00001696u,0x000014f6u,0x0000138au,0x00001248u,0x0000112cu,
  0x00006c8du,0x00006b57u,0x000069fbu,0x00006874u,0x000066bbu,0x000064c5u,0x0000628bu,0x00006000u,0x09d2c64fu,0x09ffd2a0u,
  0x09ffddbcu,0x09ffe848u,0x09fff250u,0x09fffbc1u,0x09ff048au,0x09ff0cadu,0x09ff143bu,0x09ae1b58u,0x093a222eu,0x084a28fau,
  0x08e63018u,0x08ff385du,0x00002000u,0x00001d75u,0x00001b3bu,0x00001945u,0x0000178cu,0x00001605u,0x000014a9u,0x00001373u,
  0x00006a66u,0x0000691bu,0x000067abu,0x00006611u,0x00006446u,0x00006243u,0x00006000u,0x00005d75u,0x00005a99u,0x09ffc02fu,
  0x0946cf5du,0x0a20de50u,0x0a45ed57u,0x0a34fb8eu,0x09080826u,0x096412f1u,0x09d71c3cu,0x09ff2480u,0x09ff2c3au,0x096933ffu,
  0x08743cecu,0x00002567u,0x0000228bu,0x00002000u,0x00001dbdu,0x00001bbau,0x000019efu,0x00001855u,0x000016e5u,0x0000159au,
  0x0000685eu,0x00006704u,0x00006586u,0x000063deu,0x00006209u,0x00006000u,0x00005dbdu,0x00005b3bu,0x00005873u,0x00005562u,
  0x096ea9a6u,0x0affbc0bu,0x0affd3d2u,0x0afff8e0u,0x0aff1558u,0x0af424a9u,0x0a392eb9u,0x099236fbu,0x09ff3f33u,0x09514ab3u,
  0x00002a9eu,0x0000278du,0x000024c5u,0x00002243u,0x00002000u,0x00001df7u,0x00001c22u,0x00001a7au,0x000018fcu,0x000017a2u,
  0x00006677u,0x00006511u,0x00006389u,0x000061dau,0x00006000u,0x00005df7u,0x00005bbau,0x00005945u,0x00005696u,0x000053a9u,
  0x0000507fu,0x00004d1cu,0x00004986u,0x000045c8u,0x0af46eeau,0x0a75613bu,0x00003a38u,0x0000367au,0x000032e4u,0x00002f81u,
  0x00002c57u,0x0000296au,0x000026bbu,0x00002446u,0x00002209u,0x00002000u,0x00001e26u,0x00001c77u,0x00001aefu,0x00001989u,
  0x000064aeu,0x00006341u,0x000061b2u,0x00006000u,0x00005e26u,0x00005c22u,0x000059efu,0x0000578cu,0x000054f6u,0x0000522du,
  0x00004f32u,0x00004c0au,0x000048b9u,0x00004549u,0x000041c5u,0x00003e3bu,0x00003ab7u,0x00003747u,0x000033f6u,0x000030ceu,
  0x00002dd3u,0x00002b0au,0x00002874u,0x00002611u,0x000023deu,0x000021dau,0x00002000u,0x00001e4eu,0x00001cbfu,0x00001b52u,
  0x00006303u,0x00006191u,0x00006000u,0x00005e4eu,0x00005c77u,0x00005a7au,0x00005855u,0x00005605u,0x0000538au,0x000050e3u,
  0x00004e14u,0x00004b20u,0x0000480bu,0x000044deu,0x000041a1u,0x00003e5fu,0x00003b22u,0x000037f5u,0x000034e0u,0x000031ecu,
  0x00002f1du,0x00002c76u,0x000029fbu,0x000027abu,0x00002586u,0x00002389u,0x000021b2u,0x00002000u,0x00001e6fu,0x00001cfdu,
  0x00006174u,0x00006000u,0x00005e6fu,0x00005cbfu,0x00005aefu,0x000058fcu,0x000056e5u,0x000054a9u,0x00005248u,0x00004fc3u,
  0x00004d1cu,0x00004a56u,0x00004776u,0x00004482u,0x00004182u,0x00003e7eu,0x00003b7eu,0x0000388au,0x000035aau,0x000032e4u,
  0x0000303du,0x00002db8u,0x00002b57u,0x0000291bu,0x00002704u,0x00002511u,0x00002341u,0x00002191u,0x00002000u,0x00001e8cu,
  0x00006000u,0x00005e8cu,0x00005cfdu,0x00005b52u,0x00005989u,0x000057a2u,0x0000559au,0x00005373u,0x0000512cu,0x00004ec5u,
  0x00004c43u,0x000049a6u,0x000046f5u,0x00004433u,0x00004168u,0x00003e98u,0x00003bcdu,0x0000390bu,0x0000365au,0x000033bdu,
  0x0000313bu,0x00002ed4u,0x00002c8du,0x00002a66u,0x0000285eu,0x00002677u,0x000024aeu,0x00002303u,0x00002174u,0x00002000u,
};
// Kula disco. Facets are fixed to the rotating globe. Each facet has one
// normal and one persistent reflectivity. Moving light sources are driven
// by musical envelopes. The dark gap between facets crosses subpixel centres.
static inline float mirrorStar(float x,float y,float a) {
  const float u=fabsf(x),v=fabsf(y);
  return ridge(highOf(u,v),a)*ridge(lowOf(u,v),.94f);
}
static void __attribute__((noinline)) drawDisco(const Env& s,float opacity) {
  const Grade63 filter(s);
  const int w=SEG_W,h=SEG_H,side=w<h?w:h;
  const bool grid=w==30 && h==30;
  const float unit=30.f/float(side);
  const Expression& e=s.music;
  // 51 full turns per phase wrap. The fractional rotation is seamless
  // through either end, including when a musical accent reverses motion.
  const float turns=s.phase*(.51f/tau);
  const float spin=turns-int(turns);
  const float pan=quickSine(s.travel), drift=quickCosine(e.drift);
  const float warm=sat(.66f*e.voice+.43f*e.note+.19f*pan);
  const float high=sat(.43f*e.air+.83f*s.spark+.44f*s.snap);
  const float body=sat(.62f*e.low+.38f*s.bass);
  const float roll=rollPulse(s,146.f);
  const float kick=s.flash, sharp=s.strobePower*(1.f/255.f);
  const float soft=kick;
  const float gain=255.f*s.visible*opacity*house30(s)*(.55f+.27f*s.energy+.17f*e.swell);
  const Ink frost={.82f,.965f,1.f}, ink={.008f,.010f,.053f};
  const Ink blue=mixInk({.045f,.32f,1.f},{.01f,.98f,.90f},.47f+.44f*drift);
  const Ink rose=mixInk({.54f,.018f,1.f},{1.f,.035f,.43f},.58f+.40f*pan);
  const Ink gold=mixInk({1.f,.14f,.38f},{1.f,.71f,.15f},warm);
  const Ink edge=mixInk({.23f,.025f,.85f},blue,.25f+.57f*body);
  // Kick the reflections out along the walls. With highlights enabled
  // a coloured ribbon of mirror tiles catches the light on the way.
  const float sweepY=(s.warmFront?1.f:-1.f)*(.0092f*s.strokeAge-.39f);
  const float sparkle=SEGMENT.check3 ? roll : 0.f;
  const Ink glints=s.warmFront ? Ink{1.f,.50f,.045f} : Ink{.01f,.96f,.86f};
  const float keyX=-.43f+.16f*pan,keyY=-.23f-.11f*e.voice-.18f*s.harmony.lift;
  const float fillX=.43f+.129f*drift,fillY=.40f-.13f*e.note;
  // Project the two brightest lights to the image for diffraction spikes.
  const float starX=14.5f+10.50f*keyX-1.43f*(keyY-.269f);
  const float starY=14.5f+1.43f*keyX+10.50f*(keyY-.269f);
  const float tinyX=14.5f+10.50f*fillX-1.43f*(fillY-.255f);
  const float tinyY=14.5f+1.43f*fillX+10.50f*(fillY-.255f);
  static constexpr uint8_t count[10]={5,10,16,20,22,22,20,16,10,5};
  static constexpr float invCount[10]={.2f,.1f,.0625f,.05f,1.f/22.f,1.f/22.f,.05f,.0625f,.1f,.2f};
  static constexpr float latY[10]={-.98769f,-.89101f,-.70711f,-.45399f,-.15643f,
                                    .15643f,.45399f,.70711f,.89101f,.98769f};
  static constexpr float latR[10]={.15643f,.45399f,.70711f,.89101f,.98769f,
                                    .98769f,.89101f,.70711f,.45399f,.15643f};
  // Keep the number of taps bounded even on a larger virtual segment.
  for(int iy=0;iy<h;iy++) {
    const int j=grid ? iy : int(floorf(15.f+(iy+.5f-h*.5f)*unit));
    for(int ix=0;ix<w;ix++) {
      const int i=grid ? ix : int(floorf(15.f+(ix+.5f-w*.5f)*unit));
      Ink c={};
      if(unsigned(i)<30u && unsigned(j)<30u) {
        const uint32_t cell=mirrorMap[30*j+i];
        const float longitude=(cell&65535u)*(1.f/65536.f);
        const float r=gridRadius[gridIndex(i,j)];
        if(cell>>24) {
          const int row=int(cell>>24)-1;
          const int n=count[row];
          const float q=(1.f+longitude-spin)*n;
          const int t=int(q);
          const float f=q-t;
          const int tile=t<n ? t : t-n;
          const float turn=(t+.5f)*invCount[row]+spin;
          const float x=latR[row]*waveSin(turn), y=latY[row];
          const float z=sat(latR[row]*waveSin(turn+.25f));
          const float edgeY=((cell>>16)&255u)*(1.f/255.f);
          const float edgeX=sat(3.29f*lowOf(f,1.f-f));
          const float face=.012f+.988f*smooth(edgeX*edgeY);
          // A stable distribution of darker glass and occasional hot mirrors.
          const uint32_t id=unsigned(tile+29*row+37);
          const uint32_t hash=(id*0x85ebca6bu)^(id*id*0x9e3779b9u);
          const float albedo=(hash>>24)*(1.f/255.f);
          const float clear=.15f+1.08f*albedo*albedo;
          const float key=ridge(x-keyX,.57f)*ridge(y-keyY,.54f);
          const float fill=ridge(x-fillX,.49f)*ridge(y-fillY,.48f);
          const float field=ridge(x+.38f,.76f)*ridge(y-.68f,.53f);
          const float silk=ridge(x-.54f-.13f*pan,.35f)*ridge(y+.48f,.64f);
          const float stripe=ridge(y-.26f*x+.08f+.23f*drift,.32f);
          const float rim=1.f-z;
          const float halo=ridge(r-10.40f,1.12f);
          const float glint=smooth((albedo-.63f)*3.4f);
          const float light=glint*(.048f+.43f*high+.16f*soft+.27f*key+.15f*fill);
          const float ping=sharp*smooth((albedo-.61f)*4.0f)*1.6f;
          const Ink silver=mixInk(frost,blue,.36f+.25f*pan);
          const Ink surface=silver*(.21f+.25f*z)+blue*(.15f+1.75f*key+.76f*field+.59f*stripe)+
                            rose*(.13f+1.77f*fill+.98f*silk+.55f*field+.43f*rim)+
                            gold*((.18f+.91f*warm)*silk+.68f*fill*e.voice)+
                            frost*(key*key*(.45f+.49f*body)+fill*fill*.43f+.06f*stripe);
          c=ink+surface*(face*clear*(.71f+.17f*body+.40f*soft)*(.88f+.22f*ridge(y+.2f,.77f)))+
            frost*((light+ping)*face)+edge*(.52f*halo*(.61f+.39f*face)+.033f*rim)+
            silver*(.24f*halo+face*(.018f+.059f*albedo));
          if(sparkle>0.f) {
            const float ribbon=ridge(y-.38f*x-sweepY,.39f);
            c=c+glints*(sparkle*ribbon*face*(1.37f-.68f*albedo));
          }
          const float a=mirrorStar(i-starX,j-starY,3.26f+1.73f*high+1.5f*kick);
          const float b=mirrorStar(i-tinyX,j-tinyY,2.56f+1.13f*e.voice+1.44f*kick);
          c=c+frost*(a*(1.37f+high+.68f*soft+1.45f*sharp)+b*(.33f+.48f*e.voice+.80f*kick));
        } else {
          // Reflections sweep across the walls in narrow rotating sectors.
          const float facet=(1.f+longitude-spin)*11.f;
          const int sector=int(facet);
          const int slot=sector<11 ? sector : sector-11;
          const float axis=(facet-sector-.5f)*r*(tau/11.f);
          const float reach=12.19f+float((slot*7+1)%11)*.54f+1.17f*s.hit+1.88f*roll+
                            1.26f*waveSin(spin+slot*.36f);
          const float u=r-reach;
          const float beam=ridge(axis,1.1f+.49f*body);
          const float spot=ridge(axis,1.46f)*ridge(u,1.46f);
          const float echo=ridge(axis+2.94f,1.34f)*ridge(u+2.19f,1.32f);
          const float wall=smooth((r-10.8f)*.58f);
          const Ink tone=slot%3==0 ? blue : (slot%3==1 ? rose : gold);
          const float shaft=beam*ridge(r-11.45f,9.8f)*(.014f+.04f*body+.36f*soft+.40f*sharp);
          c=edge*((.03f+.033f*body+.025f*s.hit)*ridge(r-10.4f,3.5f)+.36f*ridge(r-10.52f,.9f))+
            tone*((.63f+.65f*high+.66f*kick+.40f*roll)*wall*(spot+.26f*echo)+shaft)+
            frost*(spot*wall*(.10f+.37f*high+sharp));
          if(j<5 && (i==14 || i==15))
            c=(i==14 ? frost : blue)*(j==3 ? 1.15f : (i==14?.47f:.089f));
          else if(j==3 && (i==13 || i==16)) c=blue*.68f;
        }
      }
      const uint32_t base=opacity<1.f ? SEGMENT.getPixelColorXY(ix,iy) : 0u;
      const unsigned r=unsigned(c.r*(gain)+.5f);
      const unsigned g=unsigned(c.g*(gain)+.5f);
      const unsigned b=unsigned(c.b*(gain)+.5f);
      uint32_t own=filter.mapRGB(((r<255?r:255)<<16)|((g<255?g:255)<<8)|(b<255?b:255));
      if(base)own=addLight63(own,base);
      SEGMENT.setPixelColorXY(ix,iy,own);
    }
  }
}
// 5.0 studio. Two independent, stateful modes live outside the automatic
// mix. They share the exact same onset detector and use only segment RAM.
// All marks and particles use a logical 30 x 30 canvas (including previews).
struct Tint30 { uint8_t r,g,b; };
struct Page30 { Tint30 px[900]; };
static inline int limit30(int v, int lo, int hi) {
  return v<lo ? lo : (v>hi ? hi : v);
}
static inline uint8_t cap30(int v) { return uint8_t(v>255?255:(v<0?0:v)); }
static inline Tint30 rgb30(int r,int g,int b) { return {cap30(r),cap30(g),cap30(b)}; }
static inline Tint30 scale30(Tint30 c,unsigned q) {
  return rgb30((c.r*q+128)>>8,(c.g*q+128)>>8,(c.b*q+128)>>8);
}
static inline Tint30 blend30(Tint30 a,Tint30 b,int q) {
  q=limit30(q,0,256);
  const int w=256-q;
  return rgb30((a.r*w+b.r*q+128)>>8,(a.g*w+b.g*q+128)>>8,(a.b*w+b.b*q+128)>>8);
}
static inline void add30(Page30& page,int x,int y,Tint30 c,int q=256) {
  if(unsigned(x)>=30u || unsigned(y)>=30u || q<1) return;
  auto &z=page.px[y*30+x];
  z=rgb30(z.r+((c.r*q+128)>>8),z.g+((c.g*q+128)>>8),z.b+((c.b*q+128)>>8));
}
static inline void glow30(Page30& page,int x,int y,Tint30 c,int q) {
  add30(page,x,y,c,q);
  const int halo=q>>2;
  add30(page,x-1,y,c,halo); add30(page,x+1,y,c,halo);
  add30(page,x,y-1,c,halo); add30(page,x,y+1,c,halo);
}
static void present30(const Page30& page,unsigned light,const Grade63* grade=nullptr) {
  const int cols=SEG_W, rows=SEG_H;
  // On smaller matrices a single new star must not fall through a gap
  // in nearest-neighbour sampling. Keep the brightest source per cell.
  if(cols<30 || rows<30) {
    for(int y=0;y<rows;y++) {
      const int top=(y*30)/rows, bottom=((y+1)*30+rows-1)/rows;
      for(int x=0;x<cols;x++) {
        const int left=(x*30)/cols, right=((x+1)*30+cols-1)/cols;
        Tint30 v{}; unsigned bright=0;
        for(int j=top;j<bottom;j++) for(int i=left;i<right;i++) {
          const auto &z=page.px[j*30+i];
          const unsigned weight=2u*z.r+3u*z.g+z.b;
          if(weight>bright) { bright=weight; v=z; }
        }
        const unsigned r=(v.r*light+128u)>>8,g=(v.g*light+128u)>>8,b=(v.b*light+128u)>>8;
        SEGMENT.setPixelColorXY(x,y,grade?grade->mapRGB((r<<16)|(g<<8)|b):((r<<16)|(g<<8)|b));
      }
    }
    return;
  }
  for(int y=0;y<rows;y++) {
    const int offset=30*(rows==30?y:((60*y+30)/(2*rows)));
    for(int x=0;x<cols;x++) {
      const auto &v=page.px[offset+(cols==30?x:((60*x+30)/(2*cols)))];
      uint32_t r=(v.r*light+128u)>>8,g=(v.g*light+128u)>>8,b=(v.b*light+128u)>>8;
      SEGMENT.setPixelColorXY(x,y,grade?grade->mapRGB((r<<16)|(g<<8)|b):((r<<16)|(g<<8)|b));
    }
  }
}
// Entropy comes from the actual spectrum, not a looping scene calendar.
static unsigned note30(const Bands& b) {
  unsigned n=47;
  for(int k=0;k<16;k++) n=n*33u+unsigned(b.bins[k])*(2u*k+3u);
  return n^(n>>15);
}
static uint32_t turn30(uint32_t &seed,unsigned colour) {
  seed=seed*1664525u+1013904223u+colour;
  return seed^(seed>>13);
}
static bool mark30(const Env& s) { return s.strokeAge==0 && s.pulse[0].level>0.f; }

// 5.0. A segment remembers the spectral balance and the density of real
// attacks. Quiet gaps never consume paint or growth. No timed scene lists.
enum Realm30 : uint8_t { Lake30, Pine30, Port30, Glass30, Silk30 };
struct Ear30 {
  float bass, lowMid, centre, bright, hits, time, vote;
  uint8_t scene, proposal;
};
static inline float tempo30() {
  const float v=SEGMENT.speed*(1.f/96.f);
  return .22f+.78f*v*v*v;
}
static void hear30(Ear30& h,const Env& s,const Bands& b,float dt) {
  const float mix=dt/fminf(h.time+dt,3.8f);
  h.time=fminf(24.f,h.time+dt);
  const float bottom=fmaxf(b.sub,.84f*b.low);
  const float centre=.61f*b.body+.64f*b.vocal;
  const float top=.77f*b.crack+.94f*fmaxf(b.air,.74f*b.top);
  h.bass+=(bottom-h.bass)*mix;
  h.lowMid+=(b.bodyLow-h.lowMid)*mix;
  h.centre+=(centre-h.centre)*mix;
  h.bright+=(top-h.bright)*mix;
  h.hits=fminf(1.7f,h.hits*(1.f-dt*.42f)+(mark30(s)?.215f:0.f));
  // Compare averages, so a single clap or isolated bass transient cannot
  // replace a landscape. A broader spectrum favours a mountain lake.
  const float bass=h.bass, lo=h.lowMid, mid=h.centre, high=h.bright;
  uint8_t theme=Lake30;
  if(high>.59f*(bass+mid)+.16f*lo+.012f) theme=Silk30;
  else if(bass>.91f*mid+.04f && h.hits>.64f && bass+.60f*lo>1.55f*mid) theme=Glass30;
  else if(mid>.82f*bass+.28f*lo+.008f) theme=Pine30;
  else if(bass>1.40f*mid+.09f*lo+.026f) theme=Port30;
  if(theme!=h.proposal) { h.proposal=theme; h.vote=0.f; }
  h.vote=fminf(24.f,h.vote+dt);
  if(h.time<2.6f || h.vote>3.1f) h.scene=theme;
}

// The canvas is the only persistent picture. Each column has a 30-bit
// mask of fresh pixels. Finishing a coat never clears RGB or restarts time.
struct Landscape30 {
  Page30 canvas;
  Ear30 ear;
  uint32_t seed, mask[30];
  float flow, tone, warmth;
  uint16_t pos;
  uint8_t farY[30],nearY[30],stars[30],sunX,sunY,offset;
  uint8_t arc[30],power[30],blocks[10],beam[5],shape,mirror;
  uint8_t kind,sketch,budget,hand,wetX,wetY,priority[225];
  bool ready,layer,chosen;
  float roll,fold;
};
static void geography30(Landscape30& a, const Bands& b) {
  a.ready=true;
  a.seed=note30(b)+7333u;
  const unsigned n=turn30(a.seed,b.bins[0]);
  a.sunX=uint8_t(12+(n%7u)); a.sunY=uint8_t(7+(n>>11)%3u);
  const int left=3+(n>>4)%4, right=24+(n>>19)%4;
  a.offset=uint8_t((n>>7)%30u);
  const int topL=5+(n>>23)%3,topR=6+(n>>13)%4;
  a.warmth=.48f; a.tone=.49f;
  a.mirror=(n>>14)&1;
  a.shape=uint8_t((n>>2)%4u);
  a.roll=.25f*(a.shape-1);
  a.fold=.25f*(int((n>>13)&7u)-3);
  for(int x=0;x<30;x++) {
    unsigned v=turn30(a.seed,b.bins[x%16]);
    const int l=topL+(int(fabsf(float(x-left)))*9+3)/10;
    const int r=topR+(int(fabsf(float(x-right)))*8+3)/9;
    int crest=l<r?l:r;
    if(v%8==1) crest++;
    if(v%8==2) crest--;
    const int dx=int(fabsf(float(x-a.sunX)));
    if(dx<6 && crest<int(a.sunY)+5-dx/2) crest=int(a.sunY)+5-dx/2;
    a.farY[x]=uint8_t(limit30(crest,4,16));
    a.arc[x]=uint8_t(5+int(2.4f*quickSine(x*.28f+a.fold)));
    a.power[x]=uint8_t(76+(v>>7)%83u);
    int nearLine=17-int(fabsf(float(x-a.sunX))*.36f+((v>>9)%8)*.16f);
    a.nearY[x]=uint8_t(limit30(nearLine,a.farY[x]+1,17));
    a.stars[x]=(v%4u==0)?uint8_t((v>>14)%7u):255;
    if(x<10) a.blocks[x]=uint8_t(8+((v>>8)%9u));
    if(x<5) a.beam[x]=uint8_t(4+(v>>12)%5u);
  }
  a.flow=1.f;
}
static Tint30 landscapeInk(const Landscape30& a,int x,int y,int warmth,unsigned salt) {
  const int dx=x-int(a.sunX), dy=y-int(a.sunY);
  const int d2=dx*dx+dy*dy;
  const int farY=a.farY[x],nearY=a.nearY[x];
  if(y>=18) {
    // Interleaved ripples catch short fragments of the sun and sky.
    const int h=y-18;
    const int dist=int(fabsf(float(dx)));
    const int striping=(h==0 || h==3 || h==5 || h==8 || h==10)?1:0;
    const int width=1+int(salt%3u)+(11-h)/4;
    Tint30 lake=blend30({5,35,100},{16,5,39},h*18+dist*5);
    if(h==0) lake=blend30({22,163,184},{208,58,98},warmth);
    else if(((salt>>7)%7u)<2u)
      lake=blend30(lake,blend30({15,192,218},{128,42,158},warmth),42+(h%4)*19);
    if(dist<=width+2) {
      const int gleam=limit30((width+2-dist)*(striping?63:27),16,249);
      const Tint30 reflection=blend30({28,236,255},{255,67,18},warmth);
      return blend30(lake,blend30(reflection,{255,211,89},dist<2?145:34),gleam);
    }
    return lake;
  }
  if(y>=nearY) {
    if(y==nearY && y!=17) return blend30({5,55,90},{67,11,77},warmth);
    if(y==16 && (salt%11u)==0 && (dx<-6||dx>6)) return {245,116,29};
    return {2,3,14};
  }
  if(y>=farY) {
    const bool lit=dx<0 ? a.farY[x+1]>=farY : (x>0 && a.farY[x-1]>=farY);
    const int depth=y-farY;
    if(!depth && lit) return blend30({25,187,254},{254,96,162},warmth);
    if(!depth) return {54,66,182};
    const int ridgeX=(x+(dx<0?30-depth:depth))%30;
    const int val=limit30((a.farY[ridgeX]-farY)*36+72-depth*6,5,165);
    return blend30({8,9,47},blend30({10,99,198},{141,39,165},warmth),lit?val:val/2);
  }
  const int horizon=limit30((y-1)*21,0,256);
  const Tint30 low=blend30({5,151,220},{250,34,105},warmth);
  Tint30 sky=blend30({6,3,36},low,(horizon*horizon)>>8);
  if(d2<81) sky=blend30(sky,blend30({3,85,179},{244,27,45},warmth),limit30((81-d2)*3,0,191));
  if(d2<=19) {
    const Tint30 gold=blend30({70,228,252},{255,157,24},warmth);
    const Tint30 disk=blend30(gold,blend30({26,81,238},{255,21,6},warmth),limit30((dy+1)*52,0,235));
    return blend30(disk,{255,169,19},limit30(108-21*dy,43,142));
  }
  if(a.stars[x]==y) return blend30({80,178,255},{248,171,94},warmth);
  if(a.power[x] && y<12 && d2>30) {
    // Layer a ribbon in the sky in the wake of a melodic phrase.
    const int gap=int(a.arc[x])-y;
    if(gap>=-1 && gap<=5) {
      const auto curtain=blend30({7,236,147},{161,10,242},warmth);
      const int amount=gap<0?43:(gap==0?223:138-25*gap);
      sky=blend30(sky,curtain,amount*a.power[x]/255);
    }
  }
  return sky;
}
// Moonlight, three banks of pines, a path of reflected light on a stream.
static Tint30 forestInk30(const Landscape30& a,int x,int y,int hue,unsigned grain) {
  const int dx=x-int(a.sunX), dy=y-7;
  const int d2=dx*dx+dy*dy;
  Tint30 fog=blend30({9,193,166},{102,53,208},hue);
  Tint30 c=blend30({5,5,45},fog,limit30(y*13+86-d2,0,218));
  if(a.stars[x]==y) c={153,223,248};
  if(d2<21) {
    const int inner=(dx-2)*(dx-2)+(dy+2)*(dy+2);
    c=inner<15?blend30(c,{6,21,65},123):blend30({252,243,156},{122,250,255},hue/2);
  }
  if(y>11 && y>=12+(a.farY[x]-9)/3)
    c=blend30({14,29,100},{10,126,133},(y-10)*24);
  if(y>=18) {
    const int h=y-18;
    const int offset=int((2.f+h*.33f)*quickSine(.64f*h+a.fold));
    const int dist=int(fabsf(float(dx-offset)));
    const int width=1+int(.38f*h);
    c=blend30({1,11,26},{6,101,92},int(grain%73));
    if(dist<=width) {
      c=blend30({4,72,177},{28,234,217},limit30(227-33*dist+int(grain%71)-9*h,0,239));
      if((h==1 || h==5 || h==9) && dist<=width/2) c={131,253,216};
    }
    else if(dist==width+1) c={15,144,122};
    else if(grain%19u==0) c=blend30({170,242,65},{254,93,158},hue);
  }
  // Each cone gets its own height. Keep the centre clear for the moon.
  for(int n=0;n<3;n++) {
    const int side=dx<0?-1:1;
    const int trunk=(n==0?8:(n==1?4:1));
    const int tx=side<0 ? trunk : 29-trunk;
    const int top=(n==0?11:(n==1?7:2)) + int(a.beam[(n+(side>0?2:0))%5])-6;
    const int floor=18+n*4;
    int j=y-top;
    if(j<0 || y>floor) continue;
    int r=int(fabsf(float(x-tx)));
    int w=(j+1)/4+((j%4)==2 && j>2?1:0);
    if(w>n+2) w=n+2;
    if(y>=floor-2) w=0;
    if(r>w) continue;
    c= n==2 ? Tint30{1,4,22} : (n==1 ? Tint30{3,15,51}:Tint30{4,41,68});
    if((x-tx)*side<=0 && r==w && (y<floor-3) && ((j&3)!=0))
      c=blend30({6,158,138},{54,64,197},hue);
    if(y>top+6 && r>0 && grain%23==1) c={255,152,42};
  }
  return c;
}
// Buildings also change their heights as low notes accumulate.
static Tint30 cityInk30(const Landscape30& a,int x,int y,int hue,unsigned grain) {
  const int tx=x/3,u=x%3;
  const int skyline=tx==3?5:(tx==6?7:a.blocks[tx]);
  const int dx=x-20,dy=y-7;
  const int dist=dx*dx+dy*dy;
  const Tint30 neon=blend30({255,28,102},{255,132,21},hue);
  const Tint30 lamp=((tx+a.shape)%3)?blend30({5,193,248},{249,31,168},hue):Tint30{255,142,32};
  if(y>=21) {
    const int h=y-21;
    const int r=int(grain%7u);
    const int shine=(h==0?186:(r<2?14:r*31-h*8));
    Tint30 water=blend30({3,6,36},{12,31,90},210-h*21);
    return blend30(water,u==0 && r>4?neon:lamp,shine);
  }
  Tint30 c=blend30({5,3,33},neon,limit30(9*y+45-dist/2,0,227));
  if(a.stars[x]==y) c={159,163,232};
  if(dist<22) c=blend30({255,225,99},neon,limit30(118+dy*29,0,255));
  if(y>13+(a.farY[x]>>2)) c={27,16,81};
  if(y>=skyline) {
    c=u==2?Tint30{2,3,18}:Tint30{8,10,46};
    if(y==skyline) c=scale30(lamp,u==0?197:72);
    if(y>skyline+1 && u!=2 && (grain%5u)<2u && (y+tx)%3!=0)
      c=scale30(lamp,112+int((grain>>5)%132u));
    if(tx==3 && !u && y<19) c=blend30({53,205,252},{255,65,194},hue/2);
    if(y==20) c=(grain&1u)?lamp:Tint30{5,21,44};
  } else if((tx==3 || tx==6) && u==1 && y+3>=skyline)
    c= y+3==skyline ? Tint30{255,43,47}:Tint30{101,96,164};
  return c;
}
// Two kinds of abstraction: faceted glass around a dark centre and veins
// of turquoise, violet and gold carried along a bent interference pattern.
static Tint30 freeInk30(const Landscape30& a,int x,int y,int hue,int style) {
  const float dx=x-14.5f, dy=y-14.5f;
  if(style==Glass30) {
    const float u=fabsf(dx*quickCosine(a.roll)+dy*quickSine(a.roll));
    const float v=fabsf(dy*quickCosine(a.roll)-dx*quickSine(a.roll));
    float l=fmaxf(u,v),m=fminf(u,v);
    const float face=fabsf(l-1.72f*m);
    const float r=l+.33f*m;
    const float band=fabsf(r-8.f+.55f*a.fold)-.56f*face;
    const Tint30 flint=blend30({23,79,253},{255,42,115},hue);
    const Tint30 brass=blend30({16,251,235},{255,175,21},hue);
    const Tint30 edge=blend30({10,177,242},{251,33,194},hue/2);
    Tint30 c={6,3,33};
    if(r>2.6f && r<15.f) {
      const float k=sat((10.f-face)*.12f);
      c=blend30({9,6,56},u>v?flint:edge,int(125.f*k));
      if(band<-.7f) c=blend30(c,u>v?brass:flint,int(73.f+115.f*k));
      if(band>1.f && band<3.f && m>2.f) c=blend30(c,{58,12,135},172);
      if(fabsf(band)<.65f) c=brass;
      if(fabsf(l-2.22f*m)<.53f && r<12.5f) c={50,229,255};
      if(fabsf(r-3.85f)<.6f) c={255,149,51};
      if(m<.81f && r>5.f) c=scale30(edge,199);
    }
    if(fabsf(l-m)<.85f && r>10.f) c=blend30({111,43,222},{255,36,86},hue);
    if(fabsf(r-15.5f)<.56f && m>1.f) c=brass;
    if(r<1.6f) c={255,244,148};
    return c;
  }
  const float t=quickSine(.145f*dx+.102f*dy+a.roll);
  const float f=dy*.38f+.11f*dx+2.29f*t+1.82f*quickSine(.28f*dx-.14f*dy+a.fold+1.05f*t);
  const float z=quickSine(f)+.38f*quickCosine(1.7f*t-.46f*dx+.21f*dy);
  const Tint30 cool=blend30({1,237,188},{30,116,249},hue);
  const Tint30 rose=blend30({153,25,244},{255,36,102},hue);
  Tint30 c=blend30({6,3,38},z<0?rose:cool,int(178.f*sat((fabsf(z)-.22f)*1.6f)));
  if(z>.11f) c=blend30(c,{6,48,140},int(135.f*sat(.4f+quickSine(f*2.35f-.5f*dy))));
  c=blend30(c,cool,int(229.f*ridge(z-.42f,.27f)));
  c=blend30(c,{255,138,52},int(255.f*ridge(z+.08f,.23f)));
  c=blend30(c,{255,193,206},int(193.f*ridge(z+.8f,.17f)));
  return c;
}
static Tint30 ink30(const Landscape30& a,int x,int y,int hue) {
  unsigned n=(unsigned(y*30+x+233)+a.offset*177u)*2654435761u;
  n^=n>>13;
  if(a.mirror) x=29-x;
  switch(a.kind) {
    case Lake30: return landscapeInk(a,x,y,hue,n);
    case Pine30: return forestInk30(a,x,y,hue,n);
    case Port30: return cityInk30(a,x,y,hue,n);
    default: return freeInk30(a,x,y,hue,a.kind);
  }
}
// Four priority values per byte. This is a sketch of the order of the
// brush marks, not a second canvas. Update only one column per frame.
static void sketch30(Landscape30& a) {
  const int x=a.sketch++;
  for(int y=0;y<30;y++) {
    Tint30 col=ink30(a,x,y,139);
    const int mx=col.r>col.g?col.r:col.g;
    const int v=col.b>mx?col.b:mx;
    const int key=(v>=171?3:(v>=99?2:(v>=51?1:0)));
    const int i=y*30+x;
    const int shift=(i&3)*2;
    a.priority[i>>2]=uint8_t((a.priority[i>>2]&~(3u<<shift))|(unsigned(key)<<shift));
  }
}
// Luminous contours lead. Bass steers the brush towards the foreground,
// melody the middle, treble the upper sky. A fixed per-pixel score keeps
// each visit unique, even when the soundtrack changes mid-layer.
static void daub30(Landscape30& a,const Env& s,unsigned v,bool beat,bool melody,bool tick) {
  if(a.pos==900) {
    memset(a.mask,0,sizeof(a.mask));
    a.layer=true; a.pos=0;
    a.fold=.50f*a.fold+1.28f*(a.ear.centre-a.ear.bass)+.2f*(a.tone-.5f);
    a.roll=.6f*a.roll+.8f*(a.warmth-.5f);
    a.sketch=0;
  }
  const int aim=beat?23:(melody?13:(tick?4:limit30(14+int(9.f*(s.music.low-s.music.air)),2,27)));
  const int target=aim/10;
  int pick=-1,best=-4000;
  const bool wander=beat || melody || tick || (v&7u)==0;
  // Examine a short run of nearby columns. If they have all been used,
  // keep walking to the next one with room. 900 small comparisons worst case.
  const int first=wander?int((v>>3)%30u):int(a.wetX);
  const int count=a.pos<10?30:(wander?9:5);
  for(int n=0;n<30;n++) {
    const int x=(first+30+((n&1)?-(n+1)/2:n/2))%30;
    const uint32_t done=a.mask[x];
    if(done==0x3fffffffu) continue;
    for(int y=0;y<30;y++) {
      if(done & (1u<<y)) continue;
      const int i=30*y+x;
      const int light=(a.priority[i>>2]>>((i&3)*2))&3;
      const int dist=int(fabsf(float(x-a.wetX))+fabsf(float(y-a.wetY)));
      const int score=light*26+int(((v+unsigned(37231*i))>>6)&15u)
                -(wander?int(fabsf(float(y-aim))):dist*2)
                +(wander && target==y/10?7:0)+(dist<=1?14:0);
      if(score>best) { best=score; pick=i; }
    }
    if(n>=count-1 && pick>=0) break;
  }
  if(pick<0) return;
  const int x=pick%30, y=pick/30;
  a.mask[x]|=1u<<y;
  a.pos++;
  a.wetX=uint8_t(x); a.wetY=uint8_t(y);
  const int hue=limit30(int(37+173*a.warmth+43*a.tone),12,245);
  Tint30 color=ink30(a,x,y,hue);
  if(beat && y>17) color=scale30(color,296);
  if(tick && y<11) color=blend30(color,{125,218,251},24);
  const uint32_t pigment=Grade63(s,.81f).mapRGB((uint32_t(color.r)<<16)|(uint32_t(color.g)<<8)|color.b);
  color=Tint30{uint8_t(pigment>>16),uint8_t(pigment>>8),uint8_t(pigment)};
  auto &z=a.canvas.px[pick];
  z=(z.r|z.g|z.b)?blend30(z,color,211):color;
}
static void paint30(Landscape30& a,const Env& s,const Bands& b,float dt,bool sounding) {
  if(sounding && dt>0.f && !SEGMENT.check1) {
    if(!a.ready) {
      geography30(a,b);
      a.wetX=a.sunX; a.wetY=a.sunY;
      a.kind=Lake30;
    }
    const Expression &e=s.music;
    const bool beat=mark30(s),mid=s.chordAge==0,high=s.sparkAge==0 || s.snapAge==0;
    hear30(a.ear,s,b,dt);
    const unsigned note=note30(b);
    const unsigned v=turn30(a.seed,note);
    const float tone=sat(.49f+.94f*e.low+.42f*e.body-.55f*e.note-.47f*e.voice-.37f*e.air);
    a.warmth=track(a.warmth,tone,dt,.62f,.62f);
    if(beat || mid || high) a.tone+=.16f*(float((v>>14)&255u)/255.f-a.tone);
    if(beat) a.budget|=1u;
    if(mid) a.budget|=2u;
    if(high) a.budget|=4u;
    // Once a subject is established, wait for a sustained change, then
    // paint into the old picture. Every previous pixel remains visible
    // until the brush explicitly revisits it.
    if(a.kind!=a.ear.scene && ((!a.chosen && (a.ear.vote>.22f || a.pos==0)) || a.ear.vote>11.f)) {
      a.kind=a.ear.scene; a.sketch=0;
      a.fold=1.5f*(a.ear.centre-a.ear.bass)+.4f*(a.tone-.5f);
      a.roll=1.16f*(a.warmth-.5f);
    }
    if(a.ear.time>=2.6f) a.chosen=true;
    if(a.sketch<30) sketch30(a);
    if(a.kind==Lake30 && (beat||high||mid)) {
      const int at=int((v>>8)%30u);
      a.power[at]=cap30(48+int(116*e.note+75*e.air+49*e.voice));
      if(high) a.stars[at]=uint8_t((v>>13)%unsigned(limit30(int(a.farY[at])-2,1,7)));
    }
    if(a.kind==Port30 && beat) {
      const int z=(v>>12)%10u;
      a.blocks[z]=uint8_t(limit30(int(16-6*e.low-2*e.body)+int((v>>17)%3u),8,16));
    }
    // A quick first glimmer, then individual marks earned by the music.
    const float flow=.41f*s.energy+.49f*e.swell+.30f*e.note+.19f*e.voice+.12f*e.air;
    const float events=(beat?.12f:0.f)+(mid?.038f:0.f)+(high?.031f:0.f);
    const bool firstLight=!a.pos && !a.layer;
    // Only affect the rate of *new* marks. Old colour never dims.
    const float touch=.91f+.15f*pace30(e.stage)+.28f*opening30(e.stage);
    a.flow+=tempo30()*(dt*flow+events)*touch*((a.pos<32u && !a.layer)?1.8f:1.f);
    if(firstLight || a.sketch==30) {
      for(unsigned j=0;j<4 && a.flow>=1.f;j++) {
        a.flow-=1.f;
        unsigned what=0;
        for(unsigned n=0;n<3 && a.budget;n++) {
          const unsigned candidate=1u<<a.hand;
          a.hand=uint8_t((a.hand+1)%3u);
          if(a.budget&candidate) { what=candidate; break; }
        }
        a.budget=uint8_t(a.budget&~what);
        daub30(a,s,v^unsigned(31971*j),what==1u,what==2u,what==4u);
        if(firstLight || a.sketch<30) break;
      }
    }
    if(a.flow>2.f) a.flow=2.f;
  }
  if(!a.ready) { SEGMENT.fill(BLACK); return; }
  present30(a.canvas,256);
}

// New seeds read the current phrase. Mature shoots keep their old shape.
// A daughter inherits its parent's colour, never a timer-selected species.
struct Shoot30 {
  float growth,open,age,charge,dry;
  int8_t x[25],swivel;
  uint8_t goal,started,tone,species;
};
struct Seed30 { float x,y,dx,dy; uint8_t tone; };
struct Garden30 {
  Page30 canvas;
  Ear30 ear;
  Shoot30 sprout[5];
  Seed30 motes[10];
  float soil,feed,air,flight,fromX,fromY,wing,jump;
  uint32_t seed;
  uint8_t child,target;
  bool pending,started;
};
static Tint30 petal30(int tone) {
  static constexpr Tint30 petals[7]={{255,24,76},{253,76,15},{99,38,254},
                                    {8,165,251},{249,18,178},{226,134,9},{12,215,164}};
  return petals[tone%7];
}
static void scatter30(Garden30& a,int x,int y,int tone,uint32_t v) {
  for(auto &p:a.motes) if(p.dy==0.f) {
    p.x=x; p.y=y; p.dx=(int(v%17u)-8)*.45f;
    p.dy=2.7f+float((v>>8)%9u)*.5f;
    p.tone=uint8_t(tone);
    return;
  }
}
static void flower30(Page30& page,int x,int y,int tone,float open,float light,float tilt) {
  const Tint30 petal=petal30(tone);
  Tint30 tip=blend30(petal,{255,216,142},int(85.f*light));
  const int bri=int(137.f+94.f*light);
  if(open<.2f) {
    glow30(page,x,y,tip,bri);
    add30(page,x,y-1,petal,int(49+open*420.f));
    return;
  }
  const int q=int(open*171.f);
  // Individual flowers: a bell, a small star or a round blossom.
  if(tone==1 || tone==6) {
    add30(page,x,y-2,petal,int(q*.63f));
    for(int d=-1;d<=1;d+=2) {
      add30(page,x+d,y-2,tip,q);
      add30(page,x+d,y-1,petal,q);
      add30(page,x+d,y,petal,int(.83f*q));
      add30(page,x+2*d,y-2,petal,int(.40f*q));
    }
    add30(page,x,y-1,{255,174,31},int(q*1.25f));
    glow30(page,x,y,petal,bri);
    return;
  }
  if(tone==0 || tone==3) {
    for(int d=-1;d<=1;d+=2) {
      add30(page,x+2*d,y-1,tip,q);
      add30(page,x+d,y-1,petal,bri);
      add30(page,x+d,y,petal,q);
      add30(page,x+d,y-2,petal,q);
      add30(page,x,y-1+2*d,tip,q);
    }
    glow30(page,x,y-1,{255,228,104},bri);
    add30(page,x,y-1,{252,254,175},int(118.f*light));
    return;
  }
  const int skew=int(tilt*1.3f);
  for(int d=-1;d<=1;d+=2) {
    add30(page,x+d,y,tip,q);
    add30(page,x+d,y-1,petal,int(1.05f*q));
    add30(page,x+2*d,y-1+skew*d,tip,int(q*open));
    add30(page,x+d,y+1,petal,int(q*.72f));
    add30(page,x+2*d,y,petal,int(q*.36f));
  }
  add30(page,x,y-2,tip,q);
  add30(page,x,y-1,petal,bri);
  glow30(page,x,y,{255,194,61},bri);
  add30(page,x,y,{255,253,202},int(206.f*light));
}
static int base30(int k) { return 3+6*k-k/3; }
static int room30(const Garden30& a) {
  static constexpr uint8_t order[5]={2,0,4,1,3};
  for(unsigned j=0;j<5;j++) {
    int k=order[j];
    if(!a.sprout[k].started) return k;
  }
  return -1;
}
static void sprout30(Garden30& a,int k,unsigned v,bool child) {
  Shoot30& g=a.sprout[k];
  g=Shoot30{};
  g.started=1;
  g.x[0]=int8_t(base30(k)+int((v>>3)%3u)-1);
  g.tone=uint8_t(child?(a.child+1+(v>>7)%2u)%7u:((v>>11)+k*2u)%7u);
  for(unsigned n=0;n<5;n++) {
    bool found=false;
    for(const auto &f:a.sprout) if(&f!=&g && f.started && f.tone==g.tone) found=true;
    if(!found) break;
    g.tone=(g.tone+3u)%7u;
  }
  g.goal=uint8_t((k==2?19:((k==0||k==4)?13:8))+(v>>6)%4u);
  g.species=a.ear.scene;
  g.swivel=(v&1u)?1:-1; g.growth=.10f; g.charge=1.6f;
}
static Tint30 reef30(uint8_t kind,int t) {
  const Tint30 f=petal30(t);
  if(kind==Port30) return blend30({255,78,32},f,139);
  if(kind==Glass30) return blend30({128,38,255},f,165);
  if(kind==Silk30) return blend30({18,205,224},f,155);
  return f;
}
// Draw a small branch only as its parent grows past the node.
static void limb30(Page30 &p,const Shoot30& g,int x,int y,int k,int j,int h,
                   int strength,int lift,float wind) {
  const int m=j+2*k, sign=((m>>1)&1)?1:-1;
  const Tint30 tint=reef30(g.species,g.tone);
  if(g.species==Pine30 || g.species==Port30) {
    if(j<3 || (m%3)!=0) return;
    const bool tree=g.species==Pine30;
    const int side=((m/3)&1)?-1:1;
    const Tint30 wood=tree?Tint30{61,131,75}:blend30(tint,{34,44,170},82);
    const int spread=h-j;
    if(spread<1) return;
    const int length=limit30(spread,1,tree?4:3);
    int xx=x;
    for(int q=1;q<=length;q++) {
      xx=x+side*(q>2?(tree?3:2):q);
      add30(p,xx,y-q+1,wood,strength*2/3+lift);
      if(q>1) add30(p,xx,y-q,wood,strength/2+lift);
    }
    const int yy=y-length;
    if(tree) {
      add30(p,xx-side,yy,{19,165,73},strength/2+lift);
      add30(p,xx,yy-1,{47,207,88},strength*2/3+lift);
      add30(p,xx+side,yy,{5,121,99},strength/2);
      if(spread>4) glow30(p,xx,yy,tint,100+lift);
    } else {
      glow30(p,xx,yy,tint,strength*2/3+lift);
      if(spread>=4) {
        add30(p,xx+side,yy-1,{42,222,238},115+lift);
        add30(p,xx,yy-1,tint,132);
      }
    }
  } else if(g.species==Silk30) {
    if(j<3 || (j&1) || j>=h-1) return;
    for(int d=-1;d<=1;d+=2) {
      add30(p,x+d,y-1,{12,121,151},strength/2+lift);
      add30(p,x+2*d,y-2,tint,strength/2+lift);
      if((j+2*k)%4==0) add30(p,x+3*d,y-2-int(wind*.95f),{68,195,222},strength/3+lift);
    }
  } else if((m%4)==2 && j<h-1) {
    const bool fungi=g.species==Glass30;
    const int side=(m%8==2?-1:1);
    Tint30 c=fungi?Tint30{86,38,224}:Tint30{20,167,66};
    add30(p,x+side,y-1,c,strength*2/3+lift);
    add30(p,x+side,y,c,strength/3+lift);
    add30(p,x+2*side,y-1,c,strength/2+lift);
    add30(p,x+2*side,y-2,fungi?tint:Tint30{22,220,117},strength/2+lift);
    if(fungi) add30(p,x+sign,y-2,tint,strength/2);
  }
}
static void crown30(Page30& p,const Shoot30& g,int x,int y,float light,float wind) {
  const float open=g.open*(.82f+.18f*light);
  const Tint30 tint=reef30(g.species,g.tone);
  const int q=int(225.f*open);
  if(g.species==Lake30) { flower30(p,x,y,g.tone,open,light,wind); return; }
  if(open<.14f) { glow30(p,x,y,tint,141+int(82*light));return; }
  if(g.species==Glass30) {
    // Domed caps, a luminous underside, small contrasting spots.
    for(int u=-3;u<=3;u++) {
      const int j=u<0?-u:u;
      const int d=j==3?0:(j==2?1:2);
      for(int v=0;v<=d;v++) add30(p,x+u,y-v,tint,v==0?q/2:q);
      add30(p,x+u,y,{39,204,238},q*3/4);
      if(j==1) add30(p,x+u,y-2,{255,174,94},q*2/3);
    }
    glow30(p,x,y+1,{215,152,255},int(q*(.5f+.48f*light)));
  } else if(g.species==Pine30) {
    for(int u=-2;u<=2;u++) {
      const int j=u<0?-u:u;
      add30(p,x+u,y,{6,175,88},q);
      add30(p,x+u,y-1,{11,101,121},q);
      if(j<2) add30(p,x+u,y-2,{78,183,76},q);
      if(j==2) add30(p,x+u,y+1,{14,105,66},q);
    }
    glow30(p,x,y-1,tint,q);
    add30(p,x-1,y,tint,q*3/4);
    add30(p,x+1,y-2,{134,244,105},q*3/5);
  } else if(g.species==Port30) {
    for(int d=-1;d<=1;d+=2) {
      add30(p,x+d,y-1,tint,q);
      glow30(p,x+2*d,y-2,blend30(tint,{251,118,55},89),q);
      add30(p,x+2*d,y-3,{52,217,244},q*2/3);
    }
    add30(p,x,y-1,tint,q);
    glow30(p,x,y-2,{252,185,67},q);
  } else {
    for(int d=-1;d<=1;d+=2) {
      add30(p,x+2*d,y,tint,q);add30(p,x+d,y,tint,q*2/3);
      add30(p,x+d,y-d,tint,q);
      add30(p,x,y+2*d,{69,190,228},q);
      add30(p,x-d,y-d,tint,q);
    }
    glow30(p,x,y,{244,255,177},q);
  }
}
// A high phrase wakes a small visitor. A bass attack makes it dart. Its
// trajectory follows the envelopes; no path advances during a pause.
static void guest30(Garden30& a,const Env& s,float dt,bool tick,bool beat) {
  const auto &h=a.ear;
  const auto &e=s.music;
  if((tick || beat) && h.time>3.f) a.jump=1.f;
  a.jump=track(a.jump,0.f,dt,3.f,3.f);
  if(h.time<3.f) return;
  const float wing=quickSine(a.wing);
  const int x=15+int(11.25f*quickSine(a.air));
  const int y=4+int(2.23f*quickSine(a.air*2.f)+1.2f*e.low-1.6f*a.jump);
  auto &p=a.canvas;
  const int q=int((93+92*e.voice+64*a.jump)*sat((h.time-3.f)*.55f));
  if(h.scene==Port30) {
    const int dir=quickCosine(a.air)>0?1:-1;
    for(int k=-1;k<=1;k++) {
      add30(p,x+k,y,{18,155,251},q);
      add30(p,x+k,y-1,{35,92,181},q);
    }
    add30(p,x+dir,y,{255,241,162},q);
    add30(p,x-2*dir,y-1,{68,211,240},q);
    add30(p,x-2*dir,y+1,{68,211,240},q);
    glow30(p,x,y,{105,208,198},q/2);
  } else if(h.scene==Glass30) {
    glow30(p,x,y,{116,235,255},q);
    int j=quickCosine(a.air)>0?-1:1;
    add30(p,x+j,y,{42,75,242},q*2/3);
    add30(p,x+2*j,y+1,{133,22,242},q/2);
    glow30(p,29-x,7-y,{249,55,167},q*2/3);
  } else {
    const Tint30 c=h.scene==Pine30?Tint30{255,89,29}:Tint30{249,58,197};
    glow30(p,x,y,{255,242,104},q*2/3);
    for(int d=-1;d<=1;d+=2) {
      add30(p,x+d,y-1,c,q);
      add30(p,x+d,y+1,c,q*2/3);
      if(wing>-.07f) {
        add30(p,x+2*d,y-1,c,q); add30(p,x+2*d,y,{18,177,242},q);
        if(wing>.60f) add30(p,x+2*d,y-2,{252,174,90},q);
      }
    }
  }
}
static void life30(Garden30& a,const Env& s,const Bands& b,float dt,bool sounding) {
  if(s.visible<=0.f) { SEGMENT.fill(BLACK); return; }
  const Expression &e=s.music;
  const bool stroke=sounding && mark30(s);
  const bool melody=sounding && s.chordAge==0;
  const bool twinkle=sounding && (s.sparkAge==0 || s.snapAge==0);
  const float seconds=sounding?dt:0.f;
  const float grow=.26f+.74f*(SEGMENT.speed*(1.f/96.f))*(SEGMENT.speed*(1.f/96.f));
  const float life=seconds*grow;
  const float surge=fmaxf(s.hit,rollPulse(s,167.f));
  const float breeze=(.26f*e.low+.82f*e.note+1.15f*e.voice+.62f*e.air)*
                     (.80f+.34f*pace30(e.stage)+.45f*opening30(e.stage));
  a.air=wrap(a.air+seconds*(.18f+.36f*breeze),tau);
  a.wing=wrap(a.wing+seconds*(3.25f+8.9f*e.air+4.4f*e.note+5.f*s.spark),tau);
  const unsigned tone=note30(b);
  if(sounding && dt>0.f) {
    hear30(a.ear,s,b,dt);
    a.soil+=life*(s.energy*.31f+.46f*e.low+e.body*.26f+e.note*.41f+.39f*e.voice+.38f*e.air);
    a.soil+=grow*((stroke?.38f:0.f)+(melody?.06f:0.f));
    a.feed=fminf(2.f,a.feed+seconds*(e.voice+e.air+e.low*.42f));
    if(a.pending) {
      // The seed actually travels to an empty root. Sound powers the trip.
      a.flight+=seconds*(.33f+.23f*e.note+.32f*e.air+.18f*e.low)+ (stroke?.044f:0.f);
      if(a.flight>=1.f) {
        sprout30(a,a.target,turn30(a.seed,tone),true);
        a.flight=0.f; a.pending=false; a.soil=0.f;
      }
    } else if(!a.started || a.soil>3.9f) {
      const auto v=turn30(a.seed,tone);
      const int slot=room30(a);
      if(slot>=0) {
        sprout30(a,slot,v,false); a.started=true;
      } else {
        int victim=-1;
        bool busy=false;
        for(int k=0;k<5;k++) {
          const auto &g=a.sprout[k];
          if(g.dry>0.f) busy=true;
          const bool replace=g.species!=a.ear.scene && a.ear.vote>5.f;
          if(g.open>.42f && g.age>(replace?14.f:32.f) &&
             (victim<0 || g.age>a.sprout[victim].age)) victim=k;
        }
        if(!busy && victim>=0) a.sprout[victim].dry=.01f;
      }
      a.soil=0.f;
    }
  }
  Page30& page=a.canvas;
  memset(&page,0,sizeof(Page30));
  const Tint30 bed=a.ear.scene==Port30?Tint30{16,60,196}:(a.ear.scene==Glass30?Tint30{68,37,187}:Tint30{4,111,161});
  for(int x=0;x<30;x++) {
    const float fall=waveSin(x*.12f+a.air/tau);
    const int q=int(25+20*fall+62*surge+28*e.low);
    add30(page,x,29,bed,q);add30(page,x,28,{3,124,96},q>>1);
  }
  float crest[2]={-10.f,-10.f};
  for(int j=0;j<2;j++) {
    const Wave &w=s.pulse[j];
    if(w.level>0.f) crest[j]=1.f+(w.radius-4.23f)*1.32f;
  }
  for(int k=0;k<5;k++) {
    auto &g=a.sprout[k]; if(!g.started) continue;
    const unsigned v=tone^(a.seed>>3)^unsigned(19*k);
    const float wind=quickSine(a.air+float(k)*1.9f);
    if(stroke) g.charge=fminf(2.6f,g.charge+grow*(s.repeatHit?.19f:.33f));
    if(melody) g.charge=fminf(2.6f,g.charge+grow*.09f);
    const float push=fminf(g.charge,life*3.1f);
    g.charge-=push;
    g.age=fminf(300.f,g.age+life*(.38f+.47f*e.low+.24f*e.voice+.34f*e.note+.22f*e.body+.24f*e.air));
    int prior=int(g.growth);
    const int base=base30(k);
    if(g.dry>0.f) {
      g.dry+=life;
      g.open=fmaxf(0.f,g.open-life*.71f);
      g.growth=fmaxf(0.f,g.growth-life*(2.5f+3.1f*s.energy));
      if(g.growth<.01f) {
        g.started=0; a.target=uint8_t(k); a.pending=true; a.flight=0.f;
        int parent=-1;
        for(int u=0;u<5;u++) if(u!=k && a.sprout[u].started &&
            (parent<0 || a.sprout[u].open>a.sprout[parent].open)) parent=u;
        if(parent>=0) {
          const auto &p=a.sprout[parent];a.child=p.tone;
          a.fromX=p.x[int(p.growth)];a.fromY=27-int(p.growth);
        } else { a.fromX=base; a.fromY=26; a.child=g.tone; }
        continue;
      }
    } else {
      g.growth=fminf(float(g.goal),g.growth+push+life*(.40f*e.low+.43f*e.body+
                   .64f*e.note+.58f*e.voice+.48f*s.energy+.29f*e.air));
      if(g.growth>=g.goal) {
        const float feed=.21f*e.low+.20f*e.note+.35f*e.voice+.37f*e.air+.14f*s.energy;
        g.open=sat(g.open+feed*life+grow*((twinkle?.073f:0.f)+(stroke?.037f:0.f)));
      }
    }
    const int h=int(g.growth);
    if(g.age<2.1f) g.species=a.ear.scene;
    for(int j=prior+1;j<=h;j++) {
      const int prev=g.x[j-1];
      if(j%3==0) g.swivel=(b.bins[5]+b.bins[6]>b.bins[8]+b.bins[9]?1:-1)*(k%2?1:-1);
      const int shift=(j%3==1 || (j%3==2 && (v&7u)==2u)) ? g.swivel:0;
      const int next=prev+shift;
      if(next<=base-2 || next>=base+2) g.swivel=-g.swivel;
      g.x[j]=int8_t(limit30(next,base-2,base+2));
    }
    const int rootX=g.x[0];
    const int dim=g.dry>0.f?142:239;
    const int bend=int(wind*(.53f+.86f*e.voice+.7f*s.chord));
    int x=rootX;
    for(int side=-1;side<=1;side+=2) {
      add30(page,rootX+side,28,{4,160,103},int(48+133*surge));
      add30(page,rootX+2*side,29,{9,211,162},int(21+91*surge));
    }
    glow30(page,rootX,27,{16,236,132},int(69+144*surge));
    int prev=rootX;
    Tint30 stem=blend30({0,106,108},{36,230,106},int(35+127.f*e.note+57.f*wind));
    if(g.species==Glass30) stem={86,68,227};
    if(g.species==Port30) stem=blend30({10,84,187},petal30(g.tone),123);
    if(g.species==Silk30) stem={17,131,213};
    if(g.species==Pine30) stem={92,120,54};
    for(int j=1;j<=h;j++) {
      x=int(g.x[j])+(j>h-4 && j>5?bend:0);
      const int y=27-j;
      const float wave=fmaxf(ridge(float(j)-crest[0],3.05f),ridge(float(j)-crest[1],2.65f));
      const int boost=int(137.f*wave);
      add30(page,x,y,stem,dim*3/5+boost);
      add30(page,x,y,{123,165,34},boost);
      if(prev!=x) add30(page,prev,y,stem,dim/3);
      limb30(page,g,x,y,k,j,h,dim,boost,wind);
      prev=x;
    }
    const int y=27-h;
    const float flash=sat(.17f+.3f*e.voice+.51f*s.spark+.54f*s.snap+.37f*surge+.18f*e.air);
    if(g.dry>0.f) add30(page,x,y,{199,88,17},150);
    else crown30(page,g,x,y,flash,wind);
    if(twinkle && g.open>.38f && a.feed>.27f && ((unsigned(k)+(tone>>8))%3u!=1)) {
      scatter30(a,x,y-1,g.tone,v); a.feed=0.f;
    }
    if(stroke && g.open>.6f && g.dry>0.f) scatter30(a,x,y-1,g.tone,v);
  }
  if(a.pending) {
    float q=a.flight;
    int x=int(.5f+a.fromX+(float(base30(a.target))-a.fromX)*q);
    int y=int(.5f+a.fromY+(27.f-a.fromY)*q-11.f*q*(1.f-q));
    glow30(page,x,y,{255,243,162},242);
    add30(page,x-1,y-1,petal30(a.child),107);
  }
  for(auto &p:a.motes) if(p.dy>0.f) {
    p.y-=seconds*p.dy*(.43f+1.30f*e.air+.63f*e.voice);
    p.x+=seconds*(p.dx+2.25f*quickSine(a.air+p.y*.41f));
    if(p.y<-.4f || p.x<-.5f || p.x>29.5f) { p.dy=0; continue; }
    const int x=int(p.x+.5f),y=int(p.y+.5f);
    glow30(page,x,y,blend30(petal30(p.tone),{190,255,255},110),int(113+86*e.air));
  }
  guest30(a,s,seconds,twinkle,stroke);
  const Grade63 grade(s,.70f);
  present30(page,unsigned(256.f*s.visible+.5f),&grade);
}

// Segments are allocated once by WLED. Do not copy a full canvas to the
// ESP32 stack. No flash writes, file I/O, global shared image or task.
template<class Work>
static void studioFrame(uint8_t id,void (*draw)(Work&,const Env&,const Bands&,float,bool)) {
  static_assert(sizeof(Work)+sizeof(Env)<=3920u,"C.K segment RAM");
  if(!SEGENV.allocateData(sizeof(Work)+sizeof(Env))) FX_FALLBACK_STATIC;
  uint8_t *base=SEGENV.data;
  if(!base) FX_FALLBACK_STATIC;
  Env& s=*reinterpret_cast<Env*>(base);
  Work& work=*reinterpret_cast<Work*>(base+sizeof(Env));
  const uint32_t now=strip.now;
  const bool first=SEGENV.call==0;
  if(first) {
    reset(s,id,now);
    memset(&work,0,sizeof(Work));
  }
  const Bands b=listen();
  const uint32_t gap=now-s.last;
  const bool fresh=first || (gap>0 && gap<=300u && s.inputKind==b.kind);
  advance(s,b,id,now,first);
  draw(work,s,b,fminf(0.10f,gap*.001f),fresh && b.kind && s.awake && s.lastAudio==now);
}
static void studioRender(uint8_t id) {
  if(id==modePaint) studioFrame<Landscape30>(id,paint30);
  else studioFrame<Garden30>(id,life30);
}

// C.K Zaćmienie. The dark limb hides the far side of a tilted orbit.
// A low onset starts two fronts travelling around the limb. A second
// onset inside 270 ms fires a separate plume, without retriggering BPM.
// Only the last two real events are kept, independently per segment.
struct EclipseFront {
  uint32_t born;
  float start, level, sector;
  bool pair;
};
struct EclipseState {
  Env env;
  EclipseFront wave[2];
  float roll, heat, tilt, inclination, flare;
};
struct EclipseRay {
  float reach, hot, wave, hue, jet;
};
static constexpr int eclipseBins=128;
struct EclipseField {
  float phase, bass, note, air, voice, drift, burst, energy, flicker;
  float pos[2], step[2], gain[2], plume[2], shift[2], spoke[2];
  float rim, glow, glint, flash, ca, sa, width, invWidth, axis, rockX,rockY;
  Ink edge, cold, beam, hot, halo;
};
static inline float arcEclipse(float turn) {
  turn=fabsf(turn);
  return turn>.5f ? 1.f-turn : turn;
}
static inline float eclipseAngle30(int x,int y,int k) {
  const int a=x<15?14-x:x-15,b=y<15?14-y:y-15;
  float f=gridTurn[k]*(1.f/65536.f);
  if(a<b) f=.25f-f;
  if(x<15) f=.5f-f;
  return y<15?1.f-f:f;
}
static inline float eclipseAngle(float dx,float dy) {
  const float a=fabsf(dx),b=fabsf(dy);
  if(a+b<.001f) return 0.f;
  const float t=lowOf(a,b)/highOf(a,b);
  float f=t*(.125f+.0435f*(1.f-t));
  if(a<b) f=.25f-f;
  if(dx<0.f) f=.5f-f;
  return dy<0.f?1.f-f:f;
}
static void eclipseUpdate(EclipseState& a,const Bands& b,float dt,bool fresh) {
  Env& s=a.env; const auto &e=s.music;
  if(!fresh || !s.awake) { a.wave[0]=a.wave[1]=EclipseFront{}; return; }
  if(s.lastAudio!=s.last) return;
  const float bottom=sat(.47f*e.low+.90f*s.bass);
  const float high=sat(.69f*e.air+.63f*s.treble+.25f*s.sheen);
  const float tone=sat(.52f+.91f*bottom-.65f*e.voice-.54f*high-.28f*e.note);
  a.heat=track(a.heat,tone,dt,1.90f,1.35f);
  a.tilt=track(a.tilt,sat(.73f*e.voice+.42f*e.note+.19f*s.chord),dt,3.8f,2.1f);
  a.inclination=track(a.inclination,sat(.77f*e.body+.24f*e.voice+.31f*s.snap),dt,3.6f,2.5f);
  a.roll=wrap(a.roll+dt*(s.speed*.81f+(s.backwards?-1.f:1.f)*(.21f*e.note+.56f*e.voice+.38f*high)),tau);
  if(s.sparkAge==0 || s.snapAge==0) {
    int peak=10;
    for(int k=11;k<=15;k++) if(b.bins[k]>b.bins[peak]) peak=k;
    a.flare=wrap(a.roll/tau+.128f*(peak-10)+.06f,1.f);
  }
  if(mark30(s)) {
    const bool paired=a.wave[0].level>0.f && s.last-a.wave[0].born<270u;
    a.wave[1]=a.wave[0];
    const float launch=paired ? wrap(a.wave[1].start+.48f+.04f*s.mid,1.f) :
       wrap(a.roll/tau+.065f+.21f*(b.body-b.vocal),1.f);
    const float speed=1.f/fminf(535.f,fmaxf(280.f,.83f*s.period));
    const float power=.60f+.23f*s.pulse[0].level+.17f*sat(s.zoomPeak+bottom);
    a.wave[0]={s.last,launch,power,speed,paired};
  }
}
static void eclipsePrepare(EclipseField& f,const EclipseState& a) {
  const auto& s=a.env;const auto& m=s.music;
  f.phase=a.roll/tau;
  f.drift=m.drift/tau;
  f.bass=sat(.56f*m.low+.69f*s.bass);
  f.note=m.note; f.air=m.air; f.voice=m.voice; f.energy=s.energy;
  f.flicker=sat(.77f*s.spark+.52f*s.snap+.37f*s.sheen);
  f.burst=0.f;
  for(int j=0;j<2;j++) {
    const auto& v=a.wave[j];
    const float age=v.level>0.f?float(s.last-v.born):10000.f;
    const float t=sat(age*v.sector);
    f.pos[j]=v.start;
    f.step[j]=.5f*t;
    f.gain[j]=v.level*(1.f-smooth((t-.58f)*2.38f))*(j?.76f:1.f);
    f.plume[j]=v.pair && SEGMENT.check3?v.level*(1.f-smooth(age*(1.f/298.f))):0.f;
    f.shift[j]=age*.024f;
    f.spoke[j]=v.level*(1.f-smooth(age*(1.f/448.f)));
    f.burst=highOf(f.burst,v.level*(1.f-smooth(age*(1.f/144.f))));
  }
  f.rim=6.30f+1.24f*f.bass+.97f*f.burst+.28f*s.zoom;
  f.glow=s.visible*house30(s)*(.34f+.40f*s.energy+.21f*m.swell+.18f*f.burst);
  const float spin=-.58f+.40f*quickSine(a.roll)+.55f*(a.tilt-.45f);
  f.ca=quickCosine(spin); f.sa=quickSine(spin);
  f.axis=12.74f+.59f*f.bass+.58f*f.burst;
  f.width=2.41f+1.18f*a.inclination+.65f*a.tilt;
  f.invWidth=f.axis/f.width;
  // A real orbit in the ring plane. Only the near half is allowed
  // to cross the planet. The moving knot vanishes into the occultation.
  f.rockX=f.axis*quickCosine(a.roll*2.f+.30f);
  f.rockY=f.width*quickSine(a.roll*2.f+.30f);
  f.glint=a.flare; f.flash=SEGMENT.check3?highOf(s.flash,f.burst):0.f;
  // Cross two short colour ramps through violet rather than mixing
  // complementary colours to grey on music with a broad spectrum.
  const float cool=smooth((a.heat-.17f)*3.16f);
  const float warm=smooth((a.heat-.42f)*2.12f);
  f.cold=mixInk(mixInk({.012f,.16f,.98f},{.32f,.018f,.84f},cool),{.82f,.01f,.14f},warm);
  f.hot=mixInk(mixInk({.015f,.98f,.91f},{.88f,.021f,.52f},cool),{1.f,.43f,.008f},warm);
  f.edge=mixInk(mixInk({.01f,.42f,1.f},{.51f,.015f,1.f},cool),{1.f,.084f,.018f},warm);
  f.beam=mixInk(mixInk({1.f,.38f,.016f},{.023f,.51f,1.f},smooth((a.heat-.18f)*5.5f)),
                {.018f,.99f,.87f},warm);
  f.halo=mixInk({.12f,.011f,.77f},{.72f,.009f,.22f},a.heat);
}
// Index the corona by direction, so a long solar filament keeps a
// common source along its full length. All angles here are in turns.
static EclipseRay eclipseRay(const EclipseField& f,float u) {
  EclipseRay p{};
  for(int j=0;j<2;j++) {
    if(f.gain[j]<=0.f && f.plume[j]<=0.f) continue;
    const float d=arcEclipse(u-f.pos[j]);
    p.wave+=f.gain[j]*ridge(d-f.step[j],.061f);
    p.jet+=f.plume[j]*ridge(d,.046f);
  }
  const float a=waveSin(3.f*u-f.phase+.27f*f.voice);
  const float b=waveSin(7.f*u+2.f*f.drift+.20f*a);
  const float c=waveSin(16.f*u-3.f*f.phase+.19f*b);
  const float d=waveSin(23.f*u+2.f*f.phase+.14f*c);
  const float glint=f.flicker*ridge(arcEclipse(u-f.glint),.051f);
  const float blaze=sat(.30f+.31f*a+.25f*b+.23f*c+.18f*d);
  p.hot=.16f+.84f*blaze+.76f*glint+.65f*p.wave;
  p.reach=1.77f+(.75f+f.voice+f.energy)*blaze*(1.15f+.42f*c)
          +.72f*f.bass+2.29f*p.wave+2.4f*glint+5.25f*p.jet;
  p.hue=sat(.53f+.38f*a+.23f*b+.14f*c+f.note*.26f);
  return p;
}
static Ink eclipseLimb(const EclipseField& f,const EclipseRay& p,float d,float r) {
  const Ink white{1.f,.87f,.82f};
  Ink ink{};
  {
    const float outer=highOf(0.f,d);
    const float shine=ridge(outer,p.reach)*smooth((d+1.24f)*1.12f);
    const float limb=ridge(d,1.32f);
    const float thread=ridge(d,.77f);
    const Ink flame=mixInk(f.cold,f.hot,p.hue);
    ink=f.halo*(.14f*ridge(d-1.4f,5.6f)*smooth(d+1.f)) +
        flame*(shine*(.18f+.68f*p.hot+.38f*p.wave)+limb*.24f) +
        f.edge*(limb*(.46f+.42f*p.hot+.37f*f.flash)) +
        white*(thread*(.066f+.21f*p.hot+.23f*f.flash)+shine*p.wave*(.12f+.25f*f.flash));
    // A close pair sends a brighter tongue out from the second impact.
    if(p.jet>.001f)
      ink=ink+(Ink{1.f,.49f,.095f}+white*.28f)*(p.jet*ridge(d-3.1f,5.6f)*smooth(d+1.f)*1.26f);
    if(d>.15f) {
      float echo=0.f;
      for(int j=0;j<2;j++) if(f.spoke[j]>0.f)
        echo+=f.spoke[j]*ridge(r-7.9f-f.shift[j],1.29f);
      ink=ink+mixInk(f.edge,f.hot,p.hue)*(echo*(.23f+.31f*p.hot+.37f*p.wave));
    }
  }
  return ink;
}
static Ink eclipseOrbit(const EclipseField& f,float x,float y,float d,Ink old) {
  // Closest distance to the projected ellipse, estimated along its
  // normal. Smooth the rear arc at the silhouette, overdraw the front.
  const float u=x*f.ca+y*f.sa, v=y*f.ca-x*f.sa;
  const float front=smooth(.56f+v*.95f);
  const float show=front+(1.f-front)*smooth(d+.30f);
  if(show<=0.f || fabsf(v)>f.width+3.0f || fabsf(u)>f.axis+3.0f) return old;
  const float yy=v*f.invWidth;
  const float q=u*u+yy*yy-f.axis*f.axis;
  const float ny=yy*f.invWidth;
  const float z=q*q/(4.f*(u*u+ny*ny)+.01f);
  const float spine=sat(1.f-z*1.36f), edge=sat(1.f-z*.254f);
  const float distX=u-f.rockX,distY=v-f.rockY;
  const float star=sat(1.f-(distX*distX+distY*distY)*.18f);
  const float line=spine*spine, mist=edge*edge;
  const float near=.47f+.53f*front;
  const float level=near*(.86f+.31f*f.note+.20f*f.flash);
  Ink arc=f.beam*((.53f*mist+1.11f*line)*level)+
      Ink{.84f,.90f,1.f}*(line*(.18f+.28f*f.air)*near+star*star*(1.10f+f.flicker));
  return old*(1.f-.92f*mist*front)+arc*show;
}
static void eclipse30() {
  constexpr size_t fast=sizeof(EclipseState)+sizeof(EclipseRay)*eclipseBins;
  static_assert(fast<=3920u,"Eclipse segment RAM");
  const bool first=SEGENV.call==0;
  const bool cache=first && SEGENV.allocateData(fast);
  if(!cache && !SEGENV.allocateData(sizeof(EclipseState))) FX_FALLBACK_STATIC;
  uint8_t* storage=SEGENV.data;
  if(!storage) FX_FALLBACK_STATIC;
  EclipseState& a=*reinterpret_cast<EclipseState*>(storage);
  Env& s=a.env;
  const uint32_t now=strip.now;
  if(first) {
    a=EclipseState{};
    reset(s,modeEclipse,now);
    s.hasCanvas=cache;
    a.heat=.45f;
  }
  const Bands b=listen();
  const uint32_t gap=now-s.last;
  const bool fresh=first || (gap<=300u && s.inputKind==b.kind);
  advance(s,b,modeEclipse,now,first);
  if(first || gap!=0u || !fresh) eclipseUpdate(a,b,lowOf(.10f,gap*.001f),fresh);
  if(s.visible<=0.f) { SEGMENT.fill(BLACK); return; }
  EclipseField f{};
  eclipsePrepare(f,a);
  EclipseRay* rays=s.hasCanvas?reinterpret_cast<EclipseRay*>(storage+sizeof(EclipseState)):nullptr;
  if(rays) for(int k=0;k<eclipseBins;k++) rays[k]=eclipseRay(f,float(k)/eclipseBins);
  const int w=SEG_W,h=SEG_H;
  const bool grid=(w==30 && h==30), orbit=SEGMENT.check1;
  const float scale=30.f/float(w<h?w:h);
  const Colour light{1.f,0.f,0.f,f.glow};
  const Grade63 filter(s);
  for(int iy=0;iy<h;iy++) {
    const float y=(iy-(h-1)*.5f)*scale;
    for(int ix=0;ix<w;ix++) {
      const float x=(ix-(w-1)*.5f)*scale;
      const int k=grid?gridIndex(ix,iy):0;
      const float r=grid?gridRadius[k]:sqrtf(x*x+y*y), d=r-f.rim;
      Ink c{};
      if(d>=-1.6f) {
        const float u=grid?eclipseAngle30(ix,iy,k):eclipseAngle(x,y);
        const int index=int(.5f+u*eclipseBins)&(eclipseBins-1);
        const EclipseRay p=rays?rays[index]:eclipseRay(f,float(index)/eclipseBins);
        c=eclipseLimb(f,p,d,r);
        if(d>3.f) {
          const uint32_t noise=(unsigned(ix+iy*w)*2654435761u)^(unsigned(iy)*1103515245u);
          if((noise>>24)<10u) {
            const float dot=.048f+f.air*.28f+f.flicker*ridge(arcEclipse(u-f.glint),.18f);
            c=c+f.beam*(dot*(.36f+.0025f*((noise>>5)&255u)));
          }
        }
      }
      if(orbit) c=eclipseOrbit(f,x,y,d,c);
      SEGMENT.setPixelColorXY(ix,iy,filter.mapRGB(light.pixel(c)));
    }
  }
}

// C.K Realizator 5.6. A suspended light above an arched stage, three
// diffraction fans in black air, and two independent waves on the floor.
// Geometry is evaluated once per row. Only the moving lights need handedness.
static inline __attribute__((always_inline)) float beam30(float x,float axis,float inv) {
  const float d=(x-axis)*inv;
  const float v=sat(1.f-d*d);
  const float q=sat(1.f-.12f*d*d);
  return v*v+.094f*q*q;
}
static inline Ink dyes60(unsigned style,bool alternate) {
  static constexpr Ink duo[5][2]={
   {{.032f,.53f,1.f},{1.f,.04f,.36f}},
   {{1.f,.070f,.015f},{1.f,.62f,.039f}},
   {{.015f,1.f,.71f},{.145f,.12f,1.f}},
   {{1.f,.12f,.62f},{1.f,.53f,.09f}},
   {{.42f,.04f,1.f},{.01f,.87f,.98f}}};
  return duo[style%5u][alternate?1:0];
}
// 6.0 | Per-segment score. Remember six short, ordered patterns of the
// input spectrum, plus their colours and the shape of the beam banks.
// No sound samples, file access or cross-segment static state.
struct Slice60 { uint8_t band[8], drums, crest; };
struct Motif60 {
  Slice60 note[4];
  uint8_t style, beams, angle, use;
};
struct Score60 {
  Ink primary,secondary;
  Motif60 library[6];
  Slice60 recent[4];
  uint32_t lastFrame;
  uint16_t sums[8], span, since, pendingMs, hole;
  uint8_t strikes, high, filled, size, active, candidate, votes, style, different;
  bool recall, changed, primed;
  uint16_t returned;
  float paint, shape, slant, charge, dip, burst, fast, slow, rest;
};
static_assert(sizeof(Score60)<=420,"C.K pattern memory");
// Signatures are level-normalised before comparison. Compare each slice
// at its own position so different orders of the same notes can differ.
static unsigned distance60(const Slice60 *x,const Slice60 *y) {
  unsigned total=0,coarse=0;
  int profile[8]={};
  for(unsigned k=0;k<4;k++) {
    for(int j=0;j<8;j++) {
      int d=int(x[k].band[j])-int(y[k].band[j]);
      profile[j]+=d;
      total+=unsigned(d<0?-d:d);
    }
    const int d=int(x[k].crest)-int(y[k].crest);
    total+=unsigned(d<0?-d:d)/2u;
    if(x[k].drums!=y[k].drums) total+=16u;
  }
  // Small shifts in a performance should not erase a match. Blend in
  // a lower-resolution version of the same fingerprint.
  for(int d:profile)coarse+=unsigned(d<0?-d:d);
  return (3u*total+2u*coarse)/5u;
}
// Scene IDs are spectral families. Motion profile is stored with the
// learned passage, then mixed back into current live movement.
static void capture60(Score60& p,const Env& s,unsigned slot) {
  Motif60& m=p.library[slot];
  memcpy(m.note,p.recent,sizeof(m.note));
  const Expression& e=s.music;
  unsigned bass=0,air=0,vocal=0,keys=0;
  for(const Slice60& z:p.recent) {
    bass+=z.band[0]+z.band[1];keys+=z.band[2]+z.band[3];
    vocal+=z.band[4]+z.band[5];air+=z.band[6]+z.band[7];
  }
  m.style=uint8_t(air*3u>keys+vocal+bass ? 2 : vocal>keys && 3u*vocal>2u*bass ? 3 :
                  8u*bass>5u*(keys+vocal) ? 1 : keys>vocal && keys*4u>bass*3u ? 4 : 0);
  const float beam=s.active==modeStage ? bank30(s) : pace30(e.stage);
  m.beams=uint8_t(255.f*sat(.62f*beam+.27f*e.low+.22f*e.air)+.5f);
  m.angle=uint8_t(255.f*sat(.50f+.48f*quickSine(s.travel+e.drift))+.5f);
}
static void choose60(Score60& p,unsigned slot,bool old) {
  p.recall=old;
  if(old && p.returned<65535u) ++p.returned;
  p.active=uint8_t(slot+1);
  p.style=p.library[slot].style;
  if(p.paint<=0.f) {p.primary=dyes60(p.style,false);p.secondary=dyes60(p.style,true);}
  p.library[slot].use=0;
  p.since=p.candidate=p.votes=p.different=0;p.changed=false;
}
static void phrase60(Score60& p,const Env& s) {
  if(!p.span) return;
  unsigned sum=0;
  for(unsigned j=0;j<8;j++) sum+=p.sums[j];
  if(sum<p.span*9u) {p.filled=p.votes=p.candidate=p.different=0;return;}
  for(int j=0;j<3;j++)p.recent[j]=p.recent[j+1];
  Slice60& z=p.recent[3];
  for(int j=0;j<8;j++)z.band[j]=uint8_t((p.sums[j]*168u+sum/2u)/sum);
  z.drums=p.strikes;
  z.crest=p.high>>2;
  if(p.filled<4u)++p.filled;
  if(p.filled<4u || p.charge>.74f || s.music.stage.openMs>275u) return;
  unsigned best=9999u,which=0,worst=0,now=9999u;
  for(unsigned j=0;j<p.size;j++) {
    Motif60& v=p.library[j];
    if(v.use<255u) ++v.use;
    unsigned d=distance60(p.recent,v.note);
    if(p.active==j+1) { now=d;v.use=0; }
    if(d<best){best=d;which=j;}
    if(v.use>p.library[worst].use)worst=j;
  }
  if(best>344u) {
    if(p.different<6u)++p.different;
  } else p.different=0;
  if(now>348u && p.since>=1200u && p.different>=2u)p.changed=true;
  const bool same=p.active==which+1u;
  if(best<=232u && (same || p.since>1100u || !p.active)) {
    if(same && (!p.changed || p.recall)) {p.changed=false;p.candidate=p.votes=0;return;}
    if(p.active && !same && now<best+64u) {p.candidate=p.votes=0;return;}
    if(p.candidate!=which+1u) {p.candidate=uint8_t(which+1);p.votes=0;}
    ++p.votes;
    if(best<154u || p.votes>=2u)choose60(p,which,true);
    return;
  }
  p.votes=p.candidate=0;
  // Overwrite a full bank only for a persistent change, or a genuine
  // musical transition. This protects older returns in long tracks.
  const unsigned wait=p.size<3u?1810u:(p.size<6u?3100u:6200u);
  const bool distinct=p.different>=3u && (p.since>=wait || (!p.active && p.since>980u));
  if(!p.size || (distinct && (p.changed || !p.active))) {
    unsigned slot=p.size<6?p.size++:worst;
    if(slot+1u==p.active)slot=(slot+1u)%6u;
    capture60(p,s,slot);
    choose60(p,slot,false);
  }
}
static void update60(Score60& p,const Env& s,const Bands& b,float dt,bool live) {
  if(b.kind!=2 || (s.last-s.lastAudio)>12000u || (p.primed && s.last-p.lastFrame>12000u)) {
    if(p.primed) p=Score60{};
    return;
  }
  if(dt<=0.f)return;
  if(p.primed && s.last-p.lastFrame>300u) {
    // Drop an incomplete fingerprint after missed frames. A new audible
    // window must identify the scene again. Never replay a stale drop.
    p.filled=p.high=p.span=p.strikes=p.votes=p.candidate=p.different=0;
    p.active=p.style=p.pendingMs=0; p.recall=p.changed=false;
    p.paint=p.fast=p.slow=p.dip=p.charge=p.rest=p.burst=0.f;
    memset(p.sums,0,sizeof(p.sums));
  }
  p.primed=true;
  p.lastFrame=s.last;
  const unsigned ms=unsigned(dt*1000.f+.5f);
  const bool event=live && mark30(s);
  const bool downbeat=event && !s.repeatHit;
  const Direction30& a=s.music.stage;
  const Expression& e=s.music;
  const float peak=live?sat(.41f*highOf(b.sub,b.low)+.26f*b.bodyLow+
                        .49f*highOf(b.body,b.vocal)+.25f*highOf(b.air,b.crack)):0.f;
  p.fast=track(p.fast,peak,dt,17.f,11.f);
  p.slow=track(p.slow,peak,dt,2.1f,1.18f);
  const float rise=climb30(s);
  const float swell=smooth((p.fast-p.slow-.04f)*4.3f);
  const float lift=rise+.25f*swell+.17f*e.air+.11f*e.note;
  const bool breakdown=!a.rhythm && a.spaceMs>640u && s.hasMusic;
  const float tension=live ? sat(lift+(breakdown?.38f*e.swell:0.f)):0.f;
  p.charge=track(p.charge,tension,dt,3.8f,1.47f);
  // A measured cut after a busy passage draws in the lamps. A new
  // strike is still mandatory. A timeout can only release the cue.
  const float loss=smooth((p.slow-p.fast-.065f)*5.5f);
  const bool cut=(rise>.18f || breakdown || p.charge>.43f || (a.rhythm && a.spaceMs>490u)) &&
                  p.slow>.23f && loss>.53f && !event && (s.strokeAge>218u);
  if(cut && !a.openMs) p.pendingMs=780;
  else p.pendingMs=p.pendingMs>ms?uint16_t(p.pendingMs-ms):0;
  if(event) p.pendingMs=0;
  if(p.pendingMs || a.risingMs) p.rest=highOf(p.rest,highOf(p.charge,loss));
  else p.rest=track(p.rest,0.f,dt,2.f,1.6f);
  const float dim=(!a.openMs && p.pendingMs)?sat(.22f+.47f*p.rest):.19f*rise;
  p.dip=event?0.f:track(p.dip,dim,dt,9.7f,4.2f);
  if(downbeat && cueNow30(s)) {
    p.burst=1.f; p.dip=p.charge=p.rest=0.f;
  } else p.burst=track(p.burst,0.f,dt,4.f,2.91f);
  if(!s.awake){p.burst=p.charge=p.dip=p.rest=p.slow=p.fast=0.f; p.pendingMs=0;}
  if(p.active) {
    const Motif60& m=p.library[p.active-1];
    const float r=sat(dt*5.2f);
    p.primary=mixInk(p.primary,dyes60(p.style,false),r);
    p.secondary=mixInk(p.secondary,dyes60(p.style,true),r);
    p.shape+=(m.beams*(1.f/255.f)-p.shape)*r;
    p.slant+=(m.angle*(1.f/255.f)-p.slant)*r;
    p.paint=track(p.paint,1.f,dt,5.4f,5.4f);
  }
  if(!live || s.fullAge || peak<.039f) {
    if(p.hole<15000u)p.hole+=ms;
    if(p.hole>=440u) {
      p.span=p.strikes=p.high=p.filled=0;
      p.candidate=p.votes=p.different=0;
      memset(p.sums,0,sizeof(p.sums));
      if(p.hole>=1150u) {
        p.active=p.style=0; p.paint=0.f;p.recall=false;p.changed=false;
      }
    }
    return;
  }
  p.hole=0;
  if(p.since<12000u)p.since+=ms;
  // Capped 16-bit sum. Partial hop is split at the exact boundary so
  // frame-rate jitter cannot accumulate from one window to the next.
  unsigned left=ms;
  while(left) {
    unsigned take=left<224u-p.span?left:224u-p.span;
    for(unsigned j=0;j<8;j++)
      p.sums[j]+=uint16_t(((unsigned(b.bins[2*j])+b.bins[2*j+1]+1u)/2u)*take);
    p.high=uint8_t(highOf(p.high,peak*255.f));
    if(event && left==ms && p.strikes<2u)++p.strikes;
    p.span+=take;left-=take;
    if(p.span==224u) {
      phrase60(p,s);
      memset(p.sums,0,sizeof(p.sums));
      p.span=0; p.strikes=p.high=0;
    }
  }
}
// Inverse accent is local to the two requested lighting modes. Ignore
// inherited hidden checkboxes elsewhere. The drop has priority.
struct Inverse60 {
  float dark, wave, gain;
  inline float apply(float x) const {
    return 1.f-dark+gain*ridge(x-wave,.39f);
  }
};
static inline Inverse60 negative60(const Env& s) {
  if(!SEGMENT.check1 || !s.awake || s.music.stage.openMs || s.inputKind!=2 ||
     !s.pulse[0].level || s.strokeAge>=315u || s.energy<.13f)return {};
  const float t=float(s.strokeAge), force=s.pulse[0].level;
  const float k=sat((s.energy-.13f)*2.34f)*force;
  return {k*.839f*(1.f-smooth((t-31.f)/135.f)),
          (t-51.f)*(1.f/187.f),
          k*.38f*smooth((t-35.f)/68.f)*(1.f-smooth((t-187.f)/122.f))};
}

static void __attribute__((noinline)) lightRig30(const Env& s,const Score60 *memory) {
  const Expression& e=s.music;
  const Direction30& a=e.stage;
  const int w=SEG_W,h=SEG_H;
  if(w<1 || h<1) return;
  const float dx=30.f/w, dy=30.f/h;
  const float open=opening30(a), rise=a.openMs?0.f:climb30(s);
  const Inverse60 invBeat=negative60(s);
  const float tension=memory?memory->charge:rise;
  const float dip=memory?memory->dip:0.f;
  const float surge=memory?memory->burst:open;
  const float paint=memory?memory->paint:0.f;
  const float match=memory && memory->recall?paint:0.f;
  const float memoryBank=memory?memory->shape:0.f;
  const float angleBias=memory?(memory->slant-.50f)*paint:0.f;
  const Ink main60=memory && memory->active?memory->primary:dyes60(0,false);
  const Ink minor60=memory && memory->active?memory->secondary:dyes60(0,true);
  const float bank=bank30(s)*(1.f-.55f*match)+.55f*match*memoryBank;
  const float run=pace30(a);
  const float strong=smooth((run-.30f)*1.80f);
  const float vocal=sat(.64f*e.voice+.42f*(a.focus*(1.f/63.f)));
  const float second=rollPulse(s,173.f);
  const float drum=fmaxf(second,s.hit);
  const float punch=sat(.76f*drum+.31f*s.zoom);
  const float hat=sat(.81f*s.spark+.28f*e.air);
  const float clap=s.snap;
  const float side=a.leftWing?-1.f:1.f;
  const float sweep=quickSine(s.phase*.62f+e.drift+.44f*quickSine(s.travel));
  const float tilt=quickSine(s.phase*.47f-.60f*quickSine(s.travel)+.7f);
  const float drift=quickCosine(e.drift+.41f*quickSine(s.travel));
  const float balance=.50f+.49f*quickSine(e.drift+.83f);
  const float settle=(1.f-open)*(1.f-rise);
  const float soft=(1.f-bank)*settle;
  const float cut=bank*settle;
  // Reserve the darkest space for a sustained phrase without a kick.
  // Removing the outside arch lets the singer carry the composition.
  const float solo=vocal*smooth((float(a.spaceMs)-730.f)*.00072f);
  const float roofLight=soft*(1.f-.86f*solo);
  const float blue=sat(.66f*balance+.33f*e.warm);
  const Ink indigo={.16f,.037f,1.f},sea={.006f,.77f,1.f},pink={1.f,.055f,.32f};
  const Ink gold={1.f,.46f,.051f}, mint={.033f,1.f,.28f}, ember={1.f,.045f,.009f};
  const Ink arch=mixInk(mixInk(indigo,sea,blue),main60,paint*.68f);
  const Ink dusk=mixInk({.51f,.024f,1.f},indigo,balance);
  const Ink sun=mixInk(mixInk(pink,gold,sat(.13f+.50f*e.warm+.29f*e.note)),minor60,paint*.74f);
  const Ink laser=mixInk(a.ember?ember:mint,main60,paint*.80f);
  const Ink tip=a.ember?Ink{1.f,.45f,.063f}:Ink{.53f,1.f,.095f};
  const Ink fan=mixInk(a.fullFan?Ink{1.f,.24f,.024f}:Ink{.004f,.71f,1.f},main60,.48f*paint);
  const Ink spark=a.fullFan?Ink{1.f,.79f,.24f}:Ink{.25f,1.f,.89f};
  const Ink pulse=mixInk(mixInk(mixInk(sun,laser,bank),sea,rise),fan,open);
  const Ink back=mixInk(mixInk(mixInk(arch,tip,bank),indigo,rise),spark,open);
  // Preserve the deliberately low brightness of the quiet-input path.
  const float trim=(.395f+.605f*smooth((s.energy-.065f)*2.65f))*(1.f-.19f*solo);
  const float level=(1.f-.73f*dip)*(1.f+.29f*surge)*trim*s.visible*(.56f+.21f*e.swell+.13f*s.energy+
                     (SEGMENT.check3?.29f:.095f)*open+.076f*bank+.12f*s.flash);
  // This rig already uses final RGB primaries. Avoid a second colour
  // matrix and share quantisation for every truly mirrored pixel.
  const Grade63 grade(s,1.10f);
  const auto emitRGB=[level](Ink c) -> uint32_t {
    return (uint32_t(sat(c.r*level)*255.f+.5f)<<16)
          |(uint32_t(sat(c.g*level)*255.f+.5f)<<8)
          | uint32_t(sat(c.b*level)*255.f+.5f);
  };
  KickColour strobe{};
  strobe.sharp=s.strobePower>0;
  strobe.gain=s.strobePower*(1.f/255.f);
  // Project the same attack pair as the speaker. Never retrigger from BPM.
  float wave[2]={},power[2]={};
  for(unsigned k=0;k<2;k++) {
    const Wave& v=s.pulse[k];
    if(v.level<=0.f) continue;
    const float d=fmaxf(0.f,v.radius-4.23f);
    wave[k]=1.05f+.93f*d;
    power[k]=v.level*(1.f-smooth((d-9.f)*.113f))*(k && !s.tandem?.38f:1.f);
  }
  // The roof floats with the phrase. One moving point traces the arch
  // from left to right and back as the vocal bands accumulate energy.
  const float radius=9.7f+1.71f*e.swell+.93f*drift+.88f*e.bloom;
  const float roofY=18.89f+1.35f*tilt-1.11f*e.note-2.71f*s.harmony.lift;
  const float depthY=.62f+.058f*drift;
  const float invRad=.5f/radius;
  const float trace=quickSine(s.voxPhase+.37f*quickSine(e.drift));
  const float leadX=radius*trace;
  const float pointY=12.4f+1.8f*drift-1.4f*vocal;
  const float orb=1.94f+1.31f*vocal+.39f*e.low+.90f*punch+1.73f*solo;
  const float orbitR=7.85f+3.68f*solo;
  const float orbitInv=1.f/(orbitR*orbitR);
  const float invOrb=.5f/orb;
  const float invSilk=1.f/(orb+.57f);
  const float tipX=trace*orbitR*.87f;
  const float bend=.22f*drift+.25f*solo*tilt;
  const float crossTrim=1.f-.31f*bank*(1.f-bank);
  const float pitch=quickCosine(s.voxPhase);
  // Three beam origins. A snare moves the side bank, hats glint on the
  // truss and a kick widens the angle at the central scanner.
  const float openness=.22f+.16f*sweep+.31f*punch+.17f*e.body+.24f*angleBias;
  const float weave=tension*(1.f-open)*(.45f+.55f*e.air);
  const float lean=.33f+.28f*tilt+.17f*clap;
  const float slant=.06f+.32f*drift-.32f*clap;
  const float flare=sat(.12f+.55f*s.flash+.24f*hat+.37f*open);
  const float waveIce=.12f+.08f*second+.50f*s.flash+.31f*open;
  // Drop envelope opens instantly, spreads outwards and then releases.
  const float sweepOut=1.f-smooth((a.openMs-435.f)/245.f);
  const float dropAngle=(a.fullFan?.33f:.15f)+.39f*sweepOut;
  const float dropAim=(a.fullFan?.77f:1.04f)+.94f*sweepOut;
  for(int j=0;j<h;++j) {
    const float y=(j+.5f)*dy;
    const float z=y-22.f;
    const bool floor=z>=0.f;
    const float height=-z;
    const float depth=height*(1.f/22.f);
    const float q=(y-roofY)*depthY, archY=q*q;
    const float oy=y-pointY, orbY=oy*oy;
    const float silk=ridge(oy*invSilk,1.f);
    const float glow=roofLight*crossTrim*(.42f+.19f*e.swell+.19f*e.note+.12f*punch);
    const float spot=roofLight*(.12f+.84f*vocal)*(.7f+.30f*pitch);
    const float aura=soft*(.027f+.071f*e.swell)*ridge(y-18.f,10.3f);
    const float rim=roofLight*(.08f+.12f*e.note+.77f*clap+.38f*punch);
    const float light=1.f-smooth((y-roofY-1.f)*.30f);
    const float water=floor?quickSine(s.travel+y*2.35f):0.f;
    const float shimmer=floor?quickCosine(e.drift-y*1.72f):0.f;
    const float pool=1.f-smooth(z*.12f);
    const float bloom=(.46f+.54f*smooth(y*.053f));
    const float thick=cut>.003f?1.f/(.87f+.22f*depth):1.f;
    const float angleA=.62f+height*openness;
    const float angleB=.62f+height*(openness+.22f+.22f*strong);
    const float angleC=.48f+height*(.085f+.065f*tilt+.12f*clap);
    const float angleD=fabsf(9.78f-lean*(height-3.1f));
    const float angleE=9.78f+slant*(height-3.1f);
    const float tower=smooth((height-2.25f)*1.14f);
    const float bankSide=(.22f+.33f*e.air+.30f*strong+.29f*drum)*tower;
    const float gate=height*(.66f-.613f*rise)+.51f;
    const float cutY=18.8f-15.5f*rise;
    const float snareY=16.f-12.f*clap;
    const float bulbs=cut>.003f?ridge(quickSine(1.0472f*y),.52f):0.f;
    const float scanner=ridge(y-18.92f,1.41f);
    const float slash=clap*ridge(y-snareY,1.36f);
    const float lamp=roofLight*(.13f+.35f*hat+.45f*drum+.31f*e.swell)*ridge(y-2.42f,1.47f);
    const float invPool=floor ? 1.f/(6.33f+.19f*z) : 0.f;
    const float stripLight=(.08f+.42f*e.air+.53f*punch)*ridge(y-21.42f,1.15f);
    const float head=ridge(y-20.96f,1.63f)*flare;

    const float down=9.54f-(y-2.f)*(.17f+.14f*sweep+.12f*punch);
    const float folds=2.3f+height*(.26f+.17f*sweep+.10f*angleBias);
    const float focus=weave*ridge(y-11.f,11.9f);
    const float fanLight=(.08f+.34f*surge)*surge*ridge(y-17.f,21.f);
    const float aperture=1.2f+.054f*y;
    const float spotWidth=soft>.003f?1.f/aperture:1.f;
    const float lineA=1.1f+dropAngle*height;
    const float lineB=.36f+(.052f+.19f*sweepOut)*height;
    const float lineC=1.75f+dropAim*height;
    const float lineD=fabsf(13.13f-height*(.85f+.69f*sweepOut));
    for(int i=0;i<=(w-1)/2;++i) {
      const float x=fabsf(15.f-(i+.5f)*dx);
      const float xx=x*x;
      Ink c{}, bias{};
      if(!floor) {
        if(soft>.003f) {
          const float d=(xx+archY-radius*radius)*invRad;
          const float lit=beam30(d,0.f,.97f)*light;
          const float outer=beam30(d,2.44f,1.f)*light;
          const float inner=beam30(d,-2.62f,1.21f)*light;
          c=arch*(glow*(lit+.21f*ridge(d,4.27f))+aura)+dusk*(rim*outer+roofLight*.27f*inner);
          // One lit side of the arch at a time, travelling with the voice.
          const float lead=spot*lit;
          const float hotL=lead*ridge(x+leadX,3.8f),hotR=lead*ridge(x-leadX,3.8f);
          const Ink sparkArc={1.f,.68f,.27f};
          c=c+sparkArc*(.5f*(hotR+hotL));
          bias=sparkArc*(.5f*(hotR-hotL));
          if(x<orbitR && fabsf(oy)<orb+4.4f) {
            const float moon=(xx+orbY-orb*orb)*invOrb;
            const float rimLight=beam30(moon,0.f,.98f);
            const float face=smooth((.5f-moon)*.69f);
            const float halo=ridge(moon,3.41f);
            c=c+sun*(soft*((.42f+.40f*vocal+.34f*punch)*rimLight+
                    (.12f+.23f*silk+.09f*pitch)*face+.23f*halo));
            bias=bias+gold*(soft*.29f*rimLight*pitch*x*invOrb);
            // The rear half disappears behind the globe. A warm detail
            // follows the voice along the nearer edge of the tilted ring.
            const float arc=(1.f-xx*orbitInv)*(.39f+1.73f*solo);
            const float ring=beam30(oy,arc+x*bend,1.16f);
            const float echo=beam30(oy,arc-x*bend,1.16f);
            const float g=soft*(.23f+.29f*vocal+.21f*solo)*smooth((orbitR-x)*.71f);
            const float rear=g*solo*(1.f-face)*.57f;
            const float l=g*echo+rear*beam30(oy,-arc-x*bend,1.18f);
            const float r=g*ring+rear*beam30(oy,-arc+x*bend,1.18f);
            c=c+pink*(.5f*(r+l));
            bias=bias+pink*(.5f*(r-l));
            if(solo>.04f) {
              const float p=tipX;
              const float gl=solo*echo*ridge(x+p,1.96f);
              const float gr=solo*ring*ridge(x-p,1.96f);
              c=c+sparkArc*(.58f*(gl+gr));
              bias=bias+sparkArc*(.58f*(gr-gl));
            }
          }
          if(y>1.f) {
            const float cone=beam30(x,down,spotWidth)*(.08f+.34f*strong+.28f*drum);
            c=c+arch*(roofLight*cone)+sun*(lamp*ridge(x-9.61f,1.57f));
          }
        }
        if(cut>.003f) {
          const float main=beam30(x,angleA,thick)*(.63f+.54f*punch+.23f*e.low);
          const float pair=beam30(x,angleB,1.08f)*(.09f+.58f*drum+.23f*clap);
          const float thin=beam30(x,angleC,1.14f)*(.11f+.68f*hat+.37f*clap);
          const float left=beam30(x,angleD,1.03f)*bankSide;
          const float right=beam30(x,angleE,1.06f)*bankSide;
          const float cross=slash*smooth((x-2.f)*.33f);
          const float t=cut*(.35f+.15f*clap);
          c=c+laser*(cut*(bloom*(main+pair+thin)+.50f*(left+right)+.32f*cross));
          bias=bias+laser*(side*t*(left-right+cross*.49f));
          const float source=beam30(x,9.78f,.80f)*scanner;
          const float led=beam30(x,12.58f,1.11f)*bulbs;
          c=c+tip*(cut*(source*(.50f+.6f*punch)+led*(.023f+.79f*hat)));
        }
        if(rise>.003f) {
          // Fold a pair of cyan curtains into one fine line. A moving
          // crest indicates the measured height of the noise, not time.
          const float cone=beam30(x,gate,.72f);
          const float dot=beam30(x,.50f,.46f)*ridge(y-cutY,1.88f);
          c=c+sea*(rise*(.72f*cone+.14f*ridge(x-gate,4.f)))+
              indigo*(rise*(.74f*beam30(x,gate*2.85f,1.f)+1.35f*dot));
        }
        if(open>.003f) {
          const float main=beam30(x,lineA,.89f)+.72f*beam30(x,lineC,.80f);
          const float cross=beam30(x,lineD,.95f)+.45f*beam30(x,lineB,.91f);
          const float low=beam30(x,1.4f+height*(2.f+1.23f*sweepOut),.72f);
          c=c+fan*(open*(main+.75f*low+.08f*ridge(y-18.f,8.f)));
          c=c+spark*(open*cross*(.65f+.23f*punch));
        }
        if(y>18.f) {
          c=c+pulse*(stripLight*(.21f+.71f*ridge(x-8.3f,4.6f))*(1.f-.8f*rise));
          c=c+back*(head*ridge(x-1.27f,1.51f));
        }
      } else {
        const float shine=beam30(x,1.f+z*.87f+.82f*water,.57f)
                         +.73f*beam30(x,.5f+z*.32f-.65f*shimmer,.72f);
        const float layer=beam30(x,6.42f+.91f*z+.42f*shimmer,.84f);
        const float tail=ridge(x*invPool,1.f)*(.55f+.4f*shimmer);
        c=pulse*(pool*(.014f+shine*(.19f+.13f*water+.32f*punch)+tail*(.20f+.39f*solo)))+
          back*(pool*(.036f+.28f*layer)*(.8f+.38f*water));
        const float front=z*1.86f+.034f*xx;
        for(unsigned k=0;k<2;k++) if(power[k]>0.f) {
          const float d=front-wave[k];
          c=c+(k==0?pulse:back)*(power[k]*(.94f*ridge(d,1.83f)+.21f*ridge(d,4.f)));
          c=c+back*(power[k]*waveIce*ridge(d+.15f,1.33f));
        }
      }
      if(focus>.01f) {
        const float comb=beam30(x,folds,.88f)+.67f*beam30(x,1.72f*folds,.82f);
        c=c+main60*(focus*(.78f*comb+.17f*ridge(x-folds,3.f)));
      }
      if(surge>.006f)c=c+fan*(fanLight*(1.12f-.045f*x));
      if(invBeat.dark>0.f || invBeat.gain>0.f) {
        const float g=invBeat.apply(.039f*x+.025f*fabsf(y-20.f));
        c=c*g;bias=bias*g;
      }
      const bool mid=i==w-1-i;
      const bool dual=!floor && !mid && (bias.r!=0.f || bias.g!=0.f || bias.b!=0.f);
      uint32_t l=grade.mapRGB(emitRGB(dual?c+bias*(-1.f):c));
      uint32_t r=dual?grade.mapRGB(emitRGB(c+bias)):l;
      if(strobe.sharp) { l=strobe.apply(l); r=strobe.apply(r); }
      SEGMENT.setPixelColorXY(i,j,l);
      if(!mid) SEGMENT.setPixelColorXY(w-1-i,j,r);
    }
  }
}
// A pair of cool white battens on each side is visible even on an
// almost black pattern. Leave the centre, master brightness and normal
// RGBW handling to the original effect and WLED. No extra frame buffer.
static void lamps61(const Env& s) {
  if(!s.strobePower)return;
  const int w=SEG_W,h=SEG_H;
  if(w<=0 || h<=0)return;
  for(int x=0;x<(w+1)/2;x++) {
    const float u=(x+.5f)*30.f/w;
    const float d=lowOf(fabsf(u-3.f),fabsf(u-9.f));
    if(w>=12 && d>=2.f)continue;
    const unsigned k=(d<1.f || w<12)?s.strobePower:(s.strobePower>>2);
    const unsigned cold=(d<1.f || w<12)?k*7u/8u:k/2u;
    const unsigned white=(cold<<16)|(((cold+k)>>1)<<8)|k;
    for(int y=0;y<h;y++) {
      for(int pass=0;pass<2;pass++) {
        const int col=pass?w-1-x:x;
        if(pass && col==x)break;
        const uint32_t old=SEGMENT.getPixelColorXY(col,y);
        const uint32_t m=old&0xff000000u;
        uint32_t out=m;
        for(unsigned shift=0;shift<=16u;shift+=8u) {
          const uint32_t mask=255u<<shift;
          out|=(old&mask)>(white&mask)?(old&mask):(white&mask);
        }
        SEGMENT.setPixelColorXY(col,y,out);
      }
    }
  }
}

static void stage30() {
  const bool first=SEGENV.call==0;
  bool memory=false;
  if(first) {
    memory=SEGENV.allocateData(sizeof(Env)+sizeof(Score60));
    if(!memory && !SEGENV.allocateData(sizeof(Env))) FX_FALLBACK_STATIC;
  }
  if(!SEGENV.data) FX_FALLBACK_STATIC;
  Env& s=*reinterpret_cast<Env*>(SEGENV.data);
  const uint32_t now=strip.now;
  if(first) {reset(s,modeStage,now);s.hasCanvas=memory;}
  Score60 *p=s.hasCanvas ? reinterpret_cast<Score60*>(SEGENV.data+sizeof(Env)):nullptr;
  if(first && p)memset(p,0,sizeof(Score60));
  const uint32_t gap=now-s.last;
  const Bands b=listen();
  const bool fresh=first || (gap>0 && gap<=300u && s.inputKind==b.kind);
  advance(s,b,modeStage,now,first);
  if(p)update60(*p,s,b,fminf(.10f,gap*.001f),fresh && b.kind && s.awake && s.lastAudio==now);
  if(s.visible<=0.f) {SEGMENT.fill(BLACK); return;}
  lightRig30(s,p);
  lamps61(s);
}

// 5.7 | C.K Cząsteczki. A musical ball-and-stick sculpture. The colours
// are a score for instruments, not a prediction of chemical reactions.
enum Element57 : uint8_t { Oxygen57, Carbon57, Nitrogen57, Sulfur57, Hydrogen57 };
struct Atom57 {
  float x,y,z,fade;
  uint8_t kind;
};
struct Molecule57 {
  Page30 image;
  Atom57 dot[10];
  float activity[5], store, closeRing, stretch, angle, elevation;
  float tired[10], burst, spin;
  uint32_t timbre;
  uint8_t branch, lead;
  bool primed;
};
static constexpr Tint30 spectrum57[5]={
  {255,18,42},{171,37,255},{16,102,255},{255,175,8},{101,246,255}
};
static inline float mix57(float a,float b,float q) { return a+(b-a)*q; }
// Smooth coverage for an emissive ball, with the highlight shifted
// towards the light. The falloff is evaluated only in its bounding box.
static void bead57(Page30& p,float x,float y,float radius,Tint30 tint,float gain) {
  if(gain<.003f || radius<.12f) return;
  const float extent=radius*1.78f+.57f;
  const int left=limit30(int(x-extent),0,29),right=limit30(int(x+extent+1.f),0,29);
  const int top=limit30(int(y-extent),0,29),bottom=limit30(int(y+extent+1.f),0,29);
  const float inv=1.f/radius;
  const float scale=1.f/(.56f+radius*.53f);
  for(int j=top;j<=bottom;++j) {
    const float v=(j-y)*inv;
    for(int i=left;i<=right;++i) {
      const float u=(i-x)*inv;
      const float r2=u*u+v*v;
      const float rim=sat((1.29f-r2)*(.72f*radius+.14f));
      const float cloud=sat(1.f-r2*.218f);
      const float spec=sat(1.f-((u+.32f)*(u+.32f)+(v+.30f)*(v+.30f))*1.78f);
      const float a=cloud*cloud*(.285f+.14f*scale)+rim*(1.f-.35f*v);
      if(a>.003f) add30(p,i,j,tint,int(256.f*gain*a));
      if(spec>.01f) add30(p,i,j,{255,235,206},int(196.f*gain*spec*spec));
    }
  }
}
// Subpixel, additive line raster. Every stroke can carry two independent
// impulses, even if the second onset lands before the first leaves.
static void bond57(Page30& p,const Env& s,const Atom57& a,const Atom57& b,float attach,int hop) {
  if(attach<.015f) return;
  const float vx=b.x-a.x,vy=b.y-a.y;
  const float length=sqrtf(vx*vx+vy*vy);
  if(length<.7f) return;
  const int pieces=limit30(int(1.54f*length+1.f),2,64);
  const float inv=1.f/pieces;
  const float power=attach*(.49f+.16f*s.music.note+.13f*s.music.voice+.14f*s.snap);
  const auto left=spectrum57[a.kind], right=spectrum57[b.kind];
  const float r0=(s.pulse[0].radius-4.23f)*.265f;
  const float r1=(s.pulse[1].radius-4.23f)*.265f;
  for(int k=0;k<=pieces;++k) {
    const float t=k*inv;
    float x=a.x+t*vx,y=a.y+t*vy;
    if(x<0.f || y<0.f || x>=29.f || y>=29.f) continue;
    const int ix=int(x),iy=int(y);
    const int ax=int((x-ix)*256.f),ay=int((y-iy)*256.f);
    const float wave=s.pulse[0].level*ridge(hop+t-r0,.58f)+
                     s.pulse[1].level*ridge(hop+t-r1,.53f);
    const int q=int(182.f*(power+1.34f*attach*wave));
    const Tint30 c=blend30(blend30(left,right,int(t*256.f)),{168,213,255},112);
    add30(p,ix,iy,c,(q*(256-ax)*(256-ay))>>16);
    add30(p,ix+1,iy,c,(q*ax*(256-ay))>>16);
    add30(p,ix,iy+1,c,(q*(256-ax)*ay)>>16);
    add30(p,ix+1,iy+1,c,(q*ax*ay)>>16);
  }
}
static inline uint8_t loudest57(const float *v) {
  uint8_t n=0;
  for(unsigned k=1;k<5;k++) if(v[k]>v[n]) n=k;
  return n;
}
static void react57(Molecule57& a,const Env& s,const Bands& b,float dt,bool live) {
  const Expression& e=s.music;
  const bool spectral=live && b.kind==2;
  const bool audible=spectral && (b.low+b.sub+b.bodyLow+b.vocal+b.air+b.top+b.body+b.crack>.002f);
  const bool hit=spectral && mark30(s);
  const bool snap=spectral && !s.snapAge && s.snap>.23f;
  const bool tick=spectral && !s.sparkAge && s.spark>.19f;
  const bool note=spectral && !s.chordAge && s.chord>.15f;
  const bool drop=spectral && cueNow30(s);
  const float lift=fmaxf(s.hit,rollPulse(s,161.f));
  // The chosen atom at a new site comes from a heard band. The envelope
  // outlives that band by a short time so a single hat can actually bind.
  float v[5]={sat(fmaxf(b.low,b.sub)*1.21f+.72f*lift),
              sat(1.98f*b.body+.64f*b.bodyLow+.40f*s.chord),
              sat(1.86f*b.vocal+.24f*e.voice),
              sat(1.73f*b.crack+.79f*s.snap),
              sat(1.97f*b.air+.63f*b.top+.77f*s.spark)};
  if(audible) {
    a.timbre=note30(b);
    for(int k=0;k<5;++k) {
      const float x=v[k];
      a.activity[k]=fmaxf(x,a.activity[k]*fmaxf(0.f,1.f-1.42f*dt));
    }
    const bool debut=!a.primed;
    if(debut || hit || snap || tick || note) {
      a.lead=hit?Oxygen57:snap?Sulfur57:tick?Hydrogen57:note?Carbon57:loudest57(v);
    }
    if(debut) { a.primed=true; a.angle=.18f; a.store=.18f; }
    // Growth consumes actual attacks or sustained simultaneous notes.
    // A long breakdown dissolves branches before opening the hexagon.
    const float range=a.activity[0]+a.activity[1]+a.activity[2]+a.activity[3]+a.activity[4];
    const float binding=smooth((range-.61f)*.51f);
    const float aim=.54f+1.12f*e.swell+1.27f*binding+(s.music.stage.rhythm?1.46f:0.f)
                   +.81f*e.air+.7f*e.body;
    const float add=(hit?.64f:0.f)+(snap?.37f:0.f)+(tick?.195f:0.f)+(note?.215f:0.f);
    a.store=lowOf(9.8f,track(a.store,aim,dt,1.1f,s.music.stage.rhythm?.81f:1.74f)+add);
    if(drop) a.store=highOf(7.7f,a.store);

    if(snap && !hit) a.branch=uint8_t(a.branch^1u);
    if(drop) a.burst=1.f;
    const float closure=smooth((a.store-4.52f)*.68f)*
          sat(.08f+.55f*e.low+.43f*e.voice+.37f*e.body+.24f*lift);
    a.closeRing=track(a.closeRing,closure,dt,4.23f,2.24f);
    a.stretch=track(a.stretch,sat(.60f*e.voice+.48f*e.note+.26f*e.air),dt,3.f,2.5f);
    const float sign=a.branch?-1.f:1.f;
    a.spin=track(a.spin,sign,dt,3.f,3.f);
    a.angle=wrap(a.angle+dt*a.spin*(.39f*e.swell+.47f*e.note+.32f*e.voice+
                    1.48f*lift+.84f*s.snap+.37f*e.air),tau);
    a.elevation=wrap(a.elevation+dt*(.68f*e.body+.45f*e.low+.46f*e.air+.52f*e.voice),tau);
  }
  a.burst=track(a.burst,0.f,dt,3.8f,3.8f);
  // A bent three-atom cluster grows into a chain, then closes and sprouts
  // branches. The backbone stays coherent while the graph moves in 3D.
  static constexpr float chain[10][2]={
    {0.f,0.f},{-5.45f,-4.f},{5.45f,-4.f},{-10.6f,.46f},{10.6f,.46f},
    {-7.6f,6.65f},{-3.13f,-10.07f},{3.13f,-10.07f},{7.25f,6.81f},{-.1f,9.95f}
  };
  static constexpr float ring[10][2]={
    {0.f,6.38f},{-5.84f,3.4f},{5.84f,3.4f},{-5.84f,-3.4f},{5.84f,-3.4f},
    {0.f,-6.38f},{-10.55f,6.38f},{10.55f,6.38f},{10.55f,-6.38f},{0.f,-12.1f}
  };
  static constexpr uint8_t choices[10]={0,1,2,3,4,1,4,2,3,4};
  const float turn=quickSine(a.angle),c=quickCosine(a.angle);
  const float ty=.56f*quickSine(a.elevation), cy=quickCosine(ty),sy=quickSine(ty);
  const float tx=.37f*quickCosine(a.elevation*2.f),cx=quickCosine(tx),sx=quickSine(tx);
  const float expand=.92f+.058f*e.swell+.068f*lift+.055f*a.burst;
  const float grow=smooth((a.store-1.81f)*.42f);
  const float close=a.closeRing;
  const float dx=1.09f*quickSine(e.drift)*e.swell,dy=.94f*quickCosine(e.drift)*e.swell-1.7f*s.harmony.lift;
  const uint8_t dominant=loudest57(a.activity);
  for(int i=0;i<10;++i) {
    Atom57& atom=a.dot[i];
    float q=i==0?1.f:smooth((a.store-float(i)+.9f)*1.2f);
    if(!a.primed) q=i==0?1.f:0.f;
    if(i>5) {
      // Branch tips detach when their own band leaves the mix.
      q*=smooth((a.activity[choices[i]]-.035f)*3.66f);
    }
    const bool joining=q>.05f && atom.fade<=.004f;
    if(atom.fade<=.004f && q<=.05f) {atom.fade=0.f; continue;}
    if(joining) {
      const unsigned salt=(a.timbre>>(i*3))&7u;
      const float phi=(.619f*i+.032f*salt)*tau;
      atom.x=i?14.5f+16.65f*quickCosine(phi):14.5f;
      atom.y=i?14.5f+16.65f*quickSine(phi):14.5f;
      atom.z=0.f;
      const int preferred=choices[i];
      atom.kind=a.activity[preferred]>.22f?preferred:(a.activity[a.lead]>.19f?a.lead:dominant);
      a.tired[i]=0.f;
    }
    if(audible && a.activity[atom.kind]<.12f) a.tired[i]=lowOf(1.f,a.tired[i]+dt);
    else a.tired[i]=0.f;
    const bool replace=audible && a.tired[i]>.19f &&
                        (hit || tick || snap || note || a.activity[dominant]>.38f);
    if(replace) {atom.kind=(hit || tick || snap || note)?a.lead:dominant; a.tired[i]=0.f;}
    if(i>5 && q>.3f && a.activity[choices[i]]>.11f) atom.kind=choices[i];
    if(hit && i==0) atom.kind=Oxygen57;
    if(tick && i==4 && !hit) atom.kind=Hydrogen57;
    if(snap && i==3) atom.kind=Sulfur57;
    if(note && i==1) atom.kind=Carbon57;
    if(spectral && i==2 && b.vocal>.22f && e.voice>.45f) atom.kind=Nitrogen57;
    float x=mix57(chain[i][0],ring[i][0],close);
    float y=mix57(chain[i][1]+(2.2f-2.f*grow),ring[i][1],close);
    if(i>0) {
      const float swell=(1.f-grow)*.38f;
      x*=1.f+swell;
      y*=.82f+.23f*a.stretch+swell;
    }
    const float u=x*c-y*turn,v=x*turn+y*c;
    const float z0=(i%2?1.f:-1.f)*(1.f+.96f*e.note)*grow;
    const float yy=v*cx-z0*sx,zz=v*sx+z0*cx;
    const float depth=u*sy+zz*cy;
    const float scale=expand*39.f/(39.f-depth);
    const float targetX=14.5f+dx+(u*cy-zz*sy)*scale;
    const float targetY=14.5f+dy+yy*scale;
    const float k=joining && !i ? 1.f:sat(dt*(3.25f+4.98f*atom.fade+1.4f*lift));
    atom.x=mix57(atom.x,targetX,k);atom.y=mix57(atom.y,targetY,k);
    atom.z=mix57(atom.z,depth,k);
    atom.fade=track(atom.fade,q,dt,10.4f,5.5f);
    if(!i && joining) atom.fade=1.f;
    if(atom.fade<.006f&&q<.01f) atom.fade=0.f;
  }
  // Two small projected separation passes preserve visible bonds even
  // when a front atom passes over a rear one in the rotating structure.
  for(int pass=0;pass<2;++pass) for(int j=0;j<10;++j) {
    Atom57& pt=a.dot[j]; if(pt.fade<.03f) continue;
    for(int k=0;k<j;k++) {
      Atom57& nearPt=a.dot[k]; if(nearPt.fade<.03f) continue;
      const float vx=pt.x-nearPt.x,vy=pt.y-nearPt.y;
      const float r2=vx*vx+vy*vy;
      const float room=(j<6?5.56f:4.96f);
      if(r2>=room*room) continue;
      const float q=.34f*sat(dt*38.f)*(room/sqrtf(r2+.004f)-1.f)*pt.fade*nearPt.fade;
      pt.x+=vx*q;pt.y+=vy*q;nearPt.x-=vx*q;nearPt.y-=vy*q;
    }
  }
}
static void atoms57(Molecule57& a,const Env& s,const Bands& b,float dt,bool live) {
  if(s.visible<=0.f) {
    if(!s.awake && (a.primed || a.dot[0].fade>0.f)) memset(&a,0,sizeof(a));
    SEGMENT.fill(BLACK);return;
  }
  if(dt>0.f && (live || !a.primed)) react57(a,s,b,dt,live);
  Page30& p=a.image;
  memset(&p,0,sizeof(p));
  const float hit=fmaxf(s.hit,rollPulse(s,161.f));
  // Free particles approach the cluster from the side that emitted them.
  // Its spin and all incoming motion are integrals of the live sound.
  for(int j=0;j<15;++j) {
    const int m=j%5;
    const float energy=a.activity[m];
    if(energy<.11f) continue;
    const float t=(a.elevation*(2.f+m%2)+j*2.39996f)*(1.f/tau);
    const float phase=t-float(int(t));
    const float r=16.95f-8.52f*phase;
    const float theta=j*2.40f+a.angle+.67f*phase;
    const float x=14.5f+r*quickCosine(theta),y=14.5f+r*quickSine(theta);
    const float light=energy*(.1f+.49f*phase)*(1.f-smooth((phase-.78f)*4.55f));
    glow30(p,int(x+.5f),int(y+.5f),spectrum57[m],int(256.f*light));
  }
  static constexpr uint8_t parent[10]={0,0,0,1,2,3,1,2,4,5};
  static constexpr uint8_t hops[10]={0,0,0,1,1,2,1,1,2,3};
  uint8_t sorted[10];unsigned n=0;
  for(unsigned i=0;i<10;++i) {
    const Atom57& pt=a.dot[i];if(pt.fade<.006f) continue;
    if(i>0) {
      const auto &base=a.dot[parent[i]];
      const float q=smooth((pt.fade-.13f)*1.40f)*base.fade;
      bond57(p,s,base,pt,q,hops[i]);
    }
    unsigned j=n++;
    while(j && a.dot[sorted[j-1]].z>pt.z) {sorted[j]=sorted[j-1];--j;}
    sorted[j]=uint8_t(i);
  }
  bond57(p,s,a.dot[4],a.dot[5],a.closeRing*a.dot[4].fade*a.dot[5].fade,2);
  static constexpr float sizes[]={1.82f,1.57f,1.66f,1.51f,1.19f};
  const float response[]={sat(.35f*s.music.low+.98f*hit),sat(.51f*s.music.note+.71f*s.chord),
                          s.music.voice,sat(.16f*s.presence+.97f*s.snap),sat(.24f*s.music.air+.88f*s.spark)};
  for(unsigned j=0;j<n;++j) {
    const Atom57& pt=a.dot[sorted[j]];
    const float depth=sat(.49f+.062f*pt.z);
    const int k=pt.kind;
    const float bright=(.48f+.46f*depth+.44f*response[k]+.22f*a.burst)*pt.fade;
    const float r=sizes[k]*(.82f+.23f*depth+.24f*response[k]+(sorted[j]==0?.12f:0.f));
    bead57(p,pt.x,pt.y,r,spectrum57[k],bright);
  }
  const float level=s.visible*(.36f+.64f*smooth(s.energy*2.73f));
  const Grade63 grade(s,.36f);
  present30(p,unsigned(level*256.f+.5f),&grade);
}

// 5.7 | C.K Piasek Chladniego. Each WLED band excites one approximate
// square-plate standing wave. This is a modal visualisation, not a
// calibrated plate or a pitch meter. No assumed sample rate or extra FFT.
struct Resonance57 { uint8_t m,n; int8_t sign; };
static constexpr Resonance57 modes57[16]={
  {0,2, 1},{1,3, 1},{0,4,-1},{2,4, 1},{2,4,-1},{1,5, 1},
  {1,5,-1},{3,5, 1},{2,6, 1},{3,5,-1},{4,6, 1},{1,7,-1},
  {3,7, 1},{5,7,-1},{2,8, 1},{4,8,-1}
};
struct Dust57 { float x,y; };
struct Plate57 {
  // Mirror the quadrant. Mass is in units of 1/1024 mean pixel.
  uint16_t mass[225], next[225];
  uint8_t field[225], before[225], desired[225], sparks[225];
  Dust57 grains[80];
  float fast[16], bed[16], mix, hold, proof, kick, tint, treble;
  uint32_t seed;
  uint8_t active, possible, previous;
  bool ready, hasSpectrum;
};
// The magnitude of cos(m*pi*x)*cos(n*pi*y) +/- cos(n*pi*x)*cos(m*pi*y)
// is symmetric under both reflections when m and n have the same parity.
// Convert its distance from zero to a line thickness using its gradient.
// Evaluate only on a real mode change, in the triangular eighth of the plate.
static void nodes57(uint8_t *dest,uint8_t band) {
  const Resonance57 mode=modes57[band];
  const float km=mode.m*(tau/60.f),kn=mode.n*(tau/60.f);
  float ca[15],cb[15],da[15],db[15];
  for(int j=0;j<15;j++) {
    const float x=14.5f-j;
    ca[j]=quickCosine(km*x); cb[j]=quickCosine(kn*x);
    da[j]=-km*quickSine(km*x); db[j]=-kn*quickSine(kn*x);
  }
  for(int i=0;i<15;i++)for(int j=0;j<=i;j++) {
    const float f=ca[i]*cb[j]+mode.sign*cb[i]*ca[j];
    const float fx=da[i]*cb[j]+mode.sign*db[i]*ca[j];
    const float fy=ca[i]*db[j]+mode.sign*cb[i]*da[j];
    const float slope=fx*fx+fy*fy+.00053f;
    const float d2=f*f/slope;
    const float value=1.f/(1.f+d2*2.44f);
    const uint8_t v=uint8_t(value*255.f+.5f);
    dest[i*15+j]=dest[j*15+i]=v;
  }
}
static void pour57(Plate57& p) {
  p.ready=true; p.active=0; p.possible=0; p.seed=131u;
  p.mix=1.f;
  nodes57(p.desired,0);
  for(unsigned i=0;i<225;i++) {
    p.mass[i]=1024u; p.field[i]=p.before[i]=p.desired[i];
  }
  for(auto& d:p.grains) {
    d.x=float(turn30(p.seed,11u)%15000u)*.001f;
    d.y=float(turn30(p.seed,27u)%15000u)*.001f;
  }
}
static void listenPlate57(Plate57& p,const Env& s,const Bands& b,float dt) {
  if(b.kind!=2) return;
  // Gentle compensation for the common bass-heavy live microphone.
  static constexpr float weight[16]={.88f,.8f,.65f,.63f,.89f,1.13f,1.11f,1.10f,
                                       1.07f,1.01f,.92f,1.16f,1.26f,1.10f,1.f,1.f};
  uint8_t best=0;
  float top=0.f,current=0.f,level=0.f,centre=0.f;
  for(unsigned k=0;k<16;k++) {
    float x=b.bins[k];
    p.fast[k]=track(p.fast[k],x,dt,8.7f,4.05f);
    p.bed[k]=track(p.bed[k],p.fast[k],dt,1.44f,1.08f);
    const float a=p.fast[k];
    const float score=a*weight[k]*(1.f+.69f*highOf(0.f,a-p.bed[k])/(a+22.f));
    if(k==p.active) current=score;
    if(score>top) {top=score;best=uint8_t(k);}
    centre+=k*score;
    level+=score;
  }
  p.tint=track(p.tint,centre/((level+1.f)*15.f),dt,3.8f,2.4f);
  p.hold=highOf(0.f,p.hold-dt);
  if(top<=3.5f) {p.proof=0.f;return;}
  if(!p.hasSpectrum) {
    p.active=best; p.possible=best; p.previous=best; p.mix=1.f; p.hold=.66f;
    nodes57(p.desired,best); p.hasSpectrum=true;
  } else if(best!=p.active && top>current*1.18f+2.f) {
    if(p.possible!=best) {p.possible=best;p.proof=0.f;}
    p.proof+=dt*lowOf(2.40f,top/(current+2.f));
    // A held new tone can take over early if the previous one is gone.
    // Even a drop needs spectral evidence. The lock only prevents chatter.
    if(p.proof>.41f && (p.hold<=0.f || (p.hold<.53f && current<top*.18f))) {
      memcpy(p.before,p.field,sizeof(p.before));
      nodes57(p.desired,best);
      p.previous=p.active;p.active=best;p.proof=0.f;p.mix=0.f;p.hold=1.18f;
    }
  } else p.proof=highOf(0.f,p.proof-1.6f*dt);
  p.treble=track(p.treble,highOf(s.spark,s.music.air*.48f),dt,16.f,6.1f);
  if(mark30(s)) p.kick=highOf(p.kick,.58f+.42f*s.pulse[0].level);
}
// Pairwise transfers are simultaneous. No grains are created when the
// dominant tone changes. A noisy attack temporarily loosens the deposits.
// The field points towards quiet nodes. Equal potential levels diffuse.
static void settle57(Plate57& p,int rate,int scatter) {
  memcpy(p.next,p.mass,sizeof(p.next));
  const auto flow=[&](int a,int b) {
    const int delta=int(p.field[b])-p.field[a];
    const int push=delta>0?delta*int(p.mass[a]):delta*int(p.mass[b]);
    const int f=(push*rate+(int(p.mass[a])-p.mass[b])*scatter)/65536;
    p.next[a]=uint16_t(int(p.next[a])-f);
    p.next[b]=uint16_t(int(p.next[b])+f);
  };
  for(int y=0;y<15;y++)for(int x=0;x<15;x++) {
    const int k=x+y*15;
    if(x<14) flow(k,k+1);
    if(y<14) flow(k,k+15);
  }
  memcpy(p.mass,p.next,sizeof(p.mass));
}
static inline float bounce57(float v) {
  return v<0.f?-v:(v>=15.f?29.999f-v:v);
}
// Individual highlights migrate through the same potential as the bulk
// sand. Their random walk dies away after the wave has settled.
static void trace57(Plate57& p,float dt,float shake,bool scatter) {
  memset(p.sparks,0,sizeof(p.sparks));
  const float hop=lowOf(1.f,dt*30.f);
  for(auto& d:p.grains) {
    const int i=limit30(int(d.x),0,14),j=limit30(int(d.y),0,14);
    const int k=i+15*j;
    const uint32_t bits=turn30(p.seed,k);
    const int gx=p.field[k+(i<14)]-p.field[k-(i>0)];
    const int gy=p.field[k+15*(j<14)]-p.field[k-15*(j>0)];
    const float drift=hop*(.0028f-.0025f*shake);
    const float jump=hop*(.017f+shake*1.12f+.47f*(1.f-p.mix))+(scatter?1.09f:0.f);
    const float vx=(int(bits&1023u)-512)*(1.f/512.f);
    const float vy=(int((bits>>10)&1023u)-512)*(1.f/512.f);
    d.x=bounce57(d.x+gx*drift+vx*jump);
    d.y=bounce57(d.y+gy*drift+vy*jump);
    const int at=limit30(int(d.x),0,14)+15*limit30(int(d.y),0,14);
    p.sparks[at]=cap30(p.sparks[at]+139);
  }
}
static void evolve57(Plate57& p,const Env& s,const Bands& b,float dt) {
  listenPlate57(p,s,b,dt);
  p.mix=lowOf(1.f,p.mix+dt*(2.42f+.66f*s.music.swell+.31f*s.music.air));
  const int t=int(smooth(p.mix)*256.f+.5f);
  for(int k=0;k<225;++k) p.field[k]=uint8_t((p.before[k]*(256-t)+p.desired[k]*t+128)>>8);
  const bool hit=mark30(s) && b.kind==2;
  const float shake=sat(.71f*p.kick+.13f*s.snap+.28f*(1.f-p.mix));
  const int passes=dt>.044f?3:(dt>.023f?2:1);
  const float work=lowOf(1.f,dt*60.f/passes);
  const int rate=int(work*(40.f-27.f*shake));
  const int scatter=int(work*(970.f+6360.f*shake));
  for(int n=0;n<passes;++n) settle57(p,rate,scatter);
  trace57(p,dt,shake,hit);
  p.kick=track(p.kick,0.f,dt,11.f,11.f);
}
// A restrained colour for each resonance: amber low, copper, violet,
// then cool blue high. Only the brightest grains pick up a pale edge.
struct Palette57 {
  Ink fog,sand,tip;
  float flare, power, fleck, gain, halo;
};
static Palette57 prepareSand57(const Plate57& p,const Env& s) {
  Palette57 f{};
  const float mode=mix57(float(p.previous),float(p.active),smooth(p.mix));
  const float tone=sat(p.tint*.47f+.054f*mode);
  const float warm=smooth((tone-.135f)*2.52f);
  const float cool=smooth((tone-.421f)*3.11f);
  f.fog=mixInk({.85f,.064f,.004f},{.16f,.018f,.73f},warm);
  f.sand=mixInk(mixInk({1.f,.54f,.041f},{1.f,.085f,.245f},warm),{.014f,.71f,1.f},cool);
  f.tip=mixInk({1.f,.83f,.28f},{.25f,1.f,.98f},cool);
  f.flare=p.kick*(.7f+.30f*s.zoom);
  f.power=(.63f+.24f*s.music.swell+.10f*s.music.note+.15f*f.flare);
  f.fleck=.099f+.27f*p.treble+1.06f*f.flare+.68f*(1.f-p.mix);
  f.gain=s.visible*(.37f+.63f*smooth(s.energy*2.56f));
  f.halo=.36f+.15f*s.music.voice;
  return f;
}
static inline uint32_t sandPixel57(const Plate57& p,const Palette57& f,int k) {
  const float density=lowOf(2.94f,p.mass[k]*(1.f/1024.f));
  const float node=p.field[k]*(1.f/255.f);
  const float grain=p.sparks[k]*(1.f/255.f);
  const float line=sat((node-.048f)*1.085f);
  const float body=(.192f+.362f*density)*line;
  const float speck=grain*(f.fleck+.255f*node);
  const float halo=node*(1.f-node)*f.halo;
  Ink c=f.fog*halo+f.sand*(f.power*body)+f.tip*(.092f*body*body+speck);
  const Colour light={1.f,0.f,0.f,f.gain};
  return light.pixel(c);
}
static void sand57(Plate57& p,const Env& s,const Bands& b,float dt,bool live) {
  if(s.visible<=0.f) {
    if(!s.awake && p.ready) memset(&p,0,sizeof(p));
    SEGMENT.fill(BLACK);return;
  }
  if(!p.ready) pour57(p);
  if(dt>0.f && live && b.kind==2) {
    evolve57(p,s,b,dt);
  } else if(dt>0.f) {
    // No FFT frame can confirm a new resonance, light a new grain
    // or prolong a kick when playback pauses.
    p.proof=0.f;p.kick=track(p.kick,0.f,dt,11.f,11.f);
    p.treble=track(p.treble,0.f,dt,6.f,6.f);
  }
  const Palette57 palette=prepareSand57(p,s);
  const Grade63 filter(s,.74f);
  const int w=SEG_W,h=SEG_H;
  for(int j=0;j<(h+1)/2;++j) {
    const int y=14-(h==30?j:((60*j+30)/(2*h)));
    const int row=15*limit30(y,0,14);
    for(int i=0;i<(w+1)/2;++i) {
      const int x=14-(w==30?i:((60*i+30)/(2*w)));
      uint32_t rgb=filter.mapRGB(sandPixel57(p,palette,row+limit30(x,0,14)));
      SEGMENT.setPixelColorXY(i,j,rgb);
      if(i!=w-1-i) SEGMENT.setPixelColorXY(w-1-i,j,rgb);
      if(j!=h-1-j) {
        SEGMENT.setPixelColorXY(i,h-1-j,rgb);
        if(i!=w-1-i) SEGMENT.setPixelColorXY(w-1-i,h-1-j,rgb);
      }
    }
  }
}

// C.K Fala światła. A diffuse field for the room and a folded front for
// the panel. Keep both in step with the existing paired attack detector.
// No frame buffer or extra FFT, no timer for either the light or palette.
struct Room58 {
  float warmth, blue, lift, tide, breath, swing;
};
static void room58(Room58& a,const Env& s,const Bands& b,float dt,bool live) {
  if(s.visible<=0.f) {
    if(!s.awake) a=Room58{};
    SEGMENT.fill(BLACK);
    return;
  }
  const int w=SEG_W,h=SEG_H;
  if(w<=0 || h<=0) return;
  const Expression& e=s.music;
  const float floorMix=SEGMENT.speed*(1.f/255.f);
  const Inverse60 invBeat=negative60(s);
  const float vox=s.phrase*(1.f/255.f);
  const float build=climb30(s);
  const float open=opening30(e.stage);
  // A phrase brings in amber. Low notes turn the same sheet towards
  // indigo, and top-heavy passages bring out the turquoise underside.
  if(live) {
    const float warm=smooth((.60f*vox+.55f*e.voice+.22f*e.note-.49f*e.low-.20f*e.air-.19f)*1.45f);
    const float blue=smooth((.68f*e.air+.50f*e.body+.24f*e.low+.34f*build-.24f*vox-.23f)*1.5f);
    a.warmth=track(a.warmth,warm,dt,3.8f,3.3f);
    a.blue=track(a.blue,blue,dt,4.1f,2.4f);
    a.breath=track(a.breath,vox,dt,5.3f,3.1f);
    a.tide=track(a.tide,sat(e.low*.58f+b.sub*.60f),dt,7.6f,3.8f);
    // Signed bend, driven by which side of the midrange has more energy.
    a.swing=track(a.swing,sat(.5f+.94f*(e.note-e.body)+.32f*(e.voice-e.low)),dt,3.4f,3.4f);
  }
  // With only amplitude data, respond to volume without inventing drums.
  // Leave headroom for the first attack after a rest, even at high fill.
  const float envelope=sat(.30f*s.energy+.48f*e.swell+.22f*a.tide+.13f*e.voice);
  a.lift=track(a.lift,envelope,dt,6.2f,3.9f);
  // Visible quiet colours even after the second multiplication by
  // s.visible. The floor is before the common fade, so it ends at zero.
  const float quiet=highOf(.56f,.18f+.82f*a.lift);
  const float baseBed=(.033f+.90f*floorMix)*quiet+.095f*a.lift+.056f*a.tide+.08f*build;
  const float bed=highOf(baseBed,.163f*(1.f-smooth(a.lift*2.7f)));
  const float duration=lowOf(210.f,highOf(132.f,s.period*.365f));
  const float age=s.strokeAge/duration;
  const Wave& front=s.pulse[0];
  const float strike=front.level*(1.f-smooth(age))*(1.f-.34f*sat(age));
  const float punch=sat((.78f+.22f*sat(s.zoomPeak))*strike+.09f*open);
  const float power=bed+.99f*(1.f-.47f*bed)*punch+.12f*open;
  // Travel between neighbouring saturated colours via violet and rose.
  // Interpolating teal directly with orange would turn the room grey.
  const float balance=a.warmth*2.08f-1.10f*a.blue;
  const float ocean=smooth(-balance*1.25f);
  const float rose=smooth(balance*1.50f);
  const float sun=smooth((balance-.52f)*.85f);
  const Ink back=mixInk(mixInk(mixInk({.17f,.012f,1.f},{.008f,.25f,.99f},ocean),
                       {.60f,.007f,.74f},rose),{1.f,.012f,.18f},sun);
  const Ink shore=mixInk(mixInk(mixInk({.62f,.048f,1.f},{.008f,1.f,.66f},ocean),
                       {1.f,.036f,.34f},rose),{1.f,.43f,.018f},sun);
  const Ink pearl=mixInk(mixInk(mixInk({.61f,.48f,1.f},{.15f,1.f,.93f},ocean),
                       {1.f,.29f,.61f},rose),{1.f,.78f,.24f},sun);
  const Ink accent=mixInk(pearl,{1.f,.79f,.58f},.33f*open);
  const float r0=(front.radius-4.23f)*.164f, r1=(s.pulse[1].radius-4.23f)*.164f;
  const float u0=front.level*(1.f-smooth((r0-1.10f)*1.73f));
  const float u1=s.pulse[1].level*(1.f-smooth((r1-1.10f)*1.73f));
  const float lift=.22f*quickSine(e.drift*2.f)+.14f*(a.breath-a.tide)-.31f*s.harmony.lift;
  const float tilt=(a.swing-.50f)*.75f+.40f*quickCosine(e.drift);
  const float angle=e.drift*3.f+.39f*quickSine(s.travel);
  const float bend=.22f+.19f*a.tide+.10f*open;
  const float wing=e.stage.leftWing?-1.f:1.f;
  const float ix=2.f/w,iy=2.f/h;
  const float hat=.13f*e.air+.28f*s.spark;
  const float breadth=.31f+.24f*a.breath+.08f*build+.21f*s.harmony.glow;
  const float inv=1.f/breadth;
  const Colour light={1.f,0.f,0.f,s.visible};
  const Grade63 filter(s,1.18f);
  for(int i=0;i<w;++i) {
    const float x=(i+.5f)*ix-1.f;
    const float fold=quickSine(x*3.47f+angle);
    const float contour=lift+x*tilt+bend*fold+.081f*quickSine(5.2f*x-2.f*e.drift);
    const float trail=.40f+.34f*quickCosine(x*2.7f-angle);
    const float beam=.45f+.55f*ridge(x-.65f*quickSine(s.voxPhase),.89f);
    const float glint=hat*(.49f+.51f*quickSine(5.f*x+s.travel));
    const float side=.23f*s.snap*ridge(x-.87f*wing,.84f);
    const float beamPower=.15f+.23f*a.breath*beam+.14f*open;
    const float shoulder=.18f+.25f*e.note+.15f*build;
    const float second=-.60f+.42f*quickSine(x*3.1f-angle)+x*tilt*.46f;
    const float warp=.18f*x*x;
    for(int j=0;j<h;++j) {
      const float y=(j+.5f)*iy-1.f;
      const float q=y-contour;
      const float d=fabsf(q)+warp;
      const float swell=u0*ridge(d-r0,.399f)+u1*ridge(d-r1,.345f);
      const float crest=u0*ridge(d-r0,.135f)+u1*ridge(d-r1,.115f);
      const float satin=ridge(q*inv,1.f);
      const float under=ridge(q-trail,.31f);
      const float veil=ridge(y-second,.226f);
      const float line=ridge(q,.099f);
      const float skirt=smooth(.41f+q*.91f+.19f*fold);
      const float curve=sat(.04f+.79f*skirt+.19f*satin+.28f*under+.17f*veil);
      const float halo=sat(beamPower*satin+.33f*line+shoulder*under+.22f*swell+.26f*crest+.19f*veil);
      const float depth=.62f+.14f*skirt+.15f*satin+.12f*under+.065f*fold;
      const float local=power*depth+.14f*quiet*swell+.16f*quiet*crest+
                        quiet*(bed+.10f+(.14f*punch))*(beamPower*satin+(.31f+glint)*line+.24f*under+(.15f+.18f*e.note)*veil+side);
      const Ink color=mixInk(mixInk(back,shore,curve),accent,halo);
      const float gain=(invBeat.dark>0.f || invBeat.gain>0.f) ? invBeat.apply(.66f*d):1.f;
      SEGMENT.setPixelColorXY(i,j,filter.mapRGB(light.pixel(color*(gain*lowOf(1.34f,local)))));
    }
  }
}

// 6.0 | Live soundcheck. The display is intentionally independent of
// the show dimmer, so a below-threshold signal can actually be seen.
struct Meter60 {
  Page30 screen;
  float bar[16],level,limit,volume;
  uint16_t left,right,past;
  uint8_t status;
};
static void glyph60(Page30& p,int x,uint8_t n,Tint30 c) {
  // 3 x 5 numerals followed by dash, B, P, M.
  static constexpr uint8_t rows[][5]={
   {7,5,5,5,7},{2,6,2,2,7},{7,1,7,4,7},{7,1,7,1,7},{5,5,7,1,1},
   {7,4,7,1,7},{7,4,7,5,7},{7,1,1,1,1},{7,5,7,5,7},{7,5,7,1,7},
   {0,0,7,0,0},{6,5,6,5,6},{6,5,6,4,4},{5,7,7,5,5}};
  for(int j=0;j<5;j++)for(int i=0;i<3;i++)
    if(rows[n][j]&(4>>i))add30(p,x+i,j,c);
}
static void meter60(Meter60& m,const Env& s,const Bands& b,float dt,bool live) {
  Page30& p=m.screen;
  memset(&p,0,sizeof(p));
  const uint16_t ms=uint16_t(dt*1000.f+.5f);
  if(!b.kind) { // Crossed-out input: audio usermod or data missing.
    for(int j=0;j<12;j++) {
      add30(p,9+j,9+j,{132,25,11});
      add30(p,20-j,9+j,{132,25,11});
    }
    m.left=m.right=m.past=m.status=0;
    for(float& v:m.bar)v=0.f;
    m.level=m.volume=m.limit=0.f;
    present30(p,256);
    return;
  }
  m.left=m.left>ms?m.left-ms:0;
  m.right=m.right>ms?m.right-ms:0;
  if(live && mark30(s)) {
    if(s.repeatHit)m.right=192;
    else {m.left=237; m.right=0;}
  }
  // White is a current measurement. Amber is the last reliable estimate.
  // A held number never creates an attack or a strobe pulse.
  const bool fresh=s.seen && s.samples>=2 && !s.tentative && s.confidence>=.28f &&
                   s.last-s.lastHit<1900u && (!s.memoryMs || float(s.last-s.lastHit)<1.70f*s.period);
  const bool timed=fresh || (s.awake && s.memoryMs);
  const unsigned bpm=timed?unsigned(limit30(int(60000.f/s.period+.5f),0,999)):0u;
  const Tint30 type={62,124,159}, number=fresh?Tint30{183,244,227}:
                               timed?Tint30{213,113,11}:Tint30{57,72,100};
  glyph60(p,1,11,type);glyph60(p,5,12,type);glyph60(p,9,13,type);
  if(bpm>=100 || !timed)glyph60(p,17,timed?bpm/100u:10u,number);
  glyph60(p,21,timed?(bpm/10u)%10u:10u,number);
  glyph60(p,25,timed?bpm%10u:10u,number);
  // Left: main beat. Right: an independently resolved fast second hit.
  for(int j=7;j<10;j++)for(int i=0;i<13;i++) {
    const int f=(j==8?1:0);
    add30(p,i,j,{255,141,16},m.left?104+int(m.left)*5/9+f*26:21);
    add30(p,i+17,j,{255,27,135},m.right?118+int(m.right)*3/5+f*30:21);
  }
  // Readout on the right uses the same weighted level and live
  // open/close threshold as advance(). The scale gives more height to
  // the first few units, including the 5.9 quiet path under the line.
  m.limit=m.past && m.past<holdMs+fadeMs+1u ?
    fmaxf(.049f,.019f+s.noise*1.10f) : fmaxf(.075f,.036f+s.noise*1.50f);
  m.past=uint16_t(s.fullAge+1u);
  m.level=level60(b);
  m.volume=b.volume*(1.f/255.f);
  m.status=live?(s.fullAge==0?3:2):(s.awake?1:0);
  const Tint30 ready=m.status==3?Tint30{17,233,134}:m.status==2?Tint30{146,72,253}:
                     m.status==1?Tint30{116,72,28}:Tint30{54,14,9};
  for(int x=0;x<30;x++)add30(p,x,11,ready);
  // A continuous strip in two unused rows. No strobe in soundcheck.
  // A short amber bar shows evidence; a full white strip confirms the cue.
  const bool confirmed=s.preview==2u;
  const unsigned hint=s.wash.progress>s.riser.proof ? s.wash.progress:s.riser.proof;
  const int width=confirmed?30:(s.preview || !live?0:limit30(5*int(hint),0,25));
  for(int x=0;x<width;x++)for(int y=12;y<=13;y++)
    add30(p,x,y,confirmed?Tint30{188,208,225}:Tint30{185,81,12});
  for(unsigned j=0;j<16;j++) {
    float q=b.bins[j]*(1.f/255.f);
    m.bar[j]=highOf(q,m.bar[j]*(1.f-sat(9.f*dt)));
    const Tint30 tint=j<3?Tint30{255,63,18}:j<5?Tint30{255,152,23}:
        j<8?Tint30{255,38,151}:j<10?Tint30{143,70,255}:
        j<13?Tint30{13,121,255}:Tint30{13,235,201};
    const int count=limit30(int(16.f*sqrtf(m.bar[j])+.52f),0,16);
    for(int i=0;i<count;i++)
      add30(p,int(j)+1,29-i,tint,i+1==count?255:116+i*5+int(j&1u)*22);
    if(!count)add30(p,int(j)+1,29,tint,18);
  }
  const int gate=limit30(int(16.f*sqrtf(m.limit)+.5f),1,16);
  const int sig=limit30(int(16.f*sqrtf(m.level)+.5f),0,16);
  const int vol=limit30(int(16.f*sqrtf(m.volume)+.5f),0,16);
  for(int j=0;j<16;j++) {
    for(int i=20;i<24;i++)add30(p,i,29-j,j<sig?Tint30{11,162,242}:Tint30{3,10,19});
    for(int i=26;i<30;i++)add30(p,i,29-j,j<vol?Tint30{64,212,87}:Tint30{4,13,9});
  }
  for(int x=19;x<=24;x++)p.px[(30-gate)*30+x]={254,115,8};
  // WLED 30 x 30 soundcheck. The free 4-column gap in the top row
  // holds a key estimate, never a guess from a single pitch. The small
  // dot to the upper right of a letter is a sharp. H denotes B natural.
  const Harmony63& ear=s.harmony;
  if(ear.choice) {
    static const uint8_t letter[7][5]={
      {7,4,4,4,7},{6,5,5,5,6},{7,4,6,4,7},{7,4,6,4,4},
      {7,4,5,5,7},{2,5,7,5,5},{5,5,7,5,5}
    };
    static const uint8_t root[12]={0,0,1,1,2,3,3,4,4,5,5,6};
    const int pc=(ear.choice-1)%12;
    const Tint30 tone=ear.choice>12?Tint30{167,46,255}:Tint30{255,176,12};
    for(int y=0;y<5;++y)for(int x=0;x<3;++x)
      if(letter[root[pc]][y] & (4>>x)) add30(p,13+x,y,tone);
    if(pc && root[pc]==root[pc-1])add30(p,16,0,{215,247,241});
  }
  // Pitch height in the spare two columns between GEQ and gate.
  if(ear.note && ear.missing<=220u) {
    const int y=limit30(29-(int(ear.note)-48)*15/45,14,29);
    for(int x=17;x<=18;x++) {
      add30(p,x,y,{9,236,215});
      if(y<29)add30(p,x,y+1,{6,98,118});
    }
  }
  if(ear.triad) {
    const Tint30 tone=ear.triad>12?Tint30{135,26,202}:Tint30{217,122,4};
    for(int x=14;x<=15;x++)for(int y=7;y<=9;y++)add30(p,x,y,tone);
  }

  present30(p,256);
}

// 6.0 | C.K Wielki Wybuch. The stellar disc contracts with a build.
// Only a confirmed musical entrance can send matter across the panel.
struct Grain60 {
  float vx,vy,age,speed;
  uint8_t tint;
};
struct Nova60 {
  Score60 score;
  Page30 sky;
  Grain60 dust[20];
  float expansion;
  uint16_t sequence;
  uint8_t next;
  bool flying;
};
static void eject60(Nova60& a,unsigned n,unsigned tint,float power) {
  for(unsigned j=0;j<n;j++) {
    Grain60& z=a.dust[a.next];
    a.next=uint8_t((a.next+1u)%20u);
    a.sequence=uint16_t(40503u*a.sequence+173u);
    const float phi=a.sequence*(tau/65536.f);
    z.vx=quickCosine(phi); z.vy=quickSine(phi);
    z.age=.001f;
    z.speed=12.f+9.f*power+(a.sequence&31u)*.42f;
    z.tint=uint8_t(tint);
  }
}
static void nova60(Nova60& a,const Env& s,const Bands& b,float dt,bool live) {
  Score60& p=a.score;
  update60(p,s,b,dt,live);
  if(s.visible<=0.f || !b.kind || (!live && s.lastAudio==s.last)) {
    a.flying=false; a.expansion=0.f;
    for(Grain60& z:a.dust)z.age=0.f;
    if(s.visible<=0.f){SEGMENT.fill(BLACK);return;}
  }
  const Expression& e=s.music;
  const bool active=live && b.kind==2 && !s.fullAge;
  const bool strike=active && cueNow30(s) && mark30(s);
  if(strike) {
    a.flying=true; a.expansion=0.f;
    eject60(a,16,2,1.f);
  } else if(a.flying) {
    a.expansion+=dt;
    if(a.expansion>1.18f)a.flying=false;
  }
  if(active && !strike) {
    if(!s.sparkAge && s.spark>.04f)eject60(a,2u+unsigned(3.f*s.spark),0,s.spark);
    if(!s.snapAge && s.snap>.05f)eject60(a,3,1,s.snap);
  }
  const float age=a.flying?a.expansion:1.2f;
  const float open=opening30(e.stage);
  const float launch=1.f-smooth((age-.12f)*2.15f);
  const float blastR=1.5f+age*46.f;
  const float after=smooth((age-.22f)*4.3f)*(1.f-smooth((age-.69f)*2.05f));
  const float gather=16.f*(1.f-smooth((age-.35f)/.77f));
  const float squeeze=sat(1.05f*p.charge+.43f*climb30(s)+.35f*p.dip);
  const float quiet=.17f+.83f*smooth(s.energy*2.7f);
  const float vowel=s.phrase*(1.f/255.f);
  const float voice=sat(.47f*e.note+.55f*e.voice+.62f*vowel);
  const float pool=sat(.63f*e.low+.37f*e.body);
  const float accent=highOf(rollPulse(s,167.f),.76f*s.hit);
  const float beat=accent*(1.f-.70f*squeeze);
  const float disc=(1.68f+2.42f*pool+1.65f*beat)*(1.f-.58f*squeeze)*(1.f-.62f*after);
  const float reach=disc+2.7f+1.5f*pool;
  const float corona=1.44f+disc*.80f;
  const float rayR=5.f+6.6f*beat+2.4f*pool-3.1f*squeeze;
  const float arms=(.12f+.74f*voice+.16f*e.body)*(1.f-.66f*squeeze);
  const float outer=12.f+3.1f*voice+2.7f*pool-5.8f*squeeze;
  const float rim=6.9f+3.3f*voice+1.2f*e.note-4.1f*squeeze;
  const float twist=2.f*e.drift+s.travel+1.8f*p.slant*p.paint;
  const float curl=.38f+.21f*p.paint*p.shape+.22f*squeeze;
  const float ax=quickCosine(e.drift), ay=quickSine(e.drift);
  const float tilt=sat(.45f*voice+.43f*e.warm+.12f*s.spark);
  const Ink cloud=mixInk({.061f,.12f,1.f},{.45f,.008f,.72f},tilt);
  const Ink violet=mixInk(cloud,p.primary,p.paint*.42f);
  const Ink blue=mixInk({.005f,.73f,1.f},p.secondary,.39f*p.paint);
  const Ink rose=mixInk({1.f,.04f,.22f},{.16f,.034f,1.f},s.repeatHit?.89f:.12f);
  const Ink flame={1.f,.26f+.18f*pool,.033f};
  const Ink star={1.f,.84f,.54f+.28f*squeeze};
  const Ink gold={1.f,.49f,.11f};
  const Ink shock=mixInk({1.f,.047f,.20f},blue,s.repeatHit?.90f:.06f);
  const float r0=s.pulse[0].radius-1.42f, r1=s.pulse[1].radius-1.42f;
  const float gain0=s.pulse[0].level*(1.f-smooth((r0-6.f)/12.f))*(1.f-.73f*squeeze);
  const float gain1=s.pulse[1].level*(1.f-smooth((r1-6.f)/12.f))*(1.f-.73f*squeeze);
  const float flux=(.40f+.60f*quiet)*(1.f-.73f*p.dip);
  // Opposite pixels share the same star, leaving the sparks asymmetric.
  for(int j=0;j<15;j++)for(int i=0;i<30;i++) {
    const float x=i-14.5f,y=j-14.5f,r=gridRadius[gridIndex(i,j)];
    const float spin=twist+curl*r;
    const float sign=((x*x-y*y)*quickCosine(spin)+2.f*x*y*quickSine(spin))/(r*r);
    const float arm=sat(.5f+.5f*sign);
    const float vein=arm*arm*arm;
    const float matter=ridge(r-rim,7.6f);
    const float edge=ridge(r-rim,4.0f);
    const float stream=arms*(.68f*vein*vein*edge+.53f*vein*matter);
    const float dust=arms*(.52f*ridge(sign+.52f,.39f)+.12f)*matter;
    const float d=lowOf(fabsf(ax*x+ay*y),fabsf(ay*x-ax*y));
    const float ray=ridge(d,1.05f)*ridge(r,rayR)*(.41f+.86f*beat+.46f*squeeze);
    const float center=ridge(r,disc);
    const float halo=ridge(r,reach);
    const float burn=ridge(r-corona,1.27f);
    Ink c=violet*(.11f*quiet*ridge(r,outer)+stream)+blue*(dust*.52f);
    c=c+rose*(.41f*halo+burn*(.18f+.36f*pool))+flame*(.62f*halo+.43f*ray);
    c=c+star*(center*1.65f+ray*.68f);
    c=c+shock*(gain0*(.92f*ridge(r-r0,1.53f)+.18f*ridge(r-r0,3.8f)));
    c=c+blue*(gain1*.62f*ridge(r-r1,1.3f));
    c=c*flux;
    if(a.flying) {
      const float front=launch*ridge(r-blastR,3.1f);
      const float trail=launch*ridge(r-blastR+2.6f,8.2f);
      const float haloBack=after*ridge(r-gather,2.1f);
      c=c+gold*(1.12f*front+.40f*trail)+star*(.84f*front);
      c=c+rose*(.19f*launch+.41f*trail)+blue*(.34f*open+.53f*haloBack);
      c=c+violet*(.36f*after*vein+.29f*open*(.32f+vein));
    }
    const Tint30 pix=rgb30(int(c.r*255.f+.5f),int(c.g*255.f+.5f),int(c.b*255.f+.5f));
    a.sky.px[j*30+i]=a.sky.px[899-j*30-i]=pix;
  }
  for(Grain60& z:a.dust)if(z.age>0.f) {
    const bool debris=z.tint==2;
    const float t=z.age*(debris?.90f:1.64f);
    if(t>=1.f){z.age=0.f;continue;}
    const float path=debris?z.speed*1.83f*t*(1.f-t):3.1f+z.speed*z.age;
    const float x=14.5f+z.vx*path, y=14.5f+z.vy*path;
    const Tint30 color=debris?Tint30{255,185,67}:z.tint?Tint30{253,53,149}:Tint30{96,236,255};
    const int light=int((1.f-t*t)*255.f*(debris?1.f:flux));
    const int ix=int(x+.5f),iy=int(y+.5f);
    glow30(a.sky,ix,iy,color,light);
    add30(a.sky,int(x+.5f-z.vx),int(y+.5f-z.vy),color,light/2);
    z.age+=dt;
  }
  const Grade63 grade(s,.93f);
  present30(a.sky,unsigned(256.f*sat(s.visible)+.5f),&grade);
}

static void scene61(Env& s,uint8_t startMode,uint8_t *storage,bool grid,int w,int h) {
  const float f=sceneBlend(s);
  const float opacity=(s.active==mode4D?f:0.f)+(s.origin==mode4D?1.f-f:0.f);
  const float sky=(s.active==modeAurora?f:0.f)+(s.origin==modeAurora?1.f-f:0.f);
  const float storm=(s.active==modeStorm?f:0.f)+(s.origin==modeStorm?1.f-f:0.f);
  const float disco=(s.active==modeDisco?f:0.f)+(s.origin==modeDisco?1.f-f:0.f);
  if(disco>=1.f) { drawDisco(s,1.f); return; }
  if(storm>=1.f) { drawStorm(s,1.f); return; }
  if(sky>=1.f) { drawAurora(s,1.f); return; }
  const float colorValue=colourControl(startMode);
  const Colour light=lighting(s,colorValue);
  const Grade63 filter(s);
  // Ordinary frames can go straight to WLED. Only wireframes and
  // flashes benefit from composing in scratch. A mixed sky is added last.
  const bool needsCanvas=(s.flash>0.f || s.strobePower || opacity>0.f) && sky==0.f;
  Pixel63* pixels=grid && s.hasCanvas && needsCanvas ?
      reinterpret_cast<Pixel63*>(storage+sizeof(Env)) : nullptr;
  Surface surface{pixels};
  if(opacity>=1.f) {
    surface.erase();
    draw4D(s,startMode,1.f,light,surface);
    if(pixels) finishGrid(s,pixels,1); else kickLight(s);
    return;
  }
  const Frame front=makeFrame(s.active,s,colorValue,s.zoom);
  const Frame back=f<1.f ? makeFrame(s.origin,s,colorValue,s.zoom) : front;
  const float weavePart=(s.active==modeWeave?f:0.f)+(s.origin==modeWeave?1.f-f:0.f);
  if(weavePart>0.f) {
    const bool incoming=s.active==modeWeave;
    drawRibbons(s,incoming?front:back,incoming?back:front,incoming?s.origin:s.active,light,weavePart,surface);
  } else if(grid && f==1.f) {
    // Standalone 30x30 effects. Exact rotational copies of each sample.
    const uint8_t id=s.active;
    if(id==modeHypno) {
      for(int y=0;y<15;y++) for(int x=0;x<15;x++) {
        const int ax=14-x,ay=14-y,idx=gridIndex(x,y);
        const uint32_t c=filter.mapRGB(light.pixel(hypnosis(gridRadius[idx],gridAngle(ax,ay,idx),front,s)));
        if(pixels) pixels[15*y+x]=c;
        else {
          SEGMENT.setPixelColorXY(x,y,c); SEGMENT.setPixelColorXY(29-x,29-y,c);
          SEGMENT.setPixelColorXY(29-y,x,c); SEGMENT.setPixelColorXY(y,29-x,c);
        }
      }
      if(pixels) finishGrid(s,pixels,4); else kickLight(s);
      return;
    }
    if(id==1) {
      // The opposite pixel swaps the two distances but keeps its own
      // colour, shading and over/under relationship at the crossing.
      for(int y=0;y<15;y++) for(int x=0;x<30;x++) {
        const RimPair v=rimPair(x-14.5f,y-14.5f,front);
        const uint32_t c=filter.mapRGB(light.pixel(ringInk(v.u,v.v,v.l,v.h,front)));
        const uint32_t d=filter.mapRGB(light.pixel(ringInk(-v.u,-v.v,v.h,v.l,front)));
        surface.put(x,y,c); surface.put(29-x,29-y,d);
      }
      if(pixels) finishGrid(s,pixels,1); else kickLight(s);
      return;
    }
    for(int y=0;y<15;y++) for(int x=0;x<30;x++) {
      const float r=gridRadius[gridIndex(x,y)];
      const uint32_t c=filter.mapRGB(light.pixel(sampleMode(id,x-14.5f,y-14.5f,r,front,s)));
      if(pixels) pixels[y*30+x]=c;
      else {
        SEGMENT.setPixelColorXY(x,y,c);
        SEGMENT.setPixelColorXY(29-x,29-y,c);
      }
    }
    if(pixels) finishGrid(s,pixels,2); else kickLight(s);
    return;
  } else {
    const float unit=30.f/float(w<h?w:h);
    const bool mirror=s.active!=1 && (f>=1.f || s.origin!=1);
    for(int iy=0;iy<(mirror?(h+1)/2:h);++iy) {
      int end=(mirror && iy==h-1-iy)?(w+1)/2:w;
      float y=(iy-(h-1)*.5f)*unit;
      for(int ix=0;ix<end;++ix) {
        float x=(ix-(w-1)*.5f)*unit;
        float r=grid?gridRadius[gridIndex(ix,iy)]:sqrtf(x*x+y*y);
        Ink ink=sampleMode(s.active,x,y,r,front,s);
        if(f<1.f) ink=mixInk(sampleMode(s.origin,x,y,r,back,s),ink,f);
        uint32_t rgb=filter.mapRGB(light.pixel(ink));
        surface.put(ix,iy,rgb);
        if(mirror && (ix!=w-1-ix || iy!=h-1-iy)) surface.put(w-1-ix,h-1-iy,rgb);
      }
    }
  }
  if(opacity>0.f) draw4D(s,startMode,opacity,light,surface);
  if(pixels) finishGrid(s,pixels,1); else kickLight(s);
  if(sky>0.f) drawAurora(s,sky);
  if(storm>0.f) drawStorm(s,storm);
  if(disco>0.f) drawDisco(s,disco);
}
static void render(uint8_t startMode) {
  if(!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC;
  const int w=SEG_W,h=SEG_H;
  if(startMode==modeAtoms) { studioFrame<Molecule57>(startMode,atoms57); return; }
  if(startMode==modeSand) { studioFrame<Plate57>(startMode,sand57); return; }
  if(startMode==modeRoom) { studioFrame<Room58>(startMode,room58); return; }
  if(startMode==modeMeter) { studioFrame<Meter60>(startMode,meter60); return; }
  if(startMode==modeNova) { studioFrame<Nova60>(startMode,nova60); return; }
  if(startMode==modeStage) { stage30(); return; }
  if(startMode==modeEclipse) { eclipse30(); return; }
  if(startMode>=modePaint) { studioRender(startMode); return; }
  const bool first=SEGENV.call==0, grid=w==30 && h==30;
  // Try the scratch area only on entry. If the segment cannot accommodate
  // it, keep the same music engine and draw to the WLED buffer directly.
  const bool canvas=first && grid && SEGENV.allocateData(sizeof(Env)+900*sizeof(Pixel63));
  if(!canvas && !SEGENV.allocateData(sizeof(Env))) FX_FALLBACK_STATIC;
  uint8_t* storage=SEGENV.data;
  if(!storage) FX_FALLBACK_STATIC;
  Env& s=*reinterpret_cast<Env*>(storage);
  const uint32_t now=strip.now;
  if(first) { reset(s,startMode,now); s.hasCanvas=canvas; }
  advance(s,listen(),startMode,now,first);
  if(s.visible<=0.f) { SEGMENT.fill(BLACK); return; }
  scene61(s,startMode,storage,grid,w,h);
  lamps61(s);
}
} // namespace Infinity30
static void mode_infinity4d()  { Infinity30::render(Infinity30::mode4D); }
static const char _data_FX_MODE_INFINITY4D[] PROGMEM = "C.K Sześcian 4D@,Czułość stopy,,,,Miks efektów,Zmiana kierunku,Błysk;;!;2f;ix=170,pal=11,o1=0,o2=1,o3=1";
static void mode_i30_mandala() { Infinity30::render(0); }
static void mode_i30_rings()   { Infinity30::render(1); }
static void mode_i30_lotus()   { Infinity30::render(2); }
static void mode_i30_plasma()  { Infinity30::render(3); }
static void mode_i30_sub()     { Infinity30::render(4); }
static void mode_i30_weave()   { Infinity30::render(Infinity30::modeWeave); }
#define I30_CONTROLS "@,Czułość stopy,,,,Miks efektów,Zmiana kierunku,Błysk;;;2f;ix=170,o1=0,o2=1,o3=1"
#define I30_STROBE "@,Czułość stopy,,,Strobo 60%+ 2-5s,Miks efektów,Zmiana kierunku,Błysk;;;2f;ix=170,c3=0,o1=0,o2=1,o3=1"
static const char i30_mandala_name[] PROGMEM = "C.K Neonowa mandala" I30_CONTROLS;
static const char i30_rings_name[]   PROGMEM = "C.K Kręgi bez końca" I30_CONTROLS;
static const char i30_lotus_name[]   PROGMEM = "C.K Cyfrowy lotos" I30_CONTROLS;
static const char i30_plasma_name[]  PROGMEM = "C.K Lustrzana plazma" I30_CONTROLS;
static const char i30_sub_name[]     PROGMEM = "C.K Głośnik techno" I30_STROBE;
static const char i30_weave_name[]   PROGMEM = "C.K Wstęgi rytmu" I30_CONTROLS;
static void mode_i30_hypno() { Infinity30::render(Infinity30::modeHypno); }
static const char i30_hypno_name[] PROGMEM = "C.K Hipnoza" I30_STROBE;
static void mode_i30_storm() { Infinity30::render(Infinity30::modeStorm); }
static const char i30_storm_name[] PROGMEM = "C.K Burza magnetyczna" I30_STROBE;
static void mode_i30_disco() { Infinity30::render(Infinity30::modeDisco); }
static const char i30_disco_name[] PROGMEM = "C.K Kula disco" I30_STROBE;
#undef I30_STROBE
#undef I30_CONTROLS
static void mode_i30_aurora()  { Infinity30::render(Infinity30::modeAurora); }
static const char i30_aurora_name[] PROGMEM = "C.K Zorza polarna@,Czułość stopy,,,,Miks efektów,Zmiana kierunku,Poświata;;;2f;ix=170,o1=0,o2=1,o3=1";

static void mode_i30_paint() { Infinity30::render(Infinity30::modePaint); }
static void mode_i30_life()  { Infinity30::render(Infinity30::modeLife); }
static const char i30_paint_name[] PROGMEM = "C.K Muzyka maluje@Tempo malowania,Czułość stopy,,,,Zatrzymaj obraz;;;2f;sx=96,ix=170,o1=0,o2=0,o3=0";
static const char i30_life_name[]  PROGMEM = "C.K Muzyka tworzy życie@Tempo wzrostu,Czułość stopy;;;2f;sx=96,ix=170,o1=0,o2=0,o3=0";

static void mode_i30_eclipse() { Infinity30::render(Infinity30::modeEclipse); }
static const char i30_eclipse_name[] PROGMEM = "C.K Zaćmienie@,Czułość stopy,,,,Orbita,Zmiana kierunku,Błysk;;;2f;ix=170,o1=1,o2=1,o3=1";

static void mode_i30_stage() { Infinity30::render(Infinity30::modeStage); }
static const char i30_stage_name[] PROGMEM = "C.K Realizator@,Czułość stopy,,,Strobo 60%+ 2-5s,Odwrócony beat,Zmiana kierunku,Błysk;;;2f;ix=170,c3=0,o1=0,o2=1,o3=1";

static void mode_i30_atoms() { Infinity30::render(Infinity30::modeAtoms); }
static const char i30_atoms_name[] PROGMEM = "C.K Cząsteczki@,Czułość stopy;;;2f;ix=170,o1=0,o2=0,o3=0";
static void mode_i30_sand() { Infinity30::render(Infinity30::modeSand); }
static const char i30_sand_name[] PROGMEM = "C.K Piasek Chladniego@,Czułość stopy;;;2f;ix=170,o1=0,o2=0,o3=0";

static void mode_i30_room() { Infinity30::render(Infinity30::modeRoom); }
static const char i30_room_name[] PROGMEM = "C.K Fala światła@Światło tła,Czułość stopy,,,,Odwrócony beat;;;2f;sx=96,ix=170,o1=0,o2=0,o3=0";

static void mode_i30_meter() { Infinity30::render(Infinity30::modeMeter); }
static const char i30_meter_name[] PROGMEM = "C.K Próba dźwięku@,Czułość stopy;;;2f;ix=170,o1=0,o2=0,o3=0";
static void mode_i30_nova() { Infinity30::render(Infinity30::modeNova); }
static const char i30_nova_name[] PROGMEM = "C.K Wielki Wybuch@,Czułość stopy;;;2f;ix=170,o1=0,o2=0,o3=0";

/////////////////////
//  UserMod Class  //
/////////////////////

class UserFxUsermod : public Usermod {
 private:
 public:
  void setup() override {
    strip.addEffect(255, &mode_diffusionfire, _data_FX_MODE_DIFFUSIONFIRE);
    strip.addEffect(255, &mode_spinning_wheel, _data_FX_MODE_SPINNINGWHEEL);
    strip.addEffect(255, &mode_2D_lavalamp, _data_FX_MODE_2D_LAVALAMP);
    strip.addEffect(255, &mode_2D_magma, _data_FX_MODE_2D_MAGMA);
    strip.addEffect(255, &mode_ants, _data_FX_MODE_ANTS);
    strip.addEffect(255, &mode_2D_perlinscape, _data_FX_MODE_2D_PERLINSCAPE);
    strip.addEffect(255, &mode_dissolveplus, _data_FX_MODE_DISSOLVEPLUS);
    strip.addEffect(255, &mode_2D_jackolantern, _data_FX_MODE_2D_JACKOLANTERN);

    ////////////////////////////////////////
    //  add your effect function(s) here  //
    ////////////////////////////////////////

    // use id=255 for all custom user FX (the final id is assigned when adding the effect)

    strip.addEffect(255, &mode_infinity4d, _data_FX_MODE_INFINITY4D);
    strip.addEffect(255, &mode_i30_mandala, i30_mandala_name);
    strip.addEffect(255, &mode_i30_rings, i30_rings_name);
    strip.addEffect(255, &mode_i30_lotus, i30_lotus_name);
    strip.addEffect(255, &mode_i30_plasma, i30_plasma_name);
    strip.addEffect(255, &mode_i30_sub, i30_sub_name);
    strip.addEffect(255, &mode_i30_weave, i30_weave_name);
    strip.addEffect(255, &mode_i30_aurora, i30_aurora_name);
    strip.addEffect(255, &mode_i30_hypno, i30_hypno_name);
    strip.addEffect(255, &mode_i30_storm, i30_storm_name);
    strip.addEffect(255, &mode_i30_disco, i30_disco_name);
    strip.addEffect(255, &mode_i30_paint, i30_paint_name);
    strip.addEffect(255, &mode_i30_life, i30_life_name);
    strip.addEffect(255, &mode_i30_eclipse, i30_eclipse_name);
    strip.addEffect(255, &mode_i30_stage, i30_stage_name);
    strip.addEffect(255, &mode_i30_atoms, i30_atoms_name);
    strip.addEffect(255, &mode_i30_sand, i30_sand_name);
    strip.addEffect(255, &mode_i30_room, i30_room_name);
    strip.addEffect(255, &mode_i30_meter, i30_meter_name);
    strip.addEffect(255, &mode_i30_nova, i30_nova_name);
    // strip.addEffect(255, &mode_your_effect, _data_FX_MODE_YOUR_EFFECT);
    // strip.addEffect(255, &mode_your_effect2, _data_FX_MODE_YOUR_EFFECT2);
    // strip.addEffect(255, &mode_your_effect3, _data_FX_MODE_YOUR_EFFECT3);
  }


  ///////////////////////////////////////////////////////////////////////////////////////////////
  //  If you want configuration options in the usermod settings page, implement these methods  //
  ///////////////////////////////////////////////////////////////////////////////////////////////

  // void addToConfig(JsonObject& root) override
  // {
  //   JsonObject top = root.createNestedObject(FPSTR("User FX"));
  //   top["myConfigValue"] = myConfigValue;
  // }
  // bool readFromConfig(JsonObject& root) override
  // {
  //   JsonObject top = root[FPSTR("User FX")];
  //   bool configComplete = !top.isNull();
  //   configComplete &= getJsonValue(top["myConfigValue"], myConfigValue);
  //   return configComplete;
  // }

  void loop() override {} // nothing to do in the loop
  uint16_t getId() override { return USERMOD_ID_USER_FX; }
};

static UserFxUsermod user_fx;
REGISTER_USERMOD(user_fx);
