# ESPConsole

An NES emulator for the ESP32-S3 N16R8 (16 MB flash, 8 MB octal PSRAM). Games
run on the board. Play in a browser with a keyboard or a USB controller
connected to your computer.

## Setup

1. Install ESP-IDF 5.4.3 and open its terminal in this folder. [Espressif setup guide](https://docs.espressif.com/projects/esp-idf/en/v5.4.3/esp32s3/get-started/index.html)
2. Create a `games/` folder and put your ROMs there with a lowercase `.nes` extension. Connect the
   board's native USB port with a data cable.
3. Run these commands, using your board's serial port in place of
   `/dev/ttyACM0` (for example, `COM3` on Windows).

   ```sh
   idf.py set-target esp32s3
   idf.py -p /dev/ttyACM0 flash
   ```

4. Run the USB helper to save up to eight 2.4 GHz Wi-Fi networks on the board.
   It prompts for your network name and password. Leave the next network name
   blank to finish. To skip the prompts, copy `.env.example` to `.env` and fill it
   in before running the helper.

   ```sh
   python tools/wifi.py --port /dev/ttyACM0
   ```

5. On a computer connected to the same Wi-Fi, open [ESPConsole](http://espconsole.local:8080)
   or use the board's address printed by the helper. Expand
   **Console access and Wi-Fi**, unlock with the token from
   `secrets/device.json`, and select a game.

To use the board's hotspot, get its details with the helper's `--info-only` flag and open
<http://192.168.4.1:8080>. A USB charger can power the console after setup.

## Game library

All nine games below were bundled in the flash image used for testing on the
ESP32. A public checkout starts with an empty library. Running `idf.py flash`
includes the ROMs you put in `games/`.

- Bomberman (USA)
- Contra (World, Konami Collector's Series)
- Kirby's Adventure (USA, Rev 1)
- Kunio-Kun's Nekketsu Soccer League (English translation)
- The Legend of Zelda (Europe)
- Mega Man (USA)
- Pac-Man (USA, Namco)
- Super Mario Bros. (World)
- Super Mario Bros. 3 (USA, Rev 1)

## Add games

To update the library after flashing, add or remove `.nes` files in `games/`
and run `idf.py -p /dev/ttyACM0 library-flash`. This replaces the on-board
library with the current contents of `games/`.
Use iNES or basic NES 2.0 images up to 1 MiB. Supported mappers are 0, 1, 2, 3,
4, 7 and 66. Keep your ROMs in the ignored `games/` folder. Audio and
persistent cartridge saves are unavailable.

## Code and license

`main/` contains the firmware and NES core. `web/` is the browser interface.
`tools/wifi.py` handles USB setup.

Project code is MIT. The modified InfoNES core is Apache-2.0, the Binjnes
palette is MIT, and LZ4 is BSD-2-Clause. The license texts are beside the
sources. [InfoNES](https://github.com/jay-kumogata/InfoNES/tree/fe3295c0a86bf5bbecc22aeab3b3af11f6f47908) · [Binjnes](https://github.com/binji/binjnes/tree/e2f5871a28ff189daa82b70be9324a42e2aaf9fd) · [LZ4](https://github.com/lz4/lz4/tree/v1.10.0/lib)