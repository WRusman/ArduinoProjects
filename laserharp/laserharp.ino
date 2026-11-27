/*
  laserharp.ino — USB MIDI controller for Arduino Pro Micro (ATmega32U4)

  - 12 photodiode channels via 2x 74HC14 Schmitt inverters -> MIDI Note On/Off
  - VL53L0X time-of-flight sensor (I2C)                      -> MIDI CC (continuous)

  Libraries (Library Manager):
    - "MIDIUSB"  by Arduino
    - "VL53L0X"  by Pololu

  Board: "Arduino Leonardo" or SparkFun "Pro Micro" (5V/16MHz)
*/

#include <Wire.h>
#include <MIDIUSB.h>
#include <VL53L0X.h>

// ---------------- Configuration ----------------
const uint8_t MIDI_CH      = 0;      // 0 = MIDI channel 1
const uint8_t NOTE_VEL     = 100;

// Input pins (74HC14 outputs). A0=18, A1=19. Pins 2/3 are reserved for I2C.
const uint8_t inPins[12] = { 4, 5, 6, 7, 8, 9, 10, 14, 15, 16, 18, 19 };
// Notes: C4 chromatic up. Change to any scale you like.
const uint8_t notes[12]  = { 60, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70, 71 };

// With the photodiode circuit described (light -> 74HC14 output LOW),
// HIGH = beam blocked / dark. Set to LOW to trigger on light instead.
const uint8_t ACTIVE_LEVEL = HIGH;
const uint16_t DEBOUNCE_MS = 5;

// VL53L0X -> CC mapping
const uint8_t  TOF_CC        = 1;     // CC1 = mod wheel
const uint16_t TOF_MIN_MM    = 40;    // distance mapped to CC 127 (closest)
const uint16_t TOF_MAX_MM    = 400;   // distance mapped to CC 0   (farthest)
const bool     TOF_INVERT    = true;  // true: closer = higher value
const float    TOF_SMOOTH    = 0.30f; // EMA factor, 0..1 (higher = faster/less smooth)
const bool     TOF_RESET_OUT = false; // send 0 when hand leaves range
// ------------------------------------------------

VL53L0X tof;
bool     tofOk = false;
float    tofFilt = -1;
int16_t  tofLastCC = -1;

bool     state[12];        // debounced logical state (true = active)
bool     raw[12];
uint32_t changedAt[12];

static inline void noteOn(uint8_t n)  { midiEventPacket_t p = {0x09, uint8_t(0x90 | MIDI_CH), n, NOTE_VEL}; MidiUSB.sendMIDI(p); }
static inline void noteOff(uint8_t n) { midiEventPacket_t p = {0x08, uint8_t(0x80 | MIDI_CH), n, 0};        MidiUSB.sendMIDI(p); }
static inline void sendCC(uint8_t c, uint8_t v) { midiEventPacket_t p = {0x0B, uint8_t(0xB0 | MIDI_CH), c, v}; MidiUSB.sendMIDI(p); }

void setup() {
  for (uint8_t i = 0; i < 12; i++) {
    pinMode(inPins[i], INPUT);           // 74HC14 drives the line actively, no pull-up needed
    raw[i] = state[i] = (digitalRead(inPins[i]) == ACTIVE_LEVEL);
    changedAt[i] = 0;
  }
  // Don't fire notes for channels that are already active at power-up
  // (state is pre-loaded above, so only real transitions produce MIDI).

  Wire.begin();
  Wire.setClock(400000);
  tof.setTimeout(50);
  if (tof.init()) {
    tof.setMeasurementTimingBudget(20000); // 20 ms -> ~50 Hz updates
    tof.startContinuous();
    tofOk = true;
  }
}

void scanInputs() {
  uint32_t now = millis();
  bool sent = false;
  for (uint8_t i = 0; i < 12; i++) {
    bool r = (digitalRead(inPins[i]) == ACTIVE_LEVEL);
    if (r != raw[i]) { raw[i] = r; changedAt[i] = now; }
    if (raw[i] != state[i] && (now - changedAt[i]) >= DEBOUNCE_MS) {
      state[i] = raw[i];
      if (state[i]) noteOn(notes[i]); else noteOff(notes[i]);
      sent = true;
    }
  }
  if (sent) MidiUSB.flush();
}

void pollTof() {
  if (!tofOk) return;
  // Non-blocking: only read when a new measurement is ready, so the
  // photodiode scan never stalls waiting on I2C.
  if ((tof.readReg(VL53L0X::RESULT_INTERRUPT_STATUS) & 0x07) == 0) return;

  uint16_t mm = tof.readRangeContinuousMillimeters(); // returns immediately and clears the interrupt
  if (tof.timeoutOccurred()) return;

  if (mm > TOF_MAX_MM + 50) {          // nothing in range (sensor reports ~8190 for no target)
    if (TOF_RESET_OUT && tofLastCC != 0) { sendCC(TOF_CC, 0); MidiUSB.flush(); tofLastCC = 0; }
    tofFilt = -1;
    return;
  }

  mm = constrain(mm, TOF_MIN_MM, TOF_MAX_MM);
  tofFilt = (tofFilt < 0) ? mm : tofFilt + TOF_SMOOTH * (mm - tofFilt);

  float v = (tofFilt - TOF_MIN_MM) * 127.0f / (TOF_MAX_MM - TOF_MIN_MM);
  if (TOF_INVERT) v = 127.0f - v;

  // Hysteresis: require > 0.6 step change to avoid flickering between two values
  if (tofLastCC < 0 || fabs(v - tofLastCC) > 0.6f) {
    int16_t cc = constrain((int16_t)(v + 0.5f), 0, 127);
    if (cc != tofLastCC) { sendCC(TOF_CC, cc); MidiUSB.flush(); tofLastCC = cc; }
  }
}

void loop() {
  scanInputs();
  pollTof();
  // Drain incoming MIDI so the host's buffer doesn't stall (we ignore it)
  midiEventPacket_t rx;
  do { rx = MidiUSB.read(); } while (rx.header != 0);
}
