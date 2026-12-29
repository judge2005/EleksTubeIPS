#include "TFTs.h"
#include "IPSClock.h"
#include <WiFi.h>
#include "matrix-code-14.h"
#include <byteswap.h>
#ifdef ESP32
#include <esp_heap_caps.h>
#endif

#ifdef TFT_BACKLIGHT_PIN
  #define TFT_BACKLIGHT_OFF  digitalWrite(TFT_BACKLIGHT_PIN, TFT_BACKLIGHT_OFF_VALUE);
  #define TFT_BACKLIGHT_ON   digitalWrite(TFT_BACKLIGHT_PIN, TFT_BACKLIGHT_ON_VALUE);
  #define TFT_BACKLIGHT_INIT pinMode(TFT_BACKLIGHT_PIN, OUTPUT);
#else
  #define TFT_BACKLIGHT_OFF  ;
  #define TFT_BACKLIGHT_ON  ;
  #define TFT_BACKLIGHT_INIT ;
#endif

#ifdef DIM_WITH_TFT_BACKLIGHT_PIN
  #undef TFT_BACKLIGHT_OFF
  #undef TFT_BACKLIGHT_ON
  #undef TFT_BACKLIGHT_INIT
  #define SET_DIMMING(lvl) ledcWrite(TFT_PWM_CHANNEL, TFT_BACKLIGHT_ON_VALUE == 1 ? lvl: 255 - lvl);

  #define TFT_BACKLIGHT_INIT ledcSetup(TFT_PWM_CHANNEL, TFT_PWM_FREQ, TFT_PWM_RESOLUTION); \
    ledcAttachPin(TFT_BACKLIGHT_PIN, TFT_PWM_CHANNEL); \
    ledcChangeFrequency(TFT_PWM_CHANNEL, TFT_PWM_FREQ, TFT_PWM_RESOLUTION);
  #define TFT_BACKLIGHT_OFF  ledcWrite(TFT_PWM_CHANNEL, TFT_BACKLIGHT_ON_VALUE == 1 ? 0 : 255);
  #define TFT_BACKLIGHT_ON   SET_DIMMING(dimming);
#else
  #define SET_DIMMING(lvl) invalidateAllDigits();
#endif

#define MATRIX_FONT &matrix_code_nfi14pt7b

#define DARKER_GREY 0x18E3

// Number of horizontal strips dividing the single output_buffer ring
#ifndef DMA_STRIP_COUNT
  #define DMA_STRIP_COUNT 4
#endif

// Clipping macro for pushImage
#define PI_CLIP                                        \
  if (_vpOoB) return;                                  \
  x+= _xDatum;                                         \
  y+= _yDatum;                                         \
                                                       \
  if ((x >= _vpW) || (y >= _vpH)) return;              \
                                                       \
  int32_t dx = 0;                                      \
  int32_t dy = 0;                                      \
  int32_t dw = w;                                      \
  int32_t dh = h;                                      \
                                                       \
  if (x < _vpX) { dx = _vpX - x; dw -= dx; x = _vpX; } \
  if (y < _vpY) { dy = _vpY - y; dh -= dy; y = _vpY; } \
                                                       \
  if ((x + dw) > _vpW ) dw = _vpW - x;                 \
  if ((y + dh) > _vpH ) dh = _vpH - y;                 \
                                                       \
  if (dw < 1 || dh < 1) return;

SemaphoreHandle_t TFTs::tftMutex = 0;
const char *TFTs::INVALID_DIGIT = "nosuchfile";

#ifdef PSRAM_SPRITE
uint8_t *StaticSprite::output_buffer = NULL;
#else
uint8_t StaticSprite::output_buffer[(TFT_HEIGHT * TFT_WIDTH + 1) * sizeof(uint16_t)];
#endif

// ---------------------------------------------------------------------------
// Single-buffer Strip Ring & Asynchronous DMA Scheduler
// ---------------------------------------------------------------------------
namespace {
  struct StripJob {
    uint8_t digit;       // Target tube (0..NUM_DIGITS-1) or 0xFF for current chip_select
    uint8_t slot;        // Strip slot index inside StaticSprite::output_buffer (0..DMA_STRIP_COUNT-1) or 0xFF for full-canvas
    int16_t x;           // Destination X on TFT
    int16_t y;           // Destination Y on TFT
    int16_t w;           // Width in pixels
    int16_t h;           // Height in pixels
  };

  constexpr int kMaxQueuedStrips = DMA_STRIP_COUNT * 2;
  constexpr int kStripMaxLines = (TFT_HEIGHT + DMA_STRIP_COUNT - 1) / DMA_STRIP_COUNT;
  constexpr size_t kStripMaxBytes = (size_t)TFT_WIDTH * kStripMaxLines * sizeof(uint16_t);

  StripJob stripQueue[kMaxQueuedStrips];
  volatile int qHead = 0;       // Next job to kick off or currently in-flight on SPI DMA
  volatile int qTail = 0;       // Next free queue entry for producer
  volatile bool dmaActive = false;
  uint8_t activeDigit = 0xFF;   // Digit currently selected on chip_select by DMA engine
  uint8_t nextWriteSlot = 0;    // Rotating strip slot index in output_buffer (0..DMA_STRIP_COUNT-1)

#ifdef PSRAM_SPRITE
  // ESP32-S3 cannot run SPI DMA directly from PSRAM, so two internal DRAM bounce
  // buffers ping-pong each queued strip out to SPI while the ring slots live in PSRAM.
  uint16_t *psramBounceBuf[2] = { NULL, NULL };
  uint8_t psramBounceIdx = 0;
  bool psramBounceReady = false;

  void ensurePsramBounce() {
    if (psramBounceBuf[0] == NULL) {
      psramBounceBuf[0] = (uint16_t*)heap_caps_malloc(kStripMaxBytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
      psramBounceBuf[1] = (uint16_t*)heap_caps_malloc(kStripMaxBytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
      psramBounceReady = (psramBounceBuf[0] != NULL && psramBounceBuf[1] != NULL);
    }
  }
#endif

  inline uint16_t* slotPtr(uint8_t slot) {
    return (uint16_t*)(StaticSprite::output_buffer + (size_t)slot * kStripMaxBytes);
  }

  inline bool queueEmpty() {
    return qHead == qTail;
  }

  inline bool queueFull() {
    return ((qTail + 1) % kMaxQueuedStrips) == qHead;
  }

  // Returns true if any queued or currently-transmitting DMA job references `slot`.
  bool isSlotBusy(uint8_t slot) {
    int idx = qHead;
    while (idx != qTail) {
      if (stripQueue[idx].slot == slot) {
        return true;
      }
      idx = (idx + 1) % kMaxQueuedStrips;
    }
    return false;
  }

  // Returns true if the entire output_buffer is being used as a full-screen canvas
  // by an in-flight or queued job (e.g., Weather or DigitalRain).
  bool isFullCanvasBusy() {
    int idx = qHead;
    while (idx != qTail) {
      if (stripQueue[idx].slot == 0xFF) {
        return true;
      }
      idx = (idx + 1) % kMaxQueuedStrips;
    }
    return false;
  }

  // Advances the DMA state machine: if the active DMA transfer has finished,
  // retires its job (freeing its strip slot) and immediately starts the next queued strip.
  void serviceStripQueue(TFTs *tfts) {
#ifdef USE_DMA
    if (dmaActive) {
      if (tfts->dmaBusy()) {
        return;
      }
      dmaActive = false;
      qHead = (qHead + 1) % kMaxQueuedStrips;
    }

    if (!dmaActive && !queueEmpty()) {
      const StripJob &job = stripQueue[qHead];
      if (job.digit != 0xFF && job.digit != activeDigit) {
        tfts->chip_select.setDigit(job.digit);
        activeDigit = job.digit;
      }

      const uint16_t *src = (job.slot == 0xFF)
        ? ((const uint16_t*)StaticSprite::output_buffer + (size_t)job.y * TFT_WIDTH)
        : slotPtr(job.slot);

#ifdef PSRAM_SPRITE
      ensurePsramBounce();
      if (psramBounceReady) {
        size_t bytes = (size_t)job.w * job.h * sizeof(uint16_t);
        uint16_t *dst = psramBounceBuf[psramBounceIdx];
        memcpy(dst, src, bytes);
        psramBounceIdx ^= 1;
        tfts->pushImageDMA(job.x, job.y, job.w, job.h, dst);
        dmaActive = true;
        return;
      }
#endif
      tfts->pushImageDMA(job.x, job.y, job.w, job.h, src);
      dmaActive = true;
    }
#endif
  }

  // Blocks ONLY until `slot` is no longer in-flight or queued, servicing the DMA
  // queue while waiting so subsequent strips keep advancing.
  void waitForSlotFree(TFTs *tfts, uint8_t slot) {
#ifdef USE_DMA
    while (isSlotBusy(slot) || isFullCanvasBusy() || queueFull()) {
      serviceStripQueue(tfts);
      if (dmaActive && tfts->dmaBusy()) {
        taskYIELD();
      }
    }
#endif
  }

  // Blocks until ALL queued and active strip DMA jobs have completed.
  void flushStripQueue(TFTs *tfts) {
#ifdef USE_DMA
    while (!queueEmpty() || dmaActive) {
      serviceStripQueue(tfts);
      if (dmaActive && tfts->dmaBusy()) {
        tfts->dmaWait();
      }
    }
    activeDigit = 0xFF;
#endif
  }

  // Enqueues a strip job and immediately kicks off DMA if the SPI bus is idle.
  void enqueueStripJob(TFTs *tfts, uint8_t digit, uint8_t slot, int16_t x, int16_t y, int16_t w, int16_t h) {
#ifdef USE_DMA
    while (queueFull()) {
      serviceStripQueue(tfts);
    }
    stripQueue[qTail] = { digit, slot, x, y, w, h };
    qTail = (qTail + 1) % kMaxQueuedStrips;
    serviceStripQueue(tfts);
#endif
  }
}

void TFTs::waitDMA() {
#ifdef USE_DMA
  flushStripQueue(this);
  dmaWait();
#endif
}

void StaticSprite::pushSprite(int32_t x, int32_t y) {
#ifdef USE_DMA
  if (getColorDepth() == 16 && (uint8_t*)_img == output_buffer) {
    flushStripQueue(tfts);
    for (int32_t row = 0; row < height(); row += kStripMaxLines) {
      int32_t lines = std::min((int32_t)kStripMaxLines, height() - row);
      enqueueStripJob(tfts, 0xFF, 0xFF, x, y + row, width(), lines);
    }
    return;
  }
  flushStripQueue(tfts);
#endif
  TFT_eSprite::pushSprite(x, y);
}

void StaticSprite::pushSprite(int32_t x, int32_t y, uint16_t transparent) {
#ifdef USE_DMA
  flushStripQueue(tfts);
#endif
  TFT_eSprite::pushSprite(x, y, transparent);
}

bool StaticSprite::pushSprite(int32_t tx, int32_t ty, int32_t sx, int32_t sy, int32_t sw, int32_t sh) {
#ifdef USE_DMA
  if (getColorDepth() == 16 && (uint8_t*)_img == output_buffer && sx == 0 && sw == width()) {
    flushStripQueue(tfts);
    for (int32_t row = 0; row < sh; row += kStripMaxLines) {
      int32_t lines = std::min((int32_t)kStripMaxLines, sh - row);
      enqueueStripJob(tfts, 0xFF, 0xFF, tx, ty + row, sw, lines);
    }
    return true;
  }
  flushStripQueue(tfts);
#endif
  return TFT_eSprite::pushSprite(tx, ty, sx, sy, sw, sh);
}

void StaticSprite::pushImageWithTransparency(int32_t x, int32_t y, int32_t w, int32_t h, uint16_t *data, uint16_t transparentColor)
{
  if (data == nullptr) return;

  PI_CLIP;

  // Pointer within original image
  uint16_t *ptro = data + dx + dy * w;
  // Pointer within sprite image
  uint16_t *ptrs = _img + x + y * _iwidth;

  uint16_t oPixel;

  if(_swapBytes)
  {
    while (dh--)
    {
      for (int pixelX = 0; pixelX < dw; pixelX++) {
        oPixel = ptro[pixelX];
        if (oPixel != transparentColor) {
          ptrs[pixelX] = __bswap_16(oPixel);
        }
      }
      ptro += w;
      ptrs += _iwidth;
    }
  }
  else
  {
    while (dh--)
    {
      for (int pixelX = 0; pixelX < dw; pixelX++) {
        oPixel = ptro[pixelX];
        if (oPixel != transparentColor) {
          ptrs[pixelX] = oPixel;
        }
      }
      ptro += w;
      ptrs += _iwidth;
    }
  }
}

void StaticSprite::pushImageWithAlpha(int32_t x, int32_t y, int32_t w, int32_t h, uint16_t *data, uint8_t *alpha, uint8_t opaque)
{
  if (data == nullptr || alpha == nullptr) return;

  PI_CLIP;

  // Pointer within original image
  uint16_t *ptro = data + dx + dy * w;
  uint8_t *ptra = alpha + dx + dy * w;
  // Pointer within sprite image
  uint16_t *ptrs = _img + x + y * _iwidth;

  uint16_t oPixel;
  uint8_t alphaValue;

  if(_swapBytes)
  {
    while (dh--)
    {
      for (int pixelX = 0; pixelX < dw; pixelX++) {
        oPixel = ptro[pixelX];
        alphaValue = ptra[pixelX];
        if (alphaValue == opaque) {
          ptrs[pixelX] = __bswap_16(oPixel);
        } else if (alphaValue != 0) {
          ptrs[pixelX] = __bswap_16(fastBlend(alphaValue, oPixel, __bswap_16(ptrs[pixelX])));
        }
      }
      ptro += w;
      ptra += w;
      ptrs += _iwidth;
    }
  }
  else
  {
    while (dh--)
    {
      for (int pixelX = 0; pixelX < dw; pixelX++) {
        oPixel = ptro[pixelX];
        alphaValue = ptra[pixelX];
        if (alphaValue == opaque) {
          ptrs[pixelX] = oPixel;
        } else if (alphaValue != 0) {
          ptrs[pixelX] = fastBlend(alphaValue, oPixel, ptrs[pixelX]);
        }
      }
      ptro += w;
      ptra += w;
      ptrs += _iwidth;
    }
  }
}

void StaticSprite::init() {
#ifdef PSRAM_SPRITE
  if (output_buffer == NULL) {
    output_buffer = (uint8_t*)ps_malloc((TFT_HEIGHT * TFT_WIDTH + 1) * sizeof(uint16_t));
  }
#endif

  _iwidth  = _dwidth  = _bitwidth = TFT_WIDTH;
  _iheight = _dheight = TFT_HEIGHT;

  cursor_x = 0;
  cursor_y = 0;
  setTextWrap(true, true);

  // Default scroll rectangle and gap fill colour
  _sx = 0;
  _sy = 0;
  _sw = TFT_WIDTH;
  _sh = TFT_HEIGHT;
  _scolor = TFT_BLACK;

  _img8   = output_buffer;
  _img8_1 = _img8;
  _img8_2 = _img8;
  _img    = (uint16_t*) _img8;
  _img4   = _img8;

  _created = true;

  rotation = 0;
  setViewport(0, 0, _dwidth, _dheight);
  setPivot(_iwidth/2, _iheight/2);
}

// Recursive, because code holding it calls things that claim it too, such as checkStatus()
void TFTs::claim() {
  xSemaphoreTakeRecursive(tftMutex, portMAX_DELAY);
}

void TFTs::release(){
  xSemaphoreGiveRecursive(tftMutex);
}

#ifdef SMOOTH_FONT
DigitalRainAnim& TFTs::getMatrixAnimator() {
  static DigitalRainAnim *animator = NULL;

  if (animator == NULL) {
    animator = new DigitalRainAnim();
    animator->init(this);
  }

  return *animator;
}
#else
DigitalRainAnimation& TFTs::getMatrixAnimator() {
  static DigitalRainAnimation *animator = NULL;

  if (animator == NULL) {
    flushStripQueue(this);
    animator = new DigitalRainAnimation();
    animator->init(&getSprite());
  }

  return *animator;
}
#endif

StaticSprite& TFTs::getSprite() {
  static bool initialized = false;
  static StaticSprite *sprite;

  if (!initialized) {
    initialized = true;
    sprite = new StaticSprite(tfts);
    sprite->init();
  }

  return *sprite;
}

static StaticSprite *statusSprite = NULL;

// The status sprite has four bits a pixel, so it's drawn in indexes into this
enum { STATUS_BLACK, STATUS_GOLD, STATUS_WHITE };
static const uint16_t statusPalette[16] = { TFT_BLACK, TFT_GOLD, TFT_WHITE };

// Its 1-5K are only allocated while a status is shown, see checkStatus()
StaticSprite& TFTs::getStatusSprite(int16_t height) {
  if (statusSprite == NULL) {
    statusSprite = new StaticSprite(tfts);
    statusSprite->setColorDepth(4);
  }

  if (statusSprite->created() && statusSprite->height() != height) {
    if (statusSprite->height() > height) {
      statusShrunk = true;
    }
    statusSprite->deleteSprite();
  }

  if (!statusSprite->created()) {
    statusSprite->createSprite(width(), height);	// If there isn't the memory, drawing on it does nothing
    statusSprite->createPalette(statusPalette);
  }

  statusSprite->fillSprite(STATUS_BLACK);
  return *statusSprite;
}

// Returns true if a status message was just removed, or replaced by a shorter one, so what it
// covered needs drawing again
bool TFTs::checkStatus() {
  bool uncovered = false;

  if (statusSet && millis() - statusTime > statusDuration) {
    claim();  // setStatus() is called by other tasks too
    if (millis() - statusTime > statusDuration) {
      statusSet = false;
      if (statusSprite != NULL) {
        statusSprite->deleteSprite();
      }
      uncovered = true;
    }
    release();
  }

  if (statusShrunk) {
    statusShrunk = false;
    uncovered = true;
  }

  if (uncovered) {
    invalidateAllDigits();
  }

  return uncovered;
}

void TFTs::setStatus(const char* s) {
  claim();

  statusCount = 0;
  TFT_eSprite& sprite = getStatusSprite(fontHeight(2));
  sprite.setTextDatum(BC_DATUM);
  sprite.setTextColor(STATUS_GOLD);
  sprite.drawString(s, width()/2, sprite.height(), 2);

  showStatus(5000);

  release();
}

// Copies the nth of value's lines. A value with line breaks is split at them, otherwise into lines
// of equal length.
static void statusLine(const char *value, uint8_t lines, uint8_t n, char (&line)[64]) {
  const char *start = value;
  const char *end;

  if (strchr(value, '\n') != NULL) {
    for (uint8_t i = 0; i < n && *start; i++) {
      start = strchr(start, '\n');
      start = start != NULL ? start + 1 : value + strlen(value);
    }
    for (end = start; *end && *end != '\n'; end++);
  } else {
    size_t length = strlen(value);
    size_t perLine = (length + lines - 1) / lines;
    start += std::min(length, n * perLine);
    end = start + std::min(perLine, strlen(start));
  }

  size_t count = std::min((size_t)(end - start), sizeof(line) - 1);
  memcpy(line, start, count);
  line[count] = 0;
}

// The width of the widest of value's lines in font
static int16_t widestLine(TFT_eSPI& tft, const char *value, uint8_t lines, uint8_t font) {
  char line[64];
  int16_t widest = 0;

  for (uint8_t n = 0; n < lines; n++) {
    statusLine(value, lines, n, line);
    widest = std::max(widest, tft.textWidth(line, font));
  }

  return widest;
}

// The font and number of lines that a status with a label shows value in
static void labelledLayout(TFT_eSPI& tft, const char *value, bool split, uint8_t& font, uint8_t& lines) {
  font = 2;
  lines = 1;

  if (strchr(value, '\n') != NULL) {
    // Its lines as they are, in the bigger font if they fit
    lines = 1 + std::count(value, value + strlen(value), '\n');
    font = widestLine(tft, value, lines, 4) <= tft.width() - 4 ? 4 : 2;
  } else {
    // The biggest font and fewest lines it fits in. If it doesn't fit, the ends are cut off.
    static const struct { uint8_t font, lines; } layouts[] = { {4, 1}, {4, 2}, {2, 1}, {2, 2}, {2, 3}, {2, 4} };
    for (auto& layout : layouts) {
      if (layout.lines > 1 && !split) {
        continue;
      }

      font = layout.font;
      lines = layout.lines;
      if (widestLine(tft, value, lines, font) <= tft.width() - 4) {
        break;
      }
    }
  }
}

// The height of a status with a label
static int16_t labelledHeight(TFT_eSPI& tft, const char *value, bool split) {
  uint8_t font, lines;
  labelledLayout(tft, value, split, font, lines);

  // At least two lines of font 4, so that changing to a value in fewer lines doesn't redraw the digits
  int16_t valueHeight = std::max(tft.fontHeight(font) * lines, tft.fontHeight(4) * 2);
  return tft.fontHeight(2) + valueHeight;
}

// Draws label at the top of sprite, and value in the middle of the space below it
static void drawLabelled(TFT_eSPI& tft, TFT_eSprite& sprite, const char *label, const char *value, bool split) {
  uint8_t font, lines;
  char line[64];
  labelledLayout(tft, value, split, font, lines);

  int16_t labelHeight = tft.fontHeight(2);
  int16_t lineHeight = tft.fontHeight(font);

  sprite.setTextDatum(TC_DATUM);
  sprite.setTextColor(STATUS_GOLD);
  sprite.drawString(label, tft.width()/2, 0, 2);

  sprite.setTextColor(STATUS_WHITE);
  int16_t y = labelHeight + (sprite.height() - labelHeight - lineHeight * lines) / 2;
  for (uint8_t n = 0; n < lines; n++, y += lineHeight) {
    statusLine(value, lines, n, line);
    sprite.drawString(line, tft.width()/2, y, font);
  }
}

void TFTs::setStatus(const char *label, const char *value, bool split) {
  claim();

  statusCount = 0;
  TFT_eSprite& sprite = getStatusSprite(labelledHeight(*this, value, split));
  drawLabelled(*this, sprite, label, value, split);

  showStatus(6000);  // Longer, as there's more to read

  release();
}

// The displays in order from the left. Their numbers run the other way on some clocks, see GLOBAL_DEFINES.h.
static const uint8_t displaysFromLeft[NUM_DIGITS] =
  { HOURS_TENS, HOURS_ONES, MINUTES_TENS, MINUTES_ONES, SECONDS_TENS, SECONDS_ONES };

void TFTs::setStatus(const DisplayStatus *statuses, uint8_t count) {
  count = std::min(count, (uint8_t)NUM_DIGITS);
  if (count == 0) {
    return;
  }

  claim();

  // Displays that had a status and won't now need their digits drawing again
  if (statusSet && (statusCount == 0 || count < statusCount)) {
    statusShrunk = true;
  }

  // One sprite, drawn for each display in turn, as each takes up to 5K. All are as high as the highest.
  int16_t height = 0;
  for (uint8_t n = 0; n < count; n++) {
    strlcpy(statusTexts[n].label, statuses[n].label, sizeof(statusTexts[n].label));
    strlcpy(statusTexts[n].value, statuses[n].value, sizeof(statusTexts[n].value));
    statusTexts[n].split = statuses[n].split;
    height = std::max(height, labelledHeight(*this, statusTexts[n].value, statusTexts[n].split));
  }
  statusCount = count;
  getStatusSprite(height);

  showStatus(6000);

  release();
}

// Shows the status for duration milliseconds
void TFTs::showStatus(unsigned long duration) {
  statusTime = millis();
  statusDuration = duration;
  statusSet = true;

  flushStripQueue(this);
  uint8_t saved = chip_select.getDigitMap();
  drawStatusEverywhere();
  flushStripQueue(this);
  chip_select.setDigitMap(saved, true);
}

void TFTs::printlnAll(const char* s) {
  claim();
  flushStripQueue(this);

  uint8_t saved = chip_select.getDigitMap();
  chip_select.setAll();

  if (getCursorY() >= height() - 10) {
    setCursor(0,0);
    fillRect(0, 0, width(), height(), TFT_BLACK);
  }
  println(s);

  chip_select.setDigitMap(saved, true);

  release();
}

void TFTs::printAll(const char* s) {
  claim();
  flushStripQueue(this);

  uint8_t saved = chip_select.getDigitMap();
  chip_select.setAll();

  if (getCursorY() >= height() - 10) {
    setCursor(0,0);
    fillRect(0, 0, width(), height(), TFT_BLACK);
  }
  print(s);

  chip_select.setDigitMap(saved, true);

  release();
}

// Draws the status on digit's display, which is selected. One status on every display can be drawn on
// several at once.
void TFTs::drawStatus(uint8_t digit) {
  if (!enabled) {
    return;
  }

  if (statusSet && statusSprite != NULL) {
    flushStripQueue(this);
    if (statusCount > 0) {
      uint8_t n = 0;
      while (n < statusCount && displaysFromLeft[n] != digit) {
        n++;
      }
      if (n == statusCount) {
        return;  // It has none
      }

      statusSprite->fillSprite(STATUS_BLACK);
      drawLabelled(*this, *statusSprite, statusTexts[n].label, statusTexts[n].value, statusTexts[n].split);
    }

    statusSprite->pushSprite(0, height() - statusSprite->height());
  }
}

// Draws the status on every display it's on. Changes which displays are selected.
void TFTs::drawStatusEverywhere() {
  if (!statusSet || statusSprite == NULL || !statusSprite->created()) {
    return;
  }

  flushStripQueue(this);
  if (statusCount == 0) {
    chip_select.setAll();
    drawStatus(HOURS_TENS);  // The same on all of them
  } else {
    for (uint8_t n = 0; n < statusCount; n++) {
      flushStripQueue(this);
      chip_select.setDigit(displaysFromLeft[n]);
      drawStatus(displaysFromLeft[n]);
    }
  }
}

void TFTs::animateRain() {
#ifdef SMOOTH_FONT
  DigitalRainAnim animator = getMatrixAnimator();
#else
  DigitalRainAnimation& animator = getMatrixAnimator();
#endif

  if (animator.loop()) {
    claim();
    flushStripQueue(this);

    uint8_t saved = chip_select.getDigitMap();

  #ifndef SMOOTH_FONT
    StaticSprite& sprite = getSprite();
    sprite.setFreeFont(MATRIX_FONT);                   // Select the font
    uint8_t tube = animator.animate(dimming);
    chip_select.setDigit(tube);
    pushRain(sprite, tube);
  #else
    chip_select.setAll();
    animator.animate(dimming);
  #endif
    drawStatusEverywhere();

    release();
  }
}

// Pushes one tube's frame from the virtual rain canvas.
void TFTs::pushRain(StaticSprite &sprite, uint8_t tube) {
  if (!statusSet || statusSprite == NULL || !statusSprite->created()) {
    sprite.pushSprite(0, 0);
    return;
  }

  int16_t statusTop = height() - statusSprite->height();
  sprite.pushSprite(0, 0, 0, 0, width(), statusTop);

  bool hasStatus = statusCount == 0;
  if (statusCount > 0) {
    for (uint8_t n = 0; n < statusCount; n++) {
      if (displaysFromLeft[n] == tube) {
        hasStatus = true;
        break;
      }
    }
  }
  if (hasStatus) {
    return;
  }

  sprite.pushSprite(0, statusTop, 0, statusTop, width(), height() - statusTop);
}

void TFTs::drawMeter(int val, bool first, const char *legend) {
  if (!enabled) {
    return;
  }

  static uint16_t last_angle = 30;

  int x = width() / 2;
  int y = height() / 2;
  int r = width() / 2;

  claim();
  flushStripQueue(this);
  uint8_t saved = chip_select.getDigitMap();

  chip_select.setAll();

  if (first) {
    last_angle = 30;
    fillCircle(x, y, r, DARKER_GREY);
    drawSmoothCircle(x, y, r, TFT_SILVER, DARKER_GREY);
    uint16_t tmp = r - 3;
    drawArc(x, y, tmp, tmp - tmp / 5, last_angle, 330, TFT_BLACK, DARKER_GREY);
  }

  r -= 3;

  // Range here is 0-100 so value is scaled to an angle 30-330
  int val_angle = map(val, 0, 100, 30, 330);


  if (last_angle != val_angle) {
    char str_buf[8];         // Buffed for string
    itoa (val, str_buf, 10); // Convert value to string (null terminated)

    setTextDatum(MC_DATUM);
    setTextColor(TFT_WHITE, DARKER_GREY, true);
    setTextFont(4);
    drawString(str_buf, x, y);

    setTextDatum(TC_DATUM);
    setTextColor(TFT_GOLD, DARKER_GREY, true);
    setTextFont(2);
    drawString(legend, x, y + (r * 0.4));

    setTextColor(defaultTextColor, defaultTextBackground, true);

    // Allocate a value to the arc thickness dependant of radius
    uint8_t thickness = r / 5;
    if ( r < 25 ) thickness = r / 3;

    // Update the arc, only the zone between last_angle and new val_angle is updated
    if (val_angle > last_angle) {
      drawArc(x, y, r, r - thickness, last_angle, val_angle, TFT_SKYBLUE, TFT_BLACK); // TFT_SKYBLUE random(0x10000)
    }
    else {
      drawArc(x, y, r, r - thickness, val_angle, last_angle, TFT_BLACK, DARKER_GREY);
    }
    last_angle = val_angle; // Store meter arc position for next redraw
  }

  chip_select.setDigitMap(saved, true);

  release();
}

void TFTs::setShowDigits(byte show) {
  showDigits = show;
}

void TFTs::setDimming(uint8_t dimming) {
  if (dimming != this->dimming) {
    SET_DIMMING(dimming);
    this->dimming = dimming;
  }
}

void TFTs::invalidateAllDigits() {
  for (uint8_t digit=0; digit < NUM_DIGITS; digit++) {
    setDigit(digit, INVALID_DIGIT, TFTs::no);
  }
}

void TFTs::begin(fs::FS& fs) {
  if (tftMutex == 0) {
    tftMutex = xSemaphoreCreateRecursiveMutex();
  }

  this->fs = &fs;
  
  // Start with all displays selected.
  chip_select.begin();
  chip_select.setAll();
  writecommand(1);

  // Initialize the super class.
  init();

#ifdef USE_DMA
  bool initiatedDMA = initDMA();
  Serial.printf("DMA initiated: %s\n", initiatedDMA ? "yes" : "no");
#endif
  
  // Clear all displays
  dmaWait();
  fillScreen(TFT_BLACK);
  dmaWait();
  invalidateAllDigits();

  // Turn power on to displays.
  TFT_BACKLIGHT_INIT; // Set pin for turning tft backlight on and off.

  enableAllDisplays();
}

void TFTs::enableAllDisplays() {
  flushStripQueue(this);
  chip_select.setAll();
  writecommand(0x29); // Display ON
  TFT_BACKLIGHT_ON;
  enabled = true;
}

void TFTs::disableAllDisplays() {
  flushStripQueue(this);
  chip_select.setAll();
  writecommand(0x28); // Display OFF
  TFT_BACKLIGHT_OFF;
  enabled = false;
}

void TFTs::clear() {
  // Start with all displays selected.
  chip_select.setAll();
  enableAllDisplays();
}

void TFTs::setDigit(uint8_t digit, const char *name, show_t show) {
  bool changed = strcmp(icons[digit], name) != 0;
  strcpy(icons[digit], name);
  
  if (show != no && (changed || show == force)) {
    showDigit(digit);
  }
}

// Helper context passed from showDigit() down to LoadImageBytesIntoSprite() so
// single-layer digits stream directly out of rotating strip slots in output_buffer
// without waiting for previous digits' free strips to finish.
namespace {
  bool streamToDisplay = false;
  uint8_t streamTargetDigit = 0xFF;
}

/* 
 * Displays the bitmap for the value to the given digit. 
 */
void TFTs::showDigit(uint8_t digit) {
  if (!enabled) {
    return;
  }

  if (*icons[digit] == 0) {
    flushStripQueue(this);
    chip_select.setDigit(digit);
    fillScreen(TFT_BLACK);
    drawStatus(digit);
    return;
  }

  unsigned long start = millis();

#ifdef USE_DMA
  // Stream each strip directly into the next free ring slot in output_buffer and
  // enqueue it for asynchronous SPI DMA. Never blocks unless the next strip slot
  // is still actively being transmitted by DMA!
  streamToDisplay = true;
  streamTargetDigit = digit;
  drawImage(digit);
  streamToDisplay = false;
  streamTargetDigit = 0xFF;
  serviceStripQueue(this);
#else
  chip_select.setDigit(digit);
  StaticSprite& sprite = drawImage(digit);
  sprite.pushSprite(0, 0);
#endif

#ifdef DEBUG_OUTPUT
  Serial.printf("Draw image took %d ms\n", millis() - start);
#endif

  if (statusSet && statusSprite != NULL) {
    flushStripQueue(this);
    chip_select.setDigit(digit);
    drawStatus(digit);
  }
}

uint8_t calc_shift(uint16_t mask) {
    uint8_t count = 0;
    if ((mask & 0xFFFF) == 0) {
        count += 16;
        mask >>= 16;
    }
    if ((mask & 0xFF) == 0) {
        count += 8;
        mask >>= 8;
    }
    if ((mask & 0xF) == 0) {
        count += 4;
        mask >>= 4;
    }
    if ((mask & 0x3) == 0) {
        count += 2;
        mask >>= 2;
    }
    if ((mask & 0x1) == 0) {
        count += 1;
    }
    return count;
}

uint16_t rotate_right(uint16_t value, int count) {
  return (value >> count) | (value << (16 - count));
}

bool TFTs::LoadBMPImageIntoBuffer(fs::File &bmpFile) {
  uint32_t bmpStart, headerSize, paletteSize = 0;
  int16_t w, h;
  uint16_t bitDepth;
  
  // First two bytes should already have been read
  bmpFile.seek(8, fs::SeekCur); // Skip file size and a reserved word
  bmpStart = read32(bmpFile); // start of bitmap
  headerSize = read32(bmpFile); // header size
  int32_t bmpWidth = read32(bmpFile); // width
  int32_t bmpHeight = read32(bmpFile); // height, negative if the rows are top down

  if (bmpWidth <= 0 || bmpWidth > TFT_WIDTH || bmpHeight == 0 || abs(bmpHeight) > TFT_HEIGHT) {
    return false;
  }
  w = bmpWidth;
  h = bmpHeight;
  uint16_t planes = read16(bmpFile); // color planes (must be 1)
  if (planes != 1) {
#ifdef DEBUG_OUTPUT
    Serial.print("Bad color planes: ");
    Serial.println(planes);
#endif
    return false;
  }

  bitDepth = read16(bmpFile);
  if (bitDepth != 24 && bitDepth != 16 && bitDepth != 1 && bitDepth != 4 && bitDepth != 2 && bitDepth != 8) {
#ifdef DEBUG_OUTPUT
    Serial.print("Bad bit depth: ");
    Serial.println(bitDepth);
#endif
    return false;
  }

  int32_t compression = read32(bmpFile);

  uint32_t *palette = NULL;
  MaskData maskData;
  if (bitDepth <= 8) // 1,2,4,8 bit bitmap: read color palette
  {
    read32(bmpFile); read32(bmpFile); read32(bmpFile); // size, w resolution, h resolution
    paletteSize = read32(bmpFile);
    if (paletteSize == 0) paletteSize = 1 << bitDepth; // if 0, size is 2^bitDepth
    if (paletteSize > (1u << bitDepth)) {
      return false;
    }

    palette = (uint32_t*)calloc(1 << bitDepth, sizeof(uint32_t));
    if (palette == NULL) {
      return false;
    }

    if (compression == 3) {
      bmpFile.seek(14 + 12 + headerSize);
    } else if (compression == 6) {
      bmpFile.seek(14 + 16 + headerSize);
    } else {
      bmpFile.seek(14 + headerSize);
    }
    for (uint16_t i = 0; i < paletteSize; i++) {
      palette[i] = read32(bmpFile);
    }
  } else if (bitDepth == 16) {
    bmpFile.seek(20, fs::SeekCur);
    if (bmpFile.position() != bmpStart) {
      maskData.rMask = read32(bmpFile);
      maskData.rShift = (calc_shift(maskData.rMask) - (5 - __builtin_popcount(maskData.rMask))) % 16;
      maskData.gMask = read32(bmpFile);
      maskData.gShift = (calc_shift(maskData.gMask) - (6 - __builtin_popcount(maskData.gMask))) % 16;
      maskData.bMask = read32(bmpFile);
      maskData.bShift = (calc_shift(maskData.bMask) - (5 - __builtin_popcount(maskData.bMask))) % 16;
      if (maskData.gMask != 0x07e0) {
        maskData.aMask = read32(bmpFile);
        maskData.aShift = calc_shift(maskData.aMask);
      }
    }
  }

  bmpFile.seek(bmpStart);

  bool loaded = LoadImageBytesIntoSprite(w, abs(h), bitDepth, ((bitDepth * w +31) >> 5) * 4, h > 0, &maskData, palette, bmpFile);
  free(palette);

  return loaded;
}

bool TFTs::LoadCLKImageIntoBuffer(fs::File &clkFile) {
  int16_t w, h;

  w = read16(clkFile);
  h = read16(clkFile);

  if (w <= 0 || w > TFT_WIDTH || h <= 0 || h > TFT_HEIGHT) {
    return false;
  }

  MaskData maskData;

  return LoadImageBytesIntoSprite(w, h, 16, w * 2, false, &maskData, 0, clkFile);
}

uint16_t TFTs::dimColor(uint16_t color) {
#ifdef DIM_WITH_TFT_BACKLIGHT_PIN
  return color;
#else
  if (dimming == 255) {
    return color;
  }

  uint16_t r, g, b;

  r = color >> 11;
  g = (color >> 5) & 0x3f;
  b = color & 0x1f;

  r *= dimming;
  g *= dimming;
  b *= dimming;
  r = r >> 8;
  g = g >> 8;
  b = b >> 8;

  return (r << 11) | (g << 5) | b;
#endif
}

void TFTs::setMonochromeColor(int color) {
  monochromeColor = color;
}

bool TFTs::LoadImageBytesIntoSprite(int16_t w, int16_t h, uint8_t bitDepth, int16_t rowSize, bool reversed, MaskData *pMaskData, uint32_t *palette, fs::File &file) {
  // Calculate top left coords of box - default to MIDDLE_CENTER
  int16_t x = (TFT_WIDTH - boxWidth) / 2;
  int16_t y = (TFT_HEIGHT - boxHeight) / 2;

  switch (imageJustification) {
    case TOP_LEFT: x = y = 0; break;
    case TOP_CENTER: y = 0; break;
    case TOP_RIGHT: x = (TFT_WIDTH - boxWidth); y = 0; break;
    case MIDDLE_LEFT: x = 0; break;
    case MIDDLE_RIGHT: x = (TFT_WIDTH - boxWidth); break;
    case BOTTOM_LEFT: x = 0; y = (TFT_HEIGHT - boxHeight); break;
    case BOTTOM_CENTER: y = (TFT_HEIGHT - boxHeight); break;
    case BOTTOM_RIGHT: x = (TFT_WIDTH - boxWidth); y = (TFT_HEIGHT - boxHeight); break;
  }

  // Center image in box
  int16_t imgXOffset = (boxWidth - w) / 2;
  int16_t imgYOffset = (boxHeight - h) / 2;

  x += imgXOffset;
  y += imgYOffset;

  uint8_t opaque = rotate_right(pMaskData->aMask, pMaskData->aShift);
  if (bitDepth == 1 && monochromeColor >= 0) {
    opaque = 1;
  }

  StaticSprite& sprite = getSprite();
  bool oldSwapBytes = sprite.getSwapBytes();
  sprite.setSwapBytes(true);

  int oneBitColor = monochromeColor >= 0 ? dimColor(monochromeColor) : -1;

#ifdef DIM_WITH_TFT_BACKLIGHT_PIN
  const bool needsConversion =
    bitDepth != 16
    || pMaskData->aMask != 0
#ifdef TFTS_FX
    || IPSClock::getFx() != IPSClock::NONE
#endif
    ;
#else
  const bool needsConversion =
    dimming != 255
    || bitDepth != 16
    || pMaskData->aMask != 0
#ifdef TFTS_FX
    || TFTs::getFx() != NONE
#endif
    ;
#endif

  // Can we stream directly out of rotating strip slots in output_buffer?
  // Enabled whenever showDigit() invoked drawImage() for a direct-to-screen
  // image (no off-screen alpha compositing onto a prior background).
  const bool useStripRing = streamToDisplay && (opaque == 0);

  if (!useStripRing) {
    // Full-screen canvas mode (e.g., Weather.cpp background + alpha icon + text):
    // wait for any prior DMA from output_buffer before mutating the canvas.
    flushStripQueue(this);

    bool leaveBackground = (opaque != 0) || (w == TFT_WIDTH && h == TFT_HEIGHT);
    if (!leaveBackground) {
      sprite.fillSprite(0);
    }
  }

  // Read multi-row chunks from LittleFS to avoid per-row VFS overhead
  const int chunkRows = kStripMaxLines;
  const size_t chunkBytes = (size_t)rowSize * chunkRows;
  uint8_t *fileChunkBuf = (uint8_t*)malloc(chunkBytes);
  uint8_t outputRowBuf[TFT_WIDTH * 2];
  uint8_t alphaBuffer[TFT_WIDTH];

  if (fileChunkBuf == NULL) {
    sprite.setSwapBytes(oldSwapBytes);
    return false;
  }

  // Helper lambda to decode a single row into the currently targeted sprite window
  auto decodeAndBlitRow = [&](const uint8_t *rowInput, int targetSpriteRow) {
    const uint8_t *rowOutPtr = rowInput;

    if (needsConversion) {
      const uint8_t *inputPtr = rowInput;
      for (int col = 0; col < w; col++) {
        uint16_t r = 0, g = 0, b = 0;
        uint32_t c = 0;
        int pixel = 0;

        switch (bitDepth) {
          case 32:
            inputPtr++;
            // fallthrough
          case 24:
            b = *inputPtr++;
            g = *inputPtr++;
            r = *inputPtr++;
            break;
          case 16: {
            uint16_t pix;
            ((uint8_t *)&pix)[0] = rowInput[col * 2];
            ((uint8_t *)&pix)[1] = rowInput[col * 2 + 1];

            r = rotate_right((pix & pMaskData->rMask), pMaskData->rShift);
            g = rotate_right((pix & pMaskData->gMask), pMaskData->gShift);
            b = rotate_right((pix & pMaskData->bMask), pMaskData->bShift);
            if (opaque != 0) {
              alphaBuffer[col] = rotate_right((pix & pMaskData->aMask), pMaskData->aShift) * 255 / opaque;
            }
            break;
          }
          case 8:
            c = palette[*inputPtr++];
            b = (c >> 3) & 0x1f; g = (c >> 10) & 0x3f; r = (c >> 19) & 0x1f;
            break;
          case 4:
            c = palette[(*inputPtr >> ((col & 0x01) ? 0 : 4)) & 0x0F];
            if (col & 0x01) inputPtr++;
            b = (c >> 3) & 0x1f; g = (c >> 10) & 0x3f; r = (c >> 19) & 0x1f;
            break;
          case 2:
            pixel = (*inputPtr >> ((3 - (col & 0x03)) << 1)) & 0x03;
            if ((col & 0x03) == 0x03) inputPtr++;
            c = palette[pixel];
            b = (c >> 3) & 0x1f; g = (c >> 10) & 0x3f; r = (c >> 19) & 0x1f;
            break;
          case 1:
            pixel = (*inputPtr >> (7 - (col & 0x07))) & 0x01;
            if ((col & 0x07) == 0x07) inputPtr++;
            alphaBuffer[col] = 255;
            if (oneBitColor >= 0 && pixel == 1) {
              r = (oneBitColor >> 11) & 0x1f;
              b = (oneBitColor) & 0x1f;
              g = (oneBitColor >> 5) & 0x3f;
            } else {
              c = palette[pixel];
              b = (c >> 3) & 0x1f; g = (c >> 10) & 0x3f; r = (c >> 19) & 0x1f;
              if (b == 0 && g == 0 && r == 0) {
                alphaBuffer[col] = 0;
              }
            }
            break;
        }
#ifdef TFTS_FX
        if (TFTs::getFx() == IPSClock::GREYSCALE) {
          uint16_t grey = (((r * 598) + 299) + (g * 587) + ((b * 228) + 114)) / 1000;
          r = grey >> 1;
          g = grey;
          b = grey >> 1;
          r = (r * (oneBitColor >> 11)) / 31;
          g = (g * ((oneBitColor >> 5) & 0x3f)) / 63;
          b = (b * (oneBitColor & 0x1f)) / 31;
        }
#endif
#ifndef DIM_WITH_TFT_BACKLIGHT_PIN
        if (dimming != 255 && bitDepth != 1) {
          r = (r * dimming) >> 8;
          g = (g * dimming) >> 8;
          b = (b * dimming) >> 8;
        }
#endif
        uint16_t finalPixel = (r << 11) | (g << 5) | b;
        outputRowBuf[col * 2 + 1] = finalPixel >> 8;
        outputRowBuf[col * 2] = finalPixel & 0xff;
      }
      rowOutPtr = outputRowBuf;
    }

    if (opaque != 0) {
      sprite.pushImageWithAlpha(x, targetSpriteRow, w, 1, (uint16_t*)rowOutPtr, alphaBuffer, 255);
    } else {
      sprite.pushImage(x, targetSpriteRow, w, 1, (uint16_t*)rowOutPtr);
    }
  };

  if (useStripRing) {
    // -----------------------------------------------------------------------
    // Ring-Buffered Strip Streaming:
    // Claim the next free strip slot in output_buffer (blocking ONLY if that
    // specific slot is still actively being transmitted by DMA from a prior
    // image or earlier strip), fill it, and immediately enqueue it for DMA.
    // -----------------------------------------------------------------------
    const bool fullScreenOpaque = (w == TFT_WIDTH && h == TFT_HEIGHT && x == 0 && y == 0);
    const int stripLines = kStripMaxLines;

    // If the image doesn't cover the full screen, clear top/bottom border bands
    if (!fullScreenOpaque && y > 0) {
      for (int topY = 0; topY < y; topY += stripLines) {
        int lines = std::min(stripLines, y - topY);
        uint8_t slot = nextWriteSlot;
        nextWriteSlot = (nextWriteSlot + 1) % DMA_STRIP_COUNT;
        waitForSlotFree(this, slot);
        memset(slotPtr(slot), 0, (size_t)TFT_WIDTH * lines * sizeof(uint16_t));
        enqueueStripJob(this, streamTargetDigit, slot, 0, topY, TFT_WIDTH, lines);
      }
    }

    // Stream image rows in strip-sized batches
    for (int rowBase = 0; rowBase < h; rowBase += stripLines) {
      int lines = std::min(stripLines, h - rowBase);
      size_t bytesToRead = (size_t)rowSize * lines;

      // Read next strip from LittleFS BEFORE waiting on the slot so flash I/O
      // overlaps with the currently-transmitting DMA strip!
      size_t bytesRead = file.read(fileChunkBuf, bytesToRead);
      int actualLines = bytesRead / rowSize;
      if (actualLines <= 0) {
        break;
      }

      uint8_t slot = nextWriteSlot;
      nextWriteSlot = (nextWriteSlot + 1) % DMA_STRIP_COUNT;

      // Only block if THIS specific strip slot is still busy on DMA
      waitForSlotFree(this, slot);

      uint16_t *slotBase = slotPtr(slot);
      if (!fullScreenOpaque) {
        memset(slotBase, 0, (size_t)TFT_WIDTH * actualLines * sizeof(uint16_t));
      }

      // Point StaticSprite temporarily at this strip slot so pushImage() writes into it
      sprite.setImg(slotBase);
      sprite.setImg8((uint8_t*)slotBase);
      sprite.setIheight(actualLines);
      sprite.setDheight(actualLines);
      sprite.setViewport(0, 0, TFT_WIDTH, actualLines);

      for (int r = 0; r < actualLines; r++) {
        int localRow = reversed ? (actualLines - 1 - r) : r;
        decodeAndBlitRow(fileChunkBuf + (size_t)r * rowSize, localRow);
      }

      // Compute destination Y on the target screen
      int destY = reversed
        ? (y + h - rowBase - actualLines)
        : (y + rowBase);

      // Enqueue this strip for DMA and immediately move on to reading the next strip
      // (or the next digit's file!) without waiting for this strip to finish sending.
      enqueueStripJob(this, streamTargetDigit, slot, 0, destY, TFT_WIDTH, actualLines);
      serviceStripQueue(this);

      if (actualLines < lines) {
        break;
      }
    }

    if (!fullScreenOpaque && (y + h) < TFT_HEIGHT) {
      for (int botY = y + h; botY < TFT_HEIGHT; botY += stripLines) {
        int lines = std::min(stripLines, TFT_HEIGHT - botY);
        uint8_t slot = nextWriteSlot;
        nextWriteSlot = (nextWriteSlot + 1) % DMA_STRIP_COUNT;
        waitForSlotFree(this, slot);
        memset(slotPtr(slot), 0, (size_t)TFT_WIDTH * lines * sizeof(uint16_t));
        enqueueStripJob(this, streamTargetDigit, slot, 0, botY, TFT_WIDTH, lines);
      }
    }

    // Restore StaticSprite full-screen geometry
    sprite.setImg8(StaticSprite::output_buffer);
    sprite.setImg((uint16_t*)StaticSprite::output_buffer);
    sprite.setIheight(TFT_HEIGHT);
    sprite.setDheight(TFT_HEIGHT);
    sprite.setViewport(0, 0, TFT_WIDTH, TFT_HEIGHT);
  } else {
    // -----------------------------------------------------------------------
    // Full-Canvas Compositing Path (Weather.cpp, alpha overlays, etc.)
    // -----------------------------------------------------------------------
    for (int rowBase = 0; rowBase < h; rowBase += chunkRows) {
      int lines = std::min(chunkRows, h - rowBase);
      size_t bytesToRead = (size_t)rowSize * lines;
      size_t bytesRead = file.read(fileChunkBuf, bytesToRead);
      int actualLines = bytesRead / rowSize;
      if (actualLines <= 0) {
        break;
      }

      for (int r = 0; r < actualLines; r++) {
        int row = rowBase + r;
        int spriteRow = reversed ? (h - row - 1) + y : row + y;
        decodeAndBlitRow(fileChunkBuf + (size_t)r * rowSize, spriteRow);
      }

      if (actualLines < lines) {
        break;
      }
    }
  }

  free(fileChunkBuf);
  sprite.setSwapBytes(oldSwapBytes);
  return true;
}

bool TFTs::LoadImageIntoBuffer(const char* filename) {
  bool loaded = false;

  // No exists() check first, it opens the file too
  fs::File file = fs->open(filename, "r");
  if (file) {
    // Allow larger chunk reads for multi-row strip streaming
    file.setBufferSize(4096);
    uint16_t magic = read16(file);

    if (magic == 0x4B43) { // look for "CK" header
      loaded = LoadCLKImageIntoBuffer(file);
    }

    if (magic == 0x4D42) {
      loaded = LoadBMPImageIntoBuffer(file);
    }

    file.close();
  }

  if (!loaded) {
    flushStripQueue(this);
    getSprite().fillSprite(0);
    if (streamToDisplay && streamTargetDigit != 0xFF) {
      chip_select.setDigit(streamTargetDigit);
      getSprite().pushSprite(0, 0);
    }
  }
  return loaded;
}

StaticSprite& TFTs::drawImage(uint8_t digit) {
#ifdef DEBUG_OUTPUT
  uint32_t StartTime = millis();
#endif
  char filename[255];

  yield();

  if (showDigits == IPSClock::WEATHER) {
    strcpy(filename, "/ips/weather_cache/");
  } else if (showDigits == IPSClock::SLIDE_SHOW) {
    strcpy(filename, "/ips/slides_cache/");
  } else {
    strcpy(filename, "/ips/cache/");
  }
  strcat(filename, icons[digit]);
  strcat(filename, ".bmp");
  
  LoadImageIntoBuffer(filename);

  return getSprite();
#ifdef DEBUG_OUTPUT
  Serial.print("img transfer: ");  
  Serial.println(millis() - StartTime);  
#endif
}


// These read 16- and 32-bit types from the SD card file.
// BMP data is stored little-endian, Arduino is little-endian too.
// May need to reverse subscript order if porting elsewhere.

uint16_t TFTs::read16(fs::File &f) {
  uint16_t result;
  ((uint8_t *)&result)[0] = f.read(); // LSB
  ((uint8_t *)&result)[1] = f.read(); // MSB
  return result;
}

uint32_t TFTs::read32(fs::File &f) {
  uint32_t result;
  ((uint8_t *)&result)[0] = f.read(); // LSB
  ((uint8_t *)&result)[1] = f.read();
  ((uint8_t *)&result)[2] = f.read();
  ((uint8_t *)&result)[3] = f.read(); // MSB
  return result;
}
//// END STOLEN CODE
