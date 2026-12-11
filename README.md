# Ideaspark: a print status screen for the Snapmaker U1

A small desk screen that shows what your Snapmaker U1 is doing: heating, leveling, printing, done, or in trouble. An animated face shows the state at a glance, and there are live numbers beside it.

It runs on a roughly $15 ideaspark ESP32 board with a built-in 2.8" touch screen, connects to the U1 over your home Wi-Fi, and needs no changes to the printer.

![Screens](docs/screens.png)

## What it shows

| Screen | Stripe | When |
|---|---|---|
| **Ready** | Green | Printer is idle |
| **Heating** | Amber | Print started, nozzle or bed still coming up to temperature (current / target shown) |
| **Getting ready** | Amber | Up to temperature, leveling and calibrating before layer 1 |
| **Printing** | Amber | Percent done, time left, layer (current / total), progress bar |
| **Done!** | Green | Print finished, with total print time |
| **Error / Paused** | Red | The printer's own message is shown |
| **Stopped** | Red | A print never finished, for example because the screen was unplugged when it ended. Tap the screen to clear it |
| **No signal** | Grey | Printer unreachable for 3 minutes. The bottom line shows the printer address, Wi-Fi status, error code and signal strength |

The bottom line always shows nozzle temperature, bed temperature and the active toolhead (T1 to T4). The file name being printed appears at the top right. It checks the printer every 3 seconds.

## What you need

- **ideaspark ESP32 2.8" touch display board** (ST7789 320 × 240, XPT2046 touch, 16 MB flash). Amazon ASIN **B0HGDY6QWC**, about $15.
- A USB-C data cable (not a charge-only cable) and a 5 V USB power supply.
- A **right-angle (90°) USB-C adapter** if the screen stands on a desk or shelf. The USB port is on the bottom of the board, so a straight plug pushes against the desk. The adapter lets the cable turn sideways and run flat behind the case. Not needed if the cable can hang straight down over a table edge.
- A Snapmaker U1 on the same home network.
- Optional: the printed case (see [Printed case](#printed-case)).

## Printed case

The case is in the [`case`](case) folder: **`Ideaspark Screen Case v4.3mf`**. It opens in Snapmaker Orca, OrcaSlicer, Bambu Studio and PrusaSlicer, and has four parts:

- **Frame** and **Back Cover**: the board is held between them, with no screws.
- **Foot 1** and **Foot 2**: glue these onto the back. They stand the screen up, tilted back 5°.

Two clips across the top hold a 5 mm stylus. Holes in the side let you press the board's reset and **BOOT** buttons with the stylus tip. The original was printed in matte black.

## 1. Find your printer's IP address

On the U1's touchscreen, go to **Settings > Wi-Fi** and write down the IP address, for example `192.168.1.50`.

**Tip:** in your router's settings, give the U1 a fixed (reserved) IP address. Otherwise the address can change after a router restart, and the screen will show **No signal** until you enter the new one.

## 2. Install the firmware

### Option A: from your web browser (easiest)

You need Chrome or Edge on a computer. Safari and Firefox can't talk to USB serial devices.

1. Download **`ideaspark-u1-status-full.bin`** from the [Releases](../../releases) page.
2. Plug the board into your computer with the USB-C cable.
3. Open **https://espressif.github.io/esptool-js/**.
4. Leave the baud rate at 921600 and click **Connect**. Pick the port that appears, usually named *USB Serial* or *CH340*.
5. Set **Flash Address** to `0x0` and choose the `ideaspark-u1-status-full.bin` file.
6. Click **Program** and wait for it to finish, about a minute.
7. Unplug the board and plug it back in.

If no port shows up, install the CH340 USB driver for your computer and try again. If **Connect** fails, hold the board's **BOOT** button while clicking Connect.

### Option B: build it yourself with PlatformIO

1. Install [VS Code](https://code.visualstudio.com/) and the **PlatformIO IDE** extension.
2. Clone or download this repository and open the folder in VS Code.
3. Plug in the board and click **PlatformIO: Upload** (the → arrow in the bottom bar).

PlatformIO downloads the libraries listed in `platformio.ini` by itself.

## 3. First-time setup

The first time it starts, the screen shows **Setup** and makes its own Wi-Fi network.

1. On your phone, join the Wi-Fi network **Printer-Screen**.
2. A setup page should open by itself. If it doesn't, open **http://192.168.4.1** in the phone's browser.
3. Tap **Configure WiFi**, pick your home Wi-Fi network and enter its password.
4. In **Printer IP address**, enter the U1's address from step 1.
5. *Optional:* set an **Update page password** to turn on updates over Wi-Fi (see below). Leave it blank to keep them off.
6. Tap **Save**.

The screen joins your Wi-Fi, shows **Connecting to printer...**, then **Ready** a few seconds later.

**Note:** the ESP32 only works with **2.4 GHz** Wi-Fi. If your router combines 2.4 and 5 GHz under one name, that's usually fine.

## Controls

| Do this | What happens |
|---|---|
| Tap the screen | Clears a **Stopped** warning |
| Hold the screen for 10 seconds | Erases the Wi-Fi, printer and update password settings and opens the setup page again |
| Hold **BOOT** for 6 seconds | Same as above |
| Hold **BOOT** while plugging in | Opens the setup page without erasing anything |

## Status page and updates over Wi-Fi

When the screen is on your network, open **http://ideaspark.local** (or the screen's IP address) in a browser to see its version, current state and Wi-Fi signal.

If you set an update page password during setup, the page asks you to sign in first (user name `admin` and your update password), and you can install new versions from it:

1. Download **`ideaspark-u1-status-ota.bin`** from [Releases](../../releases).
2. Open http://ideaspark.local and sign in.
3. Choose the file and click **Update**.

The screen restarts by itself when the update is done. Updating by USB (step 2) always works too.

## Troubleshooting

**No signal.** Check that the printer is on and that its IP address hasn't changed. The number after `#` on the bottom line tells you what went wrong:

| Code | Meaning |
|---|---|
| `-100` | The screen isn't connected to Wi-Fi |
| `-101` | Bad printer address. Redo setup |
| `-102` | The printer answered with something unexpected |
| `-1` | Connection refused. Wrong address, or the printer is off |
| `-11` | The printer took too long to answer |
| `404`, `500`... | The printer's web service answered with an error |

The screen reads the printer through Moonraker on port **7125**. To check that your U1 answers, open `http://<printer-ip>:7125/printer/info` in a browser on the same network. You should see a page of text that starts with `{"result"`.

**Blank or frozen screen.** The screen re-sends its wake-up settings every 20 seconds and redraws everything every 2 minutes, so it usually recovers by itself. If the board crashes, it restarts and shows **Crash**, **Froze** or **Power dip** along with the last step it was on. Take a photo of that screen if you report a problem.

**It keeps restarting while the printer is off.** If the printer is unreachable, the screen restarts itself after 5 minutes, then every 15 minutes. That's normal, and it stops once the printer is back.

## Custom faces

The faces are animated GIFs, 160 × 160 pixels, in the [`gifs`](gifs) folder. They're built into the firmware through `src/gifs.h`. To use your own, replace the GIFs, regenerate `gifs.h` with any "file to C array" tool (keeping the same names, for example `GIF_READY` and `GIF_READY_LEN`), then rebuild. Keep each GIF under about 200 KB.

## How it works

The board asks the U1's Moonraker API for the print status every 3 seconds (`/printer/objects/query`) on its second processor core, so the face animation keeps playing smoothly. The heating and preparing stages are worked out from the layer number and the temperatures. When a print ends while the screen is off, it checks the printer's job history to decide whether to show **Stopped**.

## Credits

Firmware, faces and documentation were made with Claude AI.

Libraries: Adafruit GFX and ST7789, AnimatedGIF by Larry Bank, ArduinoJson by Benoît Blanchon, WiFiManager by tzapu.

## License

MIT. See [LICENSE](LICENSE). Not affiliated with Snapmaker or ideaspark.
