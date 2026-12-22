# PagePal: a pocket e-book reader on STM32F103

PagePal is a small, Kindle-like e-book reader built on a Blue Pill (STM32F103C8T6) and a 4.0" 480×320 SPI touch TFT (MSP4021: ST7796S display, XPT2046 resistive touch, SD slot). It reads plain-text English books from a FAT32 SD card, lays them out page by page with word wrapping, and remembers the last page of every book across power cycles.

It was built as the term project for EEE 212 (Microcontrollers and Embedded Systems), Fall 2026. All MCU peripherals (clock, GPIO, SPI, timers, EXTI, flash) are driven at register level, with no HAL.

## Photos

<table>
  <tr>
    <td align="center"><img src="images/home.jpg" width="250" alt="Home screen"><br>Home screen</td>
    <td align="center"><img src="images/library.jpg" width="250" alt="Library"><br>Library</td>
    <td align="center"><img src="images/reading.jpg" width="250" alt="Reading a book"><br>Reading a book</td>
  </tr>
  <tr>
    <td align="center"><img src="images/settings.jpg" width="250" alt="Settings"><br>Settings</td>
    <td align="center"><img src="images/settings_night.jpg" width="250" alt="Settings in night mode"><br>Settings in night mode</td>
    <td align="center"><img src="images/reading_night.jpg" width="250" alt="Reading in night mode"><br>Reading in night mode</td>
  </tr>
</table>

## Features

- **Home screen** with Library and Settings.
- **Library**: lists up to 10 `.TXT` files on the card with size and reading progress (%).
- **Reader**: 38×27 characters per page using a built-in 8×16 bitmap font, status bar with book name and page number, progress bar at the bottom (tap it to jump).
- **Page turning** by tapping the left or right third of the screen or with the NEXT/PREV buttons, in about 150 ms.
- **Bookmarks**: the last page of each book is saved to `BOOKMARK.DAT` on the card.
- **Underlining**: a short tap in the middle of the screen underlines a line, saved per book in `NAME.UND`.
- **Settings**: 5-level PWM backlight, night mode, touch calibration, all saved in internal flash.
- **Auto-dim** after 60 s without input.
- **"NO SD CARD"** screen that retries every 2 s.
- **Touch calibration**: 3-point affine calibration, run on first boot or when PREV is held at power-on.

## Hardware

| Part | Notes |
|---|---|
| STM32F103C8T6 "Blue Pill" | 72 MHz from the 8 MHz HSE crystal |
| MSP4021 4.0" TFT module | ST7796S + XPT2046 + SD slot |
| 2 push buttons | NEXT and PREV, to GND (internal pull-ups) |
| Reset push button | External reset for the Blue Pill |
| DIP switch | Power on/off |
| 3 × 1.5 V batteries | In series (4.5 V), so the device runs without a computer |
| 5 V step-up regulator | Boosts the battery voltage to a stable 5 V |
| SD card (4 GB) | FAT32, books as ASCII `.TXT` files (8.3 names) |
| ST-Link V2 | Flashing and debugging |

### Wiring

| Signal | Blue Pill pin | Notes |
|---|---|---|
| LCD VCC / GND | 5V / G | The module has its own 3.3 V regulator |
| LCD CS | PA4 | |
| LCD RESET | PA2 | |
| LCD DC/RS | PA3 | |
| LCD SDI (MOSI) | PA7 | SPI1 |
| LCD SCK | PA5 | SPI1 |
| LCD LED (backlight) | PA1 | TIM2_CH2 PWM, 10 kHz |
| T_CLK + SD_SCK | PB13 | SPI2, shared |
| T_DO + SD_MISO | PB14 | SPI2, shared |
| T_DIN + SD_MOSI | PB15 | SPI2, shared |
| T_CS | PB12 | |
| SD_CS | PB11 | |
| T_IRQ | PB10 | EXTI10, low while touched |
| NEXT button | PB0 | EXTI0 |
| PREV button | PB5 | EXTI9_5 |
| Test pin | PB8 | High while a page is being drawn (for an oscilloscope) |

The LCD's SDO (MISO) pin is not used.

## Software

```
main.c          PagePal application, drivers for LCD, touch, SD card (SPI mode), flash settings
font8x16.h      8x16 ASCII font (0x20..0x7E), from Terminus
ff.c ff.h       FatFs R0.16 by ChaN (FAT32 file system)
ffconf.h        FatFs configuration (tiny, no LFN, CP437)
diskio.h        FatFs disk interface; implemented at the end of main.c
```

The SD card driver (CMD0/CMD8/ACMD41/CMD58/CMD17/CMD24 over SPI2) is written from scratch. FatFs sits on top of it via `disk_read` / `disk_write`.

### Building with Keil MDK

1. Create a project for **STM32F103C8**, add `main.c` and `ff.c`, and put the folder with the header files on the include path.
2. Use the CMSIS `stm32f10x.h` device header and the startup file (from the Keil device pack).
3. To stay under the 32 KB MDK-Lite limit, enable **Use MicroLIB**, optimisation **-Oz**, and **One ELF Section per Function**. The image is about 20 KB.
4. Flash with ST-Link.

### Configuration flags (top of `main.c`)

- `SPI1_BR`: LCD SPI speed (1 = 18 MHz). Increase it if the image is corrupted.
- `LCD_INVERT`: set to 1 if white shows as black.
- `LCD_BGR`: set to 0 if red and blue are swapped.

## Preparing the SD card

Format the card as FAT32 and copy up to 10 plain-text `.TXT` files to the root folder, with 8.3 names (for example `ALICE.TXT`). Printable ASCII is shown as is, tabs become 4 spaces, `\r` is ignored, curly quotes and long dashes are shown as plain `"`, `'` and `-`, and other bytes are shown as `?`.

## Licenses

- FatFs: © ChaN, FatFs license (BSD-style), see `LICENSE_FatFs.txt`.
- Font: derived from Terminus Font, SIL Open Font License 1.1.
