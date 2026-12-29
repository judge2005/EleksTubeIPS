#ifndef TFTS_H
#define TFTS_H

// Call up the LittleFS FLASH filing system this is part of the ESP Core
#define FS_NO_GLOBALS
#include <FS.h>
#include <TFT_eSPI.h>
#include "ChipSelect.h"
#include "DigitalRainAnimation.h"

#define TFT_PWM_CHANNEL 0
#define TFT_PWM_FREQ 20000   // PWM frequency for TFT dimming (Hz)
#define TFT_PWM_RESOLUTION 8 // PWM resolution for TFT dimming (bits)

class StaticSprite : public TFT_eSprite {
public:
  StaticSprite(TFT_eSPI *tft) : TFT_eSprite(tft) {}
  void pushSprite(int32_t x, int32_t y);
  void pushSprite(int32_t x, int32_t y, uint16_t transparent);
  bool pushSprite(int32_t tx, int32_t ty, int32_t sx, int32_t sy, int32_t sw, int32_t sh);
  void pushImageWithTransparency(int32_t x, int32_t y, int32_t w, int32_t h, uint16_t *data, uint16_t transparentColor = 0);
  void pushImageWithAlpha(int32_t x, int32_t y, int32_t w, int32_t h, uint16_t *data, uint8_t *alpha, uint8_t opaque);
  void setImg(uint16_t *img) { _img = img; }
  void setImg8(uint8_t *img) { _img8 = img; }
  void setIheight(int32_t height) { _iheight = height; }
  void setDheight(int32_t height) { _dheight = height; }
  void init();

  #ifdef PSRAM_SPRITE
  static uint8_t *output_buffer;
  #else
  static uint8_t output_buffer[(TFT_HEIGHT * TFT_WIDTH + 1) * sizeof(uint16_t)];
  #endif
};

struct MaskData {
  uint16_t rMask = 0xf800;
  uint16_t gMask = 0x07e0;
  uint16_t bMask = 0x001f;
  uint16_t aMask = 0;
  uint8_t rShift = 11;
  uint8_t gShift = 5;
  uint8_t bShift = 0;
  uint8_t aShift = 0;
};

class TFTs : public TFT_eSPI {
public:
  TFTs() : TFT_eSPI(), chip_select(), enabled(false)
    {}

  // no == Do not send to TFT. yes == Send to TFT if changed. force == Send to TFT.
  enum show_t { no, yes, force };
  enum image_justification_t { TOP_LEFT, TOP_CENTER, TOP_RIGHT, MIDDLE_LEFT, MIDDLE_CENTER, MIDDLE_RIGHT, BOTTOM_LEFT, BOTTOM_CENTER, BOTTOM_RIGHT };
#ifdef TFTS_FX
  enum GRAPHICS_FX {
    NONE = 0,
    GREYSCALE,
    TINT
  };

  static ByteConfigItem& getFx() { static ByteConfigItem fx("fx", TINT); return fx; }
#endif
  static const char* INVALID_DIGIT;

  void claim();
  void release();

  void begin(fs::FS& fs);
  void clear();
  void setShowDigits(byte);

  void setDigit(uint8_t digit, const char* name, show_t show=yes);
  const char* getDigitName(uint8_t index) { return icons[index]; }

  void invalidateAllDigits();

  void showAllDigits() { for (uint8_t digit=0; digit < NUM_DIGITS; digit++) showDigit(digit); }
  void showDigit(uint8_t digit);
  StaticSprite& drawImage(uint8_t digit);
  StaticSprite& getSprite();
  void waitDMA();

  void animateRain();

  void setImageJustification(image_justification_t value) { imageJustification = value; }
  void setBox(uint16_t w, uint16_t h) { boxWidth = w; boxHeight = h; }
  // Controls the power to all displays
  void enableAllDisplays();
  void disableAllDisplays();
  void toggleAllDisplays()           { if (enabled) disableAllDisplays(); else enableAllDisplays(); }
  bool isEnabled()                   { return enabled; }
  void setDimming(uint8_t dimming);

  // Making chip_select public so we don't have to proxy all methods, and the caller can just use it directly.
  ChipSelect chip_select;

  void setStatus(const char*);
  void setStatus(const String& s) { setStatus(s.c_str()); }
  // A small label above a value in bigger text. The value can have line breaks, or if split, a value
  // too long for one line can go on more.
  void setStatus(const char *label, const char *value, bool split = false);
  // A different one of those on each of the first count displays from the left, so all of them can be read
  // at once. The displays after them show as they are.
  struct DisplayStatus { const char *label; const char *value; bool split; };
  void setStatus(const DisplayStatus *statuses, uint8_t count);
  bool checkStatus();
  bool hasStatus() { return statusSet; }  // Until checkStatus() finds it has run out
  void printlnAll(const char* s);
  void printAll(const char* s);
  void drawMeter(int val, bool first, const char *legend);

  uint16_t dimColor(uint16_t pixel);
  void setMonochromeColor(int color);

private:
  static SemaphoreHandle_t tftMutex;

  StaticSprite& getStatusSprite(int16_t height);
  void showStatus(unsigned long duration);
#ifdef SMOOTH_FONT
  DigitalRainAnim& getMatrixAnimator();
#else
  DigitalRainAnimation& getMatrixAnimator();
#endif
  void drawStatus(uint8_t digit);
  void drawStatusEverywhere();
  void pushRain(StaticSprite &sprite, uint8_t tube);

  byte showDigits = 0;
  image_justification_t imageJustification = MIDDLE_CENTER;
  uint16_t boxWidth = TFT_WIDTH;
  uint16_t boxHeight = TFT_HEIGHT;
  uint8_t dimming = 255; // amount of dimming graphics
  int monochromeColor = -1;

  unsigned long statusTime = 0;
  unsigned long statusDuration = 5000;
  bool statusSet = false;
  bool statusShrunk = false;
  // Copies of the statuses from setStatus(statuses, count), 0 of them when one status is on every display
  struct StatusText { char label[24]; char value[64]; bool split; };
  StatusText statusTexts[NUM_DIGITS];
  uint8_t statusCount = 0;

  uint16_t defaultTextColor = TFT_WHITE;
  uint16_t defaultTextBackground = TFT_BLACK;
  uint8_t current_graphic = 1;
  char icons[NUM_DIGITS][16];

  bool enabled;
  fs::FS* fs;

  bool LoadImageIntoBuffer(const char* filename);
  bool LoadBMPImageIntoBuffer(fs::File &file);
  bool LoadCLKImageIntoBuffer(fs::File &file);
  bool LoadImageBytesIntoSprite(int16_t w, int16_t h, uint8_t bpp, int16_t rowSize, bool reversed, MaskData *pMaskData, uint32_t *palette, fs::File &file);

  uint16_t read16(fs::File &f);
  uint32_t read32(fs::File &f);

  uint8_t FileInBuffer=255; // invalid, always load first image
  uint8_t NextFileRequired = 0; 
};

extern TFTs *tfts;


#endif // TFTS_H
