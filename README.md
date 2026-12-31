<p align="center"><img src="docs/images/banner.png" alt="AURORA, a pocket Bluetooth music player built on the ESP32"></p>

<p align="center">
  <img alt="ESP32" src="https://img.shields.io/badge/ESP32-classic-d62f6c">
  <img alt="Arduino core 3.3.12" src="https://img.shields.io/badge/Arduino%20core-3.3.12-246ed6">
  <img alt="Bluetooth A2DP" src="https://img.shields.io/badge/Bluetooth-A2DP-7c4de0">
  <img alt="Status: in development" src="https://img.shields.io/badge/status-in%20development-ba620c">
  <img alt="License GPL-3.0" src="https://img.shields.io/badge/license-GPL--3.0-444">
</p>

<p align="center">
  <a href="#screens">Screens</a> ·
  <a href="#parts">Parts</a> ·
  <a href="#wiring">Wiring</a> ·
  <a href="#install">Install</a> ·
  <a href="#sd-card">SD card</a> ·
  <a href="#controls">Controls</a> ·
  <a href="#troubleshooting">Troubleshooting</a>
</p>

AURORA is a small handheld music player. It reads MP3 files from an SD card, sends the sound to Bluetooth headphones or a speaker, and shows covers, lyrics and live visuals on a 1.8" colour screen.

> **Status:** the firmware runs on a hand-wired prototype. The case and battery are not finished yet.

## Features

- **Bluetooth audio** that remembers up to 4 devices and reconnects by itself
- **Synced lyrics** that slide down over the song
- **7 now-playing visuals** that move with the music
- **11 equalizer presets**, shuffle, repeat and liked songs
- **Album covers** from a JPG file or from inside the MP3
- **Resume** from where you paused
- **6 colours in dark and light mode**, 6 names, 3 intros and 4 screen transitions
- **Clear SD card messages** that say what is wrong

## Screens

<sub>Captured from the real firmware running in a screen simulator, with demo songs.</sub>

### Now-playing visuals

<table>
<tr>
<td align="center"><img src="docs/images/visual-cover.gif" width="200" alt="Cover"><br><b>Cover</b><br><sub>Album art and spectrum</sub></td>
<td align="center"><img src="docs/images/visual-bars.gif" width="200" alt="Bars"><br><b>Bars</b><br><sub>Spectrum with peaks</sub></td>
<td align="center"><img src="docs/images/visual-mirror.gif" width="200" alt="Mirror"><br><b>Mirror</b><br><sub>Bass in the middle</sub></td>
<td align="center"><img src="docs/images/visual-scope.gif" width="200" alt="Scope"><br><b>Scope</b><br><sub>Live waveform</sub></td>
</tr>
<tr>
<td align="center"><img src="docs/images/visual-vinyl.gif" width="200" alt="Vinyl"><br><b>Vinyl</b><br><sub>Label pulses with the bass</sub></td>
<td align="center"><img src="docs/images/visual-stars.gif" width="200" alt="Stars"><br><b>Stars</b><br><sub>Faster on the beat</sub></td>
<td align="center"><img src="docs/images/visual-ripple.gif" width="200" alt="Ripple"><br><b>Ripple</b><br><sub>A ring for every beat</sub></td>
</tr>
</table>

### Lyrics, library and settings

<table>
<tr>
<td align="center"><img src="docs/images/lyrics.gif" width="200" alt="Lyrics"><br><b>Lyrics</b><br><sub>Hold DOWN to open</sub></td>
<td align="center"><img src="docs/images/library.gif" width="200" alt="Library"><br><b>Library</b><br><sub>Pick, like and play</sub></td>
<td align="center"><img src="docs/images/menu.gif" width="200" alt="Customization"><br><b>Customization</b><br><sub>Change the look live</sub></td>
<td align="center"><img src="docs/images/pairing.gif" width="200" alt="Bluetooth"><br><b>Bluetooth</b><br><sub>Find and pair a device</sub></td>
</tr>
</table>

### Startup and sleep

<table>
<tr>
<td align="center"><img src="docs/images/intro-rings.gif" width="200" alt="Rings intro"><br><b>Rings intro</b></td>
<td align="center"><img src="docs/images/intro-bars.gif" width="200" alt="Bars intro"><br><b>Bars intro</b></td>
<td align="center"><img src="docs/images/intro-wave.gif" width="200" alt="Wave intro"><br><b>Wave intro</b></td>
<td align="center"><img src="docs/images/sleep.gif" width="200" alt="Sleep"><br><b>Sleep</b><br><sub>Hold SET</sub></td>
</tr>
</table>

### Screen transitions

<sub>Shown about 6 times slower than on the player.</sub>

<table>
<tr>
<td align="center"><img src="docs/images/wipe-curtain.gif" width="200" alt="Curtain"><br><b>Curtain</b></td>
<td align="center"><img src="docs/images/wipe-blinds.gif" width="200" alt="Blinds"><br><b>Blinds</b></td>
<td align="center"><img src="docs/images/wipe-box.gif" width="200" alt="Box"><br><b>Box</b></td>
<td align="center"><img src="docs/images/wipe-drop.gif" width="200" alt="Drop"><br><b>Drop</b></td>
</tr>
</table>

### Themes

![Six colour themes in dark and light mode](docs/images/themes.png)

### Menus

![Main menu, Customization, Library, Liked songs, Bluetooth and Volume](docs/images/screens.png)

### SD card messages

<p align="center"><img src="docs/images/sd-messages.png" width="720" alt="Card ready, no card, wrong format and no MP3 files"></p>

## Parts

| Part | Quantity | Notes |
|---|:---:|---|
| ESP32 development board, USB-C | 1 | Must be the **classic ESP32** (WROOM-32 type). The C3, S3 and C6 have no Bluetooth audio |
| 1.8" TFT screen, ST7735 | 1 | 128 × 160, red board with 8 pins |
| SD card module, SPI | 1 | A separate module. The slot on the back of the screen is not used |
| microSD or SD card | 1 | Formatted as **FAT32** |
| 5-way key module | 1 | Joystick with SET and RST buttons, 8 pins: COM, UP, DWN, LFT, RHT, MID, SET, RST |
| 10 kΩ resistor | 4 | Pull-ups for LFT, RHT, MID and SET |
| Capacitor, 10–100 µF | 1 | Recommended, across VCC and GND at the SD module |
| Perfboard, pin headers and wire | 1 set | |
| USB-C cable | 1 | Power and programming |
| Bluetooth headphones or speaker | 1 | |

**Planned battery supply:** 3.7 V LiPo battery, TP4056 charger board with protection, on/off switch and MT3608 boost converter set to 5 V.

## Wiring

![Wiring of the screen, SD card module and keys](docs/images/wiring.png)

### Power

| Part | VCC | GND |
|---|---|---|
| ESP32 | USB-C, or 5 V on the **5V / VIN** pin | **GND** |
| TFT screen | **3V3** (VCC and LED) | **GND** |
| SD module **with** a voltage regulator chip | **5V / VIN** | **GND** |
| SD module **without** a regulator | **3V3** only | **GND** |
| Key module | None | **COM** to GND |

> **All GND pins must be connected together.** Never put 5 V on the 3V3 pin or on a GPIO pin.

### Signals

| TFT screen | ESP32 | | SD module | ESP32 | | Key module | ESP32 |
|---|---|---|---|---|---|---|---|
| SCK | GPIO 18 | | SCK | GPIO 14 | | UP | GPIO 32 |
| SDA | GPIO 23 | | MOSI | GPIO 13 | | DWN | GPIO 33 |
| A0 / DC | GPIO 21 | | MISO | GPIO 27 | | LFT | GPIO 34 + 10 kΩ to 3V3 |
| RESET | GPIO 17 | | CS | GPIO 16 | | RHT | GPIO 35 + 10 kΩ to 3V3 |
| CS | GPIO 5 | | | | | MID | GPIO 36 + 10 kΩ to 3V3 |
| | | | | | | SET | GPIO 39 + 10 kΩ to 3V3 |
| | | | | | | RST | GPIO 22 |

GPIO 34, 35, 36 and 39 have no pull-up inside the ESP32, so the four resistors are required. GPIO 19 is reserved by the screen driver: leave it unconnected.

## Install

1. Install the **esp32** boards package (3.3.12) in the Arduino IDE.
2. Install these libraries:

   | Library | Version |
   |---|---|
   | [ESP32-A2DP](https://github.com/pschatzmann/ESP32-A2DP) | 1.8.12 |
   | [ESP8266Audio](https://github.com/earlephilhower/ESP8266Audio) | 2.4.3 |
   | [TFT_eSPI](https://github.com/Bodmer/TFT_eSPI) | 2.5.43 |
   | [TJpg_Decoder](https://github.com/Bodmer/TJpg_Decoder) | 1.1.0 |

3. Copy [`docs/User_Setup.h`](docs/User_Setup.h) over the file of the same name in the TFT_eSPI library folder. Keep a backup of the old one.
4. Open `aurora/aurora.ino` and choose:
   - **Board:** ESP32 Dev Module
   - **Partition Scheme:** Huge APP (3MB No OTA/1MB SPIFFS)
5. Upload. If it stops at "Connecting...", hold the BOOT button.

## SD card

Put songs in the main folder or in `/music`. The player lists up to 40 songs.

```
/music
├── Song Title - Artist.mp3
├── Song Title - Artist.lrc    lyrics (optional)
├── Song Title - Artist.jpg    cover for this song (optional)
└── cover.jpg                  cover for the whole folder (optional)
```

The screen font shows English letters only. Accented letters are simplified, and other scripts cannot be shown.

## Controls

| Key | While a song is showing |
|---|---|
| UP / DOWN | Volume |
| Hold DOWN / hold UP | Open / close lyrics |
| LEFT / RIGHT | Previous / next song |
| MID | Play or pause |
| RST | Like the song |
| SET | Menu |
| Hold SET | Sleep. Press SET to wake |

To pair headphones, open **Menu → Bluetooth → Add Device**. Looks and lyric timing are under **Menu → Customization**.

## Troubleshooting

| Problem | Try this |
|---|---|
| `esp_gap_bt_api.h: No such file` | Choose ESP32 Dev Module, not a C3, S3 or C6 board |
| "Not FAT32" | Format the card as FAT32. Cards of 64 GB and more usually come as exFAT |
| "SD start error" or "SD read error" | Check the module's supply voltage and wires |
| Lyrics too early or too late | Change Lyric lag in Customization |
| Sound breaks | Open the Serial Monitor at 115200 baud and look at the `[AUDIO]` lines |

## Credits

Built with [ESP32-A2DP](https://github.com/pschatzmann/ESP32-A2DP), [ESP8266Audio](https://github.com/earlephilhower/ESP8266Audio), [TFT_eSPI](https://github.com/Bodmer/TFT_eSPI) and [TJpg_Decoder](https://github.com/Bodmer/TJpg_Decoder).

## License

[GPL-3.0](LICENSE). ESP8266Audio uses the same license.
