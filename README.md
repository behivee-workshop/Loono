# Loono

A MIDI channel router and four-lane step sequencer on an Arduino Uno R4 Minima. One Keylab goes in, four synths come out, and each of the four channels is a 64-step lane you record from the same keyboard — or mute, and play live through instead.

This README is the contract: the firmware in `Loono.ino` follows it, so behavior gets settled here first and implemented second.

## What it is

Notes from the keyboard enter on the opto-isolated MIDI in, get rewritten to the active channel, and leave on MIDI out down the DIN chain to the synths. Everything that isn't a note — CC, pitch bend, program change, aftertouch, clock — passes through on its own channel, untouched.

```mermaid
flowchart LR
    KB[Keylab] -->|DIN out| MI[MIDI in · RX]
    MI --> LOONO[["LOONO<br/>note channel remap"]]
    LOONO -->|MIDI out · TX| SA[Synth A]
    SA -->|thru| SB[Synth B …]
    CTRL[D2–D9 buttons + A0/A1 pots] -.-> LOONO
    LOONO -.-> OUT[OLED + NeoPixel ×4]
```

Every channel is a lane. There's no separate live mode to switch into: a lane that isn't playing anything passes the keyboard straight through, so an empty lane *is* the passthrough. What a channel does is read off its colour:

| LED | State | The channel |
|---|---|---|
| **Violet** | empty lane | nothing recorded, so nothing to play: the keyboard passes through on this channel |
| **Red** | recorded lane | has notes inside the pattern length; once the clock runs, the lane has the channel and the keys go quiet |
| **Blue** | muted | the lane is held out of the mix; the keyboard passes through again, as if it were empty |
| **Orange** | editing | keys sound *and* record into the lane (only ever the channel you're on) |
| **Blinking** | mute pending | the colour shown is the one the lane is heading for; it blinks at ~3 Hz until the downbeat makes it true. The blink runs bright on all four channels, active or not — the steady one is still the one in focus |

**Brightness is focus, colour is state.** The active channel's LED is bright, the other three sit dim in the same colour — so one glance gives you which channel the keyboard is on *and* what all four lanes are doing.

A channel is sequenced or played, never both at once — a lane with notes on a running clock is deaf to the keyboard, an idle one plays it. Colour carries all of this, so the screen never names it.

Two things are global, shared by all four lanes: the **clock** (one Play/Stop, one tempo — step 1 fires for every unmuted lane together) and the **pattern length**. Resolution is *not*: each lane runs 1/4, 1/8 or 1/16 notes independently, against that one grid.

Remapping happens per message, using whichever channel is active at that moment. Hold a key, switch channels, and the note-off lands on the new channel — so the held note sustains by itself on the channel you left. That quirk is deliberate. To stop it stranding a note, switching *into* a muted channel sends All Notes Off on it first; switching into a playing lane skips that, so it never cuts a tie the lane is legitimately holding.

Patterns are session-only. Nothing is saved; power-off loses the lanes.

## How to use it

Power up and you get a two-second `Loono` splash, then channel 1 active, four empty lanes, clock stopped — straight passthrough until you record something.

Buttons are two rows of four: `D2`–`D5` on top, `D6`–`D9` beneath.

### Sequencer

| D2 | D3 | D4 | D5 |
|---|---|---|---|
| Ch 1: select / mute | Ch 2: select / mute | Ch 3: select / mute | Ch 4: select / mute |

| D6 | D7 | D8 | D9 |
|---|---|---|---|
| Play / Stop | Edit (arm) | Type: 1/4 → 1/8 → 1/16 | Clear all |

**Row 1 is select-or-mute.** Press a channel that isn't active and it takes focus — the keyboard and the whole of row 2 now point at that lane. Press the channel that's *already* active and it toggles its own mute. One row, both jobs, and which one you get is decided by where you already are.

**A mute lands on the downbeat.** Press it mid-bar and the LED changes at once, to the colour it's heading for, **blinking** at ~3 Hz until the change is live — bright, on whichever of the four channels you pressed, so a mute queued on a lane you aren't focused on is as readable as one on the lane you are. The clock only obeys when the pattern wraps to step 1, so a lane coming back always comes back *from* its first step, downbeat included, instead of dropping in halfway through the phrase. The same goes for muting: the lane finishes the bar it's in. With the clock stopped there's no downbeat to wait for, so the mute takes effect immediately.

**An idle lane plays the keyboard.** On the same synth the lane will drive, so a melody can be found on the keys and then recorded into the lane without changing anything. A lane is idle three ways: the clock is stopped, the lane is empty, or the lane is muted. Nothing is sounding, so nothing collides — and you can jam against the other lanes while this one waits to be written. The keys only go quiet once this lane has notes inside the pattern length, isn't muted, and the clock is running: then the lane has the channel. (A key held across that transition gets an All Notes Off, so it can't strand itself on a channel that no longer forwards note-offs.)

That's why there's no live mode to switch to. Mute is the switch: blue lane, keyboard yours; unmute it on the downbeat and the lane takes the channel back.

Stop rewinds to step 1, so the next Play always starts from the top of the pattern. Clear all stays live while the clock runs — a bad pattern can be wiped without stopping — and rests every stored slot of the active lane, not just the ones currently playing. Wiping a lane turns it violet again, and the keyboard has it back.

### Edit

Arming edit stops the clock and puts the cursor on step 1.

| D2 | D3 | D4 | D5 |
|---|---|---|---|
| Prev step | Next step | Skip | Tie |

| D6 | D7 | D8 | D9 |
|---|---|---|---|
| Play / Stop | Exit edit | 1/4 → 1/8 → 1/16 | Clear all |

Row 2 never changes job: `D6` is always the transport, `D7` always moves between the lane and its editor, `D8` always cycles the lane's resolution, `D9` always clears it. `D8`/`D9` act on the lane's stored contents even while it's muted or empty and the channel is passing live keys — a lane can be set to 1/16 and wiped before it ever holds a note. Editing a muted lane works too: the cursor and the keys are audible regardless, mute only holds the lane out of the clock. Pressing Play from the editor leaves edit mode first — the cursor and the playhead don't share the screen — so hitting `D6` then `D7` auditions the lane and arms it again.

Each step holds a **chord** (up to 4 notes), a **rest**, or a **tie** that sustains whatever the last chord was. A tie on step 1 has nothing before it, so it plays as a rest.

To record: hold the keys you want and release them all. The chord commits to the cursor and the cursor advances. The first 4 notes pressed are stored; any held beyond that sound but aren't recorded. Each note keeps the velocity it was played at. **Skip** writes a rest and advances, **Tie** writes a sustain and advances, **Prev/Next** move without writing. Clear all flashes `Clear` across the whole screen for a second.

Writing the *last* step of the pattern leaves edit mode on its own, so a lane filled front to back ends itself. Prev/Next still wrap, so you can walk the cursor back round to fix a step.

Editing is audible, which is what makes a lane reviewable:

- Keys sound on the channel as you press them, so you hear what you're about to record.
- **The arrows** audition: arriving on a step by `D2`/`D3` sounds whatever it already holds. Walk the arrows to review a lane, stop on a step you don't like, play new keys over it.
- **The auto-advance doesn't.** After a commit, skip or tie the cursor hops to the next step in silence. You've just decided what the step you left holds; hearing the next step's old contents on top of that only fights the phrase you're playing in.

### Resolution

**D8 cycles the active lane's resolution**, live, whatever the lane is doing: 1/4 → 1/8 → 1/16 → 1/4. It's per lane — a 1/4 pad, a 1/8 bassline and a 1/16 hat all run together on the one clock. Every screen names the current one at the bottom of the right column (`4th`, `8th`, `16th`), and each press also flashes the new one across the panel — a three-way cycle can't be read off the press itself the way a toggle can. Lanes boot on 1/8.

Underneath, every lane is stored on one global 1/16 grid — 128 slots. A step just owns as many slots as its resolution needs: 4 for a quarter, 2 for an eighth, 1 for a sixteenth. The slots past the first take an **auto-tie** so the chord sustains across them; a rest or tie repeats through them. That's what keeps the finer grid invisible until you switch onto it, and it's why switching is free in every direction: move a 1/4 lane to 1/16 and the auto-ties are already there, waiting to be overwritten with the notes that go between the beats.

Going coarser doesn't erase anything — notes on slots the cursor no longer lands on keep playing. Writing over the step they sit inside is what replaces them. The cursor snaps back onto the step it was inside, so it never strands itself off-grid.

### Tempo and pattern length

`A0` sets tempo, 60–160 BPM, live while playing. The clock ticks in 1/16 notes — `60000 / BPM / 4` ms, so 250 ms at 60 BPM down to 94 ms at 160.

How long a chord rings is a percentage of its slot, split by tempo because one ratio doesn't suit both ends:

| Tempo | Gate | Why |
|---|---|---|
| Under 120 BPM | 70% of the slot | Long steps get space between notes instead of smearing together |
| 120 BPM and up | 90% of the slot | Short steps stay audible, with just enough gap for repeated chords to retrigger |

Both are tuning constants — adjust by ear on the real synths. A note holds through its ties and takes the gate on the last one, so a 1/8 note on a 1/8 lane rings one full 1/16 plus the gate — 85% of the eighth at the slow setting. Legato by construction; shorten `GATE_PCT_SLOW` if you want it drier.

`A1` sets pattern length, **in eighths**. Every lane always stores 64 eighths (128 slots); the pot picks how many of them play, 1–64, globally for all four lanes. It's live in every mode, mid-playback included, so the loop can be squeezed to an 8-step stutter and opened back out while the clock runs.

Shortening never erases. Record 32 steps, turn the length down to 16 and you hear steps 1–16; open it back to 32 and steps 17–32 play again exactly as recorded. A cut mid-playback takes effect at the next step boundary, so the chord already ringing finishes its gate. Length also bounds editing — at 16 the cursor covers steps 1–16 — so set the length you want before recording into it.

Length boots at **16** rather than reading the knob, so a pot left at some odd position can't decide the pattern. It takes over once *turned*, 24 ADC counts (about 1.5 steps) from where it sat at power-on, and tracks the knob absolutely from then on.

### The screen

Two columns. The left one holds the single number you actually read while playing, in the largest type the panel fits; the right one stacks the three settings beside it.

| | Muted | Sequencer | Edit |
|---|---|---|---|
| Left, size 4 | `C01` | `05` running, `S-` stopped | `05.` |
| Right, size 2 | `100` / `L16` / `8th` | `100` / `L16` / `4th` | `100` / `L16` / `16th` |
| Gap, size 1 | — | — | `-` / `Tie` / note names |
| Event | `Clear`, `8th` … centred, size 3, 0.66 s | | |

The left column is the **channel** when the lane is muted and the **step** when it isn't — the playhead in sequencer, the cursor in edit. A muted lane is the one you're playing by hand, so that's the screen that names the channel you're playing on. Step counts eighths so all four lanes read against one grid; on a 1/16 lane the off-beat gets a dot (`05.` sits between 5 and 6). A stopped lane has no playhead, so it reads `S-`; edit always shows its number, because that one is the cursor and the clock is stopped there anyway.

The right column is tempo, length and resolution (`4th`, `8th` or `16th`), each right-aligned with 3 px off the glass edge, spread over the full height: tempo on the top edge, length centred, resolution on the bottom. Length wears an `L` so `L16` can't be misread as `16th` sitting under it. The rows sit in the same places on every screen, so nothing shifts as you move between them. The edit contents take the gap above the bottom row: `-` for a rest, `Tie` for a tie, or the note names — while keys are held it shows the chord being built instead.

**Events take the whole panel**, flashing one centred word for two thirds of a second before the screen goes back to what it was showing: `Clear` on a wipe, `4th` / `8th` / `16th` on a resolution press. Play and Stop need no flash — `S-` turning into a moving number *is* the Play, and the number turning back into `S-` is the Stop.

## Wiring

Arduino Uno R4 Minima.

| Pin | Function | Notes |
|---|---|---|
| `D2`–`D5` | Buttons, row 1 | `INPUT_PULLUP`, to GND, 5 ms debounce |
| `D6`–`D9` | Buttons, row 2 | same |
| `A0` | Tempo pot | 10k, wiper to `A0`, ends to 5V and GND |
| `A1` | Length pot | same |
| `D0` / `RX` | MIDI in | Opto-isolated DIN in from the Keylab, 31250 baud |
| `D1` / `TX` | MIDI out | DIN out, daisy-chains to the synths |
| `SDA` / `SCL` | OLED | 128×64 SSD1306, I2C at 400 kHz |
| `D11` | NeoPixel ×4 | One LED per channel |

Both pots need to be real, low-impedance dividers. A floating analog pin drifts, and on `A1` that drift eventually reads as a deliberate turn and reassigns the pattern length. The first ADC sample after a channel switch is also skewed by ~20 counts on this board, so the firmware throws one read away when priming each pot.

### Firmware

```
arduino-cli compile --fqbn arduino:renesas_uno:minima .
arduino-cli upload -p /dev/cu.usbmodemXXXX --fqbn arduino:renesas_uno:minima .
```

Build with `-DLOONO_SELFTEST` for a version that runs the step, gate, tie, resolution, mute, length and pot assertions over USB serial at 9600 baud instead of operating normally. It repeats from `loop()`, so the output can't be missed by opening the port late:

```
arduino-cli compile --fqbn arduino:renesas_uno:minima \
  --build-property "compiler.cpp.extra_flags=-DLOONO_SELFTEST" .
```

`upload` flashes whatever is in the sketch's build cache, and `--output-dir` doesn't isolate it — so a selftest compile leaves the test firmware there, and the next bare upload sends *that*, which sits on the splash forever. Always `compile --clean` immediately before flashing production. The two builds are within a few hundred bytes of each other, so size won't tell them apart — the tell is the board: a selftest flash sits on the `Loono` splash forever and prints over USB serial.

Two rules the code is built around, both from a previous build that was abandoned over MIDI latency and notes landing off-grid:

- **MIDI first, always.** MIDI is read and forwarded before any display or LED work in the loop, and never blocked — no `delay()` outside `setup()`.
- **Never redraw the OLED on the step path.** A full 128×64 frame over I2C costs ~25 ms against a 94 ms slot at 160 BPM, so redraws are throttled and skipped near a step boundary.
