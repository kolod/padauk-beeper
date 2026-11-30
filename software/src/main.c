#include <pdk/device.h>
#include "auto_sysclock.h"
#include "delay.h"
#include "melodies.h"
#include "config.h"
#include "startup.h"

// Timer16 runs from ILRC / 64 and wakes the chip on every rising edge of
// counter bit 9, i.e. every 1024 * 64 = 65536 ILRC cycles (~1.2 s)
#define PAUSE_WAKEUPS ((PAUSE_SECONDS * ILRC_FREQ + 32768UL) / 65536UL)

uint8_t clkmd;  // calibrated IHRC system clock, set by the startup code

void interrupt(void) __interrupt(0) {
  INTRQ = 0;  // only used to wake up from stopexe
}

void delay_ms(uint8_t time) {
  while (time--) {
    _delay_ms(1);
  }
}

#if BUZZER_BRIDGE
// Two identical PWM generators from IHRC: PWMG2 drives PA3, PWMG0 drives PA0 inverted.
// The note table holds Timer2 bounds B (period 128 * (B + 1) IHRC clocks). A PWMG period
// is 64 * (CB + 1) clocks, so CB = 2B + 1 gives the same frequency, and the duty value
// DB = B with DB0 = 1 gives exactly 50 %. Stopped generators leave both pins low.
void tone(uint8_t pitch) {
  PWMG2C = 0;
  PWMG0C = 0;

  if (pitch != R) {
    uint8_t b = note_tm2b[pitch];
    uint16_t cb = 2 * b + 1;
    uint8_t cubh = cb >> 2;                           // bound bits [10:3]
    uint8_t cubl = (uint8_t)(cb << 6);                // bound bits [2:1] in [7:6]
    uint8_t dth = b >> 2;                             // duty bits [10:3]
    uint8_t dtl = (uint8_t)((b << 6) | (1 << 5));     // duty bits [2:1] and DB0 = 1

    PWMG2S = PWMG2S_PRESCALE_DIV64;
    PWMG0S = PWMG0S_PRESCALE_DIV64;
    PWMG2CUBH = cubh;
    PWMG2CUBL = cubl;
    PWMG0CUBH = cubh;
    PWMG0CUBL = cubl;
    PWMG2DTL = dtl;                                   // low byte must be written first
    PWMG2DTH = dth;
    PWMG0DTL = dtl;
    PWMG0DTH = dth;

    // Start both with cleared counters, one instruction apart (< 1 counter step)
    PWMG2C = (uint8_t)(PWMG2C_ENABLE | PWMG2C_RESET_COUNTER | PWMG2C_OUT_PA3 | PWMG2C_CLK_IHRC);
    PWMG0C = (uint8_t)(PWMG0C_ENABLE | PWMG0C_RESET_COUNTER | PWMG0C_INVERT_OUT | PWMG0C_OUT_PA0 |
                       PWMG0C_CLK_IHRC);
  }
}
#else
void tone(uint8_t pitch) {
  if (pitch == R) {
    // TM2B = 0 would still toggle the output at ~62 kHz, so stop the timer
    TM2C = 0;
  } else {
    TM2S = 3 << 5;  // prescaler /64, scaler /1
    TM2B = note_tm2b[pitch];
    TM2CT = 0;
    TM2C = (uint8_t)(TM2C_MODE_PERIOD | TM2C_OUT_PA3 | TM2C_CLK_IHRC);
  }
}
#endif

void playMelody(uint8_t number) {
  uint16_t i = 0;  // the melody table is longer than 255 bytes

  // Skip to the selected melody: each one ends with 0
  while (number) {
    if (melodies[i++] == 0) {
      number--;
    }
  }

  uint8_t unit = melodies[i++];
  uint8_t note;

  while ((note = melodies[i++])) {
    uint8_t length = duration_16ths[note & 7];

    tone(note >> 3);
    while (--length) {
      delay_ms(unit);
    }
    delay_ms(unit - NOTE_GAP_MS);

    tone(R);
    delay_ms(NOTE_GAP_MS);
  }
}

// Read the select pins once with pull-ups, then disconnect them again,
// so a pin tied to GND draws no current afterwards.
uint8_t readSelection() {
  PAPH = (uint8_t)SEL_MASK;
  PADIER = (uint8_t)SEL_MASK;
  _delay_ms(1);  // let the pull-ups charge the pins

  uint8_t pins = ~PA;

  PADIER = 0;
  PAPH = 0;

  uint8_t selection = 0;
  if (pins & (1 << SEL0_BIT)) selection |= 1;
  if (pins & (1 << SEL1_BIT)) selection |= 2;
  if (pins & (1 << SEL2_BIT)) selection |= 4;
  return selection;
}

// Low-power sleep between melodies: only ILRC and Timer16 keep running
void pause() {
  CLKMD = (uint8_t)(CLKMD_ILRC | CLKMD_ENABLE_ILRC | CLKMD_ENABLE_IHRC);
  CLKMD &= ~CLKMD_ENABLE_IHRC;

  T16M = (uint8_t)(T16M_CLK_ILRC | T16M_CLK_DIV64 | T16M_INTSRC_9BIT);
  T16C = 0;
  INTRQ = 0;
  INTEN = INTEN_T16;
  __engint();

  for (uint8_t i = PAUSE_WAKEUPS; i; i--) {
    __stopexe();
  }

  __disgint();
  INTEN = 0;
  T16M = T16M_CLK_DISABLE;

  // Back to the calibrated IHRC clock, delays and TM2 depend on it
  CLKMD = clkmd;
}

void main() {
  // All pins: digital input off (floating pins neither leak nor wake the chip),
  // no pull-ups; the buzzer pin is an output driven low, also while asleep
  PA = 0;
#if BUZZER_BRIDGE
  PAC = (1 << BUZZER_BIT) | (1 << BUZZER2_BIT);
#else
  PAC = (1 << BUZZER_BIT);
#endif
#ifdef PBDIER
  PBDIER = 0;
#endif

  clkmd = CLKMD;
  uint8_t selection = readSelection();

  // Plays until the battery is empty (low-voltage reset at 1.8 V)
  while (1) {
    playMelody(selection);
    pause();
  }
}

// Startup code - Setup/calibrate system clock
unsigned char STARTUP_FUNCTION(void) {
  // Lowest low-voltage reset level, so the device keeps working until the
  // battery is nearly empty and then resets cleanly instead of misbehaving.
  // Other fuse options are kept at their blank-chip values.
#if defined(PMS150C)
  PDK_SET_FUSE(FUSE_SECURITY_OFF | FUSE_LVR_1V8 | FUSE_IO_DRV_NORMAL | FUSE_BOOTUP_FAST);
#elif defined(PMS150G)
  PDK_SET_FUSE(FUSE_SECURITY_OFF | FUSE_LVR_1V8 | FUSE_PA5_OPEN_DRAIN | FUSE_BOOTUP_FAST);
#elif defined(MISCLVR_1V8)
  MISCLVR = (uint8_t)MISCLVR_1V8;  // PFS154 / PFS122: LVR is a register, not a fuse
#endif

  // Initialize the system clock (CLKMD register) with the IHRC, ILRC, or EOSC clock source and correct divider.
  // The AUTO_INIT_SYSCLOCK() macro uses F_CPU (defined in the Makefile) to choose the IHRC or ILRC clock source and divider.
  // Alternatively, replace this with the more specific PDK_SET_SYSCLOCK(...) macro from pdk/sysclock.h
  AUTO_INIT_SYSCLOCK();

  // Insert placeholder code to tell EasyPdkProg to calibrate the IHRC or ILRC internal oscillator.
  // The AUTO_CALIBRATE_SYSCLOCK(...) macro uses F_CPU (defined in the Makefile) to choose the IHRC or ILRC oscillator.
  // Alternatively, replace this with the more specific EASY_PDK_CALIBRATE_IHRC(...) or EASY_PDK_CALIBRATE_ILRC(...) macro from easy-pdk/calibrate.h
  AUTO_CALIBRATE_SYSCLOCK(TARGET_VDD_MV);

  return 0;   // Return 0 to inform SDCC to continue with normal initialization.
}
