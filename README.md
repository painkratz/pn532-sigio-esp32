# pn532-sigio-esp32

**Turn a cheap PN532 board and an ESP32-S3 into a MIFARE Classic card, one that
real readers accept. No second microcontroller needed.**

Read a card once, then leave it at home: the ESP32 answers the reader in its
place, login handshake and encrypted data included. It has been tested against a
real door lock, which opened on every tap.

This is an ESP32-S3 port of the idea behind
[SecLabz/pn532-unleashed-lib](https://github.com/SecLabz/pn532-unleashed-lib),
which does the same with an RP2040. If your project already runs on an ESP32,
you don't need the extra chip.

---

## Why this is harder than it sounds

The PN532 can read MIFARE Classic cards, but it can't *be* one. Its built-in
card mode won't use your UID or your sector keys, so readers that check either
one reject it.

The workaround uses two test pins on the PN532 that most people never touch:

- **SIGOUT** gives out the reader's raw signal: the field dropping for a few
  microseconds wherever the reader sends a bit.
- **SIGIN** switches the PN532's antenna load on and off. That is how a card
  answers.

So the PN532 becomes just an antenna, and the ESP32 does everything else in
software:

```
  door lock / phone                PN532                      ESP32-S3
 ┌───────────────┐  13.56 MHz  ┌──────────────┐  SIGOUT  ┌────────────────────────┐
 │    reader     │ ──────────▶ │  analog      │ ───────▶ │ decode reader frames   │
 │               │             │  front end   │          │ run the card's Crypto1 │
 │               │ ◀────────── │  only        │ ◀─────── │ build the reply bits   │
 └───────────────┘   load      └──────────────┘  SIGIN   └────────────────────────┘
                   modulation
```

The hard part is timing. A card must start its answer exactly **91 µs** after
the reader stops talking, or on a later 9.4 µs bit boundary. Each bit is drawn
as 16 steps of 0.59 µs. The ESP32 meets that by timing every edge against the
CPU's cycle counter at 240 MHz, with interrupts switched off while it listens.

## What you get

- **Read and save:** hold a card on the antenna at boot. The board reads all 64
  blocks and stores them in flash.
- **Emulate:** the board answers as that card, with the same UID and data, and
  logins with **Key A or Key B**. Encrypted reads and logins to further sectors
  during a session (nested authentication) work too.
- **Survives power-off:** with no card on the antenna at boot, it uses the copy
  saved last time.
- **Recover a reader's key:** if a reader logs in with a key the firmware
  doesn't know, the serial log prints the values
  [mfkey32](https://github.com/RfidResearchGroup/proxmark3) needs to recover it.
- **Plain serial log:**

  ```
  Emulating card 1A2B3C4D
  auth key B sector 11 ok
  read block 44
  read block 45
  read block 46
  ```

**Limits:** MIFARE Classic 1K with a 4-byte UID only. The emulated card is
read-only: a reader's WRITE is logged and ignored.

## What you need

| Part | Notes |
| --- | --- |
| ESP32-S3 board | Must run at 240 MHz. Developed on an N16R8. |
| PN532 module | You must be able to reach the **SIGIN** and **SINOUT** pads. On many boards they sit on a side header; otherwise solder thin wires to them. |
| Jumper wires | 9 of them. Keep SIGIN/SIGOUT short. |
| The card | Plus its sector keys (see [Keys](#keys)). |

Set the PN532's mode switches to **SPI**: `SET0 = L`, `SET1 = H`.

### Wiring

| PN532 pin | ESP32-S3 GPIO |
| --- | --- |
| SCK | 12 |
| MOSI | 11 |
| MISO | 13 |
| SS / NSS | 10 |
| RSTPDN | 7 |
| **SINOUT** (SIGOUT) | **4** |
| **SIGIN** | **5** |
| VCC | 3V3 |
| GND | GND |

To use other pins, change the SPI pins in `main/pn532.c` and the SIGIN/SIGOUT
pins in `main/main.c`. SIGIN and SIGOUT must be GPIO 0–31: the timing code reads
that GPIO register directly.

## Quick start

You need [ESP-IDF 5.5](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/get-started/).

```sh
git clone <this repo> && cd <repo folder>

# 1. Put your card's keys in a private file (git ignores it)
cp main/card_keys.example.h main/card_keys.h

# 2. Build and flash
idf.py set-target esp32s3
idf.py -p <PORT> flash monitor
```

Then:

1. **Hold the card on the PN532** while the board boots. You have 9 seconds, or
   2 minutes the first time, when nothing is saved yet. You should see
   `Card ...: 64/64 blocks read` and `Saved to flash: yes`.
2. **Take the card away.** The board prints `Emulating card ...`.
3. **Hold the PN532 to the reader.** Each login and read shows up in the log.

From then on the board boots straight into emulation using the saved copy.
Hold a different card at boot to replace it.

### Keys

The board can only read and emulate sectors whose keys it knows. Put them in
`main/card_keys.h`:

```c
static uint64_t sector_key(int sector) {
    return sector >= 11 ? 0x112233445566ull   // your card's key for sectors 11-15
                        : 0xFFFFFFFFFFFFull;  // factory default for the rest
}
```

The same key is used for Key A and Key B. If you don't know a key yet, let the
real reader try to log in to the emulated card and run the logged values
through mfkey32. Without `card_keys.h`, the build uses all-`FF` keys and prints
a warning.

## Status LEDs

The board has three LEDs on GPIO 40–42 (`main/led.c`). Remove the code if your
board has none.

| LED | Meaning |
| --- | --- |
| Orange at boot | Waiting for a card to read |
| Green at boot | Card read and saved: take it away |
| **White** | Emulating, no reader in range |
| **Green** while tapping | Reader frames are getting through |
| **Orange** while tapping | Field detected but only noise: move or turn the board |
| All on | Setup failed: check the serial log |

## When it doesn't work

| Symptom | Likely cause |
| --- | --- |
| `PN532 not found` | SPI wiring or the mode switches. If the log shows `Bad ACK: FF FF FF...`, MISO is loose. |
| `WARNING: SIGOUT ... does not follow` | The SINOUT wire is broken or on the wrong pin. |
| LED stays white at the reader | No signal reaches SIGOUT. Try another position (readers have sweet spots), and check SIGIN/SINOUT and power. |
| LED orange, never green | The field is too weak or noisy: get closer, or try the other side of the antenna. |
| `auth ... FAILED (unknown key)` | The reader uses a key you haven't set. The line contains its mfkey32 values. |

## How it works

| File | What it does |
| --- | --- |
| `main/emulator.c` | The heart: listens on SIGOUT, decodes frames, runs the card's state machine and sends the replies on time. |
| `main/mfc_tag.c` | The card side of MIFARE Classic security: login, encryption and encrypted parity bits. Includes a self-test against a simulated reader. |
| `main/miller.c` | Turns the reader's pause timings into bits (ISO 14443-A Miller code). |
| `main/crypto1.c` | The Crypto1 cipher, from Proxmark3's crapto1. |
| `main/pn532.c` | PN532 SPI driver: reads the card at boot and sets up the SIGIN/SIGOUT routing. |

Details for the curious:
- **Reply timing:** a card's reply must start 1236 or 1172 carrier cycles after
  the reader's last pause, depending on the reader's last bit. If the ESP32
  isn't ready by then, the reply moves to the next legal slot, 128 cycles
  later. Readers accept that.
- **Replies are built ahead of time:** each answer is prepared as a list of
  on/off states, one per 1/16 of a bit. Sending it is just a timed loop of GPIO
  writes.
- **Card polling has a limit:** at boot the PN532's card search stops after a
  few tries. With the default (search forever), a boot without a card leaves
  SIGOUT silent.

## Use it responsibly

Only emulate cards you own or are authorized to use.

## Credits and license

- [SecLabz/pn532-unleashed-lib](https://github.com/SecLabz/pn532-unleashed-lib):
  the SIGIN/SIGOUT technique and the PN532 register setup.
- [Proxmark3](https://github.com/RfidResearchGroup/proxmark3): Crypto1 (crapto1)
  and the tag-side conventions.

Licensed under **GPL-3.0**, as both of those are. See `LICENSE`.
