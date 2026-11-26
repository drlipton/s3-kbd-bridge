# S3 Key Bridge

An ESP32-S3 that sits between a keyboard and a computer. It remaps the keys, then sends them on as a USB keyboard or as a Bluetooth keyboard named **S3 Key Bridge**.

The board has one USB controller. The native USB port is either a keyboard toward the computer, or a host reading a wired keyboard. It cannot be both at once. Programming and logs stay on the separate UART port.

## Wiring

**Bluetooth keyboard, USB computer.** Pair the keyboard from the setup page, then plug the native USB port into the computer. The computer sees a normal keyboard.

**USB keyboard, Bluetooth computer.** Pair the computer to the Bluetooth device S3 Key Bridge. Power the board from the UART port and plug the keyboard into the native USB port. That socket does not feed 5 V when the board is powered from the UART port, so the keyboard will not start unless the board's USB-OTG power pads are bridged or a powered hub sits in between. Press reset after the keyboard has power. For about six seconds after reset the board looks for a keyboard. If it finds one, keys go out over Bluetooth. If it does not, the port becomes a USB keyboard instead.

## Setup page

The bridge opens its own Wi-Fi network. Joining it leaves your normal network.

| | |
|---|---|
| Name | `S3-Key-Bridge` |
| Password | `keybridge` |
| Page | http://192.168.4.1 |

The password can be changed on the page. The new one is stored on the board, and changing it disconnects whoever is joined. The page is also the captive portal, so a phone that joins the network is offered the page on its own.

From the page:

- The status line shows the keyboard, whether the computer is connected over Bluetooth, and which output is active.
- Output is automatic, USB only, or Bluetooth to the computer. Automatic uses USB while that cable is connected and falls back to Bluetooth otherwise. While the port is reading a wired keyboard, keys go out over Bluetooth.
- Eight layers. A key can pass through, send another key, hold or toggle a modifier, hold, toggle, or switch a layer, tap one thing and hold another, block the key, or send a dead accent.
- Each layer can be named. The name stays in that browser.
- **Fill this layer** writes US QWERTY, US Dvorak, Colemak, or Swedish QWERTY onto the layer you are looking at.
- **Computer layout** is US, US International, Swedish, or German. The on-screen keycaps follow it. Set the same layout on the computer.
- The picture can be ISO or ANSI. That is only the picture. The codes are the HID codes the keyboard sends. ISO is the default.
- The whole layout downloads and uploads as `s3-key-bridge.json`.
- The paired keyboard can be forgotten, and a scan finds another one.

After five minutes with no keys held, the bridge drops its Bluetooth link to the keyboard so the keyboard can sleep. The next key wakes it and is not typed. Lock lights from the computer (Caps, Num, Scroll) are forwarded to the keyboard.

## Dead keys and layouts

Choose a key, set the action to **Dead key**, and pick acute, grave, diaeresis, circumflex, or tilde. Type that key, then a letter. The bridge taps the accent key that the computer layout already uses, then sends the letter. A following space types the accent by itself. Esc or Backspace cancels the accent and still does that key.

Plain US has no dead keys, so the page warns and the letter is typed without an accent. Swedish, German, and US International do have them.

Swedish QWERTY clears the layer and sets the computer layout to Swedish. å, ä, and ö come from that layout, not from different key codes. Dvorak and Colemak move the letters and expect the computer to be set to US.

## Flash a release

Releases contain the three pieces of the image. Write them to the UART programming port, not the native USB port. This leaves the saved layout alone. The layout lives in NVS, between the partition table and the application.

```
python -m esptool --chip esp32s3 -b 460800 \
  --before default-reset --after hard-reset \
  write-flash --flash-mode dio --flash-size 4MB --flash-freq 80m \
  0x0 bootloader.bin \
  0x8000 partition-table.bin \
  0x10000 s3_kbd_bridge.bin
```

`s3-key-bridge-full.bin` is those three images packed into one file, with the gap between them filled in. Flashing that single file from address 0 also erases the saved layout.

The image uses a 4 MB flash header, DIO at 80 MHz. A board with a larger flash still runs it. The application partition is 2 MB.

## Build

The release was built with ESP-IDF v6.1.1 and the four fixes in [`patches/esp-idf-v6.1.1-bridge.patch`](patches/esp-idf-v6.1.1-bridge.patch). Apply that patch before building. Without it, holding a Bluetooth keyboard and a Bluetooth computer at the same time drops one of the links, and a computer that uses HID notifications (Linux does) never receives keys.

```
cd /path/to/esp-idf
git checkout v6.1.1
git apply /path/to/s3-kbd-bridge/patches/esp-idf-v6.1.1-bridge.patch
. ./export.sh
cd /path/to/s3-kbd-bridge
idf.py build
idf.py -p PORT flash
```

`idf.py build` downloads the USB components named in `main/idf_component.yml`. The versions are pinned in `dependencies.lock`.

## Limits

The bridge sends boot-keyboard reports, not Unicode characters. Accented letters only appear when the computer's layout matches the one selected on the page. Macros and chords are not implemented.
