# G-SMART Dashboard

G-SMART is an ESP32-S3 dashboard for an 8×32 WS2812B LED matrix. It displays scrolling documents, offers configurable startup animations, and uses a Luckfox Pico Mini B as an OCR companion. The dashboard runs on the device and is intended for trusted local networks only.

## Hardware and wiring

Use the ESP32-S3-DevKitC-1 v1.1 N16R8, an 8×32 WS2812B matrix, a 330 Ω resistor, a Luckfox Pico Mini B, a MAX4466 microphone amplifier, and a normally open push button. See [assembly.yaml](assembly.yaml) for assembly and [wiring.yaml](wiring.yaml) for the complete pin list.

- Matrix data: GPIO13 through the 330 Ω resistor. Use a separate regulated 5 V supply sized for the matrix, with its ground connected to ESP32 ground. Do not power the matrix from the ESP32 USB connection. Direct 3.3 V data may not reliably meet the 5 V matrix's input threshold; verify compatibility before relying on it.
- Microphone: 3.3 V power, common ground, and OUT to GPIO1.
- Push-to-talk: GPIO21 to ground through the button.
- Luckfox: UART on GPIO16/17, SPI on GPIO5/18/11/14, and ready signal on GPIO4. Verify the companion pinout and signal voltage before connecting. The ESP32 firmware does not install the OCR software on the Luckfox.

## Build and open the dashboard

Build in Schematik with the included board settings. The ESP32 firmware uses the Arduino framework, Adafruit NeoPixel, and ESP-SR/MultiNet. Keep the octal PSRAM setting and the custom partition table in `board.yaml`, including the dedicated model partition. Connect the **ESP32-S3** over USB and press **Deploy**. Open the hotspot or router address shown in the serial terminal (or try `http://gsmart.local` on the same network).

The public ZIP replaces private credentials with placeholders. Before deploying that copy, replace `CHANGE-ME-DASHBOARD` and `CHANGE-ME-HOTSPOT` in your private copy of `src/main.cpp` with different, strong passwords. Sign in as `admin`. Configure router Wi-Fi separately under **Settings → WiFi**. The placeholder router SSID leaves automatic fallback router joining disabled. Change the dashboard and hotspot passwords in Settings if needed. Do not expose the dashboard to the internet: it uses HTTP.

## Test offline voice commands

1. Use a compatible English MultiNet model obtained from a trusted source and check its redistribution terms. The model binary is not in the public ZIP. Use the dashboard's Voice Model Upload controls to inspect the target, upload the model, and verify readback. Upload and verification alone do not activate recognition.
2. Confirm the dashboard reports **MultiNet loaded**. Use **Settings → Microphone Settings** to check that the input level responds to speech.
3. Load a document and let it scroll. Open **Voice Commands → Voice Command Test**. Press the physical button to start listening, say **pause scrolling**, then press again to process. If you enabled **Single press**, wait for automatic processing instead.
4. Check the matched phrase, mapped command, and confidence percentage. Confidence is the model's score, not a measured accuracy rate. Check the matrix separately to confirm that the action took effect.

The default phrases are **show document**, **pause scrolling**, **resume scrolling**, **brighter**, and **dimmer**. No per-person voice training is required. You can change phrases in Settings without reflashing. The latest voice-test UI has not been validated on hardware; do not assume the model or OCR companion is working just because the ESP32 firmware builds.

## Publish on GitHub

On Windows, right-click the ZIP and choose **Extract All**. Add the extracted files to your repository root so GitHub displays this README. The archive includes ESP32 firmware and Schematik hardware files, not build output, device data, credentials, or companion software. Review the files and confirm you have redistribution rights before making the repository public.
