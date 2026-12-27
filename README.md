# ESP32 Composite Test Generator

Turn a cheap ESP32 board into a **composite video test generator**. It makes a color PAL, SECAM
or NTSC signal on a single pin, with no extra parts. Plug it into the yellow video input of a TV
and you can:

- show 21 built-in test patterns, with no computer needed
- send images, videos, your camera or your **computer screen** to the TV, over USB or WiFi
- control everything from a web page, from the command line or with one button on the board

There is also a small black-and-white pattern generator for the **Arduino Nano**.

![The control page](docs/screenshot.png)

> **Status:** works on a real ESP32. An oscilloscope with a video decoder shows its PAL and NTSC
> output in color, including live screen capture over USB. A real TV, SECAM on real hardware,
> streaming over WiFi and the Nano hardware have **not been tested yet**. See
> [What has been tested](#what-has-been-tested).

## Gallery

These photos show the real output of the ESP32, decoded by a TV decoder running on a Hantek DSO2D15
oscilloscope.

| | |
|---|---|
| ![NTSC-J test card on the oscilloscope](gallery/scope-ntsc-test-card.jpg) | ![A video in PAL-M on the oscilloscope](gallery/scope-pal-m-video.jpg) |
| The built-in test card in NTSC-J | A browser tab playing a video, sent live in PAL-M with progressive scan |
| ![A captured browser window in PAL on the oscilloscope](gallery/scope-pal-screen-capture.jpg) | ![The ESP32 connected to a laptop and an oscilloscope probe](gallery/esp32-setup.jpg) |
| A captured browser window in PAL | The whole setup: a USB cable to the laptop and one probe on the ESP32 |

The "fields/s" number on the oscilloscope is how fast the oscilloscope redraws its screen, not the
frame rate of the ESP32. The videos on screen belong to their owners.

## Contents

- [Gallery](#gallery)
- [Which board?](#which-board)
- [Quick start (ESP32)](#quick-start-esp32)
- [Send pictures from your computer](#send-pictures-from-your-computer)
- [Use it over WiFi or from a phone](#use-it-over-wifi-or-from-a-phone)
- [Command line](#command-line)
- [Which TV standard should I pick?](#which-tv-standard-should-i-pick)
- [What the test patterns are for](#what-the-test-patterns-are-for)
- [All commands](#all-commands)
- [Arduino Nano version](#arduino-nano-version)
- [Troubleshooting](#troubleshooting)
- [How it works](#how-it-works)
- [Project files](#project-files)
- [What has been tested](#what-has-been-tested)
- [Reference projects and sources](#reference-projects-and-sources)
- [License](#license)

## Which board?

Use the ESP32 if you can. The Nano is only a simple backup.

| | ESP32 | Arduino Nano |
|---|---|---|
| Color | yes | no, 4 shades of gray |
| Standards | PAL, SECAM, NTSC-M, NTSC-J, PAL-M, PAL-N, PAL-60 | 625 lines / 50 Hz and 525 lines / 60 Hz |
| Picture size | 304×288 (PAL, SECAM), 368×240 (NTSC) | 256 pixels per line |
| Shows | 21 patterns, images, video, camera, screen | 11 patterns |
| Extra parts | none | 3 resistors |

**The ESP32 must be the classic type**: ESP32-WROOM-32 (also 32D and 32E) or WROVER. The ESP32-S3
and C3 have no built-in analog output, and the one in the S2 works differently, so this firmware
does not run on them.

## Quick start (ESP32)

### 1. Connect the TV

You need an RCA cable and two wires.

| ESP32 pin | RCA plug |
|---|---|
| **GPIO25** (may be labeled `D25` or `IO25`) | center pin |
| **GND** | outer ring |

Use a video **input** of the TV. It is usually yellow and marked `AV IN` or `VIDEO IN`.

### 2. Install the firmware

Install [PlatformIO](https://docs.platformio.org/en/latest/core/installation/index.html), plug the
board into USB, then run:

```sh
git clone https://github.com/smhgzll/esp32-composite-test-generator.git
cd esp32-composite-test-generator/esp32
pio run -t upload
```

The first build downloads the compiler, so it takes a while. If the upload does not start, hold the
**BOOT** button on the board until it does.

**Without building:** download `esp32-composite-test-generator.bin` from the
[latest release](https://github.com/smhgzll/esp32-composite-test-generator/releases/latest) and write it
to address `0x0`:

```sh
pip install esptool
python3 -m esptool --chip esp32 write_flash 0x0 esp32-composite-test-generator.bin
```

You can also do this in Chrome or Edge with [esptool-js](https://espressif.github.io/esptool-js/). This
method resets the saved settings. To send pictures from a computer you still need the project files:
use `git clone` as above, or download the source code from the release page.

### 3. Look at the TV

Switch the TV to that input. The board starts with a PAL test card. The **BOOT** button works
without a computer:

- **short press:** next test pattern
- **long press** (about one second): next TV standard

Once it is set up, the board can run from any USB charger.

## Send pictures from your computer

You need Python 3 and two packages:

```sh
pip install pyserial pillow
```

Plug the board in and start the control page from the main folder of the project (one level above `esp32`):

```sh
python3 pc/cvbs.py serve --open
```

Your browser opens <http://localhost:8000>. This small program is the "bridge": it passes everything
from the page to the board. Keep it running while you use the page.

| On the page | What it does |
|---|---|
| **Capture screen** | Sends your screen, one window or one browser tab. The browser asks which one. |
| **Open image or video** | Sends a file. You can also drop a file on the page, or paste an image with Ctrl+V. |
| **Camera** | Sends your webcam. |
| **Test patterns** | Shows a pattern made by the ESP32. This stops any capture. |
| **TV standard** | PAL, SECAM, NTSC and so on. |
| **Interlaced / Progressive** | Normal TV scanning, or the simpler kind used by old game consoles. |
| **Color** | Turns color off, to test a TV in black and white. |
| **Output level** | Makes the signal stronger or weaker. |
| **Save as start-up settings** | The board remembers the standard, pattern, scan, color and level. |
| **Scaling** | *Fit* shows the whole picture, *Fill* fills the screen and cuts the edges, *Stretch* ignores the shape. |
| **TV shape** | 4:3 or 16:9. |
| **Border** | Shrinks the picture for TVs that cut off the edges. |
| **Target fps / Best quality** | Upper limits. If the link is too slow, quality drops by itself. |

The preview shows the picture you are sending or the pattern that is running. It is a drawing of
what the TV should show, not a picture coming back from the TV.

**What to expect:** composite video is low resolution, so small desktop text will not be readable. A
single window or a full-screen video looks better than a whole desktop. USB carries about 15 frames
per second at normal quality and about 4 at the best quality.

## Use it over WiFi or from a phone

1. Connect to the WiFi network **`ESP32-CVBS`**. The password is **`cvbs1234`**.
2. Open <http://192.168.4.1>.

The same control page opens. Images, videos and patterns work there. **Screen capture and the camera
do not**, because browsers only allow those on secure pages. To capture your screen over WiFi, run the
bridge on a computer that is on the same network as the board:

```sh
python3 pc/cvbs.py --host 192.168.4.1 serve --open
```

**Join your home WiFi:** enter the network name and password at the bottom of the page. The board
restarts and is then found at <http://cvbs.local>. If it cannot find that network, it goes back to its
own `ESP32-CVBS` network after 20 seconds.

**Security:** anyone on the same network can control the board, and everyone can read the default
password here. To change it, edit `AP_PASS` in [esp32/src/net.cpp](esp32/src/net.cpp) (at least 8
characters) and upload again. Your home WiFi password is stored on the board without encryption.

## Command line

```sh
python3 pc/cvbs.py image photo.jpg --fit crop     # show an image
python3 pc/cvbs.py video movie.mp4 --loop         # play a video (needs ffmpeg)
python3 pc/cvbs.py cmd std secam                  # change the standard
python3 pc/cvbs.py cmd pattern bars               # show a pattern
python3 pc/cvbs.py cmd info                       # show the status
```

- The USB port is found automatically. To choose one, add `--port /dev/ttyUSB0` or `--port COM5`
  before the command.
- For WiFi, add `--host 192.168.4.1` before the command.
- Only one program can use the USB port. Stop `serve` before you run another command over USB.

You can also use `curl` over WiFi:

```sh
curl http://192.168.4.1/info
curl -d "pattern multiburst" http://192.168.4.1/cmd
curl --data-binary @small.jpg http://192.168.4.1/frame
```

With `curl`, the ESP32 shows the JPEG exactly as it is: centered, not scaled. The file must be a
normal (not progressive) JPEG and no larger than the `maxjpeg` value in `info`. The other tools
prepare the image for you.

## Which TV standard should I pick?

If you do not know, start with the one used in your country. If the picture is steady but has no color,
try another one.

| Standard | Lines / fields | Where it was used |
|---|---|---|
| `pal` | 625 / 50 Hz | most of Europe, Turkey, Australia, much of Asia and Africa |
| `secam` | 625 / 50 Hz | France, Russia, Eastern Europe, parts of Africa |
| `ntsc` | 525 / 60 Hz | USA, Canada, Mexico, South Korea, Taiwan |
| `ntscj` | 525 / 60 Hz | Japan (black level is slightly different) |
| `palm` | 525 / 60 Hz | Brazil |
| `paln` | 625 / 50 Hz | Argentina, Paraguay, Uruguay |
| `pal60` | 525 / 60 Hz | not a broadcast standard; 60 Hz video on PAL TVs |

Many newer TVs do not decode SECAM. They show it in black and white.

## What the test patterns are for

| Pattern | Name | Use it to check |
|---|---|---|
| Color bars 75% / 100% | `bars` `bars100` | color, tint and saturation |
| SMPTE bars | `smpte` | color, and black level with the small dark bars at the bottom |
| Bars over red | `barsred` | noise and dirt in strong red |
| Test card | `card` | everything at a glance: shape, color, grays, sharpness |
| Gray ramp / Gray steps | `ramp` `steps` | brightness and contrast; the grays should have no color |
| Grid | `grid` | straight lines, picture size and edges |
| Checkerboard | `checker` | contrast and shape |
| Multiburst | `multiburst` | sharpness: groups of finer and finer lines |
| Frequency sweep | `sweep` | sharpness as one smooth sweep, up to 6 MHz |
| 2T pulse and bar | `pulsebar` | ghosts and smearing after sharp edges |
| White window | `window` | whether the picture changes size when it gets bright |
| Interlace flicker | `interlace` | interlacing: it should flicker strongly |
| Motion | `motion` | smooth movement |
| Plain colors | `white` `gray` `black` `red` `green` `blue` | color purity and stains |

Any other plain color works too. Write it as a hex value, for example `pattern FF8000`.

Rainbow colors in the fine lines of Multiburst and the sweep are normal: a TV can mistake fine detail
for color.

## All commands

Send them with `cvbs.py cmd ...`, with `curl`, or type them in a serial terminal at 921600 baud.

| Command | Meaning |
|---|---|
| `std pal` | set the standard: `pal secam ntsc ntscj palm paln pal60` |
| `pattern bars` | show a pattern or a hex color |
| `list` | list all standards and patterns |
| `scan i` / `scan p` | interlaced / progressive |
| `color on` / `color off` | color on or off |
| `gain 100` | output level in percent, 30 to 260 |
| `save` | start with the current settings from now on |
| `wifi "name" "password"` | join a WiFi network and restart |
| `wifi off` | go back to the board's own network and restart |
| `info` | show the status |
| `bench` | measure how long the board needs for each line |
| `baud 2000000` | change the USB speed; goes back to 921600 if nothing arrives within 5 seconds |
| `reboot` | restart |

If you want to write your own program for the board, the full protocol is described at the top of
[esp32/src/app.h](esp32/src/app.h).

## Arduino Nano version

Three resistors build a simple 4-level output. The two buttons are optional.

```text
D10 --[ 1 kΩ   ]--+
D9  --[ 680 Ω  ]--+-- RCA center pin
D8  --[ 1.2 kΩ ]--+
GND ----------------- RCA outer ring

D2 -- button -- GND   next pattern
D3 -- button -- GND   switch between 625 and 525 lines
```

```sh
cd nano
pio run -t upload
```

If the upload fails with `not in sync`, your board has the older bootloader. Use
`pio run -e nano_old -t upload` instead.

Without building: download `nano-composite-test-generator.hex` from the
[latest release](https://github.com/smhgzll/esp32-composite-test-generator/releases/latest) and use
`avrdude`, with your own port (and `-b 57600` for the older bootloader):

```sh
avrdude -c arduino -p m328p -b 115200 -P /dev/ttyUSB0 -D -U flash:w:nano-composite-test-generator.hex:i
```

You can also control it from a serial terminal at 115200 baud:

| Key | Meaning |
|---|---|
| `p` | 625 lines / 50 Hz, for PAL and SECAM TVs |
| `n` | 525 lines / 60 Hz, for NTSC TVs |
| space | next pattern |
| `a` to `k` | pick a pattern: gray steps, grid, checkerboard, line groups, white window, interlace flicker, white, light gray, dark gray, black, moving bar |

The Nano remembers the last pattern and standard.

## Troubleshooting

| Problem | What to try |
|---|---|
| **No picture** | Check that GPIO25 goes to the center pin and GND to the ring. Use a video input and select it on the TV. Try `std pal` and `std ntsc`. |
| **Picture, but no color** | The TV may not support that standard. Try PAL first, then NTSC. Check that color is on. |
| **Too dark or too bright** | Change the output level. The 75 Ω input of a TV can pull the signal down, so raise the level if the picture is dark. Some capture devices have no 75 Ω load; if the picture is too bright there, lower the level or put a 75 Ω resistor between the center pin and the ring. |
| **Picture rolls or shakes** | Try `scan p`, then `scan i`. Run `cmd info`: if `late` keeps growing, the board cannot keep up. |
| **Edges are cut off** | Normal on tube TVs. Set the border to 5%. |
| **"Capture is blocked at this address"** | Open the page at <http://localhost:8000> through `cvbs.py serve`, not at the board's own address. |
| **The page stopped after unplugging the board** | Plug it back in, stop the bridge with Ctrl+C and start it again. |
| **No USB port, or "permission denied"** | Use a USB cable that carries data. On Windows you may need the CP210x or CH340 driver. On most Linux systems, run `sudo usermod -aG dialout $USER`, then log out and in. |
| **Port is busy** | Another program is using it. Close the serial monitor or the running bridge. |
| **Slow over USB** | Lower "Best quality", or try WiFi. Boards with a CH340 or CP2102N USB chip may manage `--baud 2000000`. The plain CP2102 cannot. |

## How it works

1. **A picture comes in.** It is either a pattern drawn by the board, or a JPEG sent over USB or WiFi.
2. **It is stored once.** One processor core unpacks the JPEG straight into the picture memory. It
   writes just behind the line that is being sent, so the picture does not tear.
3. **It becomes a TV signal.** The other core calculates each line just before it is needed: the sync
   pulse, the brightness and the color wave. PAL needs 15,625 lines every second, and this takes about
   60% of that core.
4. **It leaves on GPIO25.** The hardware sends about 17.7 million values per second (in PAL) to the
   ESP32's built-in analog output. A low level tells the TV where a line starts, and higher levels mean
   brighter picture.

The details, for those who want them:

- I2S and DMA feed the 8-bit DAC, clocked by the audio PLL. For PAL and NTSC the clock is exactly 4
  times the color subcarrier. For SECAM it is 1136 samples per line.
- SECAM color is real FM, with pre-emphasis and the bell filter, calculated live.
- The picture memory is YCbCr and takes 110 KB.

## Project files

| Path | Contents |
|---|---|
| [esp32/](esp32/) | ESP32 firmware |
| [esp32/src/cvbs_core.cpp](esp32/src/cvbs_core.cpp) | creates the TV signal, line by line |
| [esp32/src/video_hw.cpp](esp32/src/video_hw.cpp) | sets up the analog output and its clock |
| [esp32/src/patterns.cpp](esp32/src/patterns.cpp) | draws the test patterns |
| [nano/](nano/) | Arduino Nano firmware |
| [web/index.html](web/index.html) | the control page; it is also built into the ESP32 firmware |
| [pc/cvbs.py](pc/cvbs.py) | bridge and command-line tool |
| [sim/](sim/) | tests that run on a PC |
| [gallery/](gallery/) | photos of the real output |

After you change the control page, upload the firmware again to update the copy inside the board.

## What has been tested

**On a PC.** The tests run the real signal code and decode the result with a separate "software TV"
([sim/tv.py](sim/tv.py)) that was written from the TV standards, not from the firmware. They compare
timing, levels, colors and pictures. 93 of 93 checks pass, including 22 for the Nano. To run them:

```sh
pip install numpy scipy pillow pyserial
python3 sim/test.py
```

You also need `g++` and Node.js. `clang++` is optional and adds memory checks. The Nano checks are
skipped unless you compile [sim/nano_sim.c](sim/nano_sim.c) with
[simavr](https://github.com/buserror/simavr) and put its path in `NANO_SIM`.
[sim/qemu.sh](sim/qemu.sh) starts the real ESP32 firmware in an emulator.

**On a real board** (ESP32-D0WD-V3, CP2102 USB chip, December 2026):

- PAL, SECAM and NTSC run without late lines while pictures are streaming.
- Images, video and browser screen capture work over USB.
- Saved settings survive a restart.
- With WiFi on and nobody connected, 22 KB of memory stays free.

**With an oscilloscope** (Hantek DSO2D15 with a TV decoder, probe on GPIO25), as seen in the [gallery](#gallery):

| | Lines | Fields per second | Line rate | Sync level |
|---|---|---|---|---|
| PAL | 625 interlaced | 50.00 Hz | 15.63 kHz | 0.28 V |
| NTSC-J | 525 interlaced | 59.94 Hz | 15.73 kHz | 0.27 V |
| PAL-M, progressive | 262 | 60.06 Hz | 15.73 kHz | 0.18 V with the output level at 70% |

The timing matches the standards. The firmware aims for a sync level of 0.30 V in PAL and 0.29 V in
NTSC and PAL-M when the output level is 100%.

**Processor time:**

| CPU cycles per line | PAL | SECAM | NTSC |
|---|---|---|---|
| Average | 9,244 | 9,617 | 9,720 |
| Worst case | 11,643 | 12,572 | 12,451 |
| Available | 15,359 | 15,359 | 15,253 |

**Known limits:** `save` delays 10 to 15 lines (less than 1 ms), which may show as a short flicker.
Changing the standard several times while streaming can drop a few frames.

**Not tested yet:** a real TV and the signal level with its 75 Ω load, the SECAM picture from a real
board, streaming over WiFi, the "Connect by USB" button (it talks to the board from the browser,
without the bridge), and the Nano hardware.

## Reference projects and sources

**Used in this project**

- [ESP_8_BIT](https://github.com/rossumur/esp_8_bit) by Peter Barrett. The steps that start the I2S,
  audio PLL and DAC hardware follow this project. Its license notice is kept in
  [esp32/src/video_hw.cpp](esp32/src/video_hw.cpp).

**Looked at during research; none of their code is used here**

- [ESP_8_BIT_composite](https://github.com/Roger-random/ESP_8_BIT_composite) by Roger Cheng (MIT):
  ESP_8_BIT's color video as an Arduino library
- [ESP32CompositeColorVideo](https://github.com/marciot/ESP32CompositeColorVideo) by marciot: color
  added to bitluni's [ESP32CompositeVideo](https://github.com/bitluni/ESP32CompositeVideo)
- [esp32_composite_video_lib](https://github.com/aquaticus/esp32_composite_video_lib) by aquaticus
  (GPL-3.0): PAL, SECAM and NTSC timing in black and white
- [ESP32_8BIT_CVBS](https://github.com/riraosan/ESP32_8BIT_CVBS) by riraosan (MIT): composite video
  with the LovyanGFX graphics library
- [FabGL](https://github.com/fdivitto/FabGL) by Fabrizio Di Vittorio (GPL-3.0 or commercial): graphics
  library with VGA and composite output

**Technical sources for SECAM**

- [US patent 4145711](https://patents.google.com/patent/US4145711A/en), "SECAM modulator"
- [Philips TDA8505](https://manualmachine.com/philips/tda8505/5139725-datasheets) SECAM encoder datasheet

**Tools:** [PlatformIO](https://platformio.org),
[Arduino core for the ESP32](https://github.com/espressif/arduino-esp32),
[simavr](https://github.com/buserror/simavr), [Espressif QEMU](https://github.com/espressif/qemu)

## License

This project is released under the [MIT License](LICENSE). You may use, change, share and sell it, as
long as you keep the copyright and license text.

The part of [esp32/src/video_hw.cpp](esp32/src/video_hw.cpp) that follows ESP_8_BIT is covered by the
notice at the top of that file, which also has to stay.

A compiled ESP32 firmware also contains the Arduino core (LGPL-2.1) and
[ESP-IDF](https://github.com/espressif/esp-idf) (Apache-2.0). Keep their licenses in mind if you share
the compiled file instead of the source code.
