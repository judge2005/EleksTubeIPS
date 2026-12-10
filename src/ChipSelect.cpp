#include "ChipSelect.h"

#if !defined(TFT_DIRECT_SELECT)
void ChipSelect::begin() {
  pinMode(CSSR_LATCH_PIN, OUTPUT);
  pinMode(CSSR_DATA_PIN, OUTPUT);
  pinMode(CSSR_CLOCK_PIN, OUTPUT);

  digitalWrite(CSSR_DATA_PIN, LOW);
  digitalWrite(CSSR_CLOCK_PIN, LOW);
  digitalWrite(CSSR_LATCH_PIN, LOW);
  update();
}

void ChipSelect::update() {
  uint8_t to_shift = (~digits_map) << 2;

  digitalWrite(CSSR_LATCH_PIN, LOW);
  shiftOut(CSSR_DATA_PIN, CSSR_CLOCK_PIN, LSBFIRST, to_shift);
  digitalWrite(CSSR_LATCH_PIN, HIGH);
}
#else
const int ChipSelect::lcdEnablePins[NUM_DIGITS] = {TFT_ENABLE_H10, TFT_ENABLE_H1, TFT_ENABLE_M10, TFT_ENABLE_M1, TFT_ENABLE_S10, TFT_ENABLE_S1};

void ChipSelect::begin() {
  // Initialize all six different pins for the CS of each LCD as OUTPUT and set it to HIGH (disabled)
  for (int i = 0; i < NUM_DIGITS; ++i)
  {
    pinMode(lcdEnablePins[i], OUTPUT);
  }

  update();
}

void ChipSelect::update() {
  for (int i = 0; i < NUM_DIGITS; i++)
  {
    digitalWrite(lcdEnablePins[i], (digits_map & (1 << i)) ? LOW : HIGH);
  }
}
#endif