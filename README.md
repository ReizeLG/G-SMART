# G-SMART Dashboard

**Source release: 2026-12-18 (`v2026.12.18`)**

G-SMART is a browser dashboard for an ESP32-S3 and an 8×32 RGB LED matrix. It scrolls documents or the date and time, supports configurable startup animations, and can use offline voice commands. An optional Luckfox companion handles OCR when its separate software is installed.

## Hardware

| Part | Connection |
| --- | --- |
| ESP32-S3-DevKitC-1 v1.1 N16R8 | USB for programming and serial output |
| 8×32 WS2812B matrix and 330 Ω resistor | GPIO13 through the resistor to matrix data in |
| MAX4466 microphone amplifier | 3.3 V, ground, and OUT to GPIO1 |
| Normally open push button | GPIO21 to ground when pressed |
| Luckfox Pico Mini B | UART, SPI and ready signal as shown in the wiring files |

Follow [assembly.yaml](assembly.yaml) and [wiring.yaml](wiring.yaml). Use a separate, regulated 5 V supply sized for the matrix and connect its ground to ESP32 ground. Do not power the matrix from the ESP32 USB port. Use a 3.3 V-to-5 V logic level shifter suitable for WS2812B data if the matrix requires a 5 V logic signal. Double-check the Luckfox pin labels and signal voltages before connecting it.

## Build and connect

1. Open the project in Schematik. Preserve the octal PSRAM and custom partition table in [board.yaml](board.yaml), including the dedicated model partition.
2. In your private copy of [`src/main.cpp`](src/main.cpp), replace **all** occurrences of `CHANGE-ME-DASHBOARD` and `CHANGE-ME-HOTSPOT` with different strong passwords. Do not commit those passwords. Leave the router defaults untouched and set up your network in **Settings → WiFi**.
3. Plug the **ESP32-S3** into USB and press **Deploy**. Connect to its hotspot or the same router, then open the address printed in the serial terminal. Sign in as `admin`.

Use the dashboard only on a trusted local network. It uses HTTP; do not expose it to the internet or forward its ports.

## Matrix and voice controls

- **Document Read** is the default LED Matrix tab. **Date/Time Display** has separate date and time selectors, saved movement and reading-pause settings, and full or abbreviated weekdays. The date formats are `mm/dd/yy`, `dd/mm/yy`, `mm/dd/yyyy`, and `dd/mm/yyyy`.
- Opening **Date/Time Display** syncs the browser clock without changing what the matrix is showing. Router-based time sync needs access to an internet time server. Until the browser's local offset is saved, network time uses UTC; daylight-saving changes are not applied automatically.
- Offline recognition requires a compatible English ESP-SR/MultiNet model. The model is not bundled. Check its redistribution terms, follow the dashboard's model upload instructions, and confirm MultiNet is loaded before testing.
- For the default **Two presses** voice test, press the physical button once, wait for **Listening**, speak a configured phrase such as **show document**, then press again. Check the detected phrase and mapped action. Confidence is the score for that match, not an accuracy measurement. No personal voice training is needed.
- Voice phrases can be edited in Settings. Recognized brightness percentages respect the voice brightness limit; manual brightness is not subject to that limit. Use **Microphone Settings** to check levels and playback without triggering matrix actions.

## Release and publishing

This source bundle contains the ESP32 firmware and Schematik board, parts, wiring, assembly, power, and dependency files. It does not include compiled binaries, the speech model, recordings, private credentials, saved device data, or Luckfox-side software. A successful firmware build does not verify audio recognition or OCR on hardware.

On Windows, extract the decoded ZIP and put its contents at the repository root so GitHub displays this README. Review the files and redistribution rights before publishing. Create a GitHub release tagged `v2026.12.18` and attach the ZIP as a source asset.
