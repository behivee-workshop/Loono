// Loono — MIDI channel router + 4-lane sequencer, 1/4, 1/8 or 1/16 per lane
// Board: Arduino Uno R4 Minima
// Behavior spec: see README.md (that doc is the contract, this follows it)
//
// Pins:
//   D2-D5   buttons row 1 (INPUT_PULLUP)
//   D6-D9   buttons row 2 (INPUT_PULLUP)
//   A0      tempo pot, 60-160 BPM
//   A1      pattern length pot, 1-64 eighths (global)
//   D0/RX1  MIDI in (opto circuit, Serial1 @ 31250 baud)
//   D1/TX1  MIDI out (Serial1 @ 31250 baud)
//   SDA/SCL OLED 128x64 (SSD1306, I2C)
//   D11     NeoPixel x4

#include <MIDI.h>
#include <Bounce2.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Adafruit_NeoPixel.h>

MIDI_CREATE_INSTANCE(decltype(Serial1), Serial1, MIDI);

#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);

#define NEOPIXEL_PIN 11
#define NEOPIXEL_COUNT 4
Adafruit_NeoPixel pixels(NEOPIXEL_COUNT, NEOPIXEL_PIN, NEO_GRB + NEO_KHZ800);

#define POT_PIN A0      // BPM
#define LEN_POT_PIN A1  // pattern length

#define NUM_CH 4
// The grid is 1/16 everywhere under the hood; patLen counts eighths, so a
// lane needs two slots per eighth. A 1/8 lane writes the pair together, the
// off-beat slot taking an auto-tie; a 1/16 lane writes each slot on its own.
#define NUM_STEPS 128  // 1/16 slots stored per lane; patLen picks how many play
#define MAX_LEN (NUM_STEPS / 2)  // longest pattern, in eighths
#define MAX_CHORD 4

#define BPM_MIN 60
#define BPM_MAX 160
// Gate as a percentage of the step, split by tempo — tune by ear (README).
#define GATE_PCT_SLOW 70  // under 120 BPM
#define GATE_PCT_FAST 90  // 120 BPM and up
#define GATE_SPLIT_BPM 120

// Pot is sampled on an interval so the IIR actually smooths, then held in a
// deadband so ADC jitter can't flicker the BPM (which would also thrash the
// display and wobble the step length). Both are tuning values.
#define POT_INTERVAL_US 5000
#define POT_DEADBAND 4
// The length pot must be *turned* to take over the 16-step default, so ADC
// noise (or a floating pin) can't silently decide the pattern. 24 counts is
// ~1.5 length steps — far above the jitter the deadband already absorbs.
#define POT_TAKEOVER 24
// A real pot never quite reaches either rail (wiper end resistance, ADC
// headroom), so the ends of the sweep would never hit the end values: at the
// top the length pot stuck at 63 of 64. The outer POT_EDGE counts at each end
// are flattened onto the extremes. Widen it if an end is still unreachable.
#define POT_EDGE 12

// Full-frame OLED refresh is ~25ms at 400kHz, so it must never land on a step
// boundary (94ms at 160 BPM). Throttled, and skipped near the next step.
#define DISPLAY_MIN_INTERVAL_US 90000
#define DISPLAY_STEP_GUARD_US 40000

// How long an audition of a step rings when you arrive on it, and how long a
// "cleared" confirmation stays on screen. Both tuning values.
// Half-period of the pending-mute blink: ~3 Hz, fast enough to read as "not
// yet" and slow enough not to strobe. Tuning value.
#define BLINK_US 150000

#define PREVIEW_US 350000
#define TOAST_US 666000  // ~2/3 second: long enough to read, short enough
                         // not to sit on top of the lane you're editing

enum StepType : uint8_t { STEP_REST, STEP_CHORD, STEP_TIE };

struct Step {
  uint8_t type;
  uint8_t count;
  uint8_t notes[MAX_CHORD];
  uint8_t vels[MAX_CHORD];
};

struct Channel {
  bool muted;                      // what the button says: the LED follows this
  bool muteLive;                   // what the clock obeys, synced at step 1
  uint8_t slots;                   // 1/16 slots per step: 4 = 1/4, 2 = 1/8, 1 = 1/16
  Step steps[NUM_STEPS];
  uint8_t soundCount;              // notes currently ringing from this lane
  uint8_t soundNotes[MAX_CHORD];
  bool gateArmed;                  // false = note rides on into a tie
  uint32_t gateDeadline;           // micros
};

Channel chans[NUM_CH];
uint8_t active = 0;
bool editing = false;
bool playing = false;
uint8_t playStep = 0;
uint8_t editCursor = 0;
// Pattern length in eighths, shared by all lanes like the clock.
// Shortening never erases: lengthen again and the steps come back.
uint8_t patLen = 16;
uint32_t stepStart = 0;  // micros
uint16_t bpm = 100;

// Live-key tracking, used only while editing: a chord commits once every note
// it recorded has been released. Deliberately independent of any other held
// key, so a 5th note or a phantom NoteOn can't wedge recording.
bool keyHeld[128];
uint8_t recNotes[MAX_CHORD];
uint8_t recVels[MAX_CHORD];
uint8_t recCount = 0;

const uint8_t BUTTON_PINS[] = {2, 3, 4, 5, 6, 7, 8, 9};
const uint8_t NUM_BUTTONS = sizeof(BUTTON_PINS) / sizeof(BUTTON_PINS[0]);
Bounce buttons[NUM_BUTTONS];

bool displayDirty = true;
uint32_t lastDraw = 0;
const char *toastMsg = nullptr;  // brief confirmation line, e.g. "Step cleared"
uint32_t toastUntil = 0;
uint32_t ledCache[NUM_CH] = {1, 1, 1, 1};  // impossible value forces first show

struct Pot {
  uint8_t pin;
  uint32_t accum;         // IIR, 8x the filtered value
  uint16_t lastFiltered;
  uint16_t anchor;        // where it sat at boot, for the takeover test
};
Pot bpmPot = {POT_PIN, 0, 0, 0};
Pot lenPot = {LEN_POT_PIN, 0, 0, 0};
bool lenPotLive = false;  // false until A1 is actually turned

const char *NOTE_NAMES[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};

// One slot = one 1/16 note. Microseconds, not millis: at 160 BPM a slot is
// 93.75ms, and truncating that to 93ms runs the tempo fast and drifts the grid.
uint32_t stepUs() { return 15000000UL / bpm; }

// Slots in the playing window, and how far the edit cursor jumps per press.
uint8_t slotLen() { return patLen * 2; }
uint8_t stride() { return chans[active].slots; }

uint32_t gateUs() {
  uint8_t pct = (bpm >= GATE_SPLIT_BPM) ? GATE_PCT_FAST : GATE_PCT_SLOW;
  return stepUs() / 100 * pct;
}

// A tie at step 1 has nothing before it to sustain, so it plays as a rest.
uint8_t effectiveType(uint8_t c, uint8_t idx) {
  uint8_t t = chans[c].steps[idx].type;
  if (t == STEP_TIE && idx == 0) return STEP_REST;
  return t;
}

// Nothing to collide with if the playing window holds no chords: an empty lane
// is silent whether the clock runs or not, so the keyboard can have it. Only
// the playing window counts — steps parked past the length are not heard.
bool laneEmpty(uint8_t c) {
  uint8_t len = slotLen();
  for (uint8_t i = 0; i < len; i++) {
    if (chans[c].steps[i].type == STEP_CHORD) return false;
  }
  return true;
}

// The keyboard sounds unless the active lane is busy playing over it: muted,
// stopped or empty, the channel is free and the keys have it.
bool livePassthrough() {
  return !playing || chans[active].muteLive || laneEmpty(active);
}

void stopSounding(uint8_t c) {
  for (uint8_t i = 0; i < chans[c].soundCount; i++) {
    MIDI.sendNoteOff(chans[c].soundNotes[i], 0, c + 1);
  }
  chans[c].soundCount = 0;
  chans[c].gateArmed = false;
}

// Mute takes effect at the top of the pattern, never mid-bar: a lane coming
// back always comes back on its first step, which is usually the one carrying
// the downbeat. So the button sets .muted and the clock syncs .muteLive.
void applyMutes() {
  for (uint8_t c = 0; c < NUM_CH; c++) {
    if (chans[c].muteLive == chans[c].muted) continue;
    chans[c].muteLive = chans[c].muted;
    if (chans[c].muteLive) {
      stopSounding(c);  // nothing left ringing on a lane that just went quiet
    } else if (c == active) {
      // The lane takes the channel back, so a key held through the unmute
      // would never get its note off forwarded. Clear it now.
      MIDI.sendControlChange(123, 0, c + 1);
    }
  }
  displayDirty = true;
}

void toggleMute(uint8_t c) {
  chans[c].muted = !chans[c].muted;
  if (!playing) applyMutes();  // stopped: no downbeat to wait for
  displayDirty = true;
}

void setActive(uint8_t c) {
  active = c;
  // Clears a note stranded on this channel by the hold-and-switch quirk.
  // Skipped for a lane that may legitimately be sustaining a tie.
  if (chans[c].muteLive) MIDI.sendControlChange(123, 0, c + 1);
  displayDirty = true;
}

void stopClock() {
  playing = false;
  applyMutes();  // nothing left to quantize to, so pending mutes land now
  playStep = 0;  // stop, not pause: the next Play starts from step 1
  for (uint8_t c = 0; c < NUM_CH; c++) stopSounding(c);
  displayDirty = true;
}

void fireStep() {
  uint8_t nextIdx = (playStep + 1) % slotLen();
  for (uint8_t c = 0; c < NUM_CH; c++) {
    if (chans[c].muteLive) continue;
    Step &s = chans[c].steps[playStep];
    uint8_t type = effectiveType(c, playStep);

    // A following tie must not be cut off by this step's gate.
    bool nextTies = (effectiveType(c, nextIdx) == STEP_TIE);

    if (type == STEP_CHORD) {
      stopSounding(c);
      for (uint8_t i = 0; i < s.count; i++) {
        MIDI.sendNoteOn(s.notes[i], s.vels[i], c + 1);
        chans[c].soundNotes[i] = s.notes[i];
      }
      chans[c].soundCount = s.count;
      if (s.count && !nextTies) {
        chans[c].gateDeadline = stepStart + gateUs();
        chans[c].gateArmed = true;
      }
    } else if (type == STEP_TIE) {
      if (chans[c].soundCount && !nextTies) {
        chans[c].gateDeadline = stepStart + gateUs();
        chans[c].gateArmed = true;
      }
    } else {
      stopSounding(c);
    }
  }
}

void startClock() {
  playing = true;
  // A key held across this would never get its note off forwarded once the
  // lane takes the channel back. Same reasoning as applyMutes.
  if (!livePassthrough()) MIDI.sendControlChange(123, 0, active + 1);
  stepStart = micros();
  fireStep();
  displayDirty = true;
}

void advanceClock(uint32_t now) {
  uint32_t su = stepUs();
  if (now - stepStart < su) return;
  stepStart += su;  // accumulate, so the grid doesn't drift with loop jitter
  if (now - stepStart >= su * 2) stepStart = now;  // resync if we fell behind
  playStep = (playStep + 1) % slotLen();  // shortening lands back in the window here
  if (playStep == 0) applyMutes();  // the downbeat is where mute changes land
  fireStep();
  displayDirty = true;
}

void updateGates(uint32_t now) {
  for (uint8_t c = 0; c < NUM_CH; c++) {
    if (chans[c].gateArmed && (int32_t)(now - chans[c].gateDeadline) >= 0) {
      stopSounding(c);
    }
  }
}

void toast(const char *msg) {
  toastMsg = msg;
  toastUntil = micros() + TOAST_US;
  displayDirty = true;
}

// Arriving on a step sounds whatever it holds, so the arrows double as a way to
// audition a prepared lane and stop on the step you want to replace.
void previewStep() {
  Step &s = chans[active].steps[editCursor];
  stopSounding(active);
  if (s.type != STEP_CHORD || !s.count) return;
  for (uint8_t i = 0; i < s.count; i++) {
    MIDI.sendNoteOn(s.notes[i], s.vels[i], active + 1);
    chans[active].soundNotes[i] = s.notes[i];
  }
  chans[active].soundCount = s.count;
  chans[active].gateDeadline = micros() + PREVIEW_US;
  chans[active].gateArmed = true;
}

// The length pot is live in every mode, mid-playback included. Playback wraps
// into range on its own at the next step; the edit cursor has to be pulled in.
void setPatLen(uint8_t n) {
  if (n == patLen) return;
  patLen = n;
  if (editCursor >= slotLen()) editCursor = slotLen() - stride();
  displayDirty = true;
}

// preview = false for the hop after a write: you've just decided what that
// step holds, so hearing the *next* step's old contents only gets in the way of
// playing the next thing in.
void moveCursor(int8_t delta, bool preview) {
  uint8_t len = slotLen();
  editCursor = (editCursor + len + delta * stride()) % len;
  editCursor -= editCursor % stride();  // a length not divisible by the stride
                                        // wraps off-grid; snap back on
  if (preview) previewStep();
  displayDirty = true;
}

// What the right column and the toast both call the current resolution.
const char *resName() {
  uint8_t n = chans[active].slots;
  return (n == 1) ? "16th" : (n == 2) ? "8th" : "4th";
}

// Per lane, and live while editing. A coarser lane can only sit on its own
// beats, so the cursor snaps back onto the step it was inside.
void setResolution(uint8_t slots) {
  chans[active].slots = slots;
  editCursor -= editCursor % slots;
  displayDirty = true;
}

// One button, three resolutions: 1/4 -> 1/8 -> 1/16 -> 1/4. Three states can't
// be read off one press the way a toggle can, so the new one is flashed.
void cycleResolution() {
  uint8_t n = chans[active].slots;
  setResolution(n == 4 ? 2 : n == 2 ? 1 : 4);
  toast(resName());
}

void exitEdit() {
  editing = false;
  recCount = 0;  // abandon a half-held chord rather than carry it out
  stopSounding(active);
  displayDirty = true;
}

// Writing the pattern's last step finishes the lane, so edit mode drops out
// instead of wrapping to step 1 and overwriting what's already there. The
// arrows still wrap, so the cursor can be walked back round on purpose.
void advanceAfterWrite() {
  if (editCursor + stride() >= slotLen()) exitEdit();
  else moveCursor(1, false);
}

// The slots a step covers past its first belong to the note just written: a
// chord sustains into them as ties, a rest or tie repeats. That is what makes
// the 1/16 grid invisible until the lane is switched onto it.
void fillTail(uint8_t type) {
  for (uint8_t j = 1; j < chans[active].slots; j++) {
    Step &tail = chans[active].steps[editCursor + j];
    tail.type = (type == STEP_CHORD) ? STEP_TIE : type;
    tail.count = 0;
  }
}

void writeStep(uint8_t type) {
  Step &s = chans[active].steps[editCursor];
  s.type = type;
  s.count = 0;
  fillTail(type);
  advanceAfterWrite();
}

void commitChord() {
  Step &s = chans[active].steps[editCursor];
  s.type = STEP_CHORD;
  s.count = recCount;
  for (uint8_t i = 0; i < recCount; i++) {
    s.notes[i] = recNotes[i];
    s.vels[i] = recVels[i];
  }
  recCount = 0;
  fillTail(STEP_CHORD);
  advanceAfterWrite();
}

void clearChannel(uint8_t c) {
  for (uint8_t i = 0; i < NUM_STEPS; i++) {
    chans[c].steps[i].type = STEP_REST;
    chans[c].steps[i].count = 0;
  }
  stopSounding(c);
  displayDirty = true;
}

void enterEdit() {
  stopClock();
  editing = true;
  editCursor = 0;
  recCount = 0;
  memset(keyHeld, 0, sizeof(keyHeld));  // drop stale holds from before edit
  previewStep();
  displayDirty = true;
}

void noteOn(uint8_t note, uint8_t vel) {
  if (editing) {
    if (!keyHeld[note]) {
      if (recCount < MAX_CHORD) {  // first 4 win, extras only sound
        recNotes[recCount] = note;
        recVels[recCount] = vel;  // chords keep the velocity they were played at
        recCount++;
      }
      keyHeld[note] = true;
      displayDirty = true;
    }
    MIDI.sendNoteOn(note, vel, active + 1);  // audition: hear what you record
  } else if (livePassthrough()) {
    // A stopped or empty lane has nothing to collide with, so it passes live
    // keys like a standard channel — that's how you find the melody first.
    MIDI.sendNoteOn(note, vel, active + 1);
  }
  // a running lane stays silent to the keyboard: sequenced or played, never both
}

void noteOff(uint8_t note) {
  if (editing) {
    MIDI.sendNoteOff(note, 0, active + 1);  // end the audition
    if (!keyHeld[note]) return;
    keyHeld[note] = false;
    if (!recCount) return;
    for (uint8_t i = 0; i < recCount; i++) {
      if (keyHeld[recNotes[i]]) return;  // chord still being held
    }
    commitChord();
  } else if (livePassthrough()) {
    // Uses whichever channel is active right now — this is what lets a held
    // note keep sounding on the channel you switched away from.
    MIDI.sendNoteOff(note, 0, active + 1);
  }
}

void readMidi() {
  while (MIDI.read()) {
    midi::MidiType type = MIDI.getType();
    uint8_t d1 = MIDI.getData1();
    uint8_t d2 = MIDI.getData2();
    if (type == midi::NoteOn && d2 > 0) {
      noteOn(d1, d2);
    } else if (type == midi::NoteOff || (type == midi::NoteOn && d2 == 0)) {
      noteOff(d1);
    } else {
      // CC, bend, program change, aftertouch keep their incoming channel;
      // the library routes real-time (clock/start/stop) on its own.
      MIDI.send(type, d1, d2, MIDI.getChannel());
    }
  }
}

void handleButton(uint8_t i) {
  // Row 2 is the same four jobs in every mode: transport, edit in/out,
  // resolution, clear-all. Nothing here depends on editing or playing, so it
  // runs ahead of the mode branches.
  if (i >= NUM_CH) {
    switch (i) {
      case 4:
        // Playing while the cursor is live would be two readouts fighting over
        // one screen and keys that record instead of pass, so Play leaves the
        // editor — D7 arms it again.
        if (playing) {
          stopClock();
        } else {
          if (editing) exitEdit();
          startClock();
        }
        break;
      case 5:
        if (editing) exitEdit();
        else enterEdit();
        break;
      case 6:
        // Live on a muted lane too — the right column names the setting
        // whatever the lane is doing, so a resolution can be set in advance.
        cycleResolution();
        break;
      case 7:
        // Live on a muted lane too: the steps are still stored there, so this
        // is how you wipe one before bringing it back in.
        clearChannel(active);
        toast("Clear");
        break;
    }
    return;
  }

  if (editing) {
    switch (i) {
      case 0: moveCursor(-1, true); break;
      case 1: moveCursor(1, true); break;
      case 2: writeStep(STEP_REST); break;  // skip
      case 3: writeStep(STEP_TIE); break;   // tie
    }
    return;
  }

  // The channel row is select-or-mute: a different channel takes focus, the
  // one already in focus toggles its mute.
  if (i == active) toggleMute(active);
  else setActive(i);
}

// Primed from the real wiper so the first reading isn't an eighth of it. The
// first read after an ADC channel switch sits ~20 counts off (measured on the
// board), which is most of POT_TAKEOVER, so that one is thrown away.
void primePot(Pot &p) {
  analogRead(p.pin);
  p.accum = (uint32_t)analogRead(p.pin) << 3;
  p.lastFiltered = p.accum >> 3;
  p.anchor = p.lastFiltered;
}

// Scale a raw pot reading, with the unreachable ends of the sweep clamped so
// both lo and hi are actually attainable.
uint16_t potMap(uint16_t v, uint16_t lo, uint16_t hi) {
  v = constrain(v, POT_EDGE, 1023 - POT_EDGE);
  return map(v, POT_EDGE, 1023 - POT_EDGE, lo, hi);
}

// true with *out filled when this pot moved past the deadband.
bool potMoved(Pot &p, uint16_t &out) {
  p.accum = p.accum - (p.accum >> 3) + analogRead(p.pin);
  uint16_t filtered = p.accum >> 3;
  int16_t drift = (int16_t)filtered - (int16_t)p.lastFiltered;
  if (drift < POT_DEADBAND && drift > -POT_DEADBAND) return false;
  p.lastFiltered = filtered;
  out = filtered;
  return true;
}

void readPots(uint32_t now) {
  static uint32_t lastSample = 0;
  if (now - lastSample < POT_INTERVAL_US) return;
  lastSample = now;

  uint16_t v;
  if (potMoved(bpmPot, v)) {
    uint16_t next = potMap(v, BPM_MIN, BPM_MAX);
    if (next != bpm) {
      bpm = next;
      displayDirty = true;
    }
  }
  // 1024 counts over 64 eighths is 16 per step, well clear of the deadband.
  if (potMoved(lenPot, v)) {
    if (!lenPotLive) {
      int16_t turned = (int16_t)v - (int16_t)lenPot.anchor;
      if (turned >= POT_TAKEOVER || turned <= -POT_TAKEOVER) lenPotLive = true;
    }
    if (lenPotLive) setPatLen(potMap(v, 1, MAX_LEN));
  }
}

void updateLeds(uint32_t now) {
  bool changed = false;
  bool blank = (now / BLINK_US) & 1;  // the off half of the blink
  for (uint8_t c = 0; c < NUM_CH; c++) {
    uint32_t color;
    // Four states, one colour each; brightness says which one is in focus.
    // Edit (orange) only ever applies to the channel you're on.
    uint8_t s = (editing && c == active) ? 0
              : chans[c].muted           ? 1
              : !laneEmpty(c)            ? 2
                                         : 3;
    uint32_t bright = s == 0 ? pixels.Color(24, 8, 0)    // orange — editing
                    : s == 1 ? pixels.Color(0, 6, 26)    // blue   — muted
                    : s == 2 ? pixels.Color(26, 0, 0)    // red    — lane has notes
                             : pixels.Color(12, 0, 24);  // violet — empty lane
    if (c == active) {
      color = bright;
    } else {
      color = s == 1 ? pixels.Color(0, 1, 3)
            : s == 2 ? pixels.Color(3, 0, 0)
                     : pixels.Color(1, 0, 3);
    }
    // A mute waiting for the downbeat already shows the colour it's heading
    // for; blinking it is what says the lane hasn't got there yet. The blink
    // runs bright on every channel — a dim pixel blinking to black is only a
    // few counts of swing, which you can't see across a desk — and a blinking
    // LED still can't be mistaken for the active one, which is steady.
    if (chans[c].muted != chans[c].muteLive) color = blank ? 0 : bright;
    if (color != ledCache[c]) {
      ledCache[c] = color;
      pixels.setPixelColor(c, color);
      changed = true;
    }
  }
  if (changed) pixels.show();
}

// Glyph advances. The ink is one pixel narrower per size, so a right-aligned
// run gets that back or its last column falls off the panel.
#define CHAR_W2 12
#define CHAR_PAD2 2

// Two columns. Left is the one number you read while playing, in size 4; right
// stacks the three settings in size 2, right-aligned and spread over the full
// height — tempo on the top edge, length centred, resolution on the bottom.
// Size-2 ink is 14px of its 16px cell, which is what the two end rows are set
// against. The edit contents then take the gap above the bottom row.
//
// Size 4 is the largest the left column fits: three glyphs ink out to x=68,
// and the widest right-column row ("16th") reaches back to x=79.
#define BIG_Y 0
// Right-aligned type would otherwise sit flush against the glass edge.
#define MARGIN_R 3
#define SET_Y1 0
#define SET_Y2 25
#define SET_Y3 50
#define INFO_Y 40

// Channel ids are always two digits: 01 .. 12.
void printNum2(uint8_t n) {
  if (n < 10) display.print('0');
  display.print(n);
}

// One word, size 3, in the middle of an otherwise empty panel. Transport and
// clear say what they did this way and then get out of the screen's way.
void drawCentered3(const char *msg) {
  int16_t bx, by;
  uint16_t bw, bh;
  display.setTextSize(3);
  display.getTextBounds(msg, 0, 0, &bx, &by, &bw, &bh);
  display.setCursor((SCREEN_WIDTH - bw) / 2 - bx, (SCREEN_HEIGHT - bh) / 2 - by);
  display.print(msg);
}

// Left column: the channel on a played screen, the step on a lane screen.
// Step counts eighths so all four lanes read against one grid; a 1/16 lane
// dots the off-beat ("05." sits between 5 and 6) to place it inside that.
// A stopped lane has no playhead to show, so it says so instead. Edit always
// shows its number: that one is the cursor, and the clock is always stopped.
void drawBigColumn() {
  display.setTextSize(4);
  display.setCursor(0, BIG_Y);
  if (!editing && chans[active].muted) {
    display.print('C');
    printNum2(active + 1);
  } else if (!editing && !playing) {
    display.print("S-");
  } else {
    uint8_t slot = editing ? editCursor : playStep;
    printNum2(slot / 2 + 1);
    if ((slot & 1) && chans[active].slots == 1) display.print('.');
  }
}

// Right column: tempo, length, resolution. Each is right-aligned on its own
// row, so the stack stays a column however many digits a value takes.
void printRight2(uint8_t y, const char *text, uint8_t len) {
  display.setCursor(SCREEN_WIDTH - MARGIN_R - len * CHAR_W2 + CHAR_PAD2, y);
  display.print(text);
}

// Counted rather than formatted: snprintf costs ~10KB of flash here. Pass 0
// for no prefix; length takes an "L" so L16 can't be misread as the 16th.
void printRightNum2(uint8_t y, uint16_t n, char prefix) {
  uint8_t len = (n >= 100) ? 3 : (n >= 10) ? 2 : 1;
  if (prefix) len++;
  display.setCursor(SCREEN_WIDTH - MARGIN_R - len * CHAR_W2 + CHAR_PAD2, y);
  if (prefix) display.print(prefix);
  display.print(n);
}

void drawSettingsColumn() {
  display.setTextSize(2);
  printRightNum2(SET_Y1, bpm, 0);
  printRightNum2(SET_Y2, patLen, 'L');
  const char *r = resName();
  printRight2(SET_Y3, r, strlen(r));
}

void printNoteName(uint8_t note) {
  display.print(NOTE_NAMES[note % 12]);
  display.print((int)(note / 12) - 1);
}

// The foot of the edit screen: held keys while a chord is being built,
// otherwise what the step already holds.
void drawStepLine() {
  display.setTextSize(1);
  display.setCursor(0, INFO_Y);

  uint8_t count = recCount;
  const uint8_t *notes = recNotes;
  if (!count) {
    Step &st = chans[active].steps[editCursor];
    if (st.type == STEP_TIE) {
      display.print("Tie");
      return;
    }
    if (st.type != STEP_CHORD || !st.count) {
      display.print("-");  // rest
      return;
    }
    count = st.count;
    notes = st.notes;
  }
  for (uint8_t i = 0; i < count; i++) {
    if (i) display.print(" ");
    printNoteName(notes[i]);
  }
}

// ponytail: full-buffer redraw (~25ms over I2C); upgrade to partial window
// writes if the throttle + step guard below ever proves too coarse.
void updateDisplay(uint32_t now) {
  if (!displayDirty) return;
  if (now - lastDraw < DISPLAY_MIN_INTERVAL_US) return;
  if (playing) {
    uint32_t elapsed = now - stepStart;
    uint32_t su = stepUs();
    if (su > elapsed && su - elapsed < DISPLAY_STEP_GUARD_US) return;  // step imminent
  }

  display.clearDisplay();

  // Mode is read off the LED colors, so the screen never names it.
  if (toastMsg) {
    drawCentered3(toastMsg);  // an event owns the whole panel while it lasts
  } else {
    drawBigColumn();
    drawSettingsColumn();
    if (editing) drawStepLine();
  }

  display.display();
  lastDraw = now;
  displayDirty = false;
}

// Build with -DLOONO_SELFTEST to assert the step/gate/tie logic over USB serial.
#ifdef LOONO_SELFTEST
uint8_t stFails = 0;
void stCheck(const char *name, long got, long want) {
  if (got != want) {
    stFails++;
    Serial.print("FAIL ");
  } else {
    Serial.print("ok   ");
  }
  Serial.print(name);
  Serial.print(" got=");
  Serial.print(got);
  Serial.print(" want=");
  Serial.println(want);
}

void selftest() {
  stFails = 0;

  bpm = 60;  stCheck("stepUs@60 is 1/16 note", stepUs(), 250000);
  bpm = 120; stCheck("stepUs@120", stepUs(), 125000);
  bpm = 160; stCheck("stepUs@160 keeps .75ms", stepUs(), 93750);

  bpm = 100; stCheck("gate@100 slow 70pct", gateUs(), 105000);
  bpm = 120; stCheck("gate@120 fast 90pct", gateUs(), 112500);

  patLen = 16;
  stCheck("16 eighths is 32 slots", slotLen(), 32);
  chans[0].slots = 2;
  stCheck("eighth lane strides 2", stride(), 2);
  chans[0].slots = 1;
  stCheck("sixteenth lane strides 1", stride(), 1);
  chans[0].slots = 4;
  stCheck("quarter lane strides 4", stride(), 4);
  cycleResolution();
  stCheck("cycle 1/4 goes to 1/8", stride(), 2);
  cycleResolution();
  stCheck("cycle 1/8 goes to 1/16", stride(), 1);
  cycleResolution();
  stCheck("cycle 1/16 wraps to 1/4", stride(), 4);
  chans[0].slots = 2;

  clearChannel(0);
  stCheck("cleared step is rest", chans[0].steps[3].type, STEP_REST);

  chans[0].steps[0].type = STEP_TIE;
  chans[0].steps[5].type = STEP_TIE;
  stCheck("tie at step 1 is rest", effectiveType(0, 0), STEP_REST);
  stCheck("tie mid-lane ties", effectiveType(0, 5), STEP_TIE);
  clearChannel(0);

  // A chord followed by a tie must not schedule a gate cut, or the tie is silent.
  chans[0].muted = false;
  chans[0].muteLive = false;
  chans[0].steps[2].type = STEP_CHORD;
  chans[0].steps[2].count = 1;
  chans[0].steps[2].notes[0] = 60;
  chans[0].steps[3].type = STEP_TIE;
  playStep = 2;
  stepStart = micros();
  fireStep();
  stCheck("chord before tie rides", chans[0].gateArmed, 0);
  stCheck("chord is sounding", chans[0].soundCount, 1);

  playStep = 3;  // the tie itself ends the chain and takes the gate
  stepStart = micros();
  fireStep();
  stCheck("tie still sounding", chans[0].soundCount, 1);
  stCheck("tie arms the cut", chans[0].gateArmed, 1);

  playStep = 4;  // rest clears it
  stepStart = micros();
  fireStep();
  stCheck("rest silences lane", chans[0].soundCount, 0);

  // An empty chord step must not arm a gate with nothing to cut.
  clearChannel(0);
  chans[0].steps[1].type = STEP_CHORD;
  chans[0].steps[1].count = 0;
  playStep = 1;
  stepStart = micros();
  fireStep();
  stCheck("empty chord arms nothing", chans[0].gateArmed, 0);

  // Recording: 5th note ignored, chord commits only when its own notes drop.
  clearChannel(0);
  editing = true;
  editCursor = 0;
  recCount = 0;
  memset(keyHeld, 0, sizeof(keyHeld));
  noteOn(60, 100); noteOn(64, 90); noteOn(67, 80); noteOn(72, 70);
  noteOn(76, 60);  // 5th, must be dropped
  stCheck("chord caps at 4", recCount, 4);
  noteOff(60); noteOff(64); noteOff(67);
  stCheck("no commit while held", chans[0].steps[0].type, STEP_REST);
  noteOff(72);
  stCheck("commits on last release", chans[0].steps[0].type, STEP_CHORD);
  stCheck("commit kept 4 notes", chans[0].steps[0].count, 4);
  stCheck("commit kept velocity", chans[0].steps[0].vels[1], 90);
  stCheck("off-beat auto-tied", chans[0].steps[1].type, STEP_TIE);
  stCheck("cursor advanced an eighth", editCursor, 2);
  noteOff(76);  // stray release of the ignored note must not re-commit
  stCheck("stray release is inert", editCursor, 2);

  // A 1/16 lane owns each slot outright: no auto-tie, cursor walks by one.
  clearChannel(0);
  chans[0].slots = 1;
  editCursor = 0;
  recCount = 0;
  memset(keyHeld, 0, sizeof(keyHeld));
  noteOn(60, 100); noteOff(60);
  stCheck("sixteenth leaves off-beat", chans[0].steps[1].type, STEP_REST);
  stCheck("sixteenth cursor steps one", editCursor, 1);
  // Writing the off-beat, then dropping to 1/8, snaps onto its own eighth.
  writeStep(STEP_TIE);
  editCursor = 5;
  setResolution(2);
  stCheck("drop to 1/8 snaps even", editCursor, 4);
  stCheck("off-beat note survives", chans[0].steps[1].type, STEP_TIE);
  editCursor = 6;
  setResolution(4);
  stCheck("drop to 1/4 snaps to four", editCursor, 4);
  chans[0].slots = 2;
  editing = true;

  // A 1/4 step owns four slots: three auto-ties behind it, cursor jumps four.
  clearChannel(0);
  chans[0].slots = 4;
  editCursor = 0;
  recCount = 0;
  memset(keyHeld, 0, sizeof(keyHeld));
  noteOn(60, 100); noteOff(60);
  stCheck("quarter ties slot 1", chans[0].steps[1].type, STEP_TIE);
  stCheck("quarter ties slot 3", chans[0].steps[3].type, STEP_TIE);
  stCheck("quarter leaves slot 4", chans[0].steps[4].type, STEP_REST);
  stCheck("quarter cursor jumps 4", editCursor, 4);
  chans[0].slots = 2;
  editing = true;

  // Arrows audition the step they land on; the hop after a write does not.
  clearChannel(0);
  chans[0].slots = 2;
  editing = true;
  chans[0].steps[2].type = STEP_CHORD;
  chans[0].steps[2].count = 2;
  chans[0].steps[2].notes[0] = 60;
  chans[0].steps[2].notes[1] = 64;
  editCursor = 0;
  writeStep(STEP_REST);  // lands on slot 2 by auto-advance
  stCheck("write advance is silent", chans[0].soundCount, 0);
  stCheck("write advance landed", editCursor, 2);
  moveCursor(-1, true);
  moveCursor(1, true);  // arrive on the same step by arrow
  stCheck("arrow auditions the step", chans[0].soundCount, 2);
  stopSounding(0);
  editing = true;

  // An empty lane passes the keyboard through even with the clock running.
  clearChannel(0);
  editing = false;
  active = 0;
  chans[0].muted = false;
  chans[0].muteLive = false;
  playing = true;
  stCheck("empty playing lane passes keys", livePassthrough(), 1);
  chans[0].steps[4].type = STEP_CHORD;
  chans[0].steps[4].count = 1;
  stCheck("lane with a chord is not empty", laneEmpty(0), 0);
  stCheck("playing lane with notes stays silent", livePassthrough(), 0);
  playing = false;
  stCheck("stopped lane passes keys", livePassthrough(), 1);

  // Mute is quantized to the downbeat: the button changes intent at once, the
  // clock only obeys it when the pattern wraps to step 1.
  playing = true;
  toggleMute(0);
  stCheck("button sets mute intent", chans[0].muted, 1);
  stCheck("clock still unmuted mid-bar", chans[0].muteLive, 0);
  playStep = slotLen() - 1;
  stepStart = micros();
  advanceClock(micros() + stepUs());
  stCheck("wrap lands on step 1", playStep, 0);
  stCheck("mute lands on the downbeat", chans[0].muteLive, 1);
  stCheck("muted lane passes keys", livePassthrough(), 1);
  // Step 1 is included on the way back in: the unmute is live before it fires.
  toggleMute(0);
  playStep = slotLen() - 1;
  stepStart = micros();
  advanceClock(micros() + stepUs());
  stCheck("unmute lands on the downbeat", chans[0].muteLive, 0);
  stCheck("unmuted lane holds the keys off", livePassthrough(), 0);
  // Stopped, there is no downbeat to wait for.
  playing = false;
  toggleMute(0);
  stCheck("stopped mute lands at once", chans[0].muteLive, 1);
  toggleMute(0);
  clearChannel(0);
  editing = true;

  // Length windows playback and the cursor without erasing anything past it.
  clearChannel(0);
  patLen = 16;
  editCursor = 30;       // last eighth of a 32-slot window
  chans[0].steps[40].type = STEP_CHORD;  // outside the window
  chans[0].steps[40].count = 1;
  chans[0].steps[40].notes[0] = 72;
  moveCursor(1, true);
  stCheck("cursor wraps at length", editCursor, 0);
  editCursor = 12;
  setPatLen(8);          // no-op, cursor must stay put
  stCheck("same length leaves cursor", editCursor, 12);
  patLen = 16;
  editCursor = 24;
  setPatLen(8);
  stCheck("shrink pulls cursor in", editCursor, 14);
  playStep = 40;
  stepStart = micros();
  advanceClock(micros() + stepUs());
  stCheck("playback wraps into window", playStep < slotLen(), 1);
  setPatLen(32);
  stCheck("step past old length survives", chans[0].steps[40].count, 1);
  stCheck("its note survives", chans[0].steps[40].notes[0], 72);
  patLen = 16;

  stCheck("pot bottom reaches 1", potMap(0, 1, MAX_LEN), 1);
  stCheck("pot top reaches 64", potMap(1023, 1, MAX_LEN), MAX_LEN);
  stCheck("just inside top still 64", potMap(1023 - POT_EDGE, 1, MAX_LEN), MAX_LEN);
  stCheck("pot mid is mid", potMap(511, 1, MAX_LEN), 32);
  stCheck("pot top reaches BPM_MAX", potMap(1023, BPM_MIN, BPM_MAX), BPM_MAX);

  editing = true;
  editCursor = slotLen() - 2;
  writeStep(STEP_REST);
  stCheck("last step exits edit", editing, 0);
  stCheck("cursor stays on last step", editCursor, slotLen() - 2);
  editing = true;
  editCursor = 0;
  writeStep(STEP_REST);
  stCheck("earlier step stays in edit", editing, 1);
  editing = false;

  playStep = 7;
  stopClock();
  stCheck("stop rewinds to step 1", playStep, 0);

  editing = false;
  clearChannel(0);
  chans[0].muted = false;
  chans[0].muteLive = false;
  chans[0].slots = 2;
  editCursor = 0;
  toastMsg = nullptr;
  playStep = 0;
  recCount = 0;
  memset(keyHeld, 0, sizeof(keyHeld));
  bpm = 100;

  Serial.print("LOONO SELFTEST ");
  Serial.println(stFails ? "FAILED" : "PASSED");
}
#endif

void setup() {
  for (uint8_t i = 0; i < NUM_BUTTONS; i++) {
    buttons[i].attach(BUTTON_PINS[i], INPUT_PULLUP);
    buttons[i].interval(5);
  }

  MIDI.begin(MIDI_CHANNEL_OMNI);  // before clearChannel, which sends note offs
  MIDI.turnThruOff();

  for (uint8_t c = 0; c < NUM_CH; c++) {
    chans[c].muted = false;      // boot: four empty lanes, ch1 active, stopped
    chans[c].muteLive = false;
    chans[c].slots = 2;          // every lane starts on eighths
    clearChannel(c);
  }

  pixels.begin();

  display.begin(SSD1306_SWITCHCAPVCC, 0x3C);
  Wire.setClock(400000);
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  // GFX wraps on the full 12px cell, not the 10px glyph, so a right-aligned
  // run would bounce its last character onto the next line. Nothing drawn
  // here relies on wrapping.
  display.setTextWrap(false);
  drawCentered3("Loono");
  display.display();
  delay(2000);  // splash; the only delay() in the sketch

  primePot(bpmPot);
  primePot(lenPot);
  bpm = potMap(bpmPot.lastFiltered, BPM_MIN, BPM_MAX);
  // Length boots at its default instead of the knob, so a pot left at 3 or 57
  // doesn't decide the pattern; the first turn of A1 takes it over.
  displayDirty = true;

#ifdef LOONO_SELFTEST
  Serial.begin(9600);  // selftest build re-runs from loop() so it can't be missed
#endif
}

void loop() {
#ifdef LOONO_SELFTEST
  static uint32_t lastRun = 0;
  if (millis() - lastRun > 3000) {
    lastRun = millis();
    selftest();
  }
  return;  // test build does not run normal operation
#endif

  readMidi();  // MIDI first, always — nothing below it may block

  uint32_t now = micros();
  if (playing) advanceClock(now);
  updateGates(now);

  if (toastMsg && (int32_t)(now - toastUntil) >= 0) {
    toastMsg = nullptr;
    displayDirty = true;
  }

  for (uint8_t i = 0; i < NUM_BUTTONS; i++) {
    buttons[i].update();
    if (buttons[i].fell()) handleButton(i);
  }

  readPots(now);
  updateLeds(now);
  updateDisplay(now);
}
